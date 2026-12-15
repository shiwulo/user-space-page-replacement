// SPDX-License-Identifier: GPL-2.0
/* The region mutex serializes producers and pins the published inventory.
 * A claimant never takes that mutex. Only REPLACE needs to exclude claims.
 */
static int ub_ring_revisable(struct ub_ring *b, u64 seq, u32 index, u32 batches)
{
	struct ub_mglru_scope *s = b->scope;
	struct ub_ring_job *j = b->job;
	enum ub_job_phase phase;

	lockdep_assert_held(&s->region->lock);
	lockdep_assert_held(&s->change_lock);
	phase = READ_ONCE(b->phase);
	if (phase != UB_JOB_ARMED)
		return phase == UB_JOB_RUNNING ? -EBUSY : -ENOENT;
	if (j->anon || j->background || !!j->run.nr != !!batches)
		return -EOPNOTSUPP;
	if (j->run.nr != batches || j->run.index != index)
		return -ESTALE;
	if (!seq || seq != b->last->seq || seq != j->req.seq ||
	    s->invalidating || s->generation != b->armed_generation ||
	    !ub_mglru_current(s))
		return -ESTALE;
	if (time_after_eq(jiffies, j->expires))
		return -ETIMEDOUT;
	return 0;
}

/* Unlike REFRESH this lookup leaves the old batch fully usable. Hold no
 * reference beyond the PTE lock, even briefly during a competing claim.
 */
static bool ub_ring_cold(struct vm_area_struct *vma, unsigned long addr, u64 phys)
{
	spinlock_t *ptl;
	pte_t *ptep, pte;
	struct page *page;
	bool cold = false;

	ptep = ub_ring_trylock_pte(vma->vm_mm, addr, &ptl);
	if (!ptep)
		return false;
	pte = ptep_get(ptep);
	if (pte_present(pte) && !pte_young(pte) && !pte_dirty(pte) && !pte_write(pte)) {
		page = vm_normal_page(vma, addr, pte);
		cold = page && page_to_phys(page) == phys &&
		       !folio_test_large(page_folio(page)) && !folio_test_anon(page_folio(page));
	}
	pte_unmap_unlock(ptep, ptl);
	return cold;
}

/* run.cmd is written only by producers under the region mutex. Claims
 * advance the cursor but do not overwrite prior nominations. A skipped
 * page can remain resident and cold and must still be excluded.
 */
static void ub_ring_exclude_prefix(struct ub_ring *b, u32 index)
{
	unsigned int n, i;

	lockdep_assert_held(&b->scope->region->lock);
	for (n = 0; n < index; n++) {
		const struct up_mglru_apply *p = &b->job->run.cmd[n];

		for (i = 0; i < p->count; i++) {
			unsigned int idx = p->slot[i] - UP_MGLRU_PAGES;

			b->peek.cold[idx / 64] &= ~BIT_ULL(idx % 64);
		}
	}
}

static int ub_ring_peek_at(struct ub_ring *b, u64 seq, u32 index, u32 batches,
			   struct up_ring_peek __user *out)
{
	struct ub_mglru_scope *s = b->scope;
	struct ub_region *r = s->region;
	struct vm_area_struct *vmas[2];
	struct mm_struct *mm = r->mm;
	unsigned long flags;
	unsigned int i;
	int rc;

	spin_lock_irqsave(&s->change_lock, flags);
	rc = ub_ring_revisable(b, seq, index, batches);
	spin_unlock_irqrestore(&s->change_lock, flags);
	if (rc)
		return rc;
	if (seq == b->peek.seq && index == b->peek_index)
		return -EALREADY;
	if (!mmget_not_zero(mm))
		return -ESTALE;
	rc = -EAGAIN;
	if (!mmap_read_trylock(mm))
		goto put;
	rc = -ESTALE;
	if (!ub_mglru_ranges(r, vmas) || !vmas[1])
		goto unlock;

	memset(&b->peek, 0, sizeof(b->peek));
	for (i = 0; i < b->last->pages[1]; i++) {
		unsigned long addr = r->file_start + ((unsigned long)i << PAGE_SHIFT);

		if (test_bit(UP_MGLRU_PAGES + i, s->eligible) &&
		    ub_ring_cold(vmas[1], addr, b->last->phys[1][i]))
			b->peek.cold[i / 64] |= BIT_ULL(i % 64);
	}
	ub_ring_exclude_prefix(b, index);
	spin_lock_irqsave(&s->change_lock, flags);
	rc = ub_ring_revisable(b, seq, index, batches);
	spin_unlock_irqrestore(&s->change_lock, flags);
unlock:
	mmap_read_unlock(mm);
put:
	mmput(mm);
	if (rc)
		return rc;
	b->peek.seq = seq;
	b->peek_index = index;
	b->peek_batches = batches;
	/* Prefaulted before taking the region mutex. A later fault must
	 * not block CANCEL or REVOKE behind a userspace fault handler.
	 */
	if (copy_to_user_nofault(out, &b->peek, sizeof(b->peek))) {
		b->peek.seq = 0;
		return -EFAULT;
	}
	b->replaced = false;
	return 0;
}

static int ub_ring_peek(struct ub_ring *b, u64 seq, struct up_ring_peek __user *out)
{
	return ub_ring_peek_at(b, seq, 0, 0, out);
}

/* req[0] names the first pending command. All validation that may walk
 * more than one list finishes before entering the registry critical section.
 */
static int ub_ring_replace_at(struct ub_ring *b, const struct up_mglru_apply *req,
			      u32 index, u32 batches, bool trim)
{
	struct ub_mglru_scope *s = b->scope;
	struct ub_ring_job *j = b->job;
	u32 pending = batches ? batches - index : 1;
	unsigned long flags;
	unsigned int i, n, k;
	int rc;

	lockdep_assert_held(&s->region->lock);
	if (index != b->peek_index || batches != b->peek_batches || !b->peek.seq ||
	    b->peek.seq != req->seq)
		return -ESTALE;
	if (b->replaced)
		return -EALREADY;
	for (n = 0; n < pending; n++) {
		const struct up_mglru_apply *p = &req[n];

		rc = ub_mglru_validate_seq(s, p, b->peek.seq);
		if (rc)
			return rc;
		if (trim) {
			if (j->run.cmd[index + n].count != UP_MGLRU_BATCH ||
			    (n + 1 < pending && p->count != UP_MGLRU_BATCH))
				return -EINVAL;
		} else if (batches && p->count != j->run.cmd[index + n].count) {
			return -EINVAL;
		}
		for (i = 0; i < p->count; i++) {
			unsigned int idx = p->slot[i] - UP_MGLRU_PAGES;

			if (idx >= UP_MGLRU_PAGES ||
			    !(b->peek.cold[idx / 64] & BIT_ULL(idx % 64)))
				return -EINVAL;
			for (k = 0; k < n; k++)
				for (unsigned int t = 0; t < req[k].count; t++)
					if (req[k].slot[t] == p->slot[i])
						return -EINVAL;
		}
	}

	/* Same order as ARM. No user accesses, allocation, PTE lookup or
	 * withdrawal from the registry while holding the claim lock.
	 */
	spin_lock(&ub_job_lock);
	spin_lock_irqsave(&s->change_lock, flags);
	rc = ub_ring_revisable(b, req->seq, index, batches);
	if (!rc && !batches && req->count != j->req.count)
		rc = -EINVAL;
	if (!rc) {
		if (batches)
			memcpy(&j->run.cmd[index], req, pending * sizeof(*req));
		j->req = *req;
		ub_ring_prepare(b);
		b->replaced = true;
	}
	spin_unlock_irqrestore(&s->change_lock, flags);
	spin_unlock(&ub_job_lock);
	return rc;
}

static int ub_ring_replace(struct ub_ring *b, const struct up_mglru_apply *req)
{
	return ub_ring_replace_at(b, req, 0, 0, false);
}

static int ub_ring_replace_run(struct ub_ring *b, const struct up_ring_run_replace *r, bool trim)
{
	if (r->index >= r->batches || r->batches > UP_RING_FILE_RUN_MAX ||
	    memchr_inv(r->cmd, 0, r->index * sizeof(r->cmd[0])) ||
	    memchr_inv(r->cmd + r->batches, 0,
		       (UP_RING_FILE_RUN_MAX - r->batches) * sizeof(r->cmd[0])))
		return -EINVAL;
	return ub_ring_replace_at(b, r->cmd + r->index, r->index, r->batches, trim);
}
