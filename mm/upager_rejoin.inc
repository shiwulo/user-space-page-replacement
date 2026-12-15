/* SPDX-License-Identifier: GPL-2.0 */
/* One best-effort deferred request across all rings. Static storage
 * bounds memory and a positive delay limits the rate of CPU scans.
 * The submitter copies only published file offsets and takes independent
 * file and css references. No worker uses the ring, owner mm or region.
 */
struct ub_rejoin {
	struct ub_rejoin_filter filter;
	struct file *file;
	DECLARE_BITMAP(moved, UP_MGLRU_PAGES);
	unsigned int count;
	struct ub_rejoin_stats stats;
	u64 seq, id, started;
	bool trace;
};

static struct ub_rejoin ub_deferred;
static atomic_t ub_rejoin_busy = ATOMIC_INIT(0);

static void ub_rejoin_log(struct ub_rejoin *j, bool finish)
{
	const unsigned long *bits = finish ? j->moved : j->filter.missing;
	u64 cgid = cgroup_id(j->filter.memcg->css.cgroup);
	char slots[UP_MGLRU_BATCH * 6 + 1] = "-";
	unsigned int i, pos = 0;

	/* Bounded diagnostic payload, even for a full 8192-page region. */
	if (j->count <= UP_MGLRU_BATCH)
		for_each_set_bit(i, bits, UP_MGLRU_PAGES)
			pos += scnprintf(slots + pos, sizeof(slots) - pos,
					 "%s%u", pos ? "," : "", i);
	if (!finish)
		pr_info("UP_REJOIN start id=%llu cgid=%llu seq=%llu missing=%u slots=%s\n",
			j->id, cgid, j->seq, j->count, slots);
	else
		pr_info("UP_REJOIN finish id=%llu cgid=%llu seq=%llu moved=%u batches=%u last_cpu=%d kept=%u elapsed_ns=%llu slots=%s\n",
			j->id, cgid, j->seq, bitmap_weight(j->moved, UP_MGLRU_PAGES),
			j->stats.batches, j->stats.last_cpu, j->stats.kept,
			ktime_get_ns() - j->started, slots);
}

static void ub_rejoin_put(struct ub_rejoin *j)
{
	fput(j->file);
	css_put(&j->filter.memcg->css);
	atomic_set_release(&ub_rejoin_busy, 0);
}

/* The coordinator flushes each item before dispatching the next one.
 * Only the worker on the local CPU can examine its folio batch.
 */
static noinline void ub_rejoin_cpu(struct work_struct *work)
{
	static bool traced;
	struct ub_rejoin *j = &ub_deferred;

	if (upager_lru_rejoin_local(&j->filter, j->moved, &j->stats,
				    j->trace && !traced) && j->trace)
		traced = true;
}

static void ub_rejoin_run(struct work_struct *work)
{
	struct ub_rejoin *j = &ub_deferred;
	struct work_struct local;
	unsigned int cpu;

	INIT_WORK_ONSTACK(&local, ub_rejoin_cpu);
	for_each_online_cpu(cpu) {
		bool queued;

		if (!upager_lru_add_pending(cpu))
			continue;
		/* Do not hold the hotplug lock across a workqueue wait.
		 * A migrating worker always examines its actual local CPU.
		 */
		cpus_read_lock();
		queued = cpu_online(cpu) && queue_work_on(cpu, mm_percpu_wq, &local);
		cpus_read_unlock();
		if (!queued)
			continue;
		flush_work(&local);
		if (bitmap_equal(j->filter.missing, j->moved, UP_MGLRU_PAGES))
			break;
	}
	destroy_work_on_stack(&local);
	if (j->trace)
		ub_rejoin_log(j, true);
	ub_rejoin_put(j);
}

static DECLARE_DELAYED_WORK(ub_rejoin_work, ub_rejoin_run);

static bool ub_rejoin_prepare(struct ub_ring *b)
{
	struct ub_mglru_scope *s = b->scope;
	struct ub_region *r = s->region;
	struct ub_rejoin *j = &ub_deferred;

	lockdep_assert_held(&r->lock);
	if (!r->mapping_file || !b->last->pages[1] ||
	    atomic_cmpxchg_acquire(&ub_rejoin_busy, 0, 1))
		return false;
	j->file = get_file(r->mapping_file);
	j->filter.mapping = j->file->f_mapping;
	j->filter.first = r->file_index;
	css_get(&s->memcg->css);
	j->filter.memcg = s->memcg;
	j->filter.nid = s->nid;
	bitmap_copy(j->filter.missing, s->waiting_file, UP_MGLRU_PAGES);
	bitmap_zero(j->moved, UP_MGLRU_PAGES);
	j->count = s->waiting_count;
	j->seq = b->last->seq;
	j->stats = (struct ub_rejoin_stats){ .last_cpu = -1 };
	j->id++;
	j->trace = static_branch_unlikely(&ub_trace_inventory) && j->id <= 16;
	return true;
}

static void ub_rejoin_submit(void)
{
	struct ub_rejoin *j = &ub_deferred;

	j->started = ktime_get_ns();
	if (j->trace)
		ub_rejoin_log(j, false);
	if (!queue_delayed_work(system_unbound_wq, &ub_rejoin_work,
				msecs_to_jiffies(50)))
		ub_rejoin_put(j);
}
