// SPDX-License-Identifier: GPL-2.0
/*
 * mglru-pair-bench: standalone paired benchmark for comparing native Linux
 * 7.0.14 MGLRU (lru_gen=0x0007, zero upager fds, no daemon) against userspace
 * MGLRU (lru_gen=0x0000, experimental upager ring + standalone /bin/upager-ringd
 * in root cgroup) using the exact same static binary in two isolated guests.
 *
 * Key invariants:
 * - Non-root workload owner runs in /sys/fs/cgroup/<name> (default pagerlab)
 *   with cgroup swap disabled (memory.swap.max=0) while system swap is active.
 * - Root supervisor stays in 0::/ to manage memcg limits/counters and (in
 *   userspace mode) passively drain /bin/upager-ringd stdout into O(1) counters
 *   without touching pagerlab memory or printing to serial during timing.
 * - Timed phase executes the exact same deterministic seeded hot-set probes and
 *   predetermined pressure faults in both modes, with zero daemon interaction
 *   and zero serial output until measurement and byte-by-byte readback finish.
 * - Never prints any physical address, virtual address, PFN, or swap offset.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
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
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
	PAGE_BYTES = 4096,
	MIN_BENCH_PAGES = 256,
	MAX_BENCH_PAGES = 4096,
	BM_WORDS = MAX_BENCH_PAGES / 64,
	MAX_WAVES = 64,
	MAX_WAVE_PAGES = 256,
	MAX_HEADROOM_PAGES = 256,
	MAX_PRESSURE_PAGES = 8192,
	PROBES_PER_OP = 12,
	PROBE_STRIDE_BYTES = 64,
	STOCK_FLUSH_PAGES = 65,
	DAEMON_RING_FD = 3,
	MIN_SAFE_FD = 16,
	RINGD_INTERVAL_MS = 250,
	RINGD_BATCH = 32,
	RINGD_SWAPPINESS = 0,
	RINGD_HOLD_MS = 3000,
	EXPECTED_DISK_BYTES = 33554432UL,
	EXPECTED_CPUS = 2,
	MEM_768M_MIN_KB = 640000UL,
	MEM_768M_MAX_KB = 820000UL,
	MIN_MEMCG_SETTLE_MS = 2300,
	DEFAULT_MEMCG_SETTLE_MS = 2400,
	MAX_MEMCG_SETTLE_MS = 15000,
	SUPERVISOR_TIMEOUT_MS = 120000,
	DAEMON_STOP_TIMEOUT_MS = 4000,
};

enum bench_mode {
	MODE_NATIVE = 0,
	MODE_USERSPACE = 1,
};

enum bench_dir {
	DIR_COLD0 = 0,
	DIR_COLD1 = 1,
};

struct bench_cfg {
	enum bench_mode mode;
	enum bench_dir dir;
	uint64_t seed;
	uint32_t pages;
	uint32_t waves;
	uint32_t wave_pages;
	uint32_t headroom_pages;
	uint32_t ops_per_wave;
	uint32_t wave_interval_ms;
	uint32_t warmup_ticks;
	uint32_t warmup_step_ms;
	uint32_t ready_timeout_ms;
	uint32_t settle_ms;
	bool require_comparable;
	char disk[128];
	char cgroup_root[128];
	char cgroup_name[64];
	char daemon_bin[128];
};

struct page_bm {
	uint64_t w[BM_WORDS];
};

struct memcg_raw {
	uint64_t current;
	uint64_t swap_current;
	uint64_t ev_high;
	uint64_t ev_max;
	uint64_t ev_oom;
	uint64_t ev_oom_kill;
	uint64_t pgfault;
	uint64_t pgmajfault;
	uint64_t pgscan;
	uint64_t pgsteal;
	uint64_t pgscan_direct;
	uint64_t pgsteal_direct;
	uint64_t pgscan_kswapd;
	uint64_t pgsteal_kswapd;
	uint64_t ws_refault_file;
	uint64_t ws_refault_anon;
	uint64_t ws_activate_file;
	uint64_t ws_activate_anon;
	uint64_t pswpout;
	uint64_t pswpin;
};

struct memcg_timed {
	uint64_t cur_before;
	uint64_t limit;
	uint64_t cur_after;
	uint64_t swap_after;
	uint64_t settle_wait_us;
	uint64_t max_events;
	uint64_t high_events;
	uint64_t oom;
	uint64_t oom_kill;
	uint64_t pgfault;
	uint64_t pgmajfault;
	uint64_t pgscan_imm;
	uint64_t pgsteal_imm;
	uint64_t pgscan_direct_imm;
	uint64_t pgsteal_direct_imm;
	uint64_t pgscan;
	uint64_t pgsteal;
	uint64_t pgscan_direct;
	uint64_t pgsteal_direct;
	uint64_t pgscan_kswapd;
	uint64_t pgsteal_kswapd;
	uint64_t ws_refault_file;
	uint64_t ws_refault_anon;
	uint64_t ws_activate_file;
	uint64_t ws_activate_anon;
	uint64_t pswpout;
	uint64_t pswpin;
	char cg_swap_max[32];
	bool imm_ok;
	bool ok;
};

struct daemon_tracker {
	int fd;
	bool eof;
	bool timed_active;
	uint64_t cold_origin_ns;
	uint32_t pages;
	uint32_t cold_start;
	uint32_t half_pages;

	char buf[4096];
	size_t len;

	bool ready_seen;
	bool ready_valid;
	uint64_t daemon_ready_us;

	bool first_armed_seen;
	uint64_t time_to_ready_us;
	uint32_t ready_armed;

	uint64_t samples_total;
	uint64_t samples_timed;
	uint64_t samples_err;
	uint32_t max_nr_gens;
	uint64_t aged_total;
	uint64_t gaps;
	uint64_t picks_total;
	uint64_t cold_picks;
	uint64_t hot_picks;

	uint64_t armed_ok;
	uint64_t armed_err;

	uint64_t dones_total;
	uint64_t dones_charge;
	uint64_t dones_canceled;
	uint64_t dones_err;
	uint64_t isolated_pages;
	uint64_t pageout_pages;
	uint64_t reclaimed_pages;
	uint64_t recent_pages;
	uint64_t confirmed_pages;
	uint64_t rejected_pages;
	uint64_t cold_confirmed;
	uint64_t hot_confirmed;

	uint64_t unsettled;
	uint64_t proto_err;

	bool exit_seen;
	char exit_status[32];
	char exit_reason[32];
	uint64_t exit_samples;
	uint64_t exit_armed;
	uint64_t exit_dones;
	uint64_t exit_canceled;
	uint64_t exit_confirmed;
	uint64_t exit_rejected;
	uint64_t resets;
	uint64_t resyncs;
	uint64_t empty_wakeups;
};

struct owner_report {
	uint64_t disk_bytes;
	uint32_t owner_cg_ok;
	uint32_t daemon_cg_ready_ok;
	uint32_t daemon_cg_term_ok;
	uint32_t daemon_cg_ok;
	uint32_t upager_fds_opened;
	uint32_t daemon_spawned;
	uint32_t owner_ring_closed;

	uint64_t cold_start_us;
	uint32_t warmup_rereads;
	uint64_t extra_ready_wait_us;
	uint32_t pre_timed_evicted;

	uint64_t ops_completed;
	uint64_t work_bytes;
	uint32_t pressure_faulted;
	uint64_t timed_elapsed_us;
	uint64_t paced_sleep_us;
	uint64_t active_work_us;
	uint64_t total_wall_us;
	uint64_t lat_min_ns;
	uint64_t lat_median_ns;
	uint64_t lat_p95_ns;
	uint64_t lat_p99_ns;
	uint64_t lat_max_ns;
	uint64_t lat_mean_ns;
	uint64_t work_digest;

	uint64_t owner_user_us;
	uint64_t owner_sys_us;
	uint64_t owner_cpu_us;
	uint64_t owner_minflt;
	uint64_t owner_majflt;
	uint64_t owner_nvcsw;
	uint64_t owner_nivcsw;
	uint64_t owner_vmrss_kb;
	uint64_t owner_maxrss_kb;

	int32_t daemon_rc;
	uint64_t daemon_user_us;
	uint64_t daemon_sys_us;
	uint64_t daemon_cpu_us;
	uint64_t daemon_minflt;
	uint64_t daemon_majflt;
	uint64_t daemon_vmrss_kb;
	uint64_t daemon_maxrss_kb;

	uint32_t anon_before;
	uint32_t file_before;
	uint32_t anon_after;
	uint32_t file_after;
	uint32_t file_evicted;
	uint32_t cold_evicted;
	uint32_t hot_evicted;
	uint32_t anon_evicted;

	uint32_t data_ok;
	uint32_t pressure_ok;
	uint32_t post_anon_resident;
	uint32_t post_file_resident;
	uint32_t post_resident;
	uint64_t readback_minflt;
	uint64_t readback_majflt;
};

struct rng_state {
	uint64_t s[4];
};

static pid_t g_owner_daemon_pid = -1;

static uint64_t now_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		perror("clock_gettime");
		_exit(2);
	}
	return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static uint64_t sleep_ms_monotonic(uint32_t ms)
{
	if (ms == 0)
		return 0;

	uint64_t t0 = now_ns();
	struct timespec req = {
		.tv_sec = (time_t)(ms / 1000U),
		.tv_nsec = (long)((ms % 1000U) * 1000000UL),
	};

	while (clock_nanosleep(CLOCK_MONOTONIC, 0, &req, &req) == EINTR)
		;
	uint64_t t1 = now_ns();

	return t1 >= t0 ? (t1 - t0) / UINT64_C(1000) : 0;
}

static uint64_t wait_settle_ms_monotonic(uint32_t ms)
{
	if (ms == 0)
		return 0;

	uint64_t t0 = now_ns();
	uint64_t target_ns = t0 + (uint64_t)ms * UINT64_C(1000000);
	struct timespec abs_ts = {
		.tv_sec = (time_t)(target_ns / UINT64_C(1000000000)),
		.tv_nsec = (long)(target_ns % UINT64_C(1000000000)),
	};

	while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &abs_ts, NULL) == EINTR)
		;
	uint64_t t1 = now_ns();

	while (t1 < target_ns) {
		uint64_t rem = target_ns - t1;
		struct timespec req = {
			.tv_sec = (time_t)(rem / UINT64_C(1000000000)),
			.tv_nsec = (long)(rem % UINT64_C(1000000000)),
		};

		(void)clock_nanosleep(CLOCK_MONOTONIC, 0, &req, NULL);
		t1 = now_ns();
	}
	return (t1 - t0) / UINT64_C(1000);
}

static uint64_t tv_to_us(const struct timeval *tv)
{
	if (tv->tv_sec < 0 || tv->tv_usec < 0)
		return 0;
	return (uint64_t)tv->tv_sec * UINT64_C(1000000) + (uint64_t)tv->tv_usec;
}

static uint64_t delta_u64(uint64_t after, uint64_t before)
{
	return after >= before ? after - before : 0;
}

static uint64_t splitmix64(uint64_t *x)
{
	uint64_t z = (*x += UINT64_C(0x9e3779b97f4a7c15));

	z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
	z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
	return z ^ (z >> 31);
}

static uint64_t rotl64(uint64_t x, int k)
{
	return (x << k) | (x >> (64 - k));
}

static void rng_seed(struct rng_state *r, uint64_t seed)
{
	uint64_t x = seed;

	for (int i = 0; i < 4; i++)
		r->s[i] = splitmix64(&x);
}

static uint64_t rng_next(struct rng_state *r)
{
	const uint64_t result = rotl64(r->s[1] * 5ULL, 7) * 9ULL;
	const uint64_t t = r->s[1] << 17;

	r->s[2] ^= r->s[0];
	r->s[3] ^= r->s[1];
	r->s[1] ^= r->s[2];
	r->s[0] ^= r->s[3];
	r->s[2] ^= t;
	r->s[3] = rotl64(r->s[3], 45);
	return result;
}

static void shuffle_u32(uint32_t *arr, uint32_t n, struct rng_state *r)
{
	for (uint32_t i = 0; i < n; i++)
		arr[i] = i;
	for (uint32_t i = n; i > 1; i--) {
		uint32_t j = (uint32_t)(rng_next(r) % i);
		uint32_t tmp = arr[i - 1];

		arr[i - 1] = arr[j];
		arr[j] = tmp;
	}
}

static unsigned char data_tag(size_t i)
{
	return (unsigned char)(1 + (i / PAGE_BYTES * 13 + i / 251) % 251);
}

static unsigned char pressure_tag(uint32_t p)
{
	return (unsigned char)(0x5aU ^ ((p * 37U + 11U) & 0xffU));
}

static size_t page_round_up(size_t n)
{
	return (n + (size_t)PAGE_BYTES - 1U) & ~((size_t)PAGE_BYTES - 1U);
}

static void sanitize_token(char *s)
{
	if (!s || !s[0]) {
		if (s) {
			s[0] = 'n';
			s[1] = 'a';
			s[2] = '\0';
		}
		return;
	}
	size_t len = strlen(s);

	while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' ||
			   s[len - 1] == ' ' || s[len - 1] == '\t')) {
		s[--len] = '\0';
	}
	if (len == 0) {
		s[0] = 'n';
		s[1] = 'a';
		s[2] = '\0';
		return;
	}
	for (size_t i = 0; i < len; i++) {
		unsigned char c = (unsigned char)s[i];

		if (c <= ' ' || c > '~' || c == '=')
			s[i] = '_';
	}
}

static void bm_zero(struct page_bm *b)
{
	memset(b, 0, sizeof(*b));
}

static void bm_set(struct page_bm *b, uint32_t idx)
{
	if (idx < MAX_BENCH_PAGES)
		b->w[idx / 64U] |= UINT64_C(1) << (idx % 64U);
}

static struct page_bm bm_range(uint32_t start, uint32_t count)
{
	struct page_bm b;

	bm_zero(&b);
	for (uint32_t i = 0; i < count && start + i < MAX_BENCH_PAGES; i++)
		bm_set(&b, start + i);
	return b;
}

static struct page_bm bm_and(const struct page_bm *a, const struct page_bm *b)
{
	struct page_bm r;

	for (uint32_t i = 0; i < BM_WORDS; i++)
		r.w[i] = a->w[i] & b->w[i];
	return r;
}

static struct page_bm bm_andnot(const struct page_bm *a, const struct page_bm *b)
{
	struct page_bm r;

	for (uint32_t i = 0; i < BM_WORDS; i++)
		r.w[i] = a->w[i] & ~b->w[i];
	return r;
}

static uint32_t bm_popcount(const struct page_bm *a)
{
	uint32_t n = 0;

	for (uint32_t i = 0; i < BM_WORDS; i++)
		n += (uint32_t)__builtin_popcountll(a->w[i]);
	return n;
}

static int resident_bm_noexit(unsigned char *area, uint32_t pages, struct page_bm *out)
{
	unsigned char vec[MAX_BENCH_PAGES];

	if (pages == 0 || pages > MAX_BENCH_PAGES)
		return -1;
	bm_zero(out);
	if (mincore(area, (size_t)pages * PAGE_BYTES, vec) != 0)
		return -1;
	for (uint32_t i = 0; i < pages; i++) {
		if (vec[i] & 1U)
			bm_set(out, i);
	}
	return 0;
}

static int control_noexit(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);

	if (fd < 0)
		return -1;
	size_t n = strlen(value);
	ssize_t w = write(fd, value, n);

	close(fd);
	return (w >= 0 && (size_t)w == n) ? 0 : -1;
}

static int read_first_token(const char *path, char *out, size_t cap)
{
	if (!out || cap < 4)
		return -1;
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return -1;
	ssize_t r = read(fd, out, cap - 1U);

	close(fd);
	if (r <= 0)
		return -1;
	out[r] = '\0';
	sanitize_token(out);
	return 0;
}

static int read_u64_file(const char *path, uint64_t *out)
{
	FILE *f = fopen(path, "r");

	if (!f)
		return -1;
	unsigned long long v = 0;
	int ok = fscanf(f, "%llu", &v);

	fclose(f);
	if (ok != 1)
		return -1;
	*out = (uint64_t)v;
	return 0;
}

static int read_kv_u64(const char *path, const char *key, uint64_t *out, bool optional)
{
	FILE *f = fopen(path, "r");

	if (!f) {
		if (optional) {
			*out = 0;
			return 0;
		}
		return -1;
	}
	char name[128];
	unsigned long long val = 0;

	while (fscanf(f, "%127s %llu", name, &val) == 2) {
		if (!strcmp(name, key)) {
			fclose(f);
			*out = (uint64_t)val;
			return 0;
		}
	}
	fclose(f);
	if (optional) {
		*out = 0;
		return 0;
	}
	return -1;
}

static void read_meminfo_kb(const char *wanted_key, uint64_t *out_kb)
{
	*out_kb = 0;
	FILE *f = fopen("/proc/meminfo", "r");

	if (!f)
		return;
	char line[256];

	while (fgets(line, sizeof(line), f) != NULL) {
		char key[64];
		unsigned long long v = 0;

		if (sscanf(line, "%63[^:]: %llu", key, &v) == 2 &&
		    !strcmp(key, wanted_key)) {
			*out_kb = (uint64_t)v;
			break;
		}
	}
	fclose(f);
}

static ssize_t read_file_buf(const char *path, char *buf, size_t cap)
{
	if (!buf || cap < 2U)
		return -1;
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return -1;
	size_t used = 0;

	while (used + 1U < cap) {
		ssize_t r = read(fd, buf + used, cap - 1U - used);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			return -1;
		}
		if (r == 0)
			break;
		used += (size_t)r;
	}
	close(fd);
	buf[used] = '\0';
	return (ssize_t)used;
}

static uint64_t read_proc_vmrss_kb(pid_t pid)
{
	char path[64], buf[8192];
	int n = snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);

	if (n <= 0 || (size_t)n >= sizeof(path))
		return 0;
	if (read_file_buf(path, buf, sizeof(buf)) <= 0)
		return 0;

	char *p = buf;

	while (*p) {
		char *nl = strchr(p, '\n');

		if (nl)
			*nl = '\0';
		unsigned long long v = 0;

		if (sscanf(p, "VmRSS: %llu", &v) == 1)
			return (uint64_t)v;
		if (!nl)
			break;
		p = nl + 1;
	}
	return 0;
}

static bool pid_in_cg2(pid_t pid, const char *expected_suffix)
{
	char path[64], buf[1024];
	int n = snprintf(path, sizeof(path), "/proc/%d/cgroup", (int)pid);

	if (n <= 0 || (size_t)n >= sizeof(path))
		return false;
	if (read_file_buf(path, buf, sizeof(buf)) <= 0)
		return false;

	char *p = buf;

	while (*p) {
		char *nl = strchr(p, '\n');

		if (nl)
			*nl = '\0';
		if (!strncmp(p, "0::", 3) && !strcmp(p + 3, expected_suffix))
			return true;
		if (!nl)
			break;
		p = nl + 1;
	}
	return false;
}

static void hash_self_exe(uint64_t *bytes_out, uint64_t *fnv_out)
{
	*bytes_out = 0;
	*fnv_out = 0;
	int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return;
	uint64_t h = UINT64_C(14695981039346656037);
	uint64_t total = 0;
	unsigned char buf[16384];

	for (;;) {
		ssize_t r = read(fd, buf, sizeof(buf));

		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (r == 0)
			break;
		for (ssize_t i = 0; i < r; i++) {
			h ^= (uint64_t)buf[i];
			h *= UINT64_C(1099511628211);
		}
		total += (uint64_t)r;
	}
	close(fd);
	*bytes_out = total;
	*fnv_out = h;
}

static void read_lru_gen_str(char out[32], long *parsed_out)
{
	*parsed_out = -1;
	char raw[64];

	if (read_first_token("/sys/kernel/mm/lru_gen/enabled", raw, sizeof(raw)) != 0) {
		snprintf(out, 32, "missing");
		return;
	}
	char *end = NULL;

	errno = 0;
	unsigned long v = strtoul(raw, &end, 0);

	if (!errno && end != raw && *end == '\0' && v <= 0xffffUL) {
		*parsed_out = (long)v;
		snprintf(out, 32, "0x%04lx", v);
	} else {
		snprintf(out, 32, "invalid");
	}
}

static int write_full_noexit(int fd, const void *buf, size_t n)
{
	const unsigned char *p = (const unsigned char *)buf;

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
	unsigned char *p = (unsigned char *)buf;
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

static int build_cg_path(char *out, size_t cap, const struct bench_cfg *cfg,
			 bool child_cg, const char *leaf)
{
	int n;

	if (child_cg)
		n = snprintf(out, cap, "%s/%s/%s", cfg->cgroup_root, cfg->cgroup_name, leaf);
	else
		n = snprintf(out, cap, "%s/%s", cfg->cgroup_root, leaf);
	return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

static int snapshot_memcg_raw(const struct bench_cfg *cfg, struct memcg_raw *out)
{
	char p_cur[512], p_swcur[512], p_ev[512], p_st[512];

	memset(out, 0, sizeof(*out));
	if (build_cg_path(p_cur, sizeof(p_cur), cfg, true, "memory.current") != 0 ||
	    build_cg_path(p_swcur, sizeof(p_swcur), cfg, true, "memory.swap.current") != 0 ||
	    build_cg_path(p_ev, sizeof(p_ev), cfg, true, "memory.events") != 0 ||
	    build_cg_path(p_st, sizeof(p_st), cfg, true, "memory.stat") != 0)
		return -1;

	if (read_u64_file(p_cur, &out->current) != 0)
		return -1;
	if (read_u64_file(p_swcur, &out->swap_current) != 0)
		out->swap_current = 0;

	if (read_kv_u64(p_ev, "high", &out->ev_high, true) != 0 ||
	    read_kv_u64(p_ev, "max", &out->ev_max, false) != 0 ||
	    read_kv_u64(p_ev, "oom", &out->ev_oom, false) != 0 ||
	    read_kv_u64(p_ev, "oom_kill", &out->ev_oom_kill, false) != 0)
		return -1;

	if (read_kv_u64(p_st, "pgfault", &out->pgfault, true) != 0 ||
	    read_kv_u64(p_st, "pgmajfault", &out->pgmajfault, true) != 0 ||
	    read_kv_u64(p_st, "pgscan", &out->pgscan, false) != 0 ||
	    read_kv_u64(p_st, "pgsteal", &out->pgsteal, false) != 0 ||
	    read_kv_u64(p_st, "pgscan_direct", &out->pgscan_direct, false) != 0 ||
	    read_kv_u64(p_st, "pgsteal_direct", &out->pgsteal_direct, false) != 0 ||
	    read_kv_u64(p_st, "pgscan_kswapd", &out->pgscan_kswapd, true) != 0 ||
	    read_kv_u64(p_st, "pgsteal_kswapd", &out->pgsteal_kswapd, true) != 0 ||
	    read_kv_u64(p_st, "workingset_refault_file", &out->ws_refault_file, true) != 0 ||
	    read_kv_u64(p_st, "workingset_refault_anon", &out->ws_refault_anon, true) != 0 ||
	    read_kv_u64(p_st, "workingset_activate_file", &out->ws_activate_file, true) != 0 ||
	    read_kv_u64(p_st, "workingset_activate_anon", &out->ws_activate_anon, true) != 0 ||
	    read_kv_u64(p_st, "pswpout", &out->pswpout, true) != 0 ||
	    read_kv_u64(p_st, "pswpin", &out->pswpin, true) != 0)
		return -1;
	return 0;
}

/* Parse comma-separated slot list from upager-ringd SAMPLE or DONE output. */
static bool classify_daemon_slots(const struct daemon_tracker *dt, const char *slots_str,
				  uint32_t expected_cnt, uint32_t active_mask,
				  bool use_mask, uint64_t *cold_out, uint64_t *hot_out)
{
	uint64_t cold = 0, hot = 0;

	if (!strcmp(slots_str, "-")) {
		*cold_out = 0;
		*hot_out = 0;
		return expected_cnt == 0;
	}
	if (expected_cnt == 0 || expected_cnt > UP_MGLRU_BATCH)
		return false;

	uint32_t idx = 0;
	const char *p = slots_str;

	while (*p) {
		if (idx >= expected_cnt || *p < '0' || *p > '9')
			return false;
		char *end = NULL;

		errno = 0;
		unsigned long slot = strtoul(p, &end, 10);

		if (errno || end == p || (*end != ',' && *end != '\0'))
			return false;
		if (!use_mask || (active_mask & (1U << idx)) != 0) {
			if (slot >= UP_MGLRU_PAGES &&
			    slot < (unsigned long)(UP_MGLRU_PAGES + dt->pages)) {
				uint32_t fidx = (uint32_t)(slot - UP_MGLRU_PAGES);

				if (fidx >= dt->cold_start &&
				    fidx < dt->cold_start + dt->half_pages)
					cold++;
				else
					hot++;
			} else {
				return false;
			}
		}
		idx++;
		if (*end == '\0')
			break;
		p = end + 1;
		if (*p == '\0')
			return false;
	}
	if (idx != expected_cnt)
		return false;
	*cold_out = cold;
	*hot_out = hot;
	return true;
}

static void dt_init(struct daemon_tracker *dt, int fd, const struct bench_cfg *cfg)
{
	memset(dt, 0, sizeof(*dt));
	dt->fd = fd;
	dt->pages = cfg->pages;
	dt->half_pages = cfg->pages / 2U;
	dt->cold_start = (cfg->dir == DIR_COLD1) ? dt->half_pages : 0U;
	snprintf(dt->exit_status, sizeof(dt->exit_status), "none");
	snprintf(dt->exit_reason, sizeof(dt->exit_reason), "none");
}

static void dt_handle_line(struct daemon_tracker *dt, const char *line, uint64_t ts_ns)
{
	if (!strncmp(line, "READY ", 6)) {
		char st[32] = "", extra = 0;
		unsigned win = 0, int_ms = 0, hold_ms = 0, sw = 0, batch = 0, slots = 0;
		int rfd = -1;
		int m = sscanf(line,
			       "READY status=%31s window=%u ring_fd=%d interval_ms=%u "
			       "hold_ms=%u swappiness=%u batch=%u slots=%u%c",
			       st, &win, &rfd, &int_ms, &hold_ms, &sw, &batch, &slots,
			       &extra);

		dt->ready_seen = true;
		if (dt->cold_origin_ns > 0 && ts_ns >= dt->cold_origin_ns)
			dt->daemon_ready_us = (ts_ns - dt->cold_origin_ns) / UINT64_C(1000);
		if (m == 8 && !strcmp(st, "ok") && win == 4U && rfd == DAEMON_RING_FD &&
		    int_ms == RINGD_INTERVAL_MS && hold_ms == RINGD_HOLD_MS &&
		    sw == RINGD_SWAPPINESS && batch == RINGD_BATCH &&
		    slots == (unsigned)(2U * UP_MGLRU_PAGES)) {
			dt->ready_valid = true;
		} else {
			dt->proto_err++;
		}
		return;
	}

	if (!strncmp(line, "SAMPLE ", 7)) {
		char st[32] = "", slots_str[512] = "", upm[32] = "", extra = 0;
		int err_no = -1;
		uint64_t sample_idx = 0, epoch = 0, max_seq = 0, min_anon = 0, min_file = 0;
		unsigned nid = 0, full = 0, anon_pages = 0, file_pages = 0;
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
			       st, &err_no, &sample_idx, &epoch, &nid, &full,
			       &anon_pages, &file_pages, &anon_pres, &file_pres,
			       &young, &inval, &tracked, &gap, &aged, &max_seq,
			       &min_anon, &min_file, &nr_gens, &picks,
			       slots_str, upm, &extra);

		if (m == 22 && !strcmp(st, "ok") && err_no == 0 &&
		    anon_pages == dt->pages && file_pages == dt->pages) {
			uint64_t c_picks = 0, h_picks = 0;

			dt->samples_total++;
			if (dt->timed_active)
				dt->samples_timed++;
			if (nr_gens > dt->max_nr_gens)
				dt->max_nr_gens = nr_gens;
			if (aged)
				dt->aged_total++;
			if (gap)
				dt->gaps++;
			dt->picks_total += picks;
			if (classify_daemon_slots(dt, slots_str, picks, 0, false,
						  &c_picks, &h_picks)) {
				dt->cold_picks += c_picks;
				dt->hot_picks += h_picks;
			} else {
				dt->samples_err++;
			}
		} else {
			dt->samples_err++;
		}
		return;
	}

	if (!strncmp(line, "ARMED ", 6)) {
		char st[32] = "", slots_str[512] = "", extra = 0;
		int err_no = -1;
		uint64_t epoch = 0;
		unsigned cnt = 0, hold_ms = 0;
		int m = sscanf(line,
			       "ARMED status=%31s errno=%d epoch=%" SCNu64
			       " count=%u slots=%511s hold_ms=%u%c",
			       st, &err_no, &epoch, &cnt, slots_str, &hold_ms, &extra);

		if (m == 6 && !strcmp(st, "ok") && err_no == 0 && cnt > 0 &&
		    cnt <= UP_MGLRU_BATCH) {
			dt->armed_ok++;
			if (!dt->first_armed_seen) {
				dt->first_armed_seen = true;
				if (dt->cold_origin_ns > 0 && ts_ns >= dt->cold_origin_ns)
					dt->time_to_ready_us =
						(ts_ns - dt->cold_origin_ns) / UINT64_C(1000);
				if (!dt->timed_active)
					dt->ready_armed = 1U;
			}
		} else {
			dt->armed_err++;
		}
		return;
	}

	if (!strncmp(line, "DONE ", 5)) {
		char st[32] = "", slots_str[512] = "", reason[32] = "", extra = 0;
		int code = -999;
		uint64_t epoch = 0;
		unsigned cnt = 0, iso = 0, po = 0, rec = 0, recent = 0;
		unsigned conf = 0, rej = 0;
		int m = sscanf(line,
			       "DONE status=%31s code=%d epoch=%" SCNu64
			       " count=%u slots=%511s isolated=0x%x pageout=0x%x"
			       " reclaimed=0x%x recent=0x%x confirmed=%u rejected=%u"
			       " reason=%31s%c",
			       st, &code, &epoch, &cnt, slots_str, &iso, &po, &rec,
			       &recent, &conf, &rej, reason, &extra);

		dt->dones_total++;
		if (m == 12 && code == 0 && !strcmp(st, "ok")) {
			uint64_t c_rec = 0, h_rec = 0;

			if (!strcmp(reason, "charge"))
				dt->dones_charge++;
			dt->isolated_pages += (uint64_t)__builtin_popcount(iso);
			dt->pageout_pages += (uint64_t)__builtin_popcount(po);
			dt->reclaimed_pages += (uint64_t)__builtin_popcount(rec);
			dt->recent_pages += (uint64_t)__builtin_popcount(recent);
			dt->confirmed_pages += conf;
			dt->rejected_pages += rej;
			if (classify_daemon_slots(dt, slots_str, cnt, rec, true,
						  &c_rec, &h_rec)) {
				dt->cold_confirmed += c_rec;
				dt->hot_confirmed += h_rec;
			} else {
				dt->dones_err++;
			}
		} else if (m == 12 && code == -ECANCELED) {
			dt->dones_canceled++;
			dt->rejected_pages += rej;
		} else {
			dt->dones_err++;
			if (m == 12)
				dt->rejected_pages += rej;
		}
		return;
	}

	if (!strncmp(line, "UNSETTLED ", 10)) {
		char st[32] = "", slots_str[512] = "", reason[32] = "";
		int err_no = 0;
		uint64_t epoch = 0;
		unsigned cnt = 0, retries = 0;
		int m = sscanf(line,
			       "UNSETTLED status=%31s errno=%d epoch=%" SCNu64
			       " count=%u slots=%511s retries=%u reason=%31s",
			       st, &err_no, &epoch, &cnt, slots_str, &retries, reason);

		dt->unsettled += (m >= 4 && cnt > 0) ? cnt : 1U;
		dt->dones_err++;
		return;
	}

	if (!strncmp(line, "EXIT ", 5)) {
		char st[32] = "", reason[32] = "", extra = 0;
		uint64_t s = 0, a = 0, d = 0, c = 0, conf = 0, rej = 0;
		uint64_t r = 0, rs = 0, ew = 0;
		unsigned uns = 0;
		int m12 = sscanf(line,
				 "EXIT status=%31s reason=%31s samples=%" SCNu64
				 " armed=%" SCNu64 " dones=%" SCNu64 " canceled=%" SCNu64
				 " confirmed=%" SCNu64 " rejected=%" SCNu64
				 " resets=%" SCNu64 " resyncs=%" SCNu64
				 " empty_wakeups=%" SCNu64 " unsettled=%u%c",
				 st, reason, &s, &a, &d, &c, &conf, &rej, &r, &rs,
				 &ew, &uns, &extra);
		int m11 = (m12 == 12) ? 12 :
			  sscanf(line,
				 "EXIT status=%31s reason=%31s samples=%" SCNu64
				 " armed=%" SCNu64 " dones=%" SCNu64 " canceled=%" SCNu64
				 " confirmed=%" SCNu64 " rejected=%" SCNu64
				 " resets=%" SCNu64 " resyncs=%" SCNu64
				 " empty_wakeups=%" SCNu64 "%c",
				 st, reason, &s, &a, &d, &c, &conf, &rej, &r, &rs,
				 &ew, &extra);

		if (m12 == 12 || m11 == 11) {
			dt->exit_seen = true;
			sanitize_token(st);
			sanitize_token(reason);
			memcpy(dt->exit_status, st, sizeof(dt->exit_status));
			dt->exit_status[sizeof(dt->exit_status) - 1U] = '\0';
			memcpy(dt->exit_reason, reason, sizeof(dt->exit_reason));
			dt->exit_reason[sizeof(dt->exit_reason) - 1U] = '\0';
			dt->exit_samples = s;
			dt->exit_armed = a;
			dt->exit_dones = d;
			dt->exit_canceled = c;
			dt->exit_confirmed = conf;
			dt->exit_rejected = rej;
			dt->resets = r;
			dt->resyncs = rs;
			dt->empty_wakeups = ew;
			if (m12 == 12 && uns > dt->unsettled)
				dt->unsettled = uns;
		} else {
			dt->proto_err++;
		}
		return;
	}

	dt->proto_err++;
}

static void dt_drain_available(struct daemon_tracker *dt)
{
	if (dt->fd < 0 || dt->eof)
		return;

	for (;;) {
		if (dt->len >= sizeof(dt->buf)) {
			dt->proto_err++;
			dt->len = 0;
		}
		ssize_t r = read(dt->fd, dt->buf + dt->len, sizeof(dt->buf) - dt->len);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			dt->proto_err++;
			dt->eof = true;
			break;
		}
		if (r == 0) {
			dt->eof = true;
			if (dt->len > 0)
				dt->proto_err++;
			break;
		}
		uint64_t ts_ns = now_ns();

		dt->len += (size_t)r;
		for (;;) {
			char *nl = memchr(dt->buf, '\n', dt->len);

			if (!nl)
				break;
			size_t line_len = (size_t)(nl - dt->buf);
			char line[1024];

			if (line_len < sizeof(line)) {
				memcpy(line, dt->buf, line_len);
				line[line_len] = '\0';
				dt_handle_line(dt, line, ts_ns);
			} else {
				dt->proto_err++;
			}
			size_t rest = dt->len - (line_len + 1U);

			if (rest > 0)
				memmove(dt->buf, nl + 1, rest);
			dt->len = rest;
		}
	}
}

static void dt_wait_until(struct daemon_tracker *dt, bool want_armed, bool want_eof,
			  uint64_t deadline_ns)
{
	if (dt->fd < 0)
		return;

	for (;;) {
		dt_drain_available(dt);
		if (want_eof) {
			if (dt->eof)
				return;
		} else if (want_armed) {
			if (dt->first_armed_seen || dt->eof)
				return;
		} else {
			if (dt->ready_seen || dt->eof)
				return;
		}

		uint64_t now = now_ns();

		if (now >= deadline_ns)
			return;
		int rem_ms = (int)((deadline_ns - now + UINT64_C(999999)) / UINT64_C(1000000));
		struct pollfd pfd = { .fd = dt->fd, .events = POLLIN, .revents = 0 };
		int pr = poll(&pfd, 1, rem_ms);

		if (pr < 0 && errno == EINTR)
			continue;
		if (pr <= 0)
			return;
	}
}

static void terminate_owner_daemon(void)
{
	int st = 0;

	if (g_owner_daemon_pid <= 0)
		return;
	if (waitpid(g_owner_daemon_pid, &st, WNOHANG) == g_owner_daemon_pid) {
		g_owner_daemon_pid = -1;
		return;
	}
	(void)kill(g_owner_daemon_pid, SIGTERM);
	uint64_t deadline = now_ns() + (uint64_t)DAEMON_STOP_TIMEOUT_MS * UINT64_C(1000000);

	while (now_ns() < deadline) {
		if (waitpid(g_owner_daemon_pid, &st, WNOHANG) == g_owner_daemon_pid) {
			g_owner_daemon_pid = -1;
			return;
		}
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 10000000L };

		(void)nanosleep(&ts, NULL);
	}
	(void)kill(g_owner_daemon_pid, SIGKILL);
	(void)waitpid(g_owner_daemon_pid, &st, 0);
	g_owner_daemon_pid = -1;
}

static void check_owner(bool ok, const char *why)
{
	if (!ok) {
		int saved = errno;

		terminate_owner_daemon();
		errno = saved;
		if (errno)
			perror(why);
		else
			fprintf(stderr, "mglru-pair-bench owner error: %s\n", why);
		fflush(stderr);
		_exit(2);
	}
}

static unsigned char *alloc_guarded_anon(size_t len, void **guard_base, size_t *guard_len)
{
	size_t total = len + 2U * (size_t)PAGE_BYTES;
	unsigned char *base = mmap(NULL, total, PROT_NONE,
				   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	check_owner(base != MAP_FAILED, "guard mmap");
	unsigned char *p = mmap(base + PAGE_BYTES, len, PROT_READ | PROT_WRITE,
				MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);

	check_owner(p == base + PAGE_BYTES, "anon mmap");
	(void)madvise(p, len, MADV_NOHUGEPAGE);
	*guard_base = base;
	*guard_len = total;
	return p;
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

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a;
	uint64_t y = *(const uint64_t *)b;

	return (x > y) - (x < y);
}

static uint64_t nearest_rank_pct(const uint64_t *sorted, size_t n, uint32_t pct)
{
	if (n == 0)
		return 0;
	size_t rank = ((size_t)pct * n + 99U) / 100U;

	if (rank == 0)
		rank = 1;
	if (rank > n)
		rank = n;
	return sorted[rank - 1U];
}

static void flush_memcg_pcp_stock(unsigned char *scratch)
{
	size_t len = (size_t)STOCK_FLUSH_PAGES * PAGE_BYTES;
	unsigned char *tmp = mmap(NULL, len, PROT_READ | PROT_WRITE,
				  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	check_owner(tmp != MAP_FAILED, "stock flush mmap");
	(void)madvise(tmp, len, MADV_NOHUGEPAGE);
	for (uint32_t i = 0; i < STOCK_FLUSH_PAGES; i++)
		((volatile unsigned char *)tmp)[(size_t)i * PAGE_BYTES] = (unsigned char)(i + 1U);
	check_owner(munmap(tmp, len) == 0, "stock flush munmap");
	(void)madvise(scratch, PAGE_BYTES, MADV_COLD);
}

static void warmup_touch_hot(const unsigned char *file, uint32_t hot_start,
			     uint32_t half_pages, uint32_t *perm, struct rng_state *rng)
{
	shuffle_u32(perm, half_pages, rng);
	__asm__ volatile("" ::: "memory");
	for (uint32_t i = 0; i < half_pages; i++) {
		uint32_t in_page = (uint32_t)(rng_next(rng) & 4095ULL);
		size_t off = (size_t)(hot_start + perm[i]) * PAGE_BYTES + in_page;

		check_owner(((volatile const unsigned char *)file)[off] == data_tag(off),
			    "warmup hot touch");
	}
	__asm__ volatile("" ::: "memory");
}

static uint64_t run_one_probe_op(const unsigned char *file, const unsigned char *anon,
				 uint32_t pages, uint32_t hot_start, uint32_t half_pages,
				 const uint32_t *perm, uint32_t *perm_cursor,
				 struct rng_state *rng, uint64_t digest_in)
{
	uint64_t acc = digest_in;
	uint32_t hot_quarter = half_pages / 4U ? half_pages / 4U : 1U;
	volatile const unsigned char *vfile = (volatile const unsigned char *)file;
	volatile const unsigned char *vanon = (volatile const unsigned char *)anon;

	/* 4 swept hot-file probes guaranteeing full hot-half coverage per wave. */
	for (uint32_t k = 0; k < 4U; k++) {
		uint64_t r = rng_next(rng);
		uint32_t rel = perm[(*perm_cursor)++ % half_pages];
		uint32_t base_in = (uint32_t)(r & (uint64_t)(PAGE_BYTES - PROBE_STRIDE_BYTES));
		size_t off0 = (size_t)(hot_start + rel) * PAGE_BYTES + base_in;
		size_t off1 = off0 + (PROBE_STRIDE_BYTES - 1U);
		unsigned char b0 = vfile[off0];
		unsigned char b1 = vfile[off1];

		acc = (acc ^ (uint64_t)b0 ^ ((uint64_t)b1 << 8) ^ (uint64_t)rel) *
		      UINT64_C(1099511628211);
	}

	/* 4 skewed hot-spot file probes inside the hot file half. */
	for (uint32_t k = 0; k < 4U; k++) {
		uint64_t r = rng_next(rng);
		uint32_t rel = (uint32_t)(r % hot_quarter);
		uint32_t base_in = (uint32_t)((r >> 16) &
					      (uint64_t)(PAGE_BYTES - PROBE_STRIDE_BYTES));
		size_t off0 = (size_t)(hot_start + rel) * PAGE_BYTES + base_in;
		size_t off1 = off0 + (PROBE_STRIDE_BYTES - 1U);
		unsigned char b0 = vfile[off0];
		unsigned char b1 = vfile[off1];

		acc = (acc ^ (uint64_t)b0 ^ ((uint64_t)b1 << 8) ^ (uint64_t)rel) *
		      UINT64_C(1099511628211);
	}

	/* 4 seeded anonymous working-set probes across all anon pages. */
	for (uint32_t k = 0; k < 4U; k++) {
		uint64_t r = rng_next(rng);
		uint32_t aidx = (uint32_t)(r % pages);
		uint32_t base_in = (uint32_t)((r >> 16) &
					      (uint64_t)(PAGE_BYTES - PROBE_STRIDE_BYTES));
		size_t off0 = (size_t)aidx * PAGE_BYTES + base_in;
		size_t off1 = off0 + (PROBE_STRIDE_BYTES - 1U);
		unsigned char b0 = vanon[off0];
		unsigned char b1 = vanon[off1];

		acc = (acc ^ (uint64_t)b0 ^ ((uint64_t)b1 << 8) ^ (uint64_t)aidx) *
		      UINT64_C(1099511628211);
	}

	return acc;
}

static void spawn_userspace_ringd(const struct bench_cfg *cfg, int *ring_fd_inout,
				  int daemon_out_fd)
{
	int sync_pipe[2];
	int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);

	check_owner(devnull >= 0, "open /dev/null");
	check_owner(pipe2(sync_pipe, O_CLOEXEC) == 0, "sync pipe");

	char root_procs[512];

	check_owner(build_cg_path(root_procs, sizeof(root_procs), cfg, false,
				  "cgroup.procs") == 0,
		    "root cgroup.procs path");

	long ncpus = sysconf(_SC_NPROCESSORS_ONLN);
	pid_t daemon = fork();

	check_owner(daemon >= 0, "fork daemon");
	if (daemon == 0) {
		if (control_noexit(root_procs, "0") != 0)
			_exit(125);

		if (ncpus > 0) {
			cpu_set_t all_cpus;

			CPU_ZERO(&all_cpus);
			for (long c = 0; c < ncpus && c < CPU_SETSIZE; c++)
				CPU_SET((int)c, &all_cpus);
			(void)sched_setaffinity(0, sizeof(all_cpus), &all_cpus);
		}

		close(sync_pipe[1]);
		unsigned char dummy = 0;

		for (;;) {
			ssize_t sr = read(sync_pipe[0], &dummy, 1);

			if (sr < 0 && errno == EINTR)
				continue;
			break;
		}
		close(sync_pipe[0]);

		int in_hi = lift_fd_above(devnull, MIN_SAFE_FD);
		int out_hi = lift_fd_above(daemon_out_fd, MIN_SAFE_FD);
		int ring_hi = lift_fd_above(*ring_fd_inout, MIN_SAFE_FD);

		for (int fd = 3; fd < 128; fd++) {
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

		/* Fixed default file-path contract for upager-ringd. */
		execl(cfg->daemon_bin, "upager-ringd",
		      "--ring-fd", "3",
		      "--interval-ms", "250",
		      "--batch", "32",
		      "--swappiness", "0",
		      "--hold-ms", "3000",
		      (char *)NULL);
		perror("execl upager-ringd");
		_exit(127);
	}

	g_owner_daemon_pid = daemon;
	close(devnull);
	close(sync_pipe[0]);
	check_owner(close(*ring_fd_inout) == 0, "owner close ring_fd");
	*ring_fd_inout = -1;
	close(sync_pipe[1]);
}

static bool wait4_bounded(pid_t pid, int *status_out, struct rusage *ru_out, int timeout_ms)
{
	uint64_t deadline = now_ns() + (uint64_t)timeout_ms * UINT64_C(1000000);

	memset(ru_out, 0, sizeof(*ru_out));
	for (;;) {
		pid_t r = wait4(pid, status_out, WNOHANG, ru_out);

		if (r == pid)
			return true;
		if (r < 0 && errno != EINTR)
			return false;
		if (now_ns() >= deadline)
			return false;
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 10000000L };

		(void)nanosleep(&ts, NULL);
	}
}

static int run_owner_child(const struct bench_cfg *cfg, int to_sup, int from_sup,
			   int daemon_out_fd)
{
	struct owner_report rep;

	memset(&rep, 0, sizeof(rep));
	rep.daemon_rc = -1;

	const uint32_t pages = cfg->pages;
	const uint32_t half_pages = pages / 2U;
	const uint32_t cold_start = (cfg->dir == DIR_COLD1) ? half_pages : 0U;
	const uint32_t hot_start = (cfg->dir == DIR_COLD1) ? 0U : half_pages;
	const uint32_t pressure_pages = cfg->headroom_pages + cfg->waves * cfg->wave_pages;
	const uint32_t total_ops = cfg->waves * cfg->ops_per_wave;
	const size_t ws_len = (size_t)pages * PAGE_BYTES;
	const size_t press_len = (size_t)pressure_pages * PAGE_BYTES;

	struct page_bm cold_bm = bm_range(cold_start, half_pages);
	struct page_bm hot_bm = bm_range(hot_start, half_pages);

	cpu_set_t cpus;

	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	(void)sched_setaffinity(0, sizeof(cpus), &cpus);

	char cg_procs[512], expected_cg_suffix[128];

	check_owner(build_cg_path(cg_procs, sizeof(cg_procs), cfg, true, "cgroup.procs") == 0,
		    "owner cgroup.procs path");
	check_owner(control_noexit(cg_procs, "0") == 0, "enter pagerlab cgroup");
	int sfn = snprintf(expected_cg_suffix, sizeof(expected_cg_suffix), "/%s", cfg->cgroup_name);

	check_owner(sfn > 0 && (size_t)sfn < sizeof(expected_cg_suffix), "cg suffix");
	rep.owner_cg_ok = pid_in_cg2(getpid(), expected_cg_suffix) ? 1U : 0U;

	int disk = open(cfg->disk, O_RDONLY | O_CLOEXEC);

	check_owner(disk >= 0, "open data disk");
	off_t dsz = lseek(disk, 0, SEEK_END);

	check_owner(dsz >= (off_t)ws_len, "lseek data disk");
	rep.disk_bytes = (uint64_t)dsz;

	unsigned char *scratch = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE,
				      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	check_owner(scratch != MAP_FAILED, "scratch mmap");
	*(volatile unsigned char *)scratch = 1U;

	/* Pre-allocate and fault measurement buffers before memcg/rusage baseline. */
	size_t lats_bytes = page_round_up((size_t)total_ops * sizeof(uint64_t));
	size_t perm_bytes = page_round_up((size_t)half_pages * sizeof(uint32_t));
	uint64_t *op_lats = mmap(NULL, lats_bytes, PROT_READ | PROT_WRITE,
				 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	uint32_t *hot_perm = mmap(NULL, perm_bytes, PROT_READ | PROT_WRITE,
				  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	check_owner(op_lats != MAP_FAILED && hot_perm != MAP_FAILED, "aux mmap");
	memset(op_lats, 0, lats_bytes);
	memset(hot_perm, 0, perm_bytes);

	void *anon_guard = NULL, *press_guard = NULL;
	size_t anon_guard_len = 0, press_guard_len = 0;
	unsigned char *anon = alloc_guarded_anon(ws_len, &anon_guard, &anon_guard_len);
	unsigned char *file = mmap(NULL, ws_len, PROT_READ, MAP_SHARED, disk, 0);

	check_owner(file != MAP_FAILED && madvise(file, ws_len, MADV_RANDOM) == 0,
		    "file mmap MADV_RANDOM");
	/* Pre-map pressure buffer untouched so faults occur strictly during timing. */
	unsigned char *pressure = alloc_guarded_anon(press_len, &press_guard, &press_guard_len);

	for (size_t i = 0; i < ws_len; i++) {
		unsigned char expected = data_tag(i);

		anon[i] = expected;
		check_owner(((volatile const unsigned char *)file)[i] == expected,
			    "initial disk data verification");
	}

	struct page_bm init_anon_bm, init_file_bm;

	check_owner(resident_bm_noexit(anon, pages, &init_anon_bm) == 0 &&
		    resident_bm_noexit(file, pages, &init_file_bm) == 0,
		    "initial mincore");
	check_owner(bm_popcount(&init_anon_bm) == pages &&
		    bm_popcount(&init_file_bm) == pages,
		    "initial working set resident");

	/* Drain per-CPU memcg charge stock before MGLRU registration and warmup. */
	flush_memcg_pcp_stock(scratch);

	int ctl_fd = -1;
	int rfd = -1;
	uint64_t t_cold0 = now_ns();

	if (cfg->mode == MODE_USERSPACE) {
		ctl_fd = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
		check_owner(ctl_fd >= 0, "open /sys/kernel/debug/upager_policy");

		rfd = ioctl(ctl_fd, UP_PRE_REGION_CREATE);
		check_owner(rfd >= 0, "UP_PRE_REGION_CREATE");

		struct up_anon_region reg = {
			.start = (uintptr_t)anon,
			.pages = pages,
			.reserved = 0,
		};

		check_owner(ioctl(rfd, UP_PRE_REGION_SET, &reg) == 0, "UP_PRE_REGION_SET");
		reg.start = (uintptr_t)file;
		check_owner(ioctl(rfd, UP_PRE_REGION_FILE_SET, &reg) == 0,
			    "UP_PRE_REGION_FILE_SET");

		uint32_t nid = 0;

		check_owner(ioctl(rfd, UP_PRE_MGLRU_ENABLE, &nid) == 0,
			    "UP_PRE_MGLRU_ENABLE");
		int ring_fd = ioctl(rfd, UP_PRE_MGLRU_RING, 0);

		check_owner(ring_fd >= 0, "UP_PRE_MGLRU_RING");
		rep.upager_fds_opened = 3U;

		spawn_userspace_ringd(cfg, &ring_fd, daemon_out_fd);
		close(daemon_out_fd);
		daemon_out_fd = -1;

		rep.daemon_spawned = 1U;
		rep.owner_ring_closed = (ring_fd == -1) ? 1U : 0U;

		unsigned char cmd = 'S';
		unsigned char ack = 0;

		check_owner(write_full_noexit(to_sup, &cmd, 1) == 0 &&
			    write_full_noexit(to_sup, &t_cold0, sizeof(t_cold0)) == 0,
			    "send S to supervisor");
		check_owner(read_full_bounded(from_sup, &ack, 1, SUPERVISOR_TIMEOUT_MS) == 1 &&
			    ack == 'G',
			    "wait READY ack from supervisor");
		rep.daemon_cg_ready_ok =
			(g_owner_daemon_pid > 0 &&
			 pid_in_cg2(g_owner_daemon_pid, "/")) ? 1U : 0U;
	} else {
		/* Native mode: zero upager fds opened, zero daemon processes. */
		rep.upager_fds_opened = 0U;
		rep.daemon_spawned = 0U;
		rep.owner_ring_closed = 0U;
		rep.daemon_cg_ready_ok = 0U;
		rep.daemon_cg_term_ok = 0U;
		rep.daemon_cg_ok = 0U;
	}

	/* Identical warmup reread schedule across native and userspace modes. */
	struct rng_state warm_rng;

	rng_seed(&warm_rng, cfg->seed ^ UINT64_C(0x5741524d55503031));
	for (uint32_t t = 0; t < cfg->warmup_ticks; t++) {
		warmup_touch_hot(file, hot_start, half_pages, hot_perm, &warm_rng);
		rep.warmup_rereads++;
		(void)sleep_ms_monotonic(cfg->warmup_step_ms);
	}

	if (cfg->mode == MODE_USERSPACE) {
		uint64_t tw0 = now_ns();
		unsigned char cmd = 'W';
		unsigned char ack = 0;

		check_owner(write_full_noexit(to_sup, &cmd, 1) == 0, "send W to supervisor");
		check_owner(read_full_bounded(from_sup, &ack, 1, SUPERVISOR_TIMEOUT_MS) == 1 &&
			    ack == 'G',
			    "wait ARMED check ack from supervisor");
		uint64_t tw1 = now_ns();

		rep.extra_ready_wait_us = tw1 >= tw0 ? (tw1 - tw0) / UINT64_C(1000) : 0;
	}

	uint64_t t_cold1 = now_ns();

	rep.cold_start_us = t_cold1 >= t_cold0 ? (t_cold1 - t_cold0) / UINT64_C(1000) : 0;

	struct page_bm pre_anon_bm, pre_file_bm;

	check_owner(resident_bm_noexit(anon, pages, &pre_anon_bm) == 0 &&
		    resident_bm_noexit(file, pages, &pre_file_bm) == 0,
		    "pre-timed mincore");
	rep.anon_before = bm_popcount(&pre_anon_bm);
	rep.file_before = bm_popcount(&pre_file_bm);
	rep.pre_timed_evicted = (pages - rep.anon_before) + (pages - rep.file_before);

	/* Arm cgroup swap=0 and memory.max right before the timed phase begins. */
	{
		unsigned char cmd = 'B';
		unsigned char ack = 0;

		check_owner(write_full_noexit(to_sup, &cmd, 1) == 0, "send B to supervisor");
		check_owner(read_full_bounded(from_sup, &ack, 1, SUPERVISOR_TIMEOUT_MS) == 1 &&
			    ack == 'G',
			    "wait B ack from supervisor");
	}

	/*
	 * FORMAL TIMED PHASE:
	 * Identical instruction stream in native and userspace modes.
	 * Zero serial I/O, zero supervisor/daemon IPC, predetermined pressure.
	 */
	struct rng_state work_rng;
	struct rusage ru0, ru1;

	rng_seed(&work_rng, cfg->seed);
	check_owner(getrusage(RUSAGE_SELF, &ru0) == 0, "getrusage before");
	uint64_t t_timed0 = now_ns();

	uint32_t press_cursor = 0;
	uint32_t op_cursor = 0;
	uint64_t paced_sleep_us = 0;
	uint64_t digest = UINT64_C(14695981039346656037);

	for (uint32_t w = 0; w < cfg->waves; w++) {
		uint32_t chunk = (w == 0) ? (cfg->headroom_pages + cfg->wave_pages) :
					    cfg->wave_pages;

		for (uint32_t p = 0; p < chunk; p++) {
			size_t poff = (size_t)press_cursor * PAGE_BYTES;

			((volatile unsigned char *)pressure)[poff] = pressure_tag(press_cursor);
			((volatile unsigned char *)pressure)[poff + 64U] =
				(unsigned char)(pressure_tag(press_cursor) ^ 0xa5U);
			press_cursor++;
		}

		uint32_t first_half_ops = cfg->ops_per_wave / 2U;
		uint32_t second_half_ops = cfg->ops_per_wave - first_half_ops;
		uint32_t perm_cursor = 0;

		shuffle_u32(hot_perm, half_pages, &work_rng);
		for (uint32_t op = 0; op < first_half_ops; op++) {
			uint64_t op0 = now_ns();

			digest = run_one_probe_op(file, anon, pages, hot_start, half_pages,
						  hot_perm, &perm_cursor, &work_rng, digest);
			uint64_t op1 = now_ns();

			op_lats[op_cursor++] = op1 >= op0 ? (op1 - op0) : 0;
		}

		if (w + 1U < cfg->waves && cfg->wave_interval_ms > 0)
			paced_sleep_us += sleep_ms_monotonic(cfg->wave_interval_ms);

		perm_cursor = 0;
		shuffle_u32(hot_perm, half_pages, &work_rng);
		for (uint32_t op = 0; op < second_half_ops; op++) {
			uint64_t op0 = now_ns();

			digest = run_one_probe_op(file, anon, pages, hot_start, half_pages,
						  hot_perm, &perm_cursor, &work_rng, digest);
			uint64_t op1 = now_ns();

			op_lats[op_cursor++] = op1 >= op0 ? (op1 - op0) : 0;
		}
	}

	uint64_t t_timed1 = now_ns();

	check_owner(getrusage(RUSAGE_SELF, &ru1) == 0, "getrusage after");

	/* Snapshot post-timed residency and RSS before lifting memory.max. */
	struct page_bm post_anon_bm, post_file_bm;

	check_owner(resident_bm_noexit(anon, pages, &post_anon_bm) == 0 &&
		    resident_bm_noexit(file, pages, &post_file_bm) == 0,
		    "post-timed mincore");
	rep.owner_vmrss_kb = read_proc_vmrss_kb(getpid());
	rep.owner_maxrss_kb = ru1.ru_maxrss > 0 ? (uint64_t)ru1.ru_maxrss : 0;

	{
		unsigned char cmd = 'E';
		unsigned char ack = 0;

		check_owner(write_full_noexit(to_sup, &cmd, 1) == 0, "send E to supervisor");
		check_owner(read_full_bounded(from_sup, &ack, 1, SUPERVISOR_TIMEOUT_MS) == 1 &&
			    ack == 'G',
			    "wait E ack from supervisor");
	}

	/* Stop standalone upager-ringd via SIGTERM and collect its exact rusage/RSS. */
	if (cfg->mode == MODE_USERSPACE && g_owner_daemon_pid > 0) {
		int dst = 0;
		struct rusage dru;

		rep.daemon_cg_term_ok = pid_in_cg2(g_owner_daemon_pid, "/") ? 1U : 0U;
		rep.daemon_cg_ok =
			(rep.daemon_cg_ready_ok && rep.daemon_cg_term_ok) ? 1U : 0U;
		rep.daemon_vmrss_kb = read_proc_vmrss_kb(g_owner_daemon_pid);
		(void)kill(g_owner_daemon_pid, SIGTERM);
		bool reaped = wait4_bounded(g_owner_daemon_pid, &dst, &dru,
					    DAEMON_STOP_TIMEOUT_MS);

		if (!reaped) {
			(void)kill(g_owner_daemon_pid, SIGKILL);
			(void)wait4(g_owner_daemon_pid, &dst, 0, &dru);
			rep.daemon_rc = -2;
		} else if (WIFEXITED(dst)) {
			rep.daemon_rc = (int32_t)WEXITSTATUS(dst);
		} else if (WIFSIGNALED(dst)) {
			rep.daemon_rc = -(int32_t)WTERMSIG(dst);
		}
		g_owner_daemon_pid = -1;

		rep.daemon_user_us = tv_to_us(&dru.ru_utime);
		rep.daemon_sys_us = tv_to_us(&dru.ru_stime);
		rep.daemon_cpu_us = rep.daemon_user_us + rep.daemon_sys_us;
		rep.daemon_minflt = dru.ru_minflt > 0 ? (uint64_t)dru.ru_minflt : 0;
		rep.daemon_majflt = dru.ru_majflt > 0 ? (uint64_t)dru.ru_majflt : 0;
		rep.daemon_maxrss_kb = dru.ru_maxrss > 0 ? (uint64_t)dru.ru_maxrss : 0;
		if (rep.daemon_vmrss_kb == 0)
			rep.daemon_vmrss_kb = rep.daemon_maxrss_kb;
	}

	if (rfd >= 0) {
		close(rfd);
		rfd = -1;
	}
	if (ctl_fd >= 0) {
		close(ctl_fd);
		ctl_fd = -1;
	}

	/*
	 * Wait for fixed >= 2300ms memcg delayed observation snapshot in
	 * supervisor (identical budget across all configurations) before readback.
	 */
	{
		unsigned char cmd = 'Q';
		unsigned char ack = 0;

		check_owner(write_full_noexit(to_sup, &cmd, 1) == 0, "send Q to supervisor");
		check_owner(read_full_bounded(from_sup, &ack, 1, SUPERVISOR_TIMEOUT_MS) == 1 &&
			    ack == 'G',
			    "wait Q ack from supervisor");
	}

	/* Full byte-by-byte readback verification across anon, file, and pressure. */
	struct rusage rb0, rb1;

	check_owner(getrusage(RUSAGE_SELF, &rb0) == 0, "getrusage pre-readback");
	uint32_t data_ok = 1U;

	for (size_t i = 0; i < ws_len; i++) {
		unsigned char expected = data_tag(i);

		if (anon[i] != expected || file[i] != expected) {
			data_ok = 0U;
			break;
		}
	}

	uint32_t pressure_ok = 1U;

	for (uint32_t p = 0; p < press_cursor; p++) {
		size_t poff = (size_t)p * PAGE_BYTES;
		unsigned char pt = pressure_tag(p);

		if (pressure[poff] != pt || pressure[poff + 64U] != (unsigned char)(pt ^ 0xa5U)) {
			pressure_ok = 0U;
			break;
		}
	}
	check_owner(getrusage(RUSAGE_SELF, &rb1) == 0, "getrusage post-readback");

	struct page_bm rb_anon_bm, rb_file_bm;

	check_owner(resident_bm_noexit(anon, pages, &rb_anon_bm) == 0 &&
		    resident_bm_noexit(file, pages, &rb_file_bm) == 0,
		    "post-readback mincore");

	rep.data_ok = data_ok;
	rep.pressure_ok = pressure_ok;
	rep.post_anon_resident = bm_popcount(&rb_anon_bm);
	rep.post_file_resident = bm_popcount(&rb_file_bm);
	rep.post_resident = (rep.post_anon_resident == pages &&
			     rep.post_file_resident == pages) ? 1U : 0U;
	rep.readback_minflt = delta_u64(rb1.ru_minflt > 0 ? (uint64_t)rb1.ru_minflt : 0,
					rb0.ru_minflt > 0 ? (uint64_t)rb0.ru_minflt : 0);
	rep.readback_majflt = delta_u64(rb1.ru_majflt > 0 ? (uint64_t)rb1.ru_majflt : 0,
					rb0.ru_majflt > 0 ? (uint64_t)rb0.ru_majflt : 0);

	/* Residency deltas across the timed phase. */
	struct page_bm file_ev_bm = bm_andnot(&pre_file_bm, &post_file_bm);
	struct page_bm anon_ev_bm = bm_andnot(&pre_anon_bm, &post_anon_bm);
	struct page_bm cold_ev_bm = bm_and(&file_ev_bm, &cold_bm);
	struct page_bm hot_ev_bm = bm_and(&file_ev_bm, &hot_bm);

	rep.anon_after = bm_popcount(&post_anon_bm);
	rep.file_after = bm_popcount(&post_file_bm);
	rep.file_evicted = bm_popcount(&file_ev_bm);
	rep.cold_evicted = bm_popcount(&cold_ev_bm);
	rep.hot_evicted = bm_popcount(&hot_ev_bm);
	rep.anon_evicted = bm_popcount(&anon_ev_bm);

	/* Timed workload & latency percentiles. */
	rep.ops_completed = op_cursor;
	rep.work_bytes = (uint64_t)op_cursor * (uint64_t)PROBES_PER_OP *
			 (uint64_t)PROBE_STRIDE_BYTES;
	rep.pressure_faulted = press_cursor;
	rep.timed_elapsed_us = t_timed1 >= t_timed0 ?
			       (t_timed1 - t_timed0) / UINT64_C(1000) : 0;
	rep.paced_sleep_us = paced_sleep_us;
	rep.active_work_us = rep.timed_elapsed_us > paced_sleep_us ?
			     (rep.timed_elapsed_us - paced_sleep_us) : 1ULL;
	if (rep.timed_elapsed_us == 0)
		rep.timed_elapsed_us = 1ULL;
	rep.total_wall_us = rep.cold_start_us + rep.timed_elapsed_us;
	rep.work_digest = digest;

	if (op_cursor > 0) {
		uint64_t sum_ns = 0;

		for (uint32_t i = 0; i < op_cursor; i++)
			sum_ns += op_lats[i];
		qsort(op_lats, op_cursor, sizeof(op_lats[0]), cmp_u64);
		rep.lat_min_ns = op_lats[0];
		if ((op_cursor % 2U) == 1U) {
			rep.lat_median_ns = op_lats[op_cursor / 2U];
		} else {
			rep.lat_median_ns = (op_lats[op_cursor / 2U - 1U] +
					     op_lats[op_cursor / 2U]) / 2ULL;
		}
		rep.lat_p95_ns = nearest_rank_pct(op_lats, op_cursor, 95U);
		rep.lat_p99_ns = nearest_rank_pct(op_lats, op_cursor, 99U);
		rep.lat_max_ns = op_lats[op_cursor - 1U];
		rep.lat_mean_ns = sum_ns / (uint64_t)op_cursor;
	}

	/* Owner rusage deltas across the formal timed phase only. */
	rep.owner_user_us = delta_u64(tv_to_us(&ru1.ru_utime), tv_to_us(&ru0.ru_utime));
	rep.owner_sys_us = delta_u64(tv_to_us(&ru1.ru_stime), tv_to_us(&ru0.ru_stime));
	rep.owner_cpu_us = rep.owner_user_us + rep.owner_sys_us;
	rep.owner_minflt = delta_u64(ru1.ru_minflt > 0 ? (uint64_t)ru1.ru_minflt : 0,
				     ru0.ru_minflt > 0 ? (uint64_t)ru0.ru_minflt : 0);
	rep.owner_majflt = delta_u64(ru1.ru_majflt > 0 ? (uint64_t)ru1.ru_majflt : 0,
				     ru0.ru_majflt > 0 ? (uint64_t)ru0.ru_majflt : 0);
	rep.owner_nvcsw = delta_u64(ru1.ru_nvcsw > 0 ? (uint64_t)ru1.ru_nvcsw : 0,
				    ru0.ru_nvcsw > 0 ? (uint64_t)ru0.ru_nvcsw : 0);
	rep.owner_nivcsw = delta_u64(ru1.ru_nivcsw > 0 ? (uint64_t)ru1.ru_nivcsw : 0,
				     ru0.ru_nivcsw > 0 ? (uint64_t)ru0.ru_nivcsw : 0);

	unsigned char rcmd = 'R';

	check_owner(write_full_noexit(to_sup, &rcmd, 1) == 0 &&
		    write_full_noexit(to_sup, &rep, sizeof(rep)) == 0,
		    "send owner_report to supervisor");

	munmap(file, ws_len);
	munmap(anon_guard, anon_guard_len);
	munmap(press_guard, press_guard_len);
	munmap(op_lats, lats_bytes);
	munmap(hot_perm, perm_bytes);
	munmap(scratch, PAGE_BYTES);
	close(disk);
	return 0;
}

static void append_reason(char *buf, size_t cap, const char *reason)
{
	size_t cur = strlen(buf);
	size_t rlen = strlen(reason);

	if (cap == 0 || rlen == 0)
		return;
	if (cur == 0) {
		if (rlen + 1U <= cap)
			memcpy(buf, reason, rlen + 1U);
	} else if (cur + 1U + rlen + 1U <= cap) {
		buf[cur] = ',';
		memcpy(buf + cur + 1U, reason, rlen + 1U);
	}
}

static int wait_owner_msg(int c2p_fd, struct daemon_tracker *dt, void *out, size_t n,
			  int timeout_ms)
{
	unsigned char *p = (unsigned char *)out;
	uint64_t deadline = now_ns() + (uint64_t)timeout_ms * UINT64_C(1000000);

	while (n > 0) {
		if (dt && dt->fd >= 0 && !dt->eof)
			dt_drain_available(dt);

		uint64_t now = now_ns();

		if (now >= deadline)
			return -2;
		int rem_ms = (int)((deadline - now + UINT64_C(999999)) / UINT64_C(1000000));
		struct pollfd pfds[2];
		nfds_t nfds = 1;

		pfds[0].fd = c2p_fd;
		pfds[0].events = POLLIN;
		pfds[0].revents = 0;
		if (dt && dt->fd >= 0 && !dt->eof) {
			pfds[1].fd = dt->fd;
			pfds[1].events = POLLIN;
			pfds[1].revents = 0;
			nfds = 2;
		}

		int pr = poll(pfds, nfds, rem_ms);

		if (pr < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (pr == 0)
			return -2;
		if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)))
			dt_drain_available(dt);
		if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
			ssize_t r = read(c2p_fd, p, n);

			if (r < 0) {
				if (errno == EINTR)
					continue;
				return -1;
			}
			if (r == 0)
				return 0;
			p += r;
			n -= (size_t)r;
		}
	}
	return 1;
}

static void print_usage(FILE *out)
{
	fprintf(out,
		"usage: mglru-pair-bench --mode <native|userspace> --dir <cold0|cold1> [options]\n"
		"   or: mglru-pair-bench <native|userspace> <cold0|cold1> [options]\n"
		"options:\n"
		"  --seed <1..9223372036854775807>     (default 20261215)\n"
		"  --pages <256..4096 even>            (default 512)\n"
		"  --waves <1..64>                     (default 4)\n"
		"  --wave-pages <1..256>               (default 32)\n"
		"  --headroom-pages <4..256>           (default 16)\n"
		"  --ops-per-wave <32..16384 even>     (default 512)\n"
		"  --wave-interval-ms <0..5000>        (default 300)\n"
		"  --warmup-ticks <0..32>              (default 4)\n"
		"  --warmup-step-ms <0..2000>          (default 180)\n"
		"  --ready-timeout-ms <100..15000>     (default 3000)\n"
		"  --settle-ms <2300..15000>           (default 2400)\n"
		"  --disk <path>                       (default /dev/vdb)\n"
		"  --cgroup-root <path>                (default /sys/fs/cgroup)\n"
		"  --cgroup-name <name>                (default pagerlab)\n"
		"  --daemon-bin <path>                 (default /bin/upager-ringd)\n"
		"  --require-comparable                (exit 3 if comparable=0)\n");
}

static bool parse_u32_arg(const char *s, uint32_t min_v, uint32_t max_v, uint32_t *out)
{
	if (!s || s[0] < '0' || s[0] > '9')
		return false;
	char *end = NULL;

	errno = 0;
	unsigned long v = strtoul(s, &end, 10);

	if (errno || end == s || *end != '\0' || v < min_v || v > max_v)
		return false;
	*out = (uint32_t)v;
	return true;
}

static bool parse_u64_arg(const char *s, uint64_t min_v, uint64_t max_v, uint64_t *out)
{
	if (!s || s[0] < '0' || s[0] > '9')
		return false;
	char *end = NULL;

	errno = 0;
	unsigned long long v = strtoull(s, &end, 10);

	if (errno || end == s || *end != '\0' || (uint64_t)v < min_v || (uint64_t)v > max_v)
		return false;
	*out = (uint64_t)v;
	return true;
}

static bool copy_str_arg(const char *s, char *dst, size_t cap, bool forbid_slash)
{
	if (!s || !s[0])
		return false;
	size_t slen = strlen(s);

	if (slen >= cap)
		return false;
	for (const char *p = s; *p; p++) {
		unsigned char c = (unsigned char)*p;

		if (c <= ' ' || c > '~')
			return false;
		if (forbid_slash && c == '/')
			return false;
	}
	memcpy(dst, s, slen + 1U);
	return true;
}

static int parse_cli(int argc, char **argv, struct bench_cfg *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->seed = UINT64_C(20261215);
	cfg->pages = 512U;
	cfg->waves = 4U;
	cfg->wave_pages = 32U;
	cfg->headroom_pages = 16U;
	cfg->ops_per_wave = 512U;
	cfg->wave_interval_ms = 300U;
	cfg->warmup_ticks = 4U;
	cfg->warmup_step_ms = 180U;
	cfg->ready_timeout_ms = 3000U;
	cfg->settle_ms = DEFAULT_MEMCG_SETTLE_MS;
	cfg->require_comparable = false;
	snprintf(cfg->disk, sizeof(cfg->disk), "/dev/vdb");
	snprintf(cfg->cgroup_root, sizeof(cfg->cgroup_root), "/sys/fs/cgroup");
	snprintf(cfg->cgroup_name, sizeof(cfg->cgroup_name), "pagerlab");
	snprintf(cfg->daemon_bin, sizeof(cfg->daemon_bin), "/bin/upager-ringd");

	if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
		print_usage(stdout);
		return 1;
	}

	bool got_mode = false, got_dir = false;
	int i = 1;

	if (argc >= 3 && argv[1][0] != '-' && argv[2][0] != '-') {
		if (!strcmp(argv[1], "native")) {
			cfg->mode = MODE_NATIVE;
			got_mode = true;
		} else if (!strcmp(argv[1], "userspace")) {
			cfg->mode = MODE_USERSPACE;
			got_mode = true;
		} else {
			return -1;
		}

		if (!strcmp(argv[2], "cold0")) {
			cfg->dir = DIR_COLD0;
			got_dir = true;
		} else if (!strcmp(argv[2], "cold1")) {
			cfg->dir = DIR_COLD1;
			got_dir = true;
		} else {
			return -1;
		}
		i = 3;
	}

	while (i < argc) {
		const char *arg = argv[i];

		if (!strcmp(arg, "--help") || !strcmp(arg, "-h")) {
			print_usage(stdout);
			return 1;
		}
		if (!strcmp(arg, "--require-comparable")) {
			cfg->require_comparable = true;
			i++;
			continue;
		}
		if (i + 1 >= argc)
			return -1;
		const char *val = argv[i + 1];

		if (!strcmp(arg, "--mode")) {
			if (!strcmp(val, "native"))
				cfg->mode = MODE_NATIVE;
			else if (!strcmp(val, "userspace"))
				cfg->mode = MODE_USERSPACE;
			else
				return -1;
			got_mode = true;
		} else if (!strcmp(arg, "--dir")) {
			if (!strcmp(val, "cold0"))
				cfg->dir = DIR_COLD0;
			else if (!strcmp(val, "cold1"))
				cfg->dir = DIR_COLD1;
			else
				return -1;
			got_dir = true;
		} else if (!strcmp(arg, "--seed")) {
			if (!parse_u64_arg(val, 1ULL, (uint64_t)INT64_MAX, &cfg->seed))
				return -1;
		} else if (!strcmp(arg, "--pages")) {
			if (!parse_u32_arg(val, MIN_BENCH_PAGES, MAX_BENCH_PAGES, &cfg->pages) ||
			    (cfg->pages % 2U) != 0U)
				return -1;
		} else if (!strcmp(arg, "--waves")) {
			if (!parse_u32_arg(val, 1U, MAX_WAVES, &cfg->waves))
				return -1;
		} else if (!strcmp(arg, "--wave-pages")) {
			if (!parse_u32_arg(val, 1U, MAX_WAVE_PAGES, &cfg->wave_pages))
				return -1;
		} else if (!strcmp(arg, "--headroom-pages")) {
			if (!parse_u32_arg(val, 4U, MAX_HEADROOM_PAGES, &cfg->headroom_pages))
				return -1;
		} else if (!strcmp(arg, "--ops-per-wave")) {
			if (!parse_u32_arg(val, 32U, 16384U, &cfg->ops_per_wave) ||
			    (cfg->ops_per_wave % 2U) != 0U)
				return -1;
		} else if (!strcmp(arg, "--wave-interval-ms")) {
			if (!parse_u32_arg(val, 0U, 5000U, &cfg->wave_interval_ms))
				return -1;
		} else if (!strcmp(arg, "--warmup-ticks")) {
			if (!parse_u32_arg(val, 0U, 32U, &cfg->warmup_ticks))
				return -1;
		} else if (!strcmp(arg, "--warmup-step-ms")) {
			if (!parse_u32_arg(val, 0U, 2000U, &cfg->warmup_step_ms))
				return -1;
		} else if (!strcmp(arg, "--ready-timeout-ms")) {
			if (!parse_u32_arg(val, 100U, 15000U, &cfg->ready_timeout_ms))
				return -1;
		} else if (!strcmp(arg, "--settle-ms")) {
			if (!parse_u32_arg(val, MIN_MEMCG_SETTLE_MS, MAX_MEMCG_SETTLE_MS,
					   &cfg->settle_ms))
				return -1;
		} else if (!strcmp(arg, "--disk")) {
			if (!copy_str_arg(val, cfg->disk, sizeof(cfg->disk), false))
				return -1;
		} else if (!strcmp(arg, "--cgroup-root")) {
			if (!copy_str_arg(val, cfg->cgroup_root, sizeof(cfg->cgroup_root), false))
				return -1;
		} else if (!strcmp(arg, "--cgroup-name")) {
			if (!copy_str_arg(val, cfg->cgroup_name, sizeof(cfg->cgroup_name), true) ||
			    !strcmp(cfg->cgroup_name, "root") ||
			    !strcmp(cfg->cgroup_name, "bad") ||
			    !strcmp(cfg->cgroup_name, "none"))
				return -1;
		} else if (!strcmp(arg, "--daemon-bin")) {
			if (!copy_str_arg(val, cfg->daemon_bin, sizeof(cfg->daemon_bin), false))
				return -1;
		} else {
			return -1;
		}
		i += 2;
	}

	if (!got_mode || !got_dir)
		return -1;
	if ((uint64_t)cfg->waves * (uint64_t)cfg->wave_pages > (uint64_t)(cfg->pages / 2U))
		return -1;
	if ((uint64_t)cfg->headroom_pages +
	    (uint64_t)cfg->waves * (uint64_t)cfg->wave_pages > MAX_PRESSURE_PAGES)
		return -1;
	return 0;
}

int main(int argc, char **argv)
{
	struct bench_cfg cfg;
	int prc = parse_cli(argc, argv, &cfg);

	if (prc > 0)
		return 0;
	if (prc < 0) {
		print_usage(stderr);
		return 2;
	}
	signal(SIGPIPE, SIG_IGN);

	const char *mode_str = (cfg.mode == MODE_USERSPACE) ? "userspace" : "native";
	const char *dir_str = (cfg.dir == DIR_COLD1) ? "cold1" : "cold0";

	struct utsname uts;
	char kernel_rel[128] = "unknown";

	if (uname(&uts) == 0) {
		snprintf(kernel_rel, sizeof(kernel_rel), "%s", uts.release);
		sanitize_token(kernel_rel);
	}

	long cpus_onln = sysconf(_SC_NPROCESSORS_ONLN);
	uint32_t cpus_online = cpus_onln > 0 ? (uint32_t)cpus_onln : 0U;
	uint64_t mem_total_kb = 0, swap_total_kb = 0;

	read_meminfo_kb("MemTotal", &mem_total_kb);
	read_meminfo_kb("SwapTotal", &swap_total_kb);

	char lru_gen_str[32];
	long lru_gen_val = -1;

	read_lru_gen_str(lru_gen_str, &lru_gen_val);

	uint64_t exe_bytes = 0, exe_fnv64 = 0;

	hash_self_exe(&exe_bytes, &exe_fnv64);
	bool supervisor_cg_ok = pid_in_cg2(getpid(), "/");

	/* Ensure target cgroup directory exists and starts with unrestricted limits. */
	char cg_dir[512], p_max[512], p_swmax[512];
	int dn = snprintf(cg_dir, sizeof(cg_dir), "%s/%s", cfg.cgroup_root, cfg.cgroup_name);

	if (dn <= 0 || (size_t)dn >= sizeof(cg_dir) ||
	    build_cg_path(p_max, sizeof(p_max), &cfg, true, "memory.max") != 0 ||
	    build_cg_path(p_swmax, sizeof(p_swmax), &cfg, true, "memory.swap.max") != 0) {
		fprintf(stderr, "mglru-pair-bench: invalid cgroup path\n");
		return 2;
	}
	if (access(cg_dir, F_OK) != 0) {
		if (mkdir(cg_dir, 0755) != 0 && errno != EEXIST) {
			perror("mkdir cgroup");
			return 2;
		}
	}
	(void)control_noexit(p_max, "max");
	(void)control_noexit(p_swmax, "0");

	int c2p[2], p2c[2];
	int dpipe[2] = { -1, -1 };

	if (pipe2(c2p, O_CLOEXEC) != 0 || pipe2(p2c, O_CLOEXEC) != 0) {
		perror("pipe2");
		return 2;
	}
	if (cfg.mode == MODE_USERSPACE) {
		if (pipe2(dpipe, O_CLOEXEC | O_NONBLOCK) != 0) {
			perror("daemon pipe2");
			return 2;
		}
		/* Clear O_NONBLOCK on write end before daemon inherits it. */
		int wfl = fcntl(dpipe[1], F_GETFL);

		if (wfl < 0 || fcntl(dpipe[1], F_SETFL, wfl & ~O_NONBLOCK) != 0) {
			perror("fcntl daemon pipe write end");
			return 2;
		}
	}

	pid_t owner_pid = fork();

	if (owner_pid < 0) {
		perror("fork owner");
		return 2;
	}
	if (owner_pid == 0) {
		close(c2p[0]);
		close(p2c[1]);
		if (dpipe[0] >= 0)
			close(dpipe[0]);
		_exit(run_owner_child(&cfg, c2p[1], p2c[0], dpipe[1]));
	}
	close(c2p[1]);
	close(p2c[0]);
	if (dpipe[1] >= 0)
		close(dpipe[1]);

	struct daemon_tracker dt;

	dt_init(&dt, dpipe[0], &cfg);

	struct memcg_raw cg_before;
	struct memcg_timed cg_res;
	struct owner_report rep;
	bool got_report = false;
	bool limit_active = false;
	int sup_err = 0;
	uint64_t ready_deadline_ns = 0;

	memset(&cg_before, 0, sizeof(cg_before));
	memset(&cg_res, 0, sizeof(cg_res));
	snprintf(cg_res.cg_swap_max, sizeof(cg_res.cg_swap_max), "na");
	memset(&rep, 0, sizeof(rep));
	rep.daemon_rc = -1;

	for (;;) {
		unsigned char cmd = 0;
		int mr = wait_owner_msg(c2p[0], &dt, &cmd, 1, SUPERVISOR_TIMEOUT_MS);

		if (mr <= 0) {
			sup_err = 1;
			break;
		}

		if (cmd == 'S') {
			uint64_t cold0 = 0;

			if (wait_owner_msg(c2p[0], &dt, &cold0, sizeof(cold0),
					   SUPERVISOR_TIMEOUT_MS) != 1) {
				sup_err = 1;
				break;
			}
			dt.cold_origin_ns = cold0;
			ready_deadline_ns = cold0 +
					    (uint64_t)cfg.ready_timeout_ms * UINT64_C(1000000);
			dt_wait_until(&dt, false, false, ready_deadline_ns);
			unsigned char ack = 'G';

			if (write_full_noexit(p2c[1], &ack, 1) != 0) {
				sup_err = 1;
				break;
			}
		} else if (cmd == 'W') {
			uint64_t arm_deadline = now_ns() +
						(uint64_t)cfg.ready_timeout_ms *
						UINT64_C(1000000);

			dt_wait_until(&dt, true, false, arm_deadline);
			unsigned char ack = 'G';

			if (write_full_noexit(p2c[1], &ack, 1) != 0) {
				sup_err = 1;
				break;
			}
		} else if (cmd == 'B') {
			if (snapshot_memcg_raw(&cfg, &cg_before) != 0) {
				sup_err = 1;
				break;
			}
			cg_res.cur_before = cg_before.current;
			cg_res.limit = (uint64_t)page_round_up((size_t)cg_before.current) +
				       (uint64_t)cfg.headroom_pages * PAGE_BYTES;
			char lim_str[64];
			int ln = snprintf(lim_str, sizeof(lim_str), "%" PRIu64, cg_res.limit);

			if (ln <= 0 || (size_t)ln >= sizeof(lim_str)) {
				sup_err = 1;
				break;
			}
			(void)control_noexit(p_swmax, "0");
			if (read_first_token(p_swmax, cg_res.cg_swap_max,
					     sizeof(cg_res.cg_swap_max)) != 0) {
				snprintf(cg_res.cg_swap_max, sizeof(cg_res.cg_swap_max),
					 "missing");
			}
			if (control_noexit(p_max, lim_str) != 0) {
				sup_err = 1;
				break;
			}
			limit_active = true;
			dt.timed_active = true;

			unsigned char ack = 'G';

			if (write_full_noexit(p2c[1], &ack, 1) != 0) {
				sup_err = 1;
				break;
			}
		} else if (cmd == 'E') {
			struct memcg_raw cg_imm;

			dt.timed_active = false;
			if (dt.fd >= 0 && !dt.eof)
				dt_drain_available(&dt);
			if (snapshot_memcg_raw(&cfg, &cg_imm) != 0) {
				sup_err = 1;
				break;
			}
			cg_res.cur_after = cg_imm.current;
			cg_res.swap_after = cg_imm.swap_current;
			cg_res.max_events = delta_u64(cg_imm.ev_max, cg_before.ev_max);
			cg_res.high_events = delta_u64(cg_imm.ev_high, cg_before.ev_high);
			cg_res.oom = delta_u64(cg_imm.ev_oom, cg_before.ev_oom);
			cg_res.oom_kill = delta_u64(cg_imm.ev_oom_kill, cg_before.ev_oom_kill);
			cg_res.pgfault = delta_u64(cg_imm.pgfault, cg_before.pgfault);
			cg_res.pgmajfault = delta_u64(cg_imm.pgmajfault, cg_before.pgmajfault);
			cg_res.pgscan_imm = delta_u64(cg_imm.pgscan, cg_before.pgscan);
			cg_res.pgsteal_imm = delta_u64(cg_imm.pgsteal, cg_before.pgsteal);
			cg_res.pgscan_direct_imm = delta_u64(cg_imm.pgscan_direct,
							     cg_before.pgscan_direct);
			cg_res.pgsteal_direct_imm = delta_u64(cg_imm.pgsteal_direct,
							      cg_before.pgsteal_direct);
			cg_res.pgscan = cg_res.pgscan_imm;
			cg_res.pgsteal = cg_res.pgsteal_imm;
			cg_res.pgscan_direct = cg_res.pgscan_direct_imm;
			cg_res.pgsteal_direct = cg_res.pgsteal_direct_imm;
			cg_res.pgscan_kswapd = delta_u64(cg_imm.pgscan_kswapd,
							 cg_before.pgscan_kswapd);
			cg_res.pgsteal_kswapd = delta_u64(cg_imm.pgsteal_kswapd,
							  cg_before.pgsteal_kswapd);
			cg_res.ws_refault_file = delta_u64(cg_imm.ws_refault_file,
							   cg_before.ws_refault_file);
			cg_res.ws_refault_anon = delta_u64(cg_imm.ws_refault_anon,
							   cg_before.ws_refault_anon);
			cg_res.ws_activate_file = delta_u64(cg_imm.ws_activate_file,
							    cg_before.ws_activate_file);
			cg_res.ws_activate_anon = delta_u64(cg_imm.ws_activate_anon,
							    cg_before.ws_activate_anon);
			cg_res.pswpout = delta_u64(cg_imm.pswpout, cg_before.pswpout);
			cg_res.pswpin = delta_u64(cg_imm.pswpin, cg_before.pswpin);
			cg_res.imm_ok = true;

			(void)control_noexit(p_max, "max");

			unsigned char ack = 'G';

			if (write_full_noexit(p2c[1], &ack, 1) != 0) {
				sup_err = 1;
				break;
			}
		} else if (cmd == 'Q') {
			struct memcg_raw cg_settled;

			if (!cg_res.imm_ok) {
				sup_err = 1;
				break;
			}
			if (cfg.mode == MODE_USERSPACE && dt.fd >= 0) {
				uint64_t eof_deadline =
					now_ns() +
					(uint64_t)DAEMON_STOP_TIMEOUT_MS * UINT64_C(1000000);

				dt_wait_until(&dt, false, true, eof_deadline);
				close(dt.fd);
				dt.fd = -1;
			}

			cg_res.settle_wait_us = wait_settle_ms_monotonic(cfg.settle_ms);
			if (snapshot_memcg_raw(&cfg, &cg_settled) != 0) {
				sup_err = 1;
				break;
			}
			if (cg_settled.swap_current > cg_res.swap_after)
				cg_res.swap_after = cg_settled.swap_current;
			cg_res.max_events = delta_u64(cg_settled.ev_max, cg_before.ev_max);
			cg_res.high_events = delta_u64(cg_settled.ev_high, cg_before.ev_high);
			cg_res.oom = delta_u64(cg_settled.ev_oom, cg_before.ev_oom);
			cg_res.oom_kill = delta_u64(cg_settled.ev_oom_kill, cg_before.ev_oom_kill);
			cg_res.pgfault = delta_u64(cg_settled.pgfault, cg_before.pgfault);
			cg_res.pgmajfault = delta_u64(cg_settled.pgmajfault, cg_before.pgmajfault);
			cg_res.pgscan = delta_u64(cg_settled.pgscan, cg_before.pgscan);
			cg_res.pgsteal = delta_u64(cg_settled.pgsteal, cg_before.pgsteal);
			cg_res.pgscan_direct = delta_u64(cg_settled.pgscan_direct,
							 cg_before.pgscan_direct);
			cg_res.pgsteal_direct = delta_u64(cg_settled.pgsteal_direct,
							  cg_before.pgsteal_direct);
			cg_res.pgscan_kswapd = delta_u64(cg_settled.pgscan_kswapd,
							 cg_before.pgscan_kswapd);
			cg_res.pgsteal_kswapd = delta_u64(cg_settled.pgsteal_kswapd,
							  cg_before.pgsteal_kswapd);
			cg_res.ws_refault_file = delta_u64(cg_settled.ws_refault_file,
							   cg_before.ws_refault_file);
			cg_res.ws_refault_anon = delta_u64(cg_settled.ws_refault_anon,
							   cg_before.ws_refault_anon);
			cg_res.ws_activate_file = delta_u64(cg_settled.ws_activate_file,
							    cg_before.ws_activate_file);
			cg_res.ws_activate_anon = delta_u64(cg_settled.ws_activate_anon,
							    cg_before.ws_activate_anon);
			cg_res.pswpout = delta_u64(cg_settled.pswpout, cg_before.pswpout);
			cg_res.pswpin = delta_u64(cg_settled.pswpin, cg_before.pswpin);
			cg_res.ok = true;

			(void)control_noexit(p_swmax, "max");
			limit_active = false;

			unsigned char ack = 'G';

			if (write_full_noexit(p2c[1], &ack, 1) != 0) {
				sup_err = 1;
				break;
			}
		} else if (cmd == 'R') {
			if (wait_owner_msg(c2p[0], &dt, &rep, sizeof(rep),
					   SUPERVISOR_TIMEOUT_MS) != 1) {
				sup_err = 1;
				break;
			}
			got_report = true;
			break;
		} else {
			sup_err = 1;
			break;
		}
	}

	if (limit_active) {
		(void)control_noexit(p_max, "max");
		(void)control_noexit(p_swmax, "max");
	}
	if (cfg.mode == MODE_USERSPACE && dt.fd >= 0) {
		uint64_t eof_deadline = now_ns() +
					(uint64_t)DAEMON_STOP_TIMEOUT_MS * UINT64_C(1000000);

		dt_wait_until(&dt, false, true, eof_deadline);
		close(dt.fd);
		dt.fd = -1;
	}
	close(c2p[0]);
	close(p2c[1]);

	int owner_st = 0;
	struct rusage owner_wait_ru;

	if (!wait4_bounded(owner_pid, &owner_st, &owner_wait_ru, DAEMON_STOP_TIMEOUT_MS)) {
		(void)kill(owner_pid, SIGKILL);
		(void)waitpid(owner_pid, &owner_st, 0);
		return 2;
	}
	if (!WIFEXITED(owner_st) || WEXITSTATUS(owner_st) != 0 || sup_err || !got_report ||
	    !cg_res.ok) {
		int rc = (WIFEXITED(owner_st) && WEXITSTATUS(owner_st) != 0) ?
			 WEXITSTATUS(owner_st) : 2;
		return rc;
	}

	/* Compute comparability verdict and diagnostic flags. */
	const uint32_t half_pages = cfg.pages / 2U;
	const uint32_t target_reclaim_pages = cfg.waves * cfg.wave_pages;
	const uint32_t pressure_pages = cfg.headroom_pages + target_reclaim_pages;
	const uint32_t total_ops = cfg.waves * cfg.ops_per_wave;
	const uint64_t ws_evicted = (uint64_t)rep.file_evicted + (uint64_t)rep.anon_evicted;

	uint32_t zero_consumption = 0U;
	uint32_t pgsteal_lt_evicted = (cg_res.pgsteal < ws_evicted) ? 1U : 0U;
	uint32_t pgsteal_lt_confirmed = 0U;
	uint32_t fallback_indeterminate = 0U;
	int32_t native_fallback = 0;
	int64_t native_fallback_pages = 0;

	if (cfg.mode == MODE_USERSPACE) {
		zero_consumption = (dt.confirmed_pages == 0) ? 1U : 0U;
		pgsteal_lt_confirmed = (cg_res.pgsteal < dt.confirmed_pages) ? 1U : 0U;
		if (pgsteal_lt_evicted || pgsteal_lt_confirmed) {
			fallback_indeterminate = 1U;
			native_fallback = -1;
			native_fallback_pages = -1;
		} else if (cg_res.pgsteal > dt.confirmed_pages) {
			uint64_t fb_diff = cg_res.pgsteal - dt.confirmed_pages;

			native_fallback_pages = (fb_diff <= (uint64_t)INT64_MAX) ?
						(int64_t)fb_diff : INT64_MAX;
			native_fallback = 1;
		}
	}

	uint64_t min_expected_steal = (target_reclaim_pages >= 4U) ?
				      ((uint64_t)target_reclaim_pages * 3ULL) / 4ULL : 1ULL;
	if (min_expected_steal < cfg.wave_pages)
		min_expected_steal = cfg.wave_pages;
	if (min_expected_steal > target_reclaim_pages)
		min_expected_steal = target_reclaim_pages;

	uint32_t insufficient_pressure =
		(cg_res.max_events == 0 || cg_res.pgsteal < min_expected_steal) ? 1U : 0U;
	uint64_t shortfall_pages = (cg_res.pgsteal < (uint64_t)target_reclaim_pages) ?
				   ((uint64_t)target_reclaim_pages - cg_res.pgsteal) : 0ULL;

	uint32_t eof_clean = (cfg.mode == MODE_USERSPACE && dt.eof && dt.len == 0) ? 1U : 0U;
	uint32_t ready_valid_u32 = (cfg.mode == MODE_USERSPACE && dt.ready_valid) ? 1U : 0U;
	bool daemon_cg_both_ok = (rep.daemon_cg_ready_ok == 1U) &&
				 (rep.daemon_cg_term_ok == 1U) &&
				 (rep.daemon_cg_ok == 1U) &&
				 dt.ready_seen;
	bool daemon_ok = true;

	if (cfg.mode == MODE_USERSPACE) {
		daemon_ok = rep.daemon_rc == 0 && eof_clean == 1U && dt.ready_valid &&
			    dt.exit_seen && !strcmp(dt.exit_status, "ok") &&
			    !strcmp(dt.exit_reason, "signal") &&
			    dt.samples_err == 0 && dt.armed_err == 0 &&
			    dt.dones_err == 0 && dt.unsettled == 0 &&
			    dt.proto_err == 0 &&
			    dt.exit_samples == dt.samples_total &&
			    dt.exit_confirmed == dt.confirmed_pages;
	}

	char reasons[512] = "";

	if (cpus_online != EXPECTED_CPUS)
		append_reason(reasons, sizeof(reasons), "bad_cpus");
	if (mem_total_kb < MEM_768M_MIN_KB || mem_total_kb > MEM_768M_MAX_KB)
		append_reason(reasons, sizeof(reasons), "bad_mem_total");
	if (rep.disk_bytes != EXPECTED_DISK_BYTES)
		append_reason(reasons, sizeof(reasons), "bad_disk");
	if (swap_total_kb == 0)
		append_reason(reasons, sizeof(reasons), "no_system_swap");
	if (strcmp(cg_res.cg_swap_max, "0") != 0 || cg_res.swap_after > 0 || cg_res.pswpout > 0)
		append_reason(reasons, sizeof(reasons), "cg_swap_not_disabled");
	if (!supervisor_cg_ok)
		append_reason(reasons, sizeof(reasons), "bad_supervisor_cg");
	if (!rep.owner_cg_ok)
		append_reason(reasons, sizeof(reasons), "bad_owner_cg");

	if (cfg.mode == MODE_NATIVE) {
		if (strncmp(kernel_rel, "7.0.14", 6) != 0)
			append_reason(reasons, sizeof(reasons), "native_kernel_not_7_0_14");
		if (lru_gen_val != 0x0007L)
			append_reason(reasons, sizeof(reasons), "bad_lru_gen");
		if (rep.upager_fds_opened != 0U || rep.daemon_spawned != 0U)
			append_reason(reasons, sizeof(reasons), "native_opened_upager");
	} else {
		if (lru_gen_val != 0x0000L)
			append_reason(reasons, sizeof(reasons), "bad_lru_gen");
		if (!daemon_cg_both_ok || !rep.owner_ring_closed)
			append_reason(reasons, sizeof(reasons), "bad_daemon_isolation");
		if (dt.ready_armed == 0U)
			append_reason(reasons, sizeof(reasons), "not_ready");
		if (zero_consumption)
			append_reason(reasons, sizeof(reasons), "zero_consumption");
		if (!daemon_ok)
			append_reason(reasons, sizeof(reasons), "daemon_error");
	}

	if (rep.pre_timed_evicted > 0U)
		append_reason(reasons, sizeof(reasons), "pre_timed_eviction");
	if (pgsteal_lt_evicted)
		append_reason(reasons, sizeof(reasons), "pgsteal_lt_evicted");
	if (pgsteal_lt_confirmed)
		append_reason(reasons, sizeof(reasons), "pgsteal_lt_confirmed");
	if (fallback_indeterminate)
		append_reason(reasons, sizeof(reasons), "fallback_indeterminate");
	if (insufficient_pressure)
		append_reason(reasons, sizeof(reasons), "insufficient_pressure");
	if (cg_res.oom > 0 || cg_res.oom_kill > 0)
		append_reason(reasons, sizeof(reasons), "oom_seen");
	if (!rep.data_ok || !rep.pressure_ok || !rep.post_resident)
		append_reason(reasons, sizeof(reasons), "bad_readback");

	uint32_t comparable = (reasons[0] == '\0') ? 1U : 0U;

	if (reasons[0] == '\0')
		snprintf(reasons, sizeof(reasons), "none");

	double ops_per_sec = (double)rep.ops_completed * 1000000.0 /
			     (double)rep.timed_elapsed_us;
	double active_ops_per_sec = (double)rep.ops_completed * 1000000.0 /
				    (double)rep.active_work_us;

	const char *daemon_cg_str = (cfg.mode == MODE_NATIVE) ? "none" :
				    (daemon_cg_both_ok ? "root" : "bad");

	/* Single-shot structured report after timing, shutdown, and readback. */
	printf("MGLRU_PAIR_ENV mode=%s dir=%s kernel=%s cpus_online=%u"
	       " mem_total_kb=%" PRIu64 " swap_total_kb=%" PRIu64
	       " disk_bytes=%" PRIu64 " lru_gen=%s cg_swap_max=%s"
	       " supervisor_cg=%s owner_cg=%s daemon_cg=%s"
	       " upager_fds_opened=%u daemon_spawned=%u owner_ring_closed=%u"
	       " exe_bytes=%" PRIu64 " exe_fnv64=%" PRIu64 "\n",
	       mode_str, dir_str, kernel_rel, cpus_online,
	       mem_total_kb, swap_total_kb, rep.disk_bytes, lru_gen_str,
	       cg_res.cg_swap_max, supervisor_cg_ok ? "root" : "bad",
	       rep.owner_cg_ok ? cfg.cgroup_name : "bad", daemon_cg_str,
	       rep.upager_fds_opened, rep.daemon_spawned, rep.owner_ring_closed,
	       exe_bytes, exe_fnv64);

	printf("MGLRU_PAIR_CONFIG mode=%s dir=%s seed=%" PRIu64
	       " pages=%u half_pages=%u waves=%u wave_pages=%u"
	       " headroom_pages=%u pressure_pages=%u target_reclaim_pages=%u"
	       " ops_per_wave=%u total_ops=%u wave_interval_ms=%u"
	       " warmup_ticks=%u warmup_step_ms=%u ready_timeout_ms=%u"
	       " settle_ms=%u\n",
	       mode_str, dir_str, cfg.seed, cfg.pages, half_pages,
	       cfg.waves, cfg.wave_pages, cfg.headroom_pages, pressure_pages,
	       target_reclaim_pages, cfg.ops_per_wave, total_ops,
	       cfg.wave_interval_ms, cfg.warmup_ticks, cfg.warmup_step_ms,
	       cfg.ready_timeout_ms, cfg.settle_ms);

	printf("MGLRU_PAIR_COLDSTART mode=%s cold_start_us=%" PRIu64
	       " warmup_rereads=%u daemon_ready_us=%" PRIu64
	       " time_to_ready_us=%" PRIu64 " extra_ready_wait_us=%" PRIu64
	       " ready_armed=%u pre_timed_evicted=%u\n",
	       mode_str, rep.cold_start_us, rep.warmup_rereads,
	       dt.daemon_ready_us, dt.time_to_ready_us,
	       rep.extra_ready_wait_us, dt.ready_armed, rep.pre_timed_evicted);

	printf("MGLRU_PAIR_WORK mode=%s ops_completed=%" PRIu64
	       " probes_per_op=%u work_bytes=%" PRIu64 " pressure_faulted=%u"
	       " timed_elapsed_us=%" PRIu64 " paced_sleep_us=%" PRIu64
	       " active_work_us=%" PRIu64 " total_wall_us=%" PRIu64
	       " ops_per_sec=%.2f active_ops_per_sec=%.2f"
	       " lat_min_ns=%" PRIu64 " lat_median_ns=%" PRIu64
	       " lat_p95_ns=%" PRIu64 " lat_p99_ns=%" PRIu64
	       " lat_max_ns=%" PRIu64 " lat_mean_ns=%" PRIu64
	       " work_digest=%" PRIu64 "\n",
	       mode_str, rep.ops_completed, (unsigned)PROBES_PER_OP,
	       rep.work_bytes, rep.pressure_faulted, rep.timed_elapsed_us,
	       rep.paced_sleep_us, rep.active_work_us, rep.total_wall_us,
	       ops_per_sec, active_ops_per_sec, rep.lat_min_ns,
	       rep.lat_median_ns, rep.lat_p95_ns, rep.lat_p99_ns,
	       rep.lat_max_ns, rep.lat_mean_ns, rep.work_digest);

	printf("MGLRU_PAIR_RUSAGE mode=%s owner_user_us=%" PRIu64
	       " owner_sys_us=%" PRIu64 " owner_cpu_us=%" PRIu64
	       " owner_minflt=%" PRIu64 " owner_majflt=%" PRIu64
	       " owner_nvcsw=%" PRIu64 " owner_nivcsw=%" PRIu64
	       " owner_vmrss_kb=%" PRIu64 " owner_maxrss_kb=%" PRIu64
	       " daemon_user_us=%" PRIu64 " daemon_sys_us=%" PRIu64
	       " daemon_cpu_us=%" PRIu64 " daemon_minflt=%" PRIu64
	       " daemon_majflt=%" PRIu64 " daemon_vmrss_kb=%" PRIu64
	       " daemon_maxrss_kb=%" PRIu64 "\n",
	       mode_str, rep.owner_user_us, rep.owner_sys_us, rep.owner_cpu_us,
	       rep.owner_minflt, rep.owner_majflt, rep.owner_nvcsw,
	       rep.owner_nivcsw, rep.owner_vmrss_kb, rep.owner_maxrss_kb,
	       rep.daemon_user_us, rep.daemon_sys_us, rep.daemon_cpu_us,
	       rep.daemon_minflt, rep.daemon_majflt, rep.daemon_vmrss_kb,
	       rep.daemon_maxrss_kb);

	printf("MGLRU_PAIR_MEMCG mode=%s cur_before=%" PRIu64 " limit=%" PRIu64
	       " cur_after=%" PRIu64 " swap_after=%" PRIu64
	       " settle_wait_us=%" PRIu64
	       " max_events=%" PRIu64 " high_events=%" PRIu64
	       " oom=%" PRIu64 " oom_kill=%" PRIu64
	       " pgfault=%" PRIu64 " pgmajfault=%" PRIu64
	       " pgscan_imm=%" PRIu64 " pgsteal_imm=%" PRIu64
	       " pgscan_direct_imm=%" PRIu64 " pgsteal_direct_imm=%" PRIu64
	       " pgscan=%" PRIu64 " pgsteal=%" PRIu64
	       " pgscan_direct=%" PRIu64 " pgsteal_direct=%" PRIu64
	       " pgscan_kswapd=%" PRIu64 " pgsteal_kswapd=%" PRIu64
	       " workingset_refault_file=%" PRIu64
	       " workingset_refault_anon=%" PRIu64
	       " workingset_activate_file=%" PRIu64
	       " workingset_activate_anon=%" PRIu64
	       " pswpout=%" PRIu64 " pswpin=%" PRIu64 "\n",
	       mode_str, cg_res.cur_before, cg_res.limit, cg_res.cur_after,
	       cg_res.swap_after, cg_res.settle_wait_us,
	       cg_res.max_events, cg_res.high_events,
	       cg_res.oom, cg_res.oom_kill, cg_res.pgfault, cg_res.pgmajfault,
	       cg_res.pgscan_imm, cg_res.pgsteal_imm,
	       cg_res.pgscan_direct_imm, cg_res.pgsteal_direct_imm,
	       cg_res.pgscan, cg_res.pgsteal, cg_res.pgscan_direct,
	       cg_res.pgsteal_direct, cg_res.pgscan_kswapd,
	       cg_res.pgsteal_kswapd, cg_res.ws_refault_file,
	       cg_res.ws_refault_anon, cg_res.ws_activate_file,
	       cg_res.ws_activate_anon, cg_res.pswpout, cg_res.pswpin);

	printf("MGLRU_PAIR_RESIDENCY mode=%s anon_before=%u file_before=%u"
	       " anon_after=%u file_after=%u file_evicted=%u cold_evicted=%u"
	       " hot_evicted=%u anon_evicted=%u\n",
	       mode_str, rep.anon_before, rep.file_before, rep.anon_after,
	       rep.file_after, rep.file_evicted, rep.cold_evicted,
	       rep.hot_evicted, rep.anon_evicted);

	printf("MGLRU_PAIR_DAEMON mode=%s daemon_rc=%d eof_clean=%u ready_valid=%u"
	       " exit_status=%s exit_reason=%s samples_total=%" PRIu64
	       " samples_timed=%" PRIu64 " samples_err=%" PRIu64
	       " max_nr_gens=%u aged_total=%" PRIu64 " gaps=%" PRIu64
	       " picks_total=%" PRIu64 " cold_picks=%" PRIu64
	       " hot_picks=%" PRIu64 " armed_ok=%" PRIu64 " armed_err=%" PRIu64
	       " dones_total=%" PRIu64 " dones_charge=%" PRIu64
	       " dones_canceled=%" PRIu64 " dones_err=%" PRIu64
	       " isolated_pages=%" PRIu64 " pageout_pages=%" PRIu64
	       " reclaimed_pages=%" PRIu64 " recent_pages=%" PRIu64
	       " confirmed_pages=%" PRIu64 " rejected_pages=%" PRIu64
	       " cold_confirmed=%" PRIu64 " hot_confirmed=%" PRIu64
	       " resets=%" PRIu64 " resyncs=%" PRIu64
	       " empty_wakeups=%" PRIu64 " unsettled=%" PRIu64
	       " proto_err=%" PRIu64 "\n",
	       mode_str, (int)rep.daemon_rc, eof_clean, ready_valid_u32,
	       dt.exit_status, dt.exit_reason, dt.samples_total,
	       dt.samples_timed, dt.samples_err, dt.max_nr_gens, dt.aged_total,
	       dt.gaps, dt.picks_total, dt.cold_picks, dt.hot_picks,
	       dt.armed_ok, dt.armed_err, dt.dones_total, dt.dones_charge,
	       dt.dones_canceled, dt.dones_err, dt.isolated_pages,
	       dt.pageout_pages, dt.reclaimed_pages, dt.recent_pages,
	       dt.confirmed_pages, dt.rejected_pages, dt.cold_confirmed,
	       dt.hot_confirmed, dt.resets, dt.resyncs, dt.empty_wakeups,
	       dt.unsettled, dt.proto_err);

	printf("MGLRU_PAIR_READBACK mode=%s data_ok=%u pressure_ok=%u"
	       " post_anon_resident=%u post_file_resident=%u post_resident=%u"
	       " readback_minflt=%" PRIu64 " readback_majflt=%" PRIu64 "\n",
	       mode_str, rep.data_ok, rep.pressure_ok, rep.post_anon_resident,
	       rep.post_file_resident, rep.post_resident, rep.readback_minflt,
	       rep.readback_majflt);

	printf("MGLRU_PAIR_VERDICT mode=%s dir=%s zero_consumption=%u"
	       " fallback_indeterminate=%u native_fallback=%" PRId32
	       " native_fallback_pages=%" PRId64
	       " insufficient_pressure=%u shortfall_pages=%" PRIu64
	       " comparable=%u reasons=%s\n",
	       mode_str, dir_str, zero_consumption, fallback_indeterminate,
	       native_fallback, native_fallback_pages, insufficient_pressure,
	       shortfall_pages, comparable, reasons);
	fflush(stdout);

	if (!rep.data_ok || !rep.pressure_ok || cg_res.oom > 0 || cg_res.oom_kill > 0 ||
	    (cfg.mode == MODE_USERSPACE && !daemon_ok))
		return 1;
	if (cfg.require_comparable && comparable == 0U)
		return 3;
	return 0;
}
