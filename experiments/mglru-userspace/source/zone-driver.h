// SPDX-License-Identifier: GPL-2.0
/* DMA32 in a disposable two-vCPU guest. Keep the pressure fixed. */
#ifndef UPAGER_ZONE_DRIVER_H
#define UPAGER_ZONE_DRIVER_H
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

struct zone_driver {
	unsigned char *fill;
	size_t used, cap;
	unsigned long direct, bg;
	struct zone_sample end;
	int stable;
};

typedef void (*zone_write_fn)(const char *, const char *);

static void zone_fill(struct zone_driver *d, zone_write_fn write_knob, unsigned wave,
		      int fixed_pcp, const char *swappiness)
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
	if (fixed_pcp) {
		const char *path = "/proc/sys/vm/percpu_pagelist_high_fraction";
		unsigned value;
		FILE *knob;

		write_knob(path, "512");
		knob = fopen(path, "r");
		check(knob && fscanf(knob, "%u", &value) == 1 && value == 512, "pcp");
		fclose(knob);
		printf("ZONE_PCP wave=%u fraction=%u\n", wave, value);
	}
	write_knob("/proc/sys/vm/swappiness", swappiness);
	write_knob("/proc/sys/vm/min_free_kbytes", "4096");
	write_knob("/proc/sys/vm/watermark_scale_factor", "10");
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
	*d = (struct zone_driver){.fill = fill, .used = used, .cap = cap, .direct = direct, .bg = bg};
}

static void zone_quiet(const struct zone_driver *d)
{
	unsigned long bg = d->bg, direct = d->direct;

	check(bg == counter("/proc/vmstat", "pgscan_kswapd") &&
	      direct == counter("/proc/vmstat", "pgscan_direct"), "pre-trigger reclaim");
}

static void zone_trigger(struct zone_driver *d, zone_write_fn write_knob,
			 unsigned scale, unsigned long initial)
{
	struct zone_sample z;
	unsigned long bg = d->bg;
	unsigned char *fill = d->fill;
	size_t used = d->used;

	z = sample_zone();
	long start = z.free;
	/* The external daemon series uses a separately recorded, larger
	 * watermark gap. Keep the filler target and original controls fixed. */
	write_knob("/proc/sys/vm/watermark_scale_factor", scale == 145 ? "145" : "130");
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
	d->end = z;
	d->stable = stable;
}

static void zone_release(struct zone_driver *d, zone_write_fn write_knob)
{
	struct zone_sample z = d->end;
	int stable = d->stable;
	unsigned char *fill = d->fill;
	size_t cap = d->cap;

	printf("ZONE_END free=%ld high=%ld stable=%d\n", z.free, z.high, stable);
	fflush(stdout);
	write_knob("/proc/sys/vm/watermark_scale_factor", "10");
	check(!munmap(fill, cap), "unmap filler");
	d->fill = NULL;
}

static void zone_verify(const struct zone_driver *d)
{
	check(d->stable && d->end.free >= d->end.high &&
	      d->direct == counter("/proc/vmstat", "pgscan_direct"), "background");
}
#endif
