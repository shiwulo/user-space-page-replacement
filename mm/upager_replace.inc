// SPDX-License-Identifier: GPL-2.0
/* The region mutex serializes producers and pins the published inventory.
 * A claimant never takes that mutex. Only REPLACE needs to exclude claims.
 */
static int ub_ring_revisable(struct ub_ring *b, u64 seq)
{
	struct ub_mglru_scope *s = b->scope;
	struct ub_ring_job *j = b->job;
	enum ub_job_phase phase;

	lockdep_assert_held(&s->region->lock);
	lockdep_assert_held(&s->change_lock);
	phase = READ_ONCE(b->phase);
	if (phase != UB_JOB_ARMED)
		return phase == UB_JOB_RUNNING ? -EBUSY : -ENOENT;
	if (j->anon || j->background || j->run.nr)
		return -EOPNOTSUPP;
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

static int ub_ring_peek(struct ub_ring *b, u64 seq, struct up_ring_peek __user *out)
{
	struct ub_mglru_scope *s = b->scope;
	struct ub_region *r = s->region;
	struct vm_area_struct *vmas[2];
	struct mm_struct *mm = r->mm;
	unsigned long flags;
	unsigned int i;
	int rc;

	spin_lock_irqsave(&s->change_lock, flags);
	rc = ub_ring_revisable(b, seq);
	spin_unlock_irqrestore(&s->change_lock, flags);
	if (rc)
		return rc;
	if (seq == b->peek.seq)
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
	spin_lock_irqsave(&s->change_lock, flags);
	rc = ub_ring_revisable(b, seq);
	spin_unlock_irqrestore(&s->change_lock, flags);
unlock:
	mmap_read_unlock(mm);
put:
	mmput(mm);
	if (rc)
		return rc;
	b->peek.seq = seq;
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

static int ub_ring_replace(struct ub_ring *b, const struct up_mglru_apply *req)
{
	struct ub_mglru_scope *s = b->scope;
	struct ub_ring_job *j = b->job;
	unsigned long flags;
	unsigned int i;
	int rc;

	lockdep_assert_held(&s->region->lock);
	rc = ub_mglru_validate_seq(s, req, b->peek.seq);
	if (rc)
		return rc;
	if (b->replaced)
		return -EALREADY;
	for (i = 0; i < req->count; i++) {
		unsigned int idx = req->slot[i] - UP_MGLRU_PAGES;

		if (idx >= UP_MGLRU_PAGES || !(b->peek.cold[idx / 64] & BIT_ULL(idx % 64)))
			return -EINVAL;
	}

	/* Same order as ARM. No user accesses, allocation, PTE lookup or
	 * withdrawal from the registry while holding the claim lock.
	 */
	spin_lock(&ub_job_lock);
	spin_lock_irqsave(&s->change_lock, flags);
	rc = ub_ring_revisable(b, req->seq);
	if (!rc && req->count != j->req.count)
		rc = -EINVAL;
	if (!rc) {
		j->req = *req;
		ub_ring_prepare(b);
		b->replaced = true;
	}
	spin_unlock_irqrestore(&s->change_lock, flags);
	spin_unlock(&ub_job_lock);
	return rc;
}
