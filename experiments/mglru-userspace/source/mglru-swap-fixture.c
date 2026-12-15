// SPDX-License-Identifier: GPL-2.0
/* Isolated, disposable KVM guest test for standalone resident userspace MGLRU
 * ring daemon (/bin/upager-ringd --mode anon --drain-ms 300) under cgroup v2
 * memory.max anonymous swap direct charge reclaim, including cold/hot reversal
 * and swap-disabled negative control:
 *   - mglru-swap-cold0  (cold anon 0..127, hot anon 128..255, all file active)
 *   - mglru-swap-cold1  (cold anon 128..255, hot anon 0..127, all file active)
 *   - mglru-swap-noswap (cold anon 0..127, memory.swap.max=0 negative control)
 *
 * Process and cgroup separation (building on AGY-59):
 * - Root supervisor parent (0::/) manages memory.{max,swap.max,current,
 *   swap.current,events,stat} so supervision never charges pagerlab.
 * - Non-root workload owner (0::/pagerlab) maps its 256-page private anonymous
 *   test range with MADV_DONTFORK (so daemon fork never inherits test data or
 *   clears PageAnonExclusive), initializes 256 anon + 256 shared read-only file
 *   pages with nonzero reproducible data, keeps all 256 file pages active,
 *   enables MGLRU, opens ring_fd, forks a separate daemon child that moves to
 *   root cgroup (0::/) and execs /bin/upager-ringd with
 *   stdin=/dev/null, --ring-fd 3, --interval-ms 250, --mode anon,
 *   --drain-ms 300, --max-dones 1, and closes owner's duplicate ring_fd.
 * - Collects per-page PTE state (present / swapped / unmapped via pagemap bits
 *   63..62 only, immediately scrubbing raw entries), mincore cache residency,
 *   and memcg counters across six stages:
 *     baseline -> unarmed -> armed -> charge_done -> drain_done -> readback
 *   The parent samples pswpin again after a fixed wait while the owner
 *   keeps its mappings alive. The readback stage is always immediate.
 * - Separately attributes initial charge reclaim, subsequent DRAIN clean
 *   swapcache reclaim, policy pageout remaining in swapcache, and surrounding
 *   native reclaim without substituting counters for per-page bitmaps or
 *   counting unachieved DRAIN effects as confirmed.
 * - Never records or prints any raw VA, PA, PFN, swap entry, or device offset.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/upager_batch.h>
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
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef UP_RING_ARM_SWAP
#define UP_RING_ARM_SWAP _IO(0xb7, 120)
#endif
#ifndef UP_RING_DRAIN
#define UP_RING_DRAIN _IO(0xb7, 122)
#endif

#define CG "/sys/fs/cgroup/pagerlab/"
#define ROOT_CG "/sys/fs/cgroup/"

enum {
	PAGE = 4096,
	TEST_PAGES = 256,
	HALF_PAGES = 128,
	TEST_LEN = TEST_PAGES * PAGE,
	PRESSURE_PAGES = 512,
	PRESSURE_LEN = PRESSURE_PAGES * PAGE,
	HEADROOM_PAGES = 16,
	WAVES = 1,
	DAEMON_RING_FD = 3,
	MIN_SAFE_FD = 16,
	RINGD_INTERVAL_MS = 250,
	RINGD_SWAPPINESS = 201,
	RINGD_HOLD_MS = 2000,
	RINGD_DRAIN_MS = 300,
	READBACK_SETTLE_MS = 2400,
	DAEMON_LINE_TIMEOUT_MS = 8000,
	PARENT_IO_TIMEOUT_MS = 15000,
	TRIGGER_TIMEOUT_MS = 8000,
	POST_CHARGE_POLL_MS = 50,
	DAEMON_STOP_TIMEOUT_MS = 2500,
	MAX_SAMPLES_PER_WAVE = 16,
};

struct bm256 {
	uint64_t w[4];
};

struct area_state {
	struct bm256 present_bm;
	struct bm256 swapped_bm;
	struct bm256 unmapped_bm;
	struct bm256 mincore_bm;
	unsigned present_cnt;
	unsigned swapped_cnt;
	unsigned unmapped_cnt;
	unsigned mincore_cnt;
};

struct cg_point {
	unsigned long mem_cur;
	unsigned long swap_cur;
	unsigned long swapcached;
	unsigned long pswpout;
	unsigned long pswpin;
	unsigned long swpout_zero;
	unsigned long pgscan;
	unsigned long pgsteal;
	unsigned long pgscan_direct;
	unsigned long pgsteal_direct;
	unsigned long max_events;
	unsigned long oom;
	unsigned long oom_kill;
};

struct cg_arm_reply {
	struct cg_point before;
	unsigned long limit;
	unsigned long setup_max_delta;
	unsigned long setup_steal_delta;
};

struct cg_settle_reply {
	uint64_t wait_us;
	unsigned long pswpin;
};

struct stage_snap {
	struct area_state anon;
	struct area_state file;
	struct cg_point cg;
	int skipped;
};

struct exit_info {
	char status[32];
	char reason[32];
	uint64_t samples;
	uint64_t armed;
	uint64_t dones;
	uint64_t canceled;
	uint64_t confirmed;
	uint64_t rejected;
	uint64_t resets;
	uint64_t resyncs;
	uint64_t empty_wakeups;
	uint64_t unsettled;
	bool has_unsettled;
	uint64_t charge_confirmed;
	uint64_t drain_runs;
	uint64_t drain_confirmed;
	uint64_t drain_unreclaimed;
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
			fprintf(stderr, "mglru-swap-fixture error: %s\n", why);
		fflush(stderr);
		_exit(2);
	}
}

static void fail_verify(const char *why)
{
	terminate_daemon_bounded();
	fprintf(stderr, "mglru-swap-fixture FAIL: %s\n", why);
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

static int read_cg_point_noexit(struct cg_point *pt)
{
	memset(pt, 0, sizeof(*pt));
	if (read_u64_file_noexit(CG "memory.current", &pt->mem_cur) != 0 ||
	    read_u64_file_noexit(CG "memory.swap.current", &pt->swap_cur) != 0)
		return -1;

	FILE *fs = fopen(CG "memory.stat", "r");
	char key[128];
	unsigned long val = 0;
	unsigned stat_mask = 0;

	if (!fs)
		return -1;
	while (fscanf(fs, "%127s %lu", key, &val) == 2) {
		if (!strcmp(key, "swapcached")) {
			pt->swapcached = val;
			stat_mask |= 1U << 0;
		} else if (!strcmp(key, "pswpout")) {
			pt->pswpout = val;
			stat_mask |= 1U << 1;
		} else if (!strcmp(key, "pswpin")) {
			pt->pswpin = val;
			stat_mask |= 1U << 2;
		} else if (!strcmp(key, "pgscan")) {
			pt->pgscan = val;
			stat_mask |= 1U << 3;
		} else if (!strcmp(key, "pgsteal")) {
			pt->pgsteal = val;
			stat_mask |= 1U << 4;
		} else if (!strcmp(key, "pgscan_direct")) {
			pt->pgscan_direct = val;
			stat_mask |= 1U << 5;
		} else if (!strcmp(key, "pgsteal_direct")) {
			pt->pgsteal_direct = val;
			stat_mask |= 1U << 6;
		} else if (!strcmp(key, "swpout_zero")) {
			pt->swpout_zero = val;
		}
	}
	fclose(fs);
	if (stat_mask != 0x7fU)
		return -1;

	FILE *fe = fopen(CG "memory.events", "r");
	unsigned ev_mask = 0;

	if (!fe)
		return -1;
	while (fscanf(fe, "%127s %lu", key, &val) == 2) {
		if (!strcmp(key, "max")) {
			pt->max_events = val;
			ev_mask |= 1U << 0;
		} else if (!strcmp(key, "oom")) {
			pt->oom = val;
			ev_mask |= 1U << 1;
		} else if (!strcmp(key, "oom_kill")) {
			pt->oom_kill = val;
			ev_mask |= 1U << 2;
		}
	}
	fclose(fe);
	return ev_mask == 0x7U ? 0 : -1;
}

/* One fresh memory.stat read after the deadline, independent of the
 * observed counters. Retry interrupted sleeps against the same deadline.
 */
static int read_settled_noexit(struct cg_settle_reply *rep)
{
	struct cg_point pt;
	uint64_t start = now_ns();
	uint64_t deadline = start + READBACK_SETTLE_MS * UINT64_C(1000000);
	struct timespec until = {
		.tv_sec = deadline / UINT64_C(1000000000),
		.tv_nsec = deadline % UINT64_C(1000000000),
	};
	int rc;

	do {
		rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL);
	} while (rc == EINTR);
	if (rc)
		return -1;
	rep->wait_us = (now_ns() - start) / 1000;
	if (read_cg_point_noexit(&pt) != 0)
		return -1;
	rep->pswpin = pt.pswpin;
	return 0;
}

/* Heap-free read of memory.events 'max' counter for use inside owner while
 * memory.max is active on pagerlab (avoids stdio malloc inside pagerlab).
 */
static int read_max_event_raw_noexit(unsigned long *max_out)
{
	char buf[256];
	int fd = open(CG "memory.events", O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return -1;
	ssize_t n = read(fd, buf, sizeof(buf) - 1);

	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';

	const char *p = buf;

	while (*p) {
		if (!strncmp(p, "max ", 4)) {
			char *end = NULL;
			unsigned long v;

			errno = 0;
			v = strtoul(p + 4, &end, 10);
			if (errno || end == p + 4)
				return -1;
			*max_out = v;
			return 0;
		}
		const char *nl = strchr(p, '\n');

		if (!nl)
			break;
		p = nl + 1;
	}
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

/* Strictly nonzero [1..251] reproducible data generators. */
static unsigned char file_tag(size_t i)
{
	return (unsigned char)(1U + ((i / (size_t)PAGE) * 13U + i / 251U) % 251U);
}

static unsigned char anon_tag(size_t i)
{
	return (unsigned char)(1U + ((i / (size_t)PAGE) * 17U +
				     (i % (size_t)PAGE) * 3U + i / 251U) % 251U);
}

static unsigned char pressure_byte(unsigned page_idx, unsigned off)
{
	return (unsigned char)(1U + (page_idx * 37U + off * 7U + 11U) % 251U);
}

static void fill_pressure_page(unsigned char *pressure, unsigned page_idx)
{
	volatile unsigned char *dst = pressure + (size_t)page_idx * PAGE;

	for (unsigned off = 0; off < (unsigned)PAGE; off++)
		dst[off] = pressure_byte(page_idx, off);
}

/* 256-bit bitmap helpers for exact page-level PTE, mincore, & slot checks. */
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

static bool bm_is_subset(const struct bm256 *sub, const struct bm256 *sup)
{
	struct bm256 diff = bm_andnot(sub, sup);

	return bm_is_zero(&diff);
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

/* Snapshot per-page PTE state (present / swapped / unmapped) via pagemap bits
 * 63..62 ONLY (immediately zeroing raw pagemap words so no PFN or swap entry
 * is ever kept in memory) together with mincore cache residency.
 */
static void snapshot_area_state(int pagemap_fd, unsigned char *area, struct area_state *out)
{
	unsigned char vec[TEST_PAGES];
	uint64_t raw[TEST_PAGES];
	uintptr_t base_vfn = (uintptr_t)area / (uintptr_t)PAGE;

	memset(out, 0, sizeof(*out));
	check_owner(mincore(area, TEST_LEN, vec) == 0, "mincore");

	ssize_t got = pread(pagemap_fd, raw, sizeof(raw),
			    (off_t)(base_vfn * sizeof(uint64_t)));

	check_owner(got == (ssize_t)sizeof(raw), "pread pagemap");
	for (unsigned i = 0; i < TEST_PAGES; i++) {
		uint64_t hi = (raw[i] >> 62) & UINT64_C(3);
		bool pres = (hi & UINT64_C(2)) != 0;
		bool swap = (hi & UINT64_C(1)) != 0;

		check_owner(!(pres && swap), "pagemap mutually exclusive bits");
		if (pres)
			bm_set(&out->present_bm, i);
		else if (swap)
			bm_set(&out->swapped_bm, i);
		else
			bm_set(&out->unmapped_bm, i);
		if (vec[i] & 1U)
			bm_set(&out->mincore_bm, i);
	}
	volatile uint64_t *scrub = raw;

	for (unsigned i = 0; i < TEST_PAGES; i++)
		scrub[i] = 0;

	out->present_cnt = bm_popcount(&out->present_bm);
	out->swapped_cnt = bm_popcount(&out->swapped_bm);
	out->unmapped_cnt = bm_popcount(&out->unmapped_bm);
	out->mincore_cnt = bm_popcount(&out->mincore_bm);
}

static void request_cg_snapshot(int to_parent, int from_parent, struct cg_point *out)
{
	unsigned char cmd = 'S';

	check_owner(write_full_noexit(to_parent, &cmd, 1) == 0, "send S to parent");
	check_owner(read_full_bounded(from_parent, out, sizeof(*out),
				      PARENT_IO_TIMEOUT_MS) == 1,
		    "read cg_point from parent");
}

static void capture_stage(int pagemap_fd, unsigned char *anon, unsigned char *file,
			  int to_parent, int from_parent, int skipped,
			  struct stage_snap *out)
{
	memset(out, 0, sizeof(*out));
	out->skipped = skipped;
	snapshot_area_state(pagemap_fd, anon, &out->anon);
	snapshot_area_state(pagemap_fd, file, &out->file);
	request_cg_snapshot(to_parent, from_parent, &out->cg);
}

static void print_stage(const char *stage_name, const struct stage_snap *s)
{
	char ap[65], as[65], au[65], ac[65], fp[65], fc[65];

	bm_fmt(&s->anon.present_bm, ap);
	bm_fmt(&s->anon.swapped_bm, as);
	bm_fmt(&s->anon.unmapped_bm, au);
	bm_fmt(&s->anon.mincore_bm, ac);
	bm_fmt(&s->file.present_bm, fp);
	bm_fmt(&s->file.mincore_bm, fc);

	printf("MGLRU_SWAP_STAGE stage=%s skipped=%d"
	       " anon_present=%u anon_swapped=%u anon_unmapped=%u anon_mincore=%u"
	       " file_present=%u file_swapped=%u file_unmapped=%u file_mincore=%u"
	       " mem_cur=%lu swap_cur=%lu swapcached=%lu pswpout=%lu pswpin=%lu swpout_zero=%lu"
	       " pgscan=%lu pgsteal=%lu pgscan_direct=%lu pgsteal_direct=%lu"
	       " max_events=%lu oom=%lu oom_kill=%lu"
	       " anon_pres_bm=%s anon_swap_bm=%s anon_unmap_bm=%s anon_cache_bm=%s"
	       " file_pres_bm=%s file_cache_bm=%s\n",
	       stage_name, s->skipped,
	       s->anon.present_cnt, s->anon.swapped_cnt,
	       s->anon.unmapped_cnt, s->anon.mincore_cnt,
	       s->file.present_cnt, s->file.swapped_cnt,
	       s->file.unmapped_cnt, s->file.mincore_cnt,
	       s->cg.mem_cur, s->cg.swap_cur, s->cg.swapcached,
	       s->cg.pswpout, s->cg.pswpin, s->cg.swpout_zero,
	       s->cg.pgscan, s->cg.pgsteal,
	       s->cg.pgscan_direct, s->cg.pgsteal_direct,
	       s->cg.max_events, s->cg.oom, s->cg.oom_kill,
	       ap, as, au, ac, fp, fc);
	fflush(stdout);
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

static int create_bound_region(int ctl, unsigned char *anon, unsigned char *file, unsigned pages)
{
	int rfd = ioctl(ctl, UP_PRE_REGION_CREATE);
	struct up_anon_region reg = { .start = (uintptr_t)anon, .pages = pages, .reserved = 0 };

	check_owner(rfd >= 0, "region create");
	check_owner(!ioctl(rfd, UP_PRE_REGION_SET, &reg), "region set anon");
	reg.start = (uintptr_t)file;
	check_owner(!ioctl(rfd, UP_PRE_REGION_FILE_SET, &reg), "region set file");
	return rfd;
}

/* Re-read the 128-page hot anonymous half and all 256 file pages on every
 * SAMPLE tick so hot anon promotes in MGLRU and all file pages stay active.
 */
static void touch_hot_working_set(unsigned char *anon, unsigned hot_start, unsigned char *file)
{
	__asm__ volatile("" ::: "memory");
	for (unsigned i = hot_start; i < hot_start + HALF_PAGES; i++) {
		size_t off = (size_t)i * PAGE;

		check_owner(((volatile unsigned char *)anon)[off] == anon_tag(off),
			    "touch hot anon");
	}
	for (unsigned i = 0; i < TEST_PAGES; i++) {
		size_t off = (size_t)i * PAGE;

		check_owner(((volatile unsigned char *)file)[off] == file_tag(off),
			    "touch active file");
	}
	__asm__ volatile("" ::: "memory");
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

static bool lr_wait_readable(const struct line_reader *lr, int timeout_ms)
{
	if (lr->len > 0 || lr->eof)
		return true;
	fd_set rfds;
	struct timeval tv = {
		.tv_sec = timeout_ms / 1000,
		.tv_usec = (timeout_ms % 1000) * 1000,
	};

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

/* Parse comma-separated anonymous slot list (encoded directly as 0..255)
 * and verify uniqueness and membership within [range_start, range_start + range_len).
 */
static bool parse_anon_slots_in_range(const char *s, unsigned expected_count,
				      unsigned range_start, unsigned range_len,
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
		if (slot < range_start || slot >= range_start + range_len || slot >= TEST_PAGES)
			return false;
		unsigned idx = (unsigned)slot;

		if (bm_test(mask_out, idx))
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

static bool parse_u64_token(const char *val, uint64_t *out)
{
	char *end = NULL;

	if (!val || *val < '0' || *val > '9')
		return false;
	errno = 0;
	unsigned long long v = strtoull(val, &end, 10);

	if (errno || !end || *end != '\0')
		return false;
	*out = (uint64_t)v;
	return true;
}

/* Parse anon-mode EXIT line, preserving optional unsettled=<n> field. */
static bool parse_anon_exit_line(const char *line, struct exit_info *out)
{
	char copy[1024];
	size_t l = strlen(line);

	memset(out, 0, sizeof(*out));
	if (l >= sizeof(copy) || strncmp(line, "EXIT ", 5) != 0)
		return false;
	memcpy(copy, line + 5, l - 5 + 1);

	unsigned step = 0;
	char *save = NULL;

	for (char *tok = strtok_r(copy, " ", &save); tok; tok = strtok_r(NULL, " ", &save)) {
		char *eq = strchr(tok, '=');

		if (!eq)
			return false;
		*eq = '\0';
		const char *k = tok;
		const char *v = eq + 1;

		if (step == 11 && !strcmp(k, "unsettled")) {
			if (!parse_u64_token(v, &out->unsettled))
				return false;
			out->has_unsettled = true;
			continue;
		}

		switch (step) {
		case 0: {
			size_t vl = strlen(v);

			if (strcmp(k, "status") != 0 || vl == 0 || vl >= sizeof(out->status))
				return false;
			memcpy(out->status, v, vl + 1);
			break;
		}
		case 1: {
			size_t vl = strlen(v);

			if (strcmp(k, "reason") != 0 || vl == 0 || vl >= sizeof(out->reason))
				return false;
			memcpy(out->reason, v, vl + 1);
			break;
		}
		case 2:
			if (strcmp(k, "samples") != 0 || !parse_u64_token(v, &out->samples))
				return false;
			break;
		case 3:
			if (strcmp(k, "armed") != 0 || !parse_u64_token(v, &out->armed))
				return false;
			break;
		case 4:
			if (strcmp(k, "dones") != 0 || !parse_u64_token(v, &out->dones))
				return false;
			break;
		case 5:
			if (strcmp(k, "canceled") != 0 || !parse_u64_token(v, &out->canceled))
				return false;
			break;
		case 6:
			if (strcmp(k, "confirmed") != 0 || !parse_u64_token(v, &out->confirmed))
				return false;
			break;
		case 7:
			if (strcmp(k, "rejected") != 0 || !parse_u64_token(v, &out->rejected))
				return false;
			break;
		case 8:
			if (strcmp(k, "resets") != 0 || !parse_u64_token(v, &out->resets))
				return false;
			break;
		case 9:
			if (strcmp(k, "resyncs") != 0 || !parse_u64_token(v, &out->resyncs))
				return false;
			break;
		case 10:
			if (strcmp(k, "empty_wakeups") != 0 ||
			    !parse_u64_token(v, &out->empty_wakeups))
				return false;
			break;
		case 11:
			if (strcmp(k, "charge_confirmed") != 0 ||
			    !parse_u64_token(v, &out->charge_confirmed))
				return false;
			break;
		case 12:
			if (strcmp(k, "drain_runs") != 0 || !parse_u64_token(v, &out->drain_runs))
				return false;
			break;
		case 13:
			if (strcmp(k, "drain_confirmed") != 0 ||
			    !parse_u64_token(v, &out->drain_confirmed))
				return false;
			break;
		case 14:
			if (strcmp(k, "drain_unreclaimed") != 0 ||
			    !parse_u64_token(v, &out->drain_unreclaimed))
				return false;
			break;
		default:
			return false;
		}
		step++;
	}
	return step == 15;
}

static void spawn_ringd_anon_daemon(int *ring_fd_inout, struct line_reader *lr_out)
{
	int from_daemon[2], sync_pipe[2];
	int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);

	check_owner(devnull >= 0, "open /dev/null");
	check_owner(!pipe2(from_daemon, O_CLOEXEC) && !pipe2(sync_pipe, O_CLOEXEC),
		    "daemon pipes");

	pid_t daemon = fork();

	check_owner(daemon >= 0, "fork daemon");
	if (!daemon) {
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

		char ring_str[16], int_str[16], batch_str[16], sw_str[16];
		char hold_str[16], dones_str[16], drain_str[16];

		if (snprintf(ring_str, sizeof(ring_str), "%d", DAEMON_RING_FD) <= 0 ||
		    snprintf(int_str, sizeof(int_str), "%u", (unsigned)RINGD_INTERVAL_MS) <= 0 ||
		    snprintf(batch_str, sizeof(batch_str), "%u", (unsigned)UP_MGLRU_BATCH) <= 0 ||
		    snprintf(sw_str, sizeof(sw_str), "%u", (unsigned)RINGD_SWAPPINESS) <= 0 ||
		    snprintf(hold_str, sizeof(hold_str), "%u", (unsigned)RINGD_HOLD_MS) <= 0 ||
		    snprintf(dones_str, sizeof(dones_str), "%u", (unsigned)WAVES) <= 0 ||
		    snprintf(drain_str, sizeof(drain_str), "%u", (unsigned)RINGD_DRAIN_MS) <= 0)
			_exit(126);

		execl("/bin/upager-ringd", "upager-ringd",
		      "--ring-fd", ring_str,
		      "--interval-ms", int_str,
		      "--batch", batch_str,
		      "--swappiness", sw_str,
		      "--hold-ms", hold_str,
		      "--max-dones", dones_str,
		      "--mode", "anon",
		      "--drain-ms", drain_str,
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

static int run_owner_child(const char *mode, int cold1, int swap_enabled,
			   int to_parent, int from_parent)
{
	unsigned cold_start = cold1 ? HALF_PAGES : 0;
	unsigned hot_start = cold1 ? 0 : HALF_PAGES;
	struct bm256 cold_mask = bm_half(cold1);
	struct bm256 hot_mask = bm_not(&cold_mask);
	struct bm256 full_bm = bm_all();

	cpu_set_t cpus;
	unsigned char *scratch = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
				      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	check_owner(scratch != MAP_FAILED, "scratch");
	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	check_owner(!sched_setaffinity(0, sizeof(cpus), &cpus), "pin cpu0");
	*(volatile unsigned char *)scratch = 1;

	/* Enter non-root pagerlab cgroup and let root parent initialize quotas. */
	control_owner(CG "cgroup.procs", "0");
	unsigned char cmd_b = 'I', ack_b = 0;

	check_owner(write_full_noexit(to_parent, &cmd_b, 1) == 0, "send I to parent");
	check_owner(read_full_bounded(from_parent, &ack_b, 1, PARENT_IO_TIMEOUT_MS) == 1 &&
		    ack_b == 'K', "wait K from parent");

	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	int disk = open("/dev/vdb", O_RDONLY | O_CLOEXEC);
	int pm_fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);

	check_owner(ctl >= 0 && disk >= 0 && pm_fd >= 0, "open devices/pagemap");

	void *anon_guard = NULL, *press_guard = NULL;
	size_t anon_guard_len = 0, press_guard_len = 0;
	unsigned char *anon = alloc_guarded_anon(TEST_LEN, &anon_guard, &anon_guard_len);
	/* Mark the private anonymous test VMA MADV_DONTFORK before touching
	 * pages or spawning the daemon so fork() never inherits test data or
	 * clears PageAnonExclusive (preserving swap PTE exclusive markers).
	 */
	check_owner(!madvise(anon, TEST_LEN, MADV_DONTFORK), "madvise anon MADV_DONTFORK");
	unsigned char *file = map_file_slice(disk, 0, TEST_LEN);
	unsigned char *pressure = alloc_guarded_anon(PRESSURE_LEN, &press_guard, &press_guard_len);

	/* Initialize all 256 anon and verify all 256 file pages with nonzero data. */
	for (size_t i = 0; i < TEST_LEN; i++) {
		anon[i] = anon_tag(i);
		check_owner(((volatile unsigned char *)file)[i] == file_tag(i),
			    "initial file touch");
	}

	/* Keep all 256 file pages active in classic LRU from the outset while
	 * leaving both anon halves completely symmetric for MGLRU aging.
	 */
	int self_mem = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);

	check_owner(self_mem >= 0, "open /proc/self/mem");
	for (unsigned pass = 0; pass < 3; pass++) {
		for (unsigned i = 0; i < TEST_PAGES; i++) {
			size_t off = (size_t)i * PAGE;
			unsigned char c = 0;

			check_owner(pread(self_mem, &c, 1,
					  (off_t)((uintptr_t)(file + off))) == 1 &&
				    c == file_tag(off), "warm active file");
		}
	}
	close(self_mem);
	check_owner(!madvise(scratch, PAGE, MADV_COLD), "drain lru batch");

	int rfd = create_bound_region(ctl, anon, file, TEST_PAGES);
	uint32_t nid = 0;

	check_owner(!ioctl(rfd, UP_PRE_MGLRU_ENABLE, &nid), "mglru enable");

	int ring_fd = ioctl(rfd, UP_PRE_MGLRU_RING, 0);

	check_owner(ring_fd >= 0, "open ring_fd");

	/* Stage 1 (baseline): no pressure, before daemon starts. */
	struct stage_snap st_base, st_unarmed, st_armed, st_charge, st_drain, st_readback;

	capture_stage(pm_fd, anon, file, to_parent, from_parent, 0, &st_base);

	struct line_reader lr;

	spawn_ringd_anon_daemon(&ring_fd, &lr);

	char line[1024];
	int lrc = lr_read_line(&lr, line, sizeof(line), DAEMON_LINE_TIMEOUT_MS);

	check_owner(lrc == 1, "read daemon READY");
	printf("MGLRU_SWAP_%s\n", line);
	fflush(stdout);

	char expected_ready[256];
	int rn = snprintf(expected_ready, sizeof(expected_ready),
			  "READY status=ok window=4 ring_fd=%d interval_ms=%u hold_ms=%u "
			  "swappiness=%u batch=%u slots=%u mode=anon drain=1 drain_ms=%u",
			  DAEMON_RING_FD, (unsigned)RINGD_INTERVAL_MS, (unsigned)RINGD_HOLD_MS,
			  (unsigned)RINGD_SWAPPINESS, (unsigned)UP_MGLRU_BATCH,
			  (unsigned)(2U * UP_MGLRU_PAGES), (unsigned)RINGD_DRAIN_MS);

	check_owner(rn > 0 && (size_t)rn < sizeof(expected_ready), "format expected ready");
	if (strcmp(line, expected_ready) != 0)
		fail_verify("daemon READY line mismatch");

	bool owner_cg_ok = pid_in_cg2(getpid(), "/pagerlab");
	bool daemon_cg_ok = pid_in_cg2(g_daemon_pid, "/") && pid_in_cg2(getppid(), "/");
	int owner_ring_closed = (ring_fd == -1) ? 1 : 0;

	printf("MGLRU_SWAP_SETUP mode=%s swap_enabled=%d pages=%u half=%u waves=%u batch=%u "
	       "interval_ms=%u hold_ms=%u drain_ms=%u anon_slots=0..%u cold_slots=%u..%u "
	       "hot_slots=%u..%u file_slots=%u..%u owner_cg=%s daemon_cg=%s "
	       "stdin_devnull=1 owner_ring_closed=%d nonzero_init=1\n",
	       mode, swap_enabled, (unsigned)TEST_PAGES, (unsigned)HALF_PAGES,
	       (unsigned)WAVES, (unsigned)UP_MGLRU_BATCH, (unsigned)RINGD_INTERVAL_MS,
	       (unsigned)RINGD_HOLD_MS, (unsigned)RINGD_DRAIN_MS,
	       (unsigned)(TEST_PAGES - 1),
	       cold_start, cold_start + HALF_PAGES - 1,
	       hot_start, hot_start + HALF_PAGES - 1,
	       (unsigned)UP_MGLRU_PAGES, (unsigned)(UP_MGLRU_PAGES + TEST_PAGES - 1),
	       owner_cg_ok ? "pagerlab" : "bad",
	       daemon_cg_ok ? "root" : "bad",
	       owner_ring_closed);
	fflush(stdout);
	if (!owner_cg_ok || !daemon_cg_ok || !owner_ring_closed)
		fail_verify("process/cgroup/ring_fd separation check failed");

	print_stage("baseline", &st_base);

	uint64_t total_samples = 0, last_epoch = 0, hot_touches = 0;
	uint32_t max_nr_gens = 0, hot_young_rounds = 0;
	bool captured_unarmed = false;
	uint64_t pending_epoch = 0;
	unsigned pending_picks = 0;
	char pending_slots[512] = "";
	unsigned nom_indices[UP_MGLRU_BATCH] = { 0 };
	struct bm256 nominated_bm;

	bm_zero(&nominated_bm);

	char arm_status[32] = "", arm_slots[512] = "";
	int arm_errno = -1;
	uint64_t arm_epoch = 0;
	unsigned arm_count = 0, arm_hold_ms = 0;
	int arm_ok = 0;

	/* Pre-pressure 250ms timerfd warmup & aging loop until ARMED. */
	for (;;) {
		lrc = lr_read_line(&lr, line, sizeof(line), DAEMON_LINE_TIMEOUT_MS);
		check_owner(lrc == 1, "read SAMPLE/ARMED from daemon");
		printf("MGLRU_SWAP_%s\n", line);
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

			/* Periodically re-read hot anon half + all active file pages. */
			touch_hot_working_set(anon, hot_start, file);
			hot_touches++;

			total_samples++;
			if (total_samples > MAX_SAMPLES_PER_WAVE)
				fail_verify("exceeded bounded samples before ARMED");
			if (sample_idx != total_samples || epoch != last_epoch + 1)
				fail_verify("non-monotonic SAMPLE index or epoch");
			last_epoch = epoch;

			if (nid_v != 0 || full != (total_samples == 1 ? 1U : 0U) ||
			    anon_pages != TEST_PAGES || file_pages != TEST_PAGES ||
			    anon_pres != TEST_PAGES || file_pres != TEST_PAGES ||
			    inval != 0 || tracked != 2U * TEST_PAGES ||
			    gap != 0 || aged > 1)
				fail_verify("SAMPLE inventory/accounting mismatch");

			if (nr_gens < 2 || nr_gens > 4 ||
			    max_seq < min_anon || max_seq - min_anon + 1 != nr_gens ||
			    min_file > max_seq)
				fail_verify("SAMPLE anon generation bounds mismatch");
			if (nr_gens > max_nr_gens)
				max_nr_gens = nr_gens;

			unsigned expected_hot_young = HALF_PAGES + TEST_PAGES;

			if (total_samples == 1) {
				if (young == 0 || picks != 0 ||
				    strcmp(slots_str, "-") != 0 ||
				    strcmp(upm, "warmup") != 0)
					fail_verify("SAMPLE 1 warmup fields mismatch");
			} else if (total_samples == 2) {
				if (young != expected_hot_young || picks != 0 ||
				    strcmp(slots_str, "-") != 0 ||
				    strcmp(upm, "warmup") != 0)
					fail_verify("SAMPLE 2 warmup fields mismatch");
				hot_young_rounds++;
				/* Stage 2 (unarmed): daemon live & sampling, not armed. */
				capture_stage(pm_fd, anon, file, to_parent, from_parent,
					      0, &st_unarmed);
				print_stage("unarmed", &st_unarmed);
				captured_unarmed = true;
			} else {
				if (young != expected_hot_young)
					fail_verify("post-warmup SAMPLE young != hot_anon+file");
				hot_young_rounds++;
				if (picks > 0) {
					if (pending_picks != 0 || picks != UP_MGLRU_BATCH ||
					    strcmp(upm, "ok") != 0)
						fail_verify("SAMPLE pick count/status mismatch");
					if (!parse_anon_slots_in_range(slots_str, picks,
								       cold_start, HALF_PAGES,
								       nom_indices,
								       &nominated_bm))
						fail_verify("SAMPLE slots escaped cold anon half");
					pending_epoch = epoch;
					pending_picks = picks;
					int sn = snprintf(pending_slots, sizeof(pending_slots),
							  "%s", slots_str);
					check_owner(sn > 0 && (size_t)sn < sizeof(pending_slots),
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

			if (m != 6)
				fail_verify("malformed ARMED line");
			if (!captured_unarmed || pending_picks != UP_MGLRU_BATCH ||
			    arm_count != UP_MGLRU_BATCH || arm_epoch != pending_epoch ||
			    arm_hold_ms != RINGD_HOLD_MS ||
			    strcmp(arm_slots, pending_slots) != 0 ||
			    total_samples < 4 || hot_young_rounds < 3)
				fail_verify("ARMED does not match preceding warmup/SAMPLE");
			if (!strcmp(arm_status, "ok") && arm_errno == 0) {
				arm_ok = 1;
			} else if (!swap_enabled && !strcmp(arm_status, "arm_error") &&
				   arm_errno > 0) {
				arm_ok = 0;
			} else {
				fail_verify("unexpected ARMED failure");
			}
			break;
		}

		fail_verify("unexpected daemon line while waiting for ARMED");
	}

	/* Stage 3 (armed): right after ARMED, before applying memory.max pressure. */
	capture_stage(pm_fd, anon, file, to_parent, from_parent, 0, &st_armed);
	print_stage("armed", &st_armed);

	/* Apply memory.max slightly above current via root parent. */
	cmd_b = 'R';
	struct cg_arm_reply arm_rep;

	check_owner(write_full_noexit(to_parent, &cmd_b, 1) == 0, "send R to parent");
	check_owner(read_full_bounded(from_parent, &arm_rep, sizeof(arm_rep),
				      PARENT_IO_TIMEOUT_MS) == 1,
		    "read cg_arm_reply from parent");

	/* Fault pressure pages one by one; stop immediately on first charge reclaim. */
	uint64_t t0 = now_ns();
	uint64_t elapsed_ms = 0;
	unsigned press_cursor = 0;
	unsigned pages_written = 0;
	int triggered = 0;

	while (press_cursor < PRESSURE_PAGES) {
		fill_pressure_page(pressure, press_cursor);
		press_cursor++;
		pages_written++;

		if (arm_ok && lr_wait_readable(&lr, 0)) {
			triggered = 1;
			elapsed_ms = (now_ns() - t0) / UINT64_C(1000000);
			break;
		}

		unsigned long max_now = 0;

		if (read_max_event_raw_noexit(&max_now) == 0 &&
		    max_now > arm_rep.before.max_events) {
			if (arm_ok && lr_wait_readable(&lr, POST_CHARGE_POLL_MS)) {
				triggered = 1;
				elapsed_ms = (now_ns() - t0) / UINT64_C(1000000);
				break;
			}
			if (!swap_enabled) {
				unsigned char fvec[TEST_PAGES];

				check_owner(mincore(file, TEST_LEN, fvec) == 0,
					    "mincore file noswap");
				unsigned fres = 0;

				for (unsigned i = 0; i < TEST_PAGES; i++)
					fres += (fvec[i] & 1U);
				if (fres < TEST_PAGES) {
					triggered = 1;
					elapsed_ms = (now_ns() - t0) / UINT64_C(1000000);
					break;
				}
			}
		}

		elapsed_ms = (now_ns() - t0) / UINT64_C(1000000);
		if (elapsed_ms >= TRIGGER_TIMEOUT_MS)
			break;
	}

	/* Lift memory.max immediately via root parent so DRAIN window is clean. */
	cmd_b = 'D';
	struct cg_point cg_wave_end;

	check_owner(write_full_noexit(to_parent, &cmd_b, 1) == 0, "send D to parent");
	check_owner(read_full_bounded(from_parent, &cg_wave_end, sizeof(cg_wave_end),
				      PARENT_IO_TIMEOUT_MS) == 1,
		    "read cg_wave_end from parent");

	char done_status[32] = "none", done_slots[512] = "-", done_reason[32] = "none";
	int done_code = -1;
	uint64_t done_epoch = 0;
	unsigned done_count = 0, done_iso = 0, done_po = 0, done_rec = 0, done_recent = 0;
	unsigned done_confirmed = 0, done_rejected = 0, done_pending = 0, done_po_unrec = 0;
	bool done_parsed_ok = false;
	bool saw_unsettled = false;

	struct bm256 charge_iso_bm, charge_po_bm, charge_rec_bm, charge_pend_bm, charge_recent_bm;

	bm_zero(&charge_iso_bm);
	bm_zero(&charge_po_bm);
	bm_zero(&charge_rec_bm);
	bm_zero(&charge_pend_bm);
	bm_zero(&charge_recent_bm);

	if (arm_ok) {
		lrc = lr_read_line(&lr, line, sizeof(line), DAEMON_LINE_TIMEOUT_MS);
		check_owner(lrc == 1, "read DONE from daemon");
		printf("MGLRU_SWAP_%s\n", line);
		fflush(stdout);

		if (!strncmp(line, "UNSETTLED ", 10)) {
			saw_unsettled = true;
		} else {
			char extra = 0;
			int dm = sscanf(line,
					"DONE status=%31s code=%d epoch=%" SCNu64
					" count=%u slots=%511s"
					" isolated=0x%x pageout=0x%x reclaimed=0x%x recent=0x%x"
					" confirmed=%u rejected=%u reason=%31s"
					" pending=%u pageout_unreclaimed=%u%c",
					done_status, &done_code, &done_epoch,
					&done_count, done_slots,
					&done_iso, &done_po, &done_rec, &done_recent,
					&done_confirmed, &done_rejected, done_reason,
					&done_pending, &done_po_unrec, &extra);

			if (dm == 14 && done_epoch == arm_epoch &&
			    done_count == UP_MGLRU_BATCH &&
			    !strcmp(done_slots, arm_slots)) {
				done_parsed_ok = true;
				if (done_code == 0) {
					for (unsigned i = 0; i < done_count; i++) {
						unsigned idx = nom_indices[i];

						if (done_iso & (1U << i))
							bm_set(&charge_iso_bm, idx);
						if (done_po & (1U << i))
							bm_set(&charge_po_bm, idx);
						if (done_rec & (1U << i))
							bm_set(&charge_rec_bm, idx);
						if ((done_po & ~done_rec) & (1U << i))
							bm_set(&charge_pend_bm, idx);
						if (done_recent & (1U << i))
							bm_set(&charge_recent_bm, idx);
					}
				}
			}
		}
	} else {
		done_parsed_ok = true;
	}

	/* Stage 4 (charge_done): immediately after DONE, before 300ms DRAIN fires. */
	capture_stage(pm_fd, anon, file, to_parent, from_parent, 0, &st_charge);
	print_stage("charge_done", &st_charge);

	int drain_ran = 0;
	char drain_status[32] = "skipped", drain_slots[512] = "-", drain_reason[32] = "skipped";
	int drain_code = 0;
	uint64_t drain_epoch = 0;
	unsigned drain_count = 0, drain_iso = 0, drain_po = 0, drain_rec = 0, drain_recent = 0;
	unsigned drain_charge_conf = 0, drain_conf = 0, drain_unrec = 0, drain_rej = 0;
	bool drain_parsed_ok = false;
	struct bm256 drain_cand_bm, drain_iso_bm, drain_rec_bm;

	bm_zero(&drain_cand_bm);
	bm_zero(&drain_iso_bm);
	bm_zero(&drain_rec_bm);

	if (arm_ok && !saw_unsettled && done_parsed_ok && done_code == 0) {
		lrc = lr_read_line(&lr, line, sizeof(line), DAEMON_LINE_TIMEOUT_MS);
		check_owner(lrc == 1, "read DRAIN from daemon");
		printf("MGLRU_SWAP_%s\n", line);
		fflush(stdout);

		char extra = 0;
		int drm = sscanf(line,
				 "DRAIN status=%31s code=%d epoch=%" SCNu64
				 " count=%u slots=%511s"
				 " isolated=0x%x pageout=0x%x reclaimed=0x%x recent=0x%x"
				 " charge_confirmed=%u drain_confirmed=%u unreclaimed=%u"
				 " rejected=%u reason=%31s%c",
				 drain_status, &drain_code, &drain_epoch,
				 &drain_count, drain_slots,
				 &drain_iso, &drain_po, &drain_rec, &drain_recent,
				 &drain_charge_conf, &drain_conf, &drain_unrec,
				 &drain_rej, drain_reason, &extra);

		drain_ran = 1;
		if (drm == 14 && drain_epoch == arm_epoch &&
		    drain_charge_conf == done_confirmed &&
		    drain_count == done_pending) {
			unsigned drain_indices[UP_MGLRU_BATCH] = { 0 };

			if (drain_count == 0) {
				if (!strcmp(drain_status, "none") && drain_code == 0 &&
				    !strcmp(drain_slots, "-") &&
				    drain_iso == 0 && drain_po == 0 &&
				    drain_rec == 0 && drain_recent == 0 &&
				    drain_conf == 0 && drain_unrec == 0 && drain_rej == 0 &&
				    !strcmp(drain_reason, "no_candidates"))
					drain_parsed_ok = true;
			} else if (parse_anon_slots_in_range(drain_slots, drain_count,
							     cold_start, HALF_PAGES,
							     drain_indices, &drain_cand_bm) &&
				   bm_eq(&drain_cand_bm, &charge_pend_bm)) {
				/* Settle DRAIN masks strictly by DRAIN's own slots[j] order. */
				uint32_t valid_bits = drain_count == 32 ?
						      0xffffffffU : ((1U << drain_count) - 1U);

				if (drain_code == 0 && !strcmp(drain_status, "ok") &&
				    !strcmp(drain_reason, "drain") &&
				    drain_po == 0 &&
				    (drain_iso & ~valid_bits) == 0 &&
				    (drain_rec & ~valid_bits) == 0 &&
				    (drain_recent & ~valid_bits) == 0 &&
				    (drain_rec & ~drain_iso) == 0 &&
				    drain_conf == (unsigned)__builtin_popcount(drain_rec) &&
				    drain_unrec == drain_count - drain_conf &&
				    drain_rej == drain_count - drain_conf) {
					for (unsigned j = 0; j < drain_count; j++) {
						if (drain_iso & (1U << j))
							bm_set(&drain_iso_bm, drain_indices[j]);
						if (drain_rec & (1U << j))
							bm_set(&drain_rec_bm, drain_indices[j]);
					}
					drain_parsed_ok = true;
				} else if (drain_code < 0 &&
					   strcmp(drain_status, "ok") != 0 &&
					   strcmp(drain_status, "none") != 0 &&
					   drain_iso == 0 && drain_po == 0 &&
					   drain_rec == 0 && drain_recent == 0 &&
					   drain_conf == 0 &&
					   drain_unrec == drain_count &&
					   drain_rej == drain_count) {
					drain_parsed_ok = true;
				}
			}
		}
		capture_stage(pm_fd, anon, file, to_parent, from_parent, 0, &st_drain);
	} else {
		drain_parsed_ok = (!saw_unsettled && done_parsed_ok);
		capture_stage(pm_fd, anon, file, to_parent, from_parent, 1, &st_drain);
	}
	print_stage("drain_done", &st_drain);

	/* If ARMED failed with arm_error in noswap, ask daemon via SIGTERM to exit cleanly. */
	if (!arm_ok && g_daemon_pid > 0)
		(void)kill(g_daemon_pid, SIGTERM);

	/* Read daemon EXIT line (draining any preceding UNSETTLED/SAMPLE lines in noswap). */
	struct exit_info ex;
	bool exit_parsed_ok = false;

	memset(&ex, 0, sizeof(ex));
	for (unsigned guard = 0; guard < 16; guard++) {
		lrc = lr_read_line(&lr, line, sizeof(line), DAEMON_LINE_TIMEOUT_MS);
		check_owner(lrc == 1, "read EXIT from daemon");
		printf("MGLRU_SWAP_%s\n", line);
		fflush(stdout);
		if (!strncmp(line, "UNSETTLED ", 10)) {
			saw_unsettled = true;
			continue;
		}
		if (!strncmp(line, "EXIT ", 5)) {
			exit_parsed_ok = parse_anon_exit_line(line, &ex);
			break;
		}
		if (!arm_ok && (!strncmp(line, "SAMPLE ", 7) || !strncmp(line, "ARMED ", 6)))
			continue;
		break;
	}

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

	/* Per-page attribution across charge, DRAIN, remaining swapcache, & native reclaim. */
	struct bm256 policy_touched_bm = bm_or(&charge_po_bm, &charge_rec_bm);
	struct bm256 unresolved_pend_bm = bm_andnot(&charge_pend_bm, &drain_rec_bm);
	struct bm256 policy_cached_charge_bm = bm_and(&charge_pend_bm,
						      &st_charge.anon.mincore_bm);
	struct bm256 policy_cached_final_bm = bm_and(&unresolved_pend_bm,
						     &st_drain.anon.mincore_bm);
	struct bm256 native_freed_pend_bm = bm_andnot(&unresolved_pend_bm,
						      &st_drain.anon.mincore_bm);
	struct bm256 native_anon_swap_bm = bm_andnot(&st_drain.anon.swapped_bm,
						     &policy_touched_bm);
	struct bm256 native_anon_ev_bm = bm_andnot(&native_anon_swap_bm,
						   &st_drain.anon.mincore_bm);
	struct bm256 native_anon_cache_bm = bm_and(&native_anon_swap_bm,
						   &st_drain.anon.mincore_bm);
	struct bm256 native_file_ev_bm = bm_andnot(&full_bm, &st_drain.file.mincore_bm);

	struct bm256 anon_evicted_drain_bm = bm_andnot(&full_bm, &st_drain.anon.mincore_bm);
	struct bm256 cold_anon_swap_bm = bm_and(&st_drain.anon.swapped_bm, &cold_mask);
	struct bm256 hot_anon_swap_bm = bm_and(&st_drain.anon.swapped_bm, &hot_mask);
	struct bm256 cold_anon_ev_bm = bm_and(&anon_evicted_drain_bm, &cold_mask);
	struct bm256 hot_anon_ev_bm = bm_and(&anon_evicted_drain_bm, &hot_mask);

	unsigned charge_iso_cnt = bm_popcount(&charge_iso_bm);
	unsigned charge_po_cnt = bm_popcount(&charge_po_bm);
	unsigned charge_rec_cnt = bm_popcount(&charge_rec_bm);
	unsigned charge_pend_cnt = bm_popcount(&charge_pend_bm);
	unsigned charge_recent_cnt = bm_popcount(&charge_recent_bm);
	unsigned drain_iso_cnt = bm_popcount(&drain_iso_bm);
	unsigned drain_rec_cnt = bm_popcount(&drain_rec_bm);
	unsigned drain_unrec_cnt = drain_ran ? drain_unrec : 0;
	unsigned policy_confirmed = charge_rec_cnt + drain_rec_cnt;
	unsigned policy_cached_charge_cnt = bm_popcount(&policy_cached_charge_bm);
	unsigned policy_cached_final_cnt = bm_popcount(&policy_cached_final_bm);
	unsigned native_freed_pend_cnt = bm_popcount(&native_freed_pend_bm);
	unsigned native_anon_swap_cnt = bm_popcount(&native_anon_swap_bm);
	unsigned native_anon_ev_cnt = bm_popcount(&native_anon_ev_bm);
	unsigned native_anon_cache_cnt = bm_popcount(&native_anon_cache_bm);
	unsigned native_file_ev_cnt = bm_popcount(&native_file_ev_bm);
	unsigned cold_anon_swap_cnt = bm_popcount(&cold_anon_swap_bm);
	unsigned hot_anon_swap_cnt = bm_popcount(&hot_anon_swap_bm);
	unsigned cold_anon_ev_cnt = bm_popcount(&cold_anon_ev_bm);
	unsigned hot_anon_ev_cnt = bm_popcount(&hot_anon_ev_bm);
	int drain_achieved = (drain_ran && drain_code == 0 && drain_rec_cnt > 0) ? 1 : 0;

	char nom_hex[65], cpo_hex[65], crec_hex[65], drec_hex[65];
	char pcache_hex[65], nswap_hex[65], nfev_hex[65];

	bm_fmt(&nominated_bm, nom_hex);
	bm_fmt(&charge_po_bm, cpo_hex);
	bm_fmt(&charge_rec_bm, crec_hex);
	bm_fmt(&drain_rec_bm, drec_hex);
	bm_fmt(&policy_cached_final_bm, pcache_hex);
	bm_fmt(&native_anon_swap_bm, nswap_hex);
	bm_fmt(&native_file_ev_bm, nfev_hex);

	printf("MGLRU_SWAP_ATTRIB mode=%s epoch=%" PRIu64 " arm_ok=%d arm_errno=%d"
	       " done_code=%d drain_ran=%d drain_status=%s drain_code=%d drain_achieved=%d"
	       " nom_cnt=%u charge_iso=%u charge_pageout=%u charge_reclaimed=%u"
	       " charge_pending=%u charge_recent=%u drain_candidates=%u drain_iso=%u"
	       " drain_reclaimed=%u drain_unreclaimed=%u policy_confirmed=%u"
	       " policy_cached_charge=%u policy_cached_final=%u native_freed_pending=%u"
	       " native_anon_swapped=%u native_anon_evicted=%u native_anon_cached=%u"
	       " native_file_evicted=%u cold_anon_swapped=%u hot_anon_swapped=%u"
	       " cold_anon_evicted=%u hot_anon_evicted=%u"
	       " nominated_bm=%s charge_po_bm=%s charge_rec_bm=%s drain_rec_bm=%s"
	       " policy_cached_bm=%s native_anon_swap_bm=%s native_file_ev_bm=%s\n",
	       mode, arm_epoch, arm_ok, arm_ok ? 0 : arm_errno,
	       done_code, drain_ran, drain_status, drain_code, drain_achieved,
	       bm_popcount(&nominated_bm), charge_iso_cnt, charge_po_cnt, charge_rec_cnt,
	       charge_pend_cnt, charge_recent_cnt, drain_count, drain_iso_cnt,
	       drain_rec_cnt, drain_unrec_cnt, policy_confirmed,
	       policy_cached_charge_cnt, policy_cached_final_cnt, native_freed_pend_cnt,
	       native_anon_swap_cnt, native_anon_ev_cnt, native_anon_cache_cnt,
	       native_file_ev_cnt, cold_anon_swap_cnt, hot_anon_swap_cnt,
	       cold_anon_ev_cnt, hot_anon_ev_cnt,
	       nom_hex, cpo_hex, crec_hex, drec_hex,
	       pcache_hex, nswap_hex, nfev_hex);

	unsigned long wave_max_delta = cg_wave_end.max_events - arm_rep.before.max_events;
	unsigned long wave_pgscan = cg_wave_end.pgscan - arm_rep.before.pgscan;
	unsigned long wave_pgsteal = cg_wave_end.pgsteal - arm_rep.before.pgsteal;
	unsigned long wave_dscan = cg_wave_end.pgscan_direct - arm_rep.before.pgscan_direct;
	unsigned long wave_dsteal = cg_wave_end.pgsteal_direct - arm_rep.before.pgsteal_direct;
	long bg_scan = (long)wave_pgscan - (long)wave_dscan;
	long bg_steal = (long)wave_pgsteal - (long)wave_dsteal;
	long native_steal_extra = (long)wave_dsteal - (long)charge_rec_cnt;

	printf("MGLRU_SWAP_MEMCG mode=%s swap_enabled=%d triggered=%d"
	       " pages_written=%u elapsed_ms=%" PRIu64
	       " cur_before=%lu limit=%lu cur_charge=%lu cur_drain=%lu"
	       " swap_charge=%lu swap_drain=%lu swapcached_charge=%lu swapcached_drain=%lu"
	       " pswpout_charge=%lu pswpout_drain=%lu pswpin_drain=%lu swpout_zero_drain=%lu"
	       " setup_max=%lu setup_steal=%lu max_events=%lu oom=%lu oom_kill=%lu"
	       " pgscan=%lu pgsteal=%lu pgscan_direct=%lu pgsteal_direct=%lu"
	       " bg_scan=%ld bg_steal=%ld native_steal_extra=%ld\n",
	       mode, swap_enabled, triggered, pages_written, elapsed_ms,
	       arm_rep.before.mem_cur, arm_rep.limit,
	       st_charge.cg.mem_cur, st_drain.cg.mem_cur,
	       st_charge.cg.swap_cur, st_drain.cg.swap_cur,
	       st_charge.cg.swapcached, st_drain.cg.swapcached,
	       st_charge.cg.pswpout, st_drain.cg.pswpout,
	       st_drain.cg.pswpin, st_drain.cg.swpout_zero,
	       arm_rep.setup_max_delta, arm_rep.setup_steal_delta, wave_max_delta,
	       st_drain.cg.oom, st_drain.cg.oom_kill,
	       wave_pgscan, wave_pgsteal, wave_dscan, wave_dsteal,
	       bg_scan, bg_steal, native_steal_extra);
	fflush(stdout);

	/* Restore both memory.max and memory.swap.max to max before readback. */
	cmd_b = 'U';
	check_owner(write_full_noexit(to_parent, &cmd_b, 1) == 0, "send U to parent");
	check_owner(read_full_bounded(from_parent, &ack_b, 1, PARENT_IO_TIMEOUT_MS) == 1 &&
		    ack_b == 'K', "wait K after U");

	/* Full byte-by-byte readback of anon, file, and faulted pressure pages. */
	int data_ok = 1;

	for (size_t i = 0; i < TEST_LEN; i++) {
		if (anon[i] != anon_tag(i) || file[i] != file_tag(i)) {
			data_ok = 0;
			break;
		}
	}
	int pressure_ok = 1;

	for (unsigned p = 0; p < press_cursor; p++) {
		const unsigned char *src = pressure + (size_t)p * PAGE;

		for (unsigned off = 0; off < (unsigned)PAGE; off++) {
			if (src[off] != pressure_byte(p, off)) {
				pressure_ok = 0;
				break;
			}
		}
		if (!pressure_ok)
			break;
	}

	/* Stage 6 (readback): verify all working-set pages faulted back & resident. */
	capture_stage(pm_fd, anon, file, to_parent, from_parent, 0, &st_readback);
	print_stage("readback", &st_readback);

	int post_resident = bm_eq(&st_readback.anon.present_bm, &full_bm) &&
			    bm_is_zero(&st_readback.anon.swapped_bm) &&
			    bm_is_zero(&st_readback.anon.unmapped_bm) &&
			    bm_eq(&st_readback.anon.mincore_bm, &full_bm) &&
			    bm_eq(&st_readback.file.present_bm, &full_bm) &&
			    bm_is_zero(&st_readback.file.swapped_bm) &&
			    bm_is_zero(&st_readback.file.unmapped_bm) &&
			    bm_eq(&st_readback.file.mincore_bm, &full_bm);

	/* Keep the owner and its mappings alive until the out-of-cgroup
	 * supervisor returns the second sample. Pressure and readback are over.
	 */
	struct cg_settle_reply settled;

	cmd_b = 'T';
	check_owner(write_full_noexit(to_parent, &cmd_b, 1) == 0, "send T to parent");
	check_owner(read_full_bounded(from_parent, &settled, sizeof(settled),
				      PARENT_IO_TIMEOUT_MS) == 1,
		    "read delayed pswpin from parent");
	cmd_b = 'Q';
	check_owner(write_full_noexit(to_parent, &cmd_b, 1) == 0, "send Q to parent");

	char cold_hex[65], hot_hex[65];

	bm_fmt(&cold_mask, cold_hex);
	bm_fmt(&hot_mask, hot_hex);

	uint64_t unsettled_val = ex.has_unsettled ? ex.unsettled : (saw_unsettled ? 1U : 0U);

	printf("MGLRU_SWAP_SUMMARY mode=%s swap_enabled=%d daemon_rc=%d eof_clean=%d"
	       " unsettled=%" PRIu64 " samples=%" PRIu64 " hot_touches=%" PRIu64
	       " max_nr_gens=%u policy_confirmed=%u charge_confirmed=%u"
	       " drain_confirmed=%u drain_unreclaimed=%u drain_achieved=%d"
	       " policy_cached_final=%u native_freed_pending=%u"
	       " native_anon_swapped=%u native_file_evicted=%u"
	       " cold_anon_swapped=%u hot_anon_swapped=%u"
	       " cold_mask=%s hot_mask=%s data_ok=%d pressure_ok=%d post_resident=%d"
	       " oom=%lu oom_kill=%lu settle_ms=%u settle_wait_us=%" PRIu64
	       " pswpin_settled=%lu\n",
	       mode, swap_enabled, daemon_rc, eof_clean, unsettled_val,
	       total_samples, hot_touches, max_nr_gens,
	       policy_confirmed, charge_rec_cnt, drain_rec_cnt, drain_unrec_cnt,
	       drain_achieved, policy_cached_final_cnt, native_freed_pend_cnt,
	       native_anon_swap_cnt, native_file_ev_cnt,
	       cold_anon_swap_cnt, hot_anon_swap_cnt,
	       cold_hex, hot_hex, data_ok, pressure_ok, post_resident,
	       st_readback.cg.oom, st_readback.cg.oom_kill,
	       READBACK_SETTLE_MS, settled.wait_us, settled.pswpin);
	fflush(stdout);

	/* Strict stage, per-page attribution, counter, and exit verification. */
	bool pre_stages_ok = true;
	const struct stage_snap *pre_list[3] = { &st_base, &st_unarmed, &st_armed };

	for (unsigned k = 0; k < 3; k++) {
		const struct stage_snap *ps = pre_list[k];

		if (!bm_eq(&ps->anon.present_bm, &full_bm) ||
		    !bm_is_zero(&ps->anon.swapped_bm) ||
		    !bm_is_zero(&ps->anon.unmapped_bm) ||
		    !bm_eq(&ps->anon.mincore_bm, &full_bm) ||
		    !bm_eq(&ps->file.present_bm, &full_bm) ||
		    !bm_is_zero(&ps->file.swapped_bm) ||
		    !bm_is_zero(&ps->file.unmapped_bm) ||
		    !bm_eq(&ps->file.mincore_bm, &full_bm) ||
		    ps->cg.swap_cur != 0 || ps->cg.swapcached != 0 ||
		    ps->cg.pswpout != 0 || ps->cg.pswpin != 0 || ps->cg.swpout_zero != 0 ||
		    ps->cg.pgsteal_direct != 0 || ps->cg.max_events != 0 ||
		    ps->cg.oom != 0 || ps->cg.oom_kill != 0)
			pre_stages_ok = false;
	}

	/* Verify PTE partition invariants at charge_done and drain_done. */
	bool pte_invariants_ok =
		bm_is_zero(&st_charge.anon.unmapped_bm) &&
		bm_is_zero(&st_drain.anon.unmapped_bm) &&
		st_charge.anon.present_cnt + st_charge.anon.swapped_cnt == TEST_PAGES &&
		st_drain.anon.present_cnt + st_drain.anon.swapped_cnt == TEST_PAGES &&
		bm_is_subset(&st_charge.anon.present_bm, &st_charge.anon.mincore_bm) &&
		bm_is_subset(&st_drain.anon.present_bm, &st_drain.anon.mincore_bm) &&
		bm_is_zero(&st_charge.file.swapped_bm) &&
		bm_is_zero(&st_drain.file.swapped_bm) &&
		st_charge.file.present_cnt + st_charge.file.unmapped_cnt == TEST_PAGES &&
		st_drain.file.present_cnt + st_drain.file.unmapped_cnt == TEST_PAGES &&
		bm_is_subset(&st_charge.file.present_bm, &st_charge.file.mincore_bm) &&
		bm_is_subset(&st_drain.file.present_bm, &st_drain.file.mincore_bm);

	bool mode_ok = false;

	if (swap_enabled) {
		/* Positive swap cold0/cold1 requirements:
		 * - ARMED ok on 32 cold anon slots; DONE ok on charge; all 32 cold
		 *   nominations isolated and swapped/reclaimed with zero recent hits.
		 * - Every ARM_SWAP pageout/reclaimed page has PTE=swapped; every
		 *   charge_reclaimed and drain_reclaimed page has mincore=0.
		 * - Hot anon half has 0 swapped and 0 evicted pages.
		 * - If DRAIN returned negative (e.g. -ESTALE), there must be an actual
		 *   external mapping change / native fallback or swapin, and 0 drain
		 *   confirmations may be claimed.
		 * - If DRAIN returned ok and clean swapcache remained untouched after
		 *   300ms (drain_count > native_freed_pend_cnt), drain_rec_cnt > 0.
		 */
		struct bm256 charge_rec_in_cache = bm_and(&charge_rec_bm,
							  &st_charge.anon.mincore_bm);
		struct bm256 drain_rec_in_cache = bm_and(&drain_rec_bm,
							 &st_drain.anon.mincore_bm);
		bool drain_sem_ok = false;

		if (drain_ran && drain_parsed_ok) {
			if (drain_count == 0) {
				drain_sem_ok = (charge_rec_cnt == UP_MGLRU_BATCH &&
						drain_rec_cnt == 0 && drain_unrec_cnt == 0 &&
						drain_achieved == 0);
			} else if (drain_code == 0) {
				drain_sem_ok = bm_is_zero(&drain_rec_in_cache) &&
					       bm_is_subset(&drain_rec_bm,
							    &st_drain.anon.swapped_bm) &&
					       (drain_count == native_freed_pend_cnt ||
						drain_rec_cnt > 0);
			} else {
				drain_sem_ok = (drain_rec_cnt == 0 &&
						drain_unrec_cnt == drain_count &&
						drain_achieved == 0 &&
						(native_anon_swap_cnt > 0 ||
						 native_file_ev_cnt > 0 ||
						 st_drain.cg.pswpin > 0));
			}
		}

		unsigned total_anon_evicted_pre_rb = TEST_PAGES - st_drain.anon.mincore_cnt;
		unsigned total_cached_anon_drain = policy_cached_final_cnt + native_anon_cache_cnt;

		mode_ok = arm_ok == 1 && triggered == 1 &&
			  done_parsed_ok && !strcmp(done_status, "ok") && done_code == 0 &&
			  !strcmp(done_reason, "charge") &&
			  done_iso == 0xffffffffU &&
			  (done_po | done_rec) == 0xffffffffU &&
			  done_recent == 0 &&
			  done_confirmed == charge_rec_cnt &&
			  done_pending == charge_pend_cnt &&
			  done_po_unrec == charge_pend_cnt &&
			  done_rejected == 0 &&
			  bm_eq(&nominated_bm, &policy_touched_bm) &&
			  bm_is_subset(&nominated_bm, &cold_mask) &&
			  bm_is_subset(&policy_touched_bm, &st_charge.anon.swapped_bm) &&
			  bm_is_subset(&policy_touched_bm, &st_drain.anon.swapped_bm) &&
			  bm_is_zero(&charge_rec_in_cache) &&
			  hot_anon_swap_cnt == 0 && hot_anon_ev_cnt == 0 &&
			  cold_anon_swap_cnt >= UP_MGLRU_BATCH &&
			  policy_cached_final_cnt + native_freed_pend_cnt == drain_unrec_cnt &&
			  policy_confirmed + drain_unrec_cnt == UP_MGLRU_BATCH &&
			  drain_sem_ok &&
			  st_drain.cg.swap_cur >= (unsigned long)st_drain.anon.swapped_cnt * PAGE &&
			  st_drain.cg.swap_cur % PAGE == 0 &&
			  st_drain.cg.swapcached >= (unsigned long)total_cached_anon_drain * PAGE &&
			  st_drain.cg.swapcached % PAGE == 0 &&
			  st_drain.cg.pswpout >= UP_MGLRU_BATCH &&
			  st_drain.cg.pswpin == 0 &&
			  settled.pswpin >= total_anon_evicted_pre_rb &&
			  wave_max_delta >= 1 && wave_dsteal >= 1 &&
			  wave_dscan >= wave_dsteal &&
			  exit_parsed_ok && !strcmp(ex.status, "ok") &&
			  !strcmp(ex.reason, "max_dones") &&
			  !ex.has_unsettled && ex.unsettled == 0 &&
			  ex.samples == total_samples &&
			  ex.armed == 1 && ex.dones == 1 && ex.canceled == 0 &&
			  ex.charge_confirmed == charge_rec_cnt &&
			  ex.drain_runs == (charge_pend_cnt > 0 ? 1U : 0U) &&
			  ex.drain_confirmed == drain_rec_cnt &&
			  ex.confirmed == policy_confirmed &&
			  ex.drain_unreclaimed == drain_unrec_cnt &&
			  ex.rejected == UP_MGLRU_BATCH - policy_confirmed &&
			  ex.resets == 0 && ex.resyncs == 0 && ex.empty_wakeups <= 64;
	} else {
		/* Swap-disabled negative control (memory.swap.max=0):
		 * Zero anon pages may be swapped or evicted; swap_cur, swapcached,
		 * pswpout, pswpin, and policy confirmations must all be strictly 0;
		 * native file reclaim must satisfy the charge without OOM.
		 */
		bool noswap_done_ok = false;

		if (!arm_ok) {
			noswap_done_ok = (!drain_ran && st_drain.skipped == 1);
		} else if (done_parsed_ok && done_code == 0) {
			noswap_done_ok = (done_po == 0 && done_rec == 0 &&
					  done_confirmed == 0 && done_pending == 0 &&
					  done_po_unrec == 0 &&
					  done_rejected == UP_MGLRU_BATCH &&
					  drain_ran == 1 && drain_parsed_ok &&
					  !strcmp(drain_status, "none") &&
					  drain_code == 0 && drain_count == 0);
		} else if (done_parsed_ok && done_code < 0) {
			noswap_done_ok = (done_iso == 0 && done_po == 0 && done_rec == 0 &&
					  done_confirmed == 0 && done_pending == 0 &&
					  done_po_unrec == 0 &&
					  done_rejected == UP_MGLRU_BATCH &&
					  !drain_ran && st_drain.skipped == 1);
		}

		bool noswap_exit_ok = exit_parsed_ok && !strcmp(ex.status, "ok") &&
				      !ex.has_unsettled && ex.unsettled == 0 &&
				      ex.confirmed == 0 && ex.charge_confirmed == 0 &&
				      ex.drain_runs == 0 && ex.drain_confirmed == 0 &&
				      ex.drain_unreclaimed == 0 && ex.resets == 0 &&
				      (arm_ok ? (!strcmp(ex.reason, "max_dones") &&
						 ex.samples == total_samples &&
						 ex.armed == 1 && ex.dones == 1 &&
						 ex.rejected == UP_MGLRU_BATCH &&
						 ex.resyncs == 0)
					      : (!strcmp(ex.reason, "signal") &&
						 ex.samples >= total_samples &&
						 ex.armed == 0 && ex.dones == 0 &&
						 ex.rejected >= UP_MGLRU_BATCH &&
						 ex.resyncs >= 1));

		mode_ok = triggered == 1 &&
			  bm_is_subset(&nominated_bm, &cold_mask) &&
			  bm_popcount(&nominated_bm) == UP_MGLRU_BATCH &&
			  noswap_done_ok &&
			  policy_confirmed == 0 && charge_po_cnt == 0 &&
			  charge_rec_cnt == 0 && drain_rec_cnt == 0 &&
			  drain_achieved == 0 &&
			  bm_eq(&st_charge.anon.present_bm, &full_bm) &&
			  bm_is_zero(&st_charge.anon.swapped_bm) &&
			  bm_eq(&st_charge.anon.mincore_bm, &full_bm) &&
			  bm_eq(&st_drain.anon.present_bm, &full_bm) &&
			  bm_is_zero(&st_drain.anon.swapped_bm) &&
			  bm_eq(&st_drain.anon.mincore_bm, &full_bm) &&
			  st_charge.cg.swap_cur == 0 && st_drain.cg.swap_cur == 0 &&
			  st_readback.cg.swap_cur == 0 &&
			  st_charge.cg.swapcached == 0 && st_drain.cg.swapcached == 0 &&
			  st_readback.cg.swapcached == 0 &&
			  st_charge.cg.pswpout == 0 && st_drain.cg.pswpout == 0 &&
			  st_readback.cg.pswpout == 0 && settled.pswpin == 0 &&
			  st_charge.cg.swpout_zero == 0 && st_drain.cg.swpout_zero == 0 &&
			  st_readback.cg.swpout_zero == 0 &&
			  native_file_ev_cnt > 0 &&
			  wave_max_delta >= 1 && wave_dsteal >= 1 &&
			  noswap_exit_ok;
	}

	bool ok = !saw_unsettled && pre_stages_ok && pte_invariants_ok &&
		  arm_rep.setup_max_delta == 0 && arm_rep.setup_steal_delta == 0 &&
		  pages_written > 0 && pages_written <= PRESSURE_PAGES &&
		  elapsed_ms < TRIGGER_TIMEOUT_MS &&
		  bg_scan == 0 && bg_steal == 0 &&
		  daemon_rc == 0 && eof_clean == 1 &&
		  total_samples >= 4 && hot_touches == total_samples &&
		  max_nr_gens >= 3 && max_nr_gens <= 4 &&
		  mode_ok && data_ok == 1 && pressure_ok == 1 && post_resident == 1 &&
		  settled.wait_us >= READBACK_SETTLE_MS * UINT64_C(1000) &&
		  st_charge.cg.pswpin <= st_drain.cg.pswpin &&
		  st_drain.cg.pswpin <= st_readback.cg.pswpin &&
		  st_readback.cg.pswpin <= settled.pswpin &&
		  st_drain.cg.oom == 0 && st_drain.cg.oom_kill == 0 &&
		  st_readback.cg.oom == 0 && st_readback.cg.oom_kill == 0;

	close(rfd);
	munmap(file, TEST_LEN);
	munmap(anon_guard, anon_guard_len);
	munmap(press_guard, press_guard_len);
	munmap(scratch, PAGE);
	close(pm_fd);
	close(disk);
	close(ctl);

	if (!ok) {
		fprintf(stderr, "mglru-swap-fixture FAIL: verification mismatch (%s)\n", mode);
		fflush(stderr);
		return 1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc != 2 || (strcmp(argv[1], "mglru-swap-cold0") != 0 &&
			  strcmp(argv[1], "mglru-swap-cold1") != 0 &&
			  strcmp(argv[1], "mglru-swap-noswap") != 0)) {
		fprintf(stderr,
			"usage: mglru-swap-fixture "
			"mglru-swap-cold0|mglru-swap-cold1|mglru-swap-noswap\n");
		return 2;
	}
	signal(SIGPIPE, SIG_IGN);

	const char *mode = argv[1];
	int cold1 = !strcmp(mode, "mglru-swap-cold1");
	int swap_enabled = strcmp(mode, "mglru-swap-noswap") != 0;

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
		_exit(run_owner_child(mode, cold1, swap_enabled, c2p[1], p2c[0]));
	}
	close(c2p[1]);
	close(p2c[0]);

	bool quotas_custom = false;
	int parent_err = 0;

	for (;;) {
		unsigned char cmd = 0;
		int r = read_full_bounded(c2p[0], &cmd, 1, PARENT_IO_TIMEOUT_MS);

		if (r <= 0) {
			parent_err = 1;
			break;
		}
		if (cmd == 'Q')
			break;

		if (cmd == 'I') {
			if (control_noexit(CG "memory.max", "max") != 0 ||
			    control_noexit(CG "memory.swap.max",
					   swap_enabled ? "max" : "0") != 0) {
				parent_err = 1;
				break;
			}
			quotas_custom = !swap_enabled;
			unsigned char ack = 'K';

			if (write_full_noexit(p2c[1], &ack, 1) != 0) {
				parent_err = 1;
				break;
			}
			continue;
		}

		if (cmd == 'S') {
			struct cg_point pt;

			if (read_cg_point_noexit(&pt) != 0 ||
			    write_full_noexit(p2c[1], &pt, sizeof(pt)) != 0) {
				parent_err = 1;
				break;
			}
			continue;
		}

		if (cmd == 'T') {
			struct cg_settle_reply rep = { 0 };

			if (read_settled_noexit(&rep) != 0 ||
			    write_full_noexit(p2c[1], &rep, sizeof(rep)) != 0) {
				parent_err = 1;
				break;
			}
			continue;
		}

		if (cmd == 'R') {
			struct cg_arm_reply rep;
			struct cg_point post_set;
			char limit_buf[64];

			memset(&rep, 0, sizeof(rep));
			if (read_cg_point_noexit(&rep.before) != 0) {
				parent_err = 1;
				break;
			}
			rep.limit = page_round_up(rep.before.mem_cur) +
				    (unsigned long)HEADROOM_PAGES * PAGE;
			int ln = snprintf(limit_buf, sizeof(limit_buf), "%lu", rep.limit);

			if (ln <= 0 || (size_t)ln >= sizeof(limit_buf) ||
			    control_noexit(CG "memory.swap.max",
					   swap_enabled ? "max" : "0") != 0 ||
			    control_noexit(CG "memory.max", limit_buf) != 0) {
				parent_err = 1;
				break;
			}
			quotas_custom = true;
			if (read_cg_point_noexit(&post_set) != 0) {
				parent_err = 1;
				break;
			}
			rep.setup_max_delta = post_set.max_events - rep.before.max_events;
			rep.setup_steal_delta = post_set.pgsteal - rep.before.pgsteal;
			if (write_full_noexit(p2c[1], &rep, sizeof(rep)) != 0) {
				parent_err = 1;
				break;
			}
			continue;
		}

		if (cmd == 'D') {
			struct cg_point after;

			if (read_cg_point_noexit(&after) != 0 ||
			    control_noexit(CG "memory.max", "max") != 0) {
				parent_err = 1;
				break;
			}
			quotas_custom = !swap_enabled;
			if (write_full_noexit(p2c[1], &after, sizeof(after)) != 0) {
				parent_err = 1;
				break;
			}
			continue;
		}

		if (cmd == 'U') {
			if (control_noexit(CG "memory.max", "max") != 0 ||
			    control_noexit(CG "memory.swap.max", "max") != 0) {
				parent_err = 1;
				break;
			}
			quotas_custom = false;
			unsigned char ack = 'K';

			if (write_full_noexit(p2c[1], &ack, 1) != 0) {
				parent_err = 1;
				break;
			}
			continue;
		}

		parent_err = 1;
		break;
	}

	if (quotas_custom) {
		(void)control_noexit(CG "memory.max", "max");
		(void)control_noexit(CG "memory.swap.max", "max");
	}
	(void)control_noexit(CG "memory.max", "max");
	(void)control_noexit(CG "memory.swap.max", "max");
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
