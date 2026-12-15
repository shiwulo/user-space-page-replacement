// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include "batch-test.h"
#include <sys/ioctl.h>
#include <signal.h>
#include <linux/upager_batch.h>
#include "upager_select_batch.h"

static void set_control(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY);
	ssize_t n = strlen(value);

	check(fd >= 0 && write(fd, value, n) == n, path);
	close(fd);
}

#include "pressure-zone.h"
#include "bg-handoff.h"

static int repeat_mode(const char *mode)
{
	if (!strcmp(mode, "kswapd-pair-fixed"))
		return 4;
	if (!strcmp(mode, "kswapd-pair"))
		return 3;
	if (!strcmp(mode, "kswapd-pcp"))
		return 2;
	return !strcmp(mode, "kswapd-repeat");
}

static int workload(const char *mode, int ready, int resume)
{
	const unsigned pages = 8192, len = pages * PAGE;
	int empty = !strcmp(mode, "empty"), expire = !strcmp(mode, "expire");
	int charge = !strcmp(mode, "charge");
	int background = !strncmp(mode, "kswapd", 6);
	empty |= !strcmp(mode, "kswapd-empty");
	expire |= !strcmp(mode, "kswapd-expire");
	int locked = !strcmp(mode, "bulk-locked");
	int stale = locked || !strcmp(mode, "bulk-stale");
	int exhaust = !strcmp(mode, "bulk-exhaust");
	int late = !strcmp(mode, "bulk-late");
	int controls = !strncmp(mode, "bulk-", 5);
	expire |= !strcmp(mode, "bulk-expire");
	int bulk = controls || background || !strcmp(mode, "bulk") || charge;
	const size_t allocation = 4 * 1024 * 1024;
	unsigned char *extra = NULL;
	int limit = !strcmp(mode, "kswapd-limit");
	int external = !strcmp(mode, "kswapd-handoff") || limit || !strcmp(mode, "kswapd-cross") || !strcmp(mode, "kswapd-daemon") || !strcmp(mode, "kswapd-stall");
	int off = external || !strcmp(mode, "native") || !strcmp(mode, "kswapd-native");
	struct up_pre_stats stats = {};
	unsigned int chosen[8192], selected = 0, matched = 0;
	unsigned char seen[8192] = {}, vec[8192];
	int fd = -1;

	set_control(CG "cgroup.procs", "0");
	if (repeat_mode(mode)) {
		cpu_set_t mask;

		CPU_ZERO(&mask);
		CPU_SET(1, &mask);
		check(!sched_setaffinity(0, sizeof(mask), &mask), "repeat cpu");
	}
	int disk = open("/dev/vdb", O_RDONLY);
	unsigned char *data = mmap(NULL, len, PROT_READ, MAP_SHARED, disk, 0);
	check(data != MAP_FAILED && !madvise(data, len, MADV_RANDOM), "map");
	for (unsigned i = 0; i < len; i++)
		if (data[i] != tag(i))
			return 3;
	check(!madvise(data, len, MADV_COLD), "cold");
	check(resident(data, pages) == pages && counter(CG "memory.stat", "file") >= len, "file");
	if (repeat_mode(mode))
		return repeat_workload(data, ready, resume);
	if (background) {
		signal_fd(ready);
		await_fd(resume);
	}
	if (!off) {
		struct up_batch_offer offers[UP_BG_WINDOWS];
		struct up_batch_reply replies[UP_BG_WINDOWS] = {};
		unsigned windows = background ? UP_BG_WINDOWS : bulk ? UP_PRE_WINDOWS : 1;
		ssize_t in = windows * sizeof(*offers), out = windows * sizeof(*replies);

		fd = open(background ? "/sys/kernel/debug/upager_background" : bulk ? "/sys/kernel/debug/upager_bulk" :
			  "/sys/kernel/debug/upager_preselect", O_RDWR);
		check(fd >= 0 && read(fd, offers, in) == in, "offer");
		check(open("/sys/kernel/debug/upager_preselect", O_RDWR) < 0 && errno == EBUSY, "busy");
		for (unsigned w = 0; w < windows; w++) {
			struct up_batch_offer *q = &offers[w];
			uint64_t masks[UP_BATCH_WORDS];
			struct up_pre_indices indices = { .fd = disk, .window = w, .seq = q->seq };
			if (!w) {
				indices.seq--;
				check(ioctl(fd, UP_PRE_INDICES, &indices) < 0 && errno == ESTALE, "generation");
				indices.seq++;
				indices.fd = fd;
				check(ioctl(fd, UP_PRE_INDICES, &indices) < 0 && errno == EXDEV, "mapping");
				indices.fd = disk;
			}

			check(q->seq && q->seq == offers[0].seq + w &&
			      q->count == (bulk ? 512 : 64) && q->limit == q->count / 2, "bounds");
			for (unsigned i = 0; i < q->count; i++)
				check((q->flags[i] & (UP_BATCH_FILE | UP_BATCH_ACTIVE | UP_BATCH_DIRTY)) ==
				      UP_BATCH_FILE, "candidate");
			replies[w].seq = q->seq;
			check(!up_select_batch(q->flags, q->count, empty ? 0 : q->limit,
					       UP_POLICY_COLD_FIRST, 927351 + w, masks), "select");
			memcpy(replies[w].mask, masks, sizeof(masks));
			for (unsigned j = 0; j < q->count; j++) {
				if (!(j % 64)) {
					indices.start = j;
					check(!ioctl(fd, UP_PRE_INDICES, &indices) && indices.count == 64, "indices");
				}
				uint64_t index = indices.index[j % 64];

				check(index < pages && !seen[index], "unique file offset");
				seen[index] = 1;
				if (masks[j / 64] & (UINT64_C(1) << (j % 64)))
					chosen[selected++] = index;
			}
		}
		check(write(fd, replies, out - 1) == -1 && errno == EMSGSIZE, "short");
		for (unsigned w = 0; w < windows; w++) {
			struct up_batch_reply saved = replies[w];

			memset(replies[w].mask, 0xff, sizeof(saved.mask));
			check(write(fd, replies, out) == -1 && errno == EINVAL, "over quota");
			replies[w].seq--;
			check(write(fd, replies, out) == -1 && errno == ESTALE, "stale first");
			replies[w] = saved;
		}
		if (late)
			sleep(3);
		else
			check(write(fd, replies, out) == out, "stage");
		check(write(fd, replies, out) == -1 && errno == ESTALE, "duplicate");
		memset(replies[0].mask, 0xff, sizeof(replies[0].mask));
		check(write(fd, replies, out) == -1 && errno == ESTALE, "stale before mask");
		if (late)
			selected = 0;
		if (expire)
			sleep(3);
		if (stale) {
			unsigned char c;

			for (unsigned pass = 0; pass < 3; pass++)
				for (unsigned i = 0; i < selected; i++)
					check(pread(disk, &c, 1, chosen[i] * PAGE) == 1, "warm selection");
			check(counter(CG "memory.stat", "active_file") >= 960UL * PAGE, "activation");
			if (locked) {
				struct rlimit lim = {len, len};
				check(!setrlimit(RLIMIT_MEMLOCK, &lim), "lock limit");
				for (unsigned i = 0; i < selected; i++)
					check(!mlock(data + chosen[i] * PAGE, PAGE), "protect");
			}
		}
	}
	if (charge) {
		extra = mmap(NULL, allocation, PROT_READ | PROT_WRITE,
			     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		check(extra != MAP_FAILED, "allocation");
	}
	unsigned long file_before = counter(CG "memory.stat", "file");
	unsigned long anon_steal = counter("/proc/vmstat", "pgsteal_anon");
	unsigned long max_events = counter(CG "memory.events", "max");
	unsigned long before = counter(CG "memory.stat", "pgsteal");
	unsigned long scan = counter(CG "memory.stat", "pgscan");
	unsigned long direct_scan = counter("/proc/vmstat", "pgscan_direct");
	unsigned long bg = counter("/proc/vmstat", "pgscan_kswapd");
	signal_fd(ready);
	await_fd(resume);
	if (charge) {
		for (size_t i = 0; i < allocation; i++)
			extra[i] = tag(i);
		signal_fd(ready);
		await_fd(resume);
		for (size_t i = 0; i < allocation; i++)
			if (extra[i] != tag(i))
				return 6;
	}
	max_events = counter(CG "memory.events", "max") - max_events;
	if (!off) {
		check(!ioctl(fd, UP_PRE_STATS, &stats), "stats");
		close(fd);
	}
	unsigned long got = counter(CG "memory.stat", "pgsteal") - before;
	scan = counter(CG "memory.stat", "pgscan") - scan;
	bg = counter("/proc/vmstat", "pgscan_kswapd") - bg;
	direct_scan = counter("/proc/vmstat", "pgscan_direct") - direct_scan;
	unsigned long oom = counter(CG "memory.events", "oom_kill");
	unsigned absent = pages - resident(data, pages);
	long file_delta = ((long)file_before - (long)counter(CG "memory.stat", "file")) / PAGE;
	anon_steal = counter("/proc/vmstat", "pgsteal_anon") - anon_steal;
	check(stats.selected == selected && stats.taken <= selected, "selection");
	check(!mincore(data, len, vec), "resident offsets");
	for (unsigned i = 0; i < stats.taken; i++)
		matched += !(vec[chosen[i]] & 1);
	if (charge)
		check(counter(CG "memory.stat", "anon") >= allocation, "anon charge");
	if (external) {
		unsigned long kscan = counter(CG "memory.stat", "pgscan_kswapd");
		unsigned long ksteal = counter(CG "memory.stat", "pgsteal_kswapd");
		unsigned long dscan = counter(CG "memory.stat", "pgscan_direct");
		unsigned long dsteal = counter(CG "memory.stat", "pgsteal_direct");

		for (unsigned i = 0; i < len; i++)
			if (data[i] != tag(i))
				return 4;
		printf("BG_WORK scan=%lu steal=%lu kscan=%lu ksteal=%lu dscan=%lu dsteal=%lu "
		       "file_delta=%ld absent=%u anon=%lu max=%lu oom=%lu data_ok=1\n",
		       scan, got, kscan, ksteal, dscan, dsteal, file_delta, absent, anon_steal,
		       max_events, oom);
		fflush(stdout);
		if (limit)
			return !(scan == dscan && got == dsteal && !kscan && !ksteal && !bg &&
				 !oom && !anon_steal && got && got == absent &&
				 file_delta == (long)got && scan >= got);
		return !(scan == kscan && got == ksteal && !dscan && !dsteal &&
			 !direct_scan && !oom && !max_events && !anon_steal && got &&
			 got == absent && file_delta == (long)got && scan >= got && bg >= scan);
	}
	for (unsigned i = 0; i < len; i++)
		if (data[i] != tag(i))
			return 4;
	if (got < stats.reclaimed)
		return 5;
	printf("PRESS mode=%s selected=%u queued=%u taken=%u dropped=%u isolated=%u "
	       "pre=%u direct=%u kswapd=%u fallback_calls=%llu scan=%lu steal=%lu "
	       "other=%lu matched=%u file_delta=%ld anon_steal=%lu max_events=%lu absent=%u direct_scan=%lu bg=%lu oom=%lu data_ok=1\n", mode,
	       stats.selected, stats.queued, stats.taken, stats.dropped, stats.isolated,
	       stats.reclaimed, stats.direct, stats.kswapd, stats.fallback, scan, got,
	       got - stats.reclaimed, matched, file_delta, anon_steal, max_events, absent, direct_scan, bg, oom);
	fflush(stdout);
	if ((!stale && matched != stats.taken) || file_delta != (long)got || anon_steal)
		return 8;
	if (background) {
		unsigned expected = off || empty ? 0 : 4096;

		if (off || empty || expire) {
			if (!!stats.fallback != !off)
				return 9;
		} else if (got != stats.reclaimed || got < 1024 || stats.fallback) {
			return 9;
		}

		return !(stats.selected == expected && stats.queued + stats.taken + stats.dropped == expected &&
			 stats.dropped == (expire ? 4096 : 0) && stats.taken == stats.kswapd && !stats.direct &&
			 stats.kswapd == stats.isolated && stats.isolated == stats.reclaimed &&
			 !!stats.reclaimed == (!empty && !expire && !off) && got >= stats.reclaimed &&
			 got && absent == got && bg >= scan && scan >= got && !direct_scan && !oom && !max_events);
	}
	if (charge && !max_events)
		return 7;
	if (controls) {
		if (!got || absent != got || bg || oom || stats.kswapd || stats.queued ||
		    stats.direct != stats.taken || got <= stats.reclaimed)
			return 10;
		if (late)
			return !(stats.dropped == 2048 && !stats.taken && !stats.reclaimed);
		if (!stats.fallback)
			return 11;
		if (expire)
			return !(stats.dropped == 1024 && !stats.taken && !stats.reclaimed);
		if (stale)
			return !(stats.taken == 1024 && (locked ? !stats.isolated : stats.isolated < stats.taken) && !matched &&
				 !stats.reclaimed);
		return !(exhaust && stats.reclaimed == 1024 && stats.isolated == 1024);
	}
	if (bulk)
		return !(stats.selected == 1024 && stats.queued + stats.taken == 1024 &&
			 !stats.dropped && stats.taken == stats.direct && stats.direct == stats.isolated &&
			 stats.isolated == stats.reclaimed && stats.reclaimed == got && got >= 512 &&
			 scan == got && absent == got && !stats.kswapd && !stats.fallback && !bg && !oom);
	unsigned want = off || empty || expire ? 0 : 32;

	return !(stats.selected == (off || empty ? 0 : 32) && stats.queued == 0 &&
		 stats.dropped == (expire ? 32 : 0) && stats.taken == want &&
		 stats.isolated == want && stats.reclaimed == want && stats.direct == want &&
		 !stats.kswapd && got > want && scan >= got && !bg && !oom &&
		 absent == got && (off || stats.fallback));
}

int main(int argc, char **argv)
{
	int ready[2], resume[2];

	if (argc != 2)
		return 2;
	check(!pipe2(ready, O_CLOEXEC) && !pipe2(resume, O_CLOEXEC), "pipe");
	pid_t pid = fork();
	check(pid >= 0, "fork");
	if (!pid) {
		close(ready[0]);
		close(resume[1]);
		_exit(workload(argv[1], ready[1], resume[0]));
	}
	close(ready[1]);
	close(resume[0]);
	await_fd(ready[0]);
	if (!strcmp(argv[1], "kswapd-handoff")) {
		int failed = bg_handoff(ready[0], resume[1]);

		signal_fd(resume[1]);
		return !join(pid) || failed;
	}
	if (!strncmp(argv[1], "kswapd", 6)) {
		if (!strcmp(argv[1], "kswapd-limit") || !strcmp(argv[1], "kswapd-cross"))
			cross_pressure(ready[0], resume[1], !strcmp(argv[1], "kswapd-limit"));
		else if (!strcmp(argv[1], "kswapd-daemon") || !strcmp(argv[1], "kswapd-stall") ||
			 repeat_mode(argv[1]))
			run_bg_policy(ready[0], resume[1], !strcmp(argv[1], "kswapd-stall"),
				      repeat_mode(argv[1]));
		else
			run_background(ready[0], resume[1], !strcmp(argv[1], "kswapd-wide") ? 145 : 130);
		signal_fd(resume[1]);
		return !join(pid);
	}
	if (!strcmp(argv[1], "charge")) {
		set_control(CG "memory.swap.max", "0");
		unsigned long before = counter(CG "memory.stat", "pgsteal");
		set_control(CG "memory.max", "35651584");
		check(counter(CG "memory.stat", "pgsteal") == before, "setup reclaimed");
		signal_fd(resume[1]);
		await_fd(ready[0]);
	} else {
		set_control(CG "memory.max", (!strcmp(argv[1], "bulk-exhaust") || !strcmp(argv[1], "bulk-stale") || !strcmp(argv[1], "bulk-locked")) ? "27262976" : "31457280");
		check(counter(CG "memory.stat", "file") <= 31457280, "limit");
	}
	set_control(CG "memory.max", "max");
	signal_fd(resume[1]);
	return !join(pid);
}
