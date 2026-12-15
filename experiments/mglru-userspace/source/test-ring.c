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
	/* ARM / ARM_SWAP / ARM_BG / CANCEL / DRAIN job model */
	int job_phase;		/* 0 = IDLE, 1 = ARMED, 2 = RUNNING */
	int job_flavor;		/* 0 = NONE, 1 = ARM, 2 = ARM_SWAP, 3 = ARM_BG, 4 = SWAP_FILE */
	struct up_mglru_apply armed_req;
	struct up_mglru_apply run[UP_RING_FILE_RUN_MAX];
	uint32_t run_index, run_count;
	bool bad_ack;
	bool resync_busy;
	int force_arm_rc;
	unsigned polls, peeks, replaces, trims, cools;
	unsigned spares;
	uint16_t spare_slot;
	unsigned swap_spares;
	uint16_t swap_tag;
	bool swap_switch, swap_immediate;
	int swap_ack_rc;
	unsigned swap_files;
	struct up_mglru_apply paired_file;
	uint16_t paired_file_spare;
	bool file_switch;
	uint32_t file_count, file_reclaimed, file_recent;
	int file_status;
	unsigned bad_cursor;
	bool no_cold, cool_fixture;
	bool bad_peek_seq;
	int handoff_rc;
	bool drain_avail, drain_expired;
	uint64_t drain_seq, drain_ring_gen;
	bool drain_slot_ok[UP_MGLRU_PAGES];
	bool swapcache_clean[UP_MGLRU_PAGES];
	bool swapcache_isolated[UP_MGLRU_PAGES];
	bool swapcache_recent[UP_MGLRU_PAGES];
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
	k->drain_avail = false;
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
	if (k->resync_busy)
		return -EAGAIN;
	if (used > UP_RING_CQ_SIZE || posted > UP_RING_SQ_SIZE)
		return -EINVAL;
	if (used)
		return -EBUSY;
	k->ready = 0;
	k->drain_avail = false;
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
	if (!rc) {
		k->ready = 0;
		k->drain_avail = false;
	}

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

	k->polls++;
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

static int fk_arm_common_op(struct fake_kernel *k, int flavor)
{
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
		if (req.slot[i] >= UPR_SLOTS)
			return -EINVAL;
		if (flavor == 2 ? (req.slot[i] >= UP_MGLRU_PAGES) :
				  (req.slot[i] < UP_MGLRU_PAGES))
			return -EOPNOTSUPP;
	}
	k->drain_avail = false;
	k->armed_req = req;
	k->swap_tag = 0;
	k->ready = 0;
	k->job_phase = 1;
	k->job_flavor = flavor;
	__atomic_store_n(&k->cq->sq_head, head + 1U, __ATOMIC_RELEASE);
	return 0;
}

static int fk_arm_op(void *priv)
{
	return fk_arm_common_op(priv, 1);
}

static int fk_arm_swap_op(void *priv)
{
	return fk_arm_common_op(priv, 2);
}

static int fk_arm_bg_op(void *priv)
{
	return fk_arm_common_op(priv, 3);
}

static int fk_arm_file_run(void *priv)
{
	struct fake_kernel *k = priv;
	uint32_t tail = __atomic_load_n(&k->sq->tail, __ATOMIC_ACQUIRE);
	uint32_t n, head = k->cq->sq_head, nr = tail - head;

	if (k->force_arm_rc)
		return k->force_arm_rc;
	if (!nr || nr > UP_RING_FILE_RUN_MAX || k->job_phase || !k->ready)
		return -EINVAL;
	for (n = 0; n < nr; n++) {
		k->run[n] = k->sq->cmd[(head + n) & (UP_RING_SQ_SIZE - 1U)];
		if (k->run[n].seq != k->ready)
			return -ESTALE;
	}
	k->run_count = nr;
	k->run_index = 0;
	k->spare_slot = 0;
	k->ready = 0;
	k->job_phase = 1;
	__atomic_store_n(&k->cq->sq_head, k->bad_ack ? tail - 1U : tail, __ATOMIC_RELEASE);
	return 0;
}

/* One claimed command or the entire unclaimed suffix. */
static void fk_finish_run(struct fake_kernel *k, int status)
{
	uint32_t tail = k->cq->tail;

	do {
		uint32_t n = k->run_index++;
		struct up_ring_event *e = fk_ev(k, tail++, k->run[n].seq, UP_RING_DONE);

		e->slot = (uint16_t)n;
		e->state = (uint16_t)k->run_count;
		e->done.count = k->run[n].count;
		e->done.status = status;
		if (!status)
			e->done.isolated = e->done.reclaimed = 1U << (e->done.count - 1U);
	} while (status && k->run_index < k->run_count);
	if (k->run_index == k->run_count) {
		k->job_phase = 0;
		k->run_count = 0;
	}
	__atomic_store_n(&k->cq->tail, tail, __ATOMIC_RELEASE);
	fk_wake(k);
}

static void fk_complete_job(struct fake_kernel *k, int status)
{
	uint32_t tail = k->cq->tail, i;
	struct up_ring_event *e = fk_ev(k, tail, k->armed_req.seq, UP_RING_DONE);
	uint32_t valid = k->armed_req.count == 32U ? ~0U : ((1U << k->armed_req.count) - 1U);
	int flavor = k->job_flavor;

	k->drain_avail = false;
	memset(k->drain_slot_ok, 0, sizeof(k->drain_slot_ok));

	e->done.status = status;
	e->done.count = k->armed_req.count;
	if (!status) {
		uint32_t po_unrec;

		if (k->swap_tag && k->swap_switch) {
			e->spare_slot = k->swap_tag;
			k->armed_req.slot[31] = k->swap_tag & ~UP_RING_ANON_SPARE;
		}
		e->done.isolated = k->next_isolated & valid;
		e->done.pageout = k->next_pageout & e->done.isolated;
		e->done.reclaimed = k->next_reclaimed & e->done.isolated;
		e->done.recent = k->next_recent & valid & ~(e->done.reclaimed | e->done.pageout);
		po_unrec = e->done.pageout & ~e->done.reclaimed;
		if ((flavor == 2 || flavor == 4) && po_unrec != 0) {
			k->drain_avail = true;
			k->drain_expired = false;
			k->drain_seq = k->armed_req.seq;
			k->drain_ring_gen = k->generation;
			for (i = 0; i < k->armed_req.count; i++) {
				if ((po_unrec & (1U << i)) &&
				    k->armed_req.slot[i] < UP_MGLRU_PAGES)
					k->drain_slot_ok[k->armed_req.slot[i]] = true;
			}
		}
	}
	if (flavor == 4) {
		struct up_ring_event *file = fk_ev(k, ++tail, k->paired_file.seq, UP_RING_DONE);

		e->state = file->state = 2;
		file->slot = 1;
		file->done.status = status ? status : k->file_status;
		file->done.count = file->done.status ? k->paired_file.count : k->file_count;
		if (!file->done.status) {
			if (k->file_switch && k->file_count == UP_MGLRU_BATCH)
				file->spare_slot = k->paired_file_spare;
			file->done.isolated = file->done.reclaimed = k->file_reclaimed;
			file->done.recent = k->file_recent;
		}
	}
	k->job_phase = 0;
	k->job_flavor = 0;
	__atomic_store_n(&k->cq->tail, tail + 1U, __ATOMIC_RELEASE);
	fk_wake(k);
}

static int fk_arm_swap_spare(void *priv, const struct up_ring_swap_spare *arg)
{
	struct fake_kernel *k = priv;
	uint32_t head = k->cq->sq_head;
	int rc;

	k->swap_spares++;
	CHECK(k->sq->tail - head == 1 && !arg->reserved && arg->slot < UP_MGLRU_PAGES);
	CHECK(k->sq->cmd[head & (UP_RING_SQ_SIZE - 1)].count == UP_MGLRU_BATCH);
	rc = fk_arm_common_op(k, 2);
	if (rc)
		return rc;
	k->swap_tag = UP_RING_ANON_SPARE | arg->slot;
	if (k->bad_ack)
		k->cq->sq_head = head;
	if (k->swap_immediate)
		fk_complete_job(k, 0);
	return k->swap_ack_rc;
}

static int fk_arm_swap_file(void *priv, const struct up_ring_swap_file *options)
{
	struct fake_kernel *k = priv;
	uint32_t tail = __atomic_load_n(&k->sq->tail, __ATOMIC_ACQUIRE);
	uint32_t head = k->cq->sq_head;

	k->swap_files++;
	CHECK(tail - head == 2 && !k->job_phase && k->ready);
	CHECK(options->flags == UP_RING_SWAP_FILE_SPARE ? options->slot < UP_MGLRU_PAGES :
	      !options->flags && !options->slot);
	CHECK(!options->reserved && (!options->file_spare ||
	      (options->file_spare >= UP_MGLRU_PAGES && options->file_spare < UPR_SLOTS)));
	if (k->force_arm_rc)
		return k->force_arm_rc;
	k->armed_req = k->sq->cmd[head & (UP_RING_SQ_SIZE - 1U)];
	k->paired_file = k->sq->cmd[(head + 1U) & (UP_RING_SQ_SIZE - 1U)];
	CHECK(k->armed_req.seq == k->ready && k->paired_file.seq == k->ready);
	CHECK(k->armed_req.slot[0] < UP_MGLRU_PAGES && k->paired_file.slot[0] >= UP_MGLRU_PAGES);
	k->swap_tag = options->flags ? UP_RING_ANON_SPARE | options->slot : 0;
	k->paired_file_spare = options->file_spare;
	k->drain_avail = false;
	k->ready = 0;
	k->job_phase = 1;
	k->job_flavor = 4;
	__atomic_store_n(&k->cq->sq_head, k->bad_ack ? head + 1U : tail, __ATOMIC_RELEASE);
	if (k->swap_immediate)
		fk_complete_job(k, 0);
	return k->swap_ack_rc;
}

static int fk_drain_op(void *priv)
{
	struct fake_kernel *k = priv;
	uint32_t cq_head = __atomic_load_n(&k->sq->cq_head, __ATOMIC_ACQUIRE);
	uint32_t sq_tail = __atomic_load_n(&k->sq->tail, __ATOMIC_ACQUIRE);
	uint32_t used = k->cq->tail - cq_head;
	uint32_t posted = sq_tail - k->cq->sq_head;
	uint32_t free_slots, head = k->cq->sq_head, tail = k->cq->tail, i, j;
	struct up_mglru_apply req;
	struct up_ring_event *e;
	int rc = 0;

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
	free_slots = UP_RING_CQ_SIZE - used;
	if (!free_slots)
		return fk_overflow(k);

	req = k->sq->cmd[head & (UP_RING_SQ_SIZE - 1U)];
	if (req.reserved != 0 || req.count < 1U || req.count > UP_MGLRU_BATCH) {
		rc = -EINVAL;
	} else if (!k->drain_avail || k->drain_expired ||
		   k->generation != k->drain_ring_gen || req.seq != k->drain_seq) {
		rc = -ESTALE;
	} else {
		for (i = 0; i < req.count; i++) {
			uint16_t s = req.slot[i];

			if (s >= UP_MGLRU_PAGES || !k->drain_slot_ok[s]) {
				rc = -EINVAL;
				break;
			}
			for (j = 0; j < i; j++) {
				if (req.slot[j] == s) {
					rc = -EINVAL;
					break;
				}
			}
			if (rc)
				break;
		}
		for (i = req.count; !rc && i < UP_MGLRU_BATCH; i++) {
			if (req.slot[i] != 0)
				rc = -EINVAL;
		}
	}

	e = fk_ev(k, tail, req.seq, UP_RING_DONE);
	e->done.status = rc;
	e->done.count = req.count <= UP_MGLRU_BATCH ? req.count : UP_MGLRU_BATCH;
	if (!rc) {
		/* First valid DRAIN consumes the entire one-shot opportunity,
		 * even if pages are still busy, and replies in DRAIN slot order. */
		k->drain_avail = false;
		for (i = 0; i < req.count; i++) {
			uint16_t s = req.slot[i];
			uint32_t bit = 1U << i;

			if (k->swapcache_clean[s]) {
				e->done.isolated |= bit;
				e->done.reclaimed |= bit;
				k->swapcache_clean[s] = false;
			} else if (k->swapcache_isolated[s]) {
				e->done.isolated |= bit;
				if (k->swapcache_recent[s])
					e->done.recent |= bit;
			} else if (k->swapcache_recent[s]) {
				e->done.recent |= bit;
			}
		}
		e->done.pageout = 0;	/* DRAIN issues no I/O */
	}

	__atomic_store_n(&k->cq->sq_head, head + 1U, __ATOMIC_RELEASE);
	__atomic_store_n(&k->cq->tail, tail + 1U, __ATOMIC_RELEASE);
	fk_wake(k);
	return 0;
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
	if (k->run_count)
		fk_finish_run(k, -ECANCELED);
	else
		fk_complete_job(k, -ECANCELED);
	return 0;
}

static int fk_pending_run(struct fake_kernel *k, uint32_t index, uint32_t batches)
{
	if (!k->run_count)
		return -ENOENT;
	if (k->job_phase == 2 || index != k->run_index)
		return -EBUSY;
	CHECK(batches == k->run_count);
	return k->handoff_rc;
}

static int fk_peek_run(void *priv, struct up_ring_run_peek *out)
{
	struct fake_kernel *k = priv;
	struct up_ring_peek input = { .seq = k->seq };
	int rc = fk_pending_run(k, out->index, out->batches);

	k->peeks++;
	CHECK(!memcmp(&input, &out->view, sizeof(input)));
	if (rc)
		return rc;
	if (!k->no_cold) {
		/* The fixture has 128 eligible pages. Exclude all earlier
		 * nominations, even those skipped during reclaim. */
		out->view.cold[0] = out->view.cold[1] = UINT64_MAX;
		if (k->cool_fixture && k->run_index == 1) {
			/* Cold at REFRESH, now young, so excluded from PEEK. */
			out->view.cold[0] &= ~(UINT64_C(1) << 63);
			out->view.cold[1] &= ~(UINT64_C(1) << 62);
		}
		if (k->pages[1] == 127)
			out->view.cold[1] &= ~(UINT64_C(1) << 63);
		for (unsigned n = 0; n < k->run_index; n++)
			for (unsigned i = 0; i < k->run[n].count; i++) {
				unsigned bit = k->run[n].slot[i] - UP_MGLRU_PAGES;

				out->view.cold[bit / 64] &= ~(1ULL << (bit % 64));
			}
	}
	switch (k->bad_cursor) {
	case 1: out->index = UINT32_MAX; break;
	case 2: out->batches--; break;
	case 3: out->view.seq++; break;
	}
	return 0;
}

static int fk_replace_suffix(struct fake_kernel *k, const struct up_ring_run_replace *req, bool trim)
{
	struct up_mglru_apply zero = { 0 };
	int rc = fk_pending_run(k, req->index, req->batches);

	if (trim)
		k->trims++;
	else
		k->replaces++;
	if (rc)
		return rc;
	for (unsigned i = 0; i < UP_RING_FILE_RUN_MAX; i++) {
		if (i < k->run_index || i >= k->run_count) {
			CHECK(!memcmp(&zero, &req->cmd[i], sizeof(zero)));
			continue;
		}
		CHECK(req->cmd[i].seq == k->seq);
		if (trim && i + 1 == k->run_count)
			CHECK(k->run[i].count == 32 && req->cmd[i].count && req->cmd[i].count <= 32);
		else
			CHECK(req->cmd[i].count == k->run[i].count);
		k->run[i] = req->cmd[i];
	}
	k->spare_slot = 0;
	return 0;
}

static int fk_replace_run(void *priv, const struct up_ring_run_replace *req)
{
	return fk_replace_suffix(priv, req, false);
}

static int fk_replace_trim(void *priv, const struct up_ring_run_replace *req)
{
	return fk_replace_suffix(priv, req, true);
}

static int fk_replace_spare(void *priv, const struct up_ring_run_spare *req)
{
	struct fake_kernel *k = priv;
	int rc;

	k->spares++;
	CHECK(!req->reserved && req->slot >= UP_MGLRU_PAGES &&
	      req->slot - UP_MGLRU_PAGES < k->pages[1]);
	for (unsigned n = 0; n < k->run_count; n++) {
		const struct up_mglru_apply *cmd = n < req->run.index ? &k->run[n] : &req->run.cmd[n];

		if (n >= req->run.index && cmd->count != UP_MGLRU_BATCH)
			return -EINVAL;
		for (unsigned i = 0; i < cmd->count; i++)
			if (req->slot == cmd->slot[i])
				return -EINVAL;
	}
	rc = fk_replace_suffix(k, &req->run, false);
	if (rc)
		return rc;
	k->spare_slot = req->slot;
	return 0;
}

static int fk_cool_run(void *priv, struct up_ring_run_cool *out)
{
	struct fake_kernel *k = priv;
	struct up_ring_run_cool expected = {
		.index = k->run_index, .batches = k->run_count, .seq = k->seq,
	};
	int rc = fk_pending_run(k, out->index, out->batches);

	k->cools++;
	CHECK(!memcmp(out, &expected, sizeof(expected)));
	if (rc)
		return rc;
	/* Slot 63 was superseded. Slot 126 is the last valid offset. */
	out->marked[0] = UINT64_C(1) << 63;
	out->marked[1] = UINT64_C(1) << 62;
	switch (k->bad_cursor) {
	case 1: out->index++; break;
	case 2: out->batches--; break;
	case 3: out->seq++; break;
	case 4: out->marked[0] |= 1; break; /* skipped in prefix */
	case 5: out->marked[1] |= UINT64_C(1) << 32; break; /* now selected */
	case 6: out->marked[1] |= UINT64_C(1) << 63; break;
	case 7: out->marked[2] = 1; break;
	case 8: out->marked[127] = UINT64_C(1) << 63; break;
	case 9: return -EFAULT; /* cannot infer whether young was cleared */
	case 10: return 1;
	}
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
		.arm_swap = fk_arm_swap_op,
		.arm_bg = fk_arm_bg_op,
		.drain = fk_drain_op,
		.arm_file_run = fk_arm_file_run,
		.arm_bg_swap = fk_arm_swap_op,
		.peek_run = fk_peek_run,
		.replace_run = fk_replace_run,
		.replace_trim = fk_replace_trim,
		.cool_run = fk_cool_run,
		.replace_spare = fk_replace_spare,
		.arm_swap_spare = fk_arm_swap_spare,
		.arm_swap_file = fk_arm_swap_file,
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
	CHECK(up_ring_slot_since(r, ep->seq, 2) == 2);
	CHECK(!up_ring_slot_unique(r, ep->seq - 1, 2));
	CHECK(!up_ring_slot_unique(r, ep->seq, 19));
	CHECK(!up_ring_slot_unique(r, ep->seq, UPR_SLOTS));
	/* One PA, two observations. Only one can enter the cutoff group. */
	k.live_pa[25] = k.live_pa[2];
	k.live_state[0][5] ^= UP_MGLRU_YOUNG;
	CHECK(up_ring_refresh(r, ep) == 0);
	CHECK(!up_ring_slot_unique(r, ep->seq, 2));
	CHECK(up_ring_slot_since(r, ep->seq, 25) == 3);
	CHECK(up_ring_slot_since(r, ep->seq, 5) == 1);
	k.live_pa[25] = 0;
	CHECK(up_ring_refresh(r, ep) == 0);
	CHECK(!up_ring_slot_unique(r, ep->seq, 25));
	CHECK(!up_ring_slot_unique(r, ep->seq, 2));
	k.live_pa[25] = synth_pa(1000);
	CHECK(up_ring_resync(r, ep) == 0);
	CHECK(up_ring_slot_since(r, ep->seq, 5) == ep->seq);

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
	CHECK(!up_ring_slot_unique(r, ep->seq, req.slot[0]));
	CHECK(up_ring_slot_since(r, ep->seq, req.slot[1]) == 1);

	/* Duplicate resend on consumed epoch -> DONE.status == -ESTALE, zero reclaimed. */
	status = 0;
	CHECK(up_ring_apply(r, &req, &res, &status) == 0);
	CHECK(status == -ESTALE && res.reclaimed == 0 && res.isolated == 0);

	/* Refresh new epoch, then invalidate mapping generation before ENTER -> -ESTALE. */
	CHECK(up_ring_refresh(r, ep) == 0);
	CHECK(up_ring_slot_since(r, ep->seq, req.slot[0]) == ep->seq);
	CHECK(up_ring_slot_since(r, ep->seq, req.slot[1]) == 1);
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

static void test_reclaim_delta_variants(void)
{
	struct fake_kernel k;
	struct up_ring_client *r;
	struct up_mglru_apply req = { .seq = 1, .count = 4, .slot = { 0, 1, 2, 3 } };
	struct up_mglru_result res;
	uint16_t slot;
	int status;

	fk_init(&k);
	for (unsigned i = 0; i < 5; i++) {
		k.live_state[0][i] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
		k.live_pa[i] = synth_pa(20 + i);
	}
	r = fk_client(&k);
	CHECK(up_ring_refresh(r, NULL) == 0);
	/* The first ENTER must use the oldest SQ entry, not the last submitted. */
	CHECK(up_ring_sq_enqueue(r, &req) == 0);
	req = (struct up_mglru_apply){ .seq = 1, .count = 1, .slot = { 4 } };
	CHECK(up_ring_sq_enqueue(r, &req) == 0);
	CHECK(!up_ring_enter(r, &res, &status) && !status && res.reclaimed == 0xfU);
	CHECK(!up_ring_enter(r, &res, &status) && status == -ESTALE);
	for (unsigned i = 0; i < 4; i++)
		CHECK(up_ring_lookup_pa(r, synth_pa(20 + i), &slot) == -ENOENT);
	CHECK(up_ring_slot_since(r, 1, 4) == 1);
	k.live_state[0][0] |= UP_MGLRU_YOUNG; /* same address, different flags */
	k.live_pa[1] = synth_pa(40);
	k.live_state[0][2] = 0;
	k.live_state[0][3] = UP_MGLRU_PRESENT;
	CHECK(up_ring_refresh(r, NULL) == 0 && !up_ring_last_batch_full(r));
	CHECK(up_ring_lookup_pa(r, synth_pa(20), &slot) == 0 && slot == 0);
	CHECK(up_ring_lookup_pa(r, synth_pa(40), &slot) == 0 && slot == 1);
	CHECK(up_ring_slot_since(r, 2, 0) == 2 && up_ring_slot_since(r, 2, 1) == 2);
	for (unsigned i = 1; i < 4; i++)
		CHECK(up_ring_lookup_pa(r, synth_pa(20 + i), &slot) == -ENOENT);
	CHECK(!up_ring_slot_unique(r, 2, 2) && !up_ring_slot_unique(r, 2, 3));
	CHECK(up_ring_slot_since(r, 2, 4) == 1);
	up_ring_close(r);
	fk_free(&k);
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
	CHECK(up_ring_peek(r, &(struct up_ring_peek){ 0 }) == -ENOTTY);
	CHECK(up_ring_replace(r, &req) == -ENOTTY);
	CHECK(up_ring_peek_run(r, &(struct up_ring_run_peek){ 0 }) == -EOPNOTSUPP);
	CHECK(up_ring_replace_run(r, &req, 1) == -EOPNOTSUPP);
	CHECK(up_ring_replace_trim(r, &req, 1) == -EOPNOTSUPP);
	CHECK(up_ring_replace_spare(r, &req, 1, UP_MGLRU_PAGES + 2) == -EOPNOTSUPP);
	CHECK(up_ring_cool_run(r, &(struct up_ring_run_cool){ 0 }) == -EOPNOTSUPP);
	CHECK(up_ring_refresh(r, ep) == -EBUSY);
	CHECK(up_ring_resync(r, ep) == -EBUSY);
	CHECK(up_ring_arm(r, &req) == -EBUSY);
	CHECK(up_ring_apply(r, &req, &res, &status) == -EBUSY);
	CHECK(up_ring_on_readable(r, ep, NULL) == -EBUSY);
	CHECK(up_ring_poll_armed(r, &res, &status, &got_done) == 0 && !got_done);

	/* Simulated memory.max charge completes the armed batch. */
	uint64_t original = ep->seq;
	uint16_t slot;

	memset(k.sq->cmd, 0xff, sizeof(k.sq->cmd)); /* kernel released the SQ */
	k.next_isolated = 0x3U;
	k.next_reclaimed = 0x1U;
	k.next_recent = 0x2U;
	fk_complete_job(&k, 0);
	/* A malformed DONE must neither advance the CQ nor retire any identity. */
	uint32_t head = k.sq->cq_head;
	struct up_ring_event *event = &k.cq->event[head & (UP_RING_CQ_SIZE - 1U)];

	event->reserved = UP_MGLRU_PAGES + 2;
	CHECK(up_ring_poll_armed(r, &res, &status, &got_done) == -EPROTO && !got_done);
	event->reserved = 0;
	event->seq++;
	CHECK(up_ring_poll_armed(r, &res, &status, &got_done) == -EPROTO && !got_done);
	event->seq--;
	event->done.count++;
	CHECK(up_ring_poll_armed(r, &res, &status, &got_done) == -EPROTO && !got_done);
	event->done.count--;
	CHECK(k.sq->cq_head == head && up_ring_is_armed(r));
	CHECK(up_ring_slot_since(r, original, req.slot[0]) == original);
	CHECK(up_ring_poll_armed(r, &res, &status, &got_done) == 0 && got_done);
	CHECK(!up_ring_is_armed(r) && status == 0 && res.reclaimed == 0x1U && res.recent == 0x2U);
	CHECK(!up_ring_slot_since(r, original, req.slot[0]));
	CHECK(up_ring_lookup_pa(r, synth_pa(10), &slot) == -ENOENT);
	CHECK(up_ring_lookup_pa(r, synth_pa(11), &slot) == 0 && slot == req.slot[1]);
	CHECK(up_ring_slot_since(r, original, req.slot[1]) == original);

	/* Refault at the same PA with identical flags. The kernel emits only
	 * BEGIN and END. Only the reclaimed slot starts a new identity. */
	uint32_t tail = k.cq->tail;

	CHECK(up_ring_refresh(r, ep) == 0 && !up_ring_last_batch_full(r));
	CHECK(k.cq->tail == tail + 2 && ep->seq == original + 1);
	CHECK(up_ring_lookup_pa(r, synth_pa(10), &slot) == 0 && slot == req.slot[0]);
	CHECK(up_ring_slot_since(r, ep->seq, slot) == ep->seq);
	CHECK(up_ring_slot_since(r, ep->seq, req.slot[1]) == original);

	/* ARM again, test -EBUSY when RUNNING, then active CANCEL (-ECANCELED). */
	req.seq = ep->seq;
	CHECK(up_ring_arm(r, &req) == 0 && up_ring_is_armed(r));
	k.job_phase = 2;	/* RUNNING */
	CHECK(up_ring_cancel(r, &res, &status) == -EBUSY && up_ring_is_armed(r));
	k.job_phase = 1;	/* back to ARMED */
	CHECK(up_ring_cancel(r, &res, &status) == 0 && !up_ring_is_armed(r));
	CHECK(status == -ECANCELED && res.reclaimed == 0);
	CHECK(up_ring_refresh(r, ep) == 0);
	CHECK(up_ring_slot_since(r, ep->seq, req.slot[0]) == original + 1);
	CHECK(up_ring_slot_since(r, ep->seq, req.slot[1]) == original);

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

static void test_arm_swap_bg_and_drain(void)
{
	struct fake_kernel k;
	struct up_ring_client *r;
	struct up_mglru_epoch *ep = calloc(1, sizeof(*ep));
	struct up_mglru_apply req, dreq;
	struct up_mglru_result res, dres;
	bool got_done = false;
	int status = 0, i;

	fk_init(&k);
	for (i = 0; i < 8; i++) {
		k.live_state[0][i] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE | UP_MGLRU_DIRTY;
		k.live_pa[i] = synth_pa((uint32_t)(50 + i));
		k.live_state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
		k.live_pa[UP_MGLRU_PAGES + i] = synth_pa((uint32_t)(150 + i));
	}
	r = fk_client(&k);
	CHECK(up_ring_refresh(r, ep) == 0);
	CHECK(!up_ring_can_drain(r));

	/* Class enforcement on ARM_SWAP (anon only) and ARM_BG (file only). */
	memset(&req, 0, sizeof(req));
	req.seq = ep->seq;
	req.count = 1;
	req.slot[0] = UP_MGLRU_PAGES;
	CHECK(up_ring_arm_swap(r, &req) == -EOPNOTSUPP && !up_ring_is_armed(r));
	CHECK(up_ring_drain(r, &req, &dres, &status) == -EOPNOTSUPP);

	req.slot[0] = 0;
	CHECK(up_ring_arm_bg(r, &req) == -EOPNOTSUPP && !up_ring_is_armed(r));

	/* ARM_BG lifecycle: file slots accepted, completes without opening DRAIN window. */
	req.count = 2;
	req.slot[0] = UP_MGLRU_PAGES + 1;
	req.slot[1] = UP_MGLRU_PAGES + 3;
	CHECK(up_ring_arm_bg(r, &req) == 0 && up_ring_is_armed(r));
	CHECK(up_ring_peek(r, &(struct up_ring_peek){ 0 }) == -EOPNOTSUPP);
	CHECK(up_ring_replace(r, &req) == -EOPNOTSUPP);
	CHECK(up_ring_get_stats(r)->arm_bgs == 1);
	k.next_isolated = 0x3U;
	k.next_pageout = 0x2U;
	k.next_reclaimed = 0x1U;
	k.next_recent = 0;
	fk_complete_job(&k, 0);
	CHECK(up_ring_poll_armed(r, &res, &status, &got_done) == 0 && got_done);
	CHECK(status == 0 && res.reclaimed == 0x1U && !up_ring_can_drain(r));

	/* ARM_SWAP + DRAIN subset in caller-chosen slot order (not original bit order!). */
	CHECK(up_ring_refresh(r, ep) == 0);
	memset(&req, 0, sizeof(req));
	req.seq = ep->seq;
	req.count = 5;
	req.slot[0] = 1;	/* bit 0: reclaimed immediately in charge */
	req.slot[1] = 2;	/* bit 1: pageout & ~reclaimed (still busy under writeback) */
	req.slot[2] = 4;	/* bit 2: pageout & ~reclaimed (writeback finished -> clean!) */
	req.slot[3] = 5;	/* bit 3: not paged out (recent) */
	req.slot[4] = 7;	/* bit 4: pageout & ~reclaimed (writeback finished -> clean!) */
	CHECK(up_ring_arm_swap(r, &req) == 0 && up_ring_is_armed(r));
	CHECK(up_ring_peek(r, &(struct up_ring_peek){ 0 }) == -EOPNOTSUPP);
	CHECK(up_ring_replace(r, &req) == -EOPNOTSUPP);
	CHECK(up_ring_get_stats(r)->arm_swaps == 1);
	/* DRAIN forbidden while armed (-EBUSY). */
	memset(&dreq, 0, sizeof(dreq));
	dreq.seq = ep->seq;
	dreq.count = 1;
	dreq.slot[0] = 4;
	CHECK(up_ring_drain(r, &dreq, &dres, &status) == -EBUSY);

	k.next_isolated = 0x1fU;
	k.next_pageout = 0x17U;		/* bits 0, 1, 2, 4 */
	k.next_reclaimed = 0x01U;	/* bit 0 (slot 1) reclaimed in charge */
	k.next_recent = 0x08U;		/* bit 3 (slot 5) recent */
	fk_complete_job(&k, 0);
	CHECK(up_ring_poll_armed(r, &res, &status, &got_done) == 0 && got_done);
	CHECK(status == 0 && res.pageout == 0x17U && res.reclaimed == 0x01U);
	CHECK(up_ring_can_drain(r));
	CHECK(!up_ring_slot_unique(r, ep->seq, 1));
	CHECK(up_ring_slot_unique(r, ep->seq, 2) && up_ring_slot_unique(r, ep->seq, 4));
	CHECK(up_ring_slot_unique(r, ep->seq, 5) && up_ring_slot_unique(r, ep->seq, 7));

	/* Already-reclaimed slot 1 or non-pageout slot 5 rejected by DRAIN with -EINVAL. */
	memset(&dreq, 0, sizeof(dreq));
	dreq.seq = ep->seq;
	dreq.count = 1;
	dreq.slot[0] = 1;
	CHECK(up_ring_drain(r, &dreq, &dres, &status) == 0 && status == -EINVAL);
	dreq.slot[0] = 5;
	CHECK(up_ring_drain(r, &dreq, &dres, &status) == 0 && status == -EINVAL);

	/* Mark slots 4 and 7 clean in swapcache, slot 2 still busy, and nominate
	 * subset [7, 2, 4] in CUSTOM order (different from ARM_SWAP bit order!). */
	k.swapcache_clean[4] = true;
	k.swapcache_clean[7] = true;
	k.swapcache_clean[2] = false;
	k.swapcache_isolated[2] = false;
	memset(&dreq, 0, sizeof(dreq));
	dreq.seq = ep->seq;
	dreq.count = 3;
	dreq.slot[0] = 7;	/* DRAIN bit 0 -> clean -> reclaimed! */
	dreq.slot[1] = 2;	/* DRAIN bit 1 -> busy  -> not isolated/reclaimed! */
	dreq.slot[2] = 4;	/* DRAIN bit 2 -> clean -> reclaimed! */
	status = -999;
	CHECK(up_ring_drain(r, &dreq, &dres, &status) == 0);
	CHECK(status == 0 && dres.seq == ep->seq && dres.count == 3);
	CHECK(dres.pageout == 0 && dres.isolated == 0x5U && dres.reclaimed == 0x5U);
	CHECK(!up_ring_slot_unique(r, ep->seq, 7) && !up_ring_slot_unique(r, ep->seq, 4));
	CHECK(up_ring_slot_unique(r, ep->seq, 2) && up_ring_slot_unique(r, ep->seq, 5));
	CHECK(!up_ring_can_drain(r));
	CHECK(up_ring_get_stats(r)->drains == 3);

	/* Second DRAIN on same epoch is illegal -> DONE.status == -ESTALE (non-revoke!). */
	dreq.count = 1;
	dreq.slot[0] = 2;
	dreq.slot[1] = 0;
	dreq.slot[2] = 0;
	CHECK(up_ring_drain(r, &dreq, &dres, &status) == 0 && status == -ESTALE);
	CHECK(!up_ring_is_revoked(r));

	/* DRAIN invalidated by REFRESH before DRAIN -> DONE.status == -ESTALE. */
	CHECK(up_ring_refresh(r, ep) == 0);
	CHECK(up_ring_slot_since(r, ep->seq, 1) == ep->seq);
	CHECK(up_ring_slot_since(r, ep->seq, 4) == ep->seq);
	CHECK(up_ring_slot_since(r, ep->seq, 7) == ep->seq);
	CHECK(up_ring_slot_since(r, ep->seq, 2) == 1 && up_ring_slot_since(r, ep->seq, 5) == 1);
	req.seq = ep->seq;
	CHECK(up_ring_arm_swap(r, &req) == 0);
	fk_complete_job(&k, 0);
	CHECK(up_ring_poll_armed(r, &res, &status, &got_done) == 0 && got_done);
	CHECK(up_ring_can_drain(r));
	CHECK(up_ring_refresh(r, NULL) == 0);
	CHECK(!up_ring_can_drain(r));
	dreq.seq = res.seq;
	dreq.count = 1;
	dreq.slot[0] = 4;
	CHECK(up_ring_drain(r, &dreq, &dres, &status) == 0 && status == -ESTALE);

	/* DRAIN invalidated early by extra mapping generation change or 10s expiry. */
	CHECK(up_ring_refresh(r, ep) == 0);
	req.seq = ep->seq;
	CHECK(up_ring_arm_swap(r, &req) == 0);
	fk_complete_job(&k, 0);
	CHECK(up_ring_poll_armed(r, &res, &status, &got_done) == 0 && got_done);
	CHECK(up_ring_can_drain(r));
	k.generation++;		/* mapping invalidation before DRAIN */
	dreq.seq = ep->seq;
	CHECK(up_ring_drain(r, &dreq, &dres, &status) == 0 && status == -ESTALE);
	CHECK(!up_ring_is_revoked(r));

	CHECK(up_ring_refresh(r, ep) == 0);
	req.seq = ep->seq;
	CHECK(up_ring_arm_swap(r, &req) == 0);
	fk_complete_job(&k, 0);
	CHECK(up_ring_poll_armed(r, &res, &status, &got_done) == 0 && got_done);
	k.drain_expired = true;	/* >10s window expiry */
	dreq.seq = ep->seq;
	CHECK(up_ring_drain(r, &dreq, &dres, &status) == 0 && status == -ESTALE);

	up_ring_close(r);
	fk_free(&k);
	free(ep);
}

static int fk_peek_op(void *priv, struct up_ring_peek *peek)
{
	struct fake_kernel *k = priv;
	struct up_ring_peek input = { .seq = k->armed_req.seq };

	k->peeks++;
	CHECK(k->job_phase == 1 && k->job_flavor == 1);
	CHECK(!memcmp(peek, &input, sizeof(input)));
	peek->cold[0] = 1ULL << 2;
	peek->cold[UP_MGLRU_PAGES / 64 - 1] = 1ULL << 63;
	if (k->bad_peek_seq)
		peek->seq++;
	return k->handoff_rc;
}

static int fk_replace_op(void *priv, const struct up_mglru_apply *req)
{
	struct fake_kernel *k = priv;

	k->replaces++;
	CHECK(req->seq == k->armed_req.seq && req->count == k->armed_req.count);
	if (!k->job_phase)
		return -ENOENT;
	if (k->job_phase == 2)
		return -EBUSY;
	if (k->handoff_rc)
		return k->handoff_rc;
	k->armed_req = *req;
	return 0;
}

static void test_direct_file_handoff(void)
{
	struct fake_kernel k;
	struct up_ring_ops ops = {
		.refresh = fk_refresh_op, .resync = fk_resync_op, .check_poll = fk_poll_op,
		.arm = fk_arm_op, .cancel = fk_cancel_op, .priv = &k,
		.peek = fk_peek_op, .replace = fk_replace_op,
		.arm_file_run = fk_arm_file_run,
	};
	struct up_ring_client *r;
	struct up_mglru_apply old = { .count = 2, .slot = { UP_MGLRU_PAGES, UP_MGLRU_PAGES + 1 } };
	struct up_mglru_apply next = { .count = 2, .slot = { UPR_SLOTS - 1, UP_MGLRU_PAGES + 2 } };
	struct up_ring_peek sentinel = { .seq = 77, .cold = { 99 } }, peek = sentinel;
	struct up_mglru_result res;
	struct up_ring_stats stats;
	struct up_ring_sq sq;
	unsigned polls;
	int err, status;
	bool got;

	fk_init(&k);
	k.pages[0] = 0;
	k.pages[1] = UP_MGLRU_PAGES;
	for (unsigned i = 0; i < 4; i++) {
		uint16_t slot = i < 2 ? old.slot[i] : next.slot[i - 2];

		k.live_state[1][slot - UP_MGLRU_PAGES] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
		k.live_pa[slot] = synth_pa(i + 1);
	}
	r = up_ring_open_custom(k.pfd[0], k.cq, k.sq, &ops, &err);
	CHECK(r && !err);
	CHECK(up_ring_refresh(r, NULL) == 0);
	old.seq = next.seq = k.ready;
	CHECK(up_ring_peek(r, &peek) == -EINVAL && up_ring_replace(r, &next) == -EINVAL);
	CHECK(up_ring_arm(r, &old) == 0);
	sq = *k.sq;
	stats = *up_ring_get_stats(r);
	polls = k.polls;
	CHECK(up_ring_peek(r, NULL) == -EINVAL && up_ring_replace(r, NULL) == -EINVAL);
	k.cq->flags = UP_RING_OVERFLOW;
	CHECK(up_ring_peek(r, &peek) == -ENOSPC && up_ring_replace(r, &next) == -ENOSPC);
	k.cq->flags = 0;
	CHECK(!k.peeks && !k.replaces);
	k.handoff_rc = -ESTALE;
	CHECK(up_ring_peek(r, &peek) == -ESTALE && !memcmp(&peek, &sentinel, sizeof(peek)));
	k.handoff_rc = 0;
	k.bad_peek_seq = true;
	CHECK(up_ring_peek(r, &peek) == -EPROTO && !memcmp(&peek, &sentinel, sizeof(peek)));
	k.bad_peek_seq = false;
	CHECK(up_ring_peek(r, &peek) == 0 && peek.seq == old.seq && k.peeks == 3);
	CHECK(peek.cold[0] == (1ULL << 2) && peek.cold[127] == (1ULL << 63));
	for (unsigned i = 0; i < 8; i++) {
		struct up_mglru_apply bad = next;
		int expect = -EINVAL;

		switch (i) {
		case 0: bad.seq++; expect = -ESTALE; break;
		case 1: bad.count--; bad.slot[1] = 0; break;
		case 2: bad.slot[0] = 0; expect = -EOPNOTSUPP; break;
		case 3: bad.slot[0] = UPR_SLOTS; break;
		case 4: bad.slot[1] = bad.slot[0]; break;
		case 5: bad.slot[2] = 1; break;
		case 6: bad.reserved = 1; break;
		case 7: bad.slot[0] = UP_MGLRU_PAGES + 3; break;
		}
		CHECK(up_ring_replace(r, &bad) == expect);
	}
	CHECK(!k.replaces);
	k.handoff_rc = -ESTALE;
	CHECK(up_ring_replace(r, &next) == -ESTALE && !up_ring_is_revoked(r));
	k.handoff_rc = 1;
	CHECK(up_ring_replace(r, &next) == -EPROTO && k.replaces == 2);
	k.handoff_rc = 0;
	CHECK(!memcmp(&k.armed_req, &old, sizeof(old)));
	CHECK(up_ring_replace(r, &next) == 0 && k.replaces == 3);
	CHECK(!memcmp(&k.armed_req, &next, sizeof(next)) && up_ring_is_armed(r));
	CHECK(k.polls == polls && !memcmp(k.sq, &sq, sizeof(sq)) && k.cq->tail == sq.cq_head);
	CHECK(!memcmp(up_ring_get_stats(r), &stats, sizeof(stats)));

	/* DONE bit zero must now retire the last file page. The client must
	 * have saved its own copy of the successful replacement. */
	next.slot[0] = old.slot[0];
	k.next_reclaimed = 1;
	fk_complete_job(&k, 0);
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == 0 && got && !status);
	CHECK(!up_ring_slot_since(r, old.seq, UPR_SLOTS - 1));
	CHECK(up_ring_slot_since(r, old.seq, old.slot[0]) == old.seq);
	CHECK(up_ring_slot_since(r, old.seq, next.slot[1]) == old.seq);

	/* A claim wins after PEEK. Neither a running job nor its queued DONE
	 * may be polled, dropped, cancelled or decoded against the new list. */
	CHECK(up_ring_refresh(r, NULL) == 0);
	old.seq = next.seq = k.ready;
	next.slot[0] = UPR_SLOTS - 1;
	CHECK(up_ring_arm(r, &old) == 0 && up_ring_peek(r, &peek) == 0);
	sq = *k.sq;
	stats = *up_ring_get_stats(r);
	polls = k.polls;
	k.job_phase = 2;
	CHECK(up_ring_replace(r, &next) == -EBUSY);
	fk_complete_job(&k, 0);
	CHECK(up_ring_replace(r, &next) == -ENOENT && up_ring_is_armed(r));
	CHECK(k.polls == polls && !memcmp(k.sq, &sq, sizeof(sq)) && k.cq->tail == sq.cq_head + 1);
	CHECK(!memcmp(up_ring_get_stats(r), &stats, sizeof(stats)));
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == 0 && got && !status);
	CHECK(!up_ring_slot_since(r, old.seq, old.slot[0]));
	CHECK(up_ring_slot_since(r, old.seq, next.slot[0]) == old.seq);
	CHECK(!up_ring_is_armed(r) && k.sq->cq_head == k.cq->tail);
	CHECK(up_ring_refresh(r, NULL) == 0);
	old.seq = k.ready;
	CHECK(up_ring_arm_file_run(r, &old, 1) == 0);
	CHECK(up_ring_peek_run(r, &(struct up_ring_run_peek){ 0 }) == -ENOTTY);
	CHECK(up_ring_replace_run(r, &old, 1) == -ENOTTY);
	CHECK(up_ring_cancel(r, &res, &status) == 0 && status == -ECANCELED);
	up_ring_close(r);
	fk_free(&k);
}

static struct up_ring_client *fk_run_setup(struct fake_kernel *k, struct up_mglru_apply req[4])
{
	struct up_ring_client *r;
	uint32_t n, i;

	fk_init(k);
	k->pages[1] = 128;
	/* 128 ADDs, BEGIN and END leave two CQ slots before u32 wrap. */
	k->cq->tail = k->sq->cq_head = UINT32_MAX - 131U;
	k->cq->sq_head = k->sq->tail = UINT32_MAX - 1U;
	for (i = 0; i < 128; i++) {
		k->live_state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
		k->live_pa[UP_MGLRU_PAGES + i] = synth_pa(i + 1U);
	}
	r = fk_client(k);
	CHECK(up_ring_refresh(r, NULL) == 0 && k->sq->cq_head == UINT32_MAX - 1U);
	for (n = 0; n < 4; n++) {
		req[n] = (struct up_mglru_apply){ .seq = k->ready, .count = 32U - n };
		for (i = 0; i < req[n].count; i++)
			req[n].slot[i] = (uint16_t)(UP_MGLRU_PAGES + n * 32U + i);
	}
	return r;
}

static void test_bg_swap_limits(void)
{
	struct fake_kernel k;
	struct up_ring_client *r;
	struct up_mglru_apply req = { .seq = 1, .count = 1 };
	struct up_mglru_result res;
	int status;
	bool got;

	fk_init(&k);
	for (unsigned i = 0; i < 32; i++) {
		k.live_state[0][i] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE | UP_MGLRU_DIRTY;
		k.live_pa[i] = synth_pa(i + 1);
		req.slot[i] = (uint16_t)i;
	}
	k.live_state[0][31] |= UP_MGLRU_ACTIVE;
	r = fk_client(&k);
	CHECK(up_ring_refresh(r, NULL) == 0);
	req.count = 32;
	CHECK(up_ring_arm_bg_swap(r, &req) == -EINVAL && !k.sq->tail);
	k.live_state[0][31] &= (uint16_t)~UP_MGLRU_ACTIVE;
	CHECK(up_ring_refresh(r, NULL) == 0);
	req.seq = k.ready;
	req.slot[31] = req.slot[0];
	CHECK(up_ring_arm_bg_swap(r, &req) == -EINVAL && !k.sq->tail);
	req.slot[31] = UP_MGLRU_PAGES;
	CHECK(up_ring_arm_bg_swap(r, &req) == -EOPNOTSUPP && !k.sq->tail);
	req.slot[31] = 31;
	CHECK(up_ring_arm_bg_swap(r, &req) == 0);
	CHECK(up_ring_peek(r, &(struct up_ring_peek){ 0 }) == -EOPNOTSUPP);
	CHECK(up_ring_replace(r, &req) == -EOPNOTSUPP);
	k.next_pageout = ~0U;
	k.next_reclaimed = 0x7fffffffU;
	fk_complete_job(&k, 0);
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == 0 && got && status == 0);
	CHECK(res.count == 32 && res.pageout == ~0U && res.reclaimed == 0x7fffffffU);
	CHECK(up_ring_can_drain(r));
	req = (struct up_mglru_apply){ .seq = res.seq, .count = 1, .slot = { 31 } };
	k.swapcache_clean[31] = true;
	CHECK(up_ring_drain(r, &req, &res, &status) == 0 && status == 0);
	CHECK(res.count == 1 && res.reclaimed == 1 && !up_ring_can_drain(r));
	CHECK(up_ring_refresh(r, NULL) == 0);
	req.seq = k.ready;
	CHECK(up_ring_arm_bg_swap(r, &req) == 0);
	CHECK(up_ring_cancel(r, &res, &status) == 0 && status == -ECANCELED);
	CHECK(!up_ring_can_drain(r) && up_ring_get_stats(r)->arm_bg_swaps == 2);
	up_ring_close(r);
	fk_free(&k);
}

static void test_file_run(void)
{
	struct fake_kernel k;
	struct up_mglru_apply req[4], saved;
	struct up_mglru_result res;
	struct up_ring_client *r = fk_run_setup(&k, req);
	uint32_t n;
	int status;
	bool got;

	CHECK(up_ring_arm_file_run(r, req, 0) == -EINVAL);
	CHECK(up_ring_arm_file_run(r, req, 5) == -EINVAL);
	saved = req[3];
	req[3].slot[28] = req[0].slot[31];
	CHECK(up_ring_arm_file_run(r, req, 4) == -EINVAL);
	req[3].slot[28] = req[3].slot[0];
	CHECK(up_ring_arm_file_run(r, req, 4) == -EINVAL);
	req[3].slot[28] = 0;
	CHECK(up_ring_arm_file_run(r, req, 4) == -EOPNOTSUPP);
	req[3].slot[28] = UP_MGLRU_PAGES + 128U;
	CHECK(up_ring_arm_file_run(r, req, 4) == -EINVAL);
	req[3] = saved;
	req[3].slot[29] = 1;
	CHECK(up_ring_arm_file_run(r, req, 4) == -EINVAL);
	req[3] = saved;
	req[3].seq++;
	CHECK(up_ring_arm_file_run(r, req, 4) == -ESTALE);
	req[3] = saved;
	CHECK(k.sq->tail == UINT32_MAX - 1U && up_ring_get_stats(r)->sq_queued == 0);
	CHECK(up_ring_arm_file_run(r, req, 4) == 0);
	CHECK(k.sq->tail == 2 && k.cq->sq_head == 2 && k.run_count == 4);
	CHECK(!memcmp(k.run, req, sizeof(req)));
	CHECK(up_ring_get_stats(r)->arm_file_runs == 1);
	CHECK(up_ring_get_stats(r)->sq_queued == 4);
	memset(k.sq->cmd, 0xff, sizeof(k.sq->cmd));
	memset(req, 0, sizeof(req));
	for (n = 0; n < 4; n++) {
		CHECK(up_ring_is_armed(r) && !up_ring_can_drain(r));
		CHECK(up_ring_arm_file_run(r, req, 1) == -EBUSY);
		CHECK(up_ring_refresh(r, NULL) == -EBUSY);
		CHECK(up_ring_resync(r, NULL) == -EBUSY);
		CHECK(up_ring_poll_armed(r, &res, &status, &got) == 0 && !got);
		fk_finish_run(&k, 0);
		CHECK(up_ring_poll_armed(r, &res, &status, &got) == 0 && got);
		CHECK(status == 0 && res.count == 32U - n && res.seq == k.seq);
		CHECK(res.isolated == (1U << (31U - n)) && res.isolated == res.reclaimed);
		CHECK(!up_ring_slot_unique(r, k.seq, k.run[n].slot[31U - n]));
		CHECK(up_ring_slot_since(r, k.seq, k.run[n].slot[0]) == 1);
	}
	CHECK(!up_ring_is_armed(r) && !up_ring_can_drain(r));
	CHECK(k.sq->cq_head == 2 && up_ring_get_stats(r)->ev_done == 4);
	CHECK(up_ring_refresh(r, NULL) == 0);
	for (n = 0; n < 4; n++) {
		CHECK(up_ring_slot_since(r, k.seq, k.run[n].slot[31U - n]) == k.seq);
		CHECK(up_ring_slot_since(r, k.seq, k.run[n].slot[0]) == 1);
	}
	up_ring_close(r);
	fk_free(&k);
}

static void test_file_run_suffix(void)
{
	struct fake_kernel k;
	struct up_mglru_apply req[4];
	struct up_mglru_result res;
	struct up_ring_client *r = fk_run_setup(&k, req);
	int status;
	bool got;

	k.force_arm_rc = -ENOTTY;
	CHECK(up_ring_arm_file_run(r, req, 4) == -ENOTTY);
	CHECK(!up_ring_is_armed(r) && k.cq->sq_head == k.sq->tail);
	CHECK(up_ring_get_stats(r)->sq_discarded == 4);
	CHECK(up_ring_get_stats(r)->arms == 0 && up_ring_get_stats(r)->resyncs == 1);
	k.force_arm_rc = -ESTALE;
	k.resync_busy = true;
	for (unsigned i = 0; i < 4; i++)
		req[i].seq = k.ready;
	CHECK(up_ring_arm_file_run(r, req, 4) == -ESTALE);
	CHECK(up_ring_enter(r, &res, &status) == -EAGAIN);
	CHECK(up_ring_refresh(r, NULL) == -EAGAIN);
	CHECK(up_ring_sq_enqueue(r, req) == -EAGAIN);
	CHECK(k.sq->tail - k.cq->sq_head == 4 && !up_ring_is_armed(r));
	k.resync_busy = false;
	CHECK(up_ring_refresh(r, NULL) == 0 && up_ring_last_batch_full(r));
	CHECK(k.cq->sq_head == k.sq->tail && up_ring_get_stats(r)->resyncs == 2);
	CHECK(up_ring_get_stats(r)->sq_discarded == 8);
	k.force_arm_rc = 0;
	for (unsigned i = 0; i < 4; i++)
		req[i].seq = k.ready;
	CHECK(up_ring_arm_file_run(r, req, 4) == 0);
	fk_finish_run(&k, 0);
	CHECK(up_ring_cancel(r, &res, &status) == 0 && status == 0 && res.count == 32);
	k.job_phase = 2;
	CHECK(up_ring_cancel(r, &res, &status) == -EBUSY && up_ring_is_armed(r));
	k.job_phase = 1;
	fk_finish_run(&k, 0);
	k.revoked = true;
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == 0 && got && res.count == 31);
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == -ESTALE && !got);
	CHECK(up_ring_is_revoked(r) && up_ring_is_armed(r));
	CHECK(up_ring_cancel(r, &res, &status) == 0 && status == -ECANCELED && res.count == 30);
	CHECK(up_ring_is_armed(r) && !res.reclaimed && !res.isolated);
	CHECK(up_ring_cancel(r, &res, &status) == 0 && status == -ECANCELED && res.count == 29);
	CHECK(!up_ring_is_armed(r) && up_ring_get_stats(r)->cancels == 1);
	up_ring_close(r);
	fk_free(&k);
}

/* Replace all three commands, then just the last two. Each DONE marks
 * its last nomination reclaimed. All other nominations were skipped. */
static void test_run_handoff(void)
{
	struct fake_kernel k;
	struct up_mglru_apply req[4], saved[4];
	struct up_ring_client *r = fk_run_setup(&k, req);
	struct up_ring_run_peek sentinel = { .index = 42 }, peek = sentinel;
	struct up_mglru_result res;
	struct up_ring_stats stats;
	struct up_ring_sq sq;
	unsigned polls;
	int status;
	bool got;

	CHECK(up_ring_peek_run(r, &peek) == -EINVAL && up_ring_replace_run(r, req, 3) == -EINVAL);
	CHECK(up_ring_arm_file_run(r, req, 3) == 0);
	CHECK(up_ring_peek_run(r, NULL) == -EINVAL && up_ring_replace_run(r, NULL, 3) == -EINVAL);
	k.cq->flags = UP_RING_OVERFLOW;
	CHECK(up_ring_peek_run(r, &peek) == -ENOSPC && up_ring_replace_run(r, req, 3) == -ENOSPC);
	k.cq->flags = 0;
	CHECK(!k.peeks && !k.replaces);
	for (k.bad_cursor = 1; k.bad_cursor <= 3; k.bad_cursor++) {
		CHECK(up_ring_peek_run(r, &peek) == -EPROTO);
		CHECK(!memcmp(&peek, &sentinel, sizeof(peek)));
	}
	k.bad_cursor = 0;
	CHECK(up_ring_peek_run(r, &peek) == 0 && !peek.index && peek.batches == 3);
	CHECK(peek.view.seq == k.seq && peek.view.cold[1] == UINT64_MAX);
	/* Move a skipped prefix slot and the actual victim, freeing two
	 * originally nominated slots for a later replacement. */
	req[0].slot[0] = UP_MGLRU_PAGES + 127;
	req[0].slot[31] = UP_MGLRU_PAGES + 126;
	CHECK(up_ring_replace_run(r, req, 3) == 0 && k.replaces == 1);
	CHECK(up_ring_replace_spare(r, req, 3, UP_MGLRU_PAGES + 125) == -EINVAL && !k.spares);
	CHECK(up_ring_cool_run(r, &(struct up_ring_run_cool){ 0 }) == -EINVAL && !k.cools);
	CHECK(!memcmp(req, k.run, 3 * sizeof(*req)));
	fk_finish_run(&k, 0);
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == 0 && got && !status);
	CHECK(!up_ring_slot_since(r, k.seq, req[0].slot[31]));
	CHECK(up_ring_slot_since(r, k.seq, req[0].slot[0]) == k.seq);
	CHECK(up_ring_slot_since(r, k.seq, UP_MGLRU_PAGES + 31) == k.seq);
	sq = *k.sq;
	stats = *up_ring_get_stats(r);
	polls = k.polls;
	CHECK(up_ring_peek_run(r, &peek) == 0 && peek.index == 1 && peek.batches == 3);
	CHECK(!(peek.view.cold[1] >> 62) && (peek.view.cold[0] & 1));
	CHECK(up_ring_replace_run(r, req, 3) == -EINVAL);
	CHECK(up_ring_replace_run(r, req + 2, 1) == -EINVAL);
	CHECK(up_ring_replace_run(r, req + 1, 0) == -EINVAL);
	CHECK(up_ring_replace_run(r, req + 1, UINT32_MAX) == -EINVAL);
	for (unsigned i = 0; i < 9; i++) {
		struct up_mglru_apply bad[2] = { req[1], req[2] };
		int expect = -EINVAL;

		switch (i) {
		case 0: bad[1].slot[1] = req[0].slot[0]; break;
		case 1: bad[1].slot[1] = req[0].slot[31]; break;
		case 2: bad[1].slot[1] = req[1].slot[0]; break;
		case 3: bad[1].slot[1] = req[2].slot[0]; break;
		case 4: bad[1].seq++; expect = -ESTALE; break;
		case 5: bad[1].slot[0] = 1; expect = -EOPNOTSUPP; break;
		case 6: bad[1].slot[--bad[1].count] = 0; break;
		case 7: bad[1].slot[30] = 1; break;
		case 8: bad[1].reserved = 1; break;
		}
		CHECK(up_ring_replace_run(r, bad, 2) == expect);
	}
	CHECK(k.replaces == 1);
	req[1].slot[30] = UP_MGLRU_PAGES;
	req[2].slot[29] = UP_MGLRU_PAGES + 31;
	memcpy(saved, req, sizeof(saved));
	CHECK(up_ring_replace_run(r, req + 1, 2) == 0 && k.replaces == 2);
	CHECK(!memcmp(k.run, saved, 3 * sizeof(*saved)));
	CHECK(k.polls == polls && !memcmp(&sq, k.sq, sizeof(sq)) && k.cq->tail == sq.cq_head);
	CHECK(!memcmp(&stats, up_ring_get_stats(r), sizeof(stats)));
	memset(req, 0, sizeof(req));
	for (unsigned i = 1; i < 3; i++) {
		if (i == 2) {
			/* No cold candidates. Skip replacement and settle the
			 * last accepted command in its updated order. */
			k.no_cold = true;
			CHECK(up_ring_peek_run(r, &peek) == 0 && peek.index == 2 && peek.batches == 3);
			CHECK(!peek.view.cold[0] && !peek.view.cold[1]);
		}
		fk_finish_run(&k, 0);
		CHECK(up_ring_poll_armed(r, &res, &status, &got) == 0 && got && !status);
		CHECK(!up_ring_slot_since(r, k.seq, saved[i].slot[31 - i]));
		CHECK(up_ring_slot_since(r, k.seq, UP_MGLRU_PAGES + 32 * i + 31 - i) == k.seq);
	}
	CHECK(!up_ring_is_armed(r) && k.replaces == 2 && up_ring_get_stats(r)->ev_done == 3);
	up_ring_close(r);
	fk_free(&k);
}

static void test_run_handoff_race(void)
{
	struct fake_kernel k;
	struct up_mglru_apply req[4], alt[4];
	struct up_ring_client *r = fk_run_setup(&k, req);
	struct up_ring_run_peek peek, prev;
	struct up_mglru_result res;
	struct up_ring_stats stats;
	struct up_ring_sq sq;
	unsigned polls;
	int status;
	bool got;

	CHECK(up_ring_arm_file_run(r, req, 4) == 0);
	memcpy(alt, req, sizeof(alt));
	for (unsigned i = 0; i < 4; i++) {
		alt[i].slot[0] = req[i].slot[31 - i];
		alt[i].slot[31 - i] = req[i].slot[0];
	}
	CHECK(up_ring_peek_run(r, &peek) == 0 && !peek.index && peek.batches == 4);
	CHECK(up_ring_replace_run(r, alt, 4) == 0);
	fk_finish_run(&k, 0);
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == 0 && got && !status);
	for (unsigned i = 1; i < 4; i++) {
		int expected = i == 3 ? -ENOENT : -EBUSY;

		sq = *k.sq;
		stats = *up_ring_get_stats(r);
		polls = k.polls;
		CHECK(up_ring_peek_run(r, &peek) == 0 && peek.index == i && peek.batches == 4);
		prev = peek;
		k.handoff_rc = -ESTALE;
		CHECK(up_ring_replace_run(r, req + i, 4 - i) == -ESTALE && !up_ring_is_revoked(r));
		k.handoff_rc = 1;
		CHECK(up_ring_replace_run(r, req + i, 4 - i) == -EPROTO);
		k.handoff_rc = 0;
		k.job_phase = 2;
		CHECK(up_ring_replace_run(r, req + i, 4 - i) == -EBUSY);
		k.job_phase = 1;
		fk_finish_run(&k, 0);
		CHECK(up_ring_replace_run(r, req + i, 4 - i) == expected);
		CHECK(up_ring_peek_run(r, &peek) == expected && !memcmp(&prev, &peek, sizeof(peek)));
		CHECK(k.polls == polls && !memcmp(&sq, k.sq, sizeof(sq)) && k.cq->tail == sq.cq_head + 1);
		CHECK(!memcmp(&stats, up_ring_get_stats(r), sizeof(stats)) && up_ring_is_armed(r));
		CHECK(up_ring_poll_armed(r, &res, &status, &got) == 0 && got && !status);
		CHECK(!up_ring_slot_since(r, k.seq, alt[i].slot[31 - i]));
		CHECK(up_ring_slot_since(r, k.seq, req[i].slot[31 - i]) == k.seq);
	}
	CHECK(!up_ring_is_armed(r) && k.sq->cq_head == k.cq->tail);
	CHECK(!memcmp(alt, k.run, sizeof(alt)));
	up_ring_close(r);
	fk_free(&k);
}

static void test_trim_suffix(unsigned last, bool race)
{
	struct fake_kernel k;
	struct up_mglru_apply req[4], next[2];
	struct up_ring_client *r = fk_run_setup(&k, req);
	struct up_ring_run_peek peek;
	struct up_mglru_result res;
	struct up_ring_event *e;
	struct up_ring_sq sq;
	uint32_t head, accepted = race ? 32 : last;
	int status;
	bool got;

	for (unsigned n = 1; n < 3; n++) {
		for (unsigned i = req[n].count; i < 32; i++)
			req[n].slot[i] = UP_MGLRU_PAGES + 32 * n + i;
		req[n].count = 32;
	}
	CHECK(up_ring_arm_file_run(r, req, 3) == 0);
	fk_finish_run(&k, 0);
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == 0 && got && !status);
	CHECK(up_ring_peek_run(r, &peek) == 0 && peek.index == 1 && peek.batches == 3);
	sq = *k.sq;
	next[0] = req[1];
	next[1] = (struct up_mglru_apply){ .seq = k.seq, .count = last };
	for (unsigned i = 0; i < last; i++)
		next[1].slot[i] = UP_MGLRU_PAGES + 96 + i;
	if (last < 32)
		CHECK(up_ring_replace_run(r, next, 2) == -EINVAL);
	CHECK(up_ring_replace_trim(r, next, 1) == -EINVAL);
	for (unsigned i = 0; i < 7; i++) {
		struct up_mglru_apply bad[2] = { next[0], next[1] };
		int expect = -EINVAL;

		switch (i) {
		case 0: bad[0].slot[--bad[0].count] = 0; break;
		case 1: bad[1].count = 0; memset(bad[1].slot, 0, sizeof(bad[1].slot)); break;
		case 2: bad[1].count = 33; break;
		case 3: bad[1].slot[0] = req[0].slot[0]; break;
		case 4: bad[1].slot[0] = bad[0].slot[0]; break;
		case 5: bad[1].seq++; expect = -ESTALE; break;
		case 6: bad[1].count = 1; bad[1].slot[1] = 1; break;
		}
		CHECK(up_ring_replace_trim(r, bad, 2) == expect);
	}
	CHECK(!k.trims && !k.replaces);
	if (race) {
		k.handoff_rc = -ESTALE;
		CHECK(up_ring_replace_trim(r, next, 2) == -ESTALE);
		k.handoff_rc = 0;
		fk_finish_run(&k, 0);
		CHECK(up_ring_replace_trim(r, next, 2) == -EBUSY);
		CHECK(!memcmp(req, k.run, 3 * sizeof(*req)));
	} else {
		CHECK(up_ring_replace_trim(r, next, 2) == 0 && k.trims == 1);
		CHECK(up_ring_cool_run(r, &(struct up_ring_run_cool){ 0 }) == -EINVAL && !k.cools);
		CHECK(!memcmp(k.run + 1, next, sizeof(next)));
		fk_finish_run(&k, 0);
	}
	CHECK(!memcmp(k.sq, &sq, sizeof(sq)) && !k.replaces);
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == 0 && got && !status && res.count == 32);
	if (!race && last < 32)
		CHECK(up_ring_replace_trim(r, next + 1, 1) == -EINVAL && k.trims == 1);
	fk_finish_run(&k, 0);
	head = k.sq->cq_head;
	e = &k.cq->event[head & (UP_RING_CQ_SIZE - 1)];
	CHECK(e->done.count == accepted);
	/* A stale completion count or mask must not consume the final DONE. */
	if (accepted < 32) {
		e->done.count = 32;
		CHECK(up_ring_poll_armed(r, &res, &status, &got) == -EPROTO && !got);
		e->done.count = accepted;
		e->done.isolated |= 1U << accepted;
		CHECK(up_ring_poll_armed(r, &res, &status, &got) == -EPROTO && !got);
		e->done.isolated = e->done.reclaimed;
		CHECK(k.sq->cq_head == head && up_ring_is_armed(r));
	}
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == 0 && got && !status);
	CHECK(res.count == accepted && res.reclaimed == (1U << (accepted - 1)));
	CHECK(!up_ring_slot_since(r, k.seq, k.run[2].slot[accepted - 1]));
	CHECK(up_ring_slot_since(r, k.seq, race ? next[1].slot[last - 1] : req[2].slot[31]) == k.seq);
	CHECK(!up_ring_is_armed(r) && up_ring_get_stats(r)->ev_done == 3);
	up_ring_close(r);
	fk_free(&k);
}

static void test_cool_run(void)
{
	struct fake_kernel k;
	struct up_ring_client *r;
	struct up_mglru_apply req[3];
	struct up_ring_run_peek peek;
	struct up_ring_run_cool sentinel = { .seq = 999, .marked = { 17 } };
	struct up_mglru_result res;
	int status;
	bool got;

	fk_init(&k);
	k.pages[1] = 127;
	k.cool_fixture = true;
	for (unsigned i = 0; i < k.pages[1]; i++) {
		k.live_state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
		k.live_pa[UP_MGLRU_PAGES + i] = synth_pa(i + 1);
	}
	r = fk_client(&k);
	for (unsigned which = 0; which <= 12; which++) {
		struct up_ring_run_cool out = sentinel;
		struct up_ring_sq sq;
		unsigned calls = k.cools, polls;
		int expected = !which ? 0 : which == 9 ? -EFAULT : which == 11 ? -EBUSY : -EPROTO;

		if (which == 12) {
			k.pages[1] = UP_MGLRU_PAGES;
			k.live_state[1][UP_MGLRU_PAGES - 1] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
			k.live_pa[UPR_SLOTS - 1] = synth_pa(UP_MGLRU_PAGES);
			expected = 0;
		}
		CHECK(up_ring_refresh(r, NULL) == 0);
		for (unsigned n = 0; n < 3; n++) {
			req[n] = (struct up_mglru_apply){ .seq = k.seq, .count = 32 };
			for (unsigned i = 0; i < 32; i++)
				req[n].slot[i] = UP_MGLRU_PAGES + n * 32 + i;
		}
		CHECK(up_ring_arm_file_run(r, req, 3) == 0);
		CHECK(up_ring_cool_run(r, &out) == -EINVAL && k.cools == calls);
		if (!which) {
			CHECK(!up_ring_peek_run(r, &peek));
			CHECK(!up_ring_replace_run(r, req, 3));
		}
		fk_finish_run(&k, 0);
		CHECK(!up_ring_poll_armed(r, &res, &status, &got) && got && !status);
		CHECK(!up_ring_peek_run(r, &peek) && peek.index == 1);
		req[1].slot[31] = UP_MGLRU_PAGES + 96;
		k.handoff_rc = -ESTALE;
		CHECK(up_ring_replace_run(r, req + 1, 2) == -ESTALE);
		CHECK(up_ring_cool_run(r, &out) == -EINVAL && k.cools == calls);
		k.handoff_rc = 0;
		CHECK(!up_ring_replace_run(r, req + 1, 2));
		sq = *k.sq;
		polls = k.polls;
		k.bad_cursor = which == 12 ? 8 : which;
		if (which == 11)
			k.job_phase = 2;
		CHECK(up_ring_cool_run(r, NULL) == -EINVAL);
		CHECK(up_ring_cool_run(r, &out) == expected && k.cools == calls + 1);
		if (expected)
			CHECK(!memcmp(&out, &sentinel, sizeof(out)));
		else {
			CHECK(out.seq == k.seq && out.index == 1 && out.batches == 3);
			CHECK(out.marked[0] == (UINT64_C(1) << 63) && out.marked[1] == (UINT64_C(1) << 62));
			CHECK((out.marked[127] >> 63) == (which == 12));
		}
		CHECK(up_ring_cool_run(r, &out) == -EALREADY && k.cools == calls + 1);
		CHECK(!memcmp(k.sq, &sq, sizeof(sq)) && k.polls == polls);
		k.bad_cursor = 0;
		k.job_phase = 1;
		fk_finish_run(&k, 0);
		CHECK(!up_ring_poll_armed(r, &res, &status, &got) && got && !status);
		CHECK(!up_ring_slot_since(r, k.seq, req[1].slot[31]));
		CHECK(up_ring_slot_since(r, k.seq, UP_MGLRU_PAGES + 63));
		CHECK(!up_ring_peek_run(r, &peek) && !up_ring_replace_run(r, req + 2, 1));
		CHECK(up_ring_cool_run(r, &out) == -EINVAL && k.cools == calls + 1);
		CHECK(!up_ring_cancel(r, &res, &status) && status == -ECANCELED);
		CHECK(!up_ring_is_armed(r));
	}
	up_ring_close(r);
	fk_free(&k);
}

static void test_spare_unavailable(void)
{
	struct fake_kernel k;
	struct up_ring_ops ops = {
		.refresh = fk_refresh_op, .check_poll = fk_poll_op, .priv = &k,
		.arm_file_run = fk_arm_file_run, .peek_run = fk_peek_run,
		.replace_run = fk_replace_run, .cancel = fk_cancel_op,
	};
	struct up_mglru_apply req = { .count = 32 };
	struct up_ring_client *r;
	struct up_ring_run_peek peek;
	struct up_mglru_result res;
	int status, err;

	fk_init(&k);
	k.pages[1] = 128;
	for (unsigned i = 0; i <= 32; i++) {
		k.live_state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
		k.live_pa[UP_MGLRU_PAGES + i] = synth_pa(i + 1);
		if (i < 32)
			req.slot[i] = UP_MGLRU_PAGES + i;
	}
	k.live_state[1][33] = UP_MGLRU_PRESENT;
	r = up_ring_open_custom(k.pfd[0], k.cq, k.sq, &ops, &err);
	CHECK(r && !err && !up_ring_refresh(r, NULL));
	req.seq = k.ready;
	CHECK(!up_ring_arm_file_run(r, &req, 1) && !up_ring_peek_run(r, &peek));
	CHECK(up_ring_replace_spare(r, &req, 1, UP_MGLRU_PAGES + 34) == -EINVAL);
	CHECK(up_ring_replace_spare(r, &req, 1, UP_MGLRU_PAGES + 33) == -EINVAL);
	CHECK(up_ring_replace_spare(r, &req, 1, UP_MGLRU_PAGES + 32) == -ENOTTY);
	CHECK(!k.replaces && up_ring_is_armed(r));
	CHECK(!up_ring_cancel(r, &res, &status) && status == -ECANCELED && !res.spare_slot);
	up_ring_close(r);
	fk_free(&k);
}

enum spare_case {
	SPARE_PRIMARY, SPARE_RECLAIM, SPARE_HOT, SPARE_SKIP, SPARE_RENEW,
	SPARE_DROP, SPARE_TRIM, SPARE_RACE, SPARE_REVOKE, SPARE_CANCEL, SPARE_EXPIRE,
};

static void test_file_spare(enum spare_case which)
{
	struct fake_kernel k;
	struct up_mglru_apply req[4], alt;
	struct up_ring_client *r = fk_run_setup(&k, req);
	struct up_ring_run_peek peek;
	struct up_mglru_result res;
	struct up_ring_event *e;
	uint16_t spare = UP_MGLRU_PAGES + 63, newer = UP_MGLRU_PAGES + 127;
	uint16_t primary = UP_MGLRU_PAGES + 64, used = 0;
	uint32_t head, bit = 1U << 31;
	int status, code = 0;
	bool got;

	req[1].slot[req[1].count++] = spare;
	CHECK(!up_ring_arm_file_run(r, req, 2));
	CHECK(!up_ring_peek_run(r, &peek) && !peek.index);
	/* The old final page becomes a spare outside the new lists. */
	req[1].slot[31] = primary;
	CHECK(up_ring_replace_spare(r, req, 2, 0) == -EINVAL);
	CHECK(up_ring_replace_spare(r, req, 2, 1) == -EOPNOTSUPP);
	CHECK(up_ring_replace_spare(r, req, 2, UP_MGLRU_PAGES + 128) == -EINVAL);
	CHECK(up_ring_replace_spare(r, req, 2, UINT16_MAX) == -EINVAL);
	CHECK(up_ring_replace_spare(r, req, 2, primary) == -EINVAL);
	CHECK(up_ring_replace_spare(r, req, 2, req[0].slot[0]) == -EINVAL);
	CHECK(up_ring_replace_spare(r, req, 1, spare) == -EINVAL);
	req[1].slot[--req[1].count] = 0;
	CHECK(up_ring_replace_spare(r, req, 2, spare) == -EINVAL && !k.spares);
	req[1].slot[req[1].count++] = primary;
	CHECK(!up_ring_replace_spare(r, req, 2, spare) && k.spares == 1 && k.spare_slot == spare);
	CHECK(up_ring_cool_run(r, &(struct up_ring_run_cool){ 0 }) == -EINVAL && !k.cools);
	fk_finish_run(&k, 0);
	head = k.sq->cq_head;
	e = &k.cq->event[head & (UP_RING_CQ_SIZE - 1)];
	e->spare_slot = spare;
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == -EPROTO && !got);
	CHECK(k.sq->cq_head == head && up_ring_slot_since(r, k.seq, req[0].slot[31]));
	e->spare_slot = 0;
	CHECK(!up_ring_poll_armed(r, &res, &status, &got) && got && !status && !res.spare_slot);
	CHECK(!up_ring_slot_since(r, k.seq, req[0].slot[31]));
	CHECK(!up_ring_peek_run(r, &peek) && peek.index == 1);
	CHECK(up_ring_replace_spare(r, req + 1, 1, req[0].slot[0]) == -EINVAL);
	CHECK(up_ring_replace_spare(r, req + 1, 1, req[0].slot[31]) == -EINVAL && k.spares == 1);

	alt = req[1];
	alt.slot[31] = UP_MGLRU_PAGES + 65;
	switch (which) {
	case SPARE_RENEW:
		CHECK(!up_ring_replace_spare(r, &alt, 1, newer) && k.spare_slot == newer);
		primary = alt.slot[31];
		used = newer;
		break;
	case SPARE_DROP:
		CHECK(!up_ring_replace_run(r, &alt, 1) && !k.spare_slot);
		primary = alt.slot[31];
		break;
	case SPARE_TRIM:
		alt.slot[--alt.count] = 0;
		CHECK(!up_ring_replace_trim(r, &alt, 1) && !k.spare_slot);
		primary = alt.slot[30];
		bit = 1U << 30;
		break;
	case SPARE_RACE:
		k.handoff_rc = -ESTALE;
		CHECK(up_ring_replace_run(r, &alt, 1) == -ESTALE && !up_ring_is_revoked(r));
		k.handoff_rc = 1;
		CHECK(up_ring_replace_spare(r, &alt, 1, newer) == -EPROTO);
		k.handoff_rc = 0;
		k.job_phase = 2;
		CHECK(up_ring_replace_spare(r, &alt, 1, newer) == -EBUSY);
		CHECK(up_ring_cancel(r, &res, &status) == -EBUSY);
		CHECK(up_ring_is_armed(r) && k.spare_slot == spare);
		used = spare;
		break;
	case SPARE_REVOKE:
		k.revoked = true;
		CHECK(up_ring_poll_armed(r, &res, &status, &got) == -ESTALE && !got);
		CHECK(up_ring_is_revoked(r) && up_ring_is_armed(r));
		used = spare;
		break;
	case SPARE_CANCEL:
		CHECK(!up_ring_cancel(r, &res, &status) && status == -ECANCELED && !res.spare_slot);
		CHECK(!up_ring_is_armed(r) && up_ring_slot_since(r, k.seq, spare));
		goto next_run;
	case SPARE_EXPIRE:
		code = -ETIMEDOUT;
		break;
	case SPARE_PRIMARY:
		break;
	default:
		used = spare;
		break;
	}

	fk_finish_run(&k, code);
	head = k.sq->cq_head;
	e = &k.cq->event[head & (UP_RING_CQ_SIZE - 1)];
	if (which == SPARE_RACE)
		CHECK(up_ring_replace_spare(r, &alt, 1, newer) == -ENOENT);
	if (!code) {
		e->done.isolated |= 1;
		e->done.reclaimed |= 1;
	}
	/* Reject forged, superseded or expired spare headers before
	 * accounting even the ordinary positions of a completion. */
	e->spare_slot = k.spare_slot == spare && !code ? newer : spare;
	CHECK(up_ring_cancel(r, &res, &status) == -EPROTO && up_ring_is_armed(r));
	CHECK(k.sq->cq_head == head);
	if (which != SPARE_REVOKE)
		CHECK(up_ring_slot_since(r, k.seq, req[1].slot[0]) == k.seq);
	e->spare_slot = used;
	if (which == SPARE_HOT || which == SPARE_SKIP) {
		e->done.isolated = e->done.reclaimed = 1;
		if (which == SPARE_HOT)
			e->done.recent = bit;
	}
	if (which == SPARE_RACE || which == SPARE_REVOKE)
		CHECK(!up_ring_cancel(r, &res, &status) && !up_ring_get_stats(r)->cancels);
	else
		CHECK(!up_ring_poll_armed(r, &res, &status, &got) && got);
	CHECK(status == code && !up_ring_is_armed(r) && res.spare_slot == used);
	CHECK(res.recent == (which == SPARE_HOT ? bit : 0));
	CHECK(res.reclaimed == (code ? 0 : (which == SPARE_HOT || which == SPARE_SKIP ? 1U : bit | 1U)));
	CHECK(k.sq->cq_head == k.cq->tail && up_ring_get_stats(r)->ev_done == 2);
	if (which == SPARE_REVOKE)
		goto done;
	CHECK(!!up_ring_slot_since(r, k.seq, req[1].slot[0]) == !!code);
	CHECK(!up_ring_slot_since(r, k.seq, primary) == (!used && !code));
	CHECK(!up_ring_slot_since(r, k.seq, spare) == (used == spare && (res.reclaimed & bit)));
	CHECK(!up_ring_slot_since(r, k.seq, newer) == (used == newer));
	if (primary != req[1].slot[31])
		CHECK(up_ring_slot_since(r, k.seq, req[1].slot[31]));

next_run:
	/* A fresh run on the same fd must again treat that word as reserved. */
	CHECK(!up_ring_refresh(r, NULL));
	req[0].seq = k.seq;
	CHECK(!up_ring_arm_file_run(r, req, 1));
	fk_finish_run(&k, 0);
	e = &k.cq->event[k.sq->cq_head & (UP_RING_CQ_SIZE - 1)];
	e->reserved = spare;
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == -EPROTO && !got);
	e->reserved = 0;
	CHECK(!up_ring_poll_armed(r, &res, &status, &got) && got && !status && !res.spare_slot);
done:
	up_ring_close(r);
	fk_free(&k);
}

/* Slots 1..32 form a full batch. Use 0 or 33 as the alternate. */
static struct up_ring_client *fk_swap_setup(struct fake_kernel *k, struct up_mglru_apply *req)
{
	struct up_ring_client *r;

	fk_init(k);
	k->pages[0] = 34;
	k->cq->tail = k->sq->cq_head = UINT32_MAX - 36;
	k->cq->sq_head = k->sq->tail = UINT32_MAX;
	for (uint16_t i = 0; i < k->pages[0]; i++) {
		k->live_state[0][i] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE | UP_MGLRU_DIRTY;
		k->live_pa[i] = synth_pa(i + 7);
	}
	*req = (struct up_mglru_apply){ .seq = 1, .count = UP_MGLRU_BATCH };
	for (uint16_t i = 0; i < req->count; i++)
		req->slot[i] = i + 1;
	r = fk_client(k);
	CHECK(up_ring_arm_swap_spare(r, req, 0) == -EAGAIN && !k->swap_spares);
	CHECK(!up_ring_refresh(r, NULL) && k->sq->cq_head == UINT32_MAX);
	return r;
}

static void test_swap_spare_inputs(void)
{
	struct fake_kernel k;
	struct up_mglru_apply req, bad;
	struct up_ring_client *r = fk_swap_setup(&k, &req);
	uint16_t good = k.live_state[0][0];
	uint16_t invalid[] = { UP_MGLRU_PRESENT, UP_MGLRU_ELIGIBLE, good | UP_MGLRU_YOUNG,
			       good | UP_MGLRU_SWAPPED, good | UP_MGLRU_UNSUPPORTED,
			       good | UP_MGLRU_WRITEBACK };
	struct up_ring_ops ops = { .priv = &k, .arm_swap = fk_arm_swap_op };

	CHECK(up_ring_arm_swap_spare(r, NULL, 0) == -EINVAL);
	CHECK(up_ring_arm_swap_spare(r, &req, 1) == -EINVAL);
	CHECK(up_ring_arm_swap_spare(r, &req, 32) == -EINVAL);
	CHECK(up_ring_arm_swap_spare(r, &req, 34) == -EINVAL);
	CHECK(up_ring_arm_swap_spare(r, &req, UP_MGLRU_PAGES) == -EINVAL);
	CHECK(up_ring_arm_swap_spare(r, &req, UP_RING_ANON_SPARE) == -EINVAL);
	bad = req;
	bad.slot[31] = bad.slot[0];
	CHECK(up_ring_arm_swap_spare(r, &bad, 0) == -EINVAL);
	bad.slot[31] = UP_MGLRU_PAGES;
	CHECK(up_ring_arm_swap_spare(r, &bad, 0) == -EOPNOTSUPP);
	bad.slot[31] = 0;
	bad.count--;
	CHECK(up_ring_arm_swap_spare(r, &bad, 0) == -EINVAL);
	bad = req;
	bad.reserved++;
	CHECK(up_ring_arm_swap_spare(r, &bad, 0) == -EINVAL);
	for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
		for (unsigned j = 0; j <= 32; j += 16) {
			k.live_state[0][j] = invalid[i];
			CHECK(!up_ring_refresh(r, NULL));
			req.seq = k.ready;
			CHECK(up_ring_arm_swap_spare(r, &req, 0) == -EINVAL);
			k.live_state[0][j] = good;
		}
	}
	/* A queued inventory must be consumed before checking the sequence. */
	CHECK(!fk_refresh_op(&k));
	CHECK(up_ring_arm_swap_spare(r, &req, 0) == -ESTALE);
	req.seq = k.ready;
	CHECK(!k.swap_spares && k.sq->tail == UINT32_MAX && !up_ring_is_armed(r));
	CHECK(!up_ring_sq_enqueue(r, &req));
	CHECK(up_ring_arm_swap_spare(r, &req, 0) == -EBUSY && !k.swap_spares);
	CHECK(!up_ring_resync(r, NULL));
	up_ring_close(r);
	r = up_ring_open_custom(k.pfd[0], k.cq, k.sq, &ops, NULL);
	CHECK(r && up_ring_arm_swap_spare(r, &req, 0) == -ENOTTY);
	CHECK(!k.job_phase && k.sq->tail == k.cq->sq_head);
	up_ring_close(r);
	fk_free(&k);
}

static void test_swap_spare_drain(bool switched, uint16_t spare)
{
	struct fake_kernel k;
	struct up_mglru_apply req, sub = { .seq = 1, .count = 1 };
	struct up_ring_client *r = fk_swap_setup(&k, &req);
	struct up_mglru_result res;
	const uint32_t last = 1U << 31;
	uint16_t active = switched ? spare : 32, unused = switched ? 32 : spare, slot;
	int status;
	bool got;

	k.swap_switch = switched;
	k.swap_immediate = true;
	k.next_isolated = k.next_pageout = last | 3U;
	k.next_reclaimed = 1;
	CHECK(!up_ring_arm_swap_spare(r, &req, spare));
	CHECK(k.sq->tail == 0 && !k.cq->tail && up_ring_is_armed(r));
	CHECK(k.swap_tag == (UP_RING_ANON_SPARE | spare));
	CHECK(!up_ring_can_drain(r) && up_ring_arm_swap(r, &req) == -EBUSY);
	CHECK(up_ring_arm_swap_spare(r, &req, spare) == -EBUSY);
	CHECK(up_ring_get_stats(r)->arm_swap_spares == 1 && !up_ring_get_stats(r)->arm_swaps);
	memset(&req, 0xff, sizeof(req));
	memset(k.sq->cmd, 0xff, sizeof(k.sq->cmd));
	CHECK(!up_ring_cancel(r, &res, &status) && !status && !up_ring_get_stats(r)->cancels);
	CHECK(res.spare_slot == (switched ? k.swap_tag : 0) && res.pageout == (last | 3U));
	CHECK(up_ring_can_drain(r) && res.reclaimed == 1 && !up_ring_slot_since(r, 1, 1));
	CHECK(up_ring_slot_since(r, 1, active) && up_ring_slot_since(r, 1, unused));
	sub.slot[0] = unused;
	CHECK(up_ring_drain(r, &sub, &res, &status) == -EINVAL);
	sub.slot[0] = 1;
	CHECK(up_ring_drain(r, &sub, &res, &status) == -EINVAL);
	sub.slot[0] = active;
	sub.seq++;
	CHECK(up_ring_drain(r, &sub, &res, &status) == -ESTALE);
	sub.seq--;
	sub.count = 2;
	sub.slot[1] = active;
	CHECK(up_ring_drain(r, &sub, &res, &status) == -EINVAL);
	CHECK(up_ring_can_drain(r) && k.sq->tail == 0 && k.drain_avail);
	/* Bit 31 at ARM is bit 0 here. Only this DRAIN slot is freed. */
	sub.slot[1] = 2;
	k.swapcache_clean[active] = true;
	CHECK(!up_ring_drain(r, &sub, &res, &status) && !status && !res.spare_slot);
	CHECK(res.reclaimed == 1 && !up_ring_can_drain(r) && !k.drain_avail);
	CHECK(!up_ring_slot_since(r, 1, active) && up_ring_slot_since(r, 1, unused));
	CHECK(up_ring_lookup_pa(r, k.live_pa[active], &slot) == -ENOENT);
	CHECK(!up_ring_lookup_pa(r, k.live_pa[unused], &slot) && slot == unused);
	CHECK(!up_ring_refresh(r, NULL));
	CHECK(up_ring_slot_since(r, 2, active) == 2 && up_ring_slot_since(r, 2, unused) == 1);

	/* Ordinary ARM_SWAP on the same ring still forbids the tagged word. */
	sub.seq = k.ready;
	CHECK(!up_ring_arm_swap(r, &sub));
	fk_complete_job(&k, 0);
	struct up_ring_event *e = &k.cq->event[k.sq->cq_head & (UP_RING_CQ_SIZE - 1)];
	e->spare_slot = UP_RING_ANON_SPARE | spare;
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == -EPROTO && !got);
	e->spare_slot = 0;
	CHECK(!up_ring_poll_armed(r, &res, &status, &got) && got && !status);
	CHECK(up_ring_can_drain(r) && !res.spare_slot);
	up_ring_close(r);
	fk_free(&k);
}

static void test_swap_spare_staged_drain(void)
{
	struct fake_kernel k;
	struct up_mglru_apply req, bad = { .seq = 1, .count = 1, .slot = { 32 } };
	struct up_mglru_apply valid = { .seq = 1, .count = 2, .slot = { 0, 2 } };
	struct up_ring_client *r = fk_swap_setup(&k, &req);
	struct up_mglru_result res;
	int status;
	bool got;

	k.swap_switch = true;
	k.next_isolated = k.next_pageout = (1U << 31) | 6;
	k.next_reclaimed = 0;
	CHECK(!up_ring_arm_swap_spare(r, &req, 0));
	fk_complete_job(&k, 0);
	CHECK(!up_ring_poll_armed(r, &res, &status, &got) && got && !status);
	CHECK(res.spare_slot == UP_RING_ANON_SPARE && up_ring_can_drain(r));
	/* Wrapper rejects before staging. Raw SQ submissions instead need
	 * a real, empty error DONE to advance both heads. */
	CHECK(up_ring_drain(r, &bad, &res, &status) == -EINVAL);
	CHECK(!k.sq->tail && !k.cq->sq_head && up_ring_can_drain(r));
	CHECK(!up_ring_sq_enqueue(r, &bad));
	CHECK(!up_ring_drain_enter(r, &res, &status) && status == -EINVAL);
	CHECK(res.count == 1 && !res.isolated && !res.reclaimed && !res.spare_slot);
	CHECK(k.cq->sq_head == 1 && k.sq->cq_head == 1 && k.drain_avail && up_ring_can_drain(r));
	CHECK(up_ring_slot_since(r, 1, 32) && up_ring_slot_since(r, 1, 0));
	bad.count = 2;
	bad.slot[0] = bad.slot[1] = 0;
	CHECK(!up_ring_sq_enqueue(r, &bad));
	CHECK(!up_ring_drain_enter(r, &res, &status) && status == -EINVAL);
	CHECK(k.cq->sq_head == 2 && k.sq->cq_head == 2 && up_ring_can_drain(r));
	/* Reorder the subset and omit slot 3. Only the valid request consumes
	 * the receipt. DRAIN bit 0 belongs to slot 0, formerly ARM bit 31. */
	k.swapcache_clean[0] = true;
	CHECK(!up_ring_drain(r, &valid, &res, &status) && !status && res.reclaimed == 1);
	CHECK(!up_ring_can_drain(r) && !k.drain_avail && !up_ring_slot_since(r, 1, 0));
	CHECK(up_ring_slot_since(r, 1, 32) && up_ring_slot_since(r, 1, 2));
	CHECK(!up_ring_get_stats(r)->resyncs && up_ring_get_stats(r)->drains == 3);

	/* A rejected receipt whose generation changed cannot be reused. */
	CHECK(!up_ring_refresh(r, NULL));
	req.seq = valid.seq = k.ready;
	CHECK(!up_ring_arm_swap_spare(r, &req, 0));
	fk_complete_job(&k, 0);
	CHECK(!up_ring_poll_armed(r, &res, &status, &got) && got && !status);
	k.generation++;
	CHECK(!up_ring_sq_enqueue(r, &valid));
	CHECK(!up_ring_drain_enter(r, &res, &status) && status == -ESTALE);
	CHECK(!up_ring_can_drain(r) && !up_ring_is_revoked(r) && !up_ring_refresh(r, NULL));

	/* Model a broken peer crediting the displaced primary. Reject the
	 * result before changing PA history. Require a resync for recovery. */
	req.seq = bad.seq = k.ready;
	CHECK(!up_ring_arm_swap_spare(r, &req, 0));
	fk_complete_job(&k, 0);
	CHECK(!up_ring_poll_armed(r, &res, &status, &got) && got && !status);
	CHECK(!k.drain_slot_ok[32] && k.drain_slot_ok[0]);
	k.drain_slot_ok[32] = k.swapcache_clean[32] = true;
	bad.count = 1;
	bad.slot[0] = 32;
	CHECK(!up_ring_sq_enqueue(r, &bad));
	CHECK(up_ring_drain_enter(r, &res, &status) == -EPROTO);
	CHECK(up_ring_slot_since(r, req.seq, 32) && !up_ring_can_drain(r));
	CHECK(up_ring_sq_enqueue(r, &req) == -EAGAIN);
	CHECK(!up_ring_refresh(r, NULL) && up_ring_last_batch_full(r));
	CHECK(k.cq->sq_head == k.sq->tail && k.sq->cq_head == k.cq->tail);
	req.seq = k.ready;
	CHECK(!up_ring_arm_swap_spare(r, &req, 0));
	CHECK(!up_ring_cancel(r, &res, &status) && status == -ECANCELED);
	up_ring_close(r);
	fk_free(&k);
}

static void test_swap_spare_protocol(void)
{
	struct fake_kernel k;
	struct up_mglru_apply req;
	struct up_ring_client *r = fk_swap_setup(&k, &req);
	struct up_mglru_result res = { .seq = 42 };
	struct up_ring_event *e, good;
	const uint32_t last = 1U << 31;
	uint32_t head;
	uint16_t slot;
	int status = 42;
	bool got;

	k.swap_switch = true;
	k.next_reclaimed = k.next_isolated = last | 1;
	CHECK(!up_ring_arm_swap_spare(r, &req, 33));
	CHECK(!up_ring_poll_armed(r, &res, &status, &got) && !got);
	CHECK(up_ring_peek(r, &(struct up_ring_peek){ 0 }) == -EOPNOTSUPP);
	CHECK(up_ring_replace_spare(r, &req, 1, UP_MGLRU_PAGES) == -EOPNOTSUPP);
	fk_complete_job(&k, 0);
	head = k.sq->cq_head;
	e = &k.cq->event[head & (UP_RING_CQ_SIZE - 1)];
	good = *e;
	for (unsigned i = 0; i < 15; i++) {
		*e = good;
		switch (i) {
		case 0: e->spare_slot = 33; break;
		case 1: e->spare_slot = UP_RING_ANON_SPARE; break;
		case 2: e->spare_slot = UP_RING_ANON_SPARE | 32; break;
		case 3: e->spare_slot = UP_MGLRU_PAGES + 33; break;
		case 4: e->spare_slot = UINT16_MAX; break;
		case 5: e->slot++; break;
		case 6: e->state++; break;
		case 7: e->done.status = -ECANCELED; break;
		case 8: e->done.status = -ETIMEDOUT; e->spare_slot = 0; break;
		case 9: e->done.count--; break;
		case 10: e->done.recent = last; break;
		case 11: e->done.pageout = 2; break;
		case 12: e->seq++; break;
		case 13: e->op = UP_RING_BEGIN; break;
		case 14: k.cq->tail++; break;
		}
		CHECK(up_ring_poll_armed(r, &res, &status, &got) == -EPROTO && !got);
		CHECK(up_ring_is_armed(r) && !up_ring_can_drain(r) && k.sq->cq_head == head);
		CHECK(res.seq == 42 && status == 42 && !up_ring_get_stats(r)->ev_done);
		CHECK(up_ring_slot_since(r, 1, 1) && up_ring_slot_since(r, 1, 33));
	}
	k.cq->tail--;
	*e = good;
	CHECK(!up_ring_poll_armed(r, &res, &status, &got) && got && !status);
	CHECK(res.spare_slot == (UP_RING_ANON_SPARE | 33) && res.reclaimed == (last | 1));
	CHECK(!up_ring_slot_since(r, 1, 33) && !up_ring_slot_since(r, 1, 1));
	CHECK(up_ring_lookup_pa(r, k.live_pa[33], &slot) == -ENOENT);
	CHECK(!up_ring_lookup_pa(r, k.live_pa[32], &slot) && slot == 32);
	CHECK(!up_ring_can_drain(r) && !up_ring_is_armed(r));

	/* The next spare is zero. A hot alternate is skipped after switching,
	 * and a delayed tag from the previous ARM must be rejected. */
	CHECK(!up_ring_refresh(r, NULL));
	req.seq = k.ready;
	CHECK(!up_ring_arm_swap_spare(r, &req, 0));
	k.next_reclaimed = k.next_isolated = 0;
	k.next_recent = last;
	fk_complete_job(&k, 0);
	e = &k.cq->event[k.sq->cq_head & (UP_RING_CQ_SIZE - 1)];
	e->spare_slot = good.spare_slot;
	CHECK(up_ring_cancel(r, &res, &status) == -EPROTO);
	e->spare_slot = UP_RING_ANON_SPARE;
	CHECK(!up_ring_cancel(r, &res, &status) && !status && res.spare_slot == UP_RING_ANON_SPARE);
	CHECK(res.recent == last && !res.isolated && !up_ring_can_drain(r));
	CHECK(up_ring_slot_since(r, 2, 0) && up_ring_slot_since(r, 2, 32));

	CHECK(!up_ring_refresh(r, NULL));
	req.seq = k.ready;
	CHECK(!up_ring_arm_swap_spare(r, &req, 0));
	fk_complete_job(&k, -ESTALE);
	e = &k.cq->event[k.sq->cq_head & (UP_RING_CQ_SIZE - 1)];
	e->spare_slot = UP_RING_ANON_SPARE;
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == -EPROTO && !got);
	e->spare_slot = 0;
	CHECK(!up_ring_poll_armed(r, &res, &status, &got) && got && status == -ESTALE);
	CHECK(!res.spare_slot && !res.recent && !up_ring_can_drain(r) && !up_ring_is_revoked(r));
	up_ring_close(r);
	fk_free(&k);
}

static void test_swap_spare_ack(void)
{
	struct fake_kernel k;
	struct up_mglru_apply req;
	struct up_ring_client *r = fk_swap_setup(&k, &req);
	struct up_mglru_result res;
	int status;
	bool got;

	/* A definite rejection can leave an SQ entry awaiting RESYNC. */
	k.force_arm_rc = -ENOTTY;
	k.resync_busy = true;
	CHECK(up_ring_arm_swap_spare(r, &req, 0) == -ENOTTY && !up_ring_is_armed(r));
	CHECK(up_ring_enter(r, &res, &status) == -EAGAIN);
	CHECK(up_ring_arm_swap_spare(r, &req, 0) == -EAGAIN);
	CHECK(up_ring_arm_swap(r, &req) == -EBUSY && !k.job_phase);
	CHECK(up_ring_refresh(r, NULL) == -EAGAIN && k.swap_spares == 1);
	k.resync_busy = false;
	CHECK(!up_ring_refresh(r, NULL) && up_ring_get_stats(r)->sq_discarded == 1);
	req.seq = k.ready;

	/* The issuer saw an error, but SQ advanced and DONE is already queued. */
	k.force_arm_rc = 0;
	k.swap_ack_rc = -EIO;
	k.swap_immediate = k.swap_switch = true;
	CHECK(up_ring_arm_swap_spare(r, &req, 0) == -EPROTO && up_ring_is_armed(r));
	CHECK(up_ring_arm_swap_spare(r, &req, 0) == -EBUSY && k.swap_spares == 2);
	CHECK(up_ring_resync(r, NULL) == -EBUSY && up_ring_get_stats(r)->resyncs == 1);
	CHECK(!up_ring_cancel(r, &res, &status) && !status && res.spare_slot == UP_RING_ANON_SPARE);
	CHECK(!up_ring_slot_since(r, req.seq, 0) && up_ring_slot_since(r, req.seq, 32));
	CHECK(!up_ring_get_stats(r)->cancels && !up_ring_is_armed(r));

	/* A false positive ACK must not expose the posted command to ENTER. */
	CHECK(!up_ring_refresh(r, NULL));
	req.seq = k.ready;
	k.swap_ack_rc = 0;
	k.bad_ack = true;
	k.swap_immediate = false;
	CHECK(up_ring_arm_swap_spare(r, &req, 0) == -EPROTO && up_ring_is_armed(r));
	CHECK(up_ring_enter(r, &res, &status) == -EBUSY);
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == -EPROTO && !got);
	k.cq->sq_head = k.sq->tail;
	k.job_phase = 2;
	CHECK(up_ring_cancel(r, &res, &status) == -EBUSY && up_ring_is_armed(r));
	k.revoked = true;
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == -ESTALE && !got);
	k.job_phase = 1;
	CHECK(!up_ring_cancel(r, &res, &status) && status == -ECANCELED && !res.spare_slot);
	CHECK(!up_ring_is_armed(r) && !up_ring_can_drain(r));
	CHECK(up_ring_arm_swap_spare(r, &req, 0) == -ESTALE);
	up_ring_close(r);
	fk_free(&k);
}

static struct up_ring_client *fk_pair_setup(struct fake_kernel *k, struct up_mglru_apply req[2])
{
	struct up_ring_client *r;
	const struct up_ring_swap_file none = { 0 };

	fk_init(k);
	k->pages[0] = 33;
	k->pages[1] = 33;
	/* Both SQ publication and the joint completion cross u32 wrap. */
	k->cq->tail = k->sq->cq_head = UINT32_MAX - 68U;
	k->cq->sq_head = k->sq->tail = UINT32_MAX;
	for (unsigned t = 0; t < 2; t++) {
		req[t] = (struct up_mglru_apply){ .seq = 1, .count = UP_MGLRU_BATCH };
		for (unsigned i = 0; i < k->pages[t]; i++) {
			uint16_t slot = t * UP_MGLRU_PAGES + i;

			k->live_state[t][i] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;
			k->live_pa[slot] = synth_pa(slot);
			if (i < UP_MGLRU_BATCH)
				req[t].slot[i] = t ? slot : slot + 1;
		}
	}
	r = fk_client(k);
	CHECK(up_ring_arm_swap_file(r, req, &none) == -EAGAIN);
	CHECK(!up_ring_refresh(r, NULL) && k->sq->cq_head == UINT32_MAX);
	return r;
}

static void test_pair_inputs(void)
{
	struct fake_kernel k;
	struct up_mglru_apply req[2], bad[2];
	struct up_ring_client *r = fk_pair_setup(&k, req);
	struct up_ring_swap_file opts = { 0 };
	struct up_ring_ops ops = { .priv = &k, .arm_swap = fk_arm_swap_op };
	struct up_mglru_result res;
	int status;

	CHECK(up_ring_arm_swap_file(r, req, NULL) == -EINVAL);
	CHECK(up_ring_arm_swap_file(r, NULL, &opts) == -EINVAL);
	opts.flags = 2;
	CHECK(up_ring_arm_swap_file(r, req, &opts) == -EINVAL);
	opts.flags = 0;
	opts.slot = 1;
	CHECK(up_ring_arm_swap_file(r, req, &opts) == -EINVAL);
	opts.flags = UP_RING_SWAP_FILE_SPARE;
	CHECK(up_ring_arm_swap_file(r, req, &opts) == -EINVAL);
	opts.slot = 1U << 16;
	CHECK(up_ring_arm_swap_file(r, req, &opts) == -EINVAL);
	opts.slot = 0;
	opts.reserved = 1;
	CHECK(up_ring_arm_swap_file(r, req, &opts) == -EINVAL);
	opts.reserved = 0;
	const uint32_t invalid[] = { 1, UP_MGLRU_PAGES - 1, UP_MGLRU_PAGES,
				     UP_MGLRU_PAGES + 31, UP_MGLRU_PAGES + 33, UPR_SLOTS,
				     UP_RING_ANON_SPARE, (1U << 16) + UP_MGLRU_PAGES + 32 };
	for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
		opts.file_spare = invalid[i];
		CHECK(up_ring_arm_swap_file(r, req, &opts) == -EINVAL);
	}
	opts.file_spare = UP_MGLRU_PAGES + 32;
	memcpy(bad, req, sizeof(bad));
	bad[1].slot[--bad[1].count] = 0;
	CHECK(up_ring_arm_swap_file(r, bad, &opts) == -EINVAL);
	k.live_state[1][32] |= UP_MGLRU_YOUNG;
	CHECK(!up_ring_refresh(r, NULL));
	req[0].seq = req[1].seq = k.ready;
	CHECK(up_ring_arm_swap_file(r, req, &opts) == -EINVAL);
	k.live_state[1][32] = UP_MGLRU_PRESENT;
	CHECK(!up_ring_refresh(r, NULL));
	req[0].seq = req[1].seq = k.ready;
	CHECK(up_ring_arm_swap_file(r, req, &opts) == -EINVAL);
	opts.file_spare = 0;
	for (unsigned t = 0; t < 2; t++) {
		memcpy(bad, req, sizeof(bad));
		bad[t].seq++;
		CHECK(up_ring_arm_swap_file(r, bad, &opts) == -ESTALE);
		bad[t] = req[t];
		bad[t].slot[1] = bad[t].slot[0];
		CHECK(up_ring_arm_swap_file(r, bad, &opts) == -EINVAL);
		bad[t].slot[1] = req[1 - t].slot[1];
		CHECK(up_ring_arm_swap_file(r, bad, &opts) == -EOPNOTSUPP);
		bad[t] = req[t];
		bad[t].count = 0;
		CHECK(up_ring_arm_swap_file(r, bad, &opts) == -EINVAL);
		bad[t].count = UP_MGLRU_BATCH + 1;
		CHECK(up_ring_arm_swap_file(r, bad, &opts) == -EINVAL);
		k.live_state[t][1] |= UP_MGLRU_YOUNG;
		CHECK(!up_ring_refresh(r, NULL));
		req[0].seq = req[1].seq = k.ready;
		CHECK(up_ring_arm_swap_file(r, req, &opts) == -EINVAL);
		k.live_state[t][1] = UP_MGLRU_PRESENT;
		CHECK(!up_ring_refresh(r, NULL));
		req[0].seq = req[1].seq = k.ready;
		CHECK(up_ring_arm_swap_file(r, req, &opts) == -EINVAL);
		k.live_state[t][1] |= UP_MGLRU_ELIGIBLE;
		CHECK(!up_ring_refresh(r, NULL));
		req[0].seq = req[1].seq = k.ready;
	}
	for (unsigned t = 0; t < 2; t++)
		req[t] = (struct up_mglru_apply){ .seq = k.ready, .count = 1,
					       .slot = { t * UP_MGLRU_PAGES } };
	CHECK(up_ring_arm_swap_file(r, req, &opts) == -EINVAL);
	CHECK(!k.swap_files && k.sq->tail == UINT32_MAX && !up_ring_get_stats(r)->sq_queued);
	opts.flags = 0;
	CHECK(!up_ring_arm_swap_file(r, req, &opts));
	CHECK(!up_ring_cancel(r, &res, &status) && status == -ECANCELED && res.count == 1);
	CHECK(up_ring_is_armed(r) && !up_ring_can_drain(r));
	CHECK(!up_ring_cancel(r, &res, &status) && status == -ECANCELED && res.count == 1);
	CHECK(!up_ring_is_armed(r) && up_ring_get_stats(r)->cancels == 1);
	up_ring_close(r);
	r = up_ring_open_custom(k.pfd[0], k.cq, k.sq, &ops, NULL);
	CHECK(r && up_ring_arm_swap_file(r, req, &opts) == -ENOTTY);
	CHECK(!k.job_phase && k.sq->tail == k.cq->sq_head);
	up_ring_close(r);
	fk_free(&k);
}

static void test_pair_prefix(unsigned freed)
{
	struct fake_kernel k;
	struct up_mglru_apply req[2];
	struct up_ring_client *r = fk_pair_setup(&k, req);
	struct up_ring_swap_file opts = { .flags = UP_RING_SWAP_FILE_SPARE };
	struct up_mglru_result res;
	unsigned prefix = UP_MGLRU_BATCH - freed;
	int status;
	bool got;

	k.swap_switch = k.swap_immediate = true;
	k.next_reclaimed = freed == 32 ? UINT32_MAX : (1U << freed) - 1U;
	k.file_count = prefix;
	k.file_reclaimed = prefix ? 1U << (prefix - 1) : 0;
	CHECK(!up_ring_arm_swap_file(r, req, &opts));
	CHECK(k.cq->tail == 1 && k.cq->sq_head == 1 && k.sq->tail == 1);
	CHECK(up_ring_get_stats(r)->arm_swap_files == 1 && up_ring_get_stats(r)->sq_queued == 2);
	CHECK(!k.swap_spares && !up_ring_get_stats(r)->arm_file_runs);
	CHECK(up_ring_peek_run(r, &(struct up_ring_run_peek){ 0 }) == -EOPNOTSUPP);
	CHECK(up_ring_arm_swap_spare(r, req, 0) == -EBUSY);
	memset(req, 0xff, sizeof(req));
	memset(k.sq->cmd, 0xff, sizeof(k.sq->cmd));
	CHECK(!up_ring_poll_armed(r, &res, &status, &got) && got && !status);
	CHECK(res.count == 32 && res.reclaimed == k.next_reclaimed && res.spare_slot == UP_RING_ANON_SPARE);
	CHECK(!k.sq->cq_head && up_ring_is_armed(r) && !up_ring_can_drain(r));
	CHECK(up_ring_slot_since(r, 1, 32) && !!up_ring_slot_since(r, 1, 0) == (freed != 32));
	CHECK(up_ring_refresh(r, NULL) == -EBUSY && up_ring_resync(r, NULL) == -EBUSY);
	CHECK(!up_ring_cancel(r, &res, &status) && !status && !up_ring_get_stats(r)->cancels);
	CHECK(!res.spare_slot && !res.pageout && res.count == prefix && res.reclaimed == k.file_reclaimed);
	CHECK(k.sq->cq_head == 1 && !up_ring_is_armed(r) && !up_ring_can_drain(r));
	CHECK(up_ring_get_stats(r)->ev_done == 2);
	for (unsigned i = 0; i < 32; i++)
		CHECK(!up_ring_slot_since(r, 1, UP_MGLRU_PAGES + i) == (i + 1 == prefix));
	up_ring_close(r);
	fk_free(&k);
}

static void test_pair_protocol(void)
{
	struct fake_kernel k;
	struct up_mglru_apply req[2];
	struct up_ring_client *r = fk_pair_setup(&k, req);
	const struct up_ring_swap_file none = { 0 };
	struct up_ring_event *anon, *file, a, f;
	struct up_mglru_result res = { .seq = 77 };
	int status = 77;
	bool got;

	req[1].count = 8;
	memset(req[1].slot + 8, 0, 24 * sizeof(req[1].slot[0]));
	CHECK(!up_ring_arm_swap_file(r, req, &none));
	CHECK(!up_ring_poll_armed(r, &res, &status, &got) && !got);
	k.next_reclaimed = (1U << 28) - 1U; /* max file prefix is four */
	k.file_count = 3; /* smaller goal */
	k.file_reclaimed = 2;
	fk_complete_job(&k, 0);
	anon = &k.cq->event[UP_RING_CQ_SIZE - 1U];
	file = &k.cq->event[0];
	a = *anon;
	f = *file;
	for (unsigned i = 0; i < 23; i++) {
		*anon = a;
		*file = f;
		k.cq->tail = 1;
		switch (i) {
		case 0: k.cq->tail--; break; /* a single published DONE */
		case 1: k.cq->tail++; break;
		case 2: anon->state = 0; break;
		case 3: anon->slot++; break;
		case 4: anon->done.count = 0; break;
		case 5: anon->spare_slot = UP_RING_ANON_SPARE; break;
		case 6: file->op = UP_RING_END; break;
		case 7: file->seq++; break;
		case 8: file->slot--; break;
		case 9: file->state++; break;
		case 10: file->done.pageout = 2; break;
		case 11: file->spare_slot = UP_MGLRU_PAGES; break;
		case 12: file->done.count = 5; break;
		case 13: file->done.count = 0; break; /* nonempty masks */
		case 14: file->done.count = UP_MGLRU_BATCH + 1; break;
		case 15: file->done.recent = 8; break;
		case 16: file->done.status = -ESTALE; break;
		case 17: file->done.status = -ESTALE;
			 file->done.reclaimed = file->done.isolated = 0; break; /* short error */
		case 18: anon->done.status = -EAGAIN;
			 anon->done.isolated = anon->done.reclaimed = 0; break;
		case 19: anon->done.status = -ECANCELED;
			 file->done.status = -ETIMEDOUT;
			 anon->done.isolated = anon->done.reclaimed = 0;
			 file->done.isolated = file->done.reclaimed = 0;
			 file->done.count = 8; break;
		case 20: anon->done.reclaimed = 0; file->done.count = 9; break;
		case 21: anon->done.status = file->done.status = -EAGAIN;
			 file->done.isolated = file->done.reclaimed = 0;
			 file->done.count = 8; break;
		case 22: file->done.count = 8; file->done.status = -EAGAIN; break;
		}
		CHECK(up_ring_poll_armed(r, &res, &status, &got) == -EPROTO && !got);
		CHECK(up_ring_is_armed(r) && !up_ring_can_drain(r) && k.sq->cq_head == UINT32_MAX);
		CHECK(res.seq == 77 && status == 77 && !up_ring_get_stats(r)->ev_done);
		CHECK(up_ring_slot_since(r, 1, 1) && up_ring_slot_since(r, 1, UP_MGLRU_PAGES + 1));
	}
	*anon = a;
	*file = f;
	CHECK(!up_ring_poll_armed(r, &res, &status, &got) && got && !status);
	CHECK(!up_ring_slot_since(r, 1, 1) && up_ring_is_armed(r));
	/* A peer may reuse the first CQ slot now, but never change the
	 * second. Even another valid subset differs from the joint DONE. */
	memset(anon, 0xff, sizeof(*anon));
	file->done.isolated = file->done.reclaimed = 1;
	CHECK(up_ring_cancel(r, &res, &status) == -EPROTO && up_ring_is_armed(r));
	CHECK(!k.sq->cq_head && up_ring_slot_since(r, 1, UP_MGLRU_PAGES));
	*file = f;
	k.cq->tail--;
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == -EPROTO && !got);
	k.cq->tail++;
	CHECK(!up_ring_poll_armed(r, &res, &status, &got) && got && !status);
	CHECK(res.count == 3 && res.reclaimed == 2 && !up_ring_is_armed(r));
	CHECK(!up_ring_slot_since(r, 1, UP_MGLRU_PAGES + 1));
	up_ring_close(r);
	fk_free(&k);
}

static void test_pair_drain(int file_error, bool switched)
{
	struct fake_kernel k;
	struct up_mglru_apply req[2], sub = { .seq = 1, .count = 1 };
	struct up_ring_client *r = fk_pair_setup(&k, req);
	struct up_ring_swap_file opts = { .flags = UP_RING_SWAP_FILE_SPARE,
					  .file_spare = UP_MGLRU_PAGES + 32 };
	struct up_ring_event *file = &k.cq->event[0];
	struct up_mglru_result res;
	const uint32_t last = 1U << 31;
	uint16_t effective = switched ? 0 : 32, other = switched ? 32 : 0;
	int status;
	bool got;

	k.next_isolated = k.next_pageout = UINT32_MAX;
	k.next_reclaimed = 1;
	k.file_count = 31; /* pageout alone does not reduce the file budget */
	k.file_reclaimed = 4;
	k.file_status = file_error;
	k.swap_switch = switched;
	k.swap_immediate = true;
	CHECK(!up_ring_arm_swap_file(r, req, &opts));
	/* A short prefix or file error forbids a switch even when the
	 * submission had a reserve. Neither error can consume the first DONE. */
	file->spare_slot = opts.file_spare;
	CHECK(up_ring_cancel(r, &res, &status) == -EPROTO && k.sq->cq_head == UINT32_MAX);
	CHECK(!up_ring_get_stats(r)->ev_done && up_ring_slot_since(r, 1, 1));
	file->spare_slot = 0;
	CHECK(!up_ring_cancel(r, &res, &status) && !status && (res.pageout & last));
	CHECK(res.spare_slot == (switched ? UP_RING_ANON_SPARE : 0));
	CHECK(!up_ring_can_drain(r) && up_ring_is_armed(r));
	sub.slot[0] = effective;
	CHECK(up_ring_drain(r, &sub, &res, &status) == -EBUSY);
	CHECK(!up_ring_poll_armed(r, &res, &status, &got) && got && status == file_error);
	CHECK(res.count == (file_error ? 32U : 31U) && !res.spare_slot && !res.pageout);
	CHECK(res.reclaimed == (file_error ? 0U : 4U));
	CHECK(up_ring_slot_since(r, 1, opts.file_spare) && up_ring_slot_since(r, 1, req[1].slot[31]));
	CHECK(!up_ring_slot_since(r, 1, 1) && up_ring_slot_since(r, 1, effective));
	CHECK(!up_ring_is_revoked(r) && up_ring_can_drain(r) && !up_ring_is_armed(r));
	sub.slot[0] = other;
	CHECK(up_ring_drain(r, &sub, &res, &status) == -EINVAL);
	sub.slot[0] = UP_MGLRU_PAGES;
	CHECK(up_ring_drain(r, &sub, &res, &status) == -EOPNOTSUPP);
	sub.slot[0] = 1;
	CHECK(up_ring_drain(r, &sub, &res, &status) == -EINVAL);
	sub.slot[0] = effective;
	k.swapcache_clean[effective] = true;
	CHECK(!up_ring_drain(r, &sub, &res, &status) && !status && res.reclaimed == 1);
	CHECK(!up_ring_slot_since(r, 1, effective) && up_ring_slot_since(r, 1, other));
	CHECK(!up_ring_can_drain(r) && up_ring_get_stats(r)->ev_done == 3);
	up_ring_close(r);
	fk_free(&k);
}

static void test_pair_spares(bool has_anon, bool anon_switch, bool file_switch, bool hot)
{
	struct fake_kernel k;
	struct up_mglru_apply req[2], drain = { .seq = 1, .count = 1 };
	struct up_ring_client *r = fk_pair_setup(&k, req);
	const struct up_ring_swap_file opts = {
		.flags = has_anon ? UP_RING_SWAP_FILE_SPARE : 0,
		.file_spare = UP_MGLRU_PAGES,
	};
	struct up_ring_event *anon = &k.cq->event[UP_RING_CQ_SIZE - 1], *file = &k.cq->event[0];
	struct up_mglru_result res;
	const uint32_t last = 1U << 31;
	uint16_t effective = anon_switch ? 0 : 32, other = anon_switch ? 32 : 0;
	uint16_t file_slot = file_switch ? opts.file_spare : req[1].slot[31];
	uint16_t untouched = file_switch ? req[1].slot[31] : opts.file_spare, slot;
	int status;
	bool got;

	/* The spare file offset and optional anon alternate both have offset
	 * zero. Their wire tags and PA identities must remain independent. */
	req[1].slot[0] = UP_MGLRU_PAGES + 32;
	k.swap_switch = anon_switch;
	k.file_switch = file_switch;
	k.next_isolated = k.next_pageout = last;
	k.next_reclaimed = 0;
	k.file_count = UP_MGLRU_BATCH;
	k.file_reclaimed = hot ? 0 : last;
	k.file_recent = hot ? last : 0;
	CHECK(!up_ring_arm_swap_file(r, req, &opts));
	CHECK(k.paired_file_spare == opts.file_spare && k.swap_tag == (has_anon ? UP_RING_ANON_SPARE : 0));
	fk_complete_job(&k, 0);
	anon->spare_slot = opts.file_spare;
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == -EPROTO && !got);
	anon->spare_slot = anon_switch ? UP_RING_ANON_SPARE : 0;
	file->spare_slot = UP_RING_ANON_SPARE;
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == -EPROTO && !got);
	file->spare_slot = opts.file_spare + 1;
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == -EPROTO && !got);
	CHECK(k.sq->cq_head == UINT32_MAX && !up_ring_can_drain(r));
	file->spare_slot = file_switch ? opts.file_spare : 0;
	CHECK(!up_ring_poll_armed(r, &res, &status, &got) && got && !status);
	CHECK(res.pageout == last && res.spare_slot == (anon_switch ? UP_RING_ANON_SPARE : 0));
	CHECK(!up_ring_can_drain(r) && up_ring_slot_since(r, 1, file_slot));
	CHECK(!up_ring_cancel(r, &res, &status) && !status && res.count == 32);
	CHECK(res.spare_slot == (file_switch ? opts.file_spare : 0));
	CHECK(res.reclaimed == k.file_reclaimed && res.recent == k.file_recent && !res.pageout);
	CHECK(up_ring_can_drain(r) && up_ring_slot_since(r, 1, untouched));
	CHECK(!!up_ring_slot_since(r, 1, file_slot) == hot);
	CHECK(up_ring_lookup_pa(r, k.live_pa[file_slot], &slot) == (hot ? 0 : -ENOENT));
	CHECK(up_ring_slot_since(r, 1, effective) && up_ring_slot_since(r, 1, other));
	drain.slot[0] = file_slot;
	CHECK(up_ring_drain(r, &drain, &res, &status) == -EOPNOTSUPP);
	drain.slot[0] = other;
	CHECK(up_ring_drain(r, &drain, &res, &status) == -EINVAL);
	drain.slot[0] = effective;
	k.swapcache_clean[effective] = true;
	CHECK(!up_ring_drain(r, &drain, &res, &status) && !status && res.reclaimed == 1);
	CHECK(!up_ring_slot_since(r, 1, effective) && up_ring_slot_since(r, 1, other));
	CHECK(!!up_ring_slot_since(r, 1, file_slot) == hot && up_ring_slot_since(r, 1, untouched));

	/* Reuse the same fd with both reserves disabled. */
	CHECK(!up_ring_refresh(r, NULL));
	req[0].seq = req[1].seq = k.ready;
	CHECK(!up_ring_arm_swap_file(r, req, &(struct up_ring_swap_file){ 0 }));
	fk_complete_job(&k, 0);
	file = &k.cq->event[(k.sq->cq_head + 1U) & (UP_RING_CQ_SIZE - 1)];
	file->spare_slot = opts.file_spare;
	CHECK(up_ring_cancel(r, &res, &status) == -EPROTO && up_ring_is_armed(r));
	file->spare_slot = 0;
	CHECK(!up_ring_cancel(r, &res, &status) && !status && !res.spare_slot);
	CHECK(!up_ring_cancel(r, &res, &status) && !status && !res.spare_slot);
	up_ring_close(r);
	fk_free(&k);
}

static void test_pair_ack(void)
{
	struct fake_kernel k;
	struct up_mglru_apply req[2];
	struct up_ring_client *r = fk_pair_setup(&k, req);
	struct up_ring_swap_file none = { 0 };
	struct up_mglru_result res;
	int status;
	bool got;

	k.force_arm_rc = -ENOTTY;
	k.resync_busy = true;
	CHECK(up_ring_arm_swap_file(r, req, &none) == -ENOTTY && !up_ring_is_armed(r));
	CHECK(up_ring_enter(r, &res, &status) == -EAGAIN && !up_ring_get_stats(r)->enters);
	CHECK(up_ring_arm_swap_file(r, req, &none) == -EAGAIN && k.swap_files == 1);
	k.resync_busy = false;
	k.force_arm_rc = 0;
	CHECK(!up_ring_refresh(r, NULL) && up_ring_get_stats(r)->sq_discarded == 2);
	req[0].seq = req[1].seq = k.ready;
	k.swap_ack_rc = -EIO;
	k.swap_immediate = true;
	CHECK(up_ring_arm_swap_file(r, req, &none) == -EPROTO && up_ring_is_armed(r));
	CHECK(up_ring_arm_swap(r, req) == -EBUSY && up_ring_resync(r, NULL) == -EBUSY);
	CHECK(!up_ring_cancel(r, &res, &status) && !status && res.count == 32);
	CHECK(!up_ring_cancel(r, &res, &status) && !status && !res.count && !up_ring_is_armed(r));
	CHECK(!up_ring_get_stats(r)->cancels);

	CHECK(!up_ring_refresh(r, NULL));
	req[0] = (struct up_mglru_apply){ .seq = k.ready, .count = 1 };
	req[1].seq = k.ready;
	k.swap_ack_rc = 0;
	k.swap_immediate = false;
	k.bad_ack = true;
	CHECK(up_ring_arm_swap_file(r, req, &none) == -EPROTO && up_ring_is_armed(r));
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == -EPROTO && !got);
	CHECK(up_ring_refresh(r, NULL) == -EBUSY && up_ring_enter(r, &res, &status) == -EBUSY);
	k.cq->sq_head = k.sq->tail;
	k.job_phase = 2;
	CHECK(up_ring_cancel(r, &res, &status) == -EBUSY && up_ring_is_armed(r));
	k.revoked = true;
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == -ESTALE && !got);
	k.job_phase = 1;
	CHECK(!up_ring_cancel(r, &res, &status) && status == -ECANCELED && res.count == 1);
	CHECK(up_ring_is_armed(r) && !up_ring_can_drain(r));
	CHECK(!up_ring_poll_armed(r, &res, &status, &got) && got && status == -ECANCELED);
	CHECK(res.count == 32 && !up_ring_is_armed(r) && !up_ring_can_drain(r));
	CHECK(up_ring_can_drain(r) == false && up_ring_get_stats(r)->cancels == 1);
	up_ring_close(r);
	fk_free(&k);
}

static void test_file_run_protocol(void)
{
	struct fake_kernel k;
	struct up_mglru_apply req[4];
	struct up_mglru_result res;
	struct up_ring_client *r = fk_run_setup(&k, req);
	struct up_ring_event *e, good;
	uint32_t head;
	int status;
	bool got;

	CHECK(up_ring_arm_file_run(r, req, 1) == 0);
	CHECK(up_ring_peek(r, &(struct up_ring_peek){ 0 }) == -EOPNOTSUPP);
	CHECK(up_ring_replace(r, req) == -EOPNOTSUPP);
	fk_finish_run(&k, -ETIMEDOUT);
	head = k.sq->cq_head;
	e = &k.cq->event[head & (UP_RING_CQ_SIZE - 1U)];
	good = *e;
	for (unsigned i = 0; i < 10; i++) {
		*e = good;
		switch (i) {
		case 0: e->slot = 1; break;
		case 1: e->state = 0; break;
		case 2: e->seq++; break;
		case 3: e->done.count--; break;
		case 4: e->done.reclaimed = 1; break;
		case 5: e->done.recent = 1; break;
		case 6: e->done.isolated = 1; break;
		case 7: e->op = UP_RING_BEGIN; break;
		case 8: e->done.status = 0; e->done.pageout = e->done.isolated = 1; break;
		case 9: k.cq->tail++; break;
		}
		CHECK(up_ring_poll_armed(r, &res, &status, &got) == -EPROTO && !got);
		CHECK(k.sq->cq_head == head && up_ring_is_armed(r));
	}
	k.cq->tail--;
	*e = good;
	CHECK(up_ring_poll_armed(r, &res, &status, &got) == 0 && got);
	CHECK(status == -ETIMEDOUT && !up_ring_is_armed(r));
	CHECK(up_ring_refresh(r, NULL) == 0);
	req[0].seq = k.ready;
	k.bad_ack = true;
	CHECK(up_ring_arm_file_run(r, req, 1) == -EPROTO && up_ring_is_armed(r));
	CHECK(up_ring_peek_run(r, &(struct up_ring_run_peek){ 0 }) == -EPROTO);
	CHECK(up_ring_replace_run(r, req, 1) == -EPROTO);
	CHECK(up_ring_resync(r, NULL) == -EBUSY);
	up_ring_close(r);
	fk_free(&k);
}

int main(void)
{
	test_initial_full_and_delta_epoch();
	test_select_wakeup_empty_cq_and_revoke();
	test_apply_enter_done_and_estale();
	test_reclaim_delta_variants();
	test_overflow_discards_cq_sq_and_resyncs();
	test_wraparound_and_protocol_bounds();
	test_timer_loop_and_pa_stress();
	test_arm_cancel_and_attach();
	test_direct_file_handoff();
	test_armed_revoke_cancel_and_running_ebusy();
	test_arm_swap_bg_and_drain();
	test_swap_spare_inputs();
	test_swap_spare_drain(false, 0);
	test_swap_spare_drain(true, 0);
	test_swap_spare_drain(true, 33);
	test_swap_spare_staged_drain();
	test_swap_spare_protocol();
	test_swap_spare_ack();
	test_pair_inputs();
	for (unsigned freed = 0; freed <= UP_MGLRU_BATCH; freed++)
		test_pair_prefix(freed);
	test_pair_protocol();
	test_pair_drain(0, true);
	test_pair_drain(-ESTALE, true);
	test_pair_drain(-EAGAIN, false);
	test_pair_spares(false, false, true, false);
	for (unsigned i = 0; i < 4; i++)
		test_pair_spares(true, i & 1, i & 2, false);
	test_pair_spares(true, true, true, true);
	test_pair_ack();
	test_bg_swap_limits();
	test_file_run();
	test_file_run_suffix();
	test_run_handoff();
	test_run_handoff_race();
	test_trim_suffix(1, false);
	test_trim_suffix(31, false);
	test_trim_suffix(32, false);
	test_trim_suffix(7, true);
	test_cool_run();
	test_spare_unavailable();
	for (unsigned i = SPARE_PRIMARY; i <= SPARE_EXPIRE; i++)
		test_file_spare(i);
	test_file_run_protocol();
	printf("test-ring: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
