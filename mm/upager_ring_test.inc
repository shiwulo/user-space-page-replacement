// SPDX-License-Identifier: GPL-2.0
/* Only a boot-time suite may publish a mock file in the charge registry.
 * No task owns the test mm, so a real charge cannot claim this job.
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

static void ub_ring_test_publish(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring *b = &f->ring;
	bool occupied;
	int rc;

	if (!f->scope.memcg || !capable(CAP_SYS_ADMIN))
		kunit_skip(test, "Ring ioctls need memcg and CAP_SYS_ADMIN");
	if (READ_ONCE(ub_nr_armed))
		kunit_skip(test, "Charge registry in use");
	if (!lru_gen_enabled()) {
		f->scope.invalidating = 1;
		KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ARM, 0), -ESTALE);
		KUNIT_EXPECT_EQ(test, b->cq->sq_head, 0U);
		KUNIT_EXPECT_EQ(test, f->scope.ready, 42ULL);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&b->timeout));
		f->scope.invalidating = 0;
	}
	rc = ub_ring_ioctl(&f->file, UP_RING_ARM, 0);
	if (lru_gen_enabled()) {
		/* Native MGLRU forbids ARM. Set up just the registry state
		 * needed to exercise the same timeout and cancellation code.
		 */
		KUNIT_ASSERT_EQ(test, rc, -EOPNOTSUPP);
		f->job.result.seq = f->sq.cmd[0].seq;
		f->job.result.count = f->sq.cmd[0].count;
		spin_lock(&ub_job_lock);
		occupied = ub_nr_armed || ub_armed[0];
		if (!occupied) {
			b->phase = UB_JOB_ARMED;
			ub_armed[0] = &f->file;
			WRITE_ONCE(ub_nr_armed, 1);
		}
		spin_unlock(&ub_job_lock);
		if (occupied)
			kunit_skip(test, "Charge registry in use");
		KUNIT_ASSERT_TRUE(test, schedule_delayed_work(&b->timeout, 10 * HZ));
	} else {
		KUNIT_ASSERT_EQ(test, rc, 0);
		KUNIT_EXPECT_EQ(test, b->cq->sq_head, 1U);
		KUNIT_EXPECT_EQ(test, f->scope.ready, 0ULL);
		f->sq.cmd[0].seq++;
		KUNIT_EXPECT_EQ(test, f->job.req.seq, 42ULL);
	}
	KUNIT_ASSERT_EQ(test, ub_ring_phase(b), UB_JOB_ARMED);
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(&b->timeout));
}

static void ub_ring_test_expiry(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;

	ub_ring_test_publish(test);
	/* Force execution of the actual queued callback without a timed sleep. */
	flush_delayed_work(&f->ring.timeout);
	KUNIT_EXPECT_EQ(test, ub_ring_cancel(&f->ring), -ENOENT);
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

	b->phase = UB_JOB_RUNNING;
	f->job.result = (struct up_mglru_result){
		.seq = 42, .count = 2, .isolated = 3, .pageout = 2,
		.reclaimed = 1, .recent = 2,
	};
	memset(b->cq->event, 0xff, sizeof(b->cq->event[0]));
	KUNIT_EXPECT_EQ(test, ub_ring_cancel(b), -EBUSY);
	KUNIT_EXPECT_EQ(test, b->cq->tail, 0U);
	ub_ring_complete(b, -ESTALE);
	ub_ring_test_done(test, 0, -ESTALE);
}

static struct kunit_case ub_ring_test_cases[] = {
	KUNIT_CASE(ub_ring_test_validate),
	KUNIT_CASE(ub_ring_test_indices),
	KUNIT_CASE(ub_ring_test_wrap),
	KUNIT_CASE(ub_ring_test_expiry),
	KUNIT_CASE(ub_ring_test_cancel),
	KUNIT_CASE(ub_ring_test_running),
	{}
};

static struct kunit_suite ub_ring_test_suite = {
	.name = "upager-ring",
	.init = ub_ring_test_init,
	.test_cases = ub_ring_test_cases,
};

kunit_test_init_section_suite(ub_ring_test_suite);
