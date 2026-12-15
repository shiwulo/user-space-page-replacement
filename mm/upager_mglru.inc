// SPDX-License-Identifier: GPL-2.0
/* Userspace receives raw observations. Userspace owns generation
 * numbers, tier decisions, refault history and the eviction order.
 */
/* Only values are visible to the notifier. A receipt watches at most
 * one batch, including during DRAIN after its pending mask was consumed.
 * A zero sequence disables the watch. Protected by change_lock.
 */
struct ub_drain_watch {
	u64 seq;
	unsigned long expires;
	u16 slot[UP_MGLRU_BATCH];
	u8 count;
};

#include "upager_lru.h"

struct ub_mglru_scope {
	struct mmu_notifier notifier;
	struct ub_region *region;
	struct mem_cgroup *memcg;
	unsigned int nid;
	u64 seq, ready;
	DECLARE_BITMAP(eligible, 2 * UP_MGLRU_PAGES);
	DECLARE_BITMAP(waiting_file, UP_MGLRU_PAGES);
	u16 waiting_count;
	struct up_mglru_result result;
	wait_queue_head_t changed;
	spinlock_t change_lock;
	struct ub_drain_watch watch;
	u64 generation;
	unsigned int invalidating;
	bool stale, ring_open;
	/* Serialised by the region mutex. Only used by inventory tracing. */
	u16 trace_eligible, trace_off_lru;
	u8 trace_count;
};

static void ub_mglru_revoke(struct ub_mglru_scope *s)
{
	WRITE_ONCE(s->stale, true);
	wake_up_interruptible_poll(&s->changed, EPOLLHUP | EPOLLERR);
}

static void ub_mglru_release(struct mmu_notifier *mn, struct mm_struct *mm)
{
	ub_mglru_revoke(container_of(mn, struct ub_mglru_scope, notifier));
}

static bool ub_mglru_overlaps(struct ub_region *r, const struct mmu_notifier_range *range)
{
	return (range->start < r->end && range->end > r->start) ||
	       (r->file_end && range->start < r->file_end && range->end > r->file_start);
}

/* A completed swap write identifies a particular set of anonymous PTEs.
 * Only a disjoint CLEAR can preserve that receipt. Never grant it again
 * after another notification has invalidated it, even for nested ranges.
 */
static void ub_drain_invalidate(struct ub_mglru_scope *s,
				const struct mmu_notifier_range *range)
{
	struct ub_drain_watch *w = &s->watch;
	unsigned int i;

	lockdep_assert_held(&s->change_lock);
	if (!w->seq)
		return;
	if (range->event != MMU_NOTIFY_CLEAR || time_after_eq(jiffies, w->expires))
		goto invalidate;
	for (i = 0; i < w->count; i++) {
		unsigned long addr = s->region->start + ((unsigned long)w->slot[i] << PAGE_SHIFT);

		if (range->start < addr + PAGE_SIZE && range->end > addr)
			goto invalidate;
	}
	return;
invalidate:
	w->seq = 0;
}

/* Parallel and nested invalidations are possible. CLEAR (e.g. COW)
 * invalidates an address sample while preserving logical registration.
 * Never take the region mutex or access the ring from a notifier.
 */
static int ub_mglru_invalidate(struct mmu_notifier *mn,
			       const struct mmu_notifier_range *range)
{
	struct ub_mglru_scope *s = container_of(mn, struct ub_mglru_scope, notifier);
	unsigned long flags;

	if (!ub_mglru_overlaps(s->region, range))
		return 0;
	spin_lock_irqsave(&s->change_lock, flags);
	s->invalidating++;
	s->generation++;
	ub_drain_invalidate(s, range);
	spin_unlock_irqrestore(&s->change_lock, flags);
	if (range->event == MMU_NOTIFY_UNMAP)
		ub_mglru_revoke(s);
	else
		wake_up_interruptible_poll(&s->changed, EPOLLIN | EPOLLRDNORM | EPOLLPRI);
	return 0;
}

static void ub_mglru_invalidated(struct mmu_notifier *mn,
				 const struct mmu_notifier_range *range)
{
	struct ub_mglru_scope *s = container_of(mn, struct ub_mglru_scope, notifier);
	unsigned long flags;
	bool idle;

	if (!ub_mglru_overlaps(s->region, range))
		return;
	spin_lock_irqsave(&s->change_lock, flags);
	idle = !--s->invalidating;
	spin_unlock_irqrestore(&s->change_lock, flags);
	if (idle)
		wake_up_interruptible_poll(&s->changed, EPOLLIN | EPOLLRDNORM);
}

static const struct mmu_notifier_ops ub_mglru_notifier_ops = {
	.release = ub_mglru_release,
	.invalidate_range_start = ub_mglru_invalidate,
	.invalidate_range_end = ub_mglru_invalidated,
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

/* A read-only shared mmap of an O_RDONLY fd retains VM_MAYSHARE, but
 * mmap clears VM_SHARED. Do not accept a private mapping or a partial
 * last page. Revalidate the filesystem and bounds on every observation
 * and at consumption, in addition to the per-folio identity checks.
 */
static bool ub_regular_mapping(struct vm_area_struct *vma, unsigned long start,
			       unsigned long end)
{
	struct inode *inode;
	pgoff_t first;
	u64 pages;

	if (!vma || vma->vm_end < end || !vma->vm_file ||
	    !(vma->vm_flags & VM_READ) || !(vma->vm_flags & VM_MAYSHARE) ||
	    (vma->vm_flags & (VM_WRITE | VM_MAYWRITE | VM_SPECIAL | VM_HUGETLB)) ||
	    (vma->vm_file->f_mode & FMODE_WRITE))
		return false;
	inode = file_inode(vma->vm_file);
	if (!S_ISREG(inode->i_mode) || !sb_rdonly(inode->i_sb) || IS_DAX(inode) ||
	    vma->vm_file->f_mapping != inode->i_mapping)
		return false;
	first = linear_page_index(vma, start);
	pages = i_size_read(inode) >> PAGE_SHIFT;
	return first < pages && ((end - start) >> PAGE_SHIFT) <= pages - first;
}

static bool ub_mglru_ranges(struct ub_region *r, struct vm_area_struct **vmas)
{
	mmap_assert_locked(r->mm);
	vmas[0] = r->end ? vma_lookup(r->mm, r->start) : NULL;
	vmas[1] = NULL;
	if (r->end && !ub_private_range(vmas[0], r->end))
		return false;
	if (!r->mapping_file)
		return r->end != 0;
	vmas[1] = vma_lookup(r->mm, r->file_start);
	if (r->end ? !ub_read_mapping(vmas[1], r->file_end) :
	    !ub_regular_mapping(vmas[1], r->file_start, r->file_end))
		return false;
	return vmas[1]->vm_file == r->mapping_file &&
	       linear_page_index(vmas[1], r->file_start) == r->file_index;
}

/* Registration begins at ENABLE. Older SET operations do not authorize
 * per-offset observations, nor do they confer identity across a remap.
 */
static long ub_mglru_enable(struct ub_region *r, unsigned int nid, bool anon_only,
			    const struct up_mglru_file *reg)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vmas[2];
	struct ub_mglru_scope *s;
	unsigned long end = 0;
	int rc;

	if (nid >= MAX_NUMNODES || !node_state(nid, N_MEMORY))
		return -EINVAL;
	if (!mm)
		return -EXDEV;
	if (reg) {
		if (r->mm)
			return -EBUSY;
		if (!reg->pages || reg->pages > UP_MGLRU_PAGES ||
		    reg->start > ULONG_MAX || !PAGE_ALIGNED(reg->start) ||
		    check_add_overflow((unsigned long)reg->start,
				       (unsigned long)reg->pages << PAGE_SHIFT, &end))
			return -EINVAL;
	} else if (mm != r->mm || anon_only != !r->mapping_file) {
		return -EXDEV;
	}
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
	init_waitqueue_head(&s->changed);
	spin_lock_init(&s->change_lock);
	s->nid = nid;
	s->region = r;
	s->notifier.ops = &ub_mglru_notifier_ops;
	rc = mmap_write_lock_killable(mm);
	if (rc)
		goto fail;
	if (reg) {
		struct vm_area_struct *vma = vma_lookup(mm, reg->start);

		if (!ub_regular_mapping(vma, reg->start, end)) {
			rc = -EINVAL;
			goto unlock;
		}
		/* Notifier callbacks need immutable bounds before registration.
		 * Publish references to lockless readers only after success.
		 */
		r->file_start = reg->start;
		r->file_end = end;
		r->file_index = linear_page_index(vma, reg->start);
		rc = __mmu_notifier_register(&s->notifier, mm);
		if (rc) {
			r->file_start = r->file_end = 0;
			r->file_index = 0;
			goto unlock;
		}
		mmgrab(mm);
		smp_store_release(&r->mm, mm);
		smp_store_release(&r->mapping_file, get_file(vma->vm_file));
	} else if (!ub_mglru_ranges(r, vmas)) {
		rc = -EXDEV;
	} else {
		rc = __mmu_notifier_register(&s->notifier, mm);
	}
	if (!rc)
		r->mglru = s;
unlock:
	mmap_write_unlock(mm);
	if (!rc)
		return 0;
fail:
	if (s->memcg)
		css_put(&s->memcg->css);
	kfree(s);
	return rc;
}

/* Logical slot numbers stay sparse. Only the kernel's two private
 * snapshots are packed. A standalone EPOCH points state at the ABI
 * arrays and has no physical address rows or trailing storage.
 */
struct ub_ring_image {
	u64 seq;
	u32 pages[2];
	u64 *phys[2];
	u16 *state[2];
	u64 storage[];
};

static u64 ub_image_phys(const struct ub_ring_image *img, u16 slot)
{
	unsigned int type = slot / UP_MGLRU_PAGES;
	unsigned int index = slot % UP_MGLRU_PAGES;

	if (type >= ARRAY_SIZE(img->pages) || index >= img->pages[type])
		return 0;
	return img->phys[type][index];
}

struct ub_mglru_walk {
	struct ub_mglru_scope *scope;
	u16 *out;
	u64 *phys;
	unsigned long start;
	bool file;
	u16 off_lru;
};

static DEFINE_STATIC_KEY_FALSE(ub_trace_inventory);
static DEFINE_STATIC_KEY_FALSE(ub_lru_rejoin);

static int __init ub_lru_rejoin_setup(char *arg)
{
	if (!strcmp(arg, "1"))
		static_branch_enable(&ub_lru_rejoin);
	return 1;
}
__setup("upager_lru_rejoin=", ub_lru_rejoin_setup);

static int __init ub_trace_inventory_setup(char *arg)
{
	if (!strcmp(arg, "1"))
		static_branch_enable(&ub_trace_inventory);
	return 1;
}
__setup("upager_inventory_trace=", ub_trace_inventory_setup);

/* Count the actual failed predicate. A second read could see an LRU
 * insertion that raced the PTE walk. Do not log from inside that walk.
 */
static inline bool ub_mglru_on_lru(struct ub_mglru_walk *w, struct folio *f,
				  unsigned long slot)
{
	bool on_lru = folio_test_lru(f);

	if (w->file && !on_lru && (static_branch_unlikely(&ub_trace_inventory) ||
				   static_branch_unlikely(&ub_lru_rejoin))) {
		w->off_lru++;
		if (static_branch_unlikely(&ub_lru_rejoin) && w->phys)
			__set_bit(slot, w->scope->waiting_file);
	}
	return on_lru;
}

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
	if (!lru_gen_enabled() && folio_evictable(f) && ub_mglru_on_lru(w, f, i) &&
	    !folio_test_unevictable(f) &&
	    !folio_maybe_dma_pinned(f) && !(bits & UP_MGLRU_WRITEBACK) &&
	    folio_mapcount(f) == 1 &&
	    (w->file ? !(bits & UP_MGLRU_DIRTY) : folio_test_swapbacked(f)))
		bits |= UP_MGLRU_ELIGIBLE;
	if (bits & UP_MGLRU_ELIGIBLE) {
		unsigned long slot = i + w->file * UP_MGLRU_PAGES;

		__set_bit(slot, s->eligible);
		if (w->phys)
			w->phys[i] = (u64)folio_pfn(f) << PAGE_SHIFT;
	}
	folio_unlock(f);
	w->out[i] = bits;
	return 0;
}

static const struct mm_walk_ops ub_mglru_walk_ops = {
	.pmd_entry = ub_epoch_pmd,
	.pte_entry = ub_mglru_pte,
	.walk_lock = PGWALK_RDLOCK,
};

static int ub_mglru_sample_range(struct ub_mglru_walk *w, struct vm_area_struct *vma,
				  unsigned long end)
{
	unsigned long pages = (end - w->start) >> PAGE_SHIFT;
	int rc;

	/* Both ring images start zeroed. Only the immutable registered slots
	 * are ever sampled or compared. Clear their old state even for holes.
	 * A standalone EPOCH uses a fresh zeroed buffer and no address array.
	 */
	if (w->phys) {
		memset(w->out, 0, pages * sizeof(*w->out));
		memset(w->phys, 0, pages * sizeof(*w->phys));
	}
	rc = walk_page_range(vma->vm_mm, w->start, end, &ub_mglru_walk_ops, w);
	/* Other reclaimers can clear young without a flush on x86.
	 * Keep a full sampling boundary even on a quiet or failed walk.
	 */
	flush_tlb_range(vma, w->start, end);
	return rc;
}

static bool ub_mglru_current(struct ub_mglru_scope *s)
{
	struct mm_struct *mm = s->region->mm;
	bool match;

	rcu_read_lock();
	match = mem_cgroup_from_task(rcu_dereference(mm->owner)) == s->memcg;
	rcu_read_unlock();
	return match && !css_is_dying(&s->memcg->css) && !READ_ONCE(s->stale);
}

/* Report the sampled inventory, before the ring checks its generation and
 * publishes the delta. Correlate seq with userspace to verify delivery.
 */
static noinline void ub_inventory_log(struct ub_mglru_scope *s,
				      struct ub_ring_image *out, u16 off_lru)
{
	unsigned int count;

	if (!out->pages[1] || s->trace_count == 16)
		return;
	count = bitmap_weight(s->eligible + BIT_WORD(UP_MGLRU_PAGES), out->pages[1]);
	if (s->trace_count && s->trace_eligible == count && s->trace_off_lru == off_lru)
		return;
	s->trace_eligible = count;
	s->trace_off_lru = off_lru;
	s->trace_count++;
	pr_info("UP_INVENTORY event=%u cgid=%llu seq=%llu pages=%u eligible=%u off_lru=%u\n",
		s->trace_count, cgroup_id(s->memcg->css.cgroup), out->seq,
		out->pages[1], count, off_lru);
	if (s->trace_count == 1)
		dump_stack();
}

static int ub_mglru_sample(struct ub_mglru_scope *s, struct ub_ring_image *out)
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
	s->ready = 0;
	bitmap_zero(s->eligible, 2 * UP_MGLRU_PAGES);
	if (static_branch_unlikely(&ub_lru_rejoin))
		bitmap_zero(s->waiting_file, UP_MGLRU_PAGES);
	out->seq = ++s->seq;
	for (unsigned int type = 0; type < ARRAY_SIZE(vmas); type++) {
		unsigned long end = type ? r->file_end : r->end;

		if (!vmas[type]) {
			if (out->pages[type]) {
				rc = -ESTALE;
				break;
			}
			continue;
		}
		walk.file = type;
		walk.out = out->state[type];
		walk.phys = out->phys[type];
		walk.start = type ? r->file_start : r->start;
		if (out->pages[type] != (end - walk.start) >> PAGE_SHIFT) {
			rc = -ESTALE;
			break;
		}
		rc = ub_mglru_sample_range(&walk, vmas[type], end);
		if (rc)
			break;
	}
	if (!ub_mglru_current(s))
		rc = -ESTALE;
unlock:
	mmap_read_unlock(mm);
put:
	mmput(mm);
	if (static_branch_unlikely(&ub_lru_rejoin) && !rc)
		s->waiting_count = walk.off_lru;
	if (static_branch_unlikely(&ub_trace_inventory) && !rc)
		ub_inventory_log(s, out, walk.off_lru);
	return rc;
}

/* References last only from the live PTE lookup to isolation. A cookie
 * identifies a slot in a registered logical mapping, never a struct page.
 */
struct ub_mglru_lookup {
	struct folio *folio;
	bool recent;
};

static int ub_mglru_lookup_pte(pte_t *ptep, unsigned long addr, unsigned long end,
				struct mm_walk *walk)
{
	struct ub_mglru_lookup *lookup = walk->private;
	pte_t pte = ptep_get(ptep);
	struct page *page;
	struct folio *f;

	if (!pte_present(pte))
		return 0;
	/* Do not consume a new access on a nomination from the old epoch. */
	if (pte_young(pte)) {
		lookup->recent = true;
		return 0;
	}
	page = vm_normal_page(walk->vma, addr, pte);
	if (!page)
		return 0;
	f = page_folio(page);
	if (!folio_test_large(f) && !folio_test_ksm(f) && folio_try_get(f))
		lookup->folio = f;
	return 0;
}

static const struct mm_walk_ops ub_mglru_lookup_ops = {
	.pmd_entry = ub_epoch_pmd,
	.pte_entry = ub_mglru_lookup_pte,
	.walk_lock = PGWALK_RDLOCK,
};

static bool ub_mglru_isolate(struct ub_mglru_scope *s, struct folio *f, u16 slot,
			     struct scan_control *sc, struct list_head *list,
			     bool *active, bool inactive_only)
{
	struct lruvec *lv = mem_cgroup_lruvec(s->memcg, NODE_DATA(s->nid));
	bool file = slot >= UP_MGLRU_PAGES;
	bool isolated = false;
	enum lru_list lru = file ? LRU_INACTIVE_FILE : LRU_INACTIVE_ANON;

	spin_lock_irq(&lv->lru_lock);
	if (folio_mapcount(f) != 1 || folio_test_large(f) || folio_test_ksm(f))
		goto unlock;
	if (file) {
		if (folio_mapping(f) != s->region->mapping_file->f_mapping ||
		    f->index != s->region->file_index + (slot - UP_MGLRU_PAGES))
			goto unlock;
	} else if (!folio_test_anon(f) || !folio_test_swapbacked(f)) {
		goto unlock;
	}
	if (folio_test_active(f)) {
		if (inactive_only)
			goto unlock;
		lru++;
	}
	isolated = up_classic_isolate(f, lv, sc, list, lru);
	/* up_classic_isolate pushes at head, reclaim consumes from tail. */
	if (isolated)
		*active = folio_test_clear_active(f);
unlock:
	spin_unlock_irq(&lv->lru_lock);
	return isolated;
}

static int ub_mglru_validate_seq(const struct ub_mglru_scope *s,
				 const struct up_mglru_apply *req, u64 seq)
{
	unsigned int i, j;

	if (!req->count || req->count > UP_MGLRU_BATCH || req->reserved ||
	    memchr_inv(req->slot + req->count, 0,
		       (UP_MGLRU_BATCH - req->count) * sizeof(req->slot[0])))
		return -EINVAL;
	if (!req->seq || req->seq != seq)
		return -ESTALE;
	for (i = 0; i < req->count; i++) {
		if (req->slot[i] >= 2 * UP_MGLRU_PAGES ||
		    !test_bit(req->slot[i], s->eligible))
			return -EINVAL;
		for (j = 0; j < i; j++)
			if (req->slot[j] == req->slot[i])
				return -EINVAL;
	}
	return 0;
}

static int ub_mglru_validate(const struct ub_mglru_scope *s,
			     const struct up_mglru_apply *req)
{
	return ub_mglru_validate_seq(s, req, s->ready);
}

/* Explicit, proactive requests only. No native page may substitute for an
 * ineligible pick. As with reclaim_pages(), drop all mapping locks before
 * unmapping or issuing I/O. The isolation reference is the only extra ref
 * held during reclaim. No callback into the userspace policy is needed.
 */
static int ub_mglru_apply(struct ub_mglru_scope *s, const struct up_mglru_apply *req,
			   const struct ub_ring_image *img, u64 generation)
{
	struct ub_region *r = s->region;
	struct mm_struct *mm = r->mm;
	struct vm_area_struct *vmas[2];
	struct up_mglru_result result = { .seq = req->seq, .count = req->count };
	struct scan_control sc = {
		.gfp_mask = GFP_KERNEL,
		.may_writepage = 1, .may_unmap = 1, .may_swap = 1,
		.no_demotion = 1, .proactive = 1,
		.target_mem_cgroup = s->memcg,
		.reclaim_idx = MAX_NR_ZONES - 1,
	};
	struct ub_capture *cap;
	struct reclaim_stat stat;
	unsigned int i, noreclaim;
	bool active[UP_MGLRU_BATCH] = {};
	LIST_HEAD(list);
	int rc;

	BUILD_BUG_ON(UP_MGLRU_BATCH > SWAP_CLUSTER_MAX);
	if (!ub_mglru_current(s))
		return -ESTALE;
	rc = ub_mglru_validate(s, req);
	if (rc)
		return rc;
	if (lru_gen_enabled())
		return -EOPNOTSUPP;
	cap = kzalloc(sizeof(*cap), GFP_KERNEL);
	if (!cap)
		return -ENOMEM;
	cap->exact = kcalloc(req->count, sizeof(*cap->exact), GFP_KERNEL);
	if (!cap->exact) {
		kfree(cap);
		return -ENOMEM;
	}
	cap->count = req->count;
	rc = -ESTALE;
	if (!mmget_not_zero(mm))
		goto free;
	rc = mmap_read_lock_killable(mm);
	if (rc)
		goto put;
	rc = -ESTALE;
	if (!ub_mglru_current(s) || !ub_mglru_ranges(r, vmas))
		goto unlock;

	/* Validate all logical locations before changing any LRU. */
	for (i = 0; i < req->count; i++) {
		struct ub_mglru_lookup lookup = {};
		u16 slot = req->slot[i];
		unsigned long start = slot >= UP_MGLRU_PAGES ? r->file_start : r->start;
		unsigned long addr = start + ((unsigned long)(slot % UP_MGLRU_PAGES) << PAGE_SHIFT);

		cap->exact[i].mm = mm;
		cap->exact[i].stale = &s->stale;
		cap->exact[i].addr = addr;
		rc = walk_page_range(mm, addr, addr + PAGE_SIZE, &ub_mglru_lookup_ops, &lookup);
		cap->original[i] = lookup.folio;
		if (rc)
			goto unlock;
		if (img && lookup.folio &&
		    ub_image_phys(img, slot) != (u64)folio_pfn(lookup.folio) << PAGE_SHIFT) {
			rc = -ESTALE;
			goto unlock;
		}
		if (lookup.recent)
			result.recent |= BIT(i);
	}
	rc = -ESTALE;
	if (!ub_mglru_current(s))
		goto unlock;
	if (img && generation != READ_ONCE(s->generation))
		goto unlock;
	s->ready = 0;
	for (i = 0; i < req->count; i++) {
		struct folio *f = cap->original[i];

		if (!f)
			continue;
		if (ub_mglru_isolate(s, f, req->slot[i], &sc, &list, &active[i], false))
			result.isolated |= BIT(i);
		else
			cap->original[i] = NULL;
		folio_put(f);
	}
	mmap_read_unlock(mm);
	if (result.isolated) {
		noreclaim = memalloc_noreclaim_save();
		__shrink_folio_list(&list, NODE_DATA(s->nid), &sc, &stat, true, s->memcg, cap);
		while (!list_empty(&list)) {
			struct folio *f = lru_to_folio(&list);

			list_del(&f->lru);
			for (i = 0; i < req->count; i++)
				if (cap->original[i] == f && active[i])
					folio_set_active(f);
			folio_putback_lru(f);
		}
		memalloc_noreclaim_restore(noreclaim);
		trace_mm_vmscan_reclaim_pages(s->nid, sc.nr_scanned,
					       hweight_long(cap->reclaimed), &stat);
	}
	for (i = 0; i < req->count; i++)
		if (cap->exact[i].recent)
			result.recent |= BIT(i);
	result.reclaimed = cap->reclaimed;
	result.pageout = cap->sent;
	s->result = result;
	rc = 0;
	goto put;
unlock:
	mmap_read_unlock(mm);
	for (i = 0; i < req->count; i++)
		if (cap->original[i])
			folio_put(cap->original[i]);
put:
	mmput(mm);
free:
	kfree(cap->exact);
	kfree(cap);
	return rc;
}

#include "upager_ring.inc"

static long ub_mglru_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ub_region *r = file->private_data;
	struct up_mglru_query query;
	struct up_mglru_file reg;
	struct up_mglru_apply req;
	struct up_mglru_result result;
	struct up_mglru_epoch *out = NULL;
	bool enable = cmd == UP_PRE_MGLRU_ENABLE || cmd == UP_PRE_MGLRU_ENABLE_ANON;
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
	} else if (cmd == UP_PRE_MGLRU_APPLY) {
		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
	} else if (cmd == UP_PRE_MGLRU_ENABLE_FILE) {
		if (copy_from_user(&reg, (void __user *)arg, sizeof(reg)))
			return -EFAULT;
	} else if (enable && get_user(nid, (u32 __user *)arg)) {
		return -EFAULT;
	}
	mutex_lock(&r->lock);
	if (cmd == UP_PRE_MGLRU_ENABLE_FILE) {
		rc = ub_mglru_enable(r, reg.nid, false, &reg);
	} else if (enable) {
		rc = ub_mglru_enable(r, nid, cmd == UP_PRE_MGLRU_ENABLE_ANON, NULL);
	} else if (!r->mglru) {
		rc = -EACCES;
	} else if (cmd == UP_PRE_MGLRU_RING) {
		rc = arg ? -EINVAL : ub_ring_open(file);
	} else if (r->mglru->ring_open &&
		   (cmd == UP_PRE_MGLRU_APPLY || cmd == UP_PRE_MGLRU_EPOCH)) {
		rc = -EBUSY;
	} else if (cmd == UP_PRE_MGLRU_APPLY) {
		rc = ub_mglru_apply(r->mglru, &req, NULL, 0);
	} else if (cmd == UP_PRE_MGLRU_RESULT) {
		result = r->mglru->result;
		rc = result.seq ? 0 : -EAGAIN;
	} else if (cmd == UP_PRE_MGLRU_REVOKE) {
		if (current->mm != r->mm) {
			rc = -EXDEV;
		} else {
			ub_mglru_revoke(r->mglru);
			rc = 0;
		}
	} else {
		struct ub_ring_image view = {
			.pages = { (r->end - r->start) >> PAGE_SHIFT,
				   (r->file_end - r->file_start) >> PAGE_SHIFT },
			.state = { out->state[0], out->state[1] },
		};

		rc = ub_mglru_sample(r->mglru, &view);
		out->seq = view.seq;
		out->nid = r->mglru->nid;
		memcpy(out->pages, view.pages, sizeof(out->pages));
	}
	mutex_unlock(&r->lock);
	if (!rc && cmd == UP_PRE_MGLRU_RESULT &&
	    copy_to_user((void __user *)arg, &result, sizeof(result)))
		rc = -EFAULT;
	if (!rc && out) {
		if (copy_to_user(u64_to_user_ptr(query.data), out, sizeof(*out))) {
			rc = -EFAULT;
		} else {
			/* Do not arm a partially delivered, stale or superseded epoch. */
			mutex_lock(&r->lock);
			if (r->mglru->ring_open || r->mglru->seq != out->seq ||
			    !ub_mglru_current(r->mglru))
				rc = -ESTALE;
			else
				r->mglru->ready = out->seq;
			mutex_unlock(&r->lock);
		}
	}
	kvfree(out);
	return rc;
}
