// SPDX-License-Identifier: GPL-2.0
/* Include after value() in mix-fixture.c. The caller owns the daemon and sleeping worker. */
#ifndef UPAGER_QUOTA_ZONE_H
#define UPAGER_QUOTA_ZONE_H
#include "zone-driver.h"

static const char *const zone_knobs[] = {
	"/proc/sys/vm/swappiness", "/proc/sys/vm/min_free_kbytes",
	"/proc/sys/vm/watermark_scale_factor", "/proc/sys/vm/percpu_pagelist_high_fraction",
};
static const char *const zone_vm_keys[] = {
	"pgscan_kswapd", "pgsteal_kswapd", "pgscan_direct", "pgsteal_direct",
	"pgsteal_file", "pgsteal_anon",
};
static const char *const zone_cg_keys[] = {
	"pgscan", "pgsteal", "pgscan_kswapd", "pgsteal_kswapd",
	"pgscan_direct", "pgsteal_direct", "pgrefill", "pgdeactivate",
};
#define ZONE_COUNT(a) (sizeof(a) / sizeof((a)[0]))
struct quota_zone_point {
	unsigned long vm[ZONE_COUNT(zone_vm_keys)], cg[ZONE_COUNT(zone_cg_keys)];
	unsigned long max, oom, killed;
};
static struct zone_driver quota_driver;
static struct rlimit zone_old_limit;
static unsigned long zone_old[ZONE_COUNT(zone_knobs)];

static void zone_keys(const char *path, const char *const *keys, size_t n, unsigned long *out)
{
	FILE *f = fopen(path, "r");
	char key[128];
	unsigned long v, seen = 0;

	check(f && n < sizeof(seen) * 8, path);
	while (fscanf(f, "%127s %lu", key, &v) == 2) {
		for (size_t i = 0; i < n; i++) {
			if (strcmp(key, keys[i]))
				continue;
			check(!(seen & (1UL << i)), "duplicate zone key");
			seen |= 1UL << i;
			out[i] = v;
		}
	}
	check(feof(f) && !ferror(f) && seen == (1UL << n) - 1, path);
	fclose(f);
}

static void quota_zone_sample(struct quota_zone_point *p)
{
	p->max = counter(CG "memory.events", "max");
	p->oom = counter(CG "memory.events", "oom");
	p->killed = counter(CG "memory.events", "oom_kill");
	zone_keys(CG "memory.stat", zone_cg_keys, ZONE_COUNT(zone_cg_keys), p->cg);
	zone_keys("/proc/vmstat", zone_vm_keys, ZONE_COUNT(zone_vm_keys), p->vm);
}

static void quota_zone_report(unsigned point, const struct quota_zone_point *p)
{
	printf("ZONE_VM point=%u", point);
	for (size_t i = 0; i < ZONE_COUNT(zone_vm_keys); i++)
		printf(" %s=%lu", zone_vm_keys[i], p->vm[i]);
	printf("\nZONE_CG point=%u max=%lu oom=%lu oom_kill=%lu", point, p->max, p->oom, p->killed);
	for (size_t i = 0; i < ZONE_COUNT(zone_cg_keys); i++)
		printf(" %s=%lu", zone_cg_keys[i], p->cg[i]);
	putchar('\n');
}

static void quota_zone_control(const char *path, const char *setting)
{
	control(path, setting);
	if (!strcmp(path, zone_knobs[0])) {
		unsigned long actual = value(path);

		check(actual == 100, "swappiness");
		printf("ZONE_POLICY swappiness=%lu\n", actual);
	}
}

static void zone_prepare(unsigned wave)
{
	check(!quota_driver.fill && !getrlimit(RLIMIT_MEMLOCK, &zone_old_limit), "zone setup");
	for (size_t i = 0; i < ZONE_COUNT(zone_knobs); i++)
		zone_old[i] = value(zone_knobs[i]);
	zone_fill(&quota_driver, quota_zone_control, wave, 1, "100");
	check(value(zone_knobs[0]) == 100 && value(zone_knobs[1]) == 4096 &&
	      value(zone_knobs[2]) == 10, "zone settings");
	fflush(stdout);
}

static void zone_fire(unsigned wave)
{
	struct quota_zone_point a, b;
	struct zone_driver *d = &quota_driver;

	check(d->fill != NULL, "zone setup missing");
	/* Account for free pages returned during the idle daemon generation.
	 * Top up in bounded steps, before S0, to the same fixed target as zone_fill.
	 */
	struct zone_sample z = sample_zone();
	long target = z.min + z.managed * 130 / 10000 - 384;
	long initial = z.free;
	size_t pages = 0;

	while (z.free > target + 64 && pages < 8192) {
		size_t n = z.free - target;

		if (n > 256)
			n = 256;
		if (n > 8192 - pages)
			n = 8192 - pages;
		size_t step = n * PAGE;

		check(d->used + step + 64 * PAGE < d->cap, "zone top up bound");
		memset(d->fill + d->used, 1, step);
		check(!mlock(d->fill + d->used, step), "zone top up");
		d->used += step;
		pages += n;
		z = sample_zone();
	}
	printf("ZONE_FILL free=%ld target=%ld pages=%zu final=%ld\n", initial, target, pages, z.free);
	check(z.free <= target + 64 && z.free > z.min + 1536, "zone top up endpoint");
	quota_zone_sample(&a);
	zone_quiet(d);
	check(a.vm[0] == d->bg && a.vm[2] == d->direct &&
	      (wave == 1 ? !a.cg[0] && !a.cg[1] : a.cg[0] && a.cg[1]),
	      "unexpected reclaim before trigger");
	zone_trigger(d, control, 145, a.cg[1]);
	quota_zone_sample(&b);
	zone_release(d, control);
	for (size_t i = 0; i < ZONE_COUNT(zone_knobs); i++) {
		char buf[32];

		snprintf(buf, sizeof(buf), "%lu", zone_old[i]);
		control(zone_knobs[i], buf);
		check(value(zone_knobs[i]) == zone_old[i], "zone restore");
	}
	check(!setrlimit(RLIMIT_MEMLOCK, &zone_old_limit), "restore memlock");
	quota_zone_report(0, &a);
	quota_zone_report(1, &b);
	fflush(stdout);
	zone_verify(d);
	check(a.vm[2] == b.vm[2] && a.vm[3] == b.vm[3] &&
	      a.cg[4] == b.cg[4] && a.cg[5] == b.cg[5] &&
	      a.max == b.max && a.oom == b.oom && a.killed == b.killed &&
	      b.vm[0] > a.vm[0] && b.vm[1] > a.vm[1] &&
	      b.cg[2] > a.cg[2] && b.cg[3] > a.cg[3], "zone attribution");
}
#undef ZONE_COUNT
#endif
