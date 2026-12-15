// SPDX-License-Identifier: GPL-2.0
/* Guest-only x86 DMA32 pressure driver. */
#include <sys/resource.h>
#include "pressure-repeat.h"

struct zone_sample {
	long free, min, low, high, managed;
};

static struct zone_sample sample_zone(void)
{
	struct zone_sample z = {};
	char line[512], name[32];
	FILE *f = fopen("/proc/zoneinfo", "r");
	int in_zone = 0;

	check(f != NULL, "zoneinfo");
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "Node 0, zone %31s", name) == 1) {
			if (in_zone)
				break;
			in_zone = !strcmp(name, "DMA32");
		}
		if (in_zone) {
			sscanf(line, " pages free %ld", &z.free);
			sscanf(line, " min %ld", &z.min);
			sscanf(line, " low %ld", &z.low);
			sscanf(line, " high %ld", &z.high);
			sscanf(line, " managed %ld", &z.managed);
		}
	}
	fclose(f);
	check(z.managed > 100000 && z.managed < 200000 && z.min > 0 && z.high > z.low, "DMA32");
	return z;
}

static void run_zone(int ready, int resume, unsigned scale, unsigned wave, int fixed_pcp)
{
	struct bg_snapshot s0, s1;
	unsigned long initial = wave ? counter(CG "memory.stat", "pgsteal") : 0;
	const size_t cap = 736UL << 20;
	struct rlimit lim = {cap, cap};
	unsigned long direct = counter("/proc/vmstat", "pgscan_direct");
	unsigned long bg = counter("/proc/vmstat", "pgscan_kswapd");
	size_t used = 0;
	struct zone_sample z;
	char cmdline[1024];
	FILE *f = fopen("/proc/cmdline", "r");

	check(f && fgets(cmdline, sizeof(cmdline), f) && strstr(cmdline, "upager_pressure_guest=1")
	      && !access("/kswapd", F_OK), "guest only");
	fclose(f);
	if (fixed_pcp) {
		const char *path = "/proc/sys/vm/percpu_pagelist_high_fraction";
		unsigned value;
		FILE *knob;

		set_control(path, "512");
		knob = fopen(path, "r");
		check(knob && fscanf(knob, "%u", &value) == 1 && value == 512, "pcp");
		fclose(knob);
		printf("ZONE_PCP wave=%u fraction=%u\n", wave, value);
	}
	set_control("/proc/sys/vm/swappiness", "0");
	set_control("/proc/sys/vm/min_free_kbytes", "4096");
	set_control("/proc/sys/vm/watermark_scale_factor", "10");
	check(!setrlimit(RLIMIT_MEMLOCK, &lim), "memlock");
	unsigned char *fill = mmap(NULL, cap, PROT_READ | PROT_WRITE,
				   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	check(fill != MAP_FAILED, "filler");
	for (;;) {
		z = sample_zone();
		long delta = z.free - (z.min + z.managed * 130 / 10000 - 384);
		if (delta <= 64)
			break;
		long batch = delta > 4096 ? 1024 : 64;
		size_t step = (delta > batch ? batch : delta) * PAGE;
		check(used + step + 64 * PAGE < cap, "filler cap");
		memset(fill + used, 1, step);
		check(!mlock(fill + used, step), "lock filler");
		used += step;
	}
	printf("PRE free=%ld min=%ld low=%ld high=%ld managed=%ld bg=%lu direct=%lu used=%zu\n",
	       z.free,z.min,z.low,z.high,z.managed,counter("/proc/vmstat", "pgscan_kswapd")-bg,
	       counter("/proc/vmstat", "pgscan_direct")-direct,used);
	fflush(stdout);
	check(z.free > z.min + 1536 && bg == counter("/proc/vmstat", "pgscan_kswapd")
	      && direct == counter("/proc/vmstat", "pgscan_direct"), "setup reclaim");
	signal_fd(resume);
	await_fd(ready);
	check(bg == counter("/proc/vmstat", "pgscan_kswapd") &&
	      direct == counter("/proc/vmstat", "pgscan_direct"), "pre-trigger reclaim");
	if (wave)
		bg_sample(&s0);
	z = sample_zone();
	long start = z.free;
	/* The external daemon series uses a separately recorded, larger
	 * watermark gap. Keep the filler target and original controls fixed. */
	set_control("/proc/sys/vm/watermark_scale_factor", scale == 145 ? "145" : "130");
	z = sample_zone();
	printf("ZONE start=%ld min=%ld low=%ld high=%ld managed=%ld scale=%u\n",
	       start, z.min, z.low, z.high, z.managed, scale);
	fflush(stdout);
	check(start > z.min + 1536 && start < z.low && z.high - start < 8192, "trigger");
	memset(fill + used, 2, 64 * PAGE);
	unsigned long last_bg = bg, last_steal = 0;
	int stable = 0;
	for (int i = 0; i < 20; i++) {
		usleep(50000);
		z = sample_zone();
		unsigned long now = counter("/proc/vmstat", "pgscan_kswapd");
		unsigned long steal = counter(CG "memory.stat", "pgsteal");

		if (z.free >= z.high && now > bg && steal > initial && now == last_bg && steal == last_steal) {
			stable = 1;
			break;
		}
		last_bg = now;
		last_steal = steal;
	}
	if (wave)
		bg_sample(&s1);
	printf("ZONE_END free=%ld high=%ld stable=%d\n", z.free, z.high, stable);
	fflush(stdout);
	set_control("/proc/sys/vm/watermark_scale_factor", "10");
	check(!munmap(fill, cap), "unmap filler");
	if (wave) {
		bg_report(wave, 0, &s0);
		bg_report(wave, 1, &s1);
	}
	check(stable && z.free >= z.high && direct == counter("/proc/vmstat", "pgscan_direct"), "background");
}

static void run_background(int ready, int resume, unsigned scale)
{
	run_zone(ready, resume, scale, 0, 0);
}

/* Launch outside the target cgroup, before the DMA32 filler is allocated.
 * Neither the workload nor the daemon drives the pressure loop. */
static unsigned bg_counts(unsigned *retired)
{
	FILE *f = fopen("/bg.log", "r");
	char line[256];
	unsigned n = 0;

	check(f != NULL, "bg log");
	*retired = 0;
	while (fgets(line, sizeof(line), f)) {
		if (!strchr(line, '\n'))
			continue;
		if (!strncmp(line, "STAGED ", 7))
			n++;
		if (!strncmp(line, "RETIRED ", 8))
			(*retired)++;
	}
	check(*retired <= n && n - *retired <= (paired ? 2U : 1U), "queue depth");
	check(!ferror(f), "bg stages");
	fclose(f);
	return n;
}

static unsigned bg_staged(void)
{
	unsigned retired;

	return bg_counts(&retired);
}

/* Both selections must be newer than the pre-refault generation. */
static void wait_for_pair(unsigned previous)
{
	for (unsigned i = 0; i < 400; i++) {
		unsigned retired;
		unsigned n = bg_counts(&retired);

		if (retired >= previous && n == retired + 2)
			return;
		usleep(10000);
	}
	check(0, "fresh background pair");
}

static void run_bg_policy(int ready, int resume, int stall, int repeat)
{
	unsigned long bg = counter("/proc/vmstat", "pgscan_kswapd");
	unsigned long direct = counter("/proc/vmstat", "pgscan_direct");
	unsigned long direct_steal = counter("/proc/vmstat", "pgsteal_direct");
	int log = open("/bg.log", O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);

	paired = repeat >= 3;
	check(log >= 0, "bg log");
	pid_t daemon = fork();
	check(daemon >= 0, "bg fork");
	if (!daemon) {
		check(dup2(log, 1) == 1, "bg stdout");
		execl("/bin/upager-policyd", "upager-policyd", "--cgroup", CG,
		      "--policy", "random", "--background", paired ? "--prefetch" : NULL, NULL);
		_exit(127);
	}
	close(log);
	if (paired)
		wait_for_pair(0);
	else {
		for (int i = 0; i < 400 && bg_staged() < 2; i++)
			usleep(10000);
		check(bg_staged() == 2, "bg idle refresh");
	}
	if (stall) {
		int status;

		check(!kill(daemon, SIGSTOP) && waitpid(daemon, &status, WUNTRACED) == daemon &&
		      WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP, "bg pause");
		sleep(3);
		check(bg_staged() == 2, "bg paused generation");
		puts("PAUSED after=2");
	}
	check(bg == counter("/proc/vmstat", "pgscan_kswapd") &&
	      direct == counter("/proc/vmstat", "pgscan_direct") &&
	      !counter(CG "memory.stat", "pgscan") &&
	      !counter(CG "memory.stat", "pgsteal"), "bg initial counters");
	if (repeat) {
		run_zone(ready, resume, 145, 1, repeat == 2 || repeat == 4);
		signal_fd(resume);
		await_fd(ready);
		/* Leave all earlier tickets behind, even if a refresh raced refault. */
		unsigned previous = bg_staged();
		if (paired)
			wait_for_pair(previous);
		else {
			for (int i = 0; i < 400 && bg_staged() == previous; i++)
				usleep(10000);
			check(bg_staged() > previous, "repeat refresh");
		}
		run_zone(ready, resume, 145, 2, repeat == 2 || repeat == 4);
	} else {
		run_background(ready, resume, 145);
	}
	check(!kill(daemon, SIGTERM) && (!stall || !kill(daemon, SIGCONT)) &&
	      join(daemon), "stop bg policy");
	FILE *f = fopen("/bg.log", "r");
	char line[256];

	check(f != NULL, "bg report");
	while (fgets(line, sizeof(line), f))
		fputs(line, stdout);
	check(!ferror(f), "bg report read");
	fclose(f);
	printf("BG_GLOBAL scan=%lu direct=%lu direct_steal=%lu\n",
	       counter("/proc/vmstat", "pgscan_kswapd") - bg,
	       counter("/proc/vmstat", "pgscan_direct") - direct,
	       counter("/proc/vmstat", "pgsteal_direct") - direct_steal);
	fflush(stdout);
}

/* Submit a real selection for the other pressure source. It must remain
 * eligible and unused through the entire pressure interval. */
static void cross_pressure(int ready, int resume, int limit)
{
	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	int cg = open(CG, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
	int fd = ioctl(ctl, limit ? UP_PRE_BIND_BACKGROUND : UP_PRE_BIND, &cg);
	unsigned windows = limit ? UP_BG_WINDOWS : UP_PRE_WINDOWS;
	struct up_batch_offer q[UP_BG_WINDOWS];
	struct up_batch_reply r[UP_BG_WINDOWS] = {};
	struct up_pre_stats result;
	ssize_t bytes = windows * sizeof(*q);
	unsigned long bg = counter("/proc/vmstat", "pgscan_kswapd");
	unsigned long direct = counter("/proc/vmstat", "pgscan_direct");

	check(fd >= 0 && read(fd, q, bytes) == bytes, "cross snapshot");
	for (unsigned i = 0; i < windows; i++) {
		check(q[i].count == 512 && q[i].limit == 256, "cross count");
		uint64_t mask[UP_BATCH_WORDS];
		r[i].seq = q[i].seq;
		check(!up_select_batch(q[i].flags, 512, 256, UP_POLICY_RANDOM,
				       927351 + q[i].seq, mask), "cross select");
		memcpy(r[i].mask, mask, sizeof(mask));
	}
	bytes = windows * sizeof(*r);
	check(write(fd, r, bytes) == bytes, "cross submit");
	if (limit) {
		check(ioctl(fd, UP_PRE_NEXT) == -1 && errno == EOPNOTSUPP, "no background next");
		signal_fd(resume);
		await_fd(ready);
		set_control(CG "memory.max", "31457280");
		set_control(CG "memory.max", "max");
	} else {
		run_background(ready, resume, 145);
	}
	check(!ioctl(fd, UP_PRE_RETIRE, &result), "cross retire");
	check(result.selected == windows * 256 && result.selected == result.queued &&
	      !result.dropped && !result.taken && !result.direct && !result.kswapd &&
	      !result.isolated && !result.reclaimed && !result.fallback, "cross route");
	printf("CROSS limit=%d selected=%u unused=%u taken=%u expired=%u global_bg=%lu global_direct=%lu\n",
	       limit, result.selected, result.queued, result.taken, result.dropped,
	       counter("/proc/vmstat", "pgscan_kswapd") - bg,
	       counter("/proc/vmstat", "pgscan_direct") - direct);
	fflush(stdout);
	check(!close(fd) && !close(cg) && !close(ctl), "close cross");
}
