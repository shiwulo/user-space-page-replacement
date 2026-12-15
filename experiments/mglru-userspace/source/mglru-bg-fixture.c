// SPDX-License-Identifier: GPL-2.0
/*
 * Disposable KVM guest test for standalone resident /bin/upager-ringd in
 * --mode bg (UP_RING_ARM_BG) consumed by attributable kswapd background
 * reclaim (mglru-bg-cold0 / mglru-bg-cold1).
 *
 * Strict safety & isolation:
 * - Enforces a double /proc/cmdline token guard (upager_lab_driver=1 AND
 *   upager_pressure_guest=1) before opening any device, touching cgroups or
 *   allocating filler memory, guaranteeing it never pressures a host machine.
 * - Root supervisor (0::/) drives cgroup limits and DMA32 watermark pressure.
 * - Non-root workload owner (0::/pagerlab) populates 7936 unmapped tail cache
 *   pages on /dev/vdb (providing sufficient node/memcg LRU_INACTIVE_FILE scan
 *   budget for kswapd without overlapping the registered VMA range), maps and
 *   registers 256 anon + 256 clean /dev/vdb test pages, opens ring_fd, spawns
 *   /bin/upager-ringd --mode bg in root cgroup (0::/), and closes its own
 *   ring_fd before daemon execution.
 * - Wave 1 (negative control): triggers real memory.max direct charge reclaim
 *   while ARM_BG is armed and verifies direct charge does NOT consume ARM_BG
 *   (daemon actively cancels on hold timeout with -ECANCELED, confirmed=0).
 * - Wave 2 (positive kswapd trigger): pre-locks DMA32 free memory above the
 *   scale=10 high watermark with zero reclaim, raises watermark_scale_factor
 *   to 145 after ARMED + hot-half touch to wake kswapd0 with zero direct
 *   reclaim, verifies kswapd consumes ARM_BG (reason=kswapd), cross-checks
 *   nominated/reclaimed slots against mincore residency, accounts native
 *   extra kswapd reclaim honestly, and verifies byte-for-byte readback.
 * - Never prints or logs any raw VA, PA, PFN or swap entry.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/upager_batch.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef UP_RING_ARM_BG
#define UP_RING_ARM_BG _IO(0xb7, 121)
#endif

#define CG "/sys/fs/cgroup/pagerlab/"
#define ROOT_CG "/sys/fs/cgroup/"

enum {
	PAGE = 4096,
	VDB_TOTAL_PAGES = 8192,
	TEST_PAGES = 256,
	HALF_PAGES = 128,
	TAIL_CACHE_PAGES = VDB_TOTAL_PAGES - TEST_PAGES,
	TEST_LEN = TEST_PAGES * PAGE,
	NEG_PRESS_PAGES = 48,
	NEG_PRESS_LEN = NEG_PRESS_PAGES * PAGE,
	NEG_HEADROOM_PAGES = 8,
	DAEMON_RING_FD = 3,
	MIN_SAFE_FD = 16,
	RINGD_INTERVAL_MS = 200,
	RINGD_HOLD_MS = 1800,
	RINGD_MAX_DONES = 2,
	WMARK_SCALE_IDLE = 10,
	WMARK_SCALE_TRIG = 145,
	DAEMON_LINE_TIMEOUT_MS = 10000,
	PARENT_IO_TIMEOUT_MS = 20000,
	DAEMON_STOP_TIMEOUT_MS = 4000,
	MAX_SAMPLES_PER_PHASE = 20,
};

struct bm256 {
	uint64_t w[4];
};

struct neg_reply {
	unsigned long cur_before;
	unsigned long limit;
	unsigned long cur_after;
	unsigned long max_delta;
	unsigned long pgscan;
	unsigned long pgsteal;
	unsigned long pgscan_direct;
	unsigned long pgsteal_direct;
	unsigned long oom_total;
	unsigned long oom_kill_total;
};

struct zone_sample {
	long free_pages;
	long min_pages;
	long low_pages;
	long high_pages;
	long managed_pages;
};

struct bg_reply {
	struct zone_sample pre_zone;
	size_t filler_bytes;
	unsigned long pre_bg_delta;
	unsigned long pre_direct_delta;
	long start_free;
	struct zone_sample trig_zone;
	struct zone_sample end_zone;
	int stable;
	unsigned long cur_before;
	unsigned long cur_after;
	unsigned long max_delta;
	unsigned long oom_total;
	unsigned long oom_kill_total;
	unsigned long cg_pgscan;
	unsigned long cg_pgsteal;
	unsigned long cg_pgscan_direct;
	unsigned long cg_pgsteal_direct;
	unsigned long global_kswapd_scan;
	unsigned long global_direct_scan;
	unsigned long global_direct_steal;
};

struct line_reader {
	int fd;
	char buf[4096];
	size_t len;
	bool eof;
};

/* Staged output buffer in guest memory, flushed once at exit. */
static FILE *g_stage_fp;
static char *g_stage_buf;
static size_t g_stage_len;
static pid_t g_daemon_pid = -1;
static int g_daemon_out_fd = -1;

static void stage_init(void)
{
	g_stage_fp = open_memstream(&g_stage_buf, &g_stage_len);
	if (!g_stage_fp) {
		perror("open_memstream");
		_exit(2);
	}
}

static void stage_flush(void)
{
	if (g_stage_fp) {
		fflush(g_stage_fp);
		if (g_stage_buf && g_stage_len > 0) {
			(void)!fwrite(g_stage_buf, 1, g_stage_len, stdout);
			fflush(stdout);
		}
		fclose(g_stage_fp);
		g_stage_fp = NULL;
	}
	free(g_stage_buf);
	g_stage_buf = NULL;
	g_stage_len = 0;
}

__attribute__((format(printf, 1, 2)))
static void outf(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	if (g_stage_fp) {
		vfprintf(g_stage_fp, fmt, ap);
		fflush(g_stage_fp);
	} else {
		vprintf(fmt, ap);
		fflush(stdout);
	}
	va_end(ap);
}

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
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 10000000L };
		pid_t r = waitpid(pid, status_out, WNOHANG);

		if (r == pid)
			return true;
		if (r < 0 && errno != EINTR)
			return false;
		if (now_ns() >= deadline)
			return false;
		drain_fd_nonblock(g_daemon_out_fd);
		(void)nanosleep(&ts, NULL);
	}
}

static void kill_daemon_cleanup(void)
{
	int st = 0;

	if (g_daemon_pid <= 0)
		return;
	(void)kill(g_daemon_pid, SIGTERM);
	if (!waitpid_bounded(g_daemon_pid, &st, 1000)) {
		(void)kill(g_daemon_pid, SIGKILL);
		(void)waitpid(g_daemon_pid, &st, 0);
	}
	g_daemon_pid = -1;
}

static void fail_owner(const char *what, int code)
{
	outf("MGLRU_BG_FAIL reason=%s errno=%d\n", what, errno);
	kill_daemon_cleanup();
	stage_flush();
	_exit(code);
}

static void check_owner(bool ok, const char *what)
{
	if (!ok)
		fail_owner(what, 2);
}

/* Require exact whitespace-delimited token in /proc/cmdline. */
static bool cmdline_has_token(const char *cmdline, const char *tok)
{
	size_t n = strlen(tok);
	const char *p = cmdline;

	while ((p = strstr(p, tok)) != NULL) {
		bool left_ok = (p == cmdline) || p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\n';
		char c = p[n];
		bool right_ok = (c == '\0' || c == ' ' || c == '\t' || c == '\n');

		if (left_ok && right_ok)
			return true;
		p += n;
	}
	return false;
}

static bool verify_disposable_guest_guard(void)
{
	char cmdline[2048];
	FILE *f = fopen("/proc/cmdline", "r");

	if (!f)
		return false;
	if (!fgets(cmdline, sizeof(cmdline), f)) {
		fclose(f);
		return false;
	}
	fclose(f);
	return cmdline_has_token(cmdline, "upager_lab_driver=1") &&
	       cmdline_has_token(cmdline, "upager_pressure_guest=1");
}

static int control_noexit(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	size_t len = strlen(value);

	if (fd < 0)
		return -1;
	ssize_t w = write(fd, value, len);
	int saved = errno;

	close(fd);
	errno = saved;
	return w == (ssize_t)len ? 0 : -1;
}

static int read_u64_file_noexit(const char *path, unsigned long *out)
{
	FILE *f = fopen(path, "r");
	int ok;

	if (!f)
		return -1;
	ok = fscanf(f, "%lu", out);
	fclose(f);
	return ok == 1 ? 0 : -1;
}

static int read_hex_or_dec_noexit(const char *path, unsigned long *out)
{
	FILE *f = fopen(path, "r");
	char buf[64];

	if (!f)
		return -1;
	if (!fgets(buf, sizeof(buf), f)) {
		fclose(f);
		return -1;
	}
	fclose(f);
	errno = 0;
	*out = strtoul(buf, NULL, 0);
	return errno == 0 ? 0 : -1;
}

static int counter_noexit(const char *path, const char *key, unsigned long *out)
{
	FILE *f = fopen(path, "r");
	char name[128];
	unsigned long val = 0;

	if (!f)
		return -1;
	while (fscanf(f, "%127s %lu", name, &val) == 2) {
		if (!strcmp(name, key)) {
			fclose(f);
			*out = val;
			return 0;
		}
	}
	fclose(f);
	return -1;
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

static unsigned char vdb_tag(size_t byte_off)
{
	return (unsigned char)(1 + (byte_off / PAGE * 13 + byte_off / 251) % 251);
}

static unsigned char anon_tag(size_t byte_off)
{
	return (unsigned char)(1 + ((byte_off / PAGE * 29 + byte_off / 197 + 7) % 251));
}

static unsigned char neg_tag(unsigned p)
{
	return (unsigned char)(0x3c ^ ((p * 41U + 19U) & 0xffU));
}

/* 256-bit bitmap helpers for exact page-level mincore & nomination checks. */
static void bm_zero(struct bm256 *b)
{
	memset(b, 0, sizeof(*b));
}

static void bm_set(struct bm256 *b, unsigned idx)
{
	check_owner(idx < TEST_PAGES, "bm_set_range");
	b->w[idx / 64] |= UINT64_C(1) << (idx % 64);
}

static bool bm_test(const struct bm256 *b, unsigned idx)
{
	check_owner(idx < TEST_PAGES, "bm_test_range");
	return (b->w[idx / 64] & (UINT64_C(1) << (idx % 64))) != 0;
}

static struct bm256 bm_all(void)
{
	struct bm256 b;

	for (int i = 0; i < 4; i++)
		b.w[i] = UINT64_MAX;
	return b;
}

static struct bm256 bm_half(int high_half)
{
	struct bm256 b;

	bm_zero(&b);
	if (high_half) {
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
	struct bm256 b;

	for (int i = 0; i < 4; i++)
		b.w[i] = ~a->w[i];
	return b;
}

static struct bm256 bm_and(const struct bm256 *a, const struct bm256 *b)
{
	struct bm256 r;

	for (int i = 0; i < 4; i++)
		r.w[i] = a->w[i] & b->w[i];
	return r;
}

static struct bm256 bm_andnot(const struct bm256 *a, const struct bm256 *b)
{
	struct bm256 r;

	for (int i = 0; i < 4; i++)
		r.w[i] = a->w[i] & ~b->w[i];
	return r;
}

static bool bm_eq(const struct bm256 *a, const struct bm256 *b)
{
	return memcmp(a->w, b->w, sizeof(a->w)) == 0;
}

static unsigned bm_popcount(const struct bm256 *a)
{
	unsigned n = 0;

	for (int i = 0; i < 4; i++)
		n += (unsigned)__builtin_popcountll(a->w[i]);
	return n;
}

static void bm_fmt(const struct bm256 *a, char out[65])
{
	snprintf(out, 65, "%016" PRIx64 "%016" PRIx64 "%016" PRIx64 "%016" PRIx64,
		 a->w[3], a->w[2], a->w[1], a->w[0]);
}

static struct bm256 resident_bm(void *addr)
{
	unsigned char vec[TEST_PAGES];
	struct bm256 b;

	check_owner(mincore(addr, TEST_LEN, vec) == 0, "mincore");
	bm_zero(&b);
	for (unsigned i = 0; i < TEST_PAGES; i++) {
		if (vec[i] & 1)
			bm_set(&b, i);
	}
	return b;
}

static unsigned char *alloc_guarded_anon(size_t len, void **base_out, size_t *total_out)
{
	size_t total = len + 2 * PAGE;
	unsigned char *base = mmap(NULL, total, PROT_NONE,
				   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	check_owner(base != MAP_FAILED, "mmap_anon_guard");
	unsigned char *body = mmap(base + PAGE, len, PROT_READ | PROT_WRITE,
				   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);

	check_owner(body == base + PAGE, "mmap_anon_body");
	(void)madvise(body, len, MADV_NOHUGEPAGE);
	*base_out = base;
	*total_out = total;
	return body;
}

static unsigned char *map_file_guarded(int disk, size_t len, void **base_out, size_t *total_out)
{
	size_t total = len + 2 * PAGE;
	unsigned char *base = mmap(NULL, total, PROT_NONE,
				   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	check_owner(base != MAP_FAILED, "mmap_file_guard");
	unsigned char *body = mmap(base + PAGE, len, PROT_READ,
				   MAP_SHARED | MAP_FIXED, disk, 0);

	check_owner(body == base + PAGE, "mmap_file_body");
	*base_out = base;
	*total_out = total;
	return body;
}

static void touch_file_range(const unsigned char *file, unsigned start_pg, unsigned count_pg)
{
	volatile unsigned acc = 0;

	for (unsigned i = start_pg; i < start_pg + count_pg; i++)
		acc += file[(size_t)i * PAGE];
	(void)acc;
}

static bool pid_in_cg2(pid_t pid, const char *expected_suffix)
{
	char path[64], line[256];
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%d/cgroup", (int)pid);
	f = fopen(path, "r");
	if (!f)
		return false;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (!strncmp(line, "0::", 3) && !strcmp(line + 3, expected_suffix)) {
			fclose(f);
			return true;
		}
	}
	fclose(f);
	return false;
}

static void lr_init(struct line_reader *lr, int fd)
{
	memset(lr, 0, sizeof(*lr));
	lr->fd = fd;
}

static int lr_read_line(struct line_reader *lr, char *out, size_t cap, int timeout_ms)
{
	uint64_t deadline = now_ns() + (uint64_t)timeout_ms * UINT64_C(1000000);

	for (;;) {
		char *nl = memchr(lr->buf, '\n', lr->len);

		if (nl) {
			size_t n = (size_t)(nl - lr->buf);

			if (n >= cap)
				return -3;
			memcpy(out, lr->buf, n);
			out[n] = '\0';
			if (n > 0 && out[n - 1] == '\r')
				out[n - 1] = '\0';
			size_t consume = n + 1;

			memmove(lr->buf, lr->buf + consume, lr->len - consume);
			lr->len -= consume;
			return 1;
		}
		if (lr->eof)
			return 0;
		if (lr->len >= sizeof(lr->buf) - 1)
			return -3;

		uint64_t now = now_ns();

		if (now >= deadline)
			return -2;
		int rem_ms = (int)((deadline - now + UINT64_C(999999)) / UINT64_C(1000000));
		struct pollfd pfd = { .fd = lr->fd, .events = POLLIN, .revents = 0 };
		int pr = poll(&pfd, 1, rem_ms);

		if (pr < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (pr == 0)
			return -2;
		ssize_t r = read(lr->fd, lr->buf + lr->len, sizeof(lr->buf) - 1 - lr->len);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0) {
			lr->eof = true;
			if (lr->len == 0)
				return 0;
			return -3;
		}
		lr->len += (size_t)r;
	}
}

static int lift_fd_above(int fd, int min_fd)
{
	int nfd = fcntl(fd, F_DUPFD, min_fd);

	if (nfd < 0)
		_exit(126);
	if (fd >= min_fd)
		close(fd);
	return nfd;
}

static void spawn_bg_daemon(int *ring_fd_inout, struct line_reader *lr_out)
{
	int from_daemon[2], sync_pipe[2];
	int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);

	check_owner(devnull >= 0, "open_devnull");
	check_owner(pipe2(from_daemon, O_CLOEXEC) == 0, "pipe_from_daemon");
	check_owner(pipe2(sync_pipe, O_CLOEXEC) == 0, "pipe_sync");

	pid_t daemon = fork();

	check_owner(daemon >= 0, "fork_daemon");
	if (daemon == 0) {
		if (control_noexit(ROOT_CG "cgroup.procs", "0") != 0)
			_exit(125);

		cpu_set_t all_cpus;

		CPU_ZERO(&all_cpus);
		CPU_SET(0, &all_cpus);
		CPU_SET(1, &all_cpus);
		(void)sched_setaffinity(0, sizeof(all_cpus), &all_cpus);

		close(sync_pipe[1]);
		close(from_daemon[0]);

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
		    snprintf(dones_str, sizeof(dones_str), "%u", (unsigned)RINGD_MAX_DONES) <= 0)
			_exit(126);

		execl("/bin/upager-ringd", "upager-ringd",
		      "--ring-fd", ring_str,
		      "--interval-ms", int_str,
		      "--batch", batch_str,
		      "--swappiness", "0",
		      "--hold-ms", hold_str,
		      "--max-dones", dones_str,
		      "--mode", "bg",
		      (char *)NULL);
		perror("execl /bin/upager-ringd");
		_exit(127);
	}

	g_daemon_pid = daemon;
	g_daemon_out_fd = from_daemon[0];
	close(devnull);
	close(from_daemon[1]);
	close(sync_pipe[0]);
	check_owner(!close(*ring_fd_inout), "owner_close_ring_fd");
	*ring_fd_inout = -1;
	close(sync_pipe[1]);

	lr_init(lr_out, from_daemon[0]);
}

static bool parse_cold_slots(const char *slots_str, unsigned expected_cnt,
			     unsigned cold_start, unsigned indices_out[UP_MGLRU_BATCH],
			     struct bm256 *nom_bm_out)
{
	const char *p = slots_str;

	bm_zero(nom_bm_out);
	if (!strcmp(slots_str, "-"))
		return expected_cnt == 0;
	for (unsigned i = 0; i < expected_cnt; i++) {
		char *end = NULL;
		unsigned long sl;

		if (*p < '0' || *p > '9')
			return false;
		errno = 0;
		sl = strtoul(p, &end, 10);
		if (errno != 0 || end == p)
			return false;
		if (sl < UP_MGLRU_PAGES + cold_start ||
		    sl >= UP_MGLRU_PAGES + cold_start + HALF_PAGES)
			return false;
		unsigned idx = (unsigned)(sl - UP_MGLRU_PAGES);

		if (bm_test(nom_bm_out, idx))
			return false;
		bm_set(nom_bm_out, idx);
		indices_out[i] = idx;
		p = end;
		if (i + 1 < expected_cnt) {
			if (*p != ',')
				return false;
			p++;
		} else if (*p != '\0') {
			return false;
		}
	}
	return true;
}

static int run_owner_child(const char *mode, int cold1, int to_parent, int from_parent)
{
	unsigned cold_start = cold1 ? HALF_PAGES : 0;
	unsigned hot_start = cold1 ? 0 : HALF_PAGES;
	struct bm256 cold_mask = bm_half(cold1);
	struct bm256 hot_mask = bm_not(&cold_mask);
	struct bm256 full_bm = bm_all();
	cpu_set_t cpus;

	stage_init();
	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	check_owner(sched_setaffinity(0, sizeof(cpus), &cpus) == 0, "pin_cpu0");
	check_owner(control_noexit(CG "cgroup.procs", "0") == 0, "enter_pagerlab");

	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	int disk = open("/dev/vdb", O_RDONLY | O_CLOEXEC);

	check_owner(ctl >= 0 && disk >= 0, "open_ctl_vdb");

	/* 1. Populate 7936 unmapped tail /dev/vdb page-cache pages FIRST (reverse order
	 *    to avoid sequential readahead activation), placing them at the oldest end
	 *    of pagerlab's LRU_INACTIVE_FILE without overlapping registered VMAs. */
	for (int p = VDB_TOTAL_PAGES - 1; p >= TEST_PAGES; p--) {
		unsigned char b = 0;
		size_t off = (size_t)p * PAGE;

		check_owner(pread(disk, &b, 1, (off_t)off) == 1 && b == vdb_tag(off),
			    "pread_tail_cache");
	}

	/* 2. Map and fault 256 anon + 256 /dev/vdb test pages, plus untouched neg_press. */
	void *anon_guard = NULL, *file_guard = NULL, *neg_guard = NULL;
	size_t anon_guard_len = 0, file_guard_len = 0, neg_guard_len = 0;
	unsigned char *scratch = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
				      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	check_owner(scratch != MAP_FAILED, "mmap_scratch");
	*(volatile unsigned char *)scratch = 1;
	/* Drain tail-cache folio_batch before faulting mapped test pages so tail
	 * cache pages strictly precede mapped test pages on LRU_INACTIVE_FILE. */
	check_owner(madvise(scratch, PAGE, MADV_COLD) == 0, "drain_tail_lru_batch");

	unsigned char *anon = alloc_guarded_anon(TEST_LEN, &anon_guard, &anon_guard_len);
	unsigned char *file = map_file_guarded(disk, TEST_LEN, &file_guard, &file_guard_len);
	unsigned char *neg_press = alloc_guarded_anon(NEG_PRESS_LEN, &neg_guard, &neg_guard_len);

	for (size_t i = 0; i < TEST_LEN; i++)
		anon[i] = anon_tag(i);
	for (size_t i = 0; i < TEST_LEN; i++)
		check_owner(file[i] == vdb_tag(i), "initial_vdb_verify");
	check_owner(madvise(scratch, PAGE, MADV_COLD) == 0, "drain_test_lru_batch");

	struct bm256 init_anon_bm = resident_bm(anon);
	struct bm256 init_file_bm = resident_bm(file);

	check_owner(bm_eq(&init_anon_bm, &full_bm) &&
		    bm_eq(&init_file_bm, &full_bm), "initial_residency");

	unsigned long inact_file_b = 0, act_file_b = 0, init_scan = 0, init_steal = 0;

	check_owner(counter_noexit(CG "memory.stat", "inactive_file", &inact_file_b) == 0 &&
		    counter_noexit(CG "memory.stat", "active_file", &act_file_b) == 0 &&
		    counter_noexit(CG "memory.stat", "pgscan", &init_scan) == 0 &&
		    counter_noexit(CG "memory.stat", "pgsteal", &init_steal) == 0,
		    "initial_cg_stat");
	check_owner(inact_file_b >= (unsigned long)(VDB_TOTAL_PAGES - 64) * PAGE &&
		    init_scan == 0 && init_steal == 0, "initial_inactive_budget");

	/* 3. Register both 256-page ranges, ENABLE(0), open ring_fd, spawn upager-ringd --mode bg. */
	int reg_fd = ioctl(ctl, UP_PRE_REGION_CREATE);

	check_owner(reg_fd >= 0, "region_create");
	struct up_anon_region areg = { .start = (uintptr_t)anon, .pages = TEST_PAGES };
	struct up_anon_region freg = { .start = (uintptr_t)file, .pages = TEST_PAGES };
	uint32_t nid0 = 0;

	check_owner(ioctl(reg_fd, UP_PRE_REGION_SET, &areg) == 0, "region_set_anon");
	check_owner(ioctl(reg_fd, UP_PRE_REGION_FILE_SET, &freg) == 0, "region_set_file");
	check_owner(ioctl(reg_fd, UP_PRE_MGLRU_ENABLE, &nid0) == 0, "mglru_enable");

	int ring_fd = ioctl(reg_fd, UP_PRE_MGLRU_RING, 0UL);

	check_owner(ring_fd >= 0, "open_ring_fd");

	struct line_reader lr;

	spawn_bg_daemon(&ring_fd, &lr);

	char line[1024];
	int lrc = lr_read_line(&lr, line, sizeof(line), DAEMON_LINE_TIMEOUT_MS);

	check_owner(lrc == 1, "read_ready");
	outf("MGLRU_BG_%s\n", line);

	char expected_ready[256];

	snprintf(expected_ready, sizeof(expected_ready),
		 "READY status=ok window=4 ring_fd=%d interval_ms=%u hold_ms=%u "
		 "swappiness=0 batch=%u slots=%u mode=bg drain=0 drain_ms=0",
		 DAEMON_RING_FD, (unsigned)RINGD_INTERVAL_MS, (unsigned)RINGD_HOLD_MS,
		 (unsigned)UP_MGLRU_BATCH, (unsigned)(2U * UP_MGLRU_PAGES));
	if (strcmp(line, expected_ready) != 0)
		fail_owner("ready_mismatch", 1);

	bool owner_cg_ok = pid_in_cg2(getpid(), "/pagerlab");
	bool daemon_cg_ok = pid_in_cg2(g_daemon_pid, "/") && pid_in_cg2(getppid(), "/");
	int owner_ring_closed = (ring_fd == -1) ? 1 : 0;

	outf("MGLRU_BG_SETUP mode=%s pages=%u half=%u tail_cache_pages=%u batch=%u "
	     "owner_cg=%s daemon_cg=%s stdin_devnull=1 owner_ring_closed=%d "
	     "inactive_file_bytes=%lu active_file_bytes=%lu\n",
	     mode, (unsigned)TEST_PAGES, (unsigned)HALF_PAGES, (unsigned)TAIL_CACHE_PAGES,
	     (unsigned)UP_MGLRU_BATCH, owner_cg_ok ? "pagerlab" : "bad",
	     daemon_cg_ok ? "root" : "bad", owner_ring_closed,
	     inact_file_b, act_file_b);
	if (!owner_cg_ok || !daemon_cg_ok || !owner_ring_closed)
		fail_owner("cgroup_or_fd_separation", 1);

	uint64_t total_samples = 0, hot_touches = 0, last_epoch = 0;
	unsigned max_nr_gens = 0;

	/* =====================================================================
	 * Wave 1 (Negative Control): memory.max direct charge ignores ARM_BG.
	 * ===================================================================== */
	uint64_t w1_epoch = 0;
	unsigned w1_picks = 0;
	char w1_slots[512] = "";
	unsigned w1_indices[UP_MGLRU_BATCH];
	struct bm256 w1_nom_bm;
	unsigned w1_samples = 0;

	for (;;) {
		lrc = lr_read_line(&lr, line, sizeof(line), DAEMON_LINE_TIMEOUT_MS);
		check_owner(lrc == 1, "read_w1_sample_or_armed");
		outf("MGLRU_BG_%s\n", line);

		if (!strncmp(line, "SAMPLE ", 7)) {
			uint64_t s_idx = 0, ep = 0, max_s = 0, min_a = 0, min_f = 0;
			unsigned nid = 0, full = 0, ap = 0, fp = 0, apres = 0, fpres = 0;
			unsigned yg = 0, inv = 0, trk = 0, gap = 0, aged = 0, ng = 0, pk = 0;
			char st[32] = "", sl_s[512] = "", upm[32] = "";
			int err_no = -1;
			int m = sscanf(line,
				       "SAMPLE status=%31s errno=%d sample=%" SCNu64
				       " epoch=%" SCNu64 " nid=%u full=%u anon_pages=%u"
				       " file_pages=%u anon_present=%u file_present=%u"
				       " young=%u invalidated=%u tracked=%u gap=%u aged=%u"
				       " max_seq=%" SCNu64 " min_anon=%" SCNu64
				       " min_file=%" SCNu64 " nr_gens=%u picks=%u"
				       " slots=%511s upm=%31s",
				       st, &err_no, &s_idx, &ep, &nid, &full, &ap, &fp,
				       &apres, &fpres, &yg, &inv, &trk, &gap, &aged,
				       &max_s, &min_a, &min_f, &ng, &pk, sl_s, upm);

			if (m != 22 || strcmp(st, "ok") != 0 || err_no != 0 || gap != 0)
				fail_owner("bad_w1_sample", 1);
			total_samples++;
			w1_samples++;
			if (w1_samples > MAX_SAMPLES_PER_PHASE || s_idx != total_samples ||
			    ep != last_epoch + 1)
				fail_owner("w1_sample_order", 1);
			last_epoch = ep;
			if (ng > max_nr_gens)
				max_nr_gens = ng;

			touch_file_range(file, hot_start, HALF_PAGES);
			hot_touches++;

			if (pk > 0) {
				if (pk > UP_MGLRU_BATCH || strcmp(upm, "ok") != 0 ||
				    !parse_cold_slots(sl_s, pk, cold_start, w1_indices, &w1_nom_bm))
					fail_owner("w1_bad_picks", 1);
				w1_epoch = ep;
				w1_picks = pk;
				snprintf(w1_slots, sizeof(w1_slots), "%s", sl_s);
			}
			continue;
		}
		if (!strncmp(line, "ARMED ", 6)) {
			char st[32] = "", sl_s[512] = "";
			int err_no = -1;
			uint64_t ep = 0;
			unsigned cnt = 0, hms = 0;
			int m = sscanf(line,
				       "ARMED status=%31s errno=%d epoch=%" SCNu64
				       " count=%u slots=%511s hold_ms=%u",
				       st, &err_no, &ep, &cnt, sl_s, &hms);

			if (m != 6 || strcmp(st, "ok") != 0 || err_no != 0 ||
			    ep != w1_epoch || w1_picks == 0 || cnt != w1_picks ||
			    strcmp(sl_s, w1_slots) != 0 || total_samples < 3)
				fail_owner("w1_bad_armed", 1);
			break;
		}
		fail_owner("w1_unexpected_daemon_line", 1);
	}

	/* Ask parent to enforce tight memory.max on pagerlab, then charge NEG_PRESS_PAGES. */
	unsigned char cmd = 'N';

	check_owner(write_full_noexit(to_parent, &cmd, 1) == 0, "send_N");
	check_owner(read_full_bounded(from_parent, &cmd, 1, PARENT_IO_TIMEOUT_MS) == 1 &&
		    cmd == 'g', "wait_g");
	for (unsigned p = 0; p < NEG_PRESS_PAGES; p++)
		((volatile unsigned char *)neg_press)[(size_t)p * PAGE] = neg_tag(p);

	cmd = 'd';
	check_owner(write_full_noexit(to_parent, &cmd, 1) == 0, "send_d");

	struct neg_reply neg;

	check_owner(read_full_bounded(from_parent, &neg, sizeof(neg),
				      PARENT_IO_TIMEOUT_MS) == 1, "read_neg_reply");
	check_owner(munmap(neg_guard, neg_guard_len) == 0, "munmap_neg_press");

	/* Wait for Wave 1 DONE: direct memory.max charge must NOT consume ARM_BG. */
	lrc = lr_read_line(&lr, line, sizeof(line), DAEMON_LINE_TIMEOUT_MS);
	check_owner(lrc == 1, "read_w1_done");
	outf("MGLRU_BG_%s\n", line);

	char w1_dstat[32] = "", w1_dslots[512] = "", w1_dreason[32] = "";
	int w1_dcode = 0;
	uint64_t w1_depoch = 0;
	unsigned w1_dcnt = 0, w1_diso = 0, w1_dpo = 0, w1_drec = 0, w1_drecent = 0;
	unsigned w1_dconf = 999, w1_drej = 0;
	int dm = sscanf(line,
			"DONE status=%31s code=%d epoch=%" SCNu64 " count=%u slots=%511s"
			" isolated=0x%x pageout=0x%x reclaimed=0x%x recent=0x%x"
			" confirmed=%u rejected=%u reason=%31s",
			w1_dstat, &w1_dcode, &w1_depoch, &w1_dcnt, w1_dslots,
			&w1_diso, &w1_dpo, &w1_drec, &w1_drecent,
			&w1_dconf, &w1_drej, w1_dreason);

	if (dm != 12)
		fail_owner("w1_bad_done_format", 1);
	int neg_bg_consumed = (w1_dcode == 0 || w1_dconf > 0 || !strcmp(w1_dreason, "kswapd")) ? 1 : 0;

	outf("MGLRU_BG_NEGCTRL epoch=%" PRIu64 " max_events=%lu direct_scan=%lu "
	     "direct_steal=%lu bg_consumed=%d done_status=%s done_code=%d "
	     "confirmed=%u rejected=%u reason=%s\n",
	     w1_depoch, neg.max_delta, neg.pgscan_direct, neg.pgsteal_direct,
	     neg_bg_consumed, w1_dstat, w1_dcode, w1_dconf, w1_drej, w1_dreason);

	if (neg.max_delta < 1 || neg.pgsteal_direct < 16 || neg.oom_total != 0 ||
	    neg.oom_kill_total != 0 || neg_bg_consumed != 0 ||
	    strcmp(w1_dstat, "canceled") != 0 || w1_dcode != -ECANCELED ||
	    w1_dconf != 0 || w1_drej != w1_picks ||
	    strcmp(w1_dreason, "timeout_cancel") != 0)
		fail_owner("negctrl_unexpected_result", 1);

	/* Ensure all 256 mapped file test pages remain resident before Wave 2. */
	{
		struct bm256 mid_file_bm = resident_bm(file);

		if (!bm_eq(&mid_file_bm, &full_bm)) {
			touch_file_range(file, cold_start, HALF_PAGES);
			touch_file_range(file, hot_start, HALF_PAGES);
			check_owner(madvise(scratch, PAGE, MADV_COLD) == 0,
				    "drain_post_neg_lru_batch");
			mid_file_bm = resident_bm(file);
		}
		struct bm256 mid_anon_bm = resident_bm(anon);

		check_owner(bm_eq(&mid_file_bm, &full_bm) &&
			    bm_eq(&mid_anon_bm, &full_bm), "post_negctrl_residency");
	}

	/* =====================================================================
	 * Wave 2 (Positive kswapd trigger): pre-fill DMA32, ARM_BG, wake kswapd.
	 * ===================================================================== */
	cmd = 'F';
	check_owner(write_full_noexit(to_parent, &cmd, 1) == 0, "send_F_zone_fill");
	check_owner(read_full_bounded(from_parent, &cmd, 1, PARENT_IO_TIMEOUT_MS) == 1 &&
		    cmd == 'f', "wait_f_zone_filled");

	uint64_t w2_epoch = 0;
	unsigned w2_picks = 0;
	char w2_slots[512] = "";
	unsigned w2_indices[UP_MGLRU_BATCH];
	struct bm256 w2_nom_bm;
	unsigned w2_samples = 0;

	for (;;) {
		lrc = lr_read_line(&lr, line, sizeof(line), DAEMON_LINE_TIMEOUT_MS);
		check_owner(lrc == 1, "read_w2_sample_or_armed");
		outf("MGLRU_BG_%s\n", line);

		if (!strncmp(line, "SAMPLE ", 7)) {
			uint64_t s_idx = 0, ep = 0, max_s = 0, min_a = 0, min_f = 0;
			unsigned nid = 0, full = 0, ap = 0, fp = 0, apres = 0, fpres = 0;
			unsigned yg = 0, inv = 0, trk = 0, gap = 0, aged = 0, ng = 0, pk = 0;
			char st[32] = "", sl_s[512] = "", upm[32] = "";
			int err_no = -1;
			int m = sscanf(line,
				       "SAMPLE status=%31s errno=%d sample=%" SCNu64
				       " epoch=%" SCNu64 " nid=%u full=%u anon_pages=%u"
				       " file_pages=%u anon_present=%u file_present=%u"
				       " young=%u invalidated=%u tracked=%u gap=%u aged=%u"
				       " max_seq=%" SCNu64 " min_anon=%" SCNu64
				       " min_file=%" SCNu64 " nr_gens=%u picks=%u"
				       " slots=%511s upm=%31s",
				       st, &err_no, &s_idx, &ep, &nid, &full, &ap, &fp,
				       &apres, &fpres, &yg, &inv, &trk, &gap, &aged,
				       &max_s, &min_a, &min_f, &ng, &pk, sl_s, upm);

			if (m != 22 || strcmp(st, "ok") != 0 || err_no != 0 || gap != 0 ||
			    apres != TEST_PAGES || fpres > TEST_PAGES)
				fail_owner("bad_w2_sample", 1);
			total_samples++;
			w2_samples++;
			if (w2_samples > MAX_SAMPLES_PER_PHASE || s_idx != total_samples ||
			    ep != last_epoch + 1)
				fail_owner("w2_sample_order", 1);
			last_epoch = ep;
			if (ng > max_nr_gens)
				max_nr_gens = ng;

			touch_file_range(file, hot_start, HALF_PAGES);
			hot_touches++;

			if (pk > 0) {
				if (pk > UP_MGLRU_BATCH || strcmp(upm, "ok") != 0 ||
				    !parse_cold_slots(sl_s, pk, cold_start, w2_indices, &w2_nom_bm))
					fail_owner("w2_bad_picks", 1);
				w2_epoch = ep;
				w2_picks = pk;
				snprintf(w2_slots, sizeof(w2_slots), "%s", sl_s);
			}
			continue;
		}
		if (!strncmp(line, "ARMED ", 6)) {
			char st[32] = "", sl_s[512] = "";
			int err_no = -1;
			uint64_t ep = 0;
			unsigned cnt = 0, hms = 0;
			int m = sscanf(line,
				       "ARMED status=%31s errno=%d epoch=%" SCNu64
				       " count=%u slots=%511s hold_ms=%u",
				       st, &err_no, &ep, &cnt, sl_s, &hms);

			if (m != 6 || strcmp(st, "ok") != 0 || err_no != 0 ||
			    ep != w2_epoch || w2_picks == 0 || cnt != w2_picks ||
			    strcmp(sl_s, w2_slots) != 0)
				fail_owner("w2_bad_armed", 1);
			break;
		}
		fail_owner("w2_unexpected_daemon_line", 1);
	}

	/* Refresh hardware PTE Young on hot half right before kswapd wakes up,
	 * leaving all 32 armed cold slots untouched. */
	touch_file_range(file, hot_start, HALF_PAGES);
	hot_touches++;

	struct bm256 file_before = resident_bm(file);
	struct bm256 anon_before = resident_bm(anon);
	struct bm256 pre_miss_bm = bm_andnot(&full_bm, &file_before);
	unsigned pre_trigger_missing = bm_popcount(&pre_miss_bm);

	check_owner(pre_trigger_missing == 0 && bm_eq(&anon_before, &full_bm),
		    "pre_kswapd_residency");

	cmd = 'K';
	check_owner(write_full_noexit(to_parent, &cmd, 1) == 0, "send_K_kswapd");

	struct bg_reply bg;

	check_owner(read_full_bounded(from_parent, &bg, sizeof(bg),
				      PARENT_IO_TIMEOUT_MS) == 1, "read_bg_reply");

	struct bm256 file_after = resident_bm(file);
	struct bm256 anon_after = resident_bm(anon);

	/* Read Wave 2 DONE and final EXIT (--max-dones 2). */
	lrc = lr_read_line(&lr, line, sizeof(line), DAEMON_LINE_TIMEOUT_MS);
	check_owner(lrc == 1, "read_w2_done");
	outf("MGLRU_BG_%s\n", line);

	char w2_dstat[32] = "", w2_dslots[512] = "", w2_dreason[32] = "";
	int w2_dcode = -999;
	uint64_t w2_depoch = 0;
	unsigned w2_dcnt = 0, w2_diso = 0, w2_dpo = 0, w2_drec = 0, w2_drecent = 0;
	unsigned w2_dconf = 0, w2_drej = 0;

	dm = sscanf(line,
		    "DONE status=%31s code=%d epoch=%" SCNu64 " count=%u slots=%511s"
		    " isolated=0x%x pageout=0x%x reclaimed=0x%x recent=0x%x"
		    " confirmed=%u rejected=%u reason=%31s",
		    w2_dstat, &w2_dcode, &w2_depoch, &w2_dcnt, w2_dslots,
		    &w2_diso, &w2_dpo, &w2_drec, &w2_drecent,
		    &w2_dconf, &w2_drej, w2_dreason);
	if (dm != 12)
		fail_owner("w2_bad_done_format", 1);

	struct bm256 reclaimed_bm;

	bm_zero(&reclaimed_bm);
	if (w2_dcode == 0) {
		for (unsigned i = 0; i < w2_dcnt && i < UP_MGLRU_BATCH; i++) {
			if (w2_drec & (1U << i))
				bm_set(&reclaimed_bm, w2_indices[i]);
		}
	}

	struct bm256 file_evicted = bm_andnot(&file_before, &file_after);
	struct bm256 anon_evicted = bm_andnot(&anon_before, &anon_after);
	struct bm256 cold_evicted_bm = bm_and(&file_evicted, &cold_mask);
	struct bm256 hot_evicted_bm = bm_and(&file_evicted, &hot_mask);
	struct bm256 extra_mapped_bm = bm_andnot(&file_evicted, &reclaimed_bm);
	struct bm256 missed_reclaimed_bm = bm_andnot(&reclaimed_bm, &file_evicted);

	unsigned iso_cnt = w2_dcode == 0 ? (unsigned)__builtin_popcount(w2_diso) : 0;
	unsigned po_cnt = w2_dcode == 0 ? (unsigned)__builtin_popcount(w2_dpo) : 0;
	unsigned rec_cnt = w2_dcode == 0 ? (unsigned)__builtin_popcount(w2_drec) : 0;
	unsigned recent_cnt = w2_dcode == 0 ? (unsigned)__builtin_popcount(w2_drecent) : 0;
	unsigned mapped_absent = bm_popcount(&file_evicted);
	unsigned cold_absent = bm_popcount(&cold_evicted_bm);
	unsigned hot_absent = bm_popcount(&hot_evicted_bm);
	unsigned anon_absent = bm_popcount(&anon_evicted);
	unsigned extra_mapped_absent = bm_popcount(&extra_mapped_bm);
	unsigned missed_reclaimed = bm_popcount(&missed_reclaimed_bm);

	long cg_kswapd_scan = (long)bg.cg_pgscan - (long)bg.cg_pgscan_direct;
	long cg_kswapd_steal = (long)bg.cg_pgsteal - (long)bg.cg_pgsteal_direct;
	long native_extra_scan = cg_kswapd_scan - (long)iso_cnt;
	long native_extra_steal = cg_kswapd_steal - (long)rec_cnt;

	char nom_hex[65], rec_hex[65], ev_hex[65], cold_hex[65], hot_hex[65];

	bm_fmt(&w2_nom_bm, nom_hex);
	bm_fmt(&reclaimed_bm, rec_hex);
	bm_fmt(&file_evicted, ev_hex);
	bm_fmt(&cold_mask, cold_hex);
	bm_fmt(&hot_mask, hot_hex);

	outf("MGLRU_BG_ZONE_PRE free=%ld min=%ld low=%ld high=%ld managed=%ld "
	     "pre_bg_scan=%lu pre_direct_scan=%lu filler_bytes=%zu\n",
	     bg.pre_zone.free_pages, bg.pre_zone.min_pages, bg.pre_zone.low_pages,
	     bg.pre_zone.high_pages, bg.pre_zone.managed_pages,
	     bg.pre_bg_delta, bg.pre_direct_delta, bg.filler_bytes);
	outf("MGLRU_BG_ZONE_RUN start_free=%ld min=%ld low=%ld high=%ld end_free=%ld "
	     "stable=%d scale=%u\n",
	     bg.start_free, bg.trig_zone.min_pages, bg.trig_zone.low_pages,
	     bg.trig_zone.high_pages, bg.end_zone.free_pages, bg.stable,
	     (unsigned)WMARK_SCALE_TRIG);
	outf("MGLRU_BG_KSWAPD epoch=%" PRIu64 " samples_seen=%" PRIu64
	     " hot_touches=%" PRIu64 " pre_trigger_missing=%u nom_cnt=%u"
	     " iso_cnt=%u po_cnt=%u rec_cnt=%u recent_cnt=%u mapped_absent=%u"
	     " cold_absent=%u hot_absent=%u anon_absent=%u extra_mapped_absent=%u"
	     " missed_reclaimed=%u nominated=%s reclaimed_bm=%s file_evicted=%s\n",
	     w2_depoch, total_samples, hot_touches, pre_trigger_missing,
	     w2_dcnt, iso_cnt, po_cnt, rec_cnt, recent_cnt,
	     mapped_absent, cold_absent, hot_absent, anon_absent,
	     extra_mapped_absent, missed_reclaimed, nom_hex, rec_hex, ev_hex);
	outf("MGLRU_BG_MEMCG cur_before=%lu cur_after=%lu max_events=%lu oom=%lu "
	     "oom_kill=%lu cg_pgscan=%lu cg_pgsteal=%lu cg_pgscan_direct=%lu "
	     "cg_pgsteal_direct=%lu cg_kswapd_scan=%ld cg_kswapd_steal=%ld "
	     "native_extra_scan=%ld native_extra_steal=%ld global_kswapd_scan=%lu "
	     "global_direct_scan=%lu global_direct_steal=%lu\n",
	     bg.cur_before, bg.cur_after, bg.max_delta, bg.oom_total, bg.oom_kill_total,
	     bg.cg_pgscan, bg.cg_pgsteal, bg.cg_pgscan_direct, bg.cg_pgsteal_direct,
	     cg_kswapd_scan, cg_kswapd_steal, native_extra_scan, native_extra_steal,
	     bg.global_kswapd_scan, bg.global_direct_scan, bg.global_direct_steal);

	lrc = lr_read_line(&lr, line, sizeof(line), DAEMON_STOP_TIMEOUT_MS);
	check_owner(lrc == 1, "read_daemon_exit");
	outf("MGLRU_BG_%s\n", line);

	int eof_rc = lr_read_line(&lr, line, sizeof(line), 1000);
	int daemon_st = 0;
	bool reaped = waitpid_bounded(g_daemon_pid, &daemon_st, DAEMON_STOP_TIMEOUT_MS);

	if (!reaped)
		kill_daemon_cleanup();
	else
		g_daemon_pid = -1;
	int daemon_rc = (reaped && WIFEXITED(daemon_st)) ? WEXITSTATUS(daemon_st) : -1;

	/* Full byte-by-byte readback across all 256 mapped file pages & 256 anon pages. */
	unsigned corrupt = 0;

	for (size_t i = 0; i < TEST_LEN; i++) {
		if (file[i] != vdb_tag(i))
			corrupt++;
		if (anon[i] != anon_tag(i))
			corrupt++;
	}
	struct bm256 post_file_bm = resident_bm(file);
	struct bm256 post_anon_bm = resident_bm(anon);
	unsigned file_res_after = bm_popcount(&post_file_bm);
	unsigned anon_res_after = bm_popcount(&post_anon_bm);

	outf("MGLRU_BG_READBACK file_pages_checked=%u anon_pages_checked=%u "
	     "file_resident_after=%u anon_resident_after=%u corrupt=%u\n",
	     (unsigned)TEST_PAGES, (unsigned)TEST_PAGES,
	     file_res_after, anon_res_after, corrupt);

	outf("MGLRU_BG_SUMMARY mode=%s daemon_rc=%d eof_clean=%d max_nr_gens=%u "
	     "samples=%" PRIu64 " neg_direct_steal=%lu neg_bg_consumed=%d "
	     "kswapd_confirmed=%u cg_kswapd_steal=%ld native_extra_steal=%ld "
	     "direct_scan=%lu direct_steal=%lu oom=%lu cold_mask=%s hot_mask=%s "
	     "reclaimed_bm=%s file_evicted=%s\n",
	     mode, daemon_rc, eof_rc == 0 ? 1 : 0, max_nr_gens, total_samples,
	     neg.pgsteal_direct, neg_bg_consumed, w2_dconf, cg_kswapd_steal,
	     native_extra_steal, bg.cg_pgscan_direct + bg.global_direct_scan,
	     bg.cg_pgsteal_direct + bg.global_direct_steal,
	     bg.oom_total + bg.oom_kill_total,
	     cold_hex, hot_hex, rec_hex, ev_hex);

	close(lr.fd);
	g_daemon_out_fd = -1;
	close(reg_fd);
	close(disk);
	close(ctl);
	(void)munmap(file_guard, file_guard_len);
	(void)munmap(anon_guard, anon_guard_len);
	(void)munmap(scratch, PAGE);

	bool ok = !strcmp(w2_dstat, "ok") && w2_dcode == 0 &&
		  w2_depoch == w2_epoch && w2_dcnt == w2_picks &&
		  !strcmp(w2_dslots, w2_slots) &&
		  !strcmp(w2_dreason, "kswapd") &&
		  w2_dconf == rec_cnt && rec_cnt > 0 &&
		  w2_dconf + w2_drej == w2_picks &&
		  po_cnt == 0 && missed_reclaimed == 0 &&
		  hot_absent == 0 && anon_absent == 0 &&
		  bg.pre_bg_delta == 0 && bg.pre_direct_delta == 0 &&
		  bg.stable == 1 && bg.end_zone.free_pages >= bg.trig_zone.high_pages &&
		  bg.max_delta == 0 && bg.oom_total == 0 && bg.oom_kill_total == 0 &&
		  bg.cg_pgscan_direct == 0 && bg.cg_pgsteal_direct == 0 &&
		  bg.global_direct_scan == 0 && bg.global_direct_steal == 0 &&
		  bg.global_kswapd_scan >= (unsigned long)rec_cnt &&
		  cg_kswapd_scan >= (long)iso_cnt &&
		  cg_kswapd_steal >= (long)rec_cnt &&
		  native_extra_steal >= 0 &&
		  daemon_rc == 0 && eof_rc == 0 &&
		  corrupt == 0 &&
		  file_res_after == TEST_PAGES && anon_res_after == TEST_PAGES;

	stage_flush();
	return ok ? 0 : 1;
}

static bool sample_dma32_zone(struct zone_sample *z)
{
	char line[512], name[32];
	FILE *f = fopen("/proc/zoneinfo", "r");
	int in_zone = 0;

	memset(z, 0, sizeof(*z));
	if (!f)
		return false;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "Node 0, zone %31s", name) == 1) {
			if (in_zone)
				break;
			in_zone = !strcmp(name, "DMA32");
		}
		if (in_zone) {
			sscanf(line, " pages free %ld", &z->free_pages);
			sscanf(line, " min %ld", &z->min_pages);
			sscanf(line, " low %ld", &z->low_pages);
			sscanf(line, " high %ld", &z->high_pages);
			sscanf(line, " managed %ld", &z->managed_pages);
		}
	}
	fclose(f);
	return z->managed_pages > 100000 && z->managed_pages < 250000 &&
	       z->min_pages > 0 && z->high_pages > z->low_pages;
}

static unsigned long page_round_up(unsigned long bytes)
{
	return ((bytes + PAGE - 1UL) / PAGE) * PAGE;
}

int main(int argc, char **argv)
{
	if (argc != 2 ||
	    (strcmp(argv[1], "mglru-bg-cold0") != 0 &&
	     strcmp(argv[1], "mglru-bg-cold1") != 0)) {
		fprintf(stderr, "usage: mglru-bg-fixture <mglru-bg-cold0|mglru-bg-cold1>\n");
		return 2;
	}
	/* Hard double cmdline guard: never run outside disposable lab guest. */
	if (!verify_disposable_guest_guard()) {
		fprintf(stderr, "refusing to run outside disposable guest "
				"(requires upager_lab_driver=1 and upager_pressure_guest=1)\n");
		return 2;
	}

	unsigned long lru_gen_val = 999;
	struct stat st_vdb;

	if (access(CG "cgroup.procs", W_OK) != 0 ||
	    access("/bin/upager-ringd", X_OK) != 0 ||
	    stat("/dev/vdb", &st_vdb) != 0 ||
	    read_hex_or_dec_noexit("/sys/kernel/mm/lru_gen/enabled", &lru_gen_val) != 0 ||
	    lru_gen_val != 0) {
		fprintf(stderr, "guest environment precondition failed (lru_gen=%lu)\n",
			lru_gen_val);
		return 2;
	}

	if (control_noexit("/proc/sys/vm/swappiness", "0") != 0 ||
	    control_noexit("/proc/sys/vm/min_free_kbytes", "4096") != 0 ||
	    control_noexit("/proc/sys/vm/watermark_scale_factor", "10") != 0 ||
	    control_noexit(CG "memory.max", "max") != 0 ||
	    control_noexit(CG "memory.swap.max", "max") != 0) {
		fprintf(stderr, "failed to configure initial guest vm/cgroup knobs\n");
		return 2;
	}

	int c2p[2], p2c[2];

	if (pipe2(c2p, O_CLOEXEC) != 0 || pipe2(p2c, O_CLOEXEC) != 0) {
		perror("pipe2");
		return 2;
	}

	int cold1 = !strcmp(argv[1], "mglru-bg-cold1");
	pid_t child = fork();

	if (child < 0) {
		perror("fork");
		return 2;
	}
	if (child == 0) {
		close(c2p[0]);
		close(p2c[1]);
		int rc = run_owner_child(argv[1], cold1, c2p[1], p2c[0]);

		close(c2p[1]);
		close(p2c[0]);
		return rc;
	}

	close(c2p[1]);
	close(p2c[0]);

	const size_t filler_cap = 736UL << 20;
	unsigned char *filler = NULL;
	size_t filler_used = 0;
	unsigned long fill_bg0 = 0, fill_dir0 = 0;
	struct zone_sample pre_zone = { 0 };
	bool limit_active = false;
	int parent_err = 0;

	/* Step 1: Wave 1 negative control handshake ('N' -> 'g' -> 'd' -> neg_reply). */
	unsigned char cmd = 0;
	int r = read_full_bounded(c2p[0], &cmd, 1, PARENT_IO_TIMEOUT_MS);

	if (r == 1 && cmd == 'N') {
		struct neg_reply neg;
		unsigned long max0 = 0, scan0 = 0, steal0 = 0, dscan0 = 0, dsteal0 = 0;
		unsigned long max2 = 0, scan2 = 0, steal2 = 0, dscan2 = 0, dsteal2 = 0;
		char lim_buf[64];

		memset(&neg, 0, sizeof(neg));
		if (read_u64_file_noexit(CG "memory.current", &neg.cur_before) != 0 ||
		    counter_noexit(CG "memory.events", "max", &max0) != 0 ||
		    counter_noexit(CG "memory.stat", "pgscan", &scan0) != 0 ||
		    counter_noexit(CG "memory.stat", "pgsteal", &steal0) != 0 ||
		    counter_noexit(CG "memory.stat", "pgscan_direct", &dscan0) != 0 ||
		    counter_noexit(CG "memory.stat", "pgsteal_direct", &dsteal0) != 0) {
			parent_err = 1;
			goto cleanup;
		}
		neg.limit = page_round_up(neg.cur_before) +
			    (unsigned long)NEG_HEADROOM_PAGES * PAGE;
		snprintf(lim_buf, sizeof(lim_buf), "%lu", neg.limit);
		if (control_noexit(CG "memory.swap.max", "0") != 0 ||
		    control_noexit(CG "memory.max", lim_buf) != 0) {
			parent_err = 1;
			goto cleanup;
		}
		limit_active = true;

		cmd = 'g';
		if (write_full_noexit(p2c[1], &cmd, 1) != 0 ||
		    read_full_bounded(c2p[0], &cmd, 1, PARENT_IO_TIMEOUT_MS) != 1 ||
		    cmd != 'd') {
			parent_err = 1;
			goto cleanup;
		}

		if (read_u64_file_noexit(CG "memory.current", &neg.cur_after) != 0 ||
		    counter_noexit(CG "memory.events", "max", &max2) != 0 ||
		    counter_noexit(CG "memory.events", "oom", &neg.oom_total) != 0 ||
		    counter_noexit(CG "memory.events", "oom_kill", &neg.oom_kill_total) != 0 ||
		    counter_noexit(CG "memory.stat", "pgscan", &scan2) != 0 ||
		    counter_noexit(CG "memory.stat", "pgsteal", &steal2) != 0 ||
		    counter_noexit(CG "memory.stat", "pgscan_direct", &dscan2) != 0 ||
		    counter_noexit(CG "memory.stat", "pgsteal_direct", &dsteal2) != 0) {
			parent_err = 1;
			goto cleanup;
		}
		(void)control_noexit(CG "memory.max", "max");
		(void)control_noexit(CG "memory.swap.max", "max");
		limit_active = false;

		neg.max_delta = max2 - max0;
		neg.pgscan = scan2 - scan0;
		neg.pgsteal = steal2 - steal0;
		neg.pgscan_direct = dscan2 - dscan0;
		neg.pgsteal_direct = dsteal2 - dsteal0;
		if (write_full_noexit(p2c[1], &neg, sizeof(neg)) != 0) {
			parent_err = 1;
			goto cleanup;
		}
	} else {
		parent_err = 1;
		goto cleanup;
	}

	/* Step 2: DMA32 pre-fill handshake ('F' -> lock filler -> 'f'). */
	r = read_full_bounded(c2p[0], &cmd, 1, PARENT_IO_TIMEOUT_MS);
	if (r != 1 || cmd != 'F') {
		parent_err = 1;
		goto cleanup;
	}
	{
		struct rlimit lim = { filler_cap, filler_cap };

		if (setrlimit(RLIMIT_MEMLOCK, &lim) != 0 ||
		    counter_noexit("/proc/vmstat", "pgscan_kswapd", &fill_bg0) != 0 ||
		    counter_noexit("/proc/vmstat", "pgscan_direct", &fill_dir0) != 0) {
			parent_err = 1;
			goto cleanup;
		}
		filler = mmap(NULL, filler_cap, PROT_READ | PROT_WRITE,
			      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (filler == MAP_FAILED) {
			filler = NULL;
			parent_err = 1;
			goto cleanup;
		}
		for (;;) {
			if (!sample_dma32_zone(&pre_zone)) {
				parent_err = 1;
				goto cleanup;
			}
			long target = pre_zone.min_pages +
				      (pre_zone.managed_pages * 130L) / 10000L - 384L;
			long delta = pre_zone.free_pages - target;

			if (delta <= 64)
				break;
			long batch = delta > 4096 ? 1024 : 64;
			size_t step = (size_t)(delta > batch ? batch : delta) * PAGE;

			if (filler_used + step + 64 * PAGE >= filler_cap) {
				parent_err = 1;
				goto cleanup;
			}
			memset(filler + filler_used, 1, step);
			if (mlock(filler + filler_used, step) != 0) {
				parent_err = 1;
				goto cleanup;
			}
			filler_used += step;
		}
		cmd = 'f';
		if (write_full_noexit(p2c[1], &cmd, 1) != 0) {
			parent_err = 1;
			goto cleanup;
		}
	}

	/* Step 3: kswapd watermark trigger handshake ('K' -> trigger -> release -> bg_reply). */
	r = read_full_bounded(c2p[0], &cmd, 1, PARENT_IO_TIMEOUT_MS);
	if (r != 1 || cmd != 'K') {
		parent_err = 1;
		goto cleanup;
	}
	{
		struct bg_reply bg;
		struct zone_sample z;
		unsigned long g_bg1 = 0, g_dir1 = 0, g_dsteal1 = 0;
		unsigned long g_bg2 = 0, g_dir2 = 0, g_dsteal2 = 0;
		unsigned long max0 = 0, scan0 = 0, steal0 = 0, dscan0 = 0, dsteal0 = 0;
		unsigned long max2 = 0, scan2 = 0, steal2 = 0, dscan2 = 0, dsteal2 = 0;

		memset(&bg, 0, sizeof(bg));
		if (counter_noexit("/proc/vmstat", "pgscan_kswapd", &g_bg1) != 0 ||
		    counter_noexit("/proc/vmstat", "pgscan_direct", &g_dir1) != 0 ||
		    counter_noexit("/proc/vmstat", "pgsteal_direct", &g_dsteal1) != 0 ||
		    read_u64_file_noexit(CG "memory.current", &bg.cur_before) != 0 ||
		    counter_noexit(CG "memory.events", "max", &max0) != 0 ||
		    counter_noexit(CG "memory.stat", "pgscan", &scan0) != 0 ||
		    counter_noexit(CG "memory.stat", "pgsteal", &steal0) != 0 ||
		    counter_noexit(CG "memory.stat", "pgscan_direct", &dscan0) != 0 ||
		    counter_noexit(CG "memory.stat", "pgsteal_direct", &dsteal0) != 0 ||
		    !sample_dma32_zone(&z)) {
			parent_err = 1;
			goto cleanup;
		}

		bg.pre_zone = pre_zone;
		bg.filler_bytes = filler_used;
		bg.pre_bg_delta = g_bg1 - fill_bg0;
		bg.pre_direct_delta = g_dir1 - fill_dir0;
		bg.start_free = z.free_pages;

		if (control_noexit("/proc/sys/vm/watermark_scale_factor", "145") != 0 ||
		    !sample_dma32_zone(&bg.trig_zone)) {
			parent_err = 1;
			goto cleanup;
		}

		/* Touch 64 unlocked filler pages below low watermark to wake kswapd0. */
		memset(filler + filler_used, 2, 64 * PAGE);

		unsigned long last_bg = g_bg1, last_steal = steal0;

		for (int i = 0; i < 60; i++) {
			struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000000L };
			unsigned long now_bg = 0, now_steal = 0;

			(void)nanosleep(&ts, NULL);
			if (!sample_dma32_zone(&z) ||
			    counter_noexit("/proc/vmstat", "pgscan_kswapd", &now_bg) != 0 ||
			    counter_noexit(CG "memory.stat", "pgsteal", &now_steal) != 0)
				break;
			if (z.free_pages >= bg.trig_zone.high_pages &&
			    now_bg > g_bg1 && now_steal > steal0 &&
			    now_bg == last_bg && now_steal == last_steal) {
				bg.stable = 1;
				break;
			}
			last_bg = now_bg;
			last_steal = now_steal;
		}
		bg.end_zone = z;

		(void)control_noexit("/proc/sys/vm/watermark_scale_factor", "10");
		(void)munmap(filler, filler_cap);
		filler = NULL;

		if (counter_noexit("/proc/vmstat", "pgscan_kswapd", &g_bg2) != 0 ||
		    counter_noexit("/proc/vmstat", "pgscan_direct", &g_dir2) != 0 ||
		    counter_noexit("/proc/vmstat", "pgsteal_direct", &g_dsteal2) != 0 ||
		    read_u64_file_noexit(CG "memory.current", &bg.cur_after) != 0 ||
		    counter_noexit(CG "memory.events", "max", &max2) != 0 ||
		    counter_noexit(CG "memory.events", "oom", &bg.oom_total) != 0 ||
		    counter_noexit(CG "memory.events", "oom_kill", &bg.oom_kill_total) != 0 ||
		    counter_noexit(CG "memory.stat", "pgscan", &scan2) != 0 ||
		    counter_noexit(CG "memory.stat", "pgsteal", &steal2) != 0 ||
		    counter_noexit(CG "memory.stat", "pgscan_direct", &dscan2) != 0 ||
		    counter_noexit(CG "memory.stat", "pgsteal_direct", &dsteal2) != 0) {
			parent_err = 1;
			goto cleanup;
		}
		bg.max_delta = max2 - max0;
		bg.cg_pgscan = scan2 - scan0;
		bg.cg_pgsteal = steal2 - steal0;
		bg.cg_pgscan_direct = dscan2 - dscan0;
		bg.cg_pgsteal_direct = dsteal2 - dsteal0;
		bg.global_kswapd_scan = g_bg2 - g_bg1;
		bg.global_direct_scan = g_dir2 - g_dir1;
		bg.global_direct_steal = g_dsteal2 - g_dsteal1;

		if (write_full_noexit(p2c[1], &bg, sizeof(bg)) != 0) {
			parent_err = 1;
			goto cleanup;
		}
	}

cleanup:
	if (limit_active) {
		(void)control_noexit(CG "memory.max", "max");
		(void)control_noexit(CG "memory.swap.max", "max");
	}
	(void)control_noexit("/proc/sys/vm/watermark_scale_factor", "10");
	if (filler)
		(void)munmap(filler, filler_cap);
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
	return 0;
}
