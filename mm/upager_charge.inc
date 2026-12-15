// SPDX-License-Identifier: GPL-2.0
/* One submission per ring, immutable once claimed. No folio or mm_users reference is held
 * between ARM and a matching reclaim. Direct charges use the owner mm,
 * kswapd takes a temporary mm_users reference. Neither waits on the
 * daemon or takes the region mutex in reclaim.
 */
/* A file run keeps one registry slot across all claims. nr == 0 for
 * the original single-command operations. Only values survive a claim.
 */
struct ub_file_run {
	/* Retain consumed slots too. A replacement cannot recycle them. */
	struct up_mglru_apply cmd[UP_RING_FILE_RUN_MAX];
	unsigned int nr, index, registry;
	u16 spare;
	bool expired;
};

struct ub_ring_job {
	unsigned long expires;
	bool anon, background, paired;
	u16 file_spare;
	/* In a pair run.nr stays zero. Only cmd[0] holds the file backup. */
	struct up_mglru_result first;
	struct ub_file_run run;
	struct up_mglru_apply req;
	unsigned int scanned;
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

/* Validate the entire submission before touching either shared index.
 * A racing SQ producer cannot change a request after its private copy.
 */
static int ub_ring_snapshot(struct ub_ring *b, u32 head, u32 nr)
{
	struct ub_ring_job *j = b->job;
	unsigned int i, k, n;
	int rc;

	for (n = 0; n < nr; n++) {
		struct up_mglru_apply *req = j->run.nr ? &j->run.cmd[n] : &j->req;

		memcpy(req, &b->sq->cmd[(head + n) & (UP_RING_SQ_SIZE - 1)], sizeof(*req));
		barrier();
		rc = ub_mglru_validate(b->scope, req);
		if (rc)
			return rc;
		for (i = 0; i < req->count; i++)
			if (j->anon != (req->slot[i] < UP_MGLRU_PAGES))
				return -EOPNOTSUPP;
		for (k = 0; k < n; k++) {
			const struct up_mglru_apply *prev = &j->run.cmd[k];

			for (i = 0; i < req->count; i++)
				for (unsigned int p = 0; p < prev->count; p++)
					if (prev->slot[p] == req->slot[i])
						return -EINVAL;
		}
	}
	return 0;
}

static void ub_ring_prepare(struct ub_ring *b)
{
	struct ub_mglru_scope *s = b->scope;
	struct ub_ring_job *j = b->job;
	unsigned int i;

	for (i = 0; i < j->req.count; i++) {
		u16 slot = j->req.slot[i];

		j->target[i].mm = s->region->mm;
		j->target[i].stale = &s->stale;
		j->target[i].addr = (j->anon ? s->region->start : s->region->file_start) +
			((unsigned long)(slot % UP_MGLRU_PAGES) << PAGE_SHIFT);
	}
	j->result.seq = j->req.seq;
	j->result.count = j->req.count;
	j->cap.count = j->req.count;
	j->cap.exact = j->target;
	j->cap.userspace_drain = j->anon;
}

static int ub_ring_swap_spare(struct ub_ring *b, u32 spare)
{
	struct ub_ring_job *j = b->job;
	unsigned int i;

	if (j->req.seq != b->last->seq)
		return -ESTALE;
	if (j->req.count != UP_MGLRU_BATCH || spare >= UP_MGLRU_PAGES ||
	    spare >= b->last->pages[0] || !test_bit(spare, b->scope->eligible) ||
	    (b->last->state[0][spare] & UP_MGLRU_YOUNG))
		return -EINVAL;
	for (i = 0; i < j->req.count; i++) {
		u16 slot = j->req.slot[i];

		if (slot == spare || slot >= b->last->pages[0] ||
		    (b->last->state[0][slot] & UP_MGLRU_YOUNG))
			return -EINVAL;
	}
	/* Keep slot zero distinguishable from an ordinary anonymous ARM. */
	j->run.spare = UP_RING_ANON_SPARE | spare;
	return 0;
}

static int ub_ring_pair_snapshot(struct ub_ring *b, u32 head, u32 spare)
{
	struct ub_ring_job *j = b->job;
	struct up_mglru_apply *file = &j->run.cmd[0];
	unsigned int i;
	int rc;

	if (j->req.seq != b->last->seq)
		return -ESTALE;
	for (i = 0; i < j->req.count; i++) {
		u16 slot = j->req.slot[i];

		if (slot >= b->last->pages[0] || (b->last->state[0][slot] & UP_MGLRU_YOUNG))
			return -EINVAL;
	}
	memcpy(file, &b->sq->cmd[(head + 1) & (UP_RING_SQ_SIZE - 1)], sizeof(*file));
	barrier();
	rc = ub_mglru_validate_seq(b->scope, file, j->req.seq);
	if (rc)
		return rc;
	if (spare) {
		unsigned int idx = spare - UP_MGLRU_PAGES;

		if (file->count != UP_MGLRU_BATCH || idx >= b->last->pages[1] ||
		    !test_bit(spare, b->scope->eligible) ||
		    (b->last->state[1][idx] & UP_MGLRU_YOUNG))
			return -EINVAL;
	}
	for (i = 0; i < file->count; i++) {
		unsigned int idx = file->slot[i] - UP_MGLRU_PAGES;

		if (idx >= b->last->pages[1] || file->slot[i] == spare ||
		    (b->last->state[1][idx] & UP_MGLRU_YOUNG))
			return -EINVAL;
	}
	j->file_spare = spare;
	return 0;
}

static int ub_ring_arm(struct file *file, u32 free, u32 posted, unsigned int cmd,
		       u32 spare, u32 file_spare)
{
	struct ub_ring *b = file->private_data;
	struct ub_mglru_scope *s = b->scope;
	struct ub_ring_job *j = b->job;
	u32 head = b->cq->sq_head;
	u32 nr = cmd == UP_RING_ARM_FILE_RUN ? posted : 1;
	bool pair = cmd == UP_RING_ARM_SWAP_FILE;
	unsigned long flags;
	unsigned int i, pos = ARRAY_SIZE(ub_armed);
	int rc;

	if (!posted)
		return -EAGAIN;
	if (cmd == UP_RING_ARM_SWAP_SPARE && posted != 1)
		return -EINVAL;
	if (pair && posted != 2)
		return -EINVAL;
	if (nr > UP_RING_FILE_RUN_MAX)
		return -E2BIG;
	if (free < nr + pair)
		return ub_ring_overflow(b);
	if (lru_gen_enabled())
		return -EOPNOTSUPP;
	/* A previous completion may have beaten its delayed timeout. */
	cancel_delayed_work_sync(&b->timeout);
	memset(j, 0, sizeof(*j));
	j->paired = pair;
	j->anon = pair || cmd == UP_RING_ARM_SWAP || cmd == UP_RING_ARM_BG_SWAP ||
		  cmd == UP_RING_ARM_SWAP_SPARE;
	j->background = cmd == UP_RING_ARM_BG || cmd == UP_RING_ARM_BG_SWAP;
	if (cmd == UP_RING_ARM_FILE_RUN)
		j->run.nr = nr;
	rc = ub_ring_snapshot(b, head, nr);
	if (!rc && pair)
		rc = ub_ring_pair_snapshot(b, head, file_spare);
	if (!rc && (cmd == UP_RING_ARM_SWAP_SPARE || (pair && spare != U32_MAX)))
		rc = ub_ring_swap_spare(b, spare);
	if (rc)
		return rc;
	if (j->run.nr)
		j->req = j->run.cmd[0];
	ub_ring_prepare(b);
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
		j->run.registry = pos;
		b->armed_generation = b->generation;
		WRITE_ONCE(b->phase, UB_JOB_ARMED);
		ub_armed[pos] = file;
		WRITE_ONCE(ub_nr_armed, ub_nr_armed + 1);
		smp_store_release(&b->cq->sq_head, head + nr + pair);
	}
	spin_unlock_irqrestore(&s->change_lock, flags);
out:
	spin_unlock(&ub_job_lock);
	if (!rc)
		schedule_delayed_work(&b->timeout, 10 * HZ);
	return rc;
}

/* Each successful exact unmap accounts for one CLEAR notification.
 * Fail closed on any extra invalidations, including a failed unmap.
 * Leave b->generation unchanged so the inventory still needs refresh.
 */
static void ub_drain_record(struct ub_ring *b, int status)
{
	struct ub_mglru_scope *s = b->scope;
	struct ub_ring_job *j = b->job;
	struct up_mglru_result *res = &j->result;
	struct ub_drain *d = &b->drain;
	u32 removed = 0;
	unsigned int i;

	lockdep_assert_held(&s->change_lock);
	d->pending = 0;
	s->watch.seq = 0;
	if (status || !j->anon || READ_ONCE(s->stale) || s->invalidating)
		return;
	for (i = 0; i < res->count; i++) {
		if (!j->target[i].removed)
			continue;
		removed++;
		if (!j->cap.entry[i].val)
			continue;
		d->slot[i] = j->req.slot[i];
		d->entry[i] = j->cap.entry[i];
		d->pending |= BIT(i);
	}
	d->pending &= res->isolated & res->pageout & ~res->reclaimed;
	if (s->generation - b->generation != removed)
		d->pending = 0;
	if (!d->pending)
		return;
	d->seq = res->seq;
	d->paired = j->paired;
	d->expires = jiffies + 10 * HZ;
	s->watch.count = 0;
	for (i = 0; i < res->count; i++)
		if (d->pending & BIT(i))
			s->watch.slot[s->watch.count++] = d->slot[i];
	s->watch.expires = d->expires;
	s->watch.seq = d->seq;
}

/* Return true if an unclaimed command remains. Only exact unmaps of
 * this command can advance the run past its inventory generation. An
 * unmapped page might still be resident, so count removals, not frees.
 */
static bool ub_ring_advance(struct ub_ring *b, int status, u32 *tail)
{
	struct ub_mglru_scope *s = b->scope;
	struct ub_ring_job *j = b->job;
	struct ub_file_run *run = &j->run;
	unsigned int i, removed = 0;

	lockdep_assert_held(&ub_job_lock);
	lockdep_assert_held(&s->change_lock);
	if (++run->index == run->nr)
		goto finished;
	if (!status) {
		for (i = 0; i < j->req.count; i++)
			removed += j->target[i].removed;
		if (run->expired || time_after_eq(jiffies, j->expires))
			status = -ETIMEDOUT;
		else if (s->invalidating || READ_ONCE(s->stale) ||
			 s->generation - b->armed_generation != removed)
			status = -ESTALE;
	}
	if (!status) {
		b->armed_generation = s->generation;
		j->req = run->cmd[run->index];
		memset_startat(j, 0, scanned);
		ub_ring_prepare(b);
		return true;
	}
	/* The current DONE retains its actual result. Retire every
	 * unclaimed command with no effects, even if the CQ wraps.
	 */
	for (; run->index < run->nr; run->index++) {
		const struct up_mglru_apply *req = &run->cmd[run->index];
		struct up_ring_event *e = ub_ring_event(b, (*tail)++, req->seq, UP_RING_DONE);

		e->slot = run->index;
		e->state = run->nr;
		e->done.count = req->count;
		e->done.status = status;
	}
finished:
	ub_ring_drop(run->registry);
	return false;
}

/* Preserve the first result and install its DRAIN watch before any
 * file unmap. Advance generation only across our own exact CLEARs.
 * No new publication, lock handoff, or registry lookup between lists.
 */
static int ub_ring_to_file(struct ub_ring *b, unsigned long need)
{
	struct ub_mglru_scope *s = b->scope;
	struct ub_ring_job *j = b->job;
	unsigned int freed = hweight32(j->result.reclaimed);
	unsigned int i, removed = 0;
	unsigned long flags;
	int rc = 0;

	j->first = j->result;
	for (i = 0; i < j->req.count; i++)
		removed += j->target[i].removed;
	spin_lock_irqsave(&s->change_lock, flags);
	ub_drain_record(b, 0);
	if (s->invalidating || READ_ONCE(s->stale) ||
	    s->generation - b->armed_generation != removed)
		rc = -ESTALE;
	else if (time_after_eq(jiffies, j->expires))
		rc = -ETIMEDOUT;
	else
		b->armed_generation = s->generation;
	spin_unlock_irqrestore(&s->change_lock, flags);

	j->anon = false;
	j->req = j->run.cmd[0];
	need = min_t(unsigned long, need, UP_MGLRU_BATCH);
	j->req.count = freed >= need ? 0 : min_t(u32, j->req.count, need - freed);
	j->run.spare = j->req.count == UP_MGLRU_BATCH ? j->file_spare : 0;
	memset_startat(j, 0, scanned);
	ub_ring_prepare(b);
	return rc;
}

static void ub_ring_set_done(struct up_ring_event *e, const struct up_mglru_result *res,
			     int status)
{
	e->done.status = status;
	e->done.count = res->count;
	if (!status) {
		e->spare_slot = res->spare_slot;
		e->done.isolated = res->isolated;
		e->done.pageout = res->pageout;
		e->done.reclaimed = res->reclaimed;
		e->done.recent = res->recent;
	}
}

/* ARM reserved all completion slots. A second producer cannot write
 * the CQ until the release store to phase below.
 */
static void ub_ring_complete(struct ub_ring *b, int status)
{
	struct ub_ring_job *j = b->job;
	struct up_mglru_result *res = &j->result;
	struct ub_mglru_scope *s = b->scope;
	u32 tail = b->cq->tail;
	struct up_ring_event *e;
	unsigned long flags;
	bool run = j->run.nr, more = false;

	e = ub_ring_event(b, tail++, res->seq, UP_RING_DONE);
	if (j->paired) {
		/* Still on the first command means cancellation or failure
		 * before the file prefix could be evaluated.
		 */
		e->state = 2;
		ub_ring_set_done(e, j->anon ? res : &j->first, j->anon ? status : 0);
		e = ub_ring_event(b, tail++, res->seq, UP_RING_DONE);
		e->slot = 1;
		e->state = 2;
		ub_ring_set_done(e, res, status);
		if (status)
			e->done.count = j->run.cmd[0].count;
	} else {
		if (run) {
			e->slot = j->run.index;
			e->state = j->run.nr;
		}
		ub_ring_set_done(e, res, status);
	}
	if (run)
		spin_lock(&ub_job_lock);
	spin_lock_irqsave(&s->change_lock, flags);
	if (!j->paired || j->anon)
		ub_drain_record(b, status);
	if (run)
		more = ub_ring_advance(b, status, &tail);
	smp_store_release(&b->cq->tail, tail);
	smp_store_release(&b->phase, more ? UB_JOB_ARMED : UB_JOB_IDLE);
	spin_unlock_irqrestore(&s->change_lock, flags);
	if (run)
		spin_unlock(&ub_job_lock);
	wake_up_interruptible_poll(&s->changed, EPOLLIN | EPOLLRDNORM |
					       (more ? 0 : EPOLLOUT | EPOLLWRNORM));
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

static void ub_ring_claim(struct ub_ring *b, unsigned int i)
{
	lockdep_assert_held(&ub_job_lock);
	WRITE_ONCE(b->phase, UB_JOB_RUNNING);
	if (!b->job->run.nr)
		ub_ring_drop(i);
}

static int ub_ring_stop(struct ub_ring *b, int status)
{
	unsigned int i;
	int rc;

	spin_lock(&ub_job_lock);
	rc = ub_ring_phase(b) == UB_JOB_RUNNING ? -EBUSY : -ENOENT;
	for (i = 0; i < ARRAY_SIZE(ub_armed); i++) {
		if (ub_armed[i] && ub_armed[i]->private_data == b) {
			if (rc == -EBUSY) {
				/* The running claimant owns completion. The
				 * sole timer cannot cancel it or run again.
				 */
				if (status == -ETIMEDOUT)
					b->job->run.expired = true;
				break;
			}
			ub_ring_claim(b, i);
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

static enum lru_list ub_job_inactive(const struct ub_ring_job *j)
{
	return j->anon ? LRU_INACTIVE_ANON : LRU_INACTIVE_FILE;
}

/* Only kswapd supplies per-list budgets. Match the full immutable request
 * before claiming it, and debit only the scans actually performed.
 */
static bool ub_job_matches(const struct ub_ring *b, struct mem_cgroup *memcg,
			   int nid, struct mm_struct *mm, const unsigned long *nr)
{
	const struct ub_mglru_scope *s = b->scope;
	const struct ub_ring_job *j = b->job;

	if (s->memcg != memcg || s->nid != nid || j->background != !!nr)
		return false;
	if (nr)
		return j->req.count <= nr[ub_job_inactive(j)];
	return s->region->mm == mm;
}

static struct file *ub_ring_take(struct lruvec *lv, const unsigned long *nr)
{
	struct file *file = NULL;
	unsigned int i;

	if (!spin_trylock(&ub_job_lock)) {
		ub_path(!nr, "route=miss gate=busy take=1");
		return NULL;
	}
	for (i = 0; i < ARRAY_SIZE(ub_armed); i++) {
		struct ub_ring *b;

		if (!ub_armed[i])
			continue;
		b = ub_armed[i]->private_data;
		if (READ_ONCE(b->phase) != UB_JOB_ARMED ||
		    !ub_job_matches(b, lruvec_memcg(lv), lruvec_pgdat(lv)->node_id,
				    current->mm, nr))
			continue;
		file = get_file_active(&ub_armed[i]);
		if (file)
			ub_ring_claim(b, i);
		break;
	}
	spin_unlock(&ub_job_lock);
	/* The first matching slot can be losing its final file reference.
	 * Only use the saved index here, never reread the unlocked registry.
	 */
	if (!file)
		ub_path(!nr, "route=miss gate=%s take=1",
			i == ARRAY_SIZE(ub_armed) ? "unmatched" : "closing");
	return file;
}

/* Read one ordinary PTE. Never fault or wait behind its writer.
 * Drop the PTL before taking any LRU lock. mmap_read_trylock is held.
 */
static pte_t *ub_ring_trylock_pte(struct mm_struct *mm, unsigned long addr, spinlock_t **ptl)
{
	pmd_t *pmd = mm_find_pmd(mm, addr), pmdval;
	pte_t *ptep;

	if (!pmd || pmd_leaf(pmdp_get_lockless(pmd)))
		return NULL;
	ptep = pte_offset_map_rw_nolock(mm, pmd, addr, &pmdval, ptl);
	if (!ptep)
		return NULL;
	if (!spin_trylock(*ptl)) {
		pte_unmap(ptep);
		return NULL;
	}
	if (!pmd_same(pmdval, pmdp_get_lockless(pmd))) {
		pte_unmap_unlock(ptep, *ptl);
		return NULL;
	}
	return ptep;
}

static struct folio *ub_ring_lookup(struct vm_area_struct *vma, unsigned long addr,
				    u64 phys, bool anon, bool *recent, bool verify_young)
{
	struct folio *folio = NULL;
	struct page *page;
	spinlock_t *ptl;
	pte_t *ptep, pte;

	ptep = ub_ring_trylock_pte(vma->vm_mm, addr, &ptl);
	if (!ptep)
		return NULL;
	pte = ptep_get(ptep);
	if (!pte_present(pte) || (!anon && (pte_dirty(pte) || pte_write(pte))))
		goto out;
	/* Original commands report recency of the virtual address. Require
	 * the registered page for both sides of a conditional slot.
	 */
	if (pte_young(pte) && !verify_young) {
		*recent = true;
		goto out;
	}
	page = vm_normal_page(vma, addr, pte);
	if (!page || page_to_phys(page) != phys)
		goto out;
	folio = page_folio(page);
	if (pte_young(pte)) {
		if (!folio_test_large(folio) && !folio_test_ksm(folio) &&
		    folio_test_anon(folio) == anon) {
			if (anon)
				*recent = folio_test_swapbacked(folio);
			else
				*recent = folio_mapping(folio) == vma->vm_file->f_mapping &&
					  folio->index == linear_page_index(vma, addr);
		}
		folio = NULL;
		goto out;
	}
	if (folio_test_large(folio) || folio_test_ksm(folio) ||
	    folio_test_anon(folio) != anon || !folio_try_get(folio))
		folio = NULL;
out:
	pte_unmap_unlock(ptep, ptl);
	return folio;
}

static bool ub_ring_spare_tail(const struct ub_ring_job *j)
{
	return j->run.spare && (j->anon || j->paired || j->run.index + 1 == j->run.nr);
}

/* A matching young primary held no reference. Rewrite only the claimant's
 * working copy because producers can still read the command history.
 */
static void ub_ring_switch_spare(struct ub_ring *b)
{
	struct ub_ring_job *j = b->job;
	unsigned int last = UP_MGLRU_BATCH - 1;
	struct ub_region *r = b->scope->region;
	unsigned long start = j->anon ? r->start : r->file_start;
	u16 slot = j->run.spare & ~UP_RING_ANON_SPARE;
	unsigned long offset = slot % UP_MGLRU_PAGES;

	j->req.slot[last] = slot;
	j->target[last].addr = start + (offset << PAGE_SHIFT);
	j->result.spare_slot = j->run.spare;
}

static int ub_charge_isolate(struct ub_ring *b, struct scan_control *sc, struct list_head *list)
{
	struct ub_ring_job *j = b->job;
	struct ub_mglru_scope *s = b->scope;
	struct vm_area_struct *vmas[2];
	struct mm_struct *mm = s->region->mm;
	unsigned int i;
	int rc = -ESTALE;

	if (time_after_eq(jiffies, j->expires))
		return -ETIMEDOUT;
	if (!mmap_read_trylock(mm))
		return -EAGAIN;
	if (!ub_mglru_current(s) || !ub_mglru_ranges(s->region, vmas) ||
	    READ_ONCE(s->generation) != b->armed_generation)
		goto out;
	for (i = 0; i < j->req.count; i++) {
		u16 slot = j->req.slot[i];
		bool recent = false;
		bool spare = i == UP_MGLRU_BATCH - 1 && ub_ring_spare_tail(j);

		j->cap.original[i] = ub_ring_lookup(vmas[!j->anon], j->target[i].addr,
						    ub_image_phys(b->last, slot), j->anon,
						    &recent, spare);
		if (spare && recent) {
			ub_ring_switch_spare(b);
			recent = false;
			slot = j->req.slot[i];
			j->cap.original[i] = ub_ring_lookup(vmas[!j->anon], j->target[i].addr,
							    ub_image_phys(b->last, slot),
							    j->anon, &recent, true);
		}
		if (recent)
			j->result.recent |= BIT(i);
	}
	if (!ub_mglru_current(s) || READ_ONCE(s->generation) != b->armed_generation)
		goto out;
	rc = 0;
	for (i = 0; i < j->req.count; i++) {
		struct folio *f = j->cap.original[i];

		if (!f || (j->background && folio_test_active(f)))
			continue;
		j->scanned++;
		if (ub_mglru_isolate(s, f, j->req.slot[i], sc, list,
				     &j->active[i], j->background))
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

struct ub_ring_scan {
	const unsigned long *nr;
	enum lru_list lru;
	unsigned int scanned;
};

/* Keep the first round intact even if the ring covered all inactive
 * pages. Its scans replace part of one cluster on exactly one list.
 */
static unsigned long ub_ring_scan_left(struct ub_ring_scan *bg, enum lru_list lru,
				       unsigned long cluster)
{
	BUILD_BUG_ON(UP_MGLRU_BATCH > SWAP_CLUSTER_MAX);
	if (bg->scanned && bg->lru == lru) {
		/* scanned <= req.count <= min(nr[lru], SWAP_CLUSTER_MAX) */
		cluster -= bg->scanned;
		bg->scanned = 0;
	}
	return cluster;
}

/* Only actual frees count toward the reclaim goal. A successful swap
 * write can leave an entire batch resident in the swap cache.
 */
static noinline unsigned long ub_ring_reclaim(struct lruvec *lv, struct scan_control *sc,
					      struct ub_ring_scan *bg, unsigned long need)
{
	struct pglist_data *pgdat = lruvec_pgdat(lv);
	struct mem_cgroup *memcg = lruvec_memcg(lv);
	struct reclaim_stat stat;
	struct ub_ring_job *j;
	struct ub_ring *b;
	struct folio *f, *next;
	struct file *file;
	struct mm_struct *held = NULL;
	enum vm_event_item event;
	unsigned int i, taken, scanned, freed = 0;
	unsigned int first_freed = 0;
	u16 primary;
	bool is_file;
	LIST_HEAD(list);
	int rc;

	/* A zero hint skips the registry entirely. It is an observation at
	 * this boundary, not a guarantee about the next call or other CPUs.
	 */
	if (!READ_ONCE(ub_nr_armed)) {
		ub_path(!bg && sc->max_charge, "route=miss gate=empty take=0");
		return 0;
	}
	if (sc->proactive || !sc->may_unmap ||
	    !(sc->gfp_mask & __GFP_FS) || fatal_signal_pending(current)) {
		ub_path(!bg && sc->max_charge, "route=miss gate=flags take=0");
		return 0;
	}
	if (bg) {
		if (!current_is_kswapd() || cgroup_reclaim(sc))
			return 0;
	} else if (sc->target_mem_cgroup != memcg || !sc->max_charge ||
		   !current->mm || current_is_kswapd() || current_is_khugepaged()) {
		ub_path(sc->max_charge, "route=miss gate=context take=0");
		return 0;
	}
	file = ub_ring_take(lv, bg ? bg->nr : NULL);
	if (!file) {
		ub_path(bg, "route=bg_miss nid=%d anon_budget=%lu file_budget=%lu",
			pgdat->node_id, bg->nr[LRU_INACTIVE_ANON], bg->nr[LRU_INACTIVE_FILE]);
		return 0;
	}
	b = file->private_data;
	j = b->job;
next_list:
	is_file = !j->anon;
	primary = j->req.slot[UP_MGLRU_BATCH - 1];
	if (bg) {
		rc = -ESTALE;
		if (!mmget_not_zero(b->scope->region->mm))
			goto finish;
		held = b->scope->region->mm;
	}
	if (!is_file) {
		rc = -EOPNOTSUPP;
		if (!sc->may_swap || !sc->may_writepage || !(sc->gfp_mask & __GFP_IO) ||
		    !sc_swappiness(sc, memcg))
			goto finish;
		rc = -ENOSPC;
		if (mem_cgroup_get_nr_swap_pages(memcg) < (long)j->req.count)
			goto finish;
	}
	rc = too_many_isolated(pgdat, is_file, sc) ? -EAGAIN :
		ub_charge_isolate(b, sc, &list);
	if (rc)
		goto finish;

	/* Count live folios presented to the LRU isolation check. A
	 * missing PTE, a contended PTL, or a new access isn't an LRU scan.
	 */
	scanned = j->scanned;
	taken = hweight32(j->result.isolated);
	if (bg) {
		bg->lru = ub_job_inactive(j);
		bg->scanned = scanned;
	}
	mod_node_page_state(pgdat, NR_ISOLATED_ANON + is_file, taken);
	event = PGSCAN_KSWAPD + reclaimer_offset(sc);
	if (!cgroup_reclaim(sc))
		count_vm_events(event, scanned);
	count_memcg_events(memcg, event, scanned);
	count_vm_events(PGSCAN_ANON + is_file, scanned);
	if (!taken)
		goto finish;

	__shrink_folio_list(&list, pgdat, sc, &stat, true, memcg, &j->cap);
	/* Return surviving anonymous folios to their original lruvec
	 * before DONE, without parking references on the reclaiming CPU.
	 */
	list_for_each_entry_safe(f, next, &list, lru) {
		for (i = 0; i < j->req.count; i++)
			if (j->cap.original[i] == f && j->active[i])
				folio_set_active(f);
		if (is_file) {
			list_del(&f->lru);
			folio_putback_lru(f);
		}
	}
	for (i = 0; i < j->req.count; i++)
		if (j->target[i].recent)
			j->result.recent |= BIT(i);
	j->result.reclaimed = j->cap.reclaimed;
	j->result.pageout = j->cap.sent;
	freed = hweight32(j->result.reclaimed);
	spin_lock_irq(&lv->lru_lock);
	if (!list_empty(&list))
		move_folios_to_lru(lv, &list);
	__mod_node_page_state(pgdat, NR_ISOLATED_ANON + is_file, -(long)taken);
	event = PGSTEAL_KSWAPD + reclaimer_offset(sc);
	if (!cgroup_reclaim(sc))
		__count_vm_events(event, freed);
	count_memcg_events(memcg, event, freed);
	__count_vm_events(PGSTEAL_ANON + is_file, freed);
	lru_note_cost_unlock_irq(lv, is_file, stat.nr_pageout, scanned - freed);
	sc->nr.dirty += stat.nr_dirty;
	sc->nr.congested += stat.nr_congested;
	sc->nr.unqueued_dirty += stat.nr_unqueued_dirty;
	sc->nr.writeback += stat.nr_writeback;
	sc->nr.immediate += stat.nr_immediate;
	sc->nr.taken += taken;
	if (is_file)
		sc->nr.file_taken += taken;
finish:
	if (held)
		mmput_async(held);
	if (static_branch_unlikely(&upager_trace_max) && !rc && ub_ring_spare_tail(j)) {
		static atomic_t remaining = ATOMIC_INIT(16);
		u16 spare = j->run.spare & ~UP_RING_ANON_SPARE;
		int left = atomic_dec_if_positive(&remaining);

		if (left >= 0)
			pr_info("UP_CHARGE spare seq=%llu index=%u primary=%u spare=%u used=%u\n",
				j->req.seq, j->run.index, primary, spare,
				!!j->result.spare_slot);
		if (left == 15)
			dump_stack();
	}
	ub_path(true, "route=claim bg=%u anon=%u seq=%llu index=%u run=%u count=%u "
		"rc=%d scanned=%u isolated=%08x recent=%08x sent=%08x freed=%08x budget=%lu",
		!!bg, j->anon, j->req.seq, j->run.index, j->run.nr, j->req.count, rc,
		j->scanned, j->result.isolated, j->result.recent, j->result.pageout,
		j->result.reclaimed, bg ? bg->nr[ub_job_inactive(j)] : 0UL);
	if (j->paired && j->anon && !rc) {
		first_freed = freed;
		freed = 0;
		rc = ub_ring_to_file(b, need);
		ub_path(true, "route=pair seq=%llu need=%lu anon_freed=%u offered=%u prefix=%u rc=%d",
			j->req.seq, need, first_freed, j->run.cmd[0].count, j->req.count, rc);
		if (!rc && j->req.count)
			goto next_list;
	}
	ub_ring_complete(b, rc);
	fput(file);
	return first_freed + freed;
}
