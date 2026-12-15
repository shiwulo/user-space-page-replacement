// SPDX-License-Identifier: GPL-2.0
/* Only a boot-time suite may publish a mock file in the charge registry.
 * No task owns the test mm, and no kswapd can match its node.
 */
#include <kunit/test.h>
#include <linux/mman.h>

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
	vfree(b->next);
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
	b->last = ub_ring_alloc_image(&f->region);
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
	/* The mock eligible slots model a completed first refresh. */
	b->sampling = true;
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
	KUNIT_EXPECT_FALSE(test, f->job.cap.userspace_drain);
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ENTER, 0), -EBUSY);
	ub_mglru_revoke(&f->scope);
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), EPOLLHUP | EPOLLERR);
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_CANCEL, 0), 0);
	flush_delayed_work(&f->ring.timeout);
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_CANCEL, 0), -ENOENT);
	ub_ring_test_done(test, 0, -ECANCELED);
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), EPOLLHUP | EPOLLERR);
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_REFRESH, 0), -ESTALE);
}

/* Model a full run across both u32 wrap points. */
static void ub_run_test_setup(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	unsigned int n, i;

	ub_ring_test_require_arm(test);
	f->ring.sampling = true;
	f->ring.cq->sq_head = f->sq.cq_head = f->ring.cq->tail = U32_MAX - 1;
	for (n = 0; n < UP_RING_FILE_RUN_MAX; n++) {
		u32 pos = (f->ring.cq->sq_head + n) & (UP_RING_SQ_SIZE - 1);
		struct up_mglru_apply *req = &f->sq.cmd[pos];

		*req = (struct up_mglru_apply){ .seq = 42, .count = UP_MGLRU_BATCH - n };
		for (i = 0; i < req->count; i++) {
			req->slot[i] = UP_MGLRU_PAGES + n * UP_MGLRU_BATCH + i;
			__set_bit(req->slot[i], f->scope.eligible);
		}
	}
	f->sq.tail = f->ring.cq->sq_head + n;
}

static void ub_run_test_invalid(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_mglru_apply *last = &f->sq.cmd[1];
	struct ub_ring *b = &f->ring;
	u16 saved;

	ub_run_test_setup(test);
	f->sq.tail++;
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ARM_FILE_RUN, 0), -E2BIG);
	f->sq.tail--;
	last->seq++;
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ARM_FILE_RUN, 0), -ESTALE);
	last->seq--;
	saved = last->slot[last->count - 1];
	last->slot[last->count - 1] = UP_MGLRU_PAGES;
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ARM_FILE_RUN, 0), -EINVAL);
	__set_bit(0, f->scope.eligible);
	last->slot[last->count - 1] = 0;
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ARM_FILE_RUN, 0), -EOPNOTSUPP);
	last->slot[last->count - 1] = saved;
	KUNIT_EXPECT_EQ(test, f->scope.ready, 42ULL);
	f->sq.cq_head -= UP_RING_CQ_SIZE - 3;
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ARM_FILE_RUN, 0), -ENOSPC);
	KUNIT_EXPECT_EQ(test, b->cq->flags, UP_RING_OVERFLOW);
	KUNIT_EXPECT_EQ(test, b->cq->sq_head, U32_MAX - 1);
	KUNIT_EXPECT_EQ(test, b->cq->tail, U32_MAX - 1);
	KUNIT_EXPECT_EQ(test, ub_ring_phase(b), UB_JOB_IDLE);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&b->timeout));
	KUNIT_EXPECT_EQ(test, ub_nr_armed, 0U);
}

static void ub_run_test_arm(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;

	ub_run_test_setup(test);
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ARM_FILE_RUN, 0), 0);
	KUNIT_ASSERT_EQ(test, f->ring.cq->sq_head, 2U);
	KUNIT_ASSERT_EQ(test, f->scope.ready, 0ULL);
	memset(f->sq.cmd, 0xff, sizeof(f->sq.cmd));
}

/* The mock file has no live refcount. Model only the registry transition
 * after a successful get_file_active(), never hand it to real reclaim.
 */
static void ub_run_test_claim(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	unsigned int pos = f->job.run.registry;

	KUNIT_ASSERT_EQ(test, ub_ring_phase(&f->ring), UB_JOB_ARMED);
	KUNIT_ASSERT_PTR_EQ(test, ub_armed[pos], &f->file);
	spin_lock(&ub_job_lock);
	ub_ring_claim(&f->ring, pos);
	spin_unlock(&ub_job_lock);
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_CANCEL, 0), -EBUSY);
	KUNIT_EXPECT_EQ(test, ub_nr_armed, 1U);
}

static void ub_run_test_done(struct kunit *test, unsigned int n, int status, u32 freed)
{
	struct ub_ring_fixture *f = test->priv;
	u32 pos = (U32_MAX - 1 + n) & (UP_RING_CQ_SIZE - 1);
	struct up_ring_event *e = &f->ring.cq->event[pos];

	KUNIT_EXPECT_EQ(test, e->seq, 42ULL);
	KUNIT_EXPECT_EQ(test, e->op, UP_RING_DONE);
	KUNIT_EXPECT_EQ(test, e->slot, n);
	KUNIT_EXPECT_EQ(test, e->state, UP_RING_FILE_RUN_MAX);
	KUNIT_EXPECT_EQ(test, e->done.count, UP_MGLRU_BATCH - n);
	KUNIT_EXPECT_EQ(test, e->done.status, status);
	KUNIT_EXPECT_EQ(test, e->done.reclaimed, freed);
	KUNIT_EXPECT_EQ(test, e->done.isolated, status ? 0U : 1U);
	KUNIT_EXPECT_EQ(test, e->done.pageout | e->done.recent, 0U);
}

static void ub_run_test_fifo(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring *b = &f->ring;
	struct ub_ring_job *j = b->job;
	unsigned long expires;
	unsigned int n;

	ub_run_test_arm(test);
	expires = j->expires;
	for (n = 0; n < UP_RING_FILE_RUN_MAX; n++) {
		struct mmu_notifier_range range = {
			.mm = f->region.mm, .event = MMU_NOTIFY_CLEAR,
			.start = f->region.file_start + n * UP_MGLRU_BATCH * PAGE_SIZE,
			.end = range.start + PAGE_SIZE,
		};

		KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), 0U);
		ub_run_test_claim(test);
		KUNIT_EXPECT_EQ(test, j->expires, expires);
		KUNIT_EXPECT_EQ(test, j->target[0].addr, range.start);
		KUNIT_EXPECT_EQ(test, j->cap.count, UP_MGLRU_BATCH - n);
		KUNIT_EXPECT_EQ(test, j->scanned, 0U);
		KUNIT_EXPECT_EQ(test, j->result.reclaimed, 0U);
		KUNIT_EXPECT_FALSE(test, j->target[0].removed);
		ub_mglru_invalidate(&f->scope.notifier, &range);
		ub_mglru_invalidated(&f->scope.notifier, &range);
		j->scanned = 1;
		j->target[0].removed = true;
		j->result.isolated = 1;
		j->result.reclaimed = n & 1;
		ub_ring_complete(b, 0);
		KUNIT_ASSERT_EQ(test, b->cq->tail, U32_MAX + n);
		ub_run_test_done(test, n, 0, n & 1);
		if (n + 1 < UP_RING_FILE_RUN_MAX) {
			KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), EPOLLIN | EPOLLRDNORM);
			KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_REFRESH, 0), -EBUSY);
		}
		f->sq.cq_head = b->cq->tail;
	}
	KUNIT_EXPECT_EQ(test, b->generation, 0ULL);
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL),
			EPOLLIN | EPOLLRDNORM | EPOLLOUT | EPOLLWRNORM);
	KUNIT_EXPECT_EQ(test, ub_nr_armed, 0U);
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_CANCEL, 0), -ENOENT);
}

static void ub_run_test_suffix(struct kunit *test, int status)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring *b = &f->ring;
	unsigned int n;

	ub_run_test_arm(test);
	ub_run_test_claim(test);
	if (status == -ETIMEDOUT)
		flush_delayed_work(&b->timeout);
	else if (status == -ESTALE)
		f->scope.generation++;
	f->job.result.isolated = f->job.result.reclaimed = 1;
	ub_ring_complete(b, 0);
	if (status == -ECANCELED) {
		f->scope.generation++;
		KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL),
				EPOLLPRI | EPOLLIN | EPOLLRDNORM);
		KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_CANCEL, 0), 0);
	}
	flush_delayed_work(&b->timeout);
	KUNIT_ASSERT_EQ(test, smp_load_acquire(&b->cq->tail), 2U);
	ub_run_test_done(test, 0, 0, 1);
	for (n = 1; n < UP_RING_FILE_RUN_MAX; n++)
		ub_run_test_done(test, n, status, 0);
	KUNIT_EXPECT_EQ(test, ub_ring_phase(b), UB_JOB_IDLE);
	KUNIT_EXPECT_EQ(test, ub_nr_armed, 0U);
}

static void ub_run_test_expiry(struct kunit *test)
{
	ub_run_test_suffix(test, -ETIMEDOUT);
}

static void ub_run_test_cancel(struct kunit *test)
{
	ub_run_test_suffix(test, -ECANCELED);
}

static void ub_run_test_stale(struct kunit *test)
{
	ub_run_test_suffix(test, -ESTALE);
}

static void ub_run_test_failed_claim(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	unsigned int n;

	ub_run_test_arm(test);
	ub_run_test_claim(test);
	f->job.result.recent = 1;
	ub_ring_complete(&f->ring, -EAGAIN);
	KUNIT_ASSERT_EQ(test, f->ring.cq->tail, 2U);
	for (n = 0; n < UP_RING_FILE_RUN_MAX; n++)
		ub_run_test_done(test, n, -EAGAIN, 0);
	KUNIT_EXPECT_EQ(test, ub_nr_armed, 0U);
}

static void ub_ring_test_before_sample(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring *b = &f->ring;
	const __poll_t out = EPOLLOUT | EPOLLWRNORM;

	if (!f->scope.memcg || !capable(CAP_SYS_ADMIN))
		kunit_skip(test, "Require memcg and CAP_SYS_ADMIN");
	f->scope.generation++;
	f->scope.invalidating = 1;
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), out);
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_REFRESH, 0), -EAGAIN);
	f->scope.invalidating = 0;
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), out | EPOLLIN | EPOLLRDNORM);
	KUNIT_EXPECT_EQ(test, b->cq->tail, 0U);
	b->sampling = false;
	ub_mglru_revoke(&f->scope);
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), EPOLLHUP | EPOLLERR);
}

static void ub_ring_test_poll_busy(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	const __poll_t in = EPOLLIN | EPOLLRDNORM;
	const __poll_t out = EPOLLOUT | EPOLLWRNORM;

	ub_ring_test_require_arm(test);
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), out);
	ub_ring_test_publish(test);
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), 0U);
	f->scope.generation++;
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), EPOLLPRI);
	/* An already published inventory must still be readable. */
	f->ring.cq->tail = 1;
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), in | EPOLLPRI);
	f->sq.cq_head = 1;
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), EPOLLPRI);
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_CANCEL, 0), 0);
	ub_ring_test_done(test, 1, -ECANCELED);
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), in | out);
	f->sq.cq_head = 2;
	/* The invalidation hint survives DONE until a successful refresh. */
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), in | out);
	f->ring.generation = f->scope.generation;
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), out);
}

static int ub_ring_test_wake(wait_queue_entry_t *wait, unsigned int mode, int flags, void *key)
{
	__poll_t *mask = wait->private;

	*mask |= key_to_poll(key);
	return 0;
}

static void ub_ring_test_priority(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_mglru_scope *s = &f->scope;
	struct mmu_notifier_range range = {
		.event = MMU_NOTIFY_CLEAR, .mm = f->region.mm,
		.start = f->region.end, .end = f->region.file_start,
	};
	wait_queue_entry_t waiter;
	__poll_t mask = 0;

	ub_ring_test_publish(test);
	init_waitqueue_func_entry(&waiter, ub_ring_test_wake);
	waiter.private = &mask;
	add_wait_queue(&s->changed, &waiter);
	/* The gap between the two registered ranges is out of scope. */
	ub_mglru_invalidate(&s->notifier, &range);
	ub_mglru_invalidated(&s->notifier, &range);
	KUNIT_EXPECT_EQ(test, mask, 0U);
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), 0U);
	range.end += PAGE_SIZE;
	ub_mglru_invalidate(&s->notifier, &range);
	remove_wait_queue(&s->changed, &waiter);
	KUNIT_EXPECT_TRUE(test, mask & EPOLLPRI);
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), EPOLLPRI);
	ub_mglru_invalidated(&s->notifier, &range);
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), EPOLLPRI);
	KUNIT_EXPECT_EQ(test, f->ring.cq->tail, 0U);
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_CANCEL, 0), 0);
	ub_ring_test_done(test, 0, -ECANCELED);
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL) & EPOLLPRI, 0U);
}

static void ub_ring_test_revoke_running(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_cq *cq = f->ring.cq;
	struct up_ring_event *e = &cq->event[0];

	ub_ring_test_require_arm(test);
	/* Model a claim that beat revocation, with a partial result in hand. */
	f->ring.phase = UB_JOB_RUNNING;
	f->scope.generation++;
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), 0U);
	f->job.result = (struct up_mglru_result){
		.seq = 42, .count = 2, .isolated = 3, .reclaimed = 2,
	};
	ub_mglru_revoke(&f->scope);
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), EPOLLHUP | EPOLLERR);
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_CANCEL, 0), -EBUSY);
	KUNIT_ASSERT_EQ(test, cq->tail, 0U);
	ub_ring_complete(&f->ring, 0);
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_CANCEL, 0), -ENOENT);
	KUNIT_EXPECT_EQ(test, ub_ring_poll(&f->file, NULL), EPOLLHUP | EPOLLERR);
	KUNIT_ASSERT_EQ(test, smp_load_acquire(&cq->tail), 1U);
	KUNIT_EXPECT_EQ(test, e->op, UP_RING_DONE);
	KUNIT_EXPECT_EQ(test, e->seq, 42ULL);
	KUNIT_EXPECT_EQ(test, e->done.status, 0);
	KUNIT_EXPECT_EQ(test, e->done.isolated, 3U);
	KUNIT_EXPECT_EQ(test, e->done.reclaimed, 2U);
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
	ub_ring_test_wrong_class(test, UP_RING_ARM_BG_SWAP, pages, 2 * pages - 1);
	ub_ring_test_wrong_class(test, UP_RING_ARM_BG_SWAP, pages - 1, pages);
}

static void ub_ring_test_endpoints(struct kunit *test, unsigned int cmd)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_mglru_apply *req = &f->sq.cmd[0];
	int rc;
	bool anon = cmd == UP_RING_ARM_SWAP || cmd == UP_RING_ARM_BG_SWAP;
	bool background = cmd == UP_RING_ARM_BG || cmd == UP_RING_ARM_BG_SWAP;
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
	KUNIT_EXPECT_EQ(test, f->job.cap.userspace_drain, anon);
	KUNIT_EXPECT_EQ(test, f->job.background, background);
	KUNIT_EXPECT_EQ(test, f->ring.cq->sq_head, 1U);
	KUNIT_EXPECT_EQ(test, f->scope.ready, 0ULL);
	KUNIT_EXPECT_EQ(test, f->job.target[0].addr, start);
	KUNIT_EXPECT_EQ(test, f->job.target[1].addr, end - PAGE_SIZE);
	mutex_lock(&f->region.lock);
	rc = ub_ring_peek(&f->ring, req->seq, NULL);
	mutex_unlock(&f->region.lock);
	KUNIT_EXPECT_EQ(test, rc, -EOPNOTSUPP);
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

static void ub_ring_test_arm_bg_swap(struct kunit *test)
{
	ub_ring_test_endpoints(test, UP_RING_ARM_BG_SWAP);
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

/* Complete a synthetic swap job through the real notifier and CQ paths.
 * Only ordinals 0, 1 and 31 qualify. The other bits exercise a synchronous
 * free (2), missing removal (3), no pageout (4), missing entry (5) and
 * missing isolation (6). The next SQ command selects 31 and 0 in that order.
 */
static void ub_ring_test_swap_job(struct ub_ring_fixture *f)
{
	struct ub_ring_job *j = &f->job;
	struct ub_mglru_scope *s = &f->scope;
	struct mmu_notifier_range range = {
		.mm = f->region.mm, .event = MMU_NOTIFY_CLEAR,
	};

	f->ring.phase = UB_JOB_RUNNING;
	f->ring.generation = s->generation;
	s->ready = 0;
	s->seq = 42;
	j->anon = true;
	j->req.seq = s->seq;
	j->req.count = UP_MGLRU_BATCH;
	j->result = (struct up_mglru_result){
		.seq = s->seq, .count = j->req.count,
		.isolated = GENMASK(5, 0) | BIT(31),
		.pageout = GENMASK(3, 0) | BIT(5) | BIT(6) | BIT(31),
		.reclaimed = BIT(2),
	};
	for (unsigned int i = 0; i < j->req.count; i++) {
		j->req.slot[i] = i == 31 ? UP_MGLRU_PAGES - 1 : 7 * i;
		if (i > 6 && i != 31)
			continue;
		j->cap.entry[i].val = i == 5 ? 0 : 100 + i;
		if (i == 3)
			continue;
		j->target[i].removed = true;
		range.start = f->region.start + j->req.slot[i] * PAGE_SIZE;
		range.end = range.start + PAGE_SIZE;
		ub_mglru_invalidate(&s->notifier, &range);
		ub_mglru_invalidated(&s->notifier, &range);
	}
	f->sq.cmd[0] = (struct up_mglru_apply){
		.seq = s->seq, .count = 2, .slot = { UP_MGLRU_PAGES - 1, 0 },
	};
}

static void ub_ring_test_receipt(struct kunit *test, bool background)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring *b = &f->ring;
	unsigned long start;
	u8 index[UP_MGLRU_BATCH] = { U8_MAX, U8_MAX };

	f->scope.generation = 12;
	ub_ring_test_swap_job(f);
	f->job.background = background;
	start = jiffies;
	ub_ring_complete(b, 0);
	KUNIT_ASSERT_EQ(test, smp_load_acquire(&b->cq->tail), 1U);
	KUNIT_ASSERT_EQ(test, b->drain.pending, BIT(31) | BIT(1) | BIT(0));
	KUNIT_EXPECT_EQ(test, b->drain.seq, 42ULL);
	KUNIT_EXPECT_EQ(test, f->scope.generation, 19ULL);
	KUNIT_EXPECT_EQ(test, f->scope.watch.seq, 42ULL);
	KUNIT_EXPECT_EQ(test, f->scope.watch.count, 3U);
	KUNIT_EXPECT_EQ(test, b->generation, 12ULL);
	KUNIT_EXPECT_TRUE(test, time_after_eq(b->drain.expires, start + 10 * HZ));
	KUNIT_EXPECT_TRUE(test, time_before_eq(b->drain.expires, jiffies + 10 * HZ));
	KUNIT_EXPECT_EQ(test, b->drain.slot[1], 7);
	KUNIT_EXPECT_EQ(test, b->drain.entry[1].val, 101UL);
	KUNIT_EXPECT_EQ(test, b->drain.entry[31].val, 131UL);
	/* A failed ARM can reuse the job's scratch space after DONE. */
	memset(&f->job, 0, sizeof(f->job));
	KUNIT_ASSERT_EQ(test, ub_drain_validate(b, &f->sq.cmd[0], index), 0);
	KUNIT_EXPECT_EQ(test, index[0], 31);
	KUNIT_EXPECT_EQ(test, index[1], 0);
	KUNIT_EXPECT_EQ(test, b->drain.pending, BIT(31) | BIT(1) | BIT(0));
}

static void ub_ring_test_drain_receipt(struct kunit *test)
{
	ub_ring_test_receipt(test, false);
}

static void ub_ring_test_drain_bg_receipt(struct kunit *test)
{
	ub_ring_test_receipt(test, true);
}

static void ub_ring_test_drain_suppressed(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring *b = &f->ring;

	ub_ring_test_swap_job(f);
	ub_ring_complete(b, -EAGAIN);
	KUNIT_EXPECT_EQ(test, b->drain.pending, 0U);
	ub_ring_test_swap_job(f);
	f->job.anon = false;
	ub_ring_complete(b, 0);
	KUNIT_EXPECT_EQ(test, b->drain.pending, 0U);
	ub_ring_test_swap_job(f);
	f->scope.generation++;
	ub_ring_complete(b, 0);
	KUNIT_EXPECT_EQ(test, b->drain.pending, 0U);
	ub_ring_test_swap_job(f);
	f->scope.invalidating = 1;
	ub_ring_complete(b, 0);
	KUNIT_EXPECT_EQ(test, b->drain.pending, 0U);
	f->scope.invalidating = 0;
	ub_ring_test_swap_job(f);
	ub_mglru_revoke(&f->scope);
	ub_ring_complete(b, 0);
	KUNIT_EXPECT_EQ(test, b->drain.pending, 0U);
}

static void ub_ring_test_drain_invalid(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring *b = &f->ring;
	struct up_mglru_apply req;
	u8 index[UP_MGLRU_BATCH];

	ub_ring_test_swap_job(f);
	ub_ring_complete(b, 0);
	req = f->sq.cmd[0];
	KUNIT_ASSERT_EQ(test, ub_drain_validate(b, &req, index), 0);
	req.reserved = 1;
	KUNIT_EXPECT_EQ(test, ub_drain_validate(b, &req, index), -EINVAL);
	req.reserved = 0;
	req.slot[UP_MGLRU_BATCH - 1] = 1;
	KUNIT_EXPECT_EQ(test, ub_drain_validate(b, &req, index), -EINVAL);
	req.slot[UP_MGLRU_BATCH - 1] = 0;
	req.slot[1] = req.slot[0];
	KUNIT_EXPECT_EQ(test, ub_drain_validate(b, &req, index), -EINVAL);
	req.slot[1] = f->job.req.slot[2];
	KUNIT_EXPECT_EQ(test, ub_drain_validate(b, &req, index), -EINVAL);
	req.slot[1] = UP_MGLRU_PAGES;
	KUNIT_EXPECT_EQ(test, ub_drain_validate(b, &req, index), -EINVAL);
	req = (struct up_mglru_apply){ .seq = 42 };
	KUNIT_EXPECT_EQ(test, ub_drain_validate(b, &req, index), -EINVAL);
	req.count = UP_MGLRU_BATCH + 1;
	KUNIT_EXPECT_EQ(test, ub_drain_validate(b, &req, index), -EINVAL);
	KUNIT_EXPECT_EQ(test, ub_drain_validate(b, &f->sq.cmd[0], index), 0);
}

static void ub_ring_test_drain_stale(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring *b = &f->ring;
	struct up_mglru_apply *req = &f->sq.cmd[0];
	u8 index[UP_MGLRU_BATCH];

	ub_ring_test_swap_job(f);
	KUNIT_EXPECT_EQ(test, ub_drain_validate(b, req, index), -ESTALE);
	ub_ring_complete(b, 0);
	KUNIT_ASSERT_EQ(test, ub_drain_validate(b, req, index), 0);
	req->seq++;
	KUNIT_EXPECT_EQ(test, ub_drain_validate(b, req, index), -ESTALE);
	req->seq--;
	f->scope.seq++;
	KUNIT_EXPECT_EQ(test, ub_drain_validate(b, req, index), -ESTALE);
	f->scope.seq--;
	f->scope.watch.seq++;
	KUNIT_EXPECT_EQ(test, ub_drain_validate(b, req, index), -ESTALE);
	f->scope.watch.seq--;
	f->scope.invalidating = 1;
	KUNIT_EXPECT_EQ(test, ub_drain_validate(b, req, index), -ESTALE);
	f->scope.invalidating = 0;
	KUNIT_ASSERT_EQ(test, ub_drain_validate(b, req, index), 0);
	b->drain.expires = jiffies;
	KUNIT_EXPECT_EQ(test, ub_drain_validate(b, req, index), -ESTALE);
}

static void ub_ring_test_drain_clear(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_mglru_scope *s = &f->scope;
	struct ub_ring *b = &f->ring;
	struct up_mglru_apply *req = &f->sq.cmd[0];
	struct mmu_notifier_range file = {
		.mm = f->region.mm, .event = MMU_NOTIFY_CLEAR,
		.start = f->region.file_start, .end = f->region.file_end,
	};
	struct mmu_notifier_range hole = {
		.mm = f->region.mm, .event = MMU_NOTIFY_CLEAR,
		.start = f->region.start + PAGE_SIZE,
		.end = f->region.start + 7 * PAGE_SIZE,
	};
	u8 index[UP_MGLRU_BATCH];

	ub_ring_test_swap_job(f);
	ub_ring_complete(b, 0);
	KUNIT_ASSERT_EQ(test, ub_drain_validate(b, req, index), 0);
	/* The range ends exactly where pending slot 7 starts. */
	ub_mglru_invalidate(&s->notifier, &file);
	ub_mglru_invalidate(&s->notifier, &hole);
	ub_mglru_invalidated(&s->notifier, &file);
	KUNIT_EXPECT_EQ(test, ub_drain_validate(b, req, index), -ESTALE);
	ub_mglru_invalidated(&s->notifier, &hole);
	KUNIT_EXPECT_EQ(test, s->generation - b->generation, 9ULL);
	KUNIT_EXPECT_EQ(test, ub_drain_validate(b, req, index), 0);

	/* Slot 7 is pending but omitted from this subset. A nested file
	 * invalidation cannot restore the receipt lost to the overlap.
	 */
	hole.end += PAGE_SIZE;
	ub_mglru_invalidate(&s->notifier, &hole);
	ub_mglru_invalidate(&s->notifier, &file);
	ub_mglru_invalidated(&s->notifier, &file);
	ub_mglru_invalidated(&s->notifier, &hole);
	KUNIT_EXPECT_EQ(test, s->watch.seq, 0ULL);
	KUNIT_EXPECT_EQ(test, ub_drain_validate(b, req, index), -ESTALE);
}

static void ub_ring_test_drain_protection(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_mglru_scope *s = &f->scope;
	struct mmu_notifier_range range = {
		.mm = f->region.mm, .event = MMU_NOTIFY_PROTECTION_PAGE,
		.start = f->region.file_start, .end = f->region.file_end,
	};
	u8 index[UP_MGLRU_BATCH];

	ub_ring_test_swap_job(f);
	ub_ring_complete(&f->ring, 0);
	KUNIT_ASSERT_EQ(test, ub_drain_validate(&f->ring, &f->sq.cmd[0], index), 0);
	ub_mglru_invalidate(&s->notifier, &range);
	ub_mglru_invalidated(&s->notifier, &range);
	KUNIT_EXPECT_EQ(test, ub_drain_validate(&f->ring, &f->sq.cmd[0], index), -ESTALE);
}

static void ub_ring_test_drain_once(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring *b = &f->ring;
	u8 index[UP_MGLRU_BATCH];

	if (!f->scope.memcg || !capable(CAP_SYS_ADMIN))
		kunit_skip(test, "Ring ioctls need memcg and CAP_SYS_ADMIN");
	if (lru_gen_enabled())
		kunit_skip(test, "DRAIN requires the classic LRU");
	ub_ring_test_swap_job(f);
	ub_ring_complete(b, 0);
	f->sq.cmd[1] = f->sq.cmd[0];
	f->sq.cmd[2] = f->sq.cmd[0];
	f->sq.cmd[0].slot[1] = f->job.req.slot[2];
	f->sq.tail = 3;
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_DRAIN, 0), 0);
	ub_ring_test_done(test, 1, -EINVAL);
	KUNIT_EXPECT_EQ(test, b->cq->sq_head, 1U);
	KUNIT_ASSERT_EQ(test, b->drain.pending, BIT(31) | BIT(1) | BIT(0));
	KUNIT_ASSERT_EQ(test, ub_drain_validate(b, &f->sq.cmd[1], index), 0);
	/* The mock mm has no users. Even this failure spends the whole ticket. */
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_DRAIN, 0), 0);
	ub_ring_test_done(test, 2, -ESTALE);
	KUNIT_EXPECT_EQ(test, b->cq->sq_head, 2U);
	KUNIT_EXPECT_EQ(test, b->drain.pending, 0U);
	KUNIT_EXPECT_EQ(test, f->scope.watch.seq, 0ULL);
	KUNIT_EXPECT_EQ(test, ub_drain_validate(b, &f->sq.cmd[2], index), -ESTALE);
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_DRAIN, 0), 0);
	ub_ring_test_done(test, 3, -ESTALE);
	KUNIT_EXPECT_EQ(test, b->cq->sq_head, 3U);
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_DRAIN, 0), -EAGAIN);
}

static void ub_ring_test_drain_overflow(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring *b = &f->ring;

	if (!f->scope.memcg || !capable(CAP_SYS_ADMIN))
		kunit_skip(test, "Ring ioctls need memcg and CAP_SYS_ADMIN");
	ub_ring_test_swap_job(f);
	ub_ring_complete(b, 0);
	KUNIT_ASSERT_NE(test, b->drain.pending, 0U);
	b->cq->tail = UP_RING_CQ_SIZE;
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_DRAIN, 0), -ENOSPC);
	KUNIT_EXPECT_EQ(test, b->drain.pending, 0U);
	KUNIT_EXPECT_EQ(test, f->scope.watch.seq, 0ULL);
	KUNIT_EXPECT_EQ(test, b->cq->flags, UP_RING_OVERFLOW);
	KUNIT_EXPECT_EQ(test, b->cq->overflows, 1ULL);
	KUNIT_EXPECT_EQ(test, b->cq->sq_head, 0U);
	KUNIT_EXPECT_EQ(test, b->cq->tail, (u32)UP_RING_CQ_SIZE);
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
	unsigned long nr[NR_LRU_LISTS] = { [LRU_INACTIVE_FILE] = 32 };

	KUNIT_ASSERT_NOT_NULL(test, target);
	f->scope.nid = 0;
	f->job.req.count = 32;
	KUNIT_EXPECT_TRUE(test, ub_job_matches(b, target, 0, owner, NULL));
	KUNIT_EXPECT_FALSE(test, ub_job_matches(b, target, 0, NULL, NULL));
	KUNIT_EXPECT_FALSE(test, ub_job_matches(b, target, 0, NULL, nr));
	f->job.background = true;
	KUNIT_EXPECT_FALSE(test, ub_job_matches(b, target, 0, owner, NULL));
	KUNIT_EXPECT_FALSE(test, ub_job_matches(b, NULL, 0, NULL, nr));
	KUNIT_EXPECT_FALSE(test, ub_job_matches(b, target, 1, NULL, nr));
	KUNIT_EXPECT_TRUE(test, ub_job_matches(b, target, 0, NULL, nr));
	nr[LRU_INACTIVE_FILE] = 31;
	nr[LRU_INACTIVE_ANON] = 32;
	KUNIT_EXPECT_FALSE(test, ub_job_matches(b, target, 0, NULL, nr));
	nr[LRU_INACTIVE_FILE] = 33;
	KUNIT_EXPECT_TRUE(test, ub_job_matches(b, target, 0, NULL, nr));
	KUNIT_EXPECT_FALSE(test, mmget_not_zero(owner));
}

static void ub_ring_test_bg_swap_budget(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring *b = &f->ring;
	struct mem_cgroup *target = f->scope.memcg;
	unsigned long nr[NR_LRU_LISTS] = {
		[LRU_INACTIVE_FILE] = 32, [LRU_ACTIVE_ANON] = 32,
	};

	KUNIT_ASSERT_NOT_NULL(test, target);
	f->scope.nid = 0;
	f->job.anon = true;
	f->job.req.count = 32;
	KUNIT_EXPECT_TRUE(test, ub_job_matches(b, target, 0, f->region.mm, NULL));
	f->job.background = true;
	KUNIT_EXPECT_FALSE(test, ub_job_matches(b, target, 0, f->region.mm, NULL));
	KUNIT_EXPECT_FALSE(test, ub_job_matches(b, target, 0, NULL, nr));
	nr[LRU_INACTIVE_ANON] = 31;
	KUNIT_EXPECT_FALSE(test, ub_job_matches(b, target, 0, NULL, nr));
	nr[LRU_INACTIVE_FILE] = 0;
	nr[LRU_INACTIVE_ANON] = 32;
	KUNIT_EXPECT_TRUE(test, ub_job_matches(b, target, 0, NULL, nr));
	KUNIT_EXPECT_FALSE(test, ub_job_matches(b, NULL, 0, NULL, nr));
	KUNIT_EXPECT_FALSE(test, ub_job_matches(b, target, 1, NULL, nr));
	f->job.background = false;
	KUNIT_EXPECT_FALSE(test, ub_job_matches(b, target, 0, f->region.mm, nr));
}

static void ub_ring_test_first_round(struct kunit *test)
{
	struct ub_ring_scan bg = { .lru = LRU_INACTIVE_ANON };

	/* A full anonymous cluster leaves the active list untouched and
	 * cannot reduce a second cluster or another class on the same pass.
	 */
	bg.scanned = 32;
	KUNIT_EXPECT_EQ(test, ub_ring_scan_left(&bg, LRU_INACTIVE_ANON, 32), 0UL);
	KUNIT_EXPECT_EQ(test, ub_ring_scan_left(&bg, LRU_ACTIVE_ANON, 16), 16UL);
	KUNIT_EXPECT_EQ(test, ub_ring_scan_left(&bg, LRU_INACTIVE_FILE, 32), 32UL);
	KUNIT_EXPECT_EQ(test, ub_ring_scan_left(&bg, LRU_INACTIVE_ANON, 32), 32UL);

	bg.scanned = 7;
	KUNIT_EXPECT_EQ(test, ub_ring_scan_left(&bg, LRU_INACTIVE_ANON, 32), 25UL);
	KUNIT_EXPECT_EQ(test, ub_ring_scan_left(&bg, LRU_INACTIVE_ANON, 32), 32UL);
	bg.lru = LRU_INACTIVE_FILE;
	bg.scanned = 7;
	KUNIT_EXPECT_EQ(test, ub_ring_scan_left(&bg, LRU_INACTIVE_ANON, 32), 32UL);
	KUNIT_EXPECT_EQ(test, ub_ring_scan_left(&bg, LRU_ACTIVE_ANON, 16), 16UL);
	KUNIT_EXPECT_EQ(test, ub_ring_scan_left(&bg, LRU_INACTIVE_FILE, 12), 5UL);
	KUNIT_EXPECT_EQ(test, ub_ring_scan_left(&bg, LRU_INACTIVE_FILE, 12), 12UL);
}

/* Empty PTEs must clear recycled state in both arrays. Preserve sentinel
 * values immediately past the immutable range, including the other half.
 */
static void ub_ring_test_holes(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring_image *img = f->ring.last;
	const unsigned int n[] = { 3, 17 };
	struct ub_mglru_walk walk = { .scope = &f->scope };
	unsigned int t;

	walk.start = kunit_vm_mmap(test, NULL, 0, n[1] * PAGE_SIZE,
				   PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, 0);
	KUNIT_ASSERT_NE(test, walk.start, 0UL);
	KUNIT_ASSERT_LT(test, walk.start, (unsigned long)TASK_SIZE);
	for (t = 0; t < ARRAY_SIZE(n); t++) {
		memset(img->state[t], 0xff, (n[t] + 1) * sizeof(u16));
		memset(img->phys[t], 0xff, (n[t] + 1) * sizeof(u64));
	}
	for (t = 0; t < ARRAY_SIZE(n); t++) {
		struct vm_area_struct *vma;
		int rc;

		walk.out = img->state[t];
		walk.phys = img->phys[t];
		walk.file = t;
		mmap_read_lock(current->mm);
		vma = vma_lookup(current->mm, walk.start);
		rc = vma ? ub_mglru_sample_range(&walk, vma, walk.start + n[t] * PAGE_SIZE) :
			   -ENOENT;
		mmap_read_unlock(current->mm);
		KUNIT_ASSERT_EQ(test, rc, 0);
		for (unsigned int i = 0; i < n[t]; i++) {
			KUNIT_EXPECT_EQ(test, walk.out[i], 0);
			KUNIT_EXPECT_EQ(test, walk.phys[i], 0ULL);
		}
		KUNIT_EXPECT_EQ(test, walk.out[n[t]], U16_MAX);
		KUNIT_EXPECT_EQ(test, walk.phys[n[t]], U64_MAX);
		if (!t)
			KUNIT_EXPECT_EQ(test, img->phys[1][0], U64_MAX);
	}
}

/* After replacing the mock ranges, make both buffers match the real mm. */
static int ub_ring_test_resize(struct ub_ring *b)
{
	vfree(b->last);
	b->last = ub_ring_alloc_image(b->scope->region);
	b->next = ub_ring_alloc_image(b->scope->region);
	return b->last && b->next ? 0 : -ENOMEM;
}

/* Use the KUnit thread's real mm and memcg, without publishing a job
 * or enabling a root-memcg registration from userspace.
 */
static void ub_ring_test_anon(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_region *r = &f->region;
	struct ub_ring *b = &f->ring;
	struct up_ring_event *ev = b->cq->event;
	struct ub_ring_image *first;
	const u32 start = UP_RING_CQ_SIZE - 2;
	unsigned long addr;

	if (!f->scope.memcg || !capable(CAP_SYS_ADMIN))
		kunit_skip(test, "Require memcg and CAP_SYS_ADMIN");
	addr = kunit_vm_mmap(test, NULL, 0, PAGE_SIZE, PROT_READ | PROT_WRITE,
			    MAP_ANONYMOUS | MAP_PRIVATE, 0);
	KUNIT_ASSERT_NE(test, addr, 0UL);
	KUNIT_ASSERT_LT(test, addr, (unsigned long)TASK_SIZE);
	KUNIT_ASSERT_EQ(test, put_user(9U, (u32 __user *)addr), 0);
	lru_add_drain_all();
	r->mm = current->mm;
	r->start = addr;
	r->end = addr + PAGE_SIZE;
	r->file_start = r->file_end = 0;
	f->scope.nid = numa_node_id();
	KUNIT_EXPECT_EQ(test, ub_mglru_enable(r, f->scope.nid, false, NULL), -EXDEV);
	r->mapping_file = &f->file;
	KUNIT_EXPECT_EQ(test, ub_mglru_enable(r, f->scope.nid, true, NULL), -EXDEV);
	r->mapping_file = NULL;
	KUNIT_ASSERT_EQ(test, ub_ring_test_resize(b), 0);
	/* Publish BEGIN and ADD at the end, then END in slot zero. */
	b->cq->tail = U32_MAX - 1;
	b->sq->cq_head = b->cq->tail;
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_REFRESH, 0), 0);
	KUNIT_ASSERT_EQ(test, b->cq->tail, 1U);
	KUNIT_EXPECT_EQ(test, ev[start].op, UP_RING_BEGIN);
	KUNIT_EXPECT_EQ(test, ev[start].begin.pages[0], 1U);
	KUNIT_EXPECT_EQ(test, ev[start].begin.pages[1], 0U);
	KUNIT_EXPECT_EQ(test, ev[start + 1].op, UP_RING_ADD);
	KUNIT_EXPECT_EQ(test, ev[start + 1].slot, 0U);
	KUNIT_EXPECT_TRUE(test, ev[start + 1].state & UP_MGLRU_PRESENT);
	KUNIT_EXPECT_TRUE(test, ev[start + 1].state & UP_MGLRU_YOUNG);
	KUNIT_EXPECT_EQ(test, ev[0].op, UP_RING_END);
	/* The fixture originally marked two file slots as eligible. */
	f->sq.cmd[0].seq = ev[0].seq;
	KUNIT_EXPECT_EQ(test, ub_mglru_validate(&f->scope, &f->sq.cmd[0]), -EINVAL);
	KUNIT_EXPECT_EQ(test, b->cq->sq_head, 0U);
	first = b->last;
	b->sq->cq_head = b->cq->tail;
	f->scope.invalidating = 1;
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_REFRESH, 0), -EAGAIN);
	KUNIT_EXPECT_PTR_EQ(test, b->last, first);
	KUNIT_EXPECT_EQ(test, b->cq->tail, 1U);
	f->scope.invalidating = 0;
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_REFRESH, 0), 0);
	KUNIT_ASSERT_EQ(test, b->cq->tail, 4U);
	KUNIT_EXPECT_EQ(test, ev[1].begin.full, 0U);
	KUNIT_EXPECT_EQ(test, ev[2].op, UP_RING_MOD);
	KUNIT_EXPECT_FALSE(test, ev[2].state & UP_MGLRU_YOUNG);
	KUNIT_EXPECT_PTR_EQ(test, b->next, first);
	KUNIT_EXPECT_TRUE(test, first->state[0][0] & UP_MGLRU_YOUNG);
	b->sq->cq_head = b->cq->tail;
	KUNIT_ASSERT_EQ(test, put_user(10U, (u32 __user *)addr), 0);
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_REFRESH, 0), 0);
	KUNIT_ASSERT_EQ(test, b->cq->tail, 7U);
	KUNIT_EXPECT_EQ(test, ev[5].op, UP_RING_MOD);
	KUNIT_EXPECT_TRUE(test, ev[5].state & UP_MGLRU_YOUNG);
	KUNIT_EXPECT_PTR_EQ(test, b->last, first);
	KUNIT_EXPECT_FALSE(test, b->next->state[0][0] & UP_MGLRU_YOUNG);
}

static void ub_ring_test_packed(struct kunit *test)
{
	static const u32 lengths[][2] = {
		{ 1, 0 }, { 0, 17 }, { 0, UP_MGLRU_PAGES }, { 3, 14 },
		{ 256, 256 }, { UP_MGLRU_PAGES, UP_MGLRU_PAGES },
	};
	struct ub_ring_fixture *f = test->priv;
	struct ub_region *r = &f->region;
	struct ub_ring_image *img;

	for (unsigned int i = 0; i < ARRAY_SIZE(lengths); i++) {
		unsigned long anon = lengths[i][0], file = lengths[i][1];
		unsigned long bytes = sizeof(*img) + (anon + file) * (sizeof(u64) + sizeof(u16));
		struct vm_struct *area;

		r->end = r->start + anon * PAGE_SIZE;
		r->file_end = r->file_start + file * PAGE_SIZE;
		img = ub_ring_alloc_image(r);
		KUNIT_ASSERT_NOT_NULL(test, img);
		f->ring.next = img;
		area = find_vm_area(img);
		KUNIT_ASSERT_NOT_NULL(test, area);
		KUNIT_EXPECT_EQ(test, get_vm_area_size(area), PAGE_ALIGN(bytes));
		KUNIT_EXPECT_EQ(test, img->pages[0], anon);
		KUNIT_EXPECT_EQ(test, img->pages[1], file);
		if (anon) {
			img->phys[0][anon - 1] = 17;
			img->state[0][anon - 1] = 42;
		} else {
			KUNIT_EXPECT_PTR_EQ(test, img->phys[0], NULL);
			KUNIT_EXPECT_PTR_EQ(test, img->state[0], NULL);
		}
		if (file) {
			KUNIT_EXPECT_TRUE(test, IS_ALIGNED((unsigned long)img->phys[1], sizeof(u64)));
			img->phys[1][0] = 18;
			img->phys[1][file - 1] = 19;
			img->state[1][0] = 43;
			img->state[1][file - 1] = 44;
			KUNIT_EXPECT_EQ(test, ub_image_phys(img, UP_MGLRU_PAGES), 18ULL);
			KUNIT_EXPECT_EQ(test, ub_image_phys(img, UP_MGLRU_PAGES + file - 1), 19ULL);
			KUNIT_EXPECT_EQ(test, img->state[1][0], 43U);
			KUNIT_EXPECT_EQ(test, img->state[1][file - 1], 44U);
		} else {
			KUNIT_EXPECT_PTR_EQ(test, img->phys[1], NULL);
			KUNIT_EXPECT_PTR_EQ(test, img->state[1], NULL);
		}
		if (anon) {
			KUNIT_EXPECT_EQ(test, ub_image_phys(img, anon - 1), 17ULL);
			KUNIT_EXPECT_EQ(test, img->state[0][anon - 1], 42U);
		}
		if (anon < UP_MGLRU_PAGES)
			KUNIT_EXPECT_EQ(test, ub_image_phys(img, anon), 0ULL);
		KUNIT_EXPECT_EQ(test, ub_image_phys(img, UP_MGLRU_PAGES + file), 0ULL);
		KUNIT_EXPECT_EQ(test, ub_image_phys(img, U16_MAX), 0ULL);
		vfree(img);
		f->ring.next = NULL;
	}
}

static void ub_ring_test_rejoin_needed(struct kunit *test)
{
	static const unsigned int other[] = {
		UP_RING_RESYNC, UP_RING_ENTER, UP_RING_ARM, UP_RING_DRAIN, UP_RING_CANCEL,
	};
	static const int errors[] = { -EAGAIN, -ESTALE, -ENOSPC, -EBUSY, -EINVAL, 1 };

	KUNIT_EXPECT_TRUE(test, ub_rejoin_needed(true, UP_RING_REFRESH, 0, 1));
	KUNIT_EXPECT_TRUE(test, ub_rejoin_needed(true, UP_RING_REFRESH, 0, UP_MGLRU_PAGES));
	KUNIT_EXPECT_FALSE(test, ub_rejoin_needed(false, UP_RING_REFRESH, 0, 1));
	KUNIT_EXPECT_FALSE(test, ub_rejoin_needed(true, UP_RING_REFRESH, 0, 0));
	for (unsigned int i = 0; i < ARRAY_SIZE(other); i++)
		KUNIT_EXPECT_FALSE(test, ub_rejoin_needed(true, other[i], 0, 1));
	for (unsigned int i = 0; i < ARRAY_SIZE(errors); i++)
		KUNIT_EXPECT_FALSE(test, ub_rejoin_needed(true, UP_RING_REFRESH, errors[i], 1));
}

static void ub_ring_test_rejoin_match(struct kunit *test)
{
	struct ub_ring_fixture *fixture = test->priv;
	struct mem_cgroup *cg = fixture->scope.memcg, *other;
	struct ub_rejoin_filter *f;
	struct address_space *map;
	pgoff_t first = 17, last = first + UP_MGLRU_PAGES - 1;

	KUNIT_ASSERT_NOT_NULL(test, cg);
	other = kunit_kzalloc(test, sizeof(*other), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, other);
	map = kunit_kcalloc(test, 2, sizeof(*map), GFP_KERNEL);
	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, map);
	KUNIT_ASSERT_NOT_NULL(test, f);
	f->mapping = map;
	f->first = first;
	f->memcg = cg;
	f->nid = 1;
	__set_bit(0, f->missing);
	__set_bit(UP_MGLRU_PAGES - 1, f->missing);
	KUNIT_EXPECT_TRUE(test, ub_rejoin_match(f, map, first, cg, 1));
	KUNIT_EXPECT_TRUE(test, ub_rejoin_match(f, map, last, cg, 1));
	KUNIT_EXPECT_FALSE(test, ub_rejoin_match(f, map, first + 1, cg, 1));
	KUNIT_EXPECT_FALSE(test, ub_rejoin_match(f, map, first - 1, cg, 1));
	KUNIT_EXPECT_FALSE(test, ub_rejoin_match(f, map, last + 1, cg, 1));
	KUNIT_EXPECT_FALSE(test, ub_rejoin_match(f, map + 1, first, cg, 1));
	KUNIT_EXPECT_FALSE(test, ub_rejoin_match(f, map, first, other, 1));
	KUNIT_EXPECT_FALSE(test, ub_rejoin_match(f, map, first, NULL, 1));
	KUNIT_EXPECT_FALSE(test, ub_rejoin_match(f, map, first, cg, 0));

	/* Truncating the offset to u32 aliases bit zero. Adding the range
	 * length to a high first index can also wrap a valid upper bound.
	 */
	KUNIT_EXPECT_FALSE(test, ub_rejoin_match(f, map, first + BIT_ULL(32), cg, 1));
	KUNIT_EXPECT_FALSE(test, ub_rejoin_match(f, map, U64_MAX, cg, 1));
	f->first = U64_MAX - 2;
	__set_bit(2, f->missing);
	__set_bit(3, f->missing);
	KUNIT_EXPECT_TRUE(test, ub_rejoin_match(f, map, U64_MAX, cg, 1));
	KUNIT_EXPECT_FALSE(test, ub_rejoin_match(f, map, 0, cg, 1));
}

static void ub_ring_test_rejoin_split(struct kunit *test)
{
	static const struct {
		unsigned int nr;
		unsigned long selected;
	} cases[] = {
		{ 0, 0 }, { 1, BIT(0) }, { 5, 0 }, { 5, BIT(1) | BIT(3) },
		{ PAGEVEC_SIZE, BIT(0) | BIT(2) | BIT(PAGEVEC_SIZE - 1) },
		{ PAGEVEC_SIZE, GENMASK(PAGEVEC_SIZE - 1, 0) },
	};
	struct folio_batch pending, take;
	struct folio *tokens;

	/* Opaque identities with a refcount sentinel. Never pass these
	 * stand-ins to a page allocator, a release helper or the real LRU.
	 */
	tokens = kunit_kcalloc(test, PAGEVEC_SIZE, sizeof(*tokens), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tokens);
	for (unsigned int c = 0; c < ARRAY_SIZE(cases); c++) {
		unsigned long mask = cases[c].selected;
		unsigned int kept = 0, taken = 0;

		folio_batch_init(&pending);
		folio_batch_init(&take);
		for (unsigned int i = 0; i < cases[c].nr; i++) {
			atomic_set(&tokens[i]._refcount, 23);
			folio_batch_add(&pending, &tokens[i]);
		}
		ub_rejoin_split(&pending, &take, mask);
		KUNIT_ASSERT_EQ(test, folio_batch_count(&take), (unsigned int)hweight_long(mask));
		KUNIT_ASSERT_EQ(test, folio_batch_count(&pending) + folio_batch_count(&take),
				cases[c].nr);
		for (unsigned int i = 0; i < cases[c].nr; i++) {
			struct folio *p;

			if (mask & BIT(i))
				p = take.folios[taken++];
			else
				p = pending.folios[kept++];
			KUNIT_EXPECT_PTR_EQ(test, p, &tokens[i]);
			KUNIT_EXPECT_EQ(test, atomic_read(&tokens[i]._refcount), 23);
		}
	}
}

static int ub_test_replace(struct ub_ring_fixture *f, struct up_mglru_apply *req)
{
	int rc;

	mutex_lock(&f->region.lock);
	rc = ub_ring_replace(&f->ring, req);
	mutex_unlock(&f->region.lock);
	return rc;
}

static void ub_test_peek_image(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring *b = &f->ring;
	int rc;

	ub_ring_test_publish(test);
	b->last->seq = f->job.req.seq;
	KUNIT_EXPECT_EQ(test, ub_test_replace(f, &f->job.req), -ESTALE);
	/* No live mm in this fixture. Exercise the error path then supply
	 * the cold bits we would get from two file PTEs in different words.
	 */
	mutex_lock(&f->region.lock);
	rc = ub_ring_peek(b, b->last->seq, NULL);
	mutex_unlock(&f->region.lock);
	KUNIT_EXPECT_EQ(test, rc, -ESTALE);
	b->peek.seq = b->last->seq;
	b->peek.cold[0] = BIT_ULL(1);
	b->peek.cold[ARRAY_SIZE(b->peek.cold) - 1] = BIT_ULL(63);
}

static void ub_ring_test_replace(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring *b = &f->ring;
	struct up_mglru_apply req;
	unsigned long expires;
	int rc;

	ub_test_peek_image(test);
	req = f->job.req;
	expires = f->job.expires;
	swap(req.slot[0], req.slot[1]);
	mutex_lock(&f->region.lock);
	rc = ub_ring_peek(b, req.seq, NULL);
	mutex_unlock(&f->region.lock);
	KUNIT_EXPECT_EQ(test, rc, -EALREADY);
	KUNIT_ASSERT_EQ(test, ub_test_replace(f, &req), 0);
	KUNIT_EXPECT_EQ(test, ub_test_replace(f, &req), -EALREADY);
	KUNIT_EXPECT_EQ(test, b->phase, UB_JOB_ARMED);
	KUNIT_EXPECT_PTR_EQ(test, ub_armed[f->job.run.registry], &f->file);
	KUNIT_EXPECT_EQ(test, f->job.expires, expires);
	KUNIT_EXPECT_EQ(test, f->job.target[0].addr, f->region.file_end - PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, f->job.target[1].addr, f->region.file_start + PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, b->cq->tail, 0U);
	KUNIT_EXPECT_EQ(test, b->cq->sq_head, 1U);
	KUNIT_EXPECT_EQ(test, f->scope.ready, 0ULL);
	KUNIT_EXPECT_EQ(test, ub_ring_cancel(b), 0);
	flush_delayed_work(&b->timeout);
	ub_ring_test_done(test, 0, -ECANCELED);
}

static void ub_ring_test_replace_invalid(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_mglru_apply original, req;

	ub_test_peek_image(test);
	original = req = f->job.req;
	req.seq++;
	KUNIT_EXPECT_EQ(test, ub_test_replace(f, &req), -ESTALE);
	req = original;
	req.slot[1] = req.slot[0];
	KUNIT_EXPECT_EQ(test, ub_test_replace(f, &req), -EINVAL);
	req.slot[1] = 0;
	req.count--;
	KUNIT_EXPECT_EQ(test, ub_test_replace(f, &req), -EINVAL);
	req = original;
	__set_bit(0, f->scope.eligible);
	req.slot[1] = 0;
	KUNIT_EXPECT_EQ(test, ub_test_replace(f, &req), -EINVAL);
	__set_bit(UP_MGLRU_PAGES, f->scope.eligible);
	req.slot[1] = UP_MGLRU_PAGES;
	KUNIT_EXPECT_EQ(test, ub_test_replace(f, &req), -EINVAL);
	f->scope.invalidating++;
	KUNIT_EXPECT_EQ(test, ub_test_replace(f, &original), -ESTALE);
	f->scope.invalidating--;
	f->scope.generation++;
	KUNIT_EXPECT_EQ(test, ub_test_replace(f, &original), -ESTALE);
	KUNIT_EXPECT_MEMEQ(test, &f->job.req, &original, sizeof(original));
	KUNIT_EXPECT_FALSE(test, f->ring.replaced);
	KUNIT_EXPECT_EQ(test, ub_ring_cancel(&f->ring), 0);
	ub_ring_test_done(test, 0, -ECANCELED);
}

static void ub_ring_test_replace_late(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_mglru_apply original, req;

	ub_test_peek_image(test);
	original = req = f->job.req;
	swap(req.slot[0], req.slot[1]);
	spin_lock(&ub_job_lock);
	ub_ring_claim(&f->ring, f->job.run.registry);
	spin_unlock(&ub_job_lock);
	KUNIT_EXPECT_EQ(test, ub_test_replace(f, &req), -EBUSY);
	ub_ring_complete(&f->ring, 0);
	KUNIT_EXPECT_EQ(test, ub_test_replace(f, &req), -ENOENT);
	KUNIT_EXPECT_MEMEQ(test, &f->job.req, &original, sizeof(original));
	ub_ring_test_done(test, 0, 0);
}

static void ub_ring_test_replace_expired(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_mglru_apply req;

	ub_test_peek_image(test);
	req = f->job.req;
	f->job.expires = jiffies;
	KUNIT_EXPECT_EQ(test, ub_test_replace(f, &req), -ETIMEDOUT);
	flush_delayed_work(&f->ring.timeout);
	ub_ring_test_done(test, 0, -ETIMEDOUT);
}

static void ub_ring_test_replace_run(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	int rc;

	ub_run_test_arm(test);
	mutex_lock(&f->region.lock);
	rc = ub_ring_peek(&f->ring, f->job.req.seq, NULL);
	mutex_unlock(&f->region.lock);
	KUNIT_EXPECT_EQ(test, rc, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ub_ring_cancel(&f->ring), 0);
}

static void ub_suffix_claim(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	unsigned int index = f->job.run.index;

	ub_run_test_claim(test);
	f->job.result.isolated = 1;
	f->job.result.reclaimed = 1;
	ub_ring_complete(&f->ring, 0);
	ub_run_test_done(test, index, 0, 1);
}

/* Emulate a file PTE scan that found all the original slots cold.
 * In particular some skipped prefix slots are still present.
 */
static void ub_suffix_view(struct kunit *test, struct up_ring_run_replace *r)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring *b = &f->ring;
	unsigned int i;

	memset(r, 0, sizeof(*r));
	mutex_lock(&f->region.lock);
	b->peek.seq = b->last->seq = 42;
	b->peek_index = r->index = f->job.run.index;
	b->peek_batches = r->batches = f->job.run.nr;
	b->replaced = false;
	memset(b->peek.cold, 0xff, sizeof(b->peek.cold));
	ub_ring_exclude_prefix(b, r->index);
	for (i = r->index; i < r->batches; i++) {
		r->cmd[i] = f->job.run.cmd[i];
		swap(r->cmd[i].slot[0], r->cmd[i].slot[1]);
	}
	mutex_unlock(&f->region.lock);
}

static int ub_suffix_submit(struct ub_ring_fixture *f, struct up_ring_run_replace *r)
{
	int rc;

	mutex_lock(&f->region.lock);
	rc = ub_ring_replace_run(&f->ring, r, false, 0);
	mutex_unlock(&f->region.lock);
	return rc;
}

static void ub_ring_test_suffix_fifo(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring *b = &f->ring;
	struct up_ring_run_replace r;
	struct up_ring_event prefix;
	unsigned long expires;
	unsigned int i;

	ub_run_test_arm(test);
	expires = f->job.expires;
	ub_suffix_claim(test);
	prefix = b->cq->event[UP_RING_CQ_SIZE - 2];
	ub_suffix_view(test, &r);
	KUNIT_EXPECT_EQ(test, b->peek.cold[0], GENMASK_ULL(63, 32));
	swap(r.cmd[1].slot[0], r.cmd[3].slot[0]);
	KUNIT_ASSERT_EQ(test, ub_suffix_submit(f, &r), 0);
	KUNIT_EXPECT_EQ(test, ub_suffix_submit(f, &r), -EALREADY);
	KUNIT_EXPECT_EQ(test, b->cq->tail, U32_MAX);
	KUNIT_EXPECT_EQ(test, b->cq->sq_head, 2U);
	for (i = 1; i < r.batches; i++) {
		unsigned long page = r.cmd[i].slot[0] - UP_MGLRU_PAGES;

		KUNIT_EXPECT_EQ(test, f->job.expires, expires);
		KUNIT_EXPECT_EQ(test, f->job.run.index, i);
		KUNIT_EXPECT_EQ(test, f->job.target[0].addr, f->region.file_start + page * PAGE_SIZE);
		KUNIT_EXPECT_MEMEQ(test, &f->job.req, &r.cmd[i], sizeof(f->job.req));
		ub_suffix_claim(test);
	}
	KUNIT_EXPECT_MEMEQ(test, &prefix, &b->cq->event[UP_RING_CQ_SIZE - 2], sizeof(prefix));
	KUNIT_EXPECT_EQ(test, b->cq->tail, 2U);
	KUNIT_EXPECT_EQ(test, ub_nr_armed, 0U);
	KUNIT_EXPECT_EQ(test, b->phase, UB_JOB_IDLE);
}

static void ub_ring_test_suffix_invalid(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_run_replace r;
	struct ub_file_run original;

	ub_run_test_arm(test);
	ub_suffix_claim(test);
	original = f->job.run;
	ub_suffix_view(test, &r);
	r.batches++;
	KUNIT_EXPECT_EQ(test, ub_suffix_submit(f, &r), -EINVAL);
	r.batches--;
	r.cmd[0].reserved = 1;
	KUNIT_EXPECT_EQ(test, ub_suffix_submit(f, &r), -EINVAL);
	r.cmd[0].reserved = 0;
	r.cmd[3].seq++;
	KUNIT_EXPECT_EQ(test, ub_suffix_submit(f, &r), -ESTALE);
	r.cmd[3].seq--;
	r.cmd[3].slot[2] = r.cmd[1].slot[1];
	KUNIT_EXPECT_EQ(test, ub_suffix_submit(f, &r), -EINVAL);
	/* Earlier unisolated slot must not be recycled either. */
	r.cmd[3].slot[2] = original.cmd[0].slot[3];
	KUNIT_EXPECT_EQ(test, ub_suffix_submit(f, &r), -EINVAL);
	r.cmd[3].slot[2] = original.cmd[3].slot[2];
	r.cmd[3].slot[--r.cmd[3].count] = 0;
	KUNIT_EXPECT_EQ(test, ub_suffix_submit(f, &r), -EINVAL);
	KUNIT_EXPECT_MEMEQ(test, &f->job.run, &original, sizeof(original));
	KUNIT_EXPECT_MEMEQ(test, &f->job.req, &original.cmd[1], sizeof(f->job.req));
	KUNIT_EXPECT_FALSE(test, f->ring.replaced);
	KUNIT_ASSERT_EQ(test, ub_ring_cancel(&f->ring), 0);
	for (unsigned int n = 1; n < UP_RING_FILE_RUN_MAX; n++)
		ub_run_test_done(test, n, -ECANCELED, 0);
}

static void ub_ring_test_suffix_cursor(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_run_replace r;
	struct up_mglru_apply orig;

	ub_run_test_arm(test);
	ub_suffix_view(test, &r);
	orig = f->job.run.cmd[1];
	ub_run_test_claim(test);
	KUNIT_EXPECT_EQ(test, ub_suffix_submit(f, &r), -EBUSY);
	ub_ring_complete(&f->ring, 0);
	KUNIT_EXPECT_EQ(test, ub_suffix_submit(f, &r), -ESTALE);
	KUNIT_EXPECT_MEMEQ(test, &f->job.req, &orig, sizeof(orig));
	/* A fresh request at index 1 may now win. */
	ub_suffix_view(test, &r);
	swap(r.cmd[1].slot[1], r.cmd[2].slot[1]);
	KUNIT_ASSERT_EQ(test, ub_suffix_submit(f, &r), 0);
	ub_suffix_claim(test);
	ub_suffix_view(test, &r);
	/* Slot 64 was skipped in the replaced prefix. The next PEEK
	 * must exclude that position and leave the displaced slot 32.
	 */
	KUNIT_EXPECT_EQ(test, f->ring.peek.cold[0], BIT_ULL(63) | BIT_ULL(32));
	KUNIT_EXPECT_EQ(test, f->ring.peek.cold[1], ~BIT_ULL(0));
	f->scope.generation++;
	KUNIT_EXPECT_EQ(test, ub_suffix_submit(f, &r), -ESTALE);
	KUNIT_ASSERT_EQ(test, ub_ring_cancel(&f->ring), 0);
	ub_run_test_done(test, 2, -ECANCELED, 0);
	ub_run_test_done(test, 3, -ECANCELED, 0);
}

static void ub_ring_test_suffix_expiry(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_run_replace r;

	ub_run_test_arm(test);
	ub_suffix_claim(test);
	ub_suffix_view(test, &r);
	f->job.expires = jiffies;
	KUNIT_EXPECT_EQ(test, ub_suffix_submit(f, &r), -ETIMEDOUT);
	flush_delayed_work(&f->ring.timeout);
	KUNIT_EXPECT_EQ(test, ub_suffix_submit(f, &r), -ENOENT);
	for (unsigned int n = 1; n < UP_RING_FILE_RUN_MAX; n++)
		ub_run_test_done(test, n, -ETIMEDOUT, 0);
}

static void ub_full_test_arm(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;

	ub_run_test_setup(test);
	for (unsigned int n = 0; n < UP_RING_FILE_RUN_MAX; n++) {
		u32 pos = (f->ring.cq->sq_head + n) & (UP_RING_SQ_SIZE - 1);
		struct up_mglru_apply *p = &f->sq.cmd[pos];

		while (p->count < UP_MGLRU_BATCH) {
			u16 slot = UP_MGLRU_PAGES + n * UP_MGLRU_BATCH + p->count;

			__set_bit(slot, f->scope.eligible);
			p->slot[p->count++] = slot;
		}
	}
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ARM_FILE_RUN, 0), 0);
}

static int ub_test_trim(struct ub_ring_fixture *f, struct up_ring_run_replace *r)
{
	int rc;

	mutex_lock(&f->region.lock);
	rc = ub_ring_replace_run(&f->ring, r, true, 0);
	mutex_unlock(&f->region.lock);
	return rc;
}

static void ub_ring_test_trim_abort(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_run_replace r;

	ub_full_test_arm(test);
	ub_suffix_claim(test);
	ub_suffix_view(test, &r);
	r.cmd[3].slot[--r.cmd[3].count] = 0;
	KUNIT_EXPECT_EQ(test, ub_suffix_submit(f, &r), -EINVAL);
	r.cmd[2].slot[--r.cmd[2].count] = 0;
	KUNIT_EXPECT_EQ(test, ub_test_trim(f, &r), -EINVAL);
	KUNIT_EXPECT_EQ(test, f->job.run.cmd[3].count, 32U);
	ub_suffix_view(test, &r);
	memset(r.cmd[3].slot, 0, sizeof(r.cmd[3].slot));
	r.cmd[3].count = 0;
	KUNIT_EXPECT_EQ(test, ub_test_trim(f, &r), -EINVAL);
	ub_suffix_view(test, &r);
	r.cmd[3].slot[--r.cmd[3].count] = 0;
	KUNIT_ASSERT_EQ(test, ub_test_trim(f, &r), 0);
	KUNIT_EXPECT_EQ(test, f->job.req.count, 32U);
	KUNIT_ASSERT_EQ(test, ub_ring_cancel(&f->ring), 0);
	KUNIT_EXPECT_EQ(test, f->ring.cq->tail, 2U);
	ub_run_test_done(test, 0, 0, 1);
	for (unsigned int n = 1; n < UP_RING_FILE_RUN_MAX; n++) {
		u32 pos = (U32_MAX - 1 + n) & (UP_RING_CQ_SIZE - 1);
		struct up_ring_event *e = &f->ring.cq->event[pos];

		KUNIT_EXPECT_EQ(test, e->slot, n);
		KUNIT_EXPECT_EQ(test, e->done.count, n == 3 ? 31U : 32U);
		KUNIT_EXPECT_EQ(test, e->done.status, -ECANCELED);
	}
}

static void ub_ring_test_trim_last(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_run_replace r;
	struct up_ring_event *e = &f->ring.cq->event[1];

	ub_full_test_arm(test);
	for (unsigned int i = 0; i < 3; i++) {
		ub_run_test_claim(test);
		ub_ring_complete(&f->ring, 0);
	}
	ub_suffix_view(test, &r);
	r.cmd[3].count = 1;
	memset(&r.cmd[3].slot[1], 0, (UP_MGLRU_BATCH - 1) * sizeof(r.cmd[3].slot[0]));
	KUNIT_ASSERT_EQ(test, ub_test_trim(f, &r), 0);
	KUNIT_EXPECT_EQ(test, f->job.req.count, 1U);
	KUNIT_EXPECT_EQ(test, f->job.cap.count, 1U);
	KUNIT_EXPECT_EQ(test, f->job.result.count, 1U);
	flush_delayed_work(&f->ring.timeout);
	KUNIT_EXPECT_EQ(test, f->ring.cq->tail, 2U);
	KUNIT_EXPECT_EQ(test, e->slot, 3U);
	KUNIT_EXPECT_EQ(test, e->done.count, 1U);
	KUNIT_EXPECT_EQ(test, e->done.status, -ETIMEDOUT);
}

static void ub_ring_test_trim_late(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_run_replace r;

	ub_full_test_arm(test);
	ub_suffix_view(test, &r);
	r.cmd[3].slot[--r.cmd[3].count] = 0;
	ub_run_test_claim(test);
	KUNIT_EXPECT_EQ(test, ub_test_trim(f, &r), -EBUSY);
	ub_ring_complete(&f->ring, 0);
	KUNIT_EXPECT_EQ(test, ub_test_trim(f, &r), -ESTALE);
	KUNIT_EXPECT_EQ(test, f->job.run.cmd[3].count, 32U);
	KUNIT_ASSERT_EQ(test, ub_ring_cancel(&f->ring), 0);
	KUNIT_EXPECT_EQ(test, f->ring.cq->event[1].done.count, 32U);
}

static int ub_test_cool(struct ub_ring_fixture *f, struct up_ring_run_cool *q)
{
	int rc;

	mutex_lock(&f->region.lock);
	rc = ub_ring_cool_run(&f->ring, q);
	mutex_unlock(&f->region.lock);
	return rc;
}

static void ub_ring_test_cool_set(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_run_cool *q = kunit_kzalloc(test, sizeof(*q), GFP_KERNEL);
	struct up_ring_run_replace r;
	struct ub_ring *b = &f->ring;

	KUNIT_ASSERT_NOT_NULL(test, q);
	ub_full_test_arm(test);
	ub_suffix_claim(test);
	ub_suffix_view(test, &r);
	q->index = r.index;
	q->batches = r.batches;
	q->seq = 42;
	KUNIT_EXPECT_EQ(test, ub_test_cool(f, q), -ESTALE);
	KUNIT_ASSERT_EQ(test, ub_suffix_submit(f, &r), 0);
	/* The prefix, current nominations and initially young slots must
	 * never be marked. Slot 129 had no PEEK observation and slot 131
	 * was observed cold. Neither can start a new observation window.
	 */
	mutex_lock(&f->region.lock);
	memset(b->peek.cold, 0, sizeof(b->peek.cold));
	b->peek.cold[2] = BIT_ULL(3);
	bitmap_set(b->peek_young, 0, 129);
	__set_bit(130, b->peek_young);
	__set_bit(132, b->peek_young);
	__set_bit(UP_MGLRU_PAGES + 128, f->scope.eligible);
	__set_bit(UP_MGLRU_PAGES + 129, f->scope.eligible);
	__set_bit(UP_MGLRU_PAGES + 130, f->scope.eligible);
	__set_bit(UP_MGLRU_PAGES + 131, f->scope.eligible);
	b->last->state[1][130] = UP_MGLRU_YOUNG;
	__clear_bit(2 * UP_MGLRU_PAGES - 1, f->scope.eligible);
	ub_ring_cool_candidates(b, q);
	mutex_unlock(&f->region.lock);
	KUNIT_EXPECT_EQ(test, q->marked[2], BIT_ULL(0));
	q->marked[2] = 0;
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(q->marked, 0, sizeof(q->marked)), NULL);
	/* Zero mm_users prevents a walk. A failed attempt cannot remark. */
	KUNIT_EXPECT_EQ(test, ub_test_cool(f, q), -ESTALE);
	KUNIT_EXPECT_EQ(test, ub_test_cool(f, q), -EALREADY);
	KUNIT_ASSERT_EQ(test, ub_ring_cancel(b), 0);
	KUNIT_EXPECT_EQ(test, ub_test_cool(f, q), -ENOENT);
}

static void ub_ring_test_cool_cursor(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_run_cool *q = kunit_kzalloc(test, sizeof(*q), GFP_KERNEL);
	struct up_ring_run_replace r;

	KUNIT_ASSERT_NOT_NULL(test, q);
	q->batches = 4;
	q->seq = 42;
	ub_full_test_arm(test);
	ub_suffix_view(test, &r);
	KUNIT_ASSERT_EQ(test, ub_suffix_submit(f, &r), 0);
	q->index = 3;
	KUNIT_EXPECT_EQ(test, ub_test_cool(f, q), -EINVAL);
	q->index = 0;
	q->seq++;
	KUNIT_EXPECT_EQ(test, ub_test_cool(f, q), -ESTALE);
	q->seq--;
	ub_run_test_claim(test);
	KUNIT_EXPECT_EQ(test, ub_test_cool(f, q), -EBUSY);
	ub_ring_complete(&f->ring, 0);
	KUNIT_EXPECT_EQ(test, ub_test_cool(f, q), -ESTALE);
	q->index++;
	KUNIT_EXPECT_EQ(test, ub_test_cool(f, q), -ESTALE);
	ub_suffix_view(test, &r);
	KUNIT_ASSERT_EQ(test, ub_suffix_submit(f, &r), 0);
	f->job.expires = jiffies;
	KUNIT_EXPECT_EQ(test, ub_test_cool(f, q), -ETIMEDOUT);
	flush_delayed_work(&f->ring.timeout);
	KUNIT_EXPECT_EQ(test, ub_test_cool(f, q), -ENOENT);
}

static void ub_ring_test_cool_trim(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_run_cool *q = kunit_kzalloc(test, sizeof(*q), GFP_KERNEL);
	struct up_ring_run_replace r;

	KUNIT_ASSERT_NOT_NULL(test, q);
	q->batches = 4;
	q->seq = 42;
	ub_full_test_arm(test);
	ub_suffix_view(test, &r);
	r.cmd[3].slot[--r.cmd[3].count] = 0;
	KUNIT_ASSERT_EQ(test, ub_test_trim(f, &r), 0);
	KUNIT_EXPECT_EQ(test, ub_test_cool(f, q), -EALREADY);
	KUNIT_ASSERT_EQ(test, ub_ring_cancel(&f->ring), 0);
	KUNIT_EXPECT_EQ(test, f->ring.cq->event[1].done.count, 31U);
}

static void ub_spare_view(struct kunit *test, struct up_ring_run_spare *q)
{
	struct ub_ring_fixture *f = test->priv;

	ub_suffix_view(test, &q->run);
	f->ring.last->pages[1] = 129;
	q->slot = UP_MGLRU_PAGES + 128;
	__set_bit(q->slot, f->scope.eligible);
}

static int ub_spare_submit(struct ub_ring_fixture *f, const struct up_ring_run_spare *q)
{
	int rc;

	mutex_lock(&f->region.lock);
	rc = ub_ring_replace_spare(&f->ring, q);
	mutex_unlock(&f->region.lock);
	return rc;
}

static void ub_ring_test_spare_invalid(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_run_spare q = {};
	struct up_mglru_apply original;
	u32 invalid[] = { 0, 1, UP_MGLRU_PAGES, UP_MGLRU_PAGES + 32,
			  UP_MGLRU_PAGES + 127, UP_MGLRU_PAGES + 129,
			  2 * UP_MGLRU_PAGES, BIT(16) + UP_MGLRU_PAGES + 128 };
	unsigned int i;

	ub_full_test_arm(test);
	ub_suffix_claim(test);
	original = f->job.req;
	ub_spare_view(test, &q);
	for (i = 0; i < ARRAY_SIZE(invalid); i++) {
		q.slot = invalid[i];
		KUNIT_EXPECT_EQ(test, ub_spare_submit(f, &q), -EINVAL);
	}
	q.slot = UP_MGLRU_PAGES + 128;
	q.reserved++;
	KUNIT_EXPECT_EQ(test, ub_spare_submit(f, &q), -EINVAL);
	q.reserved = 0;
	f->ring.peek.cold[2] = 0;
	KUNIT_EXPECT_EQ(test, ub_spare_submit(f, &q), -EINVAL);
	f->ring.peek.cold[2] = 1;
	__clear_bit(q.slot, f->scope.eligible);
	KUNIT_EXPECT_EQ(test, ub_spare_submit(f, &q), -EINVAL);
	__set_bit(q.slot, f->scope.eligible);
	q.run.cmd[3].slot[--q.run.cmd[3].count] = 0;
	KUNIT_EXPECT_EQ(test, ub_spare_submit(f, &q), -EINVAL);
	KUNIT_EXPECT_EQ(test, f->job.run.spare, 0U);
	KUNIT_EXPECT_MEMEQ(test, &original, &f->job.req, sizeof(original));
	ub_spare_view(test, &q);
	KUNIT_ASSERT_EQ(test, ub_spare_submit(f, &q), 0);
	KUNIT_EXPECT_EQ(test, ub_spare_submit(f, &q), -EALREADY);
	KUNIT_EXPECT_FALSE(test, f->ring.coolable);
	KUNIT_ASSERT_EQ(test, ub_ring_cancel(&f->ring), 0);
	KUNIT_EXPECT_EQ(test, f->ring.cq->event[1].done.status, -ECANCELED);
	KUNIT_EXPECT_EQ(test, f->ring.cq->event[1].spare_slot, 0U);
}

static void ub_ring_test_spare_switch(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring_job *j = &f->job;
	struct up_ring_run_spare q = {};
	struct up_ring_event *e = &f->ring.cq->event[1];
	unsigned long expires;

	ub_full_test_arm(test);
	expires = j->expires;
	ub_spare_view(test, &q);
	KUNIT_ASSERT_EQ(test, ub_spare_submit(f, &q), 0);
	for (int i = 0; i < 3; i++) {
		ub_run_test_claim(test);
		KUNIT_EXPECT_FALSE(test, ub_ring_spare_tail(j));
		ub_ring_complete(&f->ring, 0);
	}
	ub_run_test_claim(test);
	KUNIT_ASSERT_TRUE(test, ub_ring_spare_tail(j));
	KUNIT_EXPECT_EQ(test, j->expires, expires);
	ub_ring_switch_spare(&f->ring);
	KUNIT_EXPECT_EQ(test, j->req.slot[31], q.slot);
	KUNIT_EXPECT_EQ(test, j->target[31].addr, f->region.file_start + 128 * PAGE_SIZE);
	KUNIT_EXPECT_MEMEQ(test, &j->run.cmd[3], &q.run.cmd[3], sizeof(j->req));
	j->result.isolated = j->result.reclaimed = BIT(31);
	ub_ring_complete(&f->ring, 0);
	KUNIT_EXPECT_EQ(test, f->ring.cq->tail, 2U);
	KUNIT_EXPECT_EQ(test, e->done.reclaimed, BIT(31));
	KUNIT_EXPECT_EQ(test, e->done.recent, 0U);
	KUNIT_EXPECT_EQ(test, e->spare_slot, q.slot);
	KUNIT_EXPECT_EQ(test, ub_ring_phase(&f->ring), UB_JOB_IDLE);
}

static void ub_ring_test_spare_stale(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_run_spare q = {};
	struct up_ring_event *e = &f->ring.cq->event[1];

	ub_full_test_arm(test);
	for (int i = 0; i < 3; i++) {
		ub_run_test_claim(test);
		ub_ring_complete(&f->ring, 0);
	}
	ub_spare_view(test, &q);
	KUNIT_ASSERT_EQ(test, ub_spare_submit(f, &q), 0);
	ub_run_test_claim(test);
	ub_ring_switch_spare(&f->ring);
	/* A generation change before isolation discards the lookup. */
	ub_ring_complete(&f->ring, -ESTALE);
	KUNIT_EXPECT_EQ(test, e->done.status, -ESTALE);
	KUNIT_EXPECT_EQ(test, e->spare_slot, 0U);
	KUNIT_EXPECT_EQ(test, e->done.isolated | e->done.reclaimed, 0U);
}

static void ub_swap_spare_setup(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_mglru_apply *req = &f->sq.cmd[0];

	ub_ring_test_require_arm(test);
	f->ring.last->seq = req->seq;
	f->ring.last->pages[0] = 33;
	req->count = UP_MGLRU_BATCH;
	for (int i = 0; i < req->count; i++)
		req->slot[i] = i + 1;
	bitmap_set(f->scope.eligible, 0, 34);
}

static int ub_swap_spare_arm(struct ub_ring_fixture *f, u32 spare)
{
	int rc;

	mutex_lock(&f->region.lock);
	rc = ub_ring_arm(&f->file, UP_RING_CQ_SIZE, f->sq.tail, UP_RING_ARM_SWAP_SPARE, spare, 0);
	mutex_unlock(&f->region.lock);
	return rc;
}

static void ub_ring_test_swap_bounds(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_mglru_apply *req = &f->sq.cmd[0];

	ub_swap_spare_setup(test);
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ARM_SWAP_SPARE, 0), -EFAULT);
	KUNIT_EXPECT_EQ(test, ub_swap_spare_arm(f, 32), -EINVAL);
	KUNIT_EXPECT_EQ(test, ub_swap_spare_arm(f, 33), -EINVAL);
	KUNIT_EXPECT_EQ(test, ub_swap_spare_arm(f, 1U << 16), -EINVAL);
	KUNIT_EXPECT_EQ(test, ub_swap_spare_arm(f, UP_RING_ANON_SPARE), -EINVAL);
	f->sq.tail++;
	KUNIT_EXPECT_EQ(test, ub_swap_spare_arm(f, 0), -EINVAL);
	f->sq.tail--;
	req->count--;
	req->slot[31] = 0;
	KUNIT_EXPECT_EQ(test, ub_swap_spare_arm(f, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, f->ring.cq->sq_head, 0U);
	KUNIT_EXPECT_EQ(test, ub_ring_phase(&f->ring), UB_JOB_IDLE);
}

static void ub_ring_test_swap_inventory(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;

	ub_swap_spare_setup(test);
	f->ring.last->state[0][1] = UP_MGLRU_YOUNG;
	KUNIT_EXPECT_EQ(test, ub_swap_spare_arm(f, 0), -EINVAL);
	f->ring.last->state[0][1] = 0;
	f->ring.last->state[0][0] = UP_MGLRU_YOUNG;
	KUNIT_EXPECT_EQ(test, ub_swap_spare_arm(f, 0), -EINVAL);
	f->ring.last->state[0][0] = 0;
	__clear_bit(0, f->scope.eligible);
	KUNIT_EXPECT_EQ(test, ub_swap_spare_arm(f, 0), -EINVAL);
	__set_bit(0, f->scope.eligible);
	f->ring.last->seq++;
	KUNIT_EXPECT_EQ(test, ub_swap_spare_arm(f, 0), -ESTALE);
	KUNIT_EXPECT_EQ(test, f->scope.ready, 42ULL);
	KUNIT_EXPECT_EQ(test, f->ring.cq->sq_head, 0U);
}

static void ub_swap_spare_claim(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;

	ub_swap_spare_setup(test);
	KUNIT_ASSERT_EQ(test, ub_swap_spare_arm(f, 0), 0);
	KUNIT_ASSERT_TRUE(test, f->job.anon);
	KUNIT_ASSERT_FALSE(test, f->job.background);
	KUNIT_ASSERT_TRUE(test, f->job.cap.userspace_drain);
	KUNIT_ASSERT_TRUE(test, ub_ring_spare_tail(&f->job));
	spin_lock(&ub_job_lock);
	ub_ring_claim(&f->ring, f->job.run.registry);
	spin_unlock(&ub_job_lock);
	KUNIT_EXPECT_EQ(test, ub_nr_armed, 0U);
	ub_ring_switch_spare(&f->ring);
	KUNIT_EXPECT_EQ(test, f->job.req.slot[31], 0U);
	KUNIT_EXPECT_EQ(test, f->job.target[31].addr, f->region.start);
	KUNIT_EXPECT_EQ(test, f->sq.cmd[0].slot[31], 32U);
}

static void ub_ring_test_swap_zero(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring_job *j = &f->job;
	struct up_ring_event *e = &f->ring.cq->event[0];

	ub_swap_spare_claim(test);
	j->result.isolated = j->result.pageout = BIT(31);
	j->cap.entry[31].val = 123;
	j->target[31].removed = true;
	f->scope.generation++;
	ub_ring_complete(&f->ring, 0);
	KUNIT_EXPECT_EQ(test, e->spare_slot, UP_RING_ANON_SPARE);
	KUNIT_EXPECT_EQ(test, e->done.pageout, BIT(31));
	KUNIT_EXPECT_EQ(test, e->done.reclaimed, 0U);
	KUNIT_EXPECT_EQ(test, f->ring.drain.pending, BIT(31));
	KUNIT_EXPECT_EQ(test, f->ring.drain.slot[31], 0U);
	KUNIT_EXPECT_EQ(test, f->ring.drain.entry[31].val, 123UL);
	KUNIT_EXPECT_EQ(test, f->scope.watch.count, 1U);
	KUNIT_EXPECT_EQ(test, f->scope.watch.slot[0], 0U);
}

static void ub_ring_test_swap_stale(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_event *e = &f->ring.cq->event[0];

	ub_swap_spare_claim(test);
	f->job.result.recent = BIT(31);
	ub_ring_complete(&f->ring, -ESTALE);
	KUNIT_EXPECT_EQ(test, e->done.status, -ESTALE);
	KUNIT_EXPECT_EQ(test, e->spare_slot, 0U);
	KUNIT_EXPECT_EQ(test, e->done.recent, 0U);
	KUNIT_EXPECT_EQ(test, f->ring.drain.pending, 0U);
}

static void ub_pair_setup(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_mglru_apply *req = &f->sq.cmd[1];

	ub_swap_spare_setup(test);
	f->scope.seq = 42;
	req->seq = 42;
	req->count = UP_MGLRU_BATCH;
	for (unsigned int i = 0; i < req->count; i++)
		req->slot[i] = UP_MGLRU_PAGES + i;
	bitmap_set(f->scope.eligible, UP_MGLRU_PAGES, UP_MGLRU_BATCH);
	f->sq.tail = 2;
}

static int ub_pair_arm_file(struct ub_ring_fixture *f, u32 free, u32 spare, u32 file_spare)
{
	int rc;

	mutex_lock(&f->region.lock);
	rc = ub_ring_arm(&f->file, free, f->sq.tail - f->ring.cq->sq_head,
			 UP_RING_ARM_SWAP_FILE, spare, file_spare);
	mutex_unlock(&f->region.lock);
	return rc;
}

static int ub_pair_arm(struct ub_ring_fixture *f, u32 free, u32 spare)
{
	return ub_pair_arm_file(f, free, spare, 0);
}

static void ub_ring_test_pair_invalid(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_mglru_apply *req = &f->sq.cmd[1];

	ub_pair_setup(test);
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_ARM_SWAP_FILE, 0), -EFAULT);
	f->sq.tail = 1;
	KUNIT_EXPECT_EQ(test, ub_pair_arm(f, 2, 0), -EINVAL);
	f->sq.tail = 3;
	KUNIT_EXPECT_EQ(test, ub_pair_arm(f, 2, 0), -EINVAL);
	f->sq.tail = 2;
	req->seq++;
	KUNIT_EXPECT_EQ(test, ub_pair_arm(f, 2, 0), -ESTALE);
	req->seq--;
	req->slot[0] = 0;
	KUNIT_EXPECT_EQ(test, ub_pair_arm(f, 2, 0), -EINVAL);
	req->slot[0] = req->slot[1];
	KUNIT_EXPECT_EQ(test, ub_pair_arm(f, 2, 0), -EINVAL);
	req->slot[0] = UP_MGLRU_PAGES;
	f->ring.last->state[1][0] = UP_MGLRU_YOUNG;
	KUNIT_EXPECT_EQ(test, ub_pair_arm(f, 2, 0), -EINVAL);
	f->ring.last->state[1][0] = 0;
	f->ring.last->state[0][1] = UP_MGLRU_YOUNG;
	KUNIT_EXPECT_EQ(test, ub_pair_arm(f, 2, U32_MAX), -EINVAL);
	f->ring.last->state[0][1] = 0;
	KUNIT_EXPECT_EQ(test, ub_pair_arm(f, 2, 32), -EINVAL);
	KUNIT_EXPECT_EQ(test, f->scope.ready, 42ULL);
	KUNIT_EXPECT_EQ(test, ub_pair_arm(f, 1, 0), -ENOSPC);
	KUNIT_EXPECT_EQ(test, f->ring.cq->flags, UP_RING_OVERFLOW);
	KUNIT_EXPECT_EQ(test, f->ring.cq->sq_head, 0U);
	KUNIT_EXPECT_EQ(test, ub_nr_armed, 0U);
}

static void ub_ring_test_pair_wrap(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_cq *cq = f->ring.cq;

	ub_pair_setup(test);
	f->sq.cmd[UP_RING_SQ_SIZE - 1] = f->sq.cmd[0];
	f->sq.cmd[0] = f->sq.cmd[1];
	f->sq.cmd[0].count = 1;
	memset(&f->sq.cmd[0].slot[1], 0, (UP_MGLRU_BATCH - 1) * sizeof(u16));
	f->sq.tail = 1;
	f->sq.cq_head = cq->sq_head = cq->tail = U32_MAX;
	KUNIT_ASSERT_EQ(test, ub_pair_arm(f, 2, U32_MAX), 0);
	KUNIT_EXPECT_EQ(test, cq->sq_head, 1U);
	KUNIT_EXPECT_FALSE(test, ub_ring_spare_tail(&f->job));
	memset(f->sq.cmd, 0xff, sizeof(f->sq.cmd));
	KUNIT_ASSERT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_CANCEL, 0), 0);
	KUNIT_ASSERT_EQ(test, cq->tail, 1U);
	for (unsigned int i = 0; i < 2; i++) {
		struct up_ring_event *e = &cq->event[(U32_MAX + i) & (UP_RING_CQ_SIZE - 1)];

		KUNIT_EXPECT_EQ(test, e->seq, 42ULL);
		KUNIT_EXPECT_EQ(test, e->slot, i);
		KUNIT_EXPECT_EQ(test, e->state, 2U);
		KUNIT_EXPECT_EQ(test, e->done.status, -ECANCELED);
		KUNIT_EXPECT_EQ(test, e->done.count, i ? 1U : 32U);
		KUNIT_EXPECT_EQ(test, e->done.isolated | e->done.reclaimed, 0U);
	}
}

static void ub_pair_claim(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring_job *j = &f->job;

	ub_pair_setup(test);
	KUNIT_ASSERT_EQ(test, ub_pair_arm(f, 2, 0), 0);
	memset(f->sq.cmd, 0xff, sizeof(f->sq.cmd));
	spin_lock(&ub_job_lock);
	ub_ring_claim(&f->ring, j->run.registry);
	spin_unlock(&ub_job_lock);
	KUNIT_ASSERT_EQ(test, ub_nr_armed, 0U);
	KUNIT_EXPECT_EQ(test, ub_ring_cancel(&f->ring), -EBUSY);
	ub_ring_switch_spare(&f->ring);
	/* One immediate free and a deferred write to slot zero. */
	j->result.isolated = BIT(0) | BIT(31);
	j->result.reclaimed = BIT(0);
	j->result.pageout = BIT(31);
	j->cap.entry[31].val = 777;
	j->target[0].removed = true;
	j->target[31].removed = true;
	f->scope.generation += 2;
}

static void ub_ring_test_pair_prefix(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring_job *j = &f->job;
	struct up_ring_event *e = f->ring.cq->event;
	struct up_mglru_apply drain = { .seq = 42, .count = 1 };
	u8 index[UP_MGLRU_BATCH] = {};

	ub_pair_claim(test);
	KUNIT_ASSERT_EQ(test, ub_ring_to_file(&f->ring, 5), 0);
	KUNIT_EXPECT_EQ(test, f->ring.cq->tail, 0U);
	KUNIT_EXPECT_EQ(test, ub_ring_phase(&f->ring), UB_JOB_RUNNING);
	KUNIT_EXPECT_EQ(test, f->ring.armed_generation, f->scope.generation);
	KUNIT_EXPECT_FALSE(test, j->anon || j->cap.userspace_drain || ub_ring_spare_tail(j));
	KUNIT_EXPECT_EQ(test, j->req.count, 4U);
	KUNIT_EXPECT_EQ(test, j->req.slot[3], UP_MGLRU_PAGES + 3U);
	KUNIT_EXPECT_EQ(test, j->target[3].addr, f->region.file_start + 3 * PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, j->result.reclaimed | j->result.pageout, 0U);
	j->result.isolated = j->result.reclaimed = 15;
	ub_ring_complete(&f->ring, 0);
	KUNIT_ASSERT_EQ(test, f->ring.cq->tail, 2U);
	KUNIT_EXPECT_EQ(test, e[0].spare_slot, UP_RING_ANON_SPARE);
	KUNIT_EXPECT_EQ(test, e[0].done.reclaimed, BIT(0));
	KUNIT_EXPECT_EQ(test, e[0].done.pageout, BIT(31));
	KUNIT_EXPECT_EQ(test, e[1].done.count, 4U);
	KUNIT_EXPECT_EQ(test, e[1].done.reclaimed, 15U);
	KUNIT_EXPECT_EQ(test, e[1].spare_slot, 0U);
	KUNIT_ASSERT_EQ(test, ub_drain_validate(&f->ring, &drain, index), 0);
	KUNIT_EXPECT_EQ(test, index[0], 31U);
	KUNIT_EXPECT_EQ(test, f->ring.drain.entry[31].val, 777UL);
}

static void ub_ring_test_pair_satisfied(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_event *e = &f->ring.cq->event[1];

	ub_pair_claim(test);
	KUNIT_ASSERT_EQ(test, ub_ring_to_file(&f->ring, 1), 0);
	KUNIT_EXPECT_EQ(test, f->job.req.count, 0U);
	ub_ring_complete(&f->ring, 0);
	KUNIT_EXPECT_EQ(test, e->done.count, 0U);
	KUNIT_EXPECT_EQ(test, e->done.status, 0);
	KUNIT_EXPECT_EQ(test, f->ring.drain.pending, BIT(31));
}

static void ub_ring_test_pair_stale(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_event *e = f->ring.cq->event;

	ub_pair_claim(test);
	f->scope.generation++;
	KUNIT_ASSERT_EQ(test, ub_ring_to_file(&f->ring, 32), -ESTALE);
	ub_ring_complete(&f->ring, -ESTALE);
	KUNIT_EXPECT_EQ(test, f->ring.drain.pending, 0U);
	KUNIT_EXPECT_EQ(test, e[0].done.status, 0);
	KUNIT_EXPECT_EQ(test, e[0].done.reclaimed, 1U);
	KUNIT_EXPECT_EQ(test, e[1].done.status, -ESTALE);
	KUNIT_EXPECT_EQ(test, e[1].done.count, 32U);
	KUNIT_EXPECT_EQ(test, e[1].done.reclaimed, 0U);
}

static void ub_ring_test_pair_cap(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;

	ub_pair_claim(test);
	KUNIT_ASSERT_EQ(test, ub_ring_to_file(&f->ring, ULONG_MAX), 0);
	KUNIT_EXPECT_EQ(test, f->job.req.count, 31U);
	ub_ring_complete(&f->ring, -EAGAIN);
	KUNIT_EXPECT_EQ(test, f->ring.cq->event[1].done.status, -EAGAIN);
	KUNIT_EXPECT_EQ(test, f->ring.cq->event[1].done.count, 32U);
	KUNIT_EXPECT_EQ(test, f->ring.drain.pending, BIT(31));
}

static void ub_ring_test_pair_file_bounds(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	unsigned int slot = UP_MGLRU_PAGES + UP_MGLRU_BATCH;

	ub_pair_setup(test);
	KUNIT_EXPECT_EQ(test, ub_pair_arm_file(f, 2, 0, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, ub_pair_arm_file(f, 2, 0, slot - 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, ub_pair_arm_file(f, 2, 0, U32_MAX), -EINVAL);
	KUNIT_EXPECT_EQ(test, ub_pair_arm_file(f, 2, 0, slot), -EINVAL);
	__set_bit(slot, f->scope.eligible);
	f->ring.last->state[1][UP_MGLRU_BATCH] = UP_MGLRU_YOUNG;
	KUNIT_EXPECT_EQ(test, ub_pair_arm_file(f, 2, 0, slot), -EINVAL);
	f->ring.last->state[1][UP_MGLRU_BATCH] = 0;
	f->sq.cmd[1].count--;
	f->sq.cmd[1].slot[31] = 0;
	KUNIT_EXPECT_EQ(test, ub_pair_arm_file(f, 2, 0, slot), -EINVAL);
	KUNIT_EXPECT_EQ(test, f->ring.cq->sq_head, 0U);
	KUNIT_EXPECT_EQ(test, ub_ring_phase(&f->ring), UB_JOB_IDLE);
}

static void ub_pair_spares(struct kunit *test, unsigned int need)
{
	struct ub_ring_fixture *f = test->priv;
	struct ub_ring_job *j = &f->job;
	struct up_ring_event *e = f->ring.cq->event;
	unsigned int slot = UP_MGLRU_PAGES + UP_MGLRU_BATCH;

	ub_pair_setup(test);
	__set_bit(slot, f->scope.eligible);
	KUNIT_ASSERT_EQ(test, ub_pair_arm_file(f, 2, 0, slot), 0);
	spin_lock(&ub_job_lock);
	ub_ring_claim(&f->ring, j->run.registry);
	spin_unlock(&ub_job_lock);
	ub_ring_switch_spare(&f->ring);
	j->result.isolated = j->result.pageout = BIT(31);
	j->target[31].removed = true;
	j->cap.entry[31].val = 77;
	f->scope.generation++;
	KUNIT_ASSERT_EQ(test, ub_ring_to_file(&f->ring, need), 0);
	KUNIT_EXPECT_EQ(test, j->req.count, need);
	KUNIT_EXPECT_EQ(test, ub_ring_spare_tail(j), need == 32);
	if (need == 32) {
		ub_ring_switch_spare(&f->ring);
		KUNIT_EXPECT_EQ(test, j->req.slot[31], slot);
		KUNIT_EXPECT_EQ(test, j->target[31].addr, f->region.file_start + 32 * PAGE_SIZE);
		KUNIT_EXPECT_EQ(test, j->run.cmd[0].slot[31], slot - 1);
	}
	j->result.isolated = j->result.reclaimed = BIT(need - 1);
	ub_ring_complete(&f->ring, 0);
	KUNIT_EXPECT_EQ(test, e[0].spare_slot, UP_RING_ANON_SPARE);
	KUNIT_EXPECT_EQ(test, e[1].spare_slot, need == 32 ? slot : 0U);
	KUNIT_EXPECT_EQ(test, e[1].done.reclaimed, BIT(need - 1));
	KUNIT_EXPECT_EQ(test, f->ring.drain.pending, BIT(31));
	KUNIT_EXPECT_EQ(test, f->ring.drain.slot[31], 0U);
}

static void ub_ring_test_pair_two_spares(struct kunit *test)
{
	ub_pair_spares(test, 32);
}

static void ub_ring_test_pair_short_spare(struct kunit *test)
{
	ub_pair_spares(test, 31);
}

static void ub_ring_test_pair_ack(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_cq *cq = f->ring.cq;

	ub_pair_claim(test);
	KUNIT_ASSERT_EQ(test, ub_ring_to_file(&f->ring, 32), 0);
	ub_ring_complete(&f->ring, 0);
	f->sq.cmd[2] = (struct up_mglru_apply){ .seq = 42, .count = 1 };
	f->sq.tail = 3;
	for (unsigned int n = 0; n < 2; n++) {
		f->sq.cq_head = n;
		KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_DRAIN, 0), -EBUSY);
		KUNIT_EXPECT_EQ(test, cq->sq_head, 2U);
		KUNIT_EXPECT_EQ(test, f->ring.drain.pending, BIT(31));
	}
	f->sq.cq_head = 2;
	KUNIT_EXPECT_EQ(test, ub_ring_ioctl(&f->file, UP_RING_DRAIN, 0), 0);
	KUNIT_EXPECT_EQ(test, cq->sq_head, 3U);
	/* The mock mm has no users. DRAIN was consumed but could not walk. */
	KUNIT_EXPECT_EQ(test, cq->event[2].done.status, -ESTALE);
	KUNIT_EXPECT_EQ(test, f->ring.drain.pending, 0U);
}

static void ub_ring_test_spare_race(struct kunit *test)
{
	struct ub_ring_fixture *f = test->priv;
	struct up_ring_run_spare q = {};

	ub_full_test_arm(test);
	ub_spare_view(test, &q);
	ub_run_test_claim(test);
	KUNIT_EXPECT_EQ(test, ub_spare_submit(f, &q), -EBUSY);
	ub_ring_complete(&f->ring, 0);
	KUNIT_EXPECT_EQ(test, ub_spare_submit(f, &q), -ESTALE);
	ub_spare_view(test, &q);
	KUNIT_ASSERT_EQ(test, ub_spare_submit(f, &q), 0);
	ub_run_test_claim(test);
	ub_ring_complete(&f->ring, 0);
	ub_spare_view(test, &q);
	q.run.cmd[3].seq++;
	KUNIT_EXPECT_EQ(test, ub_suffix_submit(f, &q.run), -ESTALE);
	KUNIT_EXPECT_EQ(test, f->job.run.spare, q.slot);
	q.run.cmd[3].seq--;
	KUNIT_ASSERT_EQ(test, ub_suffix_submit(f, &q.run), 0);
	KUNIT_EXPECT_EQ(test, f->job.run.spare, 0U);
	ub_run_test_claim(test);
	ub_ring_complete(&f->ring, 0);
	ub_spare_view(test, &q);
	f->job.expires = jiffies;
	KUNIT_EXPECT_EQ(test, ub_spare_submit(f, &q), -ETIMEDOUT);
	flush_delayed_work(&f->ring.timeout);
	KUNIT_EXPECT_EQ(test, f->ring.cq->event[1].done.status, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, f->ring.cq->event[1].spare_slot, 0U);
}

static struct kunit_case ub_ring_test_cases[] = {
	KUNIT_CASE(ub_ring_test_spare_invalid),
	KUNIT_CASE(ub_ring_test_spare_switch),
	KUNIT_CASE(ub_ring_test_spare_stale),
	KUNIT_CASE(ub_ring_test_swap_bounds),
	KUNIT_CASE(ub_ring_test_swap_inventory),
	KUNIT_CASE(ub_ring_test_swap_zero),
	KUNIT_CASE(ub_ring_test_swap_stale),
	KUNIT_CASE(ub_ring_test_pair_invalid),
	KUNIT_CASE(ub_ring_test_pair_wrap),
	KUNIT_CASE(ub_ring_test_pair_prefix),
	KUNIT_CASE(ub_ring_test_pair_satisfied),
	KUNIT_CASE(ub_ring_test_pair_stale),
	KUNIT_CASE(ub_ring_test_pair_cap),
	KUNIT_CASE(ub_ring_test_pair_file_bounds),
	KUNIT_CASE(ub_ring_test_pair_two_spares),
	KUNIT_CASE(ub_ring_test_pair_short_spare),
	KUNIT_CASE(ub_ring_test_pair_ack),
	KUNIT_CASE(ub_ring_test_spare_race),
	KUNIT_CASE(ub_ring_test_cool_set),
	KUNIT_CASE(ub_ring_test_cool_cursor),
	KUNIT_CASE(ub_ring_test_cool_trim),
	KUNIT_CASE(ub_ring_test_trim_abort),
	KUNIT_CASE(ub_ring_test_trim_last),
	KUNIT_CASE(ub_ring_test_trim_late),
	KUNIT_CASE(ub_ring_test_suffix_fifo),
	KUNIT_CASE(ub_ring_test_suffix_invalid),
	KUNIT_CASE(ub_ring_test_suffix_cursor),
	KUNIT_CASE(ub_ring_test_suffix_expiry),
	KUNIT_CASE(ub_ring_test_replace_run),
	KUNIT_CASE(ub_ring_test_replace),
	KUNIT_CASE(ub_ring_test_replace_invalid),
	KUNIT_CASE(ub_ring_test_replace_late),
	KUNIT_CASE(ub_ring_test_replace_expired),
	KUNIT_CASE(ub_ring_test_rejoin_needed),
	KUNIT_CASE(ub_ring_test_rejoin_match),
	KUNIT_CASE(ub_ring_test_rejoin_split),
	KUNIT_CASE(ub_ring_test_packed),
	KUNIT_CASE(ub_ring_test_anon),
	KUNIT_CASE(ub_ring_test_holes),
	KUNIT_CASE(ub_ring_test_match),
	KUNIT_CASE(ub_ring_test_bg_swap_budget),
	KUNIT_CASE(ub_ring_test_first_round),
	KUNIT_CASE(ub_ring_test_validate),
	KUNIT_CASE(ub_ring_test_indices),
	KUNIT_CASE(ub_ring_test_wrap),
	KUNIT_CASE(ub_ring_test_expiry),
	KUNIT_CASE(ub_ring_test_cancel),
	KUNIT_CASE(ub_run_test_invalid),
	KUNIT_CASE(ub_run_test_fifo),
	KUNIT_CASE(ub_run_test_expiry),
	KUNIT_CASE(ub_run_test_cancel),
	KUNIT_CASE(ub_run_test_stale),
	KUNIT_CASE(ub_run_test_failed_claim),
	KUNIT_CASE(ub_ring_test_before_sample),
	KUNIT_CASE(ub_ring_test_poll_busy),
	KUNIT_CASE(ub_ring_test_priority),
	KUNIT_CASE(ub_ring_test_revoke_running),
	KUNIT_CASE(ub_ring_test_running),
	KUNIT_CASE(ub_ring_test_classes),
	KUNIT_CASE(ub_ring_test_arm_bg),
	KUNIT_CASE(ub_ring_test_arm_bg_swap),
	KUNIT_CASE(ub_ring_test_arm_swap),
	KUNIT_CASE(ub_ring_test_pageout),
	KUNIT_CASE(ub_ring_test_drain_receipt),
	KUNIT_CASE(ub_ring_test_drain_bg_receipt),
	KUNIT_CASE(ub_ring_test_drain_suppressed),
	KUNIT_CASE(ub_ring_test_drain_invalid),
	KUNIT_CASE(ub_ring_test_drain_stale),
	KUNIT_CASE(ub_ring_test_drain_clear),
	KUNIT_CASE(ub_ring_test_drain_protection),
	KUNIT_CASE(ub_ring_test_drain_once),
	KUNIT_CASE(ub_ring_test_drain_overflow),
	{}
};

static struct kunit_suite ub_ring_test_suite = {
	.name = "upager-ring",
	.init = ub_ring_test_init,
	.test_cases = ub_ring_test_cases,
};

kunit_test_init_section_suite(ub_ring_test_suite);

#ifdef CONFIG_SWAP
#include "upager_swap_test.inc"
#endif
