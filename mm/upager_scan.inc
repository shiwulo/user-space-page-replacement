// SPDX-License-Identifier: GPL-2.0
/* One boot, one bounded snapshot. No allocation, printk, locks or daemon
 * dependency in reclaim. Only the debugfs reader formats published entries.
 * In path mode each scan iteration owns a slot until it publishes r->seq.
 * Helpers get NULL for other modes and for the separate run_eviction() path.
 */
struct up_scan_path {
	const char *caller, *reason;
	int swappiness, abort, rotate, chosen, type, tier, tier2;
	int raw, advanced, forced;
	unsigned int sort_calls, sorted_folios, sorted, isolated, skipped;
};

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
static struct up_scan_path up_scan_paths[ARRAY_SIZE(up_scans)];
static atomic64_t up_scan_attempts = ATOMIC64_INIT(0);
static unsigned int up_scan_capacity __ro_after_init;
static bool up_scan_detailed __ro_after_init;

static int __init up_scan_setup(char *arg)
{
	if (!strcmp(arg, "on") || !strcmp(arg, "drop") || !strcmp(arg, "path")) {
		up_scan_detailed = !strcmp(arg, "path");
		up_scan_capacity = !strcmp(arg, "drop") ? 1 : ARRAY_SIZE(up_scans);
		static_branch_enable(&up_scan_enabled);
	}
	return 1;
}
__setup("upager_scan=", up_scan_setup);

/* Reserve before the first call, leaving all page counts at their initial
 * zero. -1 distinguishes an uncalled helper from a false or zero return.
 */
static struct up_scan_path *up_scan_begin(const char *caller, int swappiness)
{
	u64 idx = atomic64_fetch_inc_relaxed(&up_scan_attempts);
	struct up_scan_path *p;

	if (idx >= up_scan_capacity)
		return NULL;
	p = &up_scan_paths[idx];
	p->caller = caller;
	p->swappiness = swappiness;
	p->abort = p->rotate = p->chosen = -1;
	p->type = p->tier = p->tier2 = -1;
	p->raw = p->advanced = p->forced = -1;
	return p;
}

static noinline void up_scan_publish(struct lruvec *lruvec, struct scan_control *sc,
				     long budget, int progress, unsigned long scanned,
				     unsigned long before, const char *stop,
				     struct up_scan_path *path)
{
	struct mem_cgroup *memcg = lruvec_memcg(lruvec);
	u64 idx;
	struct up_scan_record *r;

	if (up_scan_detailed) {
		if (!path)
			return;
		idx = path - up_scan_paths;
	} else {
		idx = atomic64_fetch_inc_relaxed(&up_scan_attempts);
		if (idx >= up_scan_capacity)
			return;
	}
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
	r->stop = stop ?: "continue";
	/* Publish the final detailed iteration only with the rotation result. */
	if (!path || !stop)
		smp_store_release(&r->seq, idx + 1);
}

static void up_scan_return(struct up_scan_path *path, bool rotate)
{
	unsigned int i = path - up_scan_paths;

	path->rotate = rotate;
	smp_store_release(&up_scans[i].seq, (u64)i + 1);
}

/* seq_file can repeat ->show() while growing its buffer. Only dump once,
 * after a complete, acquired snapshot, and keep the kernel log bounded.
 */
static void up_scan_log(unsigned int records)
{
	static atomic_t logged = ATOMIC_INIT(0);
	unsigned int i, limit = min(records, 128U);

	/* A first visit to each of 8192 single-page VMAs can defer eviction.
	 * In this opt-in test, include the second pass within the same array.
	 */
	if (static_branch_unlikely(&up_flow_enabled))
		limit = min_t(unsigned int, records, ARRAY_SIZE(up_scans));
	if (atomic_xchg(&logged, 1))
		return;
	for (i = 0; i < limit; i++) {
		const struct up_scan_record *r = &up_scans[i];
		const struct up_scan_path *p = &up_scan_paths[i];

		pr_info("UP_SCAN_PATH seq=%u caller=%s reason=%s swappiness=%d "
			"get_nr_to_scan=%ld evict_folios=%d should_abort_scan=%d "
			"try_to_shrink_lruvec=%d up_choose=%d get_type_to_scan=%d "
			"get_tier_idx=%d tier2=%d sort_folio=%u sorted=%u "
			"isolate_folio=%u isolated=%u skipped=%u raw=%d advanced=%d forced=%d\n",
			i + 1, p->caller, p->reason, p->swappiness, r->budget,
			r->budget > 0 ? r->progress : -1, p->abort, p->rotate,
			p->chosen, p->type, p->tier, p->tier2, p->sort_calls, p->sorted,
			p->sort_calls - p->sorted_folios, p->isolated, p->skipped,
			p->raw, p->advanced, p->forced);
	}
	pr_info("UP_SCAN_PATH_TOTAL records=%u omitted=%u\n", limit, records - limit);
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
	if (up_scan_detailed && records == n && !seq_has_overflowed(m))
		up_scan_log(records);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(up_scan);
#endif
