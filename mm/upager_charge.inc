// SPDX-License-Identifier: GPL-2.0
/* One immutable batch per ring. No folio or mm_users reference is held
 * between ARM and a matching charge. The charge is by the owner mm itself.
 * No direct reclaim path waits on the daemon or takes the region mutex.
 */
struct ub_ring_job {
	unsigned long expires;
	unsigned int scanned;
	struct up_mglru_apply req;
	struct up_mglru_result result;
	struct ub_capture cap;
	struct ub_unmap target[UP_MGLRU_BATCH];
	bool active[UP_MGLRU_BATCH];
};

/* Weak references. Final release removes the entry under the same lock
 * before freeing any of its backing data. A running batch owns a file ref.
 */
static DEFINE_SPINLOCK(ub_job_lock);
static struct file *ub_armed[8];
static unsigned int ub_nr_armed;

static void ub_ring_drop(unsigned int i)
{
	lockdep_assert_held(&ub_job_lock);
	ub_armed[i] = NULL;
	WRITE_ONCE(ub_nr_armed, ub_nr_armed - 1);
}

static void ub_ring_unpublish(struct ub_ring *b)
{
	unsigned int i;

	spin_lock(&ub_job_lock);
	for (i = 0; i < ARRAY_SIZE(ub_armed); i++)
		if (ub_armed[i] && ub_armed[i]->private_data == b)
			ub_ring_drop(i);
	spin_unlock(&ub_job_lock);
}

static int ub_ring_arm(struct file *file, u32 free, u32 posted)
{
	struct ub_ring *b = file->private_data;
	struct ub_mglru_scope *s = b->scope;
	struct ub_ring_job *j = b->job;
	u32 head = b->cq->sq_head;
	unsigned long flags;
	unsigned int i, pos = ARRAY_SIZE(ub_armed);
	int rc;

	if (!posted)
		return -EAGAIN;
	if (!free)
		return ub_ring_overflow(b);
	if (lru_gen_enabled())
		return -EOPNOTSUPP;
	/* A previous completion may have beaten its delayed timeout. */
	cancel_delayed_work_sync(&b->timeout);
	memset(j, 0, sizeof(*j));
	memcpy(&j->req, &b->sq->cmd[head & (UP_RING_SQ_SIZE - 1)], sizeof(j->req));
	barrier();
	rc = ub_mglru_validate(s, &j->req);
	if (rc)
		return rc;
	for (i = 0; i < j->req.count; i++) {
		u16 slot = j->req.slot[i];

		if (slot < UP_MGLRU_PAGES)
			return -EOPNOTSUPP;
		j->target[i].mm = s->region->mm;
		j->target[i].stale = &s->stale;
		j->target[i].addr = s->region->file_start +
			((unsigned long)(slot - UP_MGLRU_PAGES) << PAGE_SHIFT);
	}
	j->result.seq = j->req.seq;
	j->result.count = j->req.count;
	j->cap.count = j->req.count;
	j->cap.exact = j->target;
	j->expires = jiffies + 10 * HZ;

	spin_lock(&ub_job_lock);
	for (i = 0; i < ARRAY_SIZE(ub_armed); i++) {
		struct ub_ring *other;

		if (!ub_armed[i]) {
			pos = i;
			continue;
		}
		other = ub_armed[i]->private_data;
		if (other->scope->region->mm == s->region->mm &&
		    other->scope->nid == s->nid) {
			rc = -EBUSY;
			goto out;
		}
	}
	if (pos == ARRAY_SIZE(ub_armed)) {
		rc = -EBUSY;
		goto out;
	}

	spin_lock_irqsave(&s->change_lock, flags);
	if (s->invalidating || READ_ONCE(s->stale) || s->generation != b->generation) {
		rc = -ESTALE;
	} else {
		s->ready = 0;
		WRITE_ONCE(b->phase, UB_JOB_ARMED);
		ub_armed[pos] = file;
		WRITE_ONCE(ub_nr_armed, ub_nr_armed + 1);
		smp_store_release(&b->cq->sq_head, head + 1);
	}
	spin_unlock_irqrestore(&s->change_lock, flags);
out:
	spin_unlock(&ub_job_lock);
	if (!rc)
		schedule_delayed_work(&b->timeout, 10 * HZ);
	return rc;
}

/* The ARM ioctl reserved this completion slot. A second producer cannot
 * write the CQ until the release store to phase below.
 */
static void ub_ring_complete(struct ub_ring *b, int status)
{
	struct ub_ring_job *j = b->job;
	struct up_mglru_result *res = &j->result;
	struct ub_mglru_scope *s = b->scope;
	u32 tail = b->cq->tail;
	struct up_ring_event *e;
	unsigned long flags;

	e = ub_ring_event(b, tail, res->seq, UP_RING_DONE);
	e->done.status = status;
	e->done.count = res->count;
	if (!status) {
		e->done.isolated = res->isolated;
		e->done.pageout = res->pageout;
		e->done.reclaimed = res->reclaimed;
		e->done.recent = res->recent;
	}
	spin_lock_irqsave(&s->change_lock, flags);
	smp_store_release(&b->cq->tail, tail + 1);
	smp_store_release(&b->phase, UB_JOB_IDLE);
	spin_unlock_irqrestore(&s->change_lock, flags);
	wake_up_interruptible_poll(&s->changed, EPOLLIN | EPOLLRDNORM |
					       EPOLLOUT | EPOLLWRNORM);
}

/* Readers of the CQ tail can immediately issue a new ioctl. Pair the
 * busy check with publication of both tail and phase by complete().
 */
static enum ub_job_phase ub_ring_phase(struct ub_ring *b)
{
	enum ub_job_phase phase;
	unsigned long flags;

	spin_lock_irqsave(&b->scope->change_lock, flags);
	phase = READ_ONCE(b->phase);
	spin_unlock_irqrestore(&b->scope->change_lock, flags);
	return phase;
}

static int ub_ring_stop(struct ub_ring *b, int status)
{
	unsigned int i;
	int rc;

	spin_lock(&ub_job_lock);
	rc = ub_ring_phase(b) == UB_JOB_RUNNING ? -EBUSY : -ENOENT;
	for (i = 0; i < ARRAY_SIZE(ub_armed); i++) {
		if (ub_armed[i] && ub_armed[i]->private_data == b) {
			ub_ring_drop(i);
			WRITE_ONCE(b->phase, UB_JOB_RUNNING);
			rc = 0;
			break;
		}
	}
	spin_unlock(&ub_job_lock);
	if (!rc)
		ub_ring_complete(b, status);
	return rc;
}

static int ub_ring_cancel(struct ub_ring *b)
{
	return ub_ring_stop(b, -ECANCELED);
}

/* Final release cancels this work synchronously before freeing the ring.
 * Claiming, cancellation and expiration all compete for one registry slot.
 */
static void ub_ring_expire(struct work_struct *work)
{
	struct ub_ring *b = container_of(to_delayed_work(work), struct ub_ring, timeout);

	ub_ring_stop(b, -ETIMEDOUT);
}

static struct file *ub_ring_take(struct lruvec *lv)
{
	struct file *file = NULL;
	unsigned int i;

	if (!spin_trylock(&ub_job_lock))
		return NULL;
	for (i = 0; i < ARRAY_SIZE(ub_armed); i++) {
		struct ub_ring *b;
		struct ub_mglru_scope *s;

		if (!ub_armed[i])
			continue;
		b = ub_armed[i]->private_data;
		s = b->scope;
		if (s->region->mm != current->mm || s->memcg != lruvec_memcg(lv) ||
		    s->nid != lruvec_pgdat(lv)->node_id)
			continue;
		file = get_file_active(&ub_armed[i]);
		if (file) {
			WRITE_ONCE(b->phase, UB_JOB_RUNNING);
			ub_ring_drop(i);
		}
		break;
	}
	spin_unlock(&ub_job_lock);
	return file;
}

/* Read one ordinary file PTE. Never fault or wait behind its writer.
 * Drop the PTL before taking any LRU lock. mmap_read_trylock is held.
 */
static struct folio *ub_ring_lookup(struct vm_area_struct *vma, unsigned long addr,
				    u64 phys, bool *recent)
{
	struct mm_struct *mm = vma->vm_mm;
	pmd_t *pmd = mm_find_pmd(mm, addr), pmdval;
	struct folio *folio = NULL;
	struct page *page;
	spinlock_t *ptl;
	pte_t *ptep, pte;

	if (!pmd || pmd_leaf(pmdp_get_lockless(pmd)))
		return NULL;
	ptep = pte_offset_map_rw_nolock(mm, pmd, addr, &pmdval, &ptl);
	if (!ptep)
		return NULL;
	if (!spin_trylock(ptl)) {
		pte_unmap(ptep);
		return NULL;
	}
	if (!pmd_same(pmdval, pmdp_get_lockless(pmd)))
		goto out;
	pte = ptep_get(ptep);
	if (!pte_present(pte) || pte_dirty(pte) || pte_write(pte))
		goto out;
	if (pte_young(pte)) {
		*recent = true;
		goto out;
	}
	page = vm_normal_page(vma, addr, pte);
	if (!page || page_to_phys(page) != phys)
		goto out;
	folio = page_folio(page);
	if (folio_test_large(folio) || folio_test_anon(folio) || !folio_try_get(folio))
		folio = NULL;
out:
	pte_unmap_unlock(ptep, ptl);
	return folio;
}

static int ub_charge_isolate(struct ub_ring *b, struct scan_control *sc, struct list_head *list)
{
	struct ub_ring_job *j = b->job;
	struct ub_mglru_scope *s = b->scope;
	struct vm_area_struct *vmas[2];
	struct mm_struct *mm = current->mm;
	unsigned int i;
	int rc = -ESTALE;

	if (time_after_eq(jiffies, j->expires))
		return -ETIMEDOUT;
	if (!mmap_read_trylock(mm))
		return -EAGAIN;
	if (!ub_mglru_current(s) || !ub_mglru_ranges(s->region, vmas) ||
	    READ_ONCE(s->generation) != b->generation)
		goto out;
	for (i = 0; i < j->req.count; i++) {
		u16 slot = j->req.slot[i];
		bool recent = false;

		j->cap.original[i] = ub_ring_lookup(vmas[1], j->target[i].addr,
						    b->last->phys[slot], &recent);
		if (recent)
			j->result.recent |= BIT(i);
	}
	if (!ub_mglru_current(s) || READ_ONCE(s->generation) != b->generation)
		goto out;
	rc = 0;
	for (i = 0; i < j->req.count; i++) {
		struct folio *f = j->cap.original[i];

		if (!f)
			continue;
		j->scanned++;
		if (ub_mglru_isolate(s, f, j->req.slot[i], sc, list, &j->active[i]))
			j->result.isolated |= BIT(i);
	}
out:
	mmap_read_unlock(mm);
	for (i = 0; i < j->req.count; i++) {
		if (j->cap.original[i])
			folio_put(j->cap.original[i]);
		if (!(j->result.isolated & BIT(i)))
			j->cap.original[i] = NULL;
	}
	return rc;
}

/* Return only frees attributable to the submitted file positions. Account
 * them in the caller's real direct-reclaim window, including putbacks.
 */
static noinline unsigned long ub_ring_charge(struct lruvec *lv, struct scan_control *sc)
{
	struct pglist_data *pgdat = lruvec_pgdat(lv);
	struct mem_cgroup *memcg = lruvec_memcg(lv);
	struct reclaim_stat stat;
	struct ub_ring_job *j;
	struct ub_ring *b;
	struct file *file;
	unsigned int i, taken, scanned, freed = 0;
	LIST_HEAD(list);
	int rc;

	if (!READ_ONCE(ub_nr_armed) || sc->target_mem_cgroup != memcg ||
	    !current->mm || current_is_kswapd() || sc->proactive ||
	    !sc->may_unmap || !(sc->gfp_mask & __GFP_FS) || fatal_signal_pending(current))
		return 0;
	file = ub_ring_take(lv);
	if (!file)
		return 0;
	b = file->private_data;
	j = b->job;
	rc = too_many_isolated(pgdat, true, sc) ? -EAGAIN :
		ub_charge_isolate(b, sc, &list);
	if (rc)
		goto finish;

	/* Count live folios presented to the LRU isolation check. A
	 * missing PTE, a contended PTL, or a new access isn't an LRU scan.
	 */
	scanned = j->scanned;
	taken = hweight32(j->result.isolated);
	mod_node_page_state(pgdat, NR_ISOLATED_FILE, taken);
	count_memcg_events(memcg, PGSCAN_DIRECT, scanned);
	count_vm_events(PGSCAN_FILE, scanned);
	if (!taken)
		goto finish;

	__shrink_folio_list(&list, pgdat, sc, &stat, true, memcg, &j->cap);
	while (!list_empty(&list)) {
		struct folio *f = lru_to_folio(&list);

		list_del(&f->lru);
		for (i = 0; i < j->req.count; i++)
			if (j->cap.original[i] == f && j->active[i])
				folio_set_active(f);
		folio_putback_lru(f);
	}
	for (i = 0; i < j->req.count; i++)
		if (j->target[i].recent)
			j->result.recent |= BIT(i);
	j->result.reclaimed = j->cap.reclaimed;
	j->result.pageout = j->cap.sent;
	freed = hweight32(j->result.reclaimed);
	mod_node_page_state(pgdat, NR_ISOLATED_FILE, -(long)taken);
	count_memcg_events(memcg, PGSTEAL_DIRECT, freed);
	count_vm_events(PGSTEAL_FILE, freed);
	spin_lock_irq(&lv->lru_lock);
	lru_note_cost_unlock_irq(lv, true, stat.nr_pageout, scanned - freed);
	sc->nr.dirty += stat.nr_dirty;
	sc->nr.congested += stat.nr_congested;
	sc->nr.unqueued_dirty += stat.nr_unqueued_dirty;
	sc->nr.writeback += stat.nr_writeback;
	sc->nr.immediate += stat.nr_immediate;
	sc->nr.taken += taken;
	sc->nr.file_taken += taken;
finish:
	ub_ring_complete(b, rc);
	fput(file);
	return freed;
}
