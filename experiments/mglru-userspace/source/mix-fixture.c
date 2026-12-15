// SPDX-License-Identifier: GPL-2.0
/* Disposable KVM guest only. Run a single mode per fresh boot. */
#define _GNU_SOURCE
#include "policy-load.h"
#include <linux/upager_batch.h>
#include <sys/ioctl.h>

enum { COLD = 3072, COLD_LEN = COLD * PAGE, DROP = 128 * PAGE };

static unsigned prior_index(unsigned side, unsigned i)
{
	return 16*i + (3*i*i + 5*i + 7*side + 1) % 16;
}

static int target_node = -1, touch_side = -1;
static unsigned char *application_bits;
static int both_readers, ratio_test, adaptive, shift_heat, direct_burst, volume_test, auto_scan, auto_age, active_map, page_flags, anon_map;
struct live_reader {
	unsigned state;
	unsigned passes, cpu;
	uint64_t first, last;
};
static struct live_reader *readers;
static uint64_t stamp_ns(void);
static unsigned restart_pages;
static const char *restart_percent = "80";
static int roll_side = -1, roll_pair, proactive_lane, file_epoch_map, tune_start, inherit_heat, heat_pipe[2] = {-1,-1}, trim_initial, resume_pool, restart_pool, rebind_pool, survive, split_nodes, track_actions, rise_file, track_file, late_ref, tight_history, extend_history, second_wave, renewal, four_cpus, use_adaptive, normal_policy, choice_mode, cap_control, watch_pool, during, dense, pool_mode, revisit, keep_window, verify_restore, rearm, flush_epoch, renew, epoch_fd = -1, reset_refs, single_try, show_lane, meter_try, no_extra, miss_probe, delta_file, sample_file, sample_anon, trace_try, reserve_try, plain_writer, cool_anon, retain_anon, observe_anon, recent_anon, protect_anon, use_region, region_fds[2] = {-1, -1}, region_launch = -1;
static unsigned anon_pages = COLD;
static int refresh_bg, remap_reuse, history_run;
static unsigned prefix;
static unsigned trace_pages[] = {4096, 5120, 4096, 4096, 4096, 5120};

/* Fault resident swap entries back in without reading from the device.
 * The parent independently verifies both PTE counts and pswpin.
 */
static unsigned char remap_vec[PAGES];

static unsigned refresh_generation(unsigned *done)
{
	FILE *log = fopen("/quota.log", "r");
	char line[1024];
	unsigned prior = 0;

	*done = 0;
	check(log != NULL, "refresh log");
	while (fgets(line, sizeof(line), log)) {
		if (!strchr(line, '\n'))
			continue;
		prior += !strncmp(line, "QD_STAGED ", 10);
		*done += !strncmp(line, "QD_DONE ", 8);
	}
	check(!ferror(log) && !fclose(log), "read refresh log");
	return prior;
}

static unsigned long value(const char *path)
{
	FILE *fp = fopen(path, "r");
	unsigned long n;

	check(fp && fscanf(fp, "%lu", &n) == 1, path);
	fclose(fp);
	return n;
}

/* Fault writable stack pages in the worker before it joins the measured
 * group. A newly dirtied stack page can otherwise enter the anon FIFO.
 */
static __attribute__((noinline)) void prepare_stack(void)
{
	volatile unsigned char pages[8 * PAGE];

	for (size_t i = 0; i < sizeof(pages); i += PAGE)
		pages[i] = 0;
	pages[sizeof(pages) - 1] = 0;
}

static __attribute__((noinline)) void load_data(unsigned char *anon, unsigned char *file, int disk, int ready, int resume, unsigned offset, const char *procs)
{
	cpu_set_t cpus;
	unsigned char *scratch = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
				      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	CPU_ZERO(&cpus);
	CPU_SET(target_node < 0 ? 1 : target_node, &cpus);
	check(!sched_setaffinity(0, sizeof(cpus), &cpus), "pin");
	check(scratch != MAP_FAILED, "scratch");
	prepare_stack();
	if (remap_reuse)
		memset(remap_vec, 1, sizeof(remap_vec));
	*(volatile unsigned char *)scratch = 1;
	check(!resident(file, PAGES), "fresh data disk");
	if (use_region) {
		int fd = region_fds[offset / LEN];
		struct up_anon_region region = { .start = (uintptr_t)anon, .pages = PAGES };

		region.reserved = 1;
		check(ioctl(fd, UP_PRE_REGION_SET, &region) == -1 && errno == EINVAL, "region reserved");
		region.reserved = 0;
		region.start = (uintptr_t)file;
		check(ioctl(fd, UP_PRE_REGION_SET, &region) == -1 && errno == EINVAL, "region file");
		region.start = (uintptr_t)anon;
		check(!ioctl(fd, UP_PRE_REGION_SET, &region) &&
		      ioctl(fd, UP_PRE_REGION_SET, &region) == -1 && errno == EBUSY, "region bind");
		if (sample_file) {
			if (flush_epoch)
				check(ioctl(fd, UP_PRE_REGION_FLUSH) == -1 && errno == ESTALE, "missing mapping");
			check(ioctl(fd, UP_PRE_REGION_FILE_SET, &region) == -1 && errno == EINVAL,
			      "reject anonymous file region");
			region.start = (uintptr_t)file;
			check(!ioctl(fd, UP_PRE_REGION_FILE_SET, &region) &&
			      ioctl(fd, UP_PRE_REGION_FILE_SET, &region) == -1 && errno == EBUSY,
			      "file region bind");
			if (rearm) {
				struct up_region_epoch early;
				struct up_region_file_epoch early_map;
				int whole = file_epoch_map && offset / LEN != (unsigned)touch_side;

				if (whole)
					check(ioctl(fd, UP_PRE_REGION_ALLOW_FILE_MAP) == -1 &&
					      errno == EACCES, "file map requires epoch");
				check(ioctl(fd, UP_PRE_REGION_EPOCH, &early) == -1 && errno == EACCES &&
				      !ioctl(fd, UP_PRE_REGION_ALLOW_EPOCH), "allow range epoch");
				if (whole) {
					check(ioctl(fd, UP_PRE_REGION_FILE_EPOCH, &early_map) == -1 &&
					      errno == EACCES && !ioctl(fd, UP_PRE_REGION_ALLOW_FILE_MAP),
					      "owner file map");
				}
				/* Same fd and addresses, wrong block range. No data loaded yet. */
				check(mmap(file, LEN, PROT_READ, MAP_SHARED | MAP_FIXED, disk, offset ^ LEN) == file &&
				      ioctl(fd, UP_PRE_REGION_EPOCH, &early) == -1 && errno == EXDEV,
				      "replaced mapping offset");
				if (whole)
					check(ioctl(fd, UP_PRE_REGION_FILE_EPOCH, &early_map) == -1 &&
					      errno == EXDEV, "replaced file map");
				check(mmap(file, LEN, PROT_READ, MAP_SHARED | MAP_FIXED, disk, offset) == file &&
				      !madvise(file, LEN, MADV_RANDOM), "restore file interval");
			}
		}
		for (unsigned i = 0; i < 2; i++)
			if (region_fds[i] >= 0)
				close(region_fds[i]);
	}
	control(procs, "0");
	unsigned wave = 1;
reload:
	for (unsigned i = 0; i < anon_pages * PAGE; i++)
		anon[i] = tag(offset + i);
	for (unsigned i = 0; i < LEN; i++)
		check(file[i] == tag(offset + i), "initial data");
	if (history_run) {
		for (unsigned j = 0; j < (prefix ? prefix : 6); j++) {
			unsigned off = trace_pages[j] * PAGE;

			check(((volatile unsigned char *)file)[off] == tag(offset + off), "history byte");
			check(write(ready, &trace_pages[j], sizeof(unsigned)) == sizeof(unsigned), "history event");
		}
	}
	check(!madvise(anon, anon_pages * PAGE, MADV_COLD) && !madvise(file, LEN, MADV_COLD), "cold");
	if (anon_pages > COLD) {
		int mem = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);

		check(mem >= 0, "warm anon");
		for (unsigned pass = 0; pass < 3; pass++)
			for (unsigned i = COLD_LEN; i < LEN; i += PAGE)
				check(pread(mem, scratch, 1, (off_t)(uintptr_t)(anon + i)) == 1 &&
				      *scratch == tag(offset + i), "active anon");
		close(mem);
	}
	/* Keep more file pages active than inactive to avoid cache_trim_mode. */
	if (wave == 2) {
		/* Drain queued deactivations before heating the verified mapping. */
		check(!madvise(scratch, PAGE, MADV_COLD), "drain before warm");
		usleep(50000);
	}
	for (unsigned pass = 0; pass < 3; pass++)
		for (unsigned i = COLD_LEN; i < LEN; i += PAGE)
			check(pread(disk, scratch, 1, offset + i) == 1 && *scratch == tag(offset + i), "warm");
	check(!madvise(scratch, PAGE, MADV_COLD), "drain");
	signal_fd(ready);
	await_fd(resume);
	unsigned phases = both_readers || (touch_side >= 0 && offset == (unsigned)touch_side * LEN) ?
			  1 + shift_heat : 0;
	for (unsigned phase = 0; phase < phases; phase++) {
		unsigned hot = (!sample_file || delta_file || reset_refs) && ((shift_heat - phase) & 1) ? 1 - touch_side : touch_side;
		unsigned reads = adaptive && offset / LEN != hot ? 48 : COLD / 16;

		/* This isolated worker owns all affected mappings. */
		if (reset_refs && !renew)
			control("/proc/self/clear_refs", "1");
		for (unsigned i = 0; i < reads; i++) {
			unsigned index = i * 16;
			if (application_bits)
				index += (3*i*i + 5*i + 7*(offset / LEN) + 1 + (delta_file ? 4*phase : 0)) % 16;
			check(((volatile unsigned char *)file)[index * PAGE] == tag(offset + index * PAGE),
			      "application file read");
			if (application_bits) {
				unsigned page = index + offset / PAGE;

				application_bits[page / 8] |= 1U << (page % 8);
			}
		}
		if (cool_anon && !sample_anon && phase == 2) {
			/* Release only the first cohort's initially inactive pages. */
			for (unsigned j = 3 + 5 * (offset / LEN); j < COLD; j += 32)
				check(!madvise(anon + j * PAGE, PAGE, MADV_COLD), "release first cohort");
		}
		if (protect_anon) {
			unsigned first = (phase == 2 ? 11 : phase ? 19 : 3) + 5 * (offset / LEN);

			for (unsigned j = first; j < PAGES; j += 32) {
				unsigned page = offset / PAGE + j;

				check(((volatile unsigned char *)anon)[j * PAGE] == tag(page * PAGE),
				      "application anonymous read");
				if (!sample_anon)
					application_bits[2048 + page / 8] |= 1U << (page % 8);
			}
		}
		if (dense && phase == 2) {
			for (unsigned j = COLD+64; j < COLD+256; j++) {
				unsigned a = PAGES - 1 - (j - COLD);

				check(((volatile unsigned char *)anon)[a * PAGE] == tag(offset + a * PAGE),
				      "dense active anon");
				check(((volatile unsigned char *)file)[j * PAGE] == tag(offset + j * PAGE),
				      "dense active file");
			}
			if (offset / LEN == hot)
				for (unsigned j = 0; j < 192; j++) {
					unsigned page = offset / PAGE + j;

					check(((volatile unsigned char *)file)[j * PAGE] == tag(offset + j * PAGE),
					      "dense file read");
					application_bits[page / 8] |= 1U << (page % 8);
				}
		}
		if (pool_mode && phase == 2)
			for (unsigned j = 0; j < 192; j++)
				check(((volatile unsigned char *)anon)[j * PAGE] == tag(offset + j * PAGE),
				      "dense anonymous read");
		if (active_map) {
			for (unsigned j = COLD + 13; j < PAGES; j += 32) {
				unsigned page = offset / PAGE + j;

				check(((volatile unsigned char *)file)[j * PAGE] == tag(page * PAGE),
				      "active application read");
				application_bits[page / 8] |= 1U << (page % 8);
			}
		}
		signal_fd(ready);
		await_fd(resume);
	}
	if (during) {
		struct live_reader *r = &readers[offset / LEN];
		if (four_cpus) {
			CPU_ZERO(&cpus);
			CPU_SET(2 + offset / LEN, &cpus);
			check(sysconf(_SC_NPROCESSORS_ONLN) == 4 &&
			      !sched_setaffinity(0, sizeof(cpus), &cpus), "reader placement");
			r->cpu = sched_getcpu();
			check(r->cpu == 2 + offset / LEN, "reader cpu");
		}
		uint64_t until = stamp_ns() + UINT64_C(2000000000);

		if (tight_history)
			for (unsigned j = 1024; j < 1280; j++)
				check(((volatile unsigned char *)anon)[j * PAGE] == tag(offset + j * PAGE),
				      "additional anonymous reads");
		signal_fd(ready);
		for (;;) {
			unsigned state = __atomic_load_n(&r->state, __ATOMIC_ACQUIRE);
			uint64_t begin = stamp_ns();

			if (state == 2)
				break;
			check(begin < until, "live reader deadline");
			for (unsigned j = 0; j < 192; j++)
				check(((volatile unsigned char *)anon)[j * PAGE] == tag(offset + j * PAGE),
				      "live anonymous data");
			for (unsigned j = COLD+64; j < COLD+256; j++)
				check(((volatile unsigned char *)file)[j * PAGE] == tag(offset + j * PAGE),
				      "live file data");
			uint64_t end = stamp_ns();

			if (state == 1 && __atomic_load_n(&r->state, __ATOMIC_ACQUIRE) == 1) {
				if (!r->passes++)
					r->first = begin;
				r->last = end;
			}
		}
		if (four_cpus)
			check(sched_getcpu() == (int)r->cpu, "reader final cpu");
		signal_fd(ready);
		await_fd(resume);
	}
	if (late_ref) {
		int advice = offset / LEN == (unsigned)touch_side ? MADV_NORMAL : MADV_RANDOM;

		check(!madvise(file, LEN, advice), "late file recency");
		check(((volatile unsigned char *)file)[1024 * PAGE] == tag(offset + 1024 * PAGE),
		      "post-commit file read");
		signal_fd(ready);
		await_fd(resume);
		check(!madvise(file, LEN, MADV_RANDOM), "restore random readback");
	}
	if (prefix) {
		for (unsigned j = prefix; j < 6; j++) {
			unsigned off = trace_pages[j] * PAGE;

			check(((volatile unsigned char *)file)[off] == tag(offset + off), "live byte");
			check(write(ready, &trace_pages[j], sizeof(unsigned)) == sizeof(unsigned), "live event");
		}
		await_fd(resume);
	}
	if (remap_reuse) {
		check(!mincore(anon, LEN, remap_vec), "resident anon");
		for (unsigned i = 0; i < PAGES; i++)
			if ((remap_vec[i] & 1) && anon[i * PAGE] != tag(offset + i * PAGE))
				_exit(5);
		signal_fd(ready);
		await_fd(resume);
	}
	/* Repeat the penultimate reads before the full integrity pass. */
	if (revisit) {
		unsigned side = offset / LEN;
		unsigned count = side == (unsigned)touch_side ? 48 : COLD / 16;

		for (unsigned j = 19 + 5*side; j < PAGES; j += 32)
			check(((volatile unsigned char *)anon)[j * PAGE] == tag(offset + j * PAGE), "reuse anon");
		for (unsigned i = 0; i < count; i++) {
			unsigned j = prior_index(side, i);

			check(((volatile unsigned char *)file)[j * PAGE] == tag(offset + j * PAGE), "reuse file");
		}
		for (unsigned j = COLD + 13; j < PAGES; j += 32)
			check(((volatile unsigned char *)file)[j * PAGE] == tag(offset + j * PAGE), "reuse active");
		signal_fd(ready);
		await_fd(resume);
	}
	for (unsigned i = 0; i < anon_pages * PAGE; i++)
		if (anon[i] != tag(offset + i))
			_exit(3);
	if (verify_restore) {
		signal_fd(ready);
		await_fd(resume);
	}
	for (unsigned i = 0; i < LEN; i++)
		if (file[i] != tag(offset + i))
			_exit(4);
	if (verify_restore) {
		signal_fd(ready);
		await_fd(resume);
	}
	if (refresh_bg && wave == 1) {
		/* Validate the old data before resetting swap ownership. */
		check(!madvise(anon, LEN, MADV_DONTNEED), "discard verified anon");
		wave++;
		goto reload;
	}
	_exit(0);
}

static int nominate(int ctl, int cg, unsigned file_quota)
{
	struct up_batch_offer q;
	struct up_batch_reply r = {};
	unsigned long long file_slots = 0;
	unsigned seen[2] = {}, quota[2] = {32 - file_quota, file_quota};
	int fd = ioctl(ctl, UP_PRE_BIND_MIX, &cg);

	check(fd >= 0 && read(fd, &q, sizeof(q)) == sizeof(q), "mixed offer");
	check(q.seq && q.count == 64 && q.limit == 32, "shape");
	r.seq = q.seq;
	for (unsigned i = 0; i < q.count; i++) {
		unsigned file = !!(q.flags[i] & UP_BATCH_FILE);

		check(!(q.flags[i] & UP_BATCH_ACTIVE) &&
		      !(file && (q.flags[i] & UP_BATCH_DIRTY)), "candidate class");
		if (file)
			file_slots |= UINT64_C(1) << i;
		/* A permutation of 0..31 selects dispersed slots in either class. */
		if ((seen[file]++ * 13 + 7) % 32 < quota[file])
			r.mask[0] |= UINT64_C(1) << i;
	}
	check(seen[0] == 32 && seen[1] == 32, "class sizes");
	struct up_pre_mix result;
	struct up_batch_reply bad = r;

	check(file_slots == UINT64_C(0xffffffff00000000), "slot order");
	check(ioctl(fd, UP_PRE_MIX_RETIRE, &result) < 0 && errno == EINVAL, "premature retire");
	bad.seq++;
	check(write(fd, &bad, sizeof(bad)) < 0 && errno == ESTALE, "old sequence");
	bad = r;
	bad.mask[0] &= bad.mask[0] - 1;
	check(write(fd, &bad, sizeof(bad)) < 0 && errno == EINVAL, "undersized");
	bad.mask[0] = file_slots;
	check(write(fd, &bad, sizeof(bad)) < 0 && errno == EINVAL, "one class");
	bad.mask[0] = ~file_slots;
	check(write(fd, &bad, sizeof(bad)) < 0 && errno == EINVAL, "other class");
	check(write(fd, &r, sizeof(r)) == sizeof(r), "mixed commit");
	check(write(fd, &r, sizeof(r)) < 0 && errno == ESTALE, "duplicate");
	check(ioctl(fd, UP_PRE_NEXT) < 0 && errno == EOPNOTSUPP, "mixed successor");
	printf("MIX_OFFER seq=%llu anon=%u file=%u file_slots=%016llx mask=%016llx\n",
	       q.seq, quota[0], quota[1], file_slots, r.mask[0]);
	return fd;
}

struct state {
	unsigned long aa, ia, af, fi, bytes, swap, cache, out, in;
	unsigned long scan, steal, scan_a, scan_f, steal_a, steal_f, bg, refill, deact;
	unsigned present, swapped, disk;
};

static struct state mapping_state(int pm, unsigned char *anon, unsigned char *file)
{
	struct state s = {};
	uint64_t entries[PAGES];
	size_t length = anon_pages * sizeof(*entries);
	off_t off = (off_t)((uintptr_t)anon / PAGE) * 8;

	check(pread(pm, entries, length, off) == (ssize_t)length, "pagemap");
	for (unsigned i = 0; i < anon_pages; i++) {
		s.present += entries[i] >> 63;
		s.swapped += (entries[i] >> 62) & 1;
	}
	s.disk = resident(file, PAGES);
	return s;
}

static struct state report_state(const char *phase, struct state s)
{
	s.bytes = value(CG "memory.current");
	s.swap = value(CG "memory.swap.current");
	s.aa = counter(CG "memory.stat", "active_anon");
	s.ia = counter(CG "memory.stat", "inactive_anon");
	s.af = counter(CG "memory.stat", "active_file");
	s.fi = counter(CG "memory.stat", "inactive_file");
	s.cache = counter(CG "memory.stat", "swapcached");
	s.out = counter(CG "memory.stat", "pswpout");
	s.in = counter(CG "memory.stat", "pswpin");
	s.scan = counter(CG "memory.stat", "pgscan_direct");
	s.steal = counter(CG "memory.stat", "pgsteal_direct");
	s.refill = counter(CG "memory.stat", "pgrefill");
	s.deact = counter(CG "memory.stat", "pgdeactivate");
	s.scan_a = counter("/proc/vmstat", "pgscan_anon");
	s.scan_f = counter("/proc/vmstat", "pgscan_file");
	s.steal_a = counter("/proc/vmstat", "pgsteal_anon");
	s.steal_f = counter("/proc/vmstat", "pgsteal_file");
	s.bg = counter("/proc/vmstat", "pgscan_kswapd");
	printf("MIX_STATE phase=%s active_anon=%lu inactive_anon=%lu active_file=%lu inactive_file=%lu "
	       "bytes=%lu swap=%lu cached=%lu out=%lu in=%lu present=%u swapped=%u resident=%u\n",
	       phase, s.aa, s.ia, s.af, s.fi, s.bytes, s.swap, s.cache, s.out, s.in,
	       s.present, s.swapped, s.disk);
	printf("MIX_VM phase=%s scan=%lu steal=%lu scan_anon=%lu scan_file=%lu steal_anon=%lu "
	       "steal_file=%lu bg=%lu refill=%lu deact=%lu\n", phase, s.scan, s.steal,
	       s.scan_a, s.scan_f, s.steal_a, s.steal_f, s.bg, s.refill, s.deact);
	return s;
}

static struct state snapshot(const char *phase, int pm, unsigned char *anon, unsigned char *file)
{
	return report_state(phase, mapping_state(pm, anon, file));
}

static void report(const char *name, const struct up_pre_stats *s)
{
	printf("MIX_CLASS name=%s selected=%u taken=%u queued=%u dropped=%u isolated=%u "
	       "reclaimed=%u direct=%u kswapd=%u fallback=%llu\n", name, s->selected,
	       s->taken, s->queued, s->dropped, s->isolated, s->reclaimed, s->direct,
	       s->kswapd, s->fallback);
}

static int valid(const struct up_pre_stats *s, unsigned selected)
{
	return s->selected == selected && s->taken <= selected &&
	       s->queued == selected - s->taken && !s->dropped && s->taken == s->direct &&
	       !s->kswapd && s->reclaimed <= s->isolated && s->isolated <= s->taken;
}

static void wait_idle(void)
{
	unsigned idle = 0;

	for (unsigned i = 0; i < 200; i++) {
		FILE *f = fopen("/sys/block/vda/inflight", "r");
		unsigned reads, writes;

		check(f && fscanf(f, "%u %u", &reads, &writes) == 2, "inflight");
		fclose(f);
		idle = reads || writes ? 0 : idle + 1;
		if (idle == 3)
			return;
		usleep(10000);
	}
	check(0, "swap busy");
}

#include "quota-test.h"
#include "quota-guest.h"

static void collect_history(int ready, unsigned begin, unsigned end)
{
	size_t used = strlen(quota_history);

	for (unsigned j = begin; j < end; j++) {
		unsigned id;

		check(read(ready, &id, sizeof(id)) == sizeof(id) && id == trace_pages[j], "history");
		int n = snprintf(quota_history + used, sizeof(quota_history) - used,
				 "%s%u", j ? "," : "", id);

		check(n > 0 && (size_t)n < sizeof(quota_history) - used, "history length");
		used += n;
	}
}

/* An idle first ticket, then reject the update before publishing another.
 * Keep the empty writer open through waitpid so EOF cannot mask a wait.
 */
static void history_guards(const char *policy)
{
	for (unsigned i = 0; i < 3; i++) {
		int status;
		char line[1024];

		check(!pipe2(feed, O_NONBLOCK | O_CLOEXEC), "guard feed");
		pid_t pid = launch_quota(policy, 1, target_node, "/quota.log");

		close(feed[0]);
		check(wait_staged(1) == 1, "guard first ticket");
		if (i == 1)
			close(feed[1]);
		if (i == 2)
			check(write(feed[1], "4096,", 5) == 5, "truncated update");
		pid_t done = 0;

		for (unsigned poll = 0; poll < 500 && !done; poll++) {
			done = waitpid(pid, &status, WNOHANG);
			if (!done)
				usleep(10000);
		}
		check(done == pid && WIFEXITED(status) && WEXITSTATUS(status) == 1, "history refusal");
		if (i != 1)
			close(feed[1]);
		feed[0] = feed[1] = -1;
		FILE *log = fopen("/quota.log", "r");

		check(log != NULL, "history guard log");
		while (fgets(line, sizeof(line), log))
			fputs(line, stdout);
		check(!ferror(log) && !fclose(log) && !unlink("/quota.log"), "history guard cleanup");
		printf("MIX_REJECT case=%u exit=%d\n", i, WEXITSTATUS(status));
	}
}

static pid_t start_live(const char *policy, int ready, int resume)
{
	pid_t daemon;
	char line[256];

	check(!pipe2(feed, O_NONBLOCK | O_CLOEXEC), "history pipe");
	daemon = launch_quota(policy, 1, target_node, "/quota.log");
	close(feed[0]);
	check(wait_staged(1) == 1, "live first ticket");
	size_t start = strlen(quota_history) + 1;

	signal_fd(resume);
	collect_history(ready, prefix, 6);
	int n = snprintf(line, sizeof(line), "%s\n", quota_history + start);

	check(n > 0 && (size_t)n < sizeof(line) && write(feed[1], line, n) == n, "publish events");
	close(feed[1]);
	feed[0] = feed[1] = -1;
	check(wait_staged(2) == 2, "live second ticket");
	return daemon;
}

#include "quota-zone.h"
#include "quota-node.h"
#include "quota-proactive.h"
#include "quota-pair.h"
#include "quota-peer-guard.h"
#include "quota-dual.h"
#include "quota-scope.h"
#include "quota-deep-guard.h"

/* The timer can retire idle tickets during setup. Use a single log snapshot
 * to identify the current live generation immediately before the trigger.
 */
static unsigned cycle_ready(void)
{
	for (unsigned i = 0; i < 500; i++) {
		unsigned done, staged = refresh_generation(&done);

		check(done <= staged && staged - done <= 1, "cycle generation");
		if (done >= 2 && staged == done + 1)
			return staged;
		usleep(10000);
	}
	check(0, "cycle ticket");
	return 0;
}

static void check_cycle(struct state a, struct state b, const struct quota_zone_point *start)
{
	struct quota_zone_point end;

	quota_zone_sample(&end);
	check(!memcmp(start->vm, end.vm, sizeof(end.vm)) &&
	      !memcmp(start->cg, end.cg, sizeof(end.cg)) &&
	      a.scan == b.scan && a.steal == b.steal && a.bg == b.bg &&
	      a.scan_a == b.scan_a && a.scan_f == b.scan_f &&
	      a.steal_a == b.steal_a && a.steal_f == b.steal_f &&
	      a.refill == b.refill && a.deact == b.deact, "inter-wave reclaim");
	check(a.aa == b.aa && a.ia == b.ia && a.af == b.af && a.fi == b.fi &&
	      a.present == b.present && a.swapped == b.swapped && a.disk == b.disk &&
	      a.swap == b.swap && a.cache == b.cache && a.out == b.out && a.in == b.in,
	      "cycle state changed");
}

static void file_presence(unsigned char *file, unsigned point)
{
	unsigned char vec[PAGES];

	check(!mincore(file, LEN, vec), "file presence");
	for (unsigned i = 0; i < PAGES; i += 512) {
		printf("MIX_RESIDENT point=%u base=%u bits=", point, i);
		for (unsigned j = 0; j < 512; j++)
			putchar('0' + (vec[i + j] & 1));
		putchar('\n');
	}
}

#include "quota-refault.h"

int main(int argc, char **argv)
{
	int ready[2], resume[2];
	int disk = open("/dev/vdb", O_RDONLY | O_CLOEXEC);
	if (argc == 2 && (!strcmp(argv[1], "qd-proactive-replace0") || !strcmp(argv[1], "qd-proactive-replace1")))
		return scope_wave(disk, argv[1][strlen(argv[1]) - 1] - '0', SCOPE_REPLACE);
	roll_pair = argc == 2 && (!strcmp(argv[1], "qd-proactive-rollpair0") ||
				  !strcmp(argv[1], "qd-proactive-rollpair1"));
	proactive_lane = roll_pair;
	if (roll_pair)
		roll_side = argv[1][strlen(argv[1])-1] - '0';
	if (roll_pair || (argc == 2 && (!strcmp(argv[1], "qd-proactive-rolling0") || !strcmp(argv[1], "qd-proactive-rolling1"))))
		return scope_wave(disk, argv[1][strlen(argv[1]) - 1] - '0', SCOPE_ROLLING);
	if (argc == 2 && (!strcmp(argv[1], "qd-proactive-rebind0") || !strcmp(argv[1], "qd-proactive-rebind1")))
		return scope_wave(disk, argv[1][strlen(argv[1]) - 1] - '0', SCOPE_REBIND);
	if (argc == 2 && (!strcmp(argv[1], "qd-proactive-recreate0") || !strcmp(argv[1], "qd-proactive-recreate1")))
		return scope_wave(disk, argv[1][strlen(argv[1]) - 1] - '0', SCOPE_RECREATE);
	if (argc == 2 && (!strcmp(argv[1], "qd-proactive-survive0") || !strcmp(argv[1], "qd-proactive-survive1")))
		return scope_wave(disk, argv[1][strlen(argv[1]) - 1] - '0', SCOPE_SURVIVE);
	if (argc == 2 && (!strcmp(argv[1], "qd-proactive-offline0") || !strcmp(argv[1], "qd-proactive-offline1")))
		return scope_wave(disk, argv[1][strlen(argv[1]) - 1] - '0', SCOPE_OFFLINE);
	if (argc == 2 && (!strcmp(argv[1], "qd-direct-mid0") || !strcmp(argv[1], "qd-direct-mid1")))
		allocation_pages = 512;
	volume_test = argc == 2 && (!strcmp(argv[1], "qd-direct-volume0") || !strcmp(argv[1], "qd-direct-volume1"));
	retain_anon = argc == 2 && (!strcmp(argv[1], "qd-direct-retain0") ||
				    !strcmp(argv[1], "qd-direct-retain1"));
	no_extra = argc == 2 && (!strcmp(argv[1], "qd-direct-noextra0") ||
				 !strcmp(argv[1], "qd-direct-noextra1"));
	miss_probe = no_extra || (argc == 2 && (!strcmp(argv[1], "qd-direct-miss0") ||
				   !strcmp(argv[1], "qd-direct-miss1")));
	flush_epoch = argc == 2 && (!strcmp(argv[1], "qd-direct-flush0") ||
				    !strcmp(argv[1], "qd-direct-flush1"));
	rebind_pool = argc == 2 && (!strcmp(argv[1], "qd-direct-rebind0") ||
				    !strcmp(argv[1], "qd-direct-rebind1"));
	/* Fixed before boot from a separate calibration or the 80% control. */
	static const struct {
		const char *left, *right;
		unsigned pages;
		const char *percent;
	} goals[] = {
		{ "qd-direct-mapctl0", "qd-direct-mapctl1", 384, "80" },
		{ "qd-direct-filemap0", "qd-direct-filemap1", 384, "80" },
		{ "qd-direct-fitlow0", "qd-direct-fitlow1", 192, "56" },
		{ "qd-direct-fithigh0", "qd-direct-fithigh1", 384, "56" },
		{ "qd-direct-fixedlow0", "qd-direct-fixedlow1", 192, "80" },
		{ "qd-direct-fixedhigh0", "qd-direct-fixedhigh1", 384, "80" },
		{ "qd-direct-fitmid0", "qd-direct-fitmid1", 256, "76" },
	};
	for (unsigned i = 0; argc == 2 && i < sizeof(goals)/sizeof(goals[0]); i++)
		if (!strcmp(argv[1], goals[i].left) || !strcmp(argv[1], goals[i].right)) {
			restart_pages = goals[i].pages;
			restart_percent = goals[i].percent;
		}
	file_epoch_map = argc == 2 && (!strcmp(argv[1], "qd-direct-filemap0") ||
				       !strcmp(argv[1], "qd-direct-filemap1"));
	tune_start = restart_pages || (argc == 2 && (!strcmp(argv[1], "qd-direct-tune0") ||
				    !strcmp(argv[1], "qd-direct-tune1")));
	inherit_heat = tune_start || (argc == 2 && (!strcmp(argv[1], "qd-direct-inherit0") ||
				      !strcmp(argv[1], "qd-direct-inherit1")));
	trim_initial = inherit_heat || (argc == 2 && (!strcmp(argv[1], "qd-direct-initial0") ||
				      !strcmp(argv[1], "qd-direct-initial1")));
	resume_pool = trim_initial || (argc == 2 && (!strcmp(argv[1], "qd-direct-resume0") ||
				     !strcmp(argv[1], "qd-direct-resume1")));
	restart_pool = resume_pool || (argc == 2 && (!strcmp(argv[1], "qd-direct-restart0") ||
				     !strcmp(argv[1], "qd-direct-restart1")));
	survive = restart_pool || rebind_pool || (argc == 2 && (!strcmp(argv[1], "qd-direct-survive0") ||
				!strcmp(argv[1], "qd-direct-survive1")));
	split_nodes = survive || (argc == 2 && (!strcmp(argv[1], "qd-direct-nodes0") ||
				    !strcmp(argv[1], "qd-direct-nodes1")));
	rise_file = split_nodes || (argc == 2 && (!strcmp(argv[1], "qd-direct-override0") ||
				  !strcmp(argv[1], "qd-direct-override1")));
	track_actions = rise_file || (argc == 2 && (!strcmp(argv[1], "qd-direct-native0") ||
						    !strcmp(argv[1], "qd-direct-native1")));
	rise_file |= argc == 2 && (!strcmp(argv[1], "qd-direct-rise0") ||
				   !strcmp(argv[1], "qd-direct-rise1"));
	track_file = track_actions || rise_file || (argc == 2 && (!strcmp(argv[1], "qd-direct-stay0") ||
				       !strcmp(argv[1], "qd-direct-stay1")));
	late_ref = track_file || (argc == 2 && (!strcmp(argv[1], "qd-direct-ref0") ||
				 !strcmp(argv[1], "qd-direct-ref1")));
	tight_history = late_ref || (argc == 2 && (!strcmp(argv[1], "qd-direct-tight0") ||
				      !strcmp(argv[1], "qd-direct-tight1")));
	extend_history = tight_history || (argc == 2 && (!strcmp(argv[1], "qd-direct-extend0") ||
				       !strcmp(argv[1], "qd-direct-extend1")));
	second_wave = extend_history || (argc == 2 && (!strcmp(argv[1], "qd-direct-second0") ||
				   !strcmp(argv[1], "qd-direct-second1")));
	renewal = second_wave || (argc == 2 && (!strcmp(argv[1], "qd-direct-renewal0") ||
			       !strcmp(argv[1], "qd-direct-renewal1")));
	use_adaptive = argc == 2 && (!strcmp(argv[1], "qd-direct-spread0") ||
				    !strcmp(argv[1], "qd-direct-spread1"));
	four_cpus = renewal || use_adaptive || (argc == 2 && (!strcmp(argv[1], "qd-direct-four0") ||
						!strcmp(argv[1], "qd-direct-four1")));
	normal_policy = four_cpus || (argc == 2 && (!strcmp(argv[1], "qd-direct-normal0") ||
				       !strcmp(argv[1], "qd-direct-normal1")));
	choice_mode = (normal_policy && !use_adaptive) || (argc == 2 && (!strcmp(argv[1], "qd-direct-choice0") ||
				     !strcmp(argv[1], "qd-direct-choice1")));
	cap_control = argc == 2 && (!strcmp(argv[1], "qd-direct-cap0") ||
				     !strcmp(argv[1], "qd-direct-cap1"));
	watch_pool = use_adaptive || choice_mode || cap_control || (argc == 2 && (!strcmp(argv[1], "qd-direct-watch0") ||
				    !strcmp(argv[1], "qd-direct-watch1")));
	during = watch_pool || (argc == 2 && (!strcmp(argv[1], "qd-direct-during0") ||
				 !strcmp(argv[1], "qd-direct-during1")));
	dense = during || (argc == 2 && (!strcmp(argv[1], "qd-direct-dense0") ||
				!strcmp(argv[1], "qd-direct-dense1")));
	pool_mode = dense || (argc == 2 && (!strcmp(argv[1], "qd-direct-pool0") ||
				  !strcmp(argv[1], "qd-direct-pool1")));
	int return_window = pool_mode || (argc == 2 && (!strcmp(argv[1], "qd-direct-return0") ||
					  !strcmp(argv[1], "qd-direct-return1")));
	revisit = return_window || (argc == 2 && (!strcmp(argv[1], "qd-direct-revisit0") ||
						 !strcmp(argv[1], "qd-direct-revisit1")));
	keep_window = return_window || (argc == 2 && (!strcmp(argv[1], "qd-direct-window0") ||
				    !strcmp(argv[1], "qd-direct-window1")));
	verify_restore = revisit || keep_window || (argc == 2 && (!strcmp(argv[1], "qd-direct-readback0") ||
				       !strcmp(argv[1], "qd-direct-readback1")));
	rearm = verify_restore || (argc == 2 && (!strcmp(argv[1], "qd-direct-rearm0") ||
			      !strcmp(argv[1], "qd-direct-rearm1")));
	renew = rearm || flush_epoch || (argc == 2 && (!strcmp(argv[1], "qd-direct-renew0") ||
			      !strcmp(argv[1], "qd-direct-renew1")));
	reset_refs = renew || (argc == 2 && (!strcmp(argv[1], "qd-direct-epoch0") ||
				   !strcmp(argv[1], "qd-direct-epoch1")));
	single_try = reset_refs || (argc == 2 && (!strcmp(argv[1], "qd-direct-single0") ||
				   !strcmp(argv[1], "qd-direct-single1")));
	show_lane = single_try || (argc == 2 && (!strcmp(argv[1], "qd-direct-lanes0") ||
				  !strcmp(argv[1], "qd-direct-lanes1")));
	meter_try = show_lane || (argc == 2 && (!strcmp(argv[1], "qd-direct-meter0") ||
				  !strcmp(argv[1], "qd-direct-meter1")));
	delta_file = (meter_try && !reset_refs) || miss_probe || (argc == 2 && (!strcmp(argv[1], "qd-direct-delta0") ||
				   !strcmp(argv[1], "qd-direct-delta1")));
	sample_file = reset_refs || delta_file || (argc == 2 && (!strcmp(argv[1], "qd-direct-allpte0") ||
				    !strcmp(argv[1], "qd-direct-allpte1")));
	sample_anon = sample_file || (argc == 2 && (!strcmp(argv[1], "qd-direct-sample0") ||
				    !strcmp(argv[1], "qd-direct-sample1")));
	trace_try = sample_anon || (argc == 2 && (!strcmp(argv[1], "qd-direct-tries0") ||
				  !strcmp(argv[1], "qd-direct-tries1")));
	reserve_try = trace_try || (argc == 2 && (!strcmp(argv[1], "qd-direct-reserve0") ||
				    !strcmp(argv[1], "qd-direct-reserve1")));
	plain_writer = reserve_try || (argc == 2 && (!strcmp(argv[1], "qd-direct-plain0") ||
				     !strcmp(argv[1], "qd-direct-plain1")));
	cool_anon = plain_writer || (argc == 2 && (!strcmp(argv[1], "qd-direct-cool0") ||
				  !strcmp(argv[1], "qd-direct-cool1")));
	int cycle = cool_anon || retain_anon || (argc == 2 && (!strcmp(argv[1], "qd-direct-cycle0") ||
				  !strcmp(argv[1], "qd-direct-cycle1")));
	recent_anon = cycle || (argc == 2 && (!strcmp(argv[1], "qd-direct-history0") ||
				    !strcmp(argv[1], "qd-direct-history1")));
	observe_anon = argc == 2 && (!strcmp(argv[1], "qd-direct-observe0") ||
				     !strcmp(argv[1], "qd-direct-observe1"));
	protect_anon = observe_anon || recent_anon || (argc == 2 && (!strcmp(argv[1], "qd-direct-protect0") ||
				     !strcmp(argv[1], "qd-direct-protect1")));
	use_region = protect_anon || (argc == 2 && (!strcmp(argv[1], "qd-direct-region0") ||
				   !strcmp(argv[1], "qd-direct-region1")));
	anon_map = use_region || (argc == 2 && (!strcmp(argv[1], "qd-direct-anonmap0") ||
				 !strcmp(argv[1], "qd-direct-anonmap1")));
	page_flags = anon_map || (argc == 2 && (!strcmp(argv[1], "qd-direct-flags0") ||
				   !strcmp(argv[1], "qd-direct-flags1")));
	active_map = page_flags || (argc == 2 && (!strcmp(argv[1], "qd-direct-mapped0") ||
				   !strcmp(argv[1], "qd-direct-mapped1")));
	auto_age = active_map || (argc == 2 && (!strcmp(argv[1], "qd-direct-autoage0") ||
				 !strcmp(argv[1], "qd-direct-autoage1")));
	auto_scan = auto_age || (argc == 2 && (!strcmp(argv[1], "qd-direct-autoscan0") ||
				  !strcmp(argv[1], "qd-direct-autoscan1")));
	direct_burst = auto_scan || (argc == 2 && (!strcmp(argv[1], "qd-direct-burst0") ||
						   !strcmp(argv[1], "qd-direct-burst1")));
	shift_heat = direct_burst || (argc == 2 && (!strcmp(argv[1], "qd-direct-shift0") ||
					     !strcmp(argv[1], "qd-direct-shift1")));
	if (cycle)
		shift_heat = 2;
	adaptive = shift_heat || (argc == 2 && (!strcmp(argv[1], "qd-direct-adaptive0") ||
				 !strcmp(argv[1], "qd-direct-adaptive1")));
	ratio_test = volume_test || adaptive || (argc == 2 && (!strcmp(argv[1], "qd-direct-ratio0") ||
					       !strcmp(argv[1], "qd-direct-ratio1")));
	fixed_limit = ratio_test || (argc == 2 && (!strcmp(argv[1], "qd-direct-fixed0") ||
						   !strcmp(argv[1], "qd-direct-fixed1")));
	int direct_retry = fixed_limit || (argc == 2 && (!strcmp(argv[1], "qd-direct-retry0") ||
						       !strcmp(argv[1], "qd-direct-retry1")));
	int long_direct = argc == 2 && (!strcmp(argv[1], "qd-direct-long0") || !strcmp(argv[1], "qd-direct-long1"));
	if (direct_retry || long_direct || (argc == 2 && (!strcmp(argv[1], "qd-direct-load0") || !strcmp(argv[1], "qd-direct-load1"))))
		allocation_pages = 896;
	int allocations = argc == 2 && (allocation_pages != 352 || !strcmp(argv[1], "qd-direct-charge0") || !strcmp(argv[1], "qd-direct-charge1"));
	both_readers = argc == 2 && (allocations || !strcmp(argv[1], "qd-direct-both0") || !strcmp(argv[1], "qd-direct-both1"));
	if (argc == 2 && (both_readers || !strcmp(argv[1], "qd-direct-bitmap0") || !strcmp(argv[1], "qd-direct-bitmap1"))) {
		touch_side = argv[1][strlen(argv[1]) - 1] - '0';
		if (during) {
			readers = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
			check(readers != MAP_FAILED, "reader state");
			memset(readers, 0, PAGE);
		}
		application_bits = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
		check(application_bits != MAP_FAILED, "shared exclusions");
		memset(application_bits, 0, PAGE);
		return scope_wave(disk, touch_side, direct_retry ? SCOPE_DIRECT_RETRY :
				  long_direct ? SCOPE_DIRECT_LONG :
				  allocations ? SCOPE_DIRECT_CHARGE : SCOPE_DIRECT_BITMAP);
	}
	if (argc == 2 && (!strcmp(argv[1], "qd-direct-stride0") || !strcmp(argv[1], "qd-direct-stride1"))) {
		touch_side = argv[1][strlen(argv[1]) - 1] - '0';
		return scope_wave(disk, touch_side, SCOPE_DIRECT_STRIDE);
	}
	if (argc == 2 && (!strcmp(argv[1], "qd-direct-touch0") || !strcmp(argv[1], "qd-direct-touch1"))) {
		touch_side = argv[1][strlen(argv[1]) - 1] - '0';
		return scope_wave(disk, touch_side, SCOPE_DIRECT_TOUCH);
	}
	if (argc == 2 && (!strcmp(argv[1], "qd-direct-audit0") || !strcmp(argv[1], "qd-direct-audit1")))
		return scope_wave(disk, argv[1][strlen(argv[1]) - 1] - '0', SCOPE_DIRECT_AUDIT);
	if (argc == 2 && (!strcmp(argv[1], "qd-direct-lock0") || !strcmp(argv[1], "qd-direct-lock1")))
		return scope_wave(disk, argv[1][strlen(argv[1]) - 1] - '0', SCOPE_DIRECT_LOCK);
	if (argc == 2 && (!strcmp(argv[1], "qd-direct-concurrent0") || !strcmp(argv[1], "qd-direct-concurrent1")))
		return scope_wave(disk, argv[1][strlen(argv[1]) - 1] - '0', SCOPE_DIRECT_PARALLEL);
	if (argc == 2 && (!strcmp(argv[1], "qd-direct-split0") || !strcmp(argv[1], "qd-direct-split1")))
		return scope_wave(disk, argv[1][strlen(argv[1]) - 1] - '0', SCOPE_DIRECT_SPLIT);
	if (argc == 2 && (!strcmp(argv[1], "qd-direct-scope0") || !strcmp(argv[1], "qd-direct-scope1")))
		return scope_wave(disk, argv[1][strlen(argv[1]) - 1] - '0', SCOPE_DIRECT);
	if (argc == 2 && (!strcmp(argv[1], "qd-proactive-scope0") || !strcmp(argv[1], "qd-proactive-scope1")))
		return scope_wave(disk, argv[1][strlen(argv[1]) - 1] - '0', SCOPE_SERIAL);
	if (argc == 2 && (!strcmp(argv[1], "qd-proactive-retry0") ||
			  !strcmp(argv[1], "qd-proactive-retry1")))
		return scope_wave(disk, argv[1][strlen(argv[1]) - 1] - '0', SCOPE_RETRY);
	proactive_lane = argc == 2 && (!strcmp(argv[1], "qd-proactive-lane0") ||
				       !strcmp(argv[1], "qd-proactive-lane1"));
	if (proactive_lane || (argc == 2 && (!strcmp(argv[1], "qd-proactive-lock0") ||
			  !strcmp(argv[1], "qd-proactive-lock1"))))
		return scope_wave(disk, argv[1][strlen(argv[1]) - 1] - '0', SCOPE_LOCK);
	if (argc == 2 && (!strcmp(argv[1], "qd-proactive-timed0") ||
			  !strcmp(argv[1], "qd-proactive-timed1")))
		return scope_wave(disk, argv[1][strlen(argv[1]) - 1] - '0', SCOPE_TIMED);
	if (argc == 2 && (!strcmp(argv[1], "qd-proactive-concurrent0") ||
			  !strcmp(argv[1], "qd-proactive-concurrent1")))
		return scope_wave(disk, argv[1][strlen(argv[1]) - 1] - '0', SCOPE_PARALLEL);
	if (argc == 2 && !strcmp(argv[1], "qd-peer-guard"))
		return dual_wave(disk, 0, 3);
	if (argc == 2 && (!strcmp(argv[1], "qd-proactive-dual0") || !strcmp(argv[1], "qd-proactive-dual1")))
		return dual_wave(disk, argv[1][strlen(argv[1]) - 1] - '0', 0);
	if (argc == 2 && (!strcmp(argv[1], "qd-proactive-pair0") || !strcmp(argv[1], "qd-proactive-pair1")))
		return dual_wave(disk, argv[1][strlen(argv[1]) - 1] - '0', 1);
	if (argc == 2 && (!strcmp(argv[1], "qd-proactive-split0") || !strcmp(argv[1], "qd-proactive-split1")))
		return dual_wave(disk, argv[1][strlen(argv[1]) - 1] - '0', 2);
	unsigned char *file = map_data(disk);
	int tail_guard = argc == 2 && !strcmp(argv[1], "qd-tail-guard");
	int quad_guard = tail_guard || (argc == 2 && !strcmp(argv[1], "qd-quad-guard"));
	int long_tail = argc == 2 && !strcmp(argv[1], "qd-long-tail-half");
	int restart = argc == 2 && !strcmp(argv[1], "qd-restart");
	int expired = argc == 2 && !strcmp(argv[1], "qd-expire");
	int stall = expired || (argc == 2 && !strcmp(argv[1], "qd-stall"));
	int stop = argc == 2 && !strcmp(argv[1], "kswapd-bg-stop");
	int trim = argc == 2 && !strcmp(argv[1], "kswapd-bg-trim");
	int file_only = argc == 2 && !strcmp(argv[1], "kswapd-bg-file");
	int history_guard = argc == 2 && !strcmp(argv[1], "kswapd-bg-historyguard");
	if (argc == 2)
		prefix = history_guard || !strcmp(argv[1], "kswapd-bg-lfu-live") ? 2 :
			 !strcmp(argv[1], "kswapd-bg-lru-live") ? 1 : 0;
	mirror_retries = argc == 2 && (!strcmp(argv[1], "kswapd-bg-lfu-two-mirror") ||
				       !strcmp(argv[1], "kswapd-bg-lru-two-mirror"));
	pair_retries = argc == 2 && (mirror_retries || !strcmp(argv[1], "kswapd-bg-lfu-two-pair") ||
				     !strcmp(argv[1], "kswapd-bg-lru-two-pair"));
	sample_retries = argc == 2 && (pair_retries || !strcmp(argv[1], "kswapd-bg-lfu-two-time") ||
				       !strcmp(argv[1], "kswapd-bg-lru-two-time"));
	automatic_warm = argc == 2 && (sample_retries || !strcmp(argv[1], "kswapd-bg-lfu-two-auto") ||
				       !strcmp(argv[1], "kswapd-bg-lru-two-auto"));
	int warm = argc == 2 && (!strcmp(argv[1], "kswapd-bg-lfu-two-warm") ||
				 !strcmp(argv[1], "kswapd-bg-lru-two-warm"));
	int two = argc == 2 && (warm || automatic_warm || !strcmp(argv[1], "kswapd-bg-lfu-two") ||
				!strcmp(argv[1], "kswapd-bg-lru-two"));
	if (two) {
		const unsigned reads[] = {4096, 4608, 4096, 4608, 5120, 5632};

		memcpy(trace_pages, reads, sizeof(trace_pages));
	}
	int flip = argc == 2 && (!strcmp(argv[1], "kswapd-bg-lfu-flip") ||
				 !strcmp(argv[1], "kswapd-bg-lru-flip"));
	int lfu = argc == 2 && (prefix == 2 || !strcmp(argv[1], "kswapd-bg-lfu-two-mirror") || !strcmp(argv[1], "kswapd-bg-lfu-two-pair") || !strcmp(argv[1], "kswapd-bg-lfu-two-time") || !strcmp(argv[1], "kswapd-bg-lfu-two-auto") || !strcmp(argv[1], "kswapd-bg-lfu-two-warm") || !strcmp(argv[1], "kswapd-bg-lfu-two") || !strcmp(argv[1], "kswapd-bg-lfu") ||
			       !strcmp(argv[1], "kswapd-bg-lfu-flip"));
	history_run = two || prefix || flip || lfu || (argc == 2 && !strcmp(argv[1], "kswapd-bg-lru"));
	if (flip)
		for (unsigned j = 0; j < sizeof(trace_pages) / sizeof(*trace_pages); j++)
			trace_pages[j] = trace_pages[j] == 4096 ? 5120 : 4096;
	int probe_low = argc == 2 && !strcmp(argv[1], "kswapd-bg-probe-low");
	int probe_high = argc == 2 && !strcmp(argv[1], "kswapd-bg-probe-high");
	const char *one = (warm || automatic_warm) ? (lfu ? "bg-lfu-two" : "bg-lru-two") : history_guard ? "bg-lfu-live" : (prefix || two) ? argv[1] + 7 : history_run ? (lfu ? "bg-lfu" : "bg-lru") : probe_low || (argc == 2 && !strcmp(argv[1], "kswapd-bg-keep-low-one")) ?
			  "bg-keep-low" : probe_high || (argc == 2 && !strcmp(argv[1], "kswapd-bg-keep-high-one")) ?
			  "bg-keep-high" : NULL;
	int positions = argc == 2 && (one || !strcmp(argv[1], "kswapd-bg-keep-low") ||
					  !strcmp(argv[1], "kswapd-bg-keep-high") ||
					  !strcmp(argv[1], "kswapd-bg-span-first") ||
					  !strcmp(argv[1], "kswapd-bg-span-last"));
	int audit_map = argc == 2 && !strcmp(argv[1], "kswapd-bg-reuse-audit-map");
	int audit = audit_map || (argc == 2 && !strcmp(argv[1], "kswapd-bg-reuse-audit"));
	remap_reuse = audit_map || (argc == 2 && !strcmp(argv[1], "kswapd-bg-reuse-remap"));
	int expire_reuse = audit || remap_reuse || (argc == 2 && !strcmp(argv[1], "kswapd-bg-reuse-expire"));
	const char *span = one ? one : audit ? "bg-reuse-audit" : expire_reuse ? "bg-reuse-new" : argc == 2 && (positions || !strcmp(argv[1], "kswapd-bg-log") || !strcmp(argv[1], "kswapd-bg-reuse") || !strcmp(argv[1], "kswapd-bg-reuse-zero") || !strcmp(argv[1], "kswapd-bg-reuse-new") || !strcmp(argv[1], "kswapd-bg-order-cache") || !strcmp(argv[1], "kswapd-bg-order-write") || !strcmp(argv[1], "kswapd-bg-watch-write") || !strcmp(argv[1], "kswapd-bg-watch-split") || !strcmp(argv[1], "kswapd-bg-watch-cache") || !strcmp(argv[1], "kswapd-bg-long") || !strcmp(argv[1], "kswapd-bg-pair") || !strcmp(argv[1], "kswapd-bg-span") ||
		!strcmp(argv[1], "kswapd-bg-span-half") || !strcmp(argv[1], "kswapd-bg-span-cap")) ?
		argv[1] + 7 : NULL;
	int reuseguard = argc == 2 && !strcmp(argv[1], "kswapd-bg-reuseguard");
	int mapguard = argc == 2 && !strcmp(argv[1], "kswapd-bg-mapguard");
	int orderguard = mapguard || (argc == 2 && !strcmp(argv[1], "kswapd-bg-orderguard"));
	int pairguard = orderguard || reuseguard || (argc == 2 && !strcmp(argv[1], "kswapd-bg-pairguard"));
	int fixed = pairguard || span || file_only || trim || (argc == 2 && !strcmp(argv[1], "kswapd-bg-trim-guard"));
	int carry = (fixed && !pairguard) || (argc == 2 && !strcmp(argv[1], "kswapd-bg-continue"));
	int offsetguard = argc == 2 && !strcmp(argv[1], "kswapd-bg-offsetguard");
	int endguard = offsetguard || (argc == 2 && !strcmp(argv[1], "kswapd-bg-endguard"));
	int compact = pairguard || endguard || carry || (argc == 2 && !strcmp(argv[1], "kswapd-bg-compact"));
	refresh_bg = argc == 2 && !strcmp(argv[1], "kswapd-bg-refresh");
	int split = argc == 2 && !strcmp(argv[1], "kswapd-bg-six-split");
	int cycle_bg = argc == 2 && (!strcmp(argv[1], "kswapd-bg-cycle") ||
				    !strcmp(argv[1], "kswapd-bg-cycle-probe") ||
				    !strcmp(argv[1], "kswapd-bg-service50") ||
				    !strcmp(argv[1], "kswapd-bg-service75") ||
				    !strcmp(argv[1], "kswapd-bg-service100"));
	int follow_bg = argc == 2 && (cycle_bg || !strcmp(argv[1], "kswapd-bg-follow") ||
				      !strcmp(argv[1], "kswapd-bg-follow-native") ||
				      !strcmp(argv[1], "kswapd-bg-follow-half") ||
				      !strcmp(argv[1], "kswapd-bg-follow-zero") ||
				      !strcmp(argv[1], "kswapd-bg-follow-even"));
	int six = follow_bg || split || (argc == 2 && !strcmp(argv[1], "kswapd-bg-six"));
	int alt = six || refresh_bg || compact || (argc == 2 && !strcmp(argv[1], "kswapd-bg-alt"));
	int reserve = alt || (argc == 2 && !strcmp(argv[1], "kswapd-bg-reserve"));
	int deep = reserve || stop || (argc == 2 && !strcmp(argv[1], "kswapd-bg-deep"));
	int bg_wide = argc == 2 && !strcmp(argv[1], "kswapd-bg-wide");
	int reverse = argc == 2 && !strcmp(argv[1], "kswapd-direct-guard");
	int background = deep || reverse || bg_wide || (argc == 2 && !strcmp(argv[1], "kswapd-tail-half"));
	int pro_guard = argc == 2 && !strcmp(argv[1], "qd-proactive-guard");
	if (argc == 2 && (!strcmp(argv[1], "qd-proactive-n0") || !strcmp(argv[1], "qd-proactive-n1")))
		target_node = argv[1][strlen(argv[1]) - 1] - '0';
	int proactive = target_node >= 0 || pro_guard || (argc == 2 && !strcmp(argv[1], "qd-proactive-half"));
	int bg_guard = argc == 2 && !strcmp(argv[1], "qd-bg-guard");
	int file_guard = argc == 2 && !strcmp(argv[1], "qd-file-guard");
	int six_guard = argc == 2 && !strcmp(argv[1], "qd-six-guard");
	int follow_guard = argc == 2 && !strcmp(argv[1], "qd-follow-guard");
	int volume_guard = argc == 2 && !strcmp(argv[1], "qd-volume-guard");
	int flex_guard = volume_guard || (argc == 2 && !strcmp(argv[1], "qd-flex-guard"));
	int deep_guard = flex_guard || follow_guard || six_guard || file_guard ||
			 (argc == 2 && !strcmp(argv[1], "qd-deep-guard"));
	int quad = deep_guard || proactive || bg_guard || background || stall || restart || long_tail || (argc == 2 && (!strcmp(argv[1], "qd-burst-tail-full") ||
				 !strcmp(argv[1], "qd-burst-tail-half") ||
				 !strcmp(argv[1], "qd-burst-quad-full") ||
				 !strcmp(argv[1], "qd-burst-quad-half")));

	if (quad || quad_guard)
		anon_pages = PAGES;
	unsigned char *anon = mmap(NULL, anon_pages * PAGE, PROT_READ | PROT_WRITE,
				   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	struct up_pre_mix m = {};
	struct up_quota_result ledger = {};
	enum quota_mode table = argc == 2 ? parse_quota(argv[1]) : Q_NONE;
	int series = argc == 2 && (!strcmp(argv[1], "qd-series-plan-file") ||
				   !strcmp(argv[1], "qd-series-plan-anon") ||
				   !strcmp(argv[1], "qd-series-plan-balanced") ||
				   !strcmp(argv[1], "qd-series-plan-only") ||
				   !strcmp(argv[1], "qd-series-file") ||
				   !strcmp(argv[1], "qd-series-anon") ||
				   !strcmp(argv[1], "qd-series-balanced"));
	int budget_guard = argc == 2 && !strcmp(argv[1], "qd-budget-guard");
	int early_guard = argc == 2 && !strcmp(argv[1], "qd-early-guard");
	int tri_guard = budget_guard || early_guard || (argc == 2 && !strcmp(argv[1], "qd-tri-guard"));
	int wide_guard = argc == 2 && !strcmp(argv[1], "qd-wide-guard");
	int blocked = wide_guard || (argc == 2 && !strcmp(argv[1], "qd-blocked"));
	int paced = long_tail || (argc == 2 && !strcmp(argv[1], "qd-long-tri-light"));
	int burst = argc == 2 && (paced || quad || !strcmp(argv[1], "qd-burst-tri-trim") ||
				  !strcmp(argv[1], "qd-burst-tri-slim") ||
				  !strcmp(argv[1], "qd-burst-tri-early") ||
				  !strcmp(argv[1], "qd-burst-tri-light") ||
				  !strcmp(argv[1], "qd-burst-tri-full") ||
				  !strcmp(argv[1], "qd-burst-tri-half") ||
				  !strcmp(argv[1], "qd-burst-wide-file") ||
				  !strcmp(argv[1], "qd-burst-wide-anon") ||
				  !strcmp(argv[1], "qd-burst-wide-balanced") ||
				  !strcmp(argv[1], "qd-burst-plan-file") ||
				  !strcmp(argv[1], "qd-burst-plan-balanced") ||
				  !strcmp(argv[1], "qd-burst-plan-anon") ||
				  !strcmp(argv[1], "qd-burst-plan-only"));
	const char *policy = NULL;

	if (proactive)
		policy = pro_guard ? "tail-half" : "proactive-half";
	else if (reverse)
		policy = "tail-half";
	else if (deep)
		policy = follow_bg ? argv[1] + strlen("kswapd-") : split ? "bg-six-split" : six ? "bg-six" : refresh_bg ? "bg-refresh" : alt ? "bg-alt" : reserve ? "bg-reserve" : stop ? "bg-stop" : "bg-deep";
	else if (background || bg_guard)
		policy = (bg_guard || bg_wide) ? "bg-wide" : "bg-half";
	else if (restart || stall)
		policy = "tail-half";
	else if (quad_guard)
		policy = tail_guard ? "tail-half" : "quad-half";
	else if (tri_guard)
		policy = budget_guard ? "tri-slim" : early_guard ? "tri-light" : "tri-half";
	else if (blocked)
		policy = wide_guard ? "wide-file" : "plan-file";
	else if (paced)
		policy = long_tail ? "tail-half" : "tri-light";
	else if (series || burst)
		policy = argv[1] + (series ? 10 : 9);
	else if (argc == 2 && (!strcmp(argv[1], "qd-file") || !strcmp(argv[1], "qd-anon") ||
			       !strcmp(argv[1], "qd-balanced")))
		policy = argv[1] + 3;
	char path[80], limit[32];

	check(argc == 2 && (deep_guard || policy || table || !strcmp(argv[1], "mix-file") || !strcmp(argv[1], "mix-anon") ||
	      !strcmp(argv[1], "mix-noswap")), "mode");
	check(anon != MAP_FAILED && !pipe2(ready, O_CLOEXEC) && !pipe2(resume, O_CLOEXEC), "setup");
	unsigned quota = !strcmp(argv[1], "mix-file") ? 24 : 8;
	int noswap = quad_guard || tri_guard || !strcmp(argv[1], "mix-noswap");
	setvbuf(stdout, NULL, _IOLBF, 0);
	control("/proc/sys/vm/swappiness", blocked ? "200" : "100");
	pid_t child = fork();
	check(child >= 0, "fork");
	if (!child) {
		close(ready[0]);
		close(resume[1]);
		load_data(anon, file, disk, ready[1], resume[0], 0, CG "cgroup.procs");
	}
	close(ready[1]);
	close(resume[0]);
	if (history_run)
		collect_history(ready[0], 0, prefix ? prefix : 6);
	await_fd(ready[0]);
	for (unsigned i = 0; i < 60; i++) {
		if (counter(CG "memory.stat", "active_file") == LEN - COLD_LEN &&
		    counter(CG "memory.stat", "inactive_anon") == COLD_LEN)
			break;
		usleep(50000);
	}
	snprintf(path, sizeof(path), "/proc/%d/pagemap", child);
	int pm = open(path, O_RDONLY | O_CLOEXEC);
	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	int cg = open(CG, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	check(pm >= 0 && ctl >= 0 && cg >= 0, "control");
	const char *boost = "/proc/sys/vm/watermark_boost_factor";
	unsigned long old_boost = 0;
	if (fixed || cycle_bg) {
		old_boost = value(boost);
		control(boost, "0");
		check(!value(boost), "disable boost");
		puts("MIX_BOOST disabled=1");
	}
	if (background)
		zone_prepare(1);
	struct state a = snapshot("before", pm, anon, file);
	check(a.present == anon_pages && !a.swapped && !a.swap && !a.cache && a.disk == PAGES &&
	      a.aa == (anon_pages - COLD) * PAGE && a.ia == COLD_LEN && a.af == LEN - COLD_LEN && a.fi == COLD_LEN &&
	      a.bytes > DROP, "baseline");
	if (target_node >= 0) {
		node_placement(target_node, 0);
		node_guards(ctl, cg, target_node);
	}
	if (deep_guard) {
		deep_guards(ctl, cg);
		alt_guards(ctl, cg);
		trim_guards(ctl, cg);
		if (flex_guard)
			flex_guards(ctl, cg, volume_guard);
		if (follow_guard)
			follow_guards(ctl, cg);
		if (six_guard)
			six_guards(ctl, cg);
		if (file_guard)
			file_guards(ctl, cg);
		signal_fd(resume[1]);
		check(join(child), "deep guard readback");
		puts("MIX_DEEP_READ data_ok=1");
		return 0;
	}
	if (bg_guard)
		bg_guards(ctl, cg);
	if (restart)
		restart_quota(ctl, cg);
	if (quad_guard)
		quad_guards(ctl, cg, tail_guard);
	if (tri_guard)
		tri_guards(ctl, cg, early_guard, budget_guard);
	if (wide_guard)
		wide_guards(ctl, cg);
	if (table == Q_OFF)
		quota_guards(ctl, cg);
	pid_t daemon = policy ? start_quota(policy, reverse || proactive) : 0;
	if (proactive)
		return proactive_wave(pro_guard, daemon, pm, anon, file, a, resume[1], child);
	if (background) {
		struct state mid;

		if (refresh_bg || cycle_bg) {
			check(wait_records("QD_DONE ", 1) == 1, "first idle only");
			puts("MIX_WAVE wave=1 staged=2 retired=1");
			zone_fire(1);
			wait_idle();
			mid = snapshot("after1", pm, anon, file);

			check(mid.scan == a.scan && mid.steal == a.steal && mid.bg > a.bg &&
			      mid.disk < a.disk && mid.present + mid.swapped == anon_pages &&
			      mid.swap == mid.swapped * PAGE && mid.in == a.in, "first wave");
		}
		if (cycle_bg) {
			struct quota_zone_point start;

			/* Leave the worker asleep and let the same daemon rebind. */
			quota_zone_sample(&start);
			wait_records("QD_BG_STOP ", 2);
			zone_prepare(2);
			a = snapshot("before2", pm, anon, file);
			unsigned gen = cycle_ready();

			check_cycle(mid, a, &start);
			printf("MIX_WAVE wave=2 staged=%u retired=%u\n", gen, gen - 1);
		} else if (refresh_bg) {
			/* Require completed retirement before the worker resumes. */
			wait_records("QD_BG_STOP ", 2);
			if (mid.af < 2048 * PAGE) {
				check(wait_records("QD_AGAIN after=2", 1) == 1, "insufficient active file probe");
				puts("MIX_GAP after=2 again=1");
			}
			/* Keep the worker asleep through kswapd's short sleep. */
			usleep(500000);
			check(counter("/proc/vmstat", "pgscan_kswapd") == mid.bg,
			      "late background scan");
			signal_fd(resume[1]);
			await_fd(ready[0]);
			for (unsigned i = 0; i < 60; i++) {
				if (counter(CG "memory.stat", "active_file") == LEN - COLD_LEN &&
				    counter(CG "memory.stat", "inactive_anon") == COLD_LEN &&
				    !value(CG "memory.swap.current") && !counter(CG "memory.stat", "swapcached"))
					break;
				usleep(50000);
			}
			unsigned done, prior = refresh_generation(&done);
			check(done >= 2 && done <= prior && prior - done <= 1, "reset generation");
			printf("MIX_RESET data_ok=1 staged=%u retired=%u\n", prior, done);
			/* A bind could already be in flight at reset. Retire at
			 * least one complete ticket before using the next offer.
			 */
			unsigned gen = wait_staged(prior + (done == prior ? 2 : 1));
			check(wait_records("QD_DONE ", gen - 1) == gen - 1, "new ticket");
			zone_prepare(2);
			a = snapshot("before2", pm, anon, file);
			check(a.present == PAGES && !a.swapped && !a.swap && !a.cache && a.disk == PAGES &&
			      a.aa == LEN - COLD_LEN && a.ia == COLD_LEN && a.af == LEN - COLD_LEN &&
			      a.fi == COLD_LEN && a.bg == mid.bg && a.scan == mid.scan &&
			      a.steal == mid.steal, "second baseline");
			printf("MIX_WAVE wave=2 staged=%u retired=%u\n", gen, gen - 1);
		}
		zone_fire(refresh_bg || cycle_bg ? 2 : 1);
		if (reverse)
			check(wait_records("QD_DONE ", 2) == 2, "direct cancellation");
		stop_quota(daemon, value(CG "memory.current"), 0);
		wait_idle();
		struct state z = snapshot("after", pm, anon, file);

		check(z.scan == a.scan && z.steal == a.steal && z.bg > a.bg &&
		      z.disk < a.disk && z.present + z.swapped == anon_pages &&
		      z.swap == z.swapped * PAGE && z.in == a.in, "background reclaim");
		if (compact) {
			check(ioctl(ctl, UP_PRE_BIND_BG_ALT, &cg) == -1 && errno == EAGAIN,
			      "large ticket unexpectedly available");
			const char *cluster = "/proc/sys/vm/page-cluster";
			unsigned long saved_cluster = 0;

			if (one) {
				saved_cluster = value(cluster);
				control(cluster, "0");
				check(saved_cluster && !value(cluster), "disable swap readahead");
				if (history_run && !prefix)
					printf("MIX_HISTORY ids=%s\n", quota_history);
				printf("MIX_CLUSTER before=%lu active=0\n", saved_cluster);
			}
			if (positions)
				file_presence(file, 0);
			if (orderguard)
				order_guards(ctl, cg, mapguard);
			else if (reuseguard)
				reuse_guards(ctl, cg);
			else if (pairguard)
				pair_guards(ctl, cg, z.fi / PAGE);
			if (endguard)
				span_guards(ctl, cg, z.fi / PAGE, offsetguard ? disk : -1);
			check(!unlink("/quota.log"), "clear retired log");
			if (history_guard)
				history_guards(span);
			struct read_totals initial = {};
			if (automatic_warm)
				initial = read_disk_totals();
			pid_t follow = prefix ? start_live(span, ready[0], resume[1]) :
				start_quota(span ? span : file_only ? "bg-file" : trim ? "bg-trim" : carry ? "bg-compact-stop" : "bg-compact", 1);

			if (automatic_warm) {
				struct read_totals after = read_disk_totals();

				check(after.ios == initial.ios && after.sectors == initial.sectors, "daemon cache hit");
				printf("MIX_AUTO ios=%lu sectors=%lu\n", after.ios - initial.ios,
				       after.sectors - initial.sectors);
			}
			if (warm) {
				unsigned index = lfu ? 4608 : 5632;
				unsigned off = index * PAGE;
				unsigned char *scratch = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
							      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
				struct read_totals before = read_disk_totals();

				check(scratch != MAP_FAILED, "warm buffer");
				for (unsigned i = 0; i < 3; i++)
					check(pread(disk, scratch, 1, off) == 1 && *scratch == tag(off), "warm best");
				check(!madvise(scratch, PAGE, MADV_COLD) && !munmap(scratch, PAGE), "drain warm");
				struct read_totals after = read_disk_totals();

				check(after.ios == before.ios && after.sectors == before.sectors, "cached warm");
				printf("MIX_WARM index=%u reads=3 ios=%lu sectors=%lu active=%lu inactive=%lu\n",
				       index, after.ios - before.ios, after.sectors - before.sectors,
				       counter(CG "memory.stat", "active_file"), counter(CG "memory.stat", "inactive_file"));
			}
			if (prefix)
				printf("MIX_HISTORY ids=%s\n", quota_history);
			printf("MIX_COMPACT large_errno=%d\n", EAGAIN);
			uint64_t paused_at = 0;
			if (expire_reuse) {
				int status;

				check(!kill(follow, SIGSTOP) && waitpid(follow, &status, WUNTRACED) == follow &&
				      WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP, "pause reuse");
				paused_at = stamp_ns();
				printf("MIX_PAUSE stopped=%llu\n", (unsigned long long)paused_at);
			}
			if (carry) {
				zone_prepare(2);
				zone_fire(2);
			}
			if (remap_reuse) {
				wait_idle();
				struct state before = snapshot("preremap", pm, anon, file);

				check(before.cache && before.swapped && before.in == z.in, "resident swap");
				signal_fd(resume[1]);
				await_fd(ready[0]);
				struct state mapped = snapshot("remapped", pm, anon, file);

				check(mapped.in == before.in && mapped.present > before.present &&
				      (mapped.present - before.present) * PAGE == before.cache &&
				      mapped.swapped + mapped.present == anon_pages, "cache remap");
			}
			if (expire_reuse) {
				int status;
				uint64_t finished = stamp_ns();

				check(finished - paused_at < 1400000000 && !usleep(2200000), "reuse timeout");
				check(waitpid(follow, &status, WCONTINUED | WNOHANG) == 0, "reuse resumed early");
				printf("MIX_RESUME finished=%llu end=%llu\n", (unsigned long long)finished,
				       (unsigned long long)stamp_ns());
				check(!kill(follow, SIGCONT), "reuse resume");
				check(wait_records("QD_DONE ", 2) == 2, "reuse retirement");
			}
			stop_quota(follow, value(CG "memory.current"), 0);
			wait_idle();
			struct state end = snapshot("compact", pm, anon, file);

			if (positions)
				file_presence(file, 1);
			if (one) {
				char setting[32];

				check(!value(cluster), "unexpected swap readahead");
				snprintf(setting, sizeof(setting), "%lu", saved_cluster);
				control(cluster, setting);
				check(value(cluster) == saved_cluster, "restore swap readahead");
				printf("MIX_CLUSTER active=0 restored=%lu\n", saved_cluster);
			}
			if (carry)
				check(end.bg > z.bg && end.disk < z.disk && end.in == z.in &&
				      end.present + end.swapped == anon_pages, "compact pressure");
			else
				check(end.present == z.present && end.swapped == z.swapped &&
			      end.disk == z.disk && end.bg == z.bg, "refill disturbed workload");
		}
		if (probe_low || probe_high || history_run)
			probe_extremes(file, probe_low || (lfu != flip), history_run, two);
		signal_fd(resume[1]);
		check(join(child), "background readback");
		if (fixed || cycle_bg) {
			char setting[32];

			snprintf(setting, sizeof(setting), "%lu", old_boost);
			control(boost, setting);
			check(value(boost) == old_boost, "restore boost");
			puts("MIX_BOOST restored=1");
		}
		check(!counter(CG "memory.events", "oom") &&
		      !counter(CG "memory.events", "oom_kill"), "background oom");
		printf("MIX_READ data_ok=1 oom=0 killed=0\n");
		return 0;
	}
	int fd = policy ? -1 : table ? nominate_quota(ctl, cg, table, 1) : nominate(ctl, cg, quota);
	if (noswap)
		control(CG "memory.swap.max", "0");
	unsigned long target = (a.bytes - (paced ? 32 * PAGE : DROP)) / PAGE * PAGE;
	snprintf(limit, sizeof(limit), "%lu", target);
	printf("MIX_LIMIT bytes=%lu noswap=%d swappiness=%lu\n", target, noswap,
	       value("/proc/sys/vm/swappiness"));
	unsigned long current;

	uint64_t paused = 0;
	if (stall) {
		int status;

		check(!kill(daemon, SIGSTOP) && waitpid(daemon, &status, WUNTRACED) == daemon &&
		      WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP, "paused daemon");
		paused = stamp_ns();
		if (expired)
			check(!usleep(2200000), "ticket timeout");
		printf("MIX_PAUSE stopped=%llu\n", (unsigned long long)paused);
	}
	if (burst)
		current = quota_burst(a.bytes, paced);
	else if (series)
		current = quota_series(pm, anon, file, a.bytes);
	else {
		control(CG "memory.max", limit);
		current = value(CG "memory.current");
		control(CG "memory.max", "max");
	}
	if (policy) {
		if (stall) {
			int status;
			check(waitpid(daemon, &status, WCONTINUED | WNOHANG) == 0,
			      "unexpected daemon transition");
			printf("MIX_RESUME end=%llu\n", (unsigned long long)stamp_ns());
			check(!kill(daemon, SIGTERM) && !kill(daemon, SIGCONT), "resume daemon");
		}
		if (bg_guard)
			check(wait_records("QD_DONE ", 2) == 2, "background cancellation");
		stop_quota(daemon, current, stall);
	} else if (table) {
		retire_quota(fd, &ledger, &m, current);
	} else {
		for (unsigned i = 0; ioctl(fd, UP_PRE_MIX_RETIRE, &m); i++) {
			check((errno == EAGAIN || errno == EINTR) && i < 2000, "retire");
			usleep(1000);
		}
		struct up_pre_mix again;

		check(!ioctl(fd, UP_PRE_MIX_RETIRE, &again) && !memcmp(&again, &m, sizeof(m)), "retire replay");
		printf("MIX_BUDGET before_anon=%u before_file=%u cap_anon=%u cap_file=%u "
		       "priority=%u pageout=%u current=%lu\n", m.before_anon, m.before_file,
		       m.cap_anon, m.cap_file, m.priority, m.pageout, current);
	}
	if (!policy) {
		check(!close(fd), "close selection");
		report("anon", &m.anon);
		report("file", &m.file);
	}
	wait_idle();
	struct state b = snapshot("after", pm, anon, file);
	unsigned long oom = counter(CG "memory.events", "oom");
	unsigned long killed = counter(CG "memory.events", "oom_kill");
	if (noswap)
		control(CG "memory.swap.max", "max");
	signal_fd(resume[1]);
	check(join(child), "full readback");
	printf("MIX_READ data_ok=1 oom=%lu killed=%lu\n", oom, killed);

	unsigned n = m.anon.taken + m.file.taken;
	unsigned expected_file = (n * quota + 16) / 32;
	check(policy || (valid(&m.anon, table ? 384 : 32 - quota) && valid(&m.file, table ? 384 : quota) &&
	      m.pageout <= m.anon.isolated),
	      "ticket totals");
	check(!oom && !killed && current <= target && a.bg == b.bg &&
	      b.steal_f >= a.steal_f && b.steal_a >= a.steal_a &&
	      b.scan_f >= a.scan_f && b.scan_a >= a.scan_a &&
	      b.steal >= a.steal && b.scan >= a.scan, "pressure");
	unsigned long afreed = b.steal_a - a.steal_a, ffreed = b.steal_f - a.steal_f;
	unsigned long ascan = b.scan_a - a.scan_a, fscan = b.scan_f - a.scan_f;
	check(b.steal - a.steal == afreed + ffreed && b.scan - a.scan == ascan + fscan &&
	      ascan >= m.anon.taken && fscan >= m.file.taken &&
	      afreed >= m.anon.reclaimed && ffreed >= m.file.reclaimed &&
	      b.disk + ffreed == PAGES && b.swapped + b.present == anon_pages &&
	      b.swap == b.swapped * PAGE && b.cache + afreed * PAGE == b.swap &&
	      b.in == a.in && b.out >= a.out && b.out - a.out >= m.pageout, "class totals");
	if (policy) {
		printf("MIX_TOTAL scan_anon=%lu scan_file=%lu steal_anon=%lu steal_file=%lu\n",
		       ascan, fscan, afreed, ffreed);
		return 0;
	}
	printf("MIX_OTHER scan_anon=%lu scan_file=%lu steal_anon=%lu steal_file=%lu\n",
	       ascan - m.anon.taken, fscan - m.file.taken,
	       afreed - m.anon.reclaimed, ffreed - m.file.reclaimed);
	if (table)
		audit_quota(&ledger, table);
	else if (noswap)
		check(!n && !m.pageout && !b.swapped && !ascan && b.out == a.out && ffreed,
		      "swap guard");
	else
		check(n >= 4 && n <= 32 && m.before_anon && m.before_file &&
		      m.before_anon + m.before_file == n && m.priority &&
		      m.anon.taken && m.file.taken && m.anon.taken <= m.cap_anon &&
		      m.file.taken <= m.cap_file && m.anon.isolated == m.anon.taken &&
		      m.file.reclaimed == m.file.taken && m.pageout == m.anon.taken &&
		      m.file.taken == expected_file && m.anon.taken == n - expected_file,
		      "mixed intervention");
	return 0;
}
