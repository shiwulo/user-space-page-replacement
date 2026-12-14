// SPDX-License-Identifier: GPL-2.0
/* Guest-only x86 DMA32 pressure driver. */
#include <sys/resource.h>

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

static void run_background(int ready, int resume)
{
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
	z = sample_zone();
	long start = z.free;
	set_control("/proc/sys/vm/watermark_scale_factor", "130");
	z = sample_zone();
	printf("ZONE start=%ld min=%ld low=%ld high=%ld managed=%ld\n",
	       start, z.min, z.low, z.high, z.managed);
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

		if (z.free >= z.high && now > bg && steal && now == last_bg && steal == last_steal) {
			stable = 1;
			break;
		}
		last_bg = now;
		last_steal = steal;
	}
	printf("ZONE_END free=%ld high=%ld stable=%d\n", z.free, z.high, stable);
	fflush(stdout);
	set_control("/proc/sys/vm/watermark_scale_factor", "10");
	munmap(fill, cap);
	check(stable && z.free >= z.high && direct == counter("/proc/vmstat", "pgscan_direct"), "background");
}
