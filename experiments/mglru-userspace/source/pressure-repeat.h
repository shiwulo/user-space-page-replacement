// SPDX-License-Identifier: GPL-2.0
#include <sched.h>
/* Serial observations only. Never feed the first result into the next load. */
static unsigned bg_counts(unsigned *retired);
static int paired;

static const char *const vm_names[] = {
	"nr_free_pages", "pgfree", "pgalloc_dma32", "pgscan_kswapd", "pgsteal_kswapd",
	"pgscan_direct", "pgsteal_direct", "pgsteal_file", "pgsteal_anon",
	"nr_slab_reclaimable", "nr_slab_unreclaimable", "nr_kernel_misc_reclaimable",
	"nr_file_pages", "nr_anon_pages", "nr_page_table_pages",
	"slabs_scanned", "kswapd_inodesteal",
};
static const char *const cg_names[] = {
	"file", "active_file", "inactive_file", "pgscan", "pgsteal",
	"pgscan_kswapd", "pgsteal_kswapd", "pgscan_direct", "pgsteal_direct",
};
#define N_KEYS(a) (sizeof(a) / sizeof((a)[0]))

struct bg_snapshot {
	unsigned long vm[N_KEYS(vm_names)], cg[N_KEYS(cg_names)];
	unsigned long free, dma32, pcp, cpu[2], threshold[2], alloc, max, oom;
	unsigned generation, retired;
};

static void snapshot_keys(const char *path, const char *const *keys, size_t n,
			  unsigned long *values, unsigned long *alloc)
{
	FILE *f = fopen(path, "r");
	char key[128];
	unsigned long v, seen = 0;

	check(f && n < 8 * sizeof(seen), path);
	while (fscanf(f, "%127s %lu", key, &v) == 2) {
		if (alloc && !strncmp(key, "pgalloc_", 8))
			*alloc += v;
		for (size_t i = 0; i < n; i++) {
			if (strcmp(key, keys[i]))
				continue;
			check(!(seen & (1UL << i)), "duplicate counter");
			seen |= 1UL << i;
			values[i] = v;
		}
	}
	check(feof(f) && !ferror(f) && seen == (1UL << n) - 1, path);
	fclose(f);
}

static void bg_sample(struct bg_snapshot *b)
{
	*b = (struct bg_snapshot){};
	b->generation = bg_counts(&b->retired);
	b->max = counter(CG "memory.events", "max");
	b->oom = counter(CG "memory.events", "oom_kill");
	snapshot_keys(CG "memory.stat", cg_names, N_KEYS(cg_names), b->cg, NULL);
	snapshot_keys("/proc/vmstat", vm_names, N_KEYS(vm_names), b->vm, &b->alloc);

	FILE *f = fopen("/proc/zoneinfo", "r");
	char line[512], name[32];
	unsigned long v;
	unsigned cpu = 2, counts = 0, thresholds = 0;
	int dma = 0;

	check(f != NULL, "zoneinfo");
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "Node 0, zone %31s", name) == 1) {
			dma = !strcmp(name, "DMA32");
			cpu = 2;
		} else if (sscanf(line, " pages free %lu", &v) == 1) {
			b->free += v;
			if (dma)
				b->dma32 = v;
		} else if (sscanf(line, " cpu: %u", &cpu) == 1) {
			check(cpu < 2, "zone cpu");
		} else if (sscanf(line, " count: %lu", &v) == 1) {
			b->pcp += v;
			if (dma) {
				check(cpu < 2 && !(counts & (1U << cpu)), "zone count");
				counts |= 1U << cpu;
				b->cpu[cpu] = v;
			}
		} else if (dma && sscanf(line, " vm stats threshold: %lu", &v) == 1) {
			check(cpu < 2 && !(thresholds & (1U << cpu)), "zone threshold");
			thresholds |= 1U << cpu;
			b->threshold[cpu] = v;
		}
	}
	check(!ferror(f) && b->dma32 && counts == 3 && thresholds == 3, "zone sample");
	fclose(f);
}

static void bg_report(unsigned wave, unsigned point, const struct bg_snapshot *b)
{
	if (paired)
		printf("ZONE_QUEUE wave=%u point=%u retired=%u\n", wave, point, b->retired);
	printf("ZONE_VM wave=%u point=%u generation=%u free=%lu dma32=%lu pcp=%lu "
	       "pcp0=%lu pcp1=%lu threshold0=%lu threshold1=%lu alloc=%lu",
	       wave, point, b->generation, b->free, b->dma32, b->pcp,
	       b->cpu[0], b->cpu[1], b->threshold[0], b->threshold[1], b->alloc);
	for (size_t i = 0; i < N_KEYS(vm_names); i++)
		printf(" %s=%lu", vm_names[i], b->vm[i]);
	printf("\nZONE_CG wave=%u point=%u max=%lu oom=%lu", wave, point, b->max, b->oom);
	for (size_t i = 0; i < N_KEYS(cg_names); i++)
		printf(" %s=%lu", cg_names[i], b->cg[i]);
	putchar('\n');
	fflush(stdout);
}

/* The child refaults the exact same file before the next cold snapshot. */
static int repeat_workload(unsigned char *data, int ready, int resume)
{
	const unsigned pages = 8192, len = pages * PAGE;

	for (unsigned wave = 1; wave <= 2; wave++) {
		if (wave == 2)
			check(!madvise(data, len, MADV_COLD), "repeat cold");
		/* Drain per-CPU deactivations queued by the preceding full pass. */
		check(!madvise(data, PAGE, MADV_COLD), "repeat drain");
		for (int i = 0; i < 60 && counter(CG "memory.stat", "inactive_file") != len; i++)
			usleep(50000);
		if (counter(CG "memory.stat", "inactive_file") != len)
			fprintf(stderr, "baseline wave=%u resident=%u file=%lu inactive=%lu active=%lu\n",
				wave, (unsigned)resident(data, pages), counter(CG "memory.stat", "file"),
				counter(CG "memory.stat", "inactive_file"), counter(CG "memory.stat", "active_file"));
		check(resident(data, pages) == pages && counter(CG "memory.stat", "file") == len &&
		      counter(CG "memory.stat", "inactive_file") == len &&
		      !counter(CG "memory.stat", "active_file"), "repeat baseline");
		signal_fd(ready);
		await_fd(resume);
		signal_fd(ready);
		await_fd(resume);
		unsigned missing = pages - resident(data, pages);

		for (unsigned i = 0; i < len; i++)
			if (data[i] != tag(i))
				return 4;
		printf("BG_READ wave=%u absent=%u data_ok=1\n", wave, missing);
		fflush(stdout);
	}
	return 0;
}
