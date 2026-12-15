// SPDX-License-Identifier: GPL-2.0
/* Only raw observations cross this interface. Userspace owns generation
 * numbers, tier decisions, refault history and the eviction order.
 */
struct ub_mglru_scope {
	struct mmu_notifier notifier;
	struct ub_region *region;
	struct mem_cgroup *memcg;
	unsigned int nid;
	u64 seq;
	bool stale;
};

static void ub_mglru_release(struct mmu_notifier *mn, struct mm_struct *mm)
{
	struct ub_mglru_scope *s = container_of(mn, struct ub_mglru_scope, notifier);

	WRITE_ONCE(s->stale, true);
}

static int ub_mglru_invalidate(struct mmu_notifier *mn,
			       const struct mmu_notifier_range *range)
{
	struct ub_mglru_scope *s = container_of(mn, struct ub_mglru_scope, notifier);
	const struct ub_region *r = s->region;

	/* A swap-out or COW leaves the logical offset in the mapping. An
	 * overlapping unmap invalidates it even if a later MAP_FIXED puts
	 * exactly the same file back. Never acquire locks in this callback.
	 */
	if (range->event == MMU_NOTIFY_UNMAP &&
	    ((range->start < r->end && range->end > r->start) ||
	     (range->start < r->file_end && range->end > r->file_start)))
		WRITE_ONCE(s->stale, true);
	return 0;
}

static const struct mmu_notifier_ops ub_mglru_notifier_ops = {
	.release = ub_mglru_release,
	.invalidate_range_start = ub_mglru_invalidate,
};

static void ub_mglru_close(struct ub_region *r)
{
	struct ub_mglru_scope *s = r->mglru;

	if (s) {
		/* Wait for all callbacks before releasing the immutable ranges. */
		mmu_notifier_unregister(&s->notifier, r->mm);
		css_put(&s->memcg->css);
		kfree(s);
	}
}

static bool ub_mglru_ranges(struct ub_region *r, struct vm_area_struct **vmas)
{
	mmap_assert_locked(r->mm);
	vmas[0] = vma_lookup(r->mm, r->start);
	vmas[1] = vma_lookup(r->mm, r->file_start);
	return ub_private_range(vmas[0], r->end) &&
	       ub_read_mapping(vmas[1], r->file_end) &&
	       vmas[1]->vm_file == r->mapping_file &&
	       linear_page_index(vmas[1], r->file_start) == r->file_index;
}

/* Registration begins at ENABLE. Older SET operations do not authorize
 * per-offset observations, nor do they confer identity across a remap.
 */
static long ub_mglru_enable(struct ub_region *r, unsigned int nid)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vmas[2];
	struct ub_mglru_scope *s;
	int rc;

	if (nid >= MAX_NUMNODES || !node_state(nid, N_MEMORY))
		return -EINVAL;
	if (!mm || mm != r->mm || !r->mapping_file)
		return -EXDEV;
	if (r->mglru)
		return READ_ONCE(r->mglru->stale) ? -ESTALE : -EBUSY;
	if (r->allow_epoch)
		return -EBUSY;
	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->memcg = get_mem_cgroup_from_mm(mm);
	if (!s->memcg || mem_cgroup_is_root(s->memcg) || css_is_dying(&s->memcg->css)) {
		rc = -ENODEV;
		goto fail;
	}
	s->nid = nid;
	s->region = r;
	s->notifier.ops = &ub_mglru_notifier_ops;
	rc = mmap_write_lock_killable(mm);
	if (rc)
		goto fail;
	if (!ub_mglru_ranges(r, vmas))
		rc = -EXDEV;
	else
		rc = __mmu_notifier_register(&s->notifier, mm);
	if (!rc)
		r->mglru = s;
	mmap_write_unlock(mm);
	if (!rc)
		return 0;
fail:
	if (s->memcg)
		css_put(&s->memcg->css);
	kfree(s);
	return rc;
}

struct ub_mglru_walk {
	struct ub_mglru_scope *scope;
	u16 *out;
	unsigned long start;
	bool file;
};

static int ub_mglru_pte(pte_t *ptep, unsigned long addr, unsigned long end,
			 struct mm_walk *walk)
{
	struct ub_mglru_walk *w = walk->private;
	struct ub_mglru_scope *s = w->scope;
	unsigned long i = (addr - w->start) >> PAGE_SHIFT;
	pte_t pte = ptep_get(ptep);
	struct page *page;
	struct folio *f;
	u16 bits;

	if (pte_none(pte))
		return 0;
	if (!pte_present(pte)) {
		w->out[i] = !w->file && softleaf_is_swap(softleaf_from_pte(pte)) ?
			    UP_MGLRU_SWAPPED : UP_MGLRU_UNSUPPORTED;
		return 0;
	}
	page = vm_normal_page(walk->vma, addr, pte);
	if (!page) {
		w->out[i] = UP_MGLRU_UNSUPPORTED;
		return 0;
	}
	f = page_folio(page);
	bits = UP_MGLRU_PRESENT;
	if (folio_test_large(f) || folio_test_ksm(f) ||
	    (w->file ? folio_mapping(f) != s->region->mapping_file->f_mapping ||
		       f->index != s->region->file_index + i : !folio_test_anon(f))) {
		w->out[i] = bits | UP_MGLRU_UNSUPPORTED;
		return 0;
	}
	/* Never wait for a folio lock while holding the PTE lock. */
	if (!folio_trylock(f)) {
		w->out[i] = bits | UP_MGLRU_UNSUPPORTED;
		return 0;
	}
	if (folio_memcg(f) != s->memcg || folio_nid(f) != s->nid) {
		folio_unlock(f);
		w->out[i] = bits | UP_MGLRU_UNSUPPORTED;
		return 0;
	}
	if (ptep_test_and_clear_young(walk->vma, addr, ptep))
		bits |= UP_MGLRU_YOUNG;
	if (folio_test_active(f))
		bits |= UP_MGLRU_ACTIVE;
	if (folio_test_workingset(f))
		bits |= UP_MGLRU_WORKINGSET;
	if (folio_test_dirty(f) || pte_dirty(pte))
		bits |= UP_MGLRU_DIRTY;
	if (folio_test_writeback(f))
		bits |= UP_MGLRU_WRITEBACK;
	bits |= folio_lru_refs(f) << UP_MGLRU_REFS_SHIFT;

	/* Eligibility is a hint. Isolation must recheck live state. */
	if (!lru_gen_enabled() && folio_test_lru(f) && !folio_test_unevictable(f) &&
	    !folio_maybe_dma_pinned(f) && !(bits & UP_MGLRU_WRITEBACK) &&
	    folio_mapcount(f) == 1 &&
	    (w->file ? !(bits & UP_MGLRU_DIRTY) : folio_test_swapbacked(f)))
		bits |= UP_MGLRU_ELIGIBLE;
	folio_unlock(f);
	w->out[i] = bits;
	return 0;
}

static const struct mm_walk_ops ub_mglru_walk_ops = {
	.pmd_entry = ub_epoch_pmd,
	.pte_entry = ub_mglru_pte,
	.walk_lock = PGWALK_RDLOCK,
};

static bool ub_mglru_current(struct ub_mglru_scope *s)
{
	struct mm_struct *mm = s->region->mm;
	bool match;

	rcu_read_lock();
	match = mem_cgroup_from_task(rcu_dereference(mm->owner)) == s->memcg;
	rcu_read_unlock();
	return match && !css_is_dying(&s->memcg->css) && !READ_ONCE(s->stale);
}

static int ub_mglru_sample(struct ub_mglru_scope *s, struct up_mglru_epoch *out)
{
	struct ub_region *r = s->region;
	struct mm_struct *mm = r->mm;
	struct vm_area_struct *vmas[2];
	struct ub_mglru_walk walk = { .scope = s };
	int rc;

	if (!ub_mglru_current(s) || !mmget_not_zero(mm))
		return -ESTALE;
	rc = mmap_read_lock_killable(mm);
	if (rc)
		goto put;
	rc = -ESTALE;
	if (!ub_mglru_current(s) || !ub_mglru_ranges(r, vmas))
		goto unlock;
	rc = -EOVERFLOW;
	if (s->seq == U64_MAX)
		goto unlock;
	out->seq = ++s->seq;
	out->nid = s->nid;
	for (unsigned int type = 0; type < 2; type++) {
		unsigned long end = type ? r->file_end : r->end;

		walk.file = type;
		walk.out = out->state[type];
		walk.start = type ? r->file_start : r->start;
		out->pages[type] = (end - walk.start) >> PAGE_SHIFT;
		rc = walk_page_range(mm, walk.start, end, &ub_mglru_walk_ops, &walk);
		/* A failed walk may have cleared a prefix of the range. */
		flush_tlb_range(vmas[type], walk.start, end);
		if (rc)
			break;
	}
	if (!ub_mglru_current(s))
		rc = -ESTALE;
unlock:
	mmap_read_unlock(mm);
put:
	mmput(mm);
	return rc;
}

static long ub_mglru_ioctl(struct ub_region *r, unsigned int cmd, unsigned long arg)
{
	struct up_mglru_query query;
	struct up_mglru_epoch *out = NULL;
	u32 nid = 0;
	int rc;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (cmd == UP_PRE_MGLRU_EPOCH) {
		if (copy_from_user(&query, (void __user *)arg, sizeof(query)))
			return -EFAULT;
		if (query.reserved || query.bytes != sizeof(*out))
			return -EINVAL;
		if (!query.data || !access_ok(u64_to_user_ptr(query.data), sizeof(*out)))
			return -EFAULT;
		out = kvzalloc(sizeof(*out), GFP_KERNEL);
		if (!out)
			return -ENOMEM;
	} else if (cmd == UP_PRE_MGLRU_ENABLE && get_user(nid, (u32 __user *)arg)) {
		return -EFAULT;
	}
	mutex_lock(&r->lock);
	if (cmd == UP_PRE_MGLRU_ENABLE) {
		rc = ub_mglru_enable(r, nid);
	} else if (!r->mglru) {
		rc = -EACCES;
	} else if (cmd == UP_PRE_MGLRU_REVOKE) {
		if (current->mm != r->mm) {
			rc = -EXDEV;
		} else {
			WRITE_ONCE(r->mglru->stale, true);
			rc = 0;
		}
	} else {
		rc = ub_mglru_sample(r->mglru, out);
	}
	mutex_unlock(&r->lock);
	if (!rc && out && copy_to_user(u64_to_user_ptr(query.data), out, sizeof(*out)))
		rc = -EFAULT;
	kvfree(out);
	return rc;
}
