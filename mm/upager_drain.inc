// SPDX-License-Identifier: GPL-2.0
/* One optional userspace decision after an asynchronous swap write.
 * A saved entry is a comparison key. The current PTE must independently
 * authorize any lookup of a swap device or folio.
 */
static bool ub_drain_current(struct ub_ring *b)
{
	struct ub_mglru_scope *s = b->scope;
	unsigned long flags;
	bool valid;

	spin_lock_irqsave(&s->change_lock, flags);
	valid = !s->invalidating && s->watch.seq && s->watch.seq == b->drain.seq &&
		!READ_ONCE(s->stale) && time_before(jiffies, b->drain.expires);
	spin_unlock_irqrestore(&s->change_lock, flags);
	return valid;
}

static int ub_drain_validate(struct ub_ring *b, const struct up_mglru_apply *req,
			     u8 *index)
{
	struct ub_drain *d = &b->drain;
	u32 pending = d->pending;
	unsigned int i, j;

	if (!req->count || req->count > UP_MGLRU_BATCH || req->reserved ||
	    memchr_inv(req->slot + req->count, 0,
		       (UP_MGLRU_BATCH - req->count) * sizeof(req->slot[0])))
		return -EINVAL;
	if (!pending || !req->seq || req->seq != d->seq || req->seq != b->scope->seq ||
	    !ub_drain_current(b))
		return -ESTALE;
	for (i = 0; i < req->count; i++) {
		for (j = 0; j < UP_MGLRU_BATCH; j++)
			if ((pending & BIT(j)) && d->slot[j] == req->slot[i])
				break;
		if (j == UP_MGLRU_BATCH)
			return -EINVAL;
		pending &= ~BIT(j);
		index[i] = j;
	}
	return 0;
}

/* The locked PTE protects the device. The second lookup also holds
 * the folio lock and checks the exclusive swap count before removal.
 */
static pte_t *ub_drain_lock_pte(struct mm_struct *mm, unsigned long addr,
				swp_entry_t key, spinlock_t **ptl)
{
	pte_t *ptep = ub_ring_trylock_pte(mm, addr, ptl);
	softleaf_t entry;
	pte_t pte;

	if (!ptep)
		return NULL;
	pte = ptep_get(ptep);
	entry = softleaf_from_pte(pte);
	if (softleaf_is_swap(entry) && entry.val == key.val && pte_swp_exclusive(pte))
		return ptep;
	pte_unmap_unlock(ptep, *ptl);
	return NULL;
}

static void ub_drain_one(struct ub_ring *b, unsigned int index, unsigned int pos,
			 struct up_mglru_result *res)
{
	struct ub_mglru_scope *s = b->scope;
	struct mm_struct *mm = s->region->mm;
	u16 slot = b->drain.slot[index];
	unsigned long addr = s->region->start + ((unsigned long)slot << PAGE_SHIFT);
	swp_entry_t key = b->drain.entry[index];
	struct folio *f;
	spinlock_t *ptl;
	pte_t *ptep;
	bool freed = false;

	ptep = ub_drain_lock_pte(mm, addr, key, &ptl);
	if (!ptep)
		return;
	f = swap_cache_get_folio(key);
	pte_unmap_unlock(ptep, ptl);
	if (!f)
		return;
	if (!folio_trylock(f))
		goto put;
	if (!ub_clean_retry(f, key) || !folio_test_swapbacked(f) ||
	    !folio_test_uptodate(f) || folio_test_ksm(f) || folio_needs_release(f) ||
	    folio_contain_hwpoisoned_page(f) || folio_maybe_dma_pinned(f) ||
	    folio_memcg(f) != s->memcg || folio_nid(f) != s->nid ||
	    ((u64)folio_pfn(f) << PAGE_SHIFT) != ub_image_phys(b->last, slot) ||
	    !folio_evictable(f) || !folio_isolate_lru(f)) {
		folio_unlock(f);
		goto put;
	}
	/* Keep the isolate ref. A lookup ref would block refcount freeze. */
	folio_put(f);
	res->isolated |= BIT(pos);
	ptep = ub_drain_lock_pte(mm, addr, key, &ptl);
	if (ptep) {
		if (ub_drain_current(b) && ub_mglru_current(s) && !lru_gen_enabled() &&
		    __swap_count(key) == 1 && ub_clean_retry(f, key) &&
		    !folio_test_unevictable(f) && folio_evictable(f))
			freed = __remove_mapping(folio_mapping(f), f, true, s->memcg);
		pte_unmap_unlock(ptep, ptl);
	}
	if (freed)
		folio_clear_active(f);
	folio_unlock(f);
	if (freed) {
		/* __remove_mapping froze both remaining references at zero. */
		__folio_put(f);
		res->reclaimed |= BIT(pos);
	} else {
		folio_putback_lru(f);
	}
	return;
put:
	folio_put(f);
}

static int ub_ring_drain(struct ub_ring *b, const struct up_mglru_apply *req)
{
	struct ub_mglru_scope *s = b->scope;
	struct mm_struct *mm = s->region->mm;
	struct vm_area_struct *vmas[2];
	struct up_mglru_result res = { .seq = req->seq, .count = req->count };
	u8 index[UP_MGLRU_BATCH];
	unsigned int i;
	int rc;

	lockdep_assert_held(&s->region->lock);
	rc = ub_drain_validate(b, req, index);
	if (rc)
		return rc;
	b->drain.pending = 0;
	if (lru_gen_enabled())
		return -EOPNOTSUPP;
	if (!mmget_not_zero(mm))
		return -ESTALE;
	rc = mmap_read_lock_killable(mm);
	if (rc)
		goto put;
	rc = -ESTALE;
	if (ub_mglru_current(s) && ub_mglru_ranges(s->region, vmas) && ub_drain_current(b)) {
		for (i = 0; i < req->count; i++)
			ub_drain_one(b, index[i], i, &res);
		s->result = res;
		rc = 0;
	}
	mmap_read_unlock(mm);
put:
	mmput(mm);
	return rc;
}
