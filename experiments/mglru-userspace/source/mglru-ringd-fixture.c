// SPDX-License-Identifier: GPL-2.0
/* Isolated, disposable KVM guest test for the standalone resident userspace
 * MGLRU ring daemon (/bin/upager-ringd) driven solely by timerfd + select()
 * and triggered by real cgroup v2 memory.max direct charge reclaim
 * (mglru-ringd-cold0 / mglru-ringd-cold1).
 *
 * Process and cgroup separation:
 * - Root supervisor parent (0::/) manages memory.{max,swap.max,current,events,stat}.
 * - Non-root workload owner (0::/pagerlab) faults 256 clean file pages and,
 *   unless UPAGER_REGULAR_FILE=1, 256 anonymous pages. It enables MGLRU,
 *   opens ring_fd, forks a separate daemon process that
 *   moves to root cgroup (0::/) and execs /bin/upager-ringd with stdin=/dev/null
 *   and --ring-fd 3 (immune to fd 3 collisions), and closes owner's ring_fd
 *   before upager-ringd starts.
 * - Workload re-reads the hot file half upon each SAMPLE, triggers memory.max
 *   only after observing ARMED, runs two 32-page reclaim waves, verifies actual
 *   nominated cold slots against DONE and mincore residency deltas, accounts
 *   memcg pgscan/pgsteal and native extra reclaim separately, checks hot/anon
 *   retention, EXIT accounting, and full byte-by-byte readback.
 * - Never logs or prints any raw VA, PA, PFN, or swap entry; all error paths
 *   terminate boundedly.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/magic.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "upager_file.h"

#define CG "/sys/fs/cgroup/pagerlab/"
#define ROOT_CG "/sys/fs/cgroup/"

enum {
	PAGE = 4096,
	TEST_PAGES = 256,
	HALF_PAGES = 128,
	TEST_LEN = TEST_PAGES * PAGE,
	REGULAR_BYTES = TEST_LEN + 2 * PAGE,
	PRESSURE_PAGES = 1024,
	PRESSURE_LEN = PRESSURE_PAGES * PAGE,
	HEADROOM_PAGES = 16,
	WAVES = 2,
	WAVE_PRESSURE_BUDGET = PRESSURE_PAGES / WAVES,
	DAEMON_RING_FD = 3,
	MIN_SAFE_FD = 16,
	RINGD_INTERVAL_MS = 250,
	RINGD_HOLD_MS = 3000,
	DAEMON_LINE_TIMEOUT_MS = 8000,
	PARENT_IO_TIMEOUT_MS = 15000,
	TRIGGER_TIMEOUT_MS = 8000,
	DAEMON_STOP_TIMEOUT_MS = 2000,
	MAX_SAMPLES_PER_WAVE = 16,
};

struct bm256 {
	uint64_t w[4];
};

struct cg_snapshot {
	unsigned long cur_before;
	unsigned long limit;
	unsigned long cur_after;
	unsigned long setup_max_delta;
	unsigned long setup_steal_delta;
	unsigned long max_delta;
	unsigned long oom_total;
	unsigned long oom_kill_total;
	unsigned long pgscan;
	unsigned long pgsteal;
	unsigned long pgscan_direct;
	unsigned long pgsteal_direct;
};

struct line_reader {
	int fd;
	char buf[4096];
	size_t len;
	bool eof;
};

static pid_t g_daemon_pid = -1;
static int g_daemon_out_fd = -1;

static uint64_t now_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		perror("clock_gettime");
		_exit(2);
	}
	return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static void drain_fd_nonblock(int fd)
{
	char tmp[256];
	struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };

	if (fd < 0)
		return;
	while (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
		ssize_t r = read(fd, tmp, sizeof(tmp));

		if (r <= 0)
			break;
		pfd.revents = 0;
	}
}

static bool waitpid_bounded(pid_t pid, int *status_out, int timeout_ms)
{
	uint64_t deadline = now_ns() + (uint64_t)timeout_ms * UINT64_C(1000000);

	for (;;) {
		pid_t r = waitpid(pid, status_out, WNOHANG);

		if (r == pid)
			return true;
		if (r < 0 && errno != EINTR)
			return false;
		if (now_ns() >= deadline)
			return false;
		drain_fd_nonblock(g_daemon_out_fd);
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 10000000L };
		(void)nanosleep(&ts, NULL);
	}
}

static void terminate_daemon_bounded(void)
{
	int st = 0;

	if (g_daemon_pid <= 0)
		return;
	if (waitpid(g_daemon_pid, &st, WNOHANG) == g_daemon_pid) {
		g_daemon_pid = -1;
		return;
	}
	(void)kill(g_daemon_pid, SIGTERM);
	if (!waitpid_bounded(g_daemon_pid, &st, DAEMON_STOP_TIMEOUT_MS)) {
		(void)kill(g_daemon_pid, SIGKILL);
		(void)waitpid(g_daemon_pid, &st, 0);
	}
	g_daemon_pid = -1;
}

static void check_owner(int ok, const char *why)
{
	if (!ok) {
		int saved = errno;

		terminate_daemon_bounded();
		errno = saved;
		if (errno)
			perror(why);
		else
			fprintf(stderr, "mglru-ringd-fixture error: %s\n", why);
		fflush(stderr);
		_exit(2);
	}
}

static void fail_verify(const char *why)
{
	terminate_daemon_bounded();
	fprintf(stderr, "mglru-ringd-fixture FAIL: %s\n", why);
	fflush(stderr);
	_exit(1);
}

static size_t page_round_up(size_t n)
{
	return (n + (size_t)PAGE - 1) & ~((size_t)PAGE - 1);
}

static int control_noexit(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	ssize_t n = (ssize_t)strlen(value);

	if (fd < 0)
		return -1;
	ssize_t w = write(fd, value, (size_t)n);

	close(fd);
	return w == n ? 0 : -1;
}

static void control_owner(const char *path, const char *value)
{
	check_owner(control_noexit(path, value) == 0, path);
}

static int read_u64_file_noexit(const char *path, unsigned long *out)
{
	FILE *f = fopen(path, "r");

	if (!f)
		return -1;
	int ok = fscanf(f, "%lu", out);

	fclose(f);
	return ok == 1 ? 0 : -1;
}

static int counter_noexit(const char *path, const char *key, unsigned long *out)
{
	FILE *f = fopen(path, "r");
	char name[128];
	unsigned long value = 0;

	if (!f)
		return -1;
	while (fscanf(f, "%127s %lu", name, &value) == 2) {
		if (!strcmp(name, key)) {
			fclose(f);
			*out = value;
			return 0;
		}
	}
	fclose(f);
	return -1;
}

/* The rotation test uses a fresh cgroup and only two direct charges.
 * A memory.stat read may still precede the periodic per-CPU flush. Wait
 * only after the timed write. The full snapshot below remains mandatory.
 */
static char rotate_report[WAVES][96];
static unsigned int rotate_count;

static int rotate_stats(unsigned long before)
{
	unsigned long first = 0, steal, direct;
	unsigned int retries = 0;

	for (;;) {
		if (counter_noexit(CG "memory.stat", "pgsteal", &steal) ||
		    counter_noexit(CG "memory.stat", "pgsteal_direct", &direct) ||
		    steal < before || direct < before ||
		    steal - before > UP_MGLRU_BATCH || direct - before > UP_MGLRU_BATCH)
			return -1;
		if (!retries)
			first = steal;
		if (steal - before == UP_MGLRU_BATCH && direct == steal)
			break;
		if (retries == 96 || usleep(25000))
			return -1;
		retries++;
	}
	/* The owner and daemon still share stderr. Publish after waitpid so
	 * a snapshot cannot split one of the daemon's multi-write records.
	 */
	if (rotate_count >= WAVES)
		return -1;
	int n = snprintf(rotate_report[rotate_count], sizeof(rotate_report[0]),
			 "ROTATE_STATS before=%lu first=%lu retries=%u after=%lu\n",
			 before, first, retries, steal);

	if (n < 0 || (size_t)n >= sizeof(rotate_report[0]))
		return -1;
	rotate_count++;
	return 0;
}

static int write_full_noexit(int fd, const void *buf, size_t n)
{
	const unsigned char *p = buf;

	while (n > 0) {
		ssize_t r = write(fd, p, n);

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return -1;
		p += r;
		n -= (size_t)r;
	}
	return 0;
}

static int read_full_bounded(int fd, void *buf, size_t n, int timeout_ms)
{
	unsigned char *p = buf;
	uint64_t deadline = now_ns() + (uint64_t)timeout_ms * UINT64_C(1000000);

	while (n > 0) {
		uint64_t now = now_ns();

		if (now >= deadline)
			return -2;
		int rem_ms = (int)((deadline - now + UINT64_C(999999)) / UINT64_C(1000000));
		struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
		int pr = poll(&pfd, 1, rem_ms);

		if (pr < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (pr == 0)
			return -2;
		ssize_t r = read(fd, p, n);

		if (r < 0 && errno == EINTR)
			continue;
		if (r == 0)
			return 0;
		if (r < 0)
			return -1;
		p += r;
		n -= (size_t)r;
	}
	return 1;
}

static unsigned char tag(size_t i)
{
	return (unsigned char)(1 + (i / PAGE * 13 + i / 251) % 251);
}

static unsigned char pressure_tag(unsigned p)
{
	return (unsigned char)(0x5a ^ ((p * 37U + 11U) & 0xffU));
}

/* 256-bit bitmap helpers for exact page-level mincore & nomination checks. */
static void bm_zero(struct bm256 *b)
{
	memset(b, 0, sizeof(*b));
}

static void bm_set(struct bm256 *b, unsigned idx)
{
	check_owner(idx < TEST_PAGES, "bm_set idx");
	b->w[idx / 64] |= UINT64_C(1) << (idx % 64);
}

static bool bm_test(const struct bm256 *b, unsigned idx)
{
	check_owner(idx < TEST_PAGES, "bm_test idx");
	return (b->w[idx / 64] & (UINT64_C(1) << (idx % 64))) != 0;
}

static struct bm256 bm_all(void)
{
	struct bm256 b;

	for (unsigned i = 0; i < 4; i++)
		b.w[i] = UINT64_MAX;
	return b;
}

static struct bm256 bm_half(int cold1)
{
	struct bm256 b;

	bm_zero(&b);
	if (cold1) {
		b.w[2] = UINT64_MAX;
		b.w[3] = UINT64_MAX;
	} else {
		b.w[0] = UINT64_MAX;
		b.w[1] = UINT64_MAX;
	}
	return b;
}

static struct bm256 bm_not(const struct bm256 *a)
{
	struct bm256 r;

	for (unsigned i = 0; i < 4; i++)
		r.w[i] = ~a->w[i];
	return r;
}

static struct bm256 bm_and(const struct bm256 *a, const struct bm256 *b)
{
	struct bm256 r;

	for (unsigned i = 0; i < 4; i++)
		r.w[i] = a->w[i] & b->w[i];
	return r;
}

static struct bm256 bm_or(const struct bm256 *a, const struct bm256 *b)
{
	struct bm256 r;

	for (unsigned i = 0; i < 4; i++)
		r.w[i] = a->w[i] | b->w[i];
	return r;
}

static struct bm256 bm_andnot(const struct bm256 *a, const struct bm256 *b)
{
	struct bm256 r;

	for (unsigned i = 0; i < 4; i++)
		r.w[i] = a->w[i] & ~b->w[i];
	return r;
}

static bool bm_eq(const struct bm256 *a, const struct bm256 *b)
{
	return memcmp(a, b, sizeof(*a)) == 0;
}

static bool bm_is_zero(const struct bm256 *a)
{
	return (a->w[0] | a->w[1] | a->w[2] | a->w[3]) == 0;
}

static unsigned bm_popcount(const struct bm256 *a)
{
	unsigned n = 0;

	for (unsigned i = 0; i < 4; i++)
		n += (unsigned)__builtin_popcountll(a->w[i]);
	return n;
}

static void bm_fmt(const struct bm256 *a, char out[65])
{
	int n = snprintf(out, 65, "%016" PRIx64 "%016" PRIx64 "%016" PRIx64 "%016" PRIx64,
			 a->w[3], a->w[2], a->w[1], a->w[0]);

	check_owner(n == 64, "bm_fmt");
}

static struct bm256 resident_bm(unsigned char *area)
{
	unsigned char vec[TEST_PAGES];
	struct bm256 b;

	bm_zero(&b);
	check_owner(!mincore(area, TEST_LEN, vec), "mincore");
	for (unsigned i = 0; i < TEST_PAGES; i++)
		if (vec[i] & 1)
			bm_set(&b, i);
	return b;
}

static struct bm256 anon_resident(unsigned char *anon)
{
	return anon ? resident_bm(anon) : (struct bm256){ 0 };
}

static unsigned char *alloc_guarded_anon(size_t len, void **guard_base, size_t *guard_len)
{
	size_t total = len + 2 * (size_t)PAGE;
	unsigned char *base = mmap(NULL, total, PROT_NONE,
				   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	check_owner(base != MAP_FAILED, "guard mmap");
	unsigned char *p = mmap(base + PAGE, len, PROT_READ | PROT_WRITE,
				MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	check_owner(p == base + PAGE, "anon mmap");
	(void)madvise(p, len, MADV_NOHUGEPAGE);
	*guard_base = base;
	*guard_len = total;
	return p;
}

static unsigned char *map_file_slice(int disk, off_t off, size_t len)
{
	unsigned char *p = mmap(NULL, len, PROT_READ, MAP_SHARED, disk, off);

	check_owner(p != MAP_FAILED && !madvise(p, len, MADV_RANDOM), "file mmap");
	return p;
}

static int open_regular_file(void)
{
	struct stat st;
	struct statfs fs;
	int fd = open("/mnt/pages.bin", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);

	check_owner(fd >= 0 && !fstat(fd, &st) && !fstatfs(fd, &fs), "open pages.bin");
	if (!S_ISREG(st.st_mode) || st.st_size != REGULAR_BYTES ||
	    fs.f_type != EXT4_SUPER_MAGIC || !(fs.f_flags & ST_RDONLY))
		fail_verify("expected a 258-page regular file on read-only ext4");
	return fd;
}

/* The workload is the daemon's parent. Keep its two registered ranges off
 * argv and out of the transcript. Pass the sealed scope only for feed tests.
 */
static uint64_t registered_scope[3];

static void pass_feed_scope(void)
{
	int seals = F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
	int fd = memfd_create("access-scope", MFD_ALLOW_SEALING);

	if (fd < 0 || write(fd, registered_scope, sizeof(registered_scope)) !=
	    (ssize_t)sizeof(registered_scope) || fcntl(fd, F_ADD_SEALS, seals) ||
	    dup2(fd, 4) != 4)
		_exit(126);
	if (fd != 4)
		close(fd);
}

static int create_bound_region(int ctl, unsigned char *anon, unsigned char *file, unsigned pages)
{
	int rfd = ioctl(ctl, UP_PRE_REGION_CREATE);
	struct up_anon_region reg = { .start = (uintptr_t)anon, .pages = pages, .reserved = 0 };

	check_owner(rfd >= 0, "region create");
	check_owner(!ioctl(rfd, UP_PRE_REGION_SET, &reg), "region set anon");
	reg.start = (uintptr_t)file;
	check_owner(!ioctl(rfd, UP_PRE_REGION_FILE_SET, &reg), "region set file");
	registered_scope[0] = getpid();
	registered_scope[1] = (uintptr_t)anon;
	registered_scope[2] = (uintptr_t)file;
	return rfd;
}

static void touch_hot_file(unsigned char *file, unsigned hot_start, size_t file_offset)
{
	__asm__ volatile("" ::: "memory");
	for (unsigned i = hot_start; i < hot_start + HALF_PAGES; i++) {
		size_t off = (size_t)i * PAGE;

		check_owner(((volatile unsigned char *)file)[off] == tag(file_offset + off),
			    "touch hot file");
	}
	__asm__ volatile("" ::: "memory");
}

/* Deliberately give the same owner two PTEs for the same file folios.
 * Warm the alias uniformly, then repeatedly read eight pages at unique
 * offsets. Drop the whole alias before the next REFRESH, so the kernel
 * still requires a single mapping for every eligible folio.
 */
static void touch_alias(int disk, unsigned char *file, unsigned first, unsigned window)
{
	size_t size = (size_t)HALF_PAGES * PAGE;
	unsigned char *alias = map_file_slice(disk, first * PAGE, size);
	uint64_t original[HALF_PAGES], second[HALF_PAGES];
	uint64_t mask = (UINT64_C(1) << 55) - 1;
	int fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);

	check_owner(fd >= 0, "open pagemap");
	for (unsigned i = 0; i < HALF_PAGES; i++)
		check_owner(((volatile unsigned char *)alias)[i * PAGE] == tag((first + i) * PAGE),
			    "alias data");
	check_owner(pread(fd, original, sizeof(original),
			  ((uintptr_t)file / PAGE + first) * 8) == sizeof(original) &&
		    pread(fd, second, sizeof(second), (uintptr_t)alias / PAGE * 8) == sizeof(second),
		    "read pagemap");
	close(fd);
	for (unsigned i = 0; i < HALF_PAGES; i++)
		check_owner(original[i] >> 62 == 2 && second[i] >> 62 == 2 &&
			    (original[i] & mask) && !((original[i] ^ second[i]) & mask),
			    "alias page identity");
	uint64_t begin = now_ns();

	for (unsigned pass = 0; pass < 65536; pass++)
		for (unsigned i = 0; i < 8; i++) {
			unsigned off = 0xa00 + (window - 1) * 256 + first + i;

			(void)((volatile unsigned char *)alias)[i * PAGE + off];
		}
	check_owner(!munmap(alias, size), "close alias");
	fprintf(stderr, "ACCESS_ALIAS window=%u first=%u mapped=128 repeated=8 loads=524288 "
		"begin_ns=%" PRIu64 " end_ns=%" PRIu64 "\n", window, first, begin, now_ns());
}

static bool pid_in_cg2(pid_t pid, const char *expected_path)
{
	char path[64], line[256];
	int n = snprintf(path, sizeof(path), "/proc/%d/cgroup", (int)pid);

	if (n <= 0 || (size_t)n >= sizeof(path))
		return false;
	FILE *f = fopen(path, "r");

	if (!f)
		return false;
	bool ok = false;

	while (fgets(line, sizeof(line), f) != NULL) {
		size_t l = strlen(line);

		if (l > 0 && line[l - 1] == '\n')
			line[l - 1] = '\0';
		if (!strncmp(line, "0::", 3) && !strcmp(line + 3, expected_path)) {
			ok = true;
			break;
		}
	}
	fclose(f);
	return ok;
}

static int lift_fd_above(int fd, int min_fd)
{
	if (fd >= min_fd)
		return fd;
	int moved = fcntl(fd, F_DUPFD_CLOEXEC, min_fd);

	if (moved < min_fd)
		_exit(126);
	close(fd);
	return moved;
}

static void lr_init(struct line_reader *lr, int fd)
{
	memset(lr, 0, sizeof(*lr));
	lr->fd = fd;
}

static bool lr_poll_readable(const struct line_reader *lr)
{
	if (lr->len > 0 || lr->eof)
		return true;
	fd_set rfds;
	struct timeval tv = { .tv_sec = 0, .tv_usec = 0 };

	FD_ZERO(&rfds);
	FD_SET(lr->fd, &rfds);
	int rc = select(lr->fd + 1, &rfds, NULL, NULL, &tv);

	return rc > 0 && FD_ISSET(lr->fd, &rfds);
}

/* Read one newline-delimited line from daemon stdout with bounded timeout.
 * Returns 1 on line read, 0 on clean EOF, -1 on I/O or protocol error, -2 on timeout.
 */
static int lr_read_line(struct line_reader *lr, char *out, size_t cap, int timeout_ms)
{
	uint64_t deadline = now_ns() + (uint64_t)timeout_ms * UINT64_C(1000000);

	for (;;) {
		char *nl = memchr(lr->buf, '\n', lr->len);

		if (nl) {
			size_t line_len = (size_t)(nl - lr->buf);

			if (line_len + 1 > cap)
				return -1;
			memcpy(out, lr->buf, line_len);
			out[line_len] = '\0';
			size_t rest = lr->len - (line_len + 1);

			if (rest > 0)
				memmove(lr->buf, nl + 1, rest);
			lr->len = rest;
			return 1;
		}
		if (lr->eof)
			return lr->len == 0 ? 0 : -1;
		if (lr->len >= sizeof(lr->buf))
			return -1;

		uint64_t now = now_ns();

		if (now >= deadline)
			return -2;
		uint64_t rem_ns = deadline - now;
		fd_set rfds;
		struct timeval tv = {
			.tv_sec = (time_t)(rem_ns / UINT64_C(1000000000)),
			.tv_usec = (suseconds_t)((rem_ns % UINT64_C(1000000000)) / UINT64_C(1000)),
		};

		if (tv.tv_sec == 0 && tv.tv_usec == 0)
			tv.tv_usec = 1000;
		FD_ZERO(&rfds);
		FD_SET(lr->fd, &rfds);
		int rc = select(lr->fd + 1, &rfds, NULL, NULL, &tv);

		if (rc < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (rc == 0)
			return -2;

		ssize_t r = read(lr->fd, lr->buf + lr->len, sizeof(lr->buf) - lr->len);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0)
			lr->eof = true;
		else
			lr->len += (size_t)r;
	}
}

/* Parse comma-separated slot list (file slots encoded as UP_MGLRU_PAGES + idx)
 * and verify uniqueness, cold-half membership, and non-overlap with prior waves.
 */
static bool parse_cold_file_slots(const char *s, unsigned expected_count,
				  unsigned cold_start, const struct bm256 *already_evicted,
				  unsigned indices_out[UP_MGLRU_BATCH],
				  struct bm256 *mask_out)
{
	bm_zero(mask_out);
	if (!strcmp(s, "-"))
		return expected_count == 0;
	if (expected_count == 0 || expected_count > UP_MGLRU_BATCH)
		return false;

	unsigned n = 0;
	const char *p = s;

	while (*p) {
		char *end = NULL;
		unsigned long slot;

		if (n >= expected_count || *p < '0' || *p > '9')
			return false;
		errno = 0;
		slot = strtoul(p, &end, 10);
		if (errno || end == p || (*end != ',' && *end != '\0'))
			return false;
		if (slot < UP_MGLRU_PAGES + cold_start ||
		    slot >= UP_MGLRU_PAGES + cold_start + HALF_PAGES)
			return false;
		unsigned idx = (unsigned)(slot - UP_MGLRU_PAGES);

		if (bm_test(mask_out, idx) || bm_test(already_evicted, idx))
			return false;
		bm_set(mask_out, idx);
		indices_out[n++] = idx;
		if (*end == '\0')
			break;
		p = end + 1;
		if (*p == '\0')
			return false;
	}
	return n == expected_count;
}

/* Fork daemon, move it to root cgroup, hand off stdin=/dev/null, stdout=pipe,
 * ring_fd=3 without any fd collision, close owner's ring_fd before exec, and
 * exec /bin/upager-ringd.
 */
static void spawn_ringd_daemon(int *ring_fd_inout, struct line_reader *lr_out)
{
	int from_daemon[2], sync_pipe[2];
	int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);

	check_owner(devnull >= 0, "open /dev/null");
	check_owner(!pipe2(from_daemon, O_CLOEXEC) && !pipe2(sync_pipe, O_CLOEXEC),
		    "daemon pipes");

	pid_t daemon = fork();

	check_owner(daemon >= 0, "fork daemon");
	if (!daemon) {
		/* Move daemon to root cgroup so daemon allocations never touch pagerlab. */
		if (control_noexit(ROOT_CG "cgroup.procs", "0") != 0)
			_exit(125);

		cpu_set_t all_cpus;

		CPU_ZERO(&all_cpus);
		const char *input = getenv("UPAGER_ACCESS_FEED");
		bool tagged = input && (!strcmp(input, "host-shadow") || !strcmp(input, "host-protect"));

		if (!tagged)
			CPU_SET(0, &all_cpus);
		CPU_SET(1, &all_cpus);
		if (sched_setaffinity(0, sizeof(all_cpus), &all_cpus) && tagged)
			_exit(125);

		close(sync_pipe[1]);
		close(from_daemon[0]);

		/* Wait until owner closes its duplicate ring_fd before exec. */
		unsigned char dummy = 0;

		for (;;) {
			ssize_t sr = read(sync_pipe[0], &dummy, 1);

			if (sr < 0 && errno == EINTR)
				continue;
			break;
		}
		close(sync_pipe[0]);

		int in_hi = lift_fd_above(devnull, MIN_SAFE_FD);
		int out_hi = lift_fd_above(from_daemon[1], MIN_SAFE_FD);
		int ring_hi = lift_fd_above(*ring_fd_inout, MIN_SAFE_FD);

		for (int fd = 3; fd < 64; fd++) {
			if (fd != in_hi && fd != out_hi && fd != ring_hi)
				close(fd);
		}
		if (dup2(in_hi, 0) != 0 || dup2(out_hi, 1) != 1 ||
		    dup2(ring_hi, DAEMON_RING_FD) != DAEMON_RING_FD)
			_exit(126);
		close(in_hi);
		close(out_hi);
		close(ring_hi);
		if (fcntl(0, F_GETFD) != 0 || fcntl(1, F_GETFD) != 0 ||
		    fcntl(DAEMON_RING_FD, F_GETFD) != 0)
			_exit(126);

		char ring_str[16], int_str[16], batch_str[16], hold_str[16], dones_str[16];

		if (snprintf(ring_str, sizeof(ring_str), "%d", DAEMON_RING_FD) <= 0 ||
		    snprintf(int_str, sizeof(int_str), "%u", (unsigned)RINGD_INTERVAL_MS) <= 0 ||
		    snprintf(batch_str, sizeof(batch_str), "%u", (unsigned)UP_MGLRU_BATCH) <= 0 ||
		    snprintf(hold_str, sizeof(hold_str), "%u", (unsigned)RINGD_HOLD_MS) <= 0 ||
		    snprintf(dones_str, sizeof(dones_str), "%u", (unsigned)WAVES) <= 0)
			_exit(126);

		const char *seed = getenv("UPAGER_TIE_SEED");
		if (seed) {
			const char *feed = getenv("UPAGER_ACCESS_FEED");

			if (feed)
				pass_feed_scope();
			execl("/bin/upager-ringd", "upager-ringd",
			      "--ring-fd", ring_str, "--interval-ms", int_str,
			      "--batch", batch_str, "--swappiness", "0",
			      "--hold-ms", hold_str, "--max-dones", dones_str,
			      "--tie-seed", seed, feed ? "--access-feed" : (char *)NULL,
			      feed, (char *)NULL);
			_exit(127);
		}
		execl("/bin/upager-ringd", "upager-ringd",
		      "--ring-fd", ring_str,
		      "--interval-ms", int_str,
		      "--batch", batch_str,
		      "--swappiness", "0",
		      "--hold-ms", hold_str,
		      "--max-dones", dones_str,
		      (char *)NULL);
		perror("execl /bin/upager-ringd");
		_exit(127);
	}

	g_daemon_pid = daemon;
	g_daemon_out_fd = from_daemon[0];
	close(devnull);
	close(from_daemon[1]);
	close(sync_pipe[0]);
	check_owner(!close(*ring_fd_inout), "owner close ring_fd");
	*ring_fd_inout = -1;
	close(sync_pipe[1]);

	lr_init(lr_out, from_daemon[0]);
}

static int run_owner_child(const char *mode, int cold1, int to_parent, int from_parent,
			   bool regular)
{
	unsigned cold_start = cold1 ? HALF_PAGES : 0;
	unsigned hot_start = cold1 ? 0 : HALF_PAGES;
	unsigned anon_count = regular ? 0 : TEST_PAGES;
	size_t file_offset = regular ? PAGE : 0;
	struct bm256 cold_mask = bm_half(cold1);
	struct bm256 hot_mask = bm_not(&cold_mask);
	struct bm256 full_bm = bm_all();

	cpu_set_t cpus;
	unsigned char *scratch = NULL;

	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	check_owner(!sched_setaffinity(0, sizeof(cpus), &cpus), "pin cpu0");
	if (!regular) {
		scratch = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
			       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		check_owner(scratch != MAP_FAILED, "scratch");
		*(volatile unsigned char *)scratch = 1;
	}

	/* Owner enters non-root pagerlab cgroup before touching working set. */
	control_owner(CG "cgroup.procs", "0");

	int ctl = -1, rfd = -1, ring_fd;
	int disk = regular ? open_regular_file() : open("/dev/vdb", O_RDONLY | O_CLOEXEC);

	check_owner(disk >= 0, "open file source");
	void *anon_guard = NULL, *press_guard = NULL;
	size_t anon_guard_len = 0, press_guard_len = 0;
	unsigned char *anon = regular ? NULL :
		alloc_guarded_anon(TEST_LEN, &anon_guard, &anon_guard_len);
	unsigned char *file = map_file_slice(disk, file_offset, TEST_LEN);

	/* Keep the owner's PTEs unique even during the fork/exec handshake. */
	if (regular)
		check_owner(!madvise(file, TEST_LEN, MADV_DONTFORK), "file MADV_DONTFORK");
	/* Pre-map anonymous pressure buffer untouched so faults only charge pages. */
	unsigned char *pressure = alloc_guarded_anon(PRESSURE_LEN, &press_guard, &press_guard_len);

	for (size_t i = 0; i < TEST_LEN; i++) {
		if (anon)
			anon[i] = tag(i);
		check_owner(((volatile unsigned char *)file)[i] == tag(file_offset + i),
			    "initial file touch");
	}
	struct bm256 init_anon = anon_resident(anon);
	struct bm256 init_file = resident_bm(file);

	check_owner(bm_popcount(&init_anon) == anon_count && bm_eq(&init_file, &full_bm),
		    "initial working set resident");
	/* MADV_COLD drains the local LRU batch even on an untouched pressure
	 * page. The file-only case needs no extra anonymous allocation.
	 */
	check_owner(!madvise(regular ? pressure : scratch, PAGE, MADV_COLD), "drain lru batch");

	if (regular) {
		ring_fd = upager_file_ring(file, TEST_PAGES, 0);
	} else {
		uint32_t nid = 0;

		ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
		check_owner(ctl >= 0, "open upager_policy");
		rfd = create_bound_region(ctl, anon, file, TEST_PAGES);
		check_owner(!ioctl(rfd, UP_PRE_MGLRU_ENABLE, &nid), "mglru enable");
		ring_fd = ioctl(rfd, UP_PRE_MGLRU_RING, 0);
	}
	check_owner(ring_fd >= 0, "open ring_fd");

	struct line_reader lr;

	spawn_ringd_daemon(&ring_fd, &lr);

	char line[1024];
	int lrc = lr_read_line(&lr, line, sizeof(line), DAEMON_LINE_TIMEOUT_MS);

	check_owner(lrc == 1, "read daemon READY");
	printf("MGLRU_RINGD_%s\n", line);
	fflush(stdout);

	char expected_ready[256];
	int rn = snprintf(expected_ready, sizeof(expected_ready),
			  "READY status=ok window=4 ring_fd=%d interval_ms=%u hold_ms=%u "
			  "swappiness=0 batch=%u slots=%u",
			  DAEMON_RING_FD, (unsigned)RINGD_INTERVAL_MS, (unsigned)RINGD_HOLD_MS,
			  (unsigned)UP_MGLRU_BATCH, (unsigned)(2U * UP_MGLRU_PAGES));

	check_owner(rn > 0 && (size_t)rn < sizeof(expected_ready), "format expected ready");
	if (strcmp(line, expected_ready) != 0)
		fail_verify("daemon READY line mismatch");

	bool owner_cg_ok = pid_in_cg2(getpid(), "/pagerlab");
	bool daemon_cg_ok = pid_in_cg2(g_daemon_pid, "/") && pid_in_cg2(getppid(), "/");
	int owner_ring_closed = (ring_fd == -1) ? 1 : 0;

	printf("MGLRU_RINGD_SETUP mode=%s pages=%u half=%u waves=%u batch=%u "
	       "owner_cg=%s daemon_cg=%s stdin_devnull=1 owner_ring_closed=%d",
	       mode, (unsigned)TEST_PAGES, (unsigned)HALF_PAGES, (unsigned)WAVES,
	       (unsigned)UP_MGLRU_BATCH,
	       owner_cg_ok ? "pagerlab" : "bad",
	       daemon_cg_ok ? "root" : "bad",
	       owner_ring_closed);
	if (regular)
		printf(" regular_file=1 file_bytes=%u offset=%zu dontfork=1",
		       (unsigned)REGULAR_BYTES, file_offset);
	putchar('\n');
	fflush(stdout);
	if (!owner_cg_ok || !daemon_cg_ok || !owner_ring_closed)
		fail_verify("process/cgroup/ring_fd separation check failed");

	uint64_t total_samples = 0, last_epoch = 0, hot_touches = 0, total_confirmed = 0;
	uint32_t max_nr_gens = 0, hot_young_rounds = 0;
	unsigned press_cursor = 0;
	unsigned long total_pgscan = 0, total_pgsteal = 0;
	unsigned long last_oom = 0, last_oom_kill = 0;
	long total_scan_extra = 0, total_steal_extra = 0;
	struct bm256 total_evicted_bm;
	struct bm256 wave_evicted_bm[WAVES];
	int all_waves_ok = 1;

	bm_zero(&total_evicted_bm);
	for (unsigned w = 0; w < WAVES; w++)
		bm_zero(&wave_evicted_bm[w]);

	for (unsigned w = 0; w < WAVES; w++) {
		unsigned wave_num = w + 1;
		unsigned wave_samples = 0;
		unsigned expected_file_present = TEST_PAGES - bm_popcount(&total_evicted_bm);
		uint64_t pending_epoch = 0;
		unsigned pending_picks = 0;
		char pending_slots[512] = "";
		unsigned slot_indices[UP_MGLRU_BATCH] = { 0 };
		struct bm256 pending_nom_bm;

		bm_zero(&pending_nom_bm);

		/* Read periodic timerfd SAMPLE lines, re-reading the hot half on each,
		 * until upager-ringd emits ARMED.
		 */
		char arm_status[32] = "", arm_slots[512] = "";
		int arm_errno = -1;
		uint64_t arm_epoch = 0;
		unsigned arm_count = 0, arm_hold_ms = 0;

		for (;;) {
			lrc = lr_read_line(&lr, line, sizeof(line), DAEMON_LINE_TIMEOUT_MS);
			check_owner(lrc == 1, "read SAMPLE/ARMED from daemon");
			printf("MGLRU_RINGD_%s\n", line);
			fflush(stdout);

			if (!strncmp(line, "SAMPLE ", 7)) {
				char st[32] = "", slots_str[512] = "", upm[32] = "", extra = 0;
				int err_no = -1;
				uint64_t sample_idx = 0, epoch = 0;
				uint64_t max_seq = 0, min_anon = 0, min_file = 0;
				unsigned nid_v = 0, full = 0, anon_pages = 0, file_pages = 0;
				unsigned anon_pres = 0, file_pres = 0, young = 0, inval = 0;
				unsigned tracked = 0, gap = 0, aged = 0, nr_gens = 0, picks = 0;

				int m = sscanf(line,
					       "SAMPLE status=%31s errno=%d sample=%" SCNu64
					       " epoch=%" SCNu64 " nid=%u full=%u anon_pages=%u"
					       " file_pages=%u anon_present=%u file_present=%u"
					       " young=%u invalidated=%u tracked=%u gap=%u"
					       " aged=%u max_seq=%" SCNu64 " min_anon=%" SCNu64
					       " min_file=%" SCNu64 " nr_gens=%u picks=%u"
					       " slots=%511s upm=%31s%c",
					       st, &err_no, &sample_idx, &epoch, &nid_v, &full,
					       &anon_pages, &file_pages, &anon_pres, &file_pres,
					       &young, &inval, &tracked, &gap, &aged, &max_seq,
					       &min_anon, &min_file, &nr_gens, &picks,
					       slots_str, upm, &extra);
				if (m != 22 || strcmp(st, "ok") != 0 || err_no != 0)
					fail_verify("malformed or error SAMPLE line");

				/* Immediately re-read the hot half on every SAMPLE tick. */
				/* Repeat the same 128 hot accesses to cross the hardware
				 * sampling period. Keep the touched set identical. */
				const char *input = getenv("UPAGER_ACCESS_FEED");
				unsigned passes = input ? 512 : 1;

				if (input && sample_idx >= 1 && sample_idx <= 2 &&
				    (!strcmp(input, "host-shadow") || !strcmp(input, "host-protect")))
					touch_alias(disk, file, cold_start, sample_idx);

				for (unsigned pass = 0; pass < passes; pass++)
					touch_hot_file(file, hot_start, file_offset);
				hot_touches++;

				total_samples++;
				wave_samples++;
				if (wave_samples > MAX_SAMPLES_PER_WAVE)
					fail_verify("exceeded bounded samples per wave");
				if (sample_idx != total_samples || epoch != last_epoch + 1)
					fail_verify("non-monotonic SAMPLE index or epoch");
				last_epoch = epoch;

				if (nid_v != 0 || full != (total_samples == 1 ? 1U : 0U) ||
				    anon_pages != anon_count || file_pages != TEST_PAGES ||
				    anon_pres != anon_count || file_pres != expected_file_present ||
				    inval != 0 || tracked != anon_pres + file_pres ||
				    gap != 0 || aged > 1)
					fail_verify("SAMPLE inventory/accounting mismatch");

				if (nr_gens < 2 || nr_gens > 4 ||
				    max_seq < min_file || max_seq - min_file + 1 != nr_gens ||
				    min_anon > max_seq)
					fail_verify("SAMPLE generation bounds mismatch");
				if (nr_gens > max_nr_gens)
					max_nr_gens = nr_gens;

				if (total_samples == 1) {
					if (young == 0 || (regular && young != TEST_PAGES) || picks != 0 ||
					    strcmp(slots_str, "-") != 0 ||
					    strcmp(upm, "warmup") != 0)
						fail_verify("SAMPLE 1 warmup fields mismatch");
				} else if (total_samples == 2) {
					if (young != HALF_PAGES || picks != 0 ||
					    strcmp(slots_str, "-") != 0 ||
					    strcmp(upm, "warmup") != 0)
						fail_verify("SAMPLE 2 warmup fields mismatch");
					hot_young_rounds++;
				} else {
					if (young != HALF_PAGES)
						fail_verify("post-warmup SAMPLE young != HALF_PAGES");
					hot_young_rounds++;
					if (picks > 0) {
						if (pending_picks != 0 || picks != UP_MGLRU_BATCH ||
						    strcmp(upm, "ok") != 0)
							fail_verify("SAMPLE pick count/status mismatch");
						if (!parse_cold_file_slots(slots_str, picks, cold_start,
									   &total_evicted_bm,
									   slot_indices,
									   &pending_nom_bm))
							fail_verify("SAMPLE slots escaped cold half");
						pending_epoch = epoch;
						pending_picks = picks;
						int sn = snprintf(pending_slots, sizeof(pending_slots),
								  "%s", slots_str);
						check_owner(sn > 0 &&
							    (size_t)sn < sizeof(pending_slots),
							    "copy pending_slots");
					} else {
						if (strcmp(slots_str, "-") != 0 ||
						    (strcmp(upm, "need_aging") != 0 &&
						     strcmp(upm, "no_candidate") != 0))
							fail_verify("empty SAMPLE slots/upm mismatch");
					}
				}
				continue;
			}

			if (!strncmp(line, "ARMED ", 6)) {
				char extra = 0;
				int m = sscanf(line,
					       "ARMED status=%31s errno=%d epoch=%" SCNu64
					       " count=%u slots=%511s hold_ms=%u%c",
					       arm_status, &arm_errno, &arm_epoch,
					       &arm_count, arm_slots, &arm_hold_ms, &extra);

				if (m != 6 || strcmp(arm_status, "ok") != 0 || arm_errno != 0)
					fail_verify("malformed or error ARMED line");
				if (pending_picks != UP_MGLRU_BATCH ||
				    arm_count != UP_MGLRU_BATCH ||
				    arm_epoch != pending_epoch ||
				    arm_hold_ms != RINGD_HOLD_MS ||
				    strcmp(arm_slots, pending_slots) != 0)
					fail_verify("ARMED does not match preceding SAMPLE");
				if (w == 0 && (total_samples < 3 || hot_young_rounds < 2))
					fail_verify("first ARMED missing multi-round hot sampling");
				break;
			}

			fail_verify("unexpected daemon line while waiting for ARMED");
		}

		/* Verify ARM alone caused zero synchronous eviction before memory.max. */
		struct bm256 expected_before = bm_andnot(&full_bm, &total_evicted_bm);
		struct bm256 file_before = resident_bm(file);
		struct bm256 anon_before = anon_resident(anon);
		struct bm256 pre_arm_diff = bm_andnot(&expected_before, &file_before);
		unsigned pre_arm_evicted = bm_popcount(&pre_arm_diff);

		check_owner(bm_eq(&file_before, &expected_before) &&
			    bm_eq(&anon_before, &init_anon),
			    "pre-pressure residency before memory.max");

		/* Handshake with root parent to apply memory.max slightly above current. */
		unsigned char sig = 'R';

		check_owner(write_full_noexit(to_parent, &sig, 1) == 0, "send R to parent");
		check_owner(read_full_bounded(from_parent, &sig, 1, PARENT_IO_TIMEOUT_MS) == 1 &&
			    sig == 'G', "wait G from parent");

		struct bm256 after_limit_file = resident_bm(file);
		struct bm256 pre_write_diff = bm_andnot(&file_before, &after_limit_file);
		unsigned pre_write_evicted = bm_popcount(&pre_write_diff);

		/* Fault anonymous pressure pages one by one; stop immediately on reclaim. */
		uint64_t t0 = now_ns();
		uint64_t elapsed_ms = 0, pressure_ns = 0;
		unsigned pages_written = 0;
		int triggered = 0;

		while (press_cursor < PRESSURE_PAGES && pages_written < WAVE_PRESSURE_BUDGET) {
			((volatile unsigned char *)pressure)[(size_t)press_cursor * PAGE] =
				pressure_tag(press_cursor);
			press_cursor++;
			pages_written++;

			struct bm256 cur_file = resident_bm(file);

			if (!bm_eq(&cur_file, &file_before) || lr_poll_readable(&lr)) {
				triggered = 1;
				pressure_ns = now_ns() - t0;
				elapsed_ms = pressure_ns / UINT64_C(1000000);
				break;
			}
			elapsed_ms = (now_ns() - t0) / UINT64_C(1000000);
			if (elapsed_ms >= TRIGGER_TIMEOUT_MS)
				break;
		}

		/* Tell root parent immediately to snapshot counters and lift memory.max. */
		sig = 'D';
		check_owner(write_full_noexit(to_parent, &sig, 1) == 0, "send D to parent");

		struct cg_snapshot cg;

		check_owner(read_full_bounded(from_parent, &cg, sizeof(cg),
					      PARENT_IO_TIMEOUT_MS) == 1,
			    "read cg_snapshot from parent");

		struct bm256 file_after = resident_bm(file);
		struct bm256 anon_after = anon_resident(anon);

		if (getenv("UPAGER_TIE_SEED"))
			printf("ACCESS_PRESSURE wave=%u pressure_ns=%" PRIu64 "\n", w + 1, pressure_ns);
		/* Read DONE line from upager-ringd. */
		lrc = lr_read_line(&lr, line, sizeof(line), DAEMON_LINE_TIMEOUT_MS);
		check_owner(lrc == 1, "read DONE from daemon");
		printf("MGLRU_RINGD_%s\n", line);
		fflush(stdout);

		char done_status[32] = "", done_slots[512] = "", done_reason[32] = "", extra = 0;
		int done_code = -999;
		uint64_t done_epoch = 0;
		unsigned done_count = 0, done_iso = 0, done_po = 0, done_rec = 0, done_recent = 0;
		unsigned done_confirmed = 0, done_rejected = 0;
		int dm = sscanf(line,
				"DONE status=%31s code=%d epoch=%" SCNu64 " count=%u slots=%511s"
				" isolated=0x%x pageout=0x%x reclaimed=0x%x recent=0x%x"
				" confirmed=%u rejected=%u reason=%31s%c",
				done_status, &done_code, &done_epoch, &done_count, done_slots,
				&done_iso, &done_po, &done_rec, &done_recent,
				&done_confirmed, &done_rejected, done_reason, &extra);

		struct bm256 reclaimed_bm;

		bm_zero(&reclaimed_bm);
		if (dm == 12 && done_code == 0 && done_count == UP_MGLRU_BATCH &&
		    !strcmp(done_slots, arm_slots)) {
			for (unsigned i = 0; i < done_count; i++) {
				if (done_rec & (1U << i))
					bm_set(&reclaimed_bm, slot_indices[i]);
			}
		}

		struct bm256 file_evicted = bm_andnot(&file_before, &file_after);
		struct bm256 anon_evicted = bm_andnot(&anon_before, &anon_after);
		struct bm256 cold_evicted_bm = bm_and(&file_evicted, &cold_mask);
		struct bm256 hot_evicted_bm = bm_and(&file_evicted, &hot_mask);
		struct bm256 extra_evicted_bm = bm_andnot(&file_evicted, &reclaimed_bm);
		struct bm256 missed_reclaimed_bm = bm_andnot(&reclaimed_bm, &file_evicted);

		unsigned iso_cnt = (dm == 12 && done_code == 0) ?
				   (unsigned)__builtin_popcount(done_iso) : 0;
		unsigned rec_cnt = (dm == 12 && done_code == 0) ?
				   (unsigned)__builtin_popcount(done_rec) : 0;
		unsigned evicted_cnt = bm_popcount(&file_evicted);
		unsigned cold_evicted_cnt = bm_popcount(&cold_evicted_bm);
		unsigned hot_evicted_cnt = bm_popcount(&hot_evicted_bm);
		unsigned anon_evicted_cnt = bm_popcount(&anon_evicted);
		unsigned extra_evicted_cnt = bm_popcount(&extra_evicted_bm);
		unsigned missed_reclaimed_cnt = bm_popcount(&missed_reclaimed_bm);
		int exact_match = bm_eq(&file_evicted, &reclaimed_bm) &&
				  bm_eq(&reclaimed_bm, &pending_nom_bm);

		long bg_scan = (long)cg.pgscan - (long)cg.pgscan_direct;
		long bg_steal = (long)cg.pgsteal - (long)cg.pgsteal_direct;
		long scan_extra = (long)cg.pgscan - (long)iso_cnt;
		long steal_extra = (long)cg.pgsteal - (long)rec_cnt;

		char nom_hex[65], rec_hex[65], ev_hex[65];

		bm_fmt(&pending_nom_bm, nom_hex);
		bm_fmt(&reclaimed_bm, rec_hex);
		bm_fmt(&file_evicted, ev_hex);

		printf("MGLRU_RINGD_WAVE wave=%u epoch=%" PRIu64 " samples_seen=%" PRIu64
		       " hot_touches=%" PRIu64 " pre_arm_evicted=%u pre_write_evicted=%u"
		       " triggered=%d pages_written=%u elapsed_ms=%" PRIu64
		       " iso_cnt=%u rec_cnt=%u exact_match=%d evicted_cnt=%u"
		       " cold_evicted=%u hot_evicted=%u anon_evicted=%u"
		       " extra_evicted=%u missed_reclaimed=%u"
		       " nominated=%s reclaimed_bm=%s file_evicted=%s\n",
		       wave_num, arm_epoch, total_samples, hot_touches,
		       pre_arm_evicted, pre_write_evicted, triggered,
		       pages_written, elapsed_ms, iso_cnt, rec_cnt, exact_match,
		       evicted_cnt, cold_evicted_cnt, hot_evicted_cnt, anon_evicted_cnt,
		       extra_evicted_cnt, missed_reclaimed_cnt,
		       nom_hex, rec_hex, ev_hex);
		printf("MGLRU_RINGD_MEMCG wave=%u cur_before=%lu limit=%lu cur_after=%lu"
		       " setup_max=%lu setup_steal=%lu max_events=%lu oom=%lu oom_kill=%lu"
		       " pgscan=%lu pgsteal=%lu pgscan_direct=%lu pgsteal_direct=%lu"
		       " bg_scan=%ld bg_steal=%ld scan_extra=%ld steal_extra=%ld\n",
		       wave_num, cg.cur_before, cg.limit, cg.cur_after,
		       cg.setup_max_delta, cg.setup_steal_delta, cg.max_delta,
		       cg.oom_total, cg.oom_kill_total,
		       cg.pgscan, cg.pgsteal, cg.pgscan_direct, cg.pgsteal_direct,
		       bg_scan, bg_steal, scan_extra, steal_extra);
		fflush(stdout);

		int wave_ok = (dm == 12) &&
			      !strcmp(done_status, "ok") && done_code == 0 &&
			      done_epoch == arm_epoch && done_count == UP_MGLRU_BATCH &&
			      !strcmp(done_slots, arm_slots) &&
			      !strcmp(done_reason, "charge") &&
			      done_iso == 0xffffffffU && done_rec == 0xffffffffU &&
			      done_po == 0 && done_recent == 0 &&
			      done_confirmed == UP_MGLRU_BATCH && done_rejected == 0 &&
			      pre_arm_evicted == 0 && pre_write_evicted == 0 &&
			      triggered == 1 && pages_written > 0 &&
			      pages_written <= WAVE_PRESSURE_BUDGET &&
			      elapsed_ms < TRIGGER_TIMEOUT_MS &&
			      exact_match && evicted_cnt == UP_MGLRU_BATCH &&
			      cold_evicted_cnt == UP_MGLRU_BATCH &&
			      hot_evicted_cnt == 0 && anon_evicted_cnt == 0 &&
			      extra_evicted_cnt == 0 && missed_reclaimed_cnt == 0 &&
			      cg.setup_max_delta == 0 && cg.setup_steal_delta == 0 &&
			      cg.max_delta >= 1 && cg.oom_total == 0 &&
			      cg.oom_kill_total == 0 &&
			      cg.pgsteal == UP_MGLRU_BATCH &&
			      cg.pgsteal_direct == UP_MGLRU_BATCH &&
			      bg_scan == 0 && bg_steal == 0 && steal_extra == 0 &&
			      cg.pgscan >= cg.pgsteal && scan_extra >= 0;

		if (!wave_ok) {
			all_waves_ok = 0;
			fail_verify("strict wave verification mismatch");
		}

		wave_evicted_bm[w] = file_evicted;
		total_evicted_bm = bm_or(&total_evicted_bm, &file_evicted);
		total_confirmed += done_confirmed;
		total_pgscan += cg.pgscan;
		total_pgsteal += cg.pgsteal;
		total_scan_extra += scan_extra;
		total_steal_extra += steal_extra;
		last_oom = cg.oom_total;
		last_oom_kill = cg.oom_kill_total;
	}

	/* Notify root parent that all pressure waves are done. */
	unsigned char qsig = 'Q';

	check_owner(write_full_noexit(to_parent, &qsig, 1) == 0, "send Q to parent");

	/* Read daemon EXIT line (--max-dones=2 bounded exit) and confirm clean EOF. */
	lrc = lr_read_line(&lr, line, sizeof(line), DAEMON_LINE_TIMEOUT_MS);
	check_owner(lrc == 1, "read EXIT from daemon");
	printf("MGLRU_RINGD_%s\n", line);
	fflush(stdout);

	char ex_status[32] = "", ex_reason[32] = "", extra = 0;
	uint64_t ex_samples = 0, ex_armed = 0, ex_dones = 0, ex_canceled = 0;
	uint64_t ex_confirmed = 0, ex_rejected = 0, ex_resets = 0, ex_resyncs = 0;
	uint64_t ex_empty_wakeups = 0;
	int em = sscanf(line,
			"EXIT status=%31s reason=%31s samples=%" SCNu64 " armed=%" SCNu64
			" dones=%" SCNu64 " canceled=%" SCNu64 " confirmed=%" SCNu64
			" rejected=%" SCNu64 " resets=%" SCNu64 " resyncs=%" SCNu64
			" empty_wakeups=%" SCNu64 "%c",
			ex_status, ex_reason, &ex_samples, &ex_armed, &ex_dones,
			&ex_canceled, &ex_confirmed, &ex_rejected, &ex_resets,
			&ex_resyncs, &ex_empty_wakeups, &extra);

	char trailing[64];
	int eof_clean = (lr_read_line(&lr, trailing, sizeof(trailing),
				      DAEMON_LINE_TIMEOUT_MS) == 0) ? 1 : 0;

	int daemon_st = 0;
	bool reaped = waitpid_bounded(g_daemon_pid, &daemon_st, DAEMON_STOP_TIMEOUT_MS);

	if (!reaped)
		terminate_daemon_bounded();
	else
		g_daemon_pid = -1;
	int daemon_rc = (reaped && WIFEXITED(daemon_st)) ? WEXITSTATUS(daemon_st) : -1;

	close(lr.fd);
	g_daemon_out_fd = -1;

	/* Verify final pre-readback residency across both waves before refaulting. */
	struct bm256 pre_rb_file = resident_bm(file);
	struct bm256 pre_rb_anon = anon_resident(anon);
	struct bm256 expected_final_file = bm_andnot(&full_bm, &total_evicted_bm);
	int final_res_ok = bm_eq(&pre_rb_file, &expected_final_file) &&
			   bm_eq(&pre_rb_anon, &init_anon);

	struct bm256 overlap_bm = bm_and(&wave_evicted_bm[0], &wave_evicted_bm[1]);
	int waves_disjoint = bm_is_zero(&overlap_bm) ? 1 : 0;

	/* Attribute demand readback to the exact set missing from each wave.
	 * MADV_RANDOM keeps another wave's pages out of the readahead. */
	if (getenv("UPAGER_TIE_SEED")) {
		for (unsigned w = 0; w < 2; w++) {
			struct bm256 before = resident_bm(file);
			struct bm256 lost = bm_andnot(&wave_evicted_bm[w], &before);
			uint64_t start = now_ns();

			check_owner(bm_eq(&lost, &wave_evicted_bm[w]), "missing before refault");
			for (unsigned p = 0; p < TEST_PAGES; p++) {
				size_t off = (size_t)p * PAGE;

				if (bm_test(&lost, p))
					check_owner(((volatile unsigned char *)file)[off] ==
						    tag(file_offset + off), "refault data");
			}
			uint64_t elapsed = now_ns() - start;
			struct bm256 after = resident_bm(file);
			struct bm256 gained = bm_andnot(&after, &before);
			char hex[65];

			check_owner(bm_eq(&gained, &lost), "unexpected refault pages");
			bm_fmt(&gained, hex);
			printf("ACCESS_REFAULT wave=%u refault=%u mask=%s readback_ns=%" PRIu64
			       "\n", w + 1, bm_popcount(&gained), hex, elapsed);
		}
	}

	/* Full byte-by-byte readback verification of anon, file, and pressure pages. */
	int data_ok = 1;

	for (size_t i = 0; i < TEST_LEN; i++) {
		if ((anon && anon[i] != tag(i)) || file[i] != tag(file_offset + i)) {
			data_ok = 0;
			break;
		}
	}
	int pressure_ok = 1;

	for (unsigned p = 0; p < press_cursor; p++) {
		if (pressure[(size_t)p * PAGE] != pressure_tag(p)) {
			pressure_ok = 0;
			break;
		}
	}
	struct bm256 post_file = resident_bm(file);
	struct bm256 post_anon = anon_resident(anon);
	int post_resident = bm_eq(&post_file, &full_bm) && bm_eq(&post_anon, &init_anon);

	struct bm256 total_cold_bm = bm_and(&total_evicted_bm, &cold_mask);
	struct bm256 total_hot_bm = bm_and(&total_evicted_bm, &hot_mask);
	unsigned total_evicted_cnt = bm_popcount(&total_evicted_bm);
	unsigned total_cold_cnt = bm_popcount(&total_cold_bm);
	unsigned total_hot_cnt = bm_popcount(&total_hot_bm);
	struct bm256 lost_anon = bm_andnot(&init_anon, &pre_rb_anon);
	unsigned total_anon_cnt = bm_popcount(&lost_anon);

	char cold_hex[65], hot_hex[65], tot_ev_hex[65];

	bm_fmt(&cold_mask, cold_hex);
	bm_fmt(&hot_mask, hot_hex);
	bm_fmt(&total_evicted_bm, tot_ev_hex);

	printf("MGLRU_RINGD_SUMMARY mode=%s waves=%u daemon_rc=%d eof_clean=%d"
	       " max_nr_gens=%u samples=%" PRIu64 " hot_touches=%" PRIu64
	       " total_confirmed=%" PRIu64 " total_evicted=%u total_cold_evicted=%u"
	       " total_hot_evicted=%u total_anon_evicted=%u waves_disjoint=%d"
	       " total_pgscan=%lu total_pgsteal=%lu total_scan_extra=%ld"
	       " total_steal_extra=%ld cold_mask=%s hot_mask=%s total_evicted_bm=%s"
	       " data_ok=%d pressure_ok=%d post_resident=%d oom=%lu oom_kill=%lu\n",
	       mode, (unsigned)WAVES, daemon_rc, eof_clean, max_nr_gens,
	       total_samples, hot_touches, total_confirmed,
	       total_evicted_cnt, total_cold_cnt, total_hot_cnt, total_anon_cnt,
	       waves_disjoint, total_pgscan, total_pgsteal,
	       total_scan_extra, total_steal_extra,
	       cold_hex, hot_hex, tot_ev_hex,
	       data_ok, pressure_ok, post_resident, last_oom, last_oom_kill);
	fflush(stdout);

	int exit_ok = (em == 11) &&
		      !strcmp(ex_status, "ok") &&
		      !strcmp(ex_reason, "max_dones") &&
		      ex_samples == total_samples && total_samples >= 4 &&
		      ex_armed == WAVES && ex_dones == WAVES &&
		      ex_canceled == 0 &&
		      ex_confirmed == total_confirmed &&
		      total_confirmed == (uint64_t)(WAVES * UP_MGLRU_BATCH) &&
		      ex_rejected == 0 && ex_resets == 0 && ex_resyncs == 0 &&
		      ex_empty_wakeups <= 64;

	int ok = all_waves_ok && exit_ok && daemon_rc == 0 && eof_clean == 1 &&
		 max_nr_gens == 4 && hot_touches == total_samples &&
		 final_res_ok && waves_disjoint == 1 &&
		 total_evicted_cnt == WAVES * UP_MGLRU_BATCH &&
		 total_cold_cnt == WAVES * UP_MGLRU_BATCH &&
		 total_hot_cnt == 0 && total_anon_cnt == 0 &&
		 total_pgsteal == (unsigned long)(WAVES * UP_MGLRU_BATCH) &&
		 total_steal_extra == 0 && total_scan_extra >= 0 &&
		 data_ok && pressure_ok && post_resident &&
		 last_oom == 0 && last_oom_kill == 0;

	if (rfd >= 0)
		close(rfd);
	munmap(file, TEST_LEN);
	if (anon_guard)
		munmap(anon_guard, anon_guard_len);
	munmap(press_guard, press_guard_len);
	if (scratch)
		munmap(scratch, PAGE);
	close(disk);
	if (ctl >= 0)
		close(ctl);

	if (!ok) {
		fprintf(stderr, "mglru-ringd-fixture FAIL: summary/exit verification mismatch\n");
		fflush(stderr);
		return 1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc != 2 || (strcmp(argv[1], "mglru-ringd-cold0") != 0 &&
			  strcmp(argv[1], "mglru-ringd-cold1") != 0)) {
		fprintf(stderr, "usage: mglru-ringd-fixture mglru-ringd-cold0|mglru-ringd-cold1\n");
		return 2;
	}
	signal(SIGPIPE, SIG_IGN);

	const char *mode = argv[1];
	int cold1 = !strcmp(mode, "mglru-ringd-cold1");
	const char *variant = getenv("UPAGER_REGULAR_FILE");
	const char *seed = getenv("UPAGER_TIE_SEED");
	bool regular = variant && !strcmp(variant, "1");

	if (variant && strcmp(variant, "0") && !regular) {
		fprintf(stderr, "UPAGER_REGULAR_FILE must be 0 or 1\n");
		return 2;
	}
	if (regular && (!seed || !*seed || getenv("UPAGER_ACCESS_FEED"))) {
		fprintf(stderr, "regular file requires UPAGER_TIE_SEED and no UPAGER_ACCESS_FEED\n");
		return 2;
	}

	/* Root supervisor parent stays in 0::/ to manage cgroup limits and stats. */
	int c2p[2], p2c[2];

	if (pipe2(c2p, O_CLOEXEC) != 0 || pipe2(p2c, O_CLOEXEC) != 0) {
		perror("pipes");
		return 2;
	}

	pid_t child = fork();

	if (child < 0) {
		perror("fork owner");
		return 2;
	}
	if (!child) {
		close(c2p[0]);
		close(p2c[1]);
		_exit(run_owner_child(mode, cold1, c2p[1], p2c[0], regular));
	}
	close(c2p[1]);
	close(p2c[0]);

	bool limit_active = false;
	int parent_err = 0;

	for (;;) {
		unsigned char sig = 0;
		int r = read_full_bounded(c2p[0], &sig, 1, PARENT_IO_TIMEOUT_MS);

		if (r <= 0) {
			parent_err = 1;
			break;
		}
		if (sig == 'Q')
			break;
		if (sig != 'R') {
			parent_err = 1;
			break;
		}

		struct cg_snapshot cg;
		unsigned long max0 = 0, scan0 = 0, steal0 = 0, dscan0 = 0, dsteal0 = 0;
		unsigned long max1 = 0, steal1 = 0;

		memset(&cg, 0, sizeof(cg));
		if (read_u64_file_noexit(CG "memory.current", &cg.cur_before) != 0 ||
		    counter_noexit(CG "memory.events", "max", &max0) != 0 ||
		    counter_noexit(CG "memory.stat", "pgscan", &scan0) != 0 ||
		    counter_noexit(CG "memory.stat", "pgsteal", &steal0) != 0 ||
		    counter_noexit(CG "memory.stat", "pgscan_direct", &dscan0) != 0 ||
		    counter_noexit(CG "memory.stat", "pgsteal_direct", &dsteal0) != 0) {
			parent_err = 1;
			break;
		}

		cg.limit = page_round_up(cg.cur_before) + (unsigned long)HEADROOM_PAGES * PAGE;
		char limit_buf[64];
		int ln = snprintf(limit_buf, sizeof(limit_buf), "%lu", cg.limit);

		if (ln <= 0 || (size_t)ln >= sizeof(limit_buf) ||
		    control_noexit(CG "memory.swap.max", "0") != 0 ||
		    control_noexit(CG "memory.max", limit_buf) != 0) {
			parent_err = 1;
			break;
		}
		limit_active = true;

		if (counter_noexit(CG "memory.events", "max", &max1) != 0 ||
		    counter_noexit(CG "memory.stat", "pgsteal", &steal1) != 0) {
			parent_err = 1;
			break;
		}
		cg.setup_max_delta = max1 - max0;
		cg.setup_steal_delta = steal1 - steal0;

		sig = 'G';
		if (write_full_noexit(p2c[1], &sig, 1) != 0) {
			parent_err = 1;
			break;
		}

		r = read_full_bounded(c2p[0], &sig, 1, PARENT_IO_TIMEOUT_MS);
		if (r <= 0 || sig != 'D') {
			parent_err = 1;
			break;
		}

		unsigned long max2 = 0, scan2 = 0, steal2 = 0, dscan2 = 0, dsteal2 = 0;

		if ((getenv("UPAGER_ROTATE") && rotate_stats(steal0)) ||
		    read_u64_file_noexit(CG "memory.current", &cg.cur_after) != 0 ||
		    counter_noexit(CG "memory.events", "max", &max2) != 0 ||
		    counter_noexit(CG "memory.events", "oom", &cg.oom_total) != 0 ||
		    counter_noexit(CG "memory.events", "oom_kill", &cg.oom_kill_total) != 0 ||
		    counter_noexit(CG "memory.stat", "pgscan", &scan2) != 0 ||
		    counter_noexit(CG "memory.stat", "pgsteal", &steal2) != 0 ||
		    counter_noexit(CG "memory.stat", "pgscan_direct", &dscan2) != 0 ||
		    counter_noexit(CG "memory.stat", "pgsteal_direct", &dsteal2) != 0) {
			parent_err = 1;
			break;
		}
		cg.max_delta = max2 - max0;
		cg.pgscan = scan2 - scan0;
		cg.pgsteal = steal2 - steal0;
		cg.pgscan_direct = dscan2 - dscan0;
		cg.pgsteal_direct = dsteal2 - dsteal0;

		if (control_noexit(CG "memory.max", "max") != 0 ||
		    control_noexit(CG "memory.swap.max", "max") != 0) {
			parent_err = 1;
			break;
		}
		limit_active = false;

		if (write_full_noexit(p2c[1], &cg, sizeof(cg)) != 0) {
			parent_err = 1;
			break;
		}
	}

	if (limit_active) {
		(void)control_noexit(CG "memory.max", "max");
		(void)control_noexit(CG "memory.swap.max", "max");
	}
	close(c2p[0]);
	close(p2c[1]);

	int status = 0;

	if (!waitpid_bounded(child, &status, PARENT_IO_TIMEOUT_MS)) {
		(void)kill(child, SIGKILL);
		(void)waitpid(child, &status, 0);
		return 2;
	}
	if (WIFEXITED(status) && WEXITSTATUS(status) != 0)
		return WEXITSTATUS(status);
	if (!WIFEXITED(status) || parent_err)
		return 2;
	for (unsigned int i = 0; i < rotate_count; i++)
		fputs(rotate_report[i], stderr);
	return 0;
}
