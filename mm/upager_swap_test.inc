// SPDX-License-Identifier: GPL-2.0
/* Boot with kunit.autorun=0 and run via KUnit debugfs after swapon. This suite
 * has a private mm. It never publishes a job into the charge registry.
 */
static void ub_swap_test_unregister(void *data)
{
	struct ub_mglru_scope *s = data;

	mmu_notifier_unregister(&s->notifier, s->region->mm);
}

static int ub_swap_test_prepare(struct ub_ring_fixture *fixture, struct folio *f)
{
	struct ub_ring *b = &fixture->ring;
	struct ub_mglru_scope *s = b->scope;
	struct mm_struct *mm = s->region->mm;
	unsigned long addr = s->region->start;
	struct ub_ring_job *j = b->job;
	int rc;

	rc = ub_ring_ioctl(&fixture->file, UP_RING_REFRESH, 0);
	if (rc || b->cq->tail != 3 || !test_bit(0, s->eligible))
		return rc ?: -EINVAL;
	b->sq->cq_head = b->cq->tail;
	/* Model a claimed single-slot request. Use the real notifier,
	 * unmap, swap write and completion to build the DRAIN receipt.
	 */
	j->req = (struct up_mglru_apply){ .seq = s->ready, .count = 1 };
	j->anon = true;
	j->target[0] = (struct ub_unmap){ .mm = mm, .addr = addr, .stale = &s->stale };
	j->result.seq = s->ready;
	j->result.count = 1;
	s->ready = 0;
	b->phase = UB_JOB_RUNNING;

	folio_lock(f);
	if (folio_test_swapcache(f) || !folio_isolate_lru(f)) {
		folio_unlock(f);
		return -EBUSY;
	}
	rc = folio_alloc_swap(f);
	if (rc)
		goto unlock;
	folio_mark_dirty(f);
	if (!ub_try_to_unmap(f, &j->target[0])) {
		folio_free_swap(f);
		rc = -ESTALE;
		goto unlock;
	}
	j->cap.entry[0] = f->swap;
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
	if (!rc) {
		j->result.isolated = 1;
		j->result.pageout = 1;
		ub_ring_complete(b, 0);
		if (b->drain.pending != 1 || b->cq->tail != 4)
			return -ESTALE;
	}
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

	if (!s->memcg || !capable(CAP_SYS_ADMIN) || lru_gen_enabled() || !get_nr_swap_pages())
		kunit_skip(test, "Run after swapon with memcg and classic LRU");
	data = kunit_kmalloc(test, PAGE_SIZE, GFP_KERNEL);
	copy = kunit_kmalloc(test, PAGE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, data);
	KUNIT_ASSERT_NOT_NULL(test, copy);
	for (i = 0; i < PAGE_SIZE; i++)
		data[i] = i * 31 + i / 256 + 1;
	addr = kunit_vm_mmap(test, NULL, 0, 2 * PAGE_SIZE, PROT_READ | PROT_WRITE,
			    MAP_ANONYMOUS | MAP_PRIVATE, 0);
	KUNIT_ASSERT_NE(test, addr, 0UL);
	KUNIT_ASSERT_LT(test, addr, (unsigned long)TASK_SIZE);
	KUNIT_ASSERT_EQ(test, copy_to_user((void __user *)addr, data, PAGE_SIZE), 0UL);
	s->region->mm = current->mm;
	s->region->start = addr;
	s->region->end = addr + 2 * PAGE_SIZE;
	s->region->file_start = s->region->file_end = 0;
	s->notifier.ops = &ub_mglru_notifier_ops;
	KUNIT_ASSERT_EQ(test, mmu_notifier_register(&s->notifier, current->mm), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, ub_swap_test_unregister, s), 0);
	KUNIT_ASSERT_EQ(test, ub_ring_test_resize(b), 0);
	memset(b->sq, 0, sizeof(*b->sq));
	KUNIT_ASSERT_EQ(test, get_user_pages_unlocked(addr, 1, &page, FOLL_WRITE), 1L);
	f = page_folio(page);
	s->nid = folio_nid(f);
	lru_add_drain_all();
	rc = ub_swap_test_prepare(fixture, f);
	if (rc) {
		folio_put(f);
		KUNIT_FAIL(test, "swap preparation failed (%d)", rc);
		return;
	}
	mmap_read_lock(current->mm);
	/* Neither a changed swap key nor a moved page permits isolation. */
	b->drain.entry[0].val ^= 1;
	ub_drain_one(b, 0, 2, &res);
	b->drain.entry[0].val ^= 1;
	b->last->phys[0][0] ^= PAGE_SIZE;
	ub_drain_one(b, 0, 3, &res);
	b->last->phys[0][0] ^= PAGE_SIZE;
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

	KUNIT_ASSERT_EQ(test, s->generation - b->generation, 1ULL);
	KUNIT_ASSERT_EQ(test, b->cq->event[3].done.pageout, 1U);
	KUNIT_ASSERT_EQ(test, b->cq->event[3].done.reclaimed, 0U);
	/* Create and clear a real, disjoint PTE after the receipt was
	 * published. The inventory must still see this invalidation.
	 */
	if (IS_ENABLED(CONFIG_ADVISE_SYSCALLS)) {
		KUNIT_ASSERT_EQ(test, put_user(1, (u8 __user *)(addr + PAGE_SIZE)), 0);
		KUNIT_ASSERT_EQ(test, do_madvise(current->mm, addr + PAGE_SIZE,
						 PAGE_SIZE, MADV_DONTNEED), 0);
		KUNIT_ASSERT_GT(test, s->generation - b->generation, 1ULL);
		KUNIT_ASSERT_EQ(test, s->watch.seq, b->job->req.seq);
	}
	b->sq->cq_head = 4;
	b->sq->cmd[0] = b->job->req;
	smp_store_release(&b->sq->tail, 1U);
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&fixture->file, UP_RING_DRAIN, 0), 0);
	KUNIT_ASSERT_EQ(test, smp_load_acquire(&b->cq->tail), 5U);
	KUNIT_ASSERT_EQ(test, b->cq->event[4].op, UP_RING_DONE);
	KUNIT_ASSERT_EQ(test, b->cq->event[4].seq, b->job->req.seq);
	KUNIT_ASSERT_EQ(test, b->cq->event[4].done.status, 0);
	KUNIT_EXPECT_EQ(test, b->cq->event[4].done.isolated, 1U);
	KUNIT_EXPECT_EQ(test, b->cq->event[4].done.reclaimed, 1U);
	KUNIT_EXPECT_EQ(test, b->cq->event[4].done.pageout, 0U);
	KUNIT_EXPECT_EQ(test, s->watch.seq, 0ULL);
	b->sq->cmd[1] = b->job->req;
	smp_store_release(&b->sq->tail, 2U);
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&fixture->file, UP_RING_DRAIN, 0), 0);
	KUNIT_ASSERT_EQ(test, smp_load_acquire(&b->cq->tail), 6U);
	KUNIT_EXPECT_EQ(test, b->cq->event[5].done.status, -ESTALE);
	KUNIT_EXPECT_EQ(test, b->cq->event[5].done.reclaimed, 0U);
	mmap_read_lock(current->mm);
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
	b->sq->cq_head = b->cq->tail;
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&fixture->file, UP_RING_REFRESH, 0), 0);
	KUNIT_ASSERT_EQ(test, b->cq->tail, 9U);
	KUNIT_EXPECT_EQ(test, b->cq->event[7].op, UP_RING_MOD);
	KUNIT_EXPECT_EQ(test, b->cq->event[7].state, UP_MGLRU_SWAPPED);
	KUNIT_EXPECT_EQ(test, ub_image_phys(b->last, 0), 0ULL);
	KUNIT_ASSERT_EQ(test, copy_from_user(copy, (void __user *)addr, PAGE_SIZE), 0UL);
	KUNIT_EXPECT_MEMEQ(test, copy, data, PAGE_SIZE);
	b->sq->cq_head = b->cq->tail;
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&fixture->file, UP_RING_REFRESH, 0), 0);
	KUNIT_ASSERT_EQ(test, b->cq->tail, 12U);
	KUNIT_EXPECT_EQ(test, b->cq->event[10].op, UP_RING_MOD);
	KUNIT_EXPECT_TRUE(test, b->cq->event[10].state & UP_MGLRU_PRESENT);
	KUNIT_EXPECT_EQ(test, b->next->state[0][0], UP_MGLRU_SWAPPED);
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
