// SPDX-License-Identifier: GPL-2.0
/* Offline tests for upager_ring.c against a faithful kernel ring model.
 * Uses real pipe fds + select(), no kernel module, no guest, no PA printed.
 */
#define _POSIX_C_SOURCE 200809L
#include "upager_ring.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>

static int checks, failures;

#define CHECK(c) do { \
	checks++; \
	if (!(c)) { \
		failures++; \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
	} \
} while (0)

/* Faithful model of mm/upager_ring.inc + mm/upager_mglru.inc. */
struct fake_kernel {
	struct up_ring_cq *cq;
	struct up_ring_sq *sq;
	int pfd[2];		/* pfd[0] = poll_fd for select(), pfd[1] = kernel notify */
	bool revoked;
	uint64_t seq, ready, generation, ring_gen;
	uint32_t nid, pages[2];
	uint16_t live_state[2][UP_MGLRU_PAGES];
	uint64_t live_pa[UPR_SLOTS];
	uint16_t last_state[2][UP_MGLRU_PAGES];
	uint64_t last_pa[UPR_SLOTS];
	bool has_last;
	uint32_t next_isolated, next_pageout, next_reclaimed, next_recent;
	int force_apply_rc;
	/* ARM / CANCEL job model */
	int job_phase;		/* 0 = IDLE, 1 = ARMED, 2 = RUNNING */
	struct up_mglru_apply armed_req;
	int force_arm_rc;
};

static void fk_wake(struct fake_kernel *k)
{
	char b = 1;

	if (k->pfd[1] >= 0)
		(void)!write(k->pfd[1], &b, 1);
}

static void fk_drain_pipe(struct fake_kernel *k)
{
	char buf[64];

	while (read(k->pfd[0], buf, sizeof(buf)) > 0)
		;
}

static struct up_ring_event *fk_ev(struct fake_kernel *k, uint32_t pos, uint64_t seq, uint16_t op)
{
	struct up_ring_event *e = &k->cq->event[pos & (UP_RING_CQ_SIZE - 1U)];

	memset(e, 0, sizeof(*e));
	e->seq = seq;
	e->op = op;
	return e;
}

static int fk_overflow(struct fake_kernel *k)
{
	k->ready = 0;
	k->cq->overflows++;
	__atomic_store_n(&k->cq->flags, UP_RING_OVERFLOW, __ATOMIC_RELEASE);
	fk_wake(k);
	return -ENOSPC;
}

static int fk_do_refresh(struct fake_kernel *k, uint32_t free_slots, bool full)
{
	uint32_t tail = k->cq->tail, start = tail, t, i;
	struct up_ring_event *e;

	full |= !k->has_last;
	k->seq++;
	if (free_slots < 2U)
		return fk_overflow(k);
	e = fk_ev(k, tail++, k->seq, UP_RING_BEGIN);
	e->begin.full = full ? 1U : 0U;
	e->begin.pages[0] = k->pages[0];
	e->begin.pages[1] = k->pages[1];

	for (t = 0; t < 2U; t++) {
		for (i = 0; i < k->pages[t]; i++) {
			uint16_t slot = (uint16_t)(t * UP_MGLRU_PAGES + i);
			uint16_t old = full ? 0 : k->last_state[t][i];
			uint16_t st = k->live_state[t][i];
			uint64_t pa = (st & UP_MGLRU_ELIGIBLE) ? k->live_pa[slot] : 0;
			uint64_t old_pa = full ? 0 : k->last_pa[slot];

			if (old == st && (full || pa == old_pa))
				continue;
			if (tail - start >= free_slots - 1U)
				return fk_overflow(k);
			e = fk_ev(k, tail++, k->seq,
				  !st ? UP_RING_DEL : (old ? UP_RING_MOD : UP_RING_ADD));
			e->slot = slot;
			e->state = st;
			e->page.phys_addr = pa;
		}
	}
	e = fk_ev(k, tail++, k->seq, UP_RING_END);
	e->end.changes = tail - start - 2U;

	memcpy(k->last_state, k->live_state, sizeof(k->last_state));
	for (i = 0; i < UPR_SLOTS; i++) {
		uint16_t st = k->live_state[i / UP_MGLRU_PAGES][i % UP_MGLRU_PAGES];

		k->last_pa[i] = (st & UP_MGLRU_ELIGIBLE) ? k->live_pa[i] : 0;
	}
	k->has_last = true;
	k->ready = k->seq;
	k->ring_gen = k->generation;
	__atomic_store_n(&k->cq->flags, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&k->cq->tail, tail, __ATOMIC_RELEASE);
	fk_wake(k);
	return 0;
}

static int fk_refresh_op(void *priv)
{
	struct fake_kernel *k = priv;
	uint32_t cq_head = __atomic_load_n(&k->sq->cq_head, __ATOMIC_ACQUIRE);
	uint32_t sq_tail = __atomic_load_n(&k->sq->tail, __ATOMIC_ACQUIRE);
	uint32_t used = k->cq->tail - cq_head;
	uint32_t posted = sq_tail - k->cq->sq_head;

	if (k->revoked)
		return -ESTALE;
	if (used > UP_RING_CQ_SIZE || posted > UP_RING_SQ_SIZE)
		return -EINVAL;
	if (k->cq->flags & UP_RING_OVERFLOW)
		return -ENOSPC;
	return fk_do_refresh(k, UP_RING_CQ_SIZE - used, false);
}

static int fk_resync_op(void *priv)
{
	struct fake_kernel *k = priv;
	uint32_t cq_head = __atomic_load_n(&k->sq->cq_head, __ATOMIC_ACQUIRE);
	uint32_t sq_tail = __atomic_load_n(&k->sq->tail, __ATOMIC_ACQUIRE);
	uint32_t used = k->cq->tail - cq_head;
	uint32_t posted = sq_tail - k->cq->sq_head;

	if (k->revoked)
		return -ESTALE;
	if (used > UP_RING_CQ_SIZE || posted > UP_RING_SQ_SIZE)
		return -EINVAL;
	if (used)
		return -EBUSY;
	k->ready = 0;
	__atomic_store_n(&k->cq->sq_head, sq_tail, __ATOMIC_RELEASE);
	return fk_do_refresh(k, UP_RING_CQ_SIZE, true);
}

static int fk_enter_op(void *priv)
{
	struct fake_kernel *k = priv;
	uint32_t cq_head = __atomic_load_n(&k->sq->cq_head, __ATOMIC_ACQUIRE);
	uint32_t sq_tail = __atomic_load_n(&k->sq->tail, __ATOMIC_ACQUIRE);
	uint32_t used = k->cq->tail - cq_head;
	uint32_t posted = sq_tail - k->cq->sq_head;
	uint32_t free_slots, head = k->cq->sq_head, tail = k->cq->tail, i;
	struct up_mglru_apply req;
	struct up_ring_event *e;
	int rc = 0;

	if (k->revoked)
		return -ESTALE;
	if (used > UP_RING_CQ_SIZE || posted > UP_RING_SQ_SIZE)
		return -EINVAL;
	if (k->cq->flags & UP_RING_OVERFLOW)
		return -ENOSPC;
	if (!posted)
		return -EAGAIN;
	free_slots = UP_RING_CQ_SIZE - used;
	if (!free_slots)
		return fk_overflow(k);

	req = k->sq->cmd[head & (UP_RING_SQ_SIZE - 1U)];
	if (k->ring_gen != k->generation || !k->ready || req.seq != k->ready) {
		rc = -ESTALE;
	} else if (k->force_apply_rc) {
		rc = k->force_apply_rc;
	} else {
		for (i = 0; i < req.count; i++) {
			uint16_t s = req.slot[i];
			uint16_t st = k->live_state[s / UP_MGLRU_PAGES][s % UP_MGLRU_PAGES];

			if (!(st & UP_MGLRU_ELIGIBLE) || k->live_pa[s] != k->last_pa[s]) {
				rc = -ESTALE;
				break;
			}
		}
	}
	if (!rc)
		k->ready = 0;

	e = fk_ev(k, tail, req.seq, UP_RING_DONE);
	e->done.status = rc;
	e->done.count = req.count;
	if (!rc) {
		uint32_t valid = req.count == 32U ? ~0U : ((1U << req.count) - 1U);

		e->done.isolated = k->next_isolated & valid;
		e->done.pageout = k->next_pageout & e->done.isolated;
		e->done.reclaimed = k->next_reclaimed & e->done.isolated;
		e->done.recent = k->next_recent & valid;
	}
	__atomic_store_n(&k->cq->sq_head, head + 1U, __ATOMIC_RELEASE);
	__atomic_store_n(&k->cq->tail, tail + 1U, __ATOMIC_RELEASE);
	fk_wake(k);
	return 0;
}

static int fk_poll_op(void *priv, int *revents_out)
{
	struct fake_kernel *k = priv;
	uint32_t used = k->cq->tail - __atomic_load_n(&k->sq->cq_head, __ATOMIC_ACQUIRE);
	uint32_t posted = __atomic_load_n(&k->sq->tail, __ATOMIC_ACQUIRE) - k->cq->sq_head;
	int mask = 0;

	fk_drain_pipe(k);
	if (k->revoked) {
		*revents_out = (used ? POLLIN : 0) | POLLHUP | POLLERR;
		return 0;
	}
	if (used > UP_RING_CQ_SIZE || posted > UP_RING_SQ_SIZE) {
		*revents_out = POLLERR;
		return 0;
	}
	if (used || k->generation != k->ring_gen)
		mask |= POLLIN;
	if (k->cq->flags & UP_RING_OVERFLOW) {
		*revents_out = mask | POLLERR;
		return 0;
	}
	if (posted < UP_RING_SQ_SIZE)
		mask |= POLLOUT;
	*revents_out = mask;
	return 0;
}

static void fk_init(struct fake_kernel *k)
{
	memset(k, 0, sizeof(*k));
	k->cq = calloc(1, sizeof(*k->cq));
	k->sq = calloc(1, sizeof(*k->sq));
	CHECK(k->cq && k->sq);
	CHECK(pipe(k->pfd) == 0);
	CHECK(fcntl(k->pfd[0], F_SETFL, O_NONBLOCK) == 0);
	CHECK(fcntl(k->pfd[1], F_SETFL, O_NONBLOCK) == 0);
	k->cq->version = UP_RING_VERSION;
	k->cq->nid = 1;
	k->pages[0] = 32;
	k->pages[1] = 64;
	k->next_isolated = ~0U;
	k->next_reclaimed = ~0U;
}

static void fk_free(struct fake_kernel *k)
{
	if (k->pfd[0] >= 0)
		close(k->pfd[0]);
	if (k->pfd[1] >= 0)
		close(k->pfd[1]);
	free(k->cq);
	free(k->sq);
}

static int fk_arm_op(void *priv)
{
	struct fake_kernel *k = priv;
	uint32_t cq_head = __atomic_load_n(&k->sq->cq_head, __ATOMIC_ACQUIRE);
	uint32_t sq_tail = __atomic_load_n(&k->sq->tail, __ATOMIC_ACQUIRE);
	uint32_t used = k->cq->tail - cq_head;
	uint32_t posted = sq_tail - k->cq->sq_head;
	uint32_t head = k->cq->sq_head, i;
	struct up_mglru_apply req;

	if (k->revoked)
		return -ESTALE;
	if (k->job_phase != 0)
		return -EBUSY;
	if (used > UP_RING_CQ_SIZE || posted > UP_RING_SQ_SIZE)
		return -EINVAL;
	if (k->cq->flags & UP_RING_OVERFLOW)
		return -ENOSPC;
	if (!posted)
		return -EAGAIN;
	if (UP_RING_CQ_SIZE - used == 0)
		return fk_overflow(k);
	if (k->force_arm_rc)
		return k->force_arm_rc;

	req = k->sq->cmd[head & (UP_RING_SQ_SIZE - 1U)];
	if (k->ring_gen != k->generation || !k->ready || req.seq != k->ready)
		return -ESTALE;
	for (i = 0; i < req.count; i++) {
		if (req.slot[i] < UP_MGLRU_PAGES)
			return -EOPNOTSUPP;
	}
	k->armed_req = req;
	k->ready = 0;
	k->job_phase = 1;
	__atomic_store_n(&k->cq->sq_head, head + 1U, __ATOMIC_RELEASE);
	return 0;
}

static void fk_complete_job(struct fake_kernel *k, int status)
{
	uint32_t tail = k->cq->tail;
	struct up_ring_event *e = fk_ev(k, tail, k->armed_req.seq, UP_RING_DONE);
	uint32_t valid = k->armed_req.count == 32U ? ~0U : ((1U << k->armed_req.count) - 1U);

	e->done.status = status;
	e->done.count = k->armed_req.count;
	if (!status) {
		e->done.isolated = k->next_isolated & valid;
		e->done.pageout = k->next_pageout & e->done.isolated;
		e->done.reclaimed = k->next_reclaimed & e->done.isolated;
		e->done.recent = k->next_recent & valid & ~(e->done.reclaimed | e->done.pageout);
	}
	k->job_phase = 0;
	__atomic_store_n(&k->cq->tail, tail + 1U, __ATOMIC_RELEASE);
	fk_wake(k);
}

static int fk_cancel_op(void *priv)
{
	struct fake_kernel *k = priv;

	/* Real kernel allows UP_RING_CANCEL on an accepted ARM even after revoke;
	 * returns -EBUSY while actively running, or -ENOENT when idle. */
	if (k->job_phase == 2)
		return -EBUSY;
	if (k->job_phase == 0)
		return -ENOENT;
	fk_complete_job(k, -ECANCELED);
	return 0;
}

static struct up_ring_client *fk_client(struct fake_kernel *k)
{
	struct up_ring_ops ops = {
		.refresh = fk_refresh_op,
		.resync = fk_resync_op,
		.enter = fk_enter_op,
		.check_poll = fk_poll_op,
		.arm = fk_arm_op,
		.cancel = fk_cancel_op,
		.priv = k,
	};
	int err = -1;
	struct up_ring_client *r = up_ring_open_custom(k->pfd[0], k->cq, k->sq, &ops, &err);

	CHECK(r != NULL && err == 0);
	return r;
}

/* Synthetic page-aligned test token (never a real system physical address). */
static uint64_t synth_pa(uint32_t page_no)
{
	long psz = sysconf(_SC_PAGESIZE);
	uint64_t p = (uint64_t)(psz > 0 ? psz : 4096L);

	return (uint64_t)(0x10000U + page_no) * p;
}

static void test_initial_full_and_delta_epoch(void)
{
	struct fake_kernel k;
	struct up_ring_client *r;
	struct up_mglru_epoch *ep = calloc(1, sizeof(*ep));
	uint16_t slot = 0;
	uint32_t i;

	fk_init(&k);
	/* Populate anon & file: mix of eligible, present-ineligible, and empty. */
	for (i = 0; i < 20; i++) {
		k.live_state[0][i] = UP_MGLRU_PRESENT | ((i & 1U) ? UP_MGLRU_ELIGIBLE : 0);
		k.live_pa[i] = synth_pa(100 + i);
	}
	for (i = 0; i < 40; i++) {
		uint16_t s = (uint16_t)(UP_MGLRU_PAGES + i);

		k.live_state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_YOUNG |
				     ((i % 3U == 0) ? UP_MGLRU_ELIGIBLE : UP_MGLRU_WRITEBACK);
		k.live_pa[s] = synth_pa(500 + i);
	}
	r = fk_client(&k);
	CHECK(up_ring_get_epoch(r, ep) == -EAGAIN);

	/* First REFRESH -> full=1, ADD nonzero slots, END. */
	CHECK(up_ring_refresh(r, ep) == 0);
	CHECK(ep->seq == 1 && ep->nid == 1 && ep->pages[0] == 32 && ep->pages[1] == 64);
	CHECK(memcmp(ep->state, k.live_state, sizeof(ep->state)) == 0);
	CHECK(up_ring_get_stats(r)->full_syncs == 1 && up_ring_get_stats(r)->ev_add == 60);

	/* Only ELIGIBLE slots resolve via up_ring_lookup_pa (including in-page offset). */
	for (i = 0; i < 20; i++) {
		int rc = up_ring_lookup_pa(r, synth_pa(100 + i) + 123U, &slot);

		if (i & 1U)
			CHECK(rc == 0 && slot == i);
		else
			CHECK(rc == -ENOENT);
	}
	for (i = 0; i < 40; i++) {
		int rc = up_ring_lookup_pa(r, synth_pa(500 + i), &slot);

		if (i % 3U == 0)
			CHECK(rc == 0 && slot == UP_MGLRU_PAGES + i);
		else
			CHECK(rc == -ENOENT);
	}

	/* Delta REFRESH: ADD new slot, MOD eligibility & move PA from high slot 19
	 * to lower slot 2 in the same batch, DEL slot 1. */
	k.live_state[0][25] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
	k.live_pa[25] = synth_pa(999);
	k.live_state[0][2] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
	k.live_pa[2] = synth_pa(119);	/* previously owned by slot 19! */
	k.live_state[0][19] = 0;	/* DEL later in ascending slot scan */
	k.live_pa[19] = 0;
	k.live_state[0][3] = UP_MGLRU_PRESENT;	/* lost ELIGIBLE -> PA must vanish */
	k.live_state[0][1] = 0;

	CHECK(up_ring_refresh(r, ep) == 0);
	CHECK(ep->seq == 2 && memcmp(ep->state, k.live_state, sizeof(ep->state)) == 0);
	CHECK(up_ring_get_stats(r)->full_syncs == 1);
	CHECK(up_ring_get_stats(r)->ev_add == 61);
	CHECK(up_ring_get_stats(r)->ev_mod == 2);
	CHECK(up_ring_get_stats(r)->ev_del == 2);
	CHECK(up_ring_lookup_pa(r, synth_pa(119), &slot) == 0 && slot == 2);
	CHECK(up_ring_lookup_pa(r, synth_pa(103), &slot) == -ENOENT);
	CHECK(up_ring_lookup_pa(r, synth_pa(101), &slot) == -ENOENT);
	CHECK(up_ring_lookup_pa(r, synth_pa(999), &slot) == 0 && slot == 25);

	up_ring_close(r);
	fk_free(&k);
	free(ep);
}

static void test_select_wakeup_empty_cq_and_revoke(void)
{
	struct fake_kernel k;
	struct up_ring_client *r;
	struct up_mglru_epoch *ep = calloc(1, sizeof(*ep));
	fd_set rfds;
	struct timeval tv;
	bool updated = false;

	fk_init(&k);
	k.live_state[1][0] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
	k.live_pa[UP_MGLRU_PAGES] = synth_pa(1);
	r = fk_client(&k);

	/* Kernel publishes a batch proactively; select() sees ring_fd readable. */
	CHECK(fk_do_refresh(&k, UP_RING_CQ_SIZE, true) == 0);
	CHECK(up_ring_fd(r) >= 0 && up_ring_fd(r) < FD_SETSIZE);
	FD_ZERO(&rfds);
	FD_SET(up_ring_fd(r), &rfds);
	tv.tv_sec = 0;
	tv.tv_usec = 50000;
	CHECK(select(up_ring_fd(r) + 1, &rfds, NULL, NULL, &tv) == 1);
	CHECK(FD_ISSET(up_ring_fd(r), &rfds));
	CHECK(up_ring_on_readable(r, ep, &updated) == 0 && updated && ep->seq == 1);
	CHECK(up_ring_get_stats(r)->empty_wakeups == 0);

	/* Kernel state/generation changes without emitting CQ events -> readable
	 * wakeup must trigger REFRESH automatically. */
	k.generation++;
	k.live_state[1][1] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
	k.live_pa[UP_MGLRU_PAGES + 1] = synth_pa(2);
	fk_wake(&k);

	CHECK(up_ring_fd(r) >= 0 && up_ring_fd(r) < FD_SETSIZE);
	FD_ZERO(&rfds);
	FD_SET(up_ring_fd(r), &rfds);
	tv.tv_sec = 0;
	tv.tv_usec = 50000;
	CHECK(select(up_ring_fd(r) + 1, &rfds, NULL, NULL, &tv) == 1);
	updated = false;
	CHECK(up_ring_on_readable(r, ep, &updated) == 0 && updated && ep->seq == 2);
	CHECK(up_ring_get_stats(r)->empty_wakeups == 1);
	CHECK(ep->state[1][1] == (UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE));

	/* REVOKE -> poll returns POLLHUP|POLLERR -> client stops with -ESTALE. */
	k.revoked = true;
	close(k.pfd[1]);
	k.pfd[1] = -1;
	CHECK(up_ring_fd(r) >= 0 && up_ring_fd(r) < FD_SETSIZE);
	FD_ZERO(&rfds);
	FD_SET(up_ring_fd(r), &rfds);
	tv.tv_sec = 0;
	tv.tv_usec = 50000;
	CHECK(select(up_ring_fd(r) + 1, &rfds, NULL, NULL, &tv) == 1);
	CHECK(up_ring_on_readable(r, ep, &updated) == -ESTALE);
	CHECK(up_ring_get_stats(r)->revokes == 1);
	CHECK(up_ring_refresh(r, ep) == -ESTALE);

	up_ring_close(r);
	fk_free(&k);
	free(ep);
}

static void test_apply_enter_done_and_estale(void)
{
	struct fake_kernel k;
	struct up_ring_client *r;
	struct up_mglru_epoch *ep = calloc(1, sizeof(*ep));
	struct up_mglru_apply req;
	struct up_mglru_result res;
	int status = -999;

	fk_init(&k);
	k.live_state[1][4] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
	k.live_pa[UP_MGLRU_PAGES + 4] = synth_pa(40);
	k.live_state[1][5] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
	k.live_pa[UP_MGLRU_PAGES + 5] = synth_pa(41);
	k.next_isolated = 0x3U;
	k.next_pageout = 0x1U;
	k.next_reclaimed = 0x1U;
	k.next_recent = 0x2U;
	r = fk_client(&k);
	CHECK(up_ring_refresh(r, ep) == 0);

	/* Bad apply requests rejected before SQ submission. */
	memset(&req, 0, sizeof(req));
	CHECK(up_ring_apply(r, &req, &res, &status) == -EINVAL);
	req.seq = ep->seq;
	req.count = 1;
	req.slot[0] = UP_MGLRU_PAGES + 4;
	req.slot[1] = 7;	/* nonzero trailing slot */
	CHECK(up_ring_apply(r, &req, &res, &status) == -EINVAL);
	req.slot[1] = 0;
	req.count = 33;
	CHECK(up_ring_apply(r, &req, &res, &status) == -EINVAL);

	/* Valid apply of 2 slots -> consumes 1 SQ, DONE.status == 0. */
	memset(&req, 0, sizeof(req));
	req.seq = ep->seq;
	req.count = 2;
	req.slot[0] = UP_MGLRU_PAGES + 4;
	req.slot[1] = UP_MGLRU_PAGES + 5;
	CHECK(up_ring_apply(r, &req, &res, &status) == 0);
	CHECK(status == 0 && res.seq == ep->seq && res.count == 2);
	CHECK(res.isolated == 0x3U && res.pageout == 0x1U &&
	      res.reclaimed == 0x1U && res.recent == 0x2U);
	CHECK(k.cq->sq_head == 1U && k.sq->tail == 1U);

	/* Duplicate resend on consumed epoch -> DONE.status == -ESTALE, zero reclaimed. */
	status = 0;
	CHECK(up_ring_apply(r, &req, &res, &status) == 0);
	CHECK(status == -ESTALE && res.reclaimed == 0 && res.isolated == 0);

	/* Refresh new epoch, then invalidate mapping generation before ENTER -> -ESTALE. */
	CHECK(up_ring_refresh(r, ep) == 0);
	req.seq = ep->seq;
	k.generation++;
	status = 0;
	CHECK(up_ring_apply(r, &req, &res, &status) == 0);
	CHECK(status == -ESTALE && res.reclaimed == 0);
	CHECK(up_ring_get_stats(r)->done_ok == 1 && up_ring_get_stats(r)->done_err == 2);

	up_ring_close(r);
	fk_free(&k);
	free(ep);
}

static void test_overflow_discards_cq_sq_and_resyncs(void)
{
	struct fake_kernel k;
	struct up_ring_client *r;
	struct up_mglru_epoch *ep = calloc(1, sizeof(*ep));
	struct up_mglru_apply req;
	struct up_mglru_result res;
	uint16_t slot = 0;
	int status = 0, i;

	fk_init(&k);
	for (i = 0; i < 8; i++) {
		k.live_state[0][i] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
		k.live_pa[i] = synth_pa((uint32_t)(10 + i));
	}
	r = fk_client(&k);
	CHECK(up_ring_refresh(r, ep) == 0);

	/* Stage 3 unsent SQ commands and leave 5 unread dummy CQ slots, then set OVERFLOW. */
	memset(&req, 0, sizeof(req));
	req.seq = ep->seq;
	req.count = 1;
	req.slot[0] = 0;
	for (i = 0; i < 3; i++)
		CHECK(up_ring_sq_enqueue(r, &req) == 0);
	k.cq->tail += 5U;
	(void)fk_overflow(&k);

	/* Submissions must stop immediately on OVERFLOW. */
	CHECK(up_ring_sq_enqueue(r, &req) == -ENOSPC);

	/* Refresh sees OVERFLOW -> discards 5 CQ entries & 3 unsent SQ cmds via RESYNC
	 * and rebuilds full inventory. */
	k.live_state[0][9] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
	k.live_pa[9] = synth_pa(99);
	CHECK(up_ring_refresh(r, ep) == 0);
	CHECK((k.cq->flags & UP_RING_OVERFLOW) == 0);
	CHECK(k.cq->sq_head == k.sq->tail);
	CHECK(up_ring_get_stats(r)->resyncs == 1);
	CHECK(up_ring_get_stats(r)->sq_discarded == 3);
	CHECK(up_ring_get_stats(r)->cq_discarded == 5);
	CHECK(up_ring_lookup_pa(r, synth_pa(99), &slot) == 0 && slot == 9);

	/* Also test ENTER hitting -ENOSPC when CQ has 0 free slots: must stop,
	 * discard full CQ + the 1 unconsumed SQ entry, RESYNC, and return -ENOSPC. */
	k.cq->tail = k.sq->cq_head + UP_RING_CQ_SIZE;
	req.seq = ep->seq;
	CHECK(up_ring_apply(r, &req, &res, &status) == -ENOSPC);
	CHECK((k.cq->flags & UP_RING_OVERFLOW) == 0);
	CHECK(k.cq->sq_head == k.sq->tail);
	CHECK(up_ring_get_stats(r)->resyncs == 2);
	CHECK(up_ring_get_stats(r)->sq_discarded == 4);
	CHECK(up_ring_get_stats(r)->cq_discarded == 5 + UP_RING_CQ_SIZE);

	up_ring_close(r);
	fk_free(&k);
	free(ep);
}

static void test_wraparound_and_protocol_bounds(void)
{
	struct fake_kernel k;
	struct up_ring_client *r;
	struct up_mglru_epoch *ep = calloc(1, sizeof(*ep));
	struct up_mglru_apply req;
	struct up_mglru_result res;
	int status = -1, i;

	fk_init(&k);
	/* Start indices right below UINT32_MAX so REFRESH and APPLY wrap across 2^32. */
	k.cq->tail = 0xfffffff8U;
	k.sq->cq_head = 0xfffffff8U;
	k.cq->sq_head = 0xfffffffeU;
	k.sq->tail = 0xfffffffeU;
	for (i = 0; i < 16; i++) {
		k.live_state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
		k.live_pa[UP_MGLRU_PAGES + i] = synth_pa((uint32_t)(300 + i));
	}
	r = fk_client(&k);
	CHECK(up_ring_refresh(r, ep) == 0);
	CHECK(k.cq->tail < 0x100U);	/* wrapped past 2^32 */
	CHECK(k.sq->cq_head == k.cq->tail);

	for (i = 0; i < 4; i++) {
		CHECK(up_ring_refresh(r, ep) == 0);
		memset(&req, 0, sizeof(req));
		req.seq = ep->seq;
		req.count = 1;
		req.slot[0] = (uint16_t)(UP_MGLRU_PAGES + i);
		CHECK(up_ring_apply(r, &req, &res, &status) == 0 && status == 0);
	}
	CHECK(k.sq->tail < 0x10U && k.cq->sq_head == k.sq->tail);

	/* Corrupt kernel cq->tail beyond UP_RING_CQ_SIZE -> rejected by bounds check. */
	k.cq->tail = k.sq->cq_head + UP_RING_CQ_SIZE + 1U;
	CHECK(up_ring_refresh(r, ep) == -EPROTO);
	k.cq->tail = k.sq->cq_head;

	/* Malformed event: non-ELIGIBLE slot carrying a nonzero phys_addr -> -EPROTO
	 * without mutating the previously valid reconstructed epoch. */
	{
		uint64_t prev_seq = ep->seq;
		uint32_t t = k.cq->tail;
		struct up_ring_event *e;

		e = fk_ev(&k, t++, prev_seq + 1U, UP_RING_BEGIN);
		e->begin.pages[0] = 32;
		e->begin.pages[1] = 64;
		e = fk_ev(&k, t++, prev_seq + 1U, UP_RING_MOD);
		e->slot = UP_MGLRU_PAGES;
		e->state = UP_MGLRU_PRESENT;	/* NOT eligible */
		e->page.phys_addr = synth_pa(777);
		e = fk_ev(&k, t++, prev_seq + 1U, UP_RING_END);
		e->end.changes = 1;
		k.cq->tail = t;

		CHECK(up_ring_on_readable(r, ep, NULL) == -EPROTO);
		CHECK(up_ring_get_epoch(r, ep) == 0 && ep->seq == prev_seq);
	}

	up_ring_close(r);
	fk_free(&k);
	free(ep);
}

static void test_timer_loop_and_pa_stress(void)
{
	struct fake_kernel k;
	struct up_ring_client *r;
	struct up_mglru_epoch *ep = calloc(1, sizeof(*ep));
	uint64_t x = 987654321ULL;
	int err = 0, devnull, round;

	/* Negative open paths on invalid / non-region fds. */
	CHECK(up_ring_open(-1, &err) == NULL && err == -EINVAL);
	devnull = open("/dev/null", O_RDONLY);
	if (devnull >= 0) {
		CHECK(up_ring_open(devnull, &err) == NULL && err < 0);
		close(devnull);
	}

	fk_init(&k);
	k.pages[0] = 64;
	k.pages[1] = 64;
	r = fk_client(&k);

	/* Bounded timer-driven select() timeout loop + random PA/eligibility churn. */
	for (round = 0; round < 50; round++) {
		fd_set rfds;
		struct timeval tv = { .tv_sec = 0, .tv_usec = 500 };
		uint32_t j, s;
		int n;

		for (j = 0; j < 20; j++) {
			uint32_t kind, idx;
			uint16_t st;

			x = x * 6364136223846793005ULL + 1442695040888963407ULL;
			kind = (uint32_t)((x >> 32) & 1U);
			idx = (uint32_t)((x >> 33) % 64U);
			s = kind * UP_MGLRU_PAGES + idx;
			switch ((x >> 40) & 3U) {
			case 0:
				st = 0;
				k.live_pa[s] = 0;
				break;
			case 1:
				st = UP_MGLRU_PRESENT;
				k.live_pa[s] = synth_pa(1000U + s);
				break;
			default:
				st = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE |
				     (((x >> 44) & 1U) ? UP_MGLRU_YOUNG : 0);
				k.live_pa[s] = synth_pa(1000U + s * 64U + (uint32_t)round);
				break;
			}
			k.live_state[kind][idx] = st;
		}

		CHECK(up_ring_fd(r) >= 0 && up_ring_fd(r) < FD_SETSIZE);
		FD_ZERO(&rfds);
		FD_SET(up_ring_fd(r), &rfds);
		n = select(up_ring_fd(r) + 1, &rfds, NULL, NULL, &tv);
		CHECK(n >= 0);
		if (n == 0) {
			/* Timer interval expired -> periodic REFRESH. */
			CHECK(up_ring_refresh(r, ep) == 0);
		} else {
			bool upd = false;

			CHECK(up_ring_on_readable(r, ep, &upd) == 0);
		}
		CHECK(memcmp(ep->state, k.live_state, sizeof(ep->state)) == 0);

		for (j = 0; j < 2U; j++) {
			uint32_t idx;

			for (idx = 0; idx < 64U; idx++) {
				uint16_t found = 0;
				uint32_t sl = j * UP_MGLRU_PAGES + idx;
				uint16_t st = k.live_state[j][idx];

				if ((st & UP_MGLRU_ELIGIBLE) && k.live_pa[sl]) {
					CHECK(up_ring_lookup_pa(r, k.live_pa[sl], &found) == 0 &&
					      found == sl);
				}
			}
		}
	}

	up_ring_close(r);
	fk_free(&k);
	free(ep);
}

static void test_arm_cancel_and_attach(void)
{
	struct fake_kernel k;
	struct up_ring_client *r;
	struct up_mglru_epoch *ep = calloc(1, sizeof(*ep));
	struct up_mglru_apply req;
	struct up_mglru_result res;
	bool got_done = false;
	int status = 0, err = 0, devnull;

	/* Negative attach checks on invalid / non-ring fds. */
	CHECK(up_ring_attach(-1, &err) == NULL && err == -EINVAL);
	devnull = open("/dev/null", O_RDONLY);
	if (devnull >= 0) {
		CHECK(up_ring_attach(devnull, &err) == NULL && err < 0);
		/* attach must not close caller's fd on failure */
		CHECK(fcntl(devnull, F_GETFD) >= 0);
		close(devnull);
	}

	fk_init(&k);
	k.live_state[1][0] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
	k.live_pa[UP_MGLRU_PAGES] = synth_pa(10);
	k.live_state[1][1] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
	k.live_pa[UP_MGLRU_PAGES + 1] = synth_pa(11);
	r = fk_client(&k);
	CHECK(up_ring_refresh(r, ep) == 0);
	CHECK(up_ring_last_batch_full(r));

	/* Anon slot rejected by ARM with -EOPNOTSUPP. */
	memset(&req, 0, sizeof(req));
	req.seq = ep->seq;
	req.count = 1;
	req.slot[0] = 0;
	CHECK(up_ring_arm(r, &req) == -EOPNOTSUPP && !up_ring_is_armed(r));

	/* Failed ARM (-EBUSY from kernel) keeps SQ clean via automatic RESYNC. */
	req.slot[0] = UP_MGLRU_PAGES;
	k.force_arm_rc = -EBUSY;
	CHECK(up_ring_arm(r, &req) == -EBUSY && !up_ring_is_armed(r));
	CHECK(k.cq->sq_head == k.sq->tail);
	k.force_arm_rc = 0;
	CHECK(up_ring_get_epoch(r, ep) == 0);

	/* Successful ARM consumes 1 SQ immediately, emits no DONE yet, and blocks
	 * duplicate ARM / REFRESH / RESYNC / APPLY with -EBUSY. */
	req.seq = ep->seq;
	req.count = 2;
	req.slot[0] = UP_MGLRU_PAGES;
	req.slot[1] = UP_MGLRU_PAGES + 1;
	CHECK(up_ring_arm(r, &req) == 0 && up_ring_is_armed(r));
	CHECK(k.cq->sq_head == k.sq->tail);
	CHECK(up_ring_refresh(r, ep) == -EBUSY);
	CHECK(up_ring_resync(r, ep) == -EBUSY);
	CHECK(up_ring_arm(r, &req) == -EBUSY);
	CHECK(up_ring_apply(r, &req, &res, &status) == -EBUSY);
	CHECK(up_ring_on_readable(r, ep, NULL) == -EBUSY);
	CHECK(up_ring_poll_armed(r, &res, &status, &got_done) == 0 && !got_done);

	/* Simulated memory.max charge completes the armed batch. */
	k.next_isolated = 0x3U;
	k.next_reclaimed = 0x1U;
	k.next_recent = 0x2U;
	fk_complete_job(&k, 0);
	CHECK(up_ring_poll_armed(r, &res, &status, &got_done) == 0 && got_done);
	CHECK(!up_ring_is_armed(r) && status == 0 && res.reclaimed == 0x1U && res.recent == 0x2U);

	/* ARM again, test -EBUSY when RUNNING, then active CANCEL (-ECANCELED). */
	CHECK(up_ring_refresh(r, ep) == 0 && !up_ring_last_batch_full(r));
	req.seq = ep->seq;
	CHECK(up_ring_arm(r, &req) == 0 && up_ring_is_armed(r));
	k.job_phase = 2;	/* RUNNING */
	CHECK(up_ring_cancel(r, &res, &status) == -EBUSY && up_ring_is_armed(r));
	k.job_phase = 1;	/* back to ARMED */
	CHECK(up_ring_cancel(r, &res, &status) == 0 && !up_ring_is_armed(r));
	CHECK(status == -ECANCELED && res.reclaimed == 0);

	up_ring_close(r);
	fk_free(&k);
	free(ep);
}

static void test_armed_revoke_cancel_and_running_ebusy(void)
{
	struct up_mglru_epoch *ep = calloc(1, sizeof(*ep));
	struct up_mglru_apply req;
	struct up_mglru_result res;
	bool got_done = false;
	int status = 0;

	/* 1. Revoke while ARMED and unconsumed: HUP/ERR must preserve armed state
	 *    and UP_RING_CANCEL must still succeed with real -ECANCELED DONE. */
	{
		struct fake_kernel k;
		struct up_ring_client *r;

		fk_init(&k);
		k.live_state[1][0] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
		k.live_pa[UP_MGLRU_PAGES] = synth_pa(20);
		k.live_state[1][1] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
		k.live_pa[UP_MGLRU_PAGES + 1] = synth_pa(21);
		r = fk_client(&k);
		CHECK(up_ring_refresh(r, ep) == 0);

		memset(&req, 0, sizeof(req));
		req.seq = ep->seq;
		req.count = 2;
		req.slot[0] = UP_MGLRU_PAGES;
		req.slot[1] = UP_MGLRU_PAGES + 1;
		CHECK(up_ring_arm(r, &req) == 0 && up_ring_is_armed(r));
		CHECK(!up_ring_is_revoked(r));

		k.revoked = true;
		close(k.pfd[1]);
		k.pfd[1] = -1;

		CHECK(up_ring_poll_armed(r, &res, &status, &got_done) == -ESTALE && !got_done);
		CHECK(up_ring_is_revoked(r) && up_ring_is_armed(r));
		CHECK(up_ring_refresh(r, ep) == -EBUSY);
		CHECK(up_ring_resync(r, ep) == -EBUSY);

		status = 0;
		CHECK(up_ring_cancel(r, &res, &status) == 0);
		CHECK(!up_ring_is_armed(r) && up_ring_is_revoked(r));
		CHECK(status == -ECANCELED && res.count == 2 && res.reclaimed == 0);
		CHECK(up_ring_get_stats(r)->revokes == 1 && up_ring_get_stats(r)->cancels == 1);
		CHECK(up_ring_refresh(r, ep) == -ESTALE);
		CHECK(up_ring_arm(r, &req) == -ESTALE);

		up_ring_close(r);
		fk_free(&k);
	}

	/* 2. Revoke while ARMED job is actively RUNNING (-EBUSY): client preserves
	 *    armed state across -EBUSY retries and harvests the real CQ DONE once
	 *    the running job completes. */
	{
		struct fake_kernel k;
		struct up_ring_client *r;

		fk_init(&k);
		k.live_state[1][0] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
		k.live_pa[UP_MGLRU_PAGES] = synth_pa(30);
		k.live_state[1][1] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
		k.live_pa[UP_MGLRU_PAGES + 1] = synth_pa(31);
		r = fk_client(&k);
		CHECK(up_ring_refresh(r, ep) == 0);

		memset(&req, 0, sizeof(req));
		req.seq = ep->seq;
		req.count = 2;
		req.slot[0] = UP_MGLRU_PAGES;
		req.slot[1] = UP_MGLRU_PAGES + 1;
		CHECK(up_ring_arm(r, &req) == 0 && up_ring_is_armed(r));

		k.job_phase = 2;	/* RUNNING */
		k.revoked = true;
		close(k.pfd[1]);
		k.pfd[1] = -1;

		CHECK(up_ring_poll_armed(r, &res, &status, &got_done) == -ESTALE && !got_done);
		CHECK(up_ring_is_armed(r) && up_ring_is_revoked(r));
		CHECK(up_ring_cancel(r, &res, &status) == -EBUSY && up_ring_is_armed(r));
		CHECK(up_ring_poll_armed(r, &res, &status, &got_done) == -ESTALE && !got_done);
		CHECK(up_ring_cancel(r, &res, &status) == -EBUSY && up_ring_is_armed(r));
		CHECK(up_ring_get_stats(r)->revokes == 1);

		/* Running kernel job finishes and publishes real DONE into CQ. */
		k.next_isolated = 0x3U;
		k.next_reclaimed = 0x1U;
		k.next_recent = 0x2U;
		status = -999;
		fk_complete_job(&k, 0);
		CHECK(up_ring_poll_armed(r, &res, &status, &got_done) == 0 && got_done);
		CHECK(!up_ring_is_armed(r) && up_ring_is_revoked(r));
		CHECK(status == 0 && res.count == 2 && res.isolated == 0x3U &&
		      res.reclaimed == 0x1U && res.recent == 0x2U);
		CHECK(up_ring_refresh(r, ep) == -ESTALE);

		up_ring_close(r);
		fk_free(&k);
	}

	/* 3. Racing charge completion right before CANCEL after revoke. */
	{
		struct fake_kernel k;
		struct up_ring_client *r;

		fk_init(&k);
		k.live_state[1][0] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
		k.live_pa[UP_MGLRU_PAGES] = synth_pa(40);
		r = fk_client(&k);
		CHECK(up_ring_refresh(r, ep) == 0);

		memset(&req, 0, sizeof(req));
		req.seq = ep->seq;
		req.count = 1;
		req.slot[0] = UP_MGLRU_PAGES;
		CHECK(up_ring_arm(r, &req) == 0);
		k.job_phase = 2;
		k.revoked = true;
		close(k.pfd[1]);
		k.pfd[1] = -1;
		CHECK(up_ring_cancel(r, &res, &status) == -EBUSY && up_ring_is_armed(r));

		k.next_isolated = 0x1U;
		k.next_reclaimed = 0x1U;
		k.next_recent = 0;
		fk_complete_job(&k, 0);
		status = -999;
		CHECK(up_ring_cancel(r, &res, &status) == 0);
		CHECK(!up_ring_is_armed(r) && status == 0 && res.reclaimed == 0x1U);

		up_ring_close(r);
		fk_free(&k);
	}

	free(ep);
}

int main(void)
{
	test_initial_full_and_delta_epoch();
	test_select_wakeup_empty_cq_and_revoke();
	test_apply_enter_done_and_estale();
	test_overflow_discards_cq_sq_and_resyncs();
	test_wraparound_and_protocol_bounds();
	test_timer_loop_and_pa_stress();
	test_arm_cancel_and_attach();
	test_armed_revoke_cancel_and_running_ebusy();
	printf("test-ring: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
