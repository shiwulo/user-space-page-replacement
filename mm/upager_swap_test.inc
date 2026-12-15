// SPDX-License-Identifier: GPL-2.0
/* Boot with kunit.autorun=0 and run via KUnit debugfs after swapon. This suite
 * has a private mm. It never publishes a job into the charge registry.
 */
#include <linux/mman.h>

static int ub_swap_test_prepare(struct ub_ring *b, struct folio *f)
{
	struct ub_mglru_scope *s = b->scope;
	struct mm_struct *mm = s->region->mm;
	unsigned long addr = s->region->start;
	struct ub_unmap target = { .mm = mm, .addr = addr, .stale = &s->stale };
	struct ub_mglru_walk walk = {
		.scope = s, .start = addr, .phys = b->last->phys, .out = b->last->epoch.state[0],
	};
	struct vm_area_struct *vma;
	int rc;

	mmap_read_lock(mm);
	vma = vma_lookup(mm, addr);
	rc = walk_page_range(mm, addr, addr + PAGE_SIZE, &ub_mglru_walk_ops, &walk);
	if (vma)
		flush_tlb_range(vma, addr, addr + PAGE_SIZE);
	mmap_read_unlock(mm);
	if (rc || !test_bit(0, s->eligible))
		return rc ?: -EINVAL;

	folio_lock(f);
	if (folio_test_swapcache(f) || !folio_isolate_lru(f)) {
		folio_unlock(f);
		return -EBUSY;
	}
	rc = folio_alloc_swap(f);
	if (rc)
		goto unlock;
	folio_mark_dirty(f);
	if (!ub_try_to_unmap(f, &target)) {
		folio_free_swap(f);
		rc = -ESTALE;
		goto unlock;
	}
	b->drain.entry[0] = f->swap;
	if (!folio_clear_dirty_for_io(f)) {
		rc = -EIO;
		goto unlock;
	}
	rc = swap_writeout(f, NULL);
	if (rc == AOP_WRITEPAGE_ACTIVATE)
		goto unlock;
	folio_wait_writeback(f);
	goto putback;
unlock:
	folio_unlock(f);
putback:
	folio_putback_lru(f);
	lru_add_drain_all();
	return rc;
}

static void ub_swap_test_remove(struct kunit *test)
{
	struct ub_ring_fixture *fixture = test->priv;
	struct ub_ring *b = &fixture->ring;
	struct ub_mglru_scope *s = b->scope;
	struct up_mglru_result res = {};
	struct page *page;
	struct folio *f, *cached;
	unsigned long addr;
	u8 *data, *copy;
	pte_t *ptep;
	spinlock_t *ptl;
	unsigned int i;
	int rc;

	if (!s->memcg || lru_gen_enabled() || !get_nr_swap_pages())
		kunit_skip(test, "Run after swapon with memcg and classic LRU");
	data = kunit_kmalloc(test, PAGE_SIZE, GFP_KERNEL);
	copy = kunit_kmalloc(test, PAGE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, data);
	KUNIT_ASSERT_NOT_NULL(test, copy);
	for (i = 0; i < PAGE_SIZE; i++)
		data[i] = i * 31 + i / 256 + 1;
	addr = kunit_vm_mmap(test, NULL, 0, PAGE_SIZE, PROT_READ | PROT_WRITE,
			    MAP_ANONYMOUS | MAP_PRIVATE, 0);
	KUNIT_ASSERT_NE(test, addr, 0UL);
	KUNIT_ASSERT_LT(test, addr, (unsigned long)TASK_SIZE);
	KUNIT_ASSERT_EQ(test, copy_to_user((void __user *)addr, data, PAGE_SIZE), 0UL);
	KUNIT_ASSERT_EQ(test, get_user_pages_unlocked(addr, 1, &page, FOLL_WRITE), 1L);
	f = page_folio(page);
	s->region->mm = current->mm;
	s->region->start = addr;
	s->region->end = addr + PAGE_SIZE;
	s->nid = folio_nid(f);
	lru_add_drain_all();
	rc = ub_swap_test_prepare(b, f);
	if (rc) {
		folio_put(f);
		KUNIT_FAIL(test, "swap preparation failed (%d)", rc);
		return;
	}
	b->drain.expires = jiffies + 10 * HZ;
	mmap_read_lock(current->mm);
	/* Neither a changed swap key nor a moved page permits isolation. */
	b->drain.entry[0].val ^= 1;
	ub_drain_one(b, 0, 2, &res);
	b->drain.entry[0].val ^= 1;
	b->last->phys[0] ^= PAGE_SIZE;
	ub_drain_one(b, 0, 3, &res);
	b->last->phys[0] ^= PAGE_SIZE;
	/* An extra GUP reference must block the final freeze. */
	ub_drain_one(b, 0, 0, &res);
	mmap_read_unlock(current->mm);
	lru_add_drain_all();
	/* End-writeback can drop its reference after waking its waiters. */
	for (i = 0; i < 100 && folio_ref_count(f) > 2; i++)
		usleep_range(100, 200);
	folio_put(f);
	KUNIT_ASSERT_EQ(test, res.isolated, 1U);
	KUNIT_ASSERT_EQ(test, res.reclaimed, 0U);

	mmap_read_lock(current->mm);
	ub_drain_one(b, 0, 1, &res);
	ptep = ub_drain_lock_pte(current->mm, addr, b->drain.entry[0], &ptl);
	if (!ptep) {
		mmap_read_unlock(current->mm);
		KUNIT_FAIL(test, "exclusive swap PTE lost");
		return;
	}
	cached = swap_cache_get_folio(b->drain.entry[0]);
	pte_unmap_unlock(ptep, ptl);
	mmap_read_unlock(current->mm);
	if (cached)
		folio_put(cached);
	KUNIT_EXPECT_PTR_EQ(test, cached, NULL);
	KUNIT_EXPECT_EQ(test, res.isolated, 3U);
	KUNIT_EXPECT_EQ(test, res.reclaimed, 2U);
	KUNIT_EXPECT_EQ(test, res.pageout, 0U);
	KUNIT_ASSERT_EQ(test, copy_from_user(copy, (void __user *)addr, PAGE_SIZE), 0UL);
	KUNIT_EXPECT_MEMEQ(test, copy, data, PAGE_SIZE);
}

static struct kunit_case ub_swap_cases[] = {
	KUNIT_CASE(ub_swap_test_remove),
	{}
};

static struct kunit_suite ub_swap_suite = {
	.name = "upager-swap",
	.init = ub_ring_test_init,
	.test_cases = ub_swap_cases,
};

kunit_test_suite(ub_swap_suite);
