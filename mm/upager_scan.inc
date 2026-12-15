// SPDX-License-Identifier: GPL-2.0
/* One boot, one bounded snapshot. No allocation, printk, locks or daemon
 * dependency in reclaim. Only the debugfs reader formats published entries.
 */
#ifdef CONFIG_UPAGER_MGLRU
struct up_scan_record {
	u64 seq, cgid;
	unsigned long generation, scanned, reclaimed;
	long budget;
	const char *stop;
	int nid, priority, progress;
	bool proactive, max_charge, kswapd, root;
};

static DEFINE_STATIC_KEY_FALSE(up_scan_enabled);
static struct up_scan_record up_scans[256];
static atomic64_t up_scan_attempts = ATOMIC64_INIT(0);
static unsigned int up_scan_capacity __ro_after_init;

static int __init up_scan_setup(char *arg)
{
	if (!strcmp(arg, "on") || !strcmp(arg, "drop")) {
		up_scan_capacity = !strcmp(arg, "drop") ? 1 : ARRAY_SIZE(up_scans);
		static_branch_enable(&up_scan_enabled);
	}
	return 1;
}
__setup("upager_scan=", up_scan_setup);

static noinline void up_scan_publish(struct lruvec *lruvec, struct scan_control *sc,
				     long budget, int progress, unsigned long scanned,
				     unsigned long before, const char *stop)
{
	struct mem_cgroup *memcg = lruvec_memcg(lruvec);
	u64 idx = atomic64_fetch_inc_relaxed(&up_scan_attempts);
	struct up_scan_record *r;

	if (idx >= up_scan_capacity)
		return;
	r = &up_scans[idx];
	r->cgid = memcg ? cgroup_id(memcg->css.cgroup) : 0;
	r->nid = lruvec_pgdat(lruvec)->node_id;
	r->proactive = sc->proactive;
	r->max_charge = sc->max_charge;
	r->kswapd = current_is_kswapd();
	r->root = root_reclaim(sc);
	r->priority = sc->priority;
	r->generation = READ_ONCE(lruvec->lrugen.max_seq);
	r->budget = budget;
	r->progress = progress;
	r->scanned = scanned;
	r->reclaimed = sc->nr_reclaimed - before;
	r->stop = stop;
	smp_store_release(&r->seq, idx + 1);
}

static int up_scan_show(struct seq_file *m, void *unused)
{
	u64 total = atomic64_read(&up_scan_attempts);
	unsigned int i, n = min_t(u64, total, up_scan_capacity), records = 0;

	for (i = 0; i < n; i++) {
		const struct up_scan_record *r = &up_scans[i];

		if (smp_load_acquire(&r->seq) != i + 1)
			continue;
		records++;
		seq_printf(m, "UP_SCAN seq=%u cgid=%llu nid=%d proactive=%d max_charge=%d kswapd=%d root=%d priority=%d generation=%lu budget=%ld progress=%d scanned=%lu reclaimed=%lu stop=%s\n",
			   i + 1, r->cgid, r->nid, r->proactive, r->max_charge,
			   r->kswapd, r->root, r->priority, r->generation, r->budget,
			   r->progress, r->scanned, r->reclaimed, r->stop);
	}
	seq_printf(m, "UP_SCAN_TOTAL capacity=%u attempted=%llu records=%u dropped=%llu pending=%u\n",
		   up_scan_capacity, total, records, total - n, n - records);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(up_scan);
#endif
