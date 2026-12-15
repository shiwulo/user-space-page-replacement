// SPDX-License-Identifier: GPL-2.0
/* Only a boot-time suite may publish a mock file in the charge registry.
 * No task owns the test mm, and no kswapd can match its node.
 */
#include <kunit/test.h>

struct ub_ring_fixture {
	struct ub_ring ring;
	struct ub_ring_job job;
	struct ub_region region;
	struct ub_mglru_scope scope;
	struct up_ring_sq sq;
	struct file file;
};

static void ub_ring_test_cleanup(void *data)
{
	struct ub_ring *b = data;

	cancel_delayed_work_sync(&b->timeout);
	ub_ring_unpublish(b);
	mem_cgroup_put(b->scope->memcg);
	vfree(b->cq);
	vfree(b->last);
}

static int ub_ring_test_init(struct kunit *test)
{
	struct ub_ring_fixture *f;
	struct ub_ring *b;
	struct up_mglru_apply *req;
	int rc;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	test->priv = f;
	b = &f->ring;
	f->file.private_data = b;
	b->job = &f->job;
	b->scope = &f->scope;
	b->sq = &f->sq;
	f->scope.region = &f->region;
	f->scope.nid = NUMA_NO_NODE;
	f->region.start = 11 * PAGE_SIZE;
	f->region.end = f->region.start + UP_MGLRU_PAGES * PAGE_SIZE;
	f->region.file_start = f->region.end + 17 * PAGE_SIZE;
	f->region.file_end = f->region.file_start + UP_MGLRU_PAGES * PAGE_SIZE;
	f->region.mm = kunit_kzalloc(test, sizeof(*f->region.mm), GFP_KERNEL);
	if (!f->region.mm)
		return -ENOMEM;
	/* Only the owner is queried. Zero mm_users prevents a page walk. */
	RCU_INIT_POINTER(f->region.mm->owner, current);
	f->scope.memcg = get_mem_cgroup_from_current();
	mutex_init(&f->region.lock);
	spin_lock_init(&f->scope.change_lock);
	init_waitqueue_head(&f->scope.changed);
	INIT_DELAYED_WORK(&b->timeout, ub_ring_expire);
	rc = kunit_add_action_or_reset(test, ub_ring_test_cleanup, b);
	if (rc)
		return rc;
	b->cq = vzalloc(sizeof(*b->cq));
	b->last = vzalloc(sizeof(*b->last));
	if (!b->cq || !b->last)
		return -ENOMEM;
	req = &f->sq.cmd[0];
	req->seq = 42;
	req->count = 2;
	req->slot[0] = UP_MGLRU_PAGES + 1;
	req->slot[1] = 2 * UP_MGLRU_PAGES - 1;
	__set_bit(req->slot[0], f->scope.eligible);
	__set_bit(req->slot[1], f->scope.eligible);
	f->scope.ready = req->seq;
	f->sq.tail = 1;
	return 0;
}

static void ub_ring_test_validate(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_mglru_apply req = f->sq.cmd[0];

	KUNIT_ASSERT_EQ(test, ub_mglru_validate(&f->scope, &req), 0);
	req.seq++;
	KUNIT_EXPECT_EQ(test, ub_mglru_validate(&f->scope, &req), -ESTALE);
	req.seq--;
	req.reserved = 1;
	KUNIT_EXPECT_EQ(test, ub_mglru_validate(&f->scope, &req), -EINVAL);
	req.reserved = 0;
	req.slot[UP_MGLRU_BATCH - 1] = 1;
	KUNIT_EXPECT_EQ(test, ub_mglru_validate(&f->scope, &req), -EINVAL);
	req.slot[UP_MGLRU_BATCH - 1] = 0;
	req.slot[1] = req.slot[0];
	KUNIT_EXPECT_EQ(test, ub_mglru_validate(&f->scope, &req), -EINVAL);
	req.slot[1] = UP_MGLRU_PAGES;
	KUNIT_EXPECT_EQ(test, ub_mglru_validate(&f->scope, &req), -EINVAL);
	req.slot[1] = 2 * UP_MGLRU_PAGES;
	KUNIT_EXPECT_EQ(test, ub_mglru_validate(&f->scope, &req), -EINVAL);
	req = (struct up_mglru_apply){ .seq = f->scope.ready };
	KUNIT_EXPECT_EQ(test, ub_mglru_validate(&f->scope, &req), -EINVAL);
	req.count = UP_MGLRU_BATCH + 1;
	KUNIT_EXPECT_EQ(test, ub_mglru_validate(&f->scope, &req), -EINVAL);
}

static void ub_ring_test_done(struct kunit *test, u32 pos, int status)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_cq *cq = f->ring.cq;
	struct up_ring_event *e = &cq->event[pos & (UP_RING_CQ_SIZE - 1)];

	KUNIT_ASSERT_EQ(test, smp_load_acquire(&cq->tail), pos + 1);
	KUNIT_EXPECT_EQ(test, e->op, UP_RING_DONE);
	KUNIT_EXPECT_EQ(test, e->seq, 42ULL);
	KUNIT_EXPECT_EQ(test, e->done.count, 2U);
	KUNIT_EXPECT_EQ(test, e->done.status, status);
	KUNIT_EXPECT_EQ(test, e->done.isolated, 0U);
	KUNIT_EXPECT_EQ(test, e->done.pageout, 0U);
	KUNIT_EXPECT_EQ(test, e->done.reclaimed, 0U);
	KUNIT_EXPECT_EQ(test, e->done.recent, 0U);
	KUNIT_EXPECT_EQ(test, ub_ring_phase(&f->ring), UB_JOB_IDLE);
}

static void ub_ring_test_indices(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_cq *cq = f->ring.cq;

	if (!f->scope.memcg || !capable(CAP_SYS_ADMIN))
		kunit_skip(test, "Ring ioctls need memcg and CAP_SYS_ADMIN");
	f->sq.tail = UP_RING_SQ_SIZE + 1;
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ENTER, 0), -EINVAL);
	f->sq.tail = 1;
	f->sq.cq_head = 1;
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ARM, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, cq->flags, 0U);
	f->sq.cq_head = 0;
	cq->tail = UP_RING_CQ_SIZE;
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ARM, 0), -ENOSPC);
	KUNIT_EXPECT_EQ(test, cq->flags, UP_RING_OVERFLOW);
	KUNIT_EXPECT_EQ(test, f->scope.ready, 0ULL);
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_RESYNC, 0), -EBUSY);
	f->sq.cq_head = cq->tail;
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ENTER, 0), -ENOSPC);
	KUNIT_EXPECT_EQ(test, cq->overflows, 1ULL);
	KUNIT_EXPECT_EQ(test, cq->sq_head, 0U);
	KUNIT_EXPECT_EQ(test, cq->tail, (u32)UP_RING_CQ_SIZE);
}

static void ub_ring_test_wrap(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_cq *cq = f->ring.cq;

	if (!f->scope.memcg || !capable(CAP_SYS_ADMIN))
		kunit_skip(test, "Ring ioctls need memcg and CAP_SYS_ADMIN");
	f->sq.cmd[UP_RING_SQ_SIZE - 1] = f->sq.cmd[0];
	f->sq.cmd[0].seq = 0;
	cq->sq_head = U32_MAX;
	f->sq.tail = 0;
	cq->tail = U32_MAX;
	f->sq.cq_head = U32_MAX;
	f->scope.generation++;
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ENTER, 0), 0);
	KUNIT_EXPECT_EQ(test, cq->sq_head, 0U);
	ub_ring_test_done(test, U32_MAX, -ESTALE);
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ENTER, 0), -EAGAIN);
}

static void ub_ring_test_require_arm(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;

	if (!f->scope.memcg || !capable(CAP_SYS_ADMIN))
		kunit_skip(test, "Ring ioctls need memcg and CAP_SYS_ADMIN");
	if (READ_ONCE(ub_nr_armed))
		kunit_skip(test, "Charge registry in use");
	if (lru_gen_enabled())
		kunit_skip(test, "ARM requires the classic LRU");
}

static void ub_ring_test_publish(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring *b = &f->ring;

	ub_ring_test_require_arm(test);
	f->scope.invalidating = 1;
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ARM, 0), -ESTALE);
	KUNIT_EXPECT_EQ(test, b->cq->sq_head, 0U);
	KUNIT_EXPECT_EQ(test, f->scope.ready, 42ULL);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&b->timeout));
	f->scope.invalidating = 0;
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ARM, 0), 0);
	KUNIT_EXPECT_EQ(test, b->cq->sq_head, 1U);
	KUNIT_EXPECT_EQ(test, f->scope.ready, 0ULL);
	f->sq.cmd[0].seq++;
	KUNIT_EXPECT_EQ(test, f->job.req.seq, 42ULL);
	KUNIT_ASSERT_EQ(test, ub_ring_phase(b), UB_JOB_ARMED);
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(&b->timeout));
}

static void ub_ring_test_expiry(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;

	ub_ring_test_publish(test);
	/* Force execution of the actual queued callback without a timed sleep. */
	flush_delayed_work(&f->ring.timeout);
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_CANCEL, 0), -ENOENT);
	ub_ring_test_done(test, 0, -ETIMEDOUT);
}

static void ub_ring_test_cancel(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;

	ub_ring_test_publish(test);
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ENTER, 0), -EBUSY);
	ub_mglru_revoke(&f->scope);
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_CANCEL, 0), 0);
	flush_delayed_work(&f->ring.timeout);
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_CANCEL, 0), -ENOENT);
	ub_ring_test_done(test, 0, -ECANCELED);
}

static void ub_ring_test_running(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring *b = &f->ring;

	if (!f->scope.memcg || !capable(CAP_SYS_ADMIN))
		kunit_skip(test, "Ring ioctls need memcg and CAP_SYS_ADMIN");
	b->phase = UB_JOB_RUNNING;
	f->job.result = (struct up_mglru_result){
		.seq = 42, .count = 2, .isolated = 3, .pageout = 2,
		.reclaimed = 1, .recent = 2,
	};
	memset(b->cq->event, 0xff, sizeof(b->cq->event[0]));
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_CANCEL, 0), -EBUSY);
	KUNIT_EXPECT_EQ(test, b->cq->tail, 0U);
	ub_ring_complete(b, -ESTALE);
	ub_ring_test_done(test, 0, -ESTALE);
}

static void ub_ring_test_wrong_class(struct kunit *test, unsigned int cmd,
				     u16 first, u16 last)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_mglru_apply *req = &f->sq.cmd[0];

	req->slot[0] = first;
	req->slot[1] = last;
	KUNIT_ASSERT_EQ(test, ub_mglru_validate(&f->scope, req), 0);
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, cmd, 0), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, f->ring.cq->sq_head, 0U);
	KUNIT_EXPECT_EQ(test, f->ring.cq->tail, 0U);
	KUNIT_EXPECT_EQ(test, f->scope.ready, 42ULL);
	KUNIT_EXPECT_EQ(test, ub_ring_phase(&f->ring), UB_JOB_IDLE);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&f->ring.timeout));
}

static void ub_ring_test_classes(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	const u16 pages = UP_MGLRU_PAGES;

	ub_ring_test_require_arm(test);
	__set_bit(0, f->scope.eligible);
	__set_bit(pages - 1, f->scope.eligible);
	__set_bit(pages, f->scope.eligible);
	/* In each mixed command the first slot belongs to the requested class. */
	ub_ring_test_wrong_class(test, UP_RING_ARM, 0, pages - 1);
	ub_ring_test_wrong_class(test, UP_RING_ARM, pages, 0);
	ub_ring_test_wrong_class(test, UP_RING_ARM_BG, 0, pages - 1);
	ub_ring_test_wrong_class(test, UP_RING_ARM_BG, pages, pages - 1);
	ub_ring_test_wrong_class(test, UP_RING_ARM_SWAP, pages, 2 * pages - 1);
	ub_ring_test_wrong_class(test, UP_RING_ARM_SWAP, pages - 1, pages);
}

static void ub_ring_test_endpoints(struct kunit *test, unsigned int cmd)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_mglru_apply *req = &f->sq.cmd[0];
	bool anon = cmd == UP_RING_ARM_SWAP;
	unsigned long start = anon ? f->region.start : f->region.file_start;
	unsigned long end = anon ? f->region.end : f->region.file_end;

	ub_ring_test_require_arm(test);
	req->slot[0] = anon ? 0 : UP_MGLRU_PAGES;
	req->slot[1] = req->slot[0] + UP_MGLRU_PAGES - 1;
	__set_bit(req->slot[0], f->scope.eligible);
	__set_bit(req->slot[1], f->scope.eligible);
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, cmd, 0), 0);
	KUNIT_ASSERT_EQ(test, ub_ring_phase(&f->ring), UB_JOB_ARMED);
	KUNIT_EXPECT_EQ(test, f->job.anon, anon);
	KUNIT_EXPECT_EQ(test, f->job.background, cmd == UP_RING_ARM_BG);
	KUNIT_EXPECT_EQ(test, f->ring.cq->sq_head, 1U);
	KUNIT_EXPECT_EQ(test, f->scope.ready, 0ULL);
	KUNIT_EXPECT_EQ(test, f->job.target[0].addr, start);
	KUNIT_EXPECT_EQ(test, f->job.target[1].addr, end - PAGE_SIZE);
	for (unsigned int i = 0; i < req->count; i++) {
		KUNIT_EXPECT_PTR_EQ(test, f->job.target[i].mm, f->region.mm);
		KUNIT_EXPECT_PTR_EQ(test, f->job.target[i].stale, &f->scope.stale);
	}
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_CANCEL, 0), 0);
	flush_delayed_work(&f->ring.timeout);
	ub_ring_test_done(test, 0, -ECANCELED);
}

static void ub_ring_test_arm_bg(struct kunit *test)
{
	ub_ring_test_endpoints(test, UP_RING_ARM_BG);
}

static void ub_ring_test_arm_swap(struct kunit *test)
{
	ub_ring_test_endpoints(test, UP_RING_ARM_SWAP);
}

static void ub_ring_test_pageout(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_cq *cq = f->ring.cq;

	/* Model PAGE_SUCCESS with a synchronous free, then deferred I/O.
	 * Both publish the submission bit. Only the first publishes a free.
	 */
	for (u32 i = 0; i < 2; i++) {
		struct up_ring_event *e = &cq->event[i];

		f->ring.phase = UB_JOB_RUNNING;
		f->job.result = (struct up_mglru_result){
			.seq = 42 + i, .count = 2, .isolated = 3,
			.pageout = 2, .reclaimed = i ? 0 : 2,
		};
		ub_ring_complete(&f->ring, 0);
		KUNIT_ASSERT_EQ(test, smp_load_acquire(&cq->tail), i + 1);
		KUNIT_EXPECT_EQ(test, e->op, UP_RING_DONE);
		KUNIT_EXPECT_EQ(test, e->seq, 42ULL + i);
		KUNIT_EXPECT_EQ(test, e->done.status, 0);
		KUNIT_EXPECT_EQ(test, e->done.count, 2U);
		KUNIT_EXPECT_EQ(test, e->done.isolated, 3U);
		KUNIT_EXPECT_EQ(test, e->done.pageout, 2U);
		KUNIT_EXPECT_EQ(test, e->done.reclaimed, i ? 0U : 2U);
		KUNIT_EXPECT_EQ(test, ub_ring_phase(&f->ring), UB_JOB_IDLE);
	}
}

/* Test the actual lookup predicate without publishing a mock file to
 * a running kswapd. Use a boundary exactly equal to the batch length.
 */
static void ub_ring_test_match(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring *b = &f->ring;
	struct mem_cgroup *target = f->scope.memcg;
	struct mm_struct *owner = f->region.mm;

	KUNIT_ASSERT_NOT_NULL(test, target);
	f->scope.nid = 0;
	f->job.req.count = 32;
	KUNIT_EXPECT_TRUE(test, ub_job_matches(b, target, 0, false, owner, 32));
	KUNIT_EXPECT_FALSE(test, ub_job_matches(b, target, 0, false, NULL, 32));
	KUNIT_EXPECT_FALSE(test, ub_job_matches(b, target, 0, true, NULL, 32));
	f->job.background = true;
	KUNIT_EXPECT_FALSE(test, ub_job_matches(b, target, 0, false, owner, 32));
	KUNIT_EXPECT_FALSE(test, ub_job_matches(b, NULL, 0, true, NULL, 32));
	KUNIT_EXPECT_FALSE(test, ub_job_matches(b, target, 1, true, NULL, 32));
	KUNIT_EXPECT_FALSE(test, ub_job_matches(b, target, 0, true, NULL, 31));
	KUNIT_EXPECT_TRUE(test, ub_job_matches(b, target, 0, true, NULL, 32));
	KUNIT_EXPECT_TRUE(test, ub_job_matches(b, target, 0, true, NULL, 33));
	KUNIT_EXPECT_FALSE(test, mmget_not_zero(owner));
}

static struct kunit_case ub_ring_test_cases[] = {
	KUNIT_CASE(ub_ring_test_match),
	KUNIT_CASE(ub_ring_test_validate),
	KUNIT_CASE(ub_ring_test_indices),
	KUNIT_CASE(ub_ring_test_wrap),
	KUNIT_CASE(ub_ring_test_expiry),
	KUNIT_CASE(ub_ring_test_cancel),
	KUNIT_CASE(ub_ring_test_running),
	KUNIT_CASE(ub_ring_test_classes),
	KUNIT_CASE(ub_ring_test_arm_bg),
	KUNIT_CASE(ub_ring_test_arm_swap),
	KUNIT_CASE(ub_ring_test_pageout),
	{}
};

static struct kunit_suite ub_ring_test_suite = {
	.name = "upager-ring",
	.init = ub_ring_test_init,
	.test_cases = ub_ring_test_cases,
};

kunit_test_init_section_suite(ub_ring_test_suite);
