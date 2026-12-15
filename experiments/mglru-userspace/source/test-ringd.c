// SPDX-License-Identifier: GPL-2.0
/* Offline tests for upager-ringd.c: timerfd + select() cycle, multi-round MGLRU
 * cold/hot separation, hold timeout CANCEL (-ECANCELED), anti-busy-loop on
 * pre-DONE invalidation wakeup, error DONE codes, signal & REVOKE shutdown.
 */
#define UPAGER_RINGD_NO_MAIN 1
#include "upager-ringd.c"
#include <poll.h>
#include <sys/resource.h>

static int checks, failures;

#define CHECK(c) do { \
	checks++; \
	if (!(c)) { \
		failures++; \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
	} \
} while (0)

enum charge_mode {
	CHG_IMMEDIATE_OK = 0,
	CHG_PARTIAL_FIRST = 1,
	CHG_NONE_TIMEOUT = 2,
	CHG_DELAYED_AFTER_INVAL = 3,
	CHG_SEND_SIGNAL = 4,
	CHG_REVOKE_AFTER_2 = 5,
	CHG_REVOKE_WHILE_ARMED_IDLE = 6,
	CHG_REVOKE_WHILE_RUNNING_OK = 7,
	CHG_REVOKE_WHILE_RUNNING_STUCK = 8,
	CHG_TIMEOUT_WHILE_RUNNING_STUCK = 9,
	CHG_SIGNAL_WHILE_RUNNING_STUCK = 10,
	CHG_RUN_EXTRA_CLEAR,
	CHG_RUN_BAD_INDEX,
	CHG_RUN_UNSUPPORTED,
	CHG_RUN_TWO_THEN_TIMEOUT,
	CHG_RUN_TWO_THEN_SIGNAL,
};

enum sim_workload_kind {
	WL_DEFAULT_FILE = 0,
	WL_ANON_SWAP = 1,
	WL_BG_INACTIVE_FILE = 2,
};

enum anon_sim_case {
	ANON_PARTIAL_AND_DRAIN = 0,
	ANON_DRAIN_ESTALE = 1,
	ANON_NO_CANDIDATES = 2,
	ANON_SIGNAL_DURING_DRAIN = 3,
	ANON_WITH_SPARE,
};

enum swap_case {
	SW_UNUSED, SW_USED, SW_ZERO, SW_BOTH_HOT, SW_NO_DRAIN, SW_RECLAIMED,
	SW_SHORT, SW_CANCEL, SW_STALE_DRAIN, SW_UNSUPPORTED, SW_BAD_ACK,
	SW_WRONG_SLOT, SW_NO_TAG, SW_WRONG_SEQ,
};

enum pair_case {
	PAIR_FULL = 1, PAIR_PREFIX, PAIR_ZERO, PAIR_FEW, PAIR_NO_SPARE,
	PAIR_NO_FILE, PAIR_LIMIT, PAIR_NO_DRAIN, PAIR_FILE_ERROR, PAIR_CANCEL,
	PAIR_UNSUPPORTED, PAIR_BAD_ORDER, PAIR_MUTATED,
	PAIR_FILE_IDLE, PAIR_ANON_IDLE, PAIR_FILE_HOT, PAIR_EXACT,
	PAIR_BAD_SHORT, PAIR_BAD_FILE_SLOT,
};

struct sim_kernel {
	struct up_ring_cq *cq;
	struct up_ring_sq *sq;
	int pfd[2];
	int sig_pfd[2];
	bool revoked;
	uint64_t seq, ready, generation, ring_gen;
	uint32_t nid, pages[2];
	uint16_t live_state[2][UP_MGLRU_PAGES];
	uint64_t live_pa[RD_SLOTS];
	uint16_t last_state[2][UP_MGLRU_PAGES];
	uint64_t last_pa[RD_SLOTS];
	bool has_last;

	int job_phase;	/* 0 = IDLE, 1 = ARMED, 2 = RUNNING */
	struct up_mglru_apply armed_req;
	struct up_mglru_apply run[UP_RING_FILE_RUN_MAX];
	uint32_t run_count, run_index, runs;
	uint64_t arm_time_ns;

	enum charge_mode mode;
	enum sim_workload_kind wl;
	enum anon_sim_case anon_case;
	enum swap_case swap_case;
	enum pair_case pair_case;
	unsigned file_cold;
	uint16_t file_spare;
	uint32_t refreshes, arms, arm_swaps, arm_bgs, drains;
	uint32_t arm_bg_swaps;
	int bg_swap_rc;
	uint32_t cancels, cancel_ebusy, finish_after_ebusy;
	uint32_t poll_calls_while_armed;
	uint32_t peeks, replacements, trims;
	int peek_rc, replace_rc;
	uint32_t cools, cool_bit, second_cool;
	uint16_t spare_slot;
	bool switch_last, spare_hot;
	unsigned spare_calls;
	int cool_rc;
	bool cool_hot;
	uint64_t cool_return_ns, cool_peek_ns;
	bool insufficient, defer_claim;
	uint32_t refreshes_while_drain_avail;
	uint32_t delayed_idx;
	int delayed_codes[4];
	bool inject_gap_once;
	bool hot_reclaimed_bug, non_cold_nominated_bug, drain_proto_bug;

	bool drain_avail;
	uint64_t drain_seq, drain_ring_gen;
	bool drain_slot_ok[UP_MGLRU_PAGES];
	bool swapcache_clean[UP_MGLRU_PAGES];
};

static uint64_t sim_pa(uint32_t n)
{
	return (uint64_t)(0x20000U + n) * 4096ULL;
}

static void sim_wake(struct sim_kernel *k)
{
	char b = 1;

	if (k->pfd[1] >= 0)
		(void)!write(k->pfd[1], &b, 1);
}

static void sim_drain_pipe(struct sim_kernel *k)
{
	char buf[64];

	while (read(k->pfd[0], buf, sizeof(buf)) > 0)
		;
}

static void sim_do_revoke(struct sim_kernel *k)
{
	k->revoked = true;
	if (k->pfd[1] >= 0) {
		close(k->pfd[1]);
		k->pfd[1] = -1;
	}
}

static struct up_ring_event *sim_ev(struct sim_kernel *k, uint32_t pos,
				    uint64_t seq, uint16_t op)
{
	struct up_ring_event *e = &k->cq->event[pos & (UP_RING_CQ_SIZE - 1U)];

	memset(e, 0, sizeof(*e));
	e->seq = seq;
	e->op = op;
	return e;
}

static uint32_t sim_hot_anon(const struct sim_kernel *k)
{
	return k->anon_case == ANON_WITH_SPARE && k->swap_case != SW_SHORT ? 0 : 32;
}

static void sim_touch_workload(struct sim_kernel *k)
{
	uint32_t i;

	if (k->pair_case) {
		for (i = 128; i < k->pages[0]; i++)
			k->live_state[0][i] |= UP_MGLRU_YOUNG;
		for (i = k->file_cold; i < k->pages[1]; i++)
			k->live_state[1][i] |= UP_MGLRU_YOUNG;
		return;
	}
	if (k->wl == WL_ANON_SWAP) {
		/* Hot anon half [0..31] and all 32 file pages stay active;
		 * cold anon half [32..63] is never touched after initial fault-in. */
		for (i = 0; i < sim_hot_anon(k); i++) {
			if ((k->live_state[0][i] & UP_MGLRU_PRESENT) &&
			    !(k->live_state[0][i] & UP_MGLRU_SWAPPED))
				k->live_state[0][i] |= UP_MGLRU_YOUNG;
		}
		for (i = 0; i < k->pages[1]; i++) {
			if (k->live_state[1][i] & UP_MGLRU_PRESENT)
				k->live_state[1][i] |= UP_MGLRU_YOUNG;
		}
		return;
	}
	if (k->wl == WL_BG_INACTIVE_FILE) {
		/* Hot file [0..15] repeatedly read; [16..47] cold YOUNG=0 but PG_active
		 * still set; [48..63] cold inactive file (no YOUNG, no ACTIVE). */
		for (i = 0; i < 16U; i++) {
			if (k->live_state[1][i] & UP_MGLRU_PRESENT)
				k->live_state[1][i] |= UP_MGLRU_YOUNG | UP_MGLRU_ACTIVE;
		}
		return;
	}

	/* Default file workload: repeatedly reads hot file half [0..31] and odd anon slots;
	 * cold file half [32..63] is never touched after initial fault-in. */
	for (i = 0; i < 16U; i++) {
		if (k->live_state[0][i] & UP_MGLRU_PRESENT) {
			if (i & 1U)
				k->live_state[0][i] |= UP_MGLRU_YOUNG;
		}
	}
	for (i = 0; i < 32U; i++) {
		if (k->live_state[1][i] & UP_MGLRU_PRESENT)
			k->live_state[1][i] |= UP_MGLRU_YOUNG;
	}
}

static void sim_complete_charge(struct sim_kernel *k, int status,
				uint32_t iso, uint32_t po, uint32_t rec, uint32_t recent)
{
	uint32_t tail = k->cq->tail, i;
	struct up_ring_event *e = sim_ev(k, tail, k->armed_req.seq, UP_RING_DONE);

	e->done.status = status;
	e->done.count = k->armed_req.count;
	if (status == 0) {
		e->done.isolated = iso;
		e->done.pageout = po;
		e->done.reclaimed = rec;
		e->done.recent = recent;
		for (i = 0; i < k->armed_req.count; i++) {
			if (rec & (1U << i)) {
				uint16_t sl = k->armed_req.slot[i];
				uint32_t fidx = sl - UP_MGLRU_PAGES;

				if (fidx < 32U)
					k->hot_reclaimed_bug = true;
				k->live_state[1][fidx] = 0;
				k->live_pa[sl] = 0;
				k->generation++;
			}
		}
	}
	k->job_phase = 0;
	__atomic_store_n(&k->cq->tail, tail + 1U, __ATOMIC_RELEASE);
	sim_wake(k);
}

static int sim_refresh(void *priv)
{
	struct sim_kernel *k = priv;
	uint32_t cq_head = __atomic_load_n(&k->sq->cq_head, __ATOMIC_ACQUIRE);
	uint32_t used = k->cq->tail - cq_head;
	uint32_t tail = k->cq->tail, start = tail, t, i;
	bool full = !k->has_last;
	struct up_ring_event *e;

	if (k->revoked)
		return -ESTALE;
	if (k->job_phase != 0)
		return -EBUSY;
	if (k->drain_avail) {
		k->refreshes_while_drain_avail++;
		k->drain_avail = false;
	}
	if (k->mode == CHG_REVOKE_AFTER_2 && k->refreshes >= 2U) {
		sim_do_revoke(k);
		return -ESTALE;
	}
	if (k->refreshes > 0)
		sim_touch_workload(k);
	k->refreshes++;

	if (k->inject_gap_once && k->refreshes == 3U) {
		k->seq += 4U;
		full = true;
		k->inject_gap_once = false;
	} else {
		k->seq++;
	}

	if (UP_RING_CQ_SIZE - used < 2U)
		return -ENOSPC;
	e = sim_ev(k, tail++, k->seq, UP_RING_BEGIN);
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

			/* Hardware young bit is consumed by sample walk. */
			if (k->live_state[t][i] & UP_MGLRU_YOUNG)
				k->live_state[t][i] &= (uint16_t)~UP_MGLRU_YOUNG;

			if (old == st && (full || pa == old_pa))
				continue;
			e = sim_ev(k, tail++, k->seq,
				   !st ? UP_RING_DEL : (old ? UP_RING_MOD : UP_RING_ADD));
			e->slot = slot;
			e->state = st;
			e->page.phys_addr = pa;
		}
	}
	e = sim_ev(k, tail++, k->seq, UP_RING_END);
	e->end.changes = tail - start - 2U;

	if (full) {
		memset(k->last_state, 0, sizeof(k->last_state));
		memset(k->last_pa, 0, sizeof(k->last_pa));
	}
	{
		uint32_t p;

		for (p = start + 1U; p < tail - 1U; p++) {
			const struct up_ring_event *ce =
				&k->cq->event[p & (UP_RING_CQ_SIZE - 1U)];

			k->last_state[ce->slot / UP_MGLRU_PAGES][ce->slot % UP_MGLRU_PAGES] =
				ce->state;
			k->last_pa[ce->slot] = ce->page.phys_addr;
		}
	}
	k->has_last = true;
	k->ready = k->seq;
	k->ring_gen = k->generation;
	__atomic_store_n(&k->cq->flags, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&k->cq->tail, tail, __ATOMIC_RELEASE);
	return 0;
}

static int sim_resync(void *priv)
{
	struct sim_kernel *k = priv;
	uint32_t cq_head = __atomic_load_n(&k->sq->cq_head, __ATOMIC_ACQUIRE);
	uint32_t sq_tail = __atomic_load_n(&k->sq->tail, __ATOMIC_ACQUIRE);

	if (k->revoked)
		return -ESTALE;
	if (k->job_phase != 0 || k->cq->tail != cq_head)
		return -EBUSY;
	k->has_last = false;
	__atomic_store_n(&k->cq->sq_head, sq_tail, __ATOMIC_RELEASE);
	return sim_refresh(k);
}

static int sim_arm(void *priv)
{
	struct sim_kernel *k = priv;
	uint32_t head = k->cq->sq_head, i, valid;

	if (k->revoked)
		return -ESTALE;
	if (k->job_phase != 0)
		return -EBUSY;
	k->drain_avail = false;
	k->armed_req = k->sq->cmd[head & (UP_RING_SQ_SIZE - 1U)];
	for (i = 0; i < k->armed_req.count; i++) {
		uint16_t sl = k->armed_req.slot[i];

		if (sl < UP_MGLRU_PAGES + 32U || sl >= UP_MGLRU_PAGES + k->pages[1])
			k->non_cold_nominated_bug = true;
	}
	k->ready = 0;
	k->job_phase = 1;
	k->arms++;
	k->arm_time_ns = mono_ns();
	__atomic_store_n(&k->cq->sq_head, head + 1U, __ATOMIC_RELEASE);

	valid = k->armed_req.count == 32U ? ~0U : ((1U << k->armed_req.count) - 1U);
	if (k->mode == CHG_IMMEDIATE_OK) {
		sim_complete_charge(k, 0, valid, 0, valid, 0);
	} else if (k->mode == CHG_PARTIAL_FIRST) {
		if (k->arms == 1U && k->armed_req.count >= 4U) {
			/* bit 0,1 reclaimed; bit 2 recent; bit 3 not isolated */
			uint32_t iso = valid & ~(1U << 3);
			uint32_t rec = iso & ~((1U << 2));

			sim_complete_charge(k, 0, iso, 0, rec, 1U << 2);
		} else {
			sim_complete_charge(k, 0, valid, 0, valid, 0);
		}
	} else if (k->mode == CHG_DELAYED_AFTER_INVAL) {
		/* Wake select() immediately via generation bump WITHOUT posting DONE! */
		k->generation++;
		sim_wake(k);
	} else if (k->mode == CHG_SEND_SIGNAL) {
		char b = SIGTERM;

		(void)!write(k->sig_pfd[1], &b, 1);
	} else if (k->mode == CHG_REVOKE_WHILE_ARMED_IDLE) {
		sim_do_revoke(k);
	} else if (k->mode == CHG_REVOKE_WHILE_RUNNING_OK ||
		   k->mode == CHG_REVOKE_WHILE_RUNNING_STUCK) {
		k->job_phase = 2;
		sim_do_revoke(k);
	} else if (k->mode == CHG_TIMEOUT_WHILE_RUNNING_STUCK) {
		k->job_phase = 2;
	} else if (k->mode == CHG_SIGNAL_WHILE_RUNNING_STUCK) {
		char b = SIGTERM;

		k->job_phase = 2;
		(void)!write(k->sig_pfd[1], &b, 1);
	}
	return 0;
}

static int sim_arm_swap_common(void *priv, bool bg)
{
	struct sim_kernel *k = priv;
	uint32_t head = k->cq->sq_head, tail = k->cq->tail, i, valid;
	uint32_t iso = 0, po = 0, rec = 0, recent = 0;
	struct up_ring_event *e;

	if (k->revoked)
		return -ESTALE;
	if (k->job_phase != 0)
		return -EBUSY;
	k->armed_req = k->sq->cmd[head & (UP_RING_SQ_SIZE - 1U)];
	for (i = 0; i < k->armed_req.count; i++) {
		uint16_t sl = k->armed_req.slot[i];

		if (sl < sim_hot_anon(k) || sl >= k->pages[0] ||
		    (bg && (k->live_state[0][sl] & UP_MGLRU_ACTIVE)))
			k->non_cold_nominated_bug = true;
	}
	k->ready = 0;
	k->drain_avail = false;
	memset(k->drain_slot_ok, 0, sizeof(k->drain_slot_ok));
	k->job_phase = 1;
	if (bg)
		k->arm_bg_swaps++;
	else
		k->arm_swaps++;
	k->arm_time_ns = mono_ns();
	__atomic_store_n(&k->cq->sq_head, head + 1U, __ATOMIC_RELEASE);

	valid = k->armed_req.count == 32U ? ~0U : ((1U << k->armed_req.count) - 1U);
	if (k->anon_case == ANON_PARTIAL_AND_DRAIN) {
		if (k->arm_swaps + k->arm_bg_swaps == 1U && k->armed_req.count == 8U) {
			/* bits 0,3 reclaimed in charge; bit 1 recent; bits 2,4,5,6,7 pageout only */
			iso = 0xffU;
			rec = 0x09U;
			recent = 0x02U;
			po = 0xfdU;
		} else {
			iso = valid;
			po = valid;
			rec = valid & 0x03U;
		}
	} else if (k->anon_case == ANON_DRAIN_ESTALE) {
		iso = valid;
		po = valid;
		rec = 0;
	} else if (k->anon_case == ANON_NO_CANDIDATES) {
		if (k->arm_swaps == 1U) {
			/* Swap-off negative control: 0 isolated/pageout/reclaimed */
			iso = 0;
			po = 0;
			rec = 0;
		} else {
			/* All paged-out pages already reclaimed in charge */
			iso = valid;
			po = valid;
			rec = valid;
		}
	} else if (k->anon_case == ANON_SIGNAL_DURING_DRAIN) {
		iso = valid;
		po = valid;
		rec = valid & 0x03U;
	} else if (k->anon_case == ANON_WITH_SPARE) {
		if (k->swap_case == SW_CANCEL)
			return 0;
		iso = po = valid;
		rec = 3U;
		if (k->swap_case == SW_BOTH_HOT) {
			recent = 1U << 31;
			po &= ~recent;
		} else if (k->swap_case == SW_RECLAIMED) {
			rec |= 1U << 31;
		}
	}

	e = sim_ev(k, tail, k->armed_req.seq, UP_RING_DONE);
	e->done.status = 0;
	e->done.count = k->armed_req.count;
	e->done.isolated = iso;
	e->done.pageout = po;
	e->done.reclaimed = rec;
	e->done.recent = recent;
	if (k->anon_case == ANON_WITH_SPARE && k->spare_calls && k->swap_case != SW_UNUSED)
		e->spare_slot = UP_RING_ANON_SPARE | k->spare_slot;

	for (i = 0; i < k->armed_req.count; i++) {
		uint16_t sl = e->spare_slot && i == 31 ? k->spare_slot : k->armed_req.slot[i];
		uint32_t bit = 1U << i;

		if (sl >= UP_MGLRU_PAGES)
			continue;
		if (rec & bit) {
			if (sl < sim_hot_anon(k))
				k->hot_reclaimed_bug = true;
			k->live_state[0][sl] = UP_MGLRU_SWAPPED;
			k->live_pa[sl] = 0;
		} else if ((po & ~rec) & bit) {
			/* Unmapped to swap PTE, sitting in swapcache until DRAIN! */
			k->live_state[0][sl] = UP_MGLRU_SWAPPED;
			k->live_pa[sl] = 0;
			k->drain_slot_ok[sl] = true;
			/* Leave original bit 6 (4th pending slot, DRAIN index 3) busy
			 * in wave 1 so DRAIN tests partial completion & index order! */
			k->swapcache_clean[sl] = !(k->anon_case == ANON_PARTIAL_AND_DRAIN &&
						   k->arm_swaps + k->arm_bg_swaps == 1U && i == 6U);
		}
	}

	if ((po & ~rec) != 0) {
		k->drain_avail = true;
		k->drain_seq = k->armed_req.seq;
		k->drain_ring_gen = k->generation;
	}
	if (k->anon_case == ANON_DRAIN_ESTALE && k->arm_swaps == 1U) {
		/* Extra mapping invalidation invalidates the DRAIN window early. */
		k->generation++;
	}

	k->job_phase = 0;
	__atomic_store_n(&k->cq->tail, tail + 1U, __ATOMIC_RELEASE);
	/* Keep pipe readable during drain_ms wait to verify ring_fd is muted and
	 * never triggers REFRESH before UP_RING_DRAIN runs! */
	sim_wake(k);
	if (k->anon_case == ANON_SIGNAL_DURING_DRAIN) {
		char sig = SIGTERM;

		(void)!write(k->sig_pfd[1], &sig, 1);
	}
	return 0;
}

static int sim_arm_swap(void *priv)
{
	return sim_arm_swap_common(priv, false);
}

static int sim_arm_swap_spare(void *priv, const struct up_ring_swap_spare *req)
{
	struct sim_kernel *k = priv;

	CHECK(k->anon_case == ANON_WITH_SPARE && !req->reserved && req->slot < 64);
	k->spare_calls++;
	k->spare_slot = req->slot;
	if (k->swap_case == SW_UNSUPPORTED)
		return -ENOTTY;
	if (k->swap_case == SW_BAD_ACK)
		return 0; /* SQ head did not move */
	return sim_arm_swap_common(k, false);
}

static void sim_finish_pair(struct sim_kernel *k, int status)
{
	uint32_t tail = k->cq->tail;
	struct up_ring_event *a = sim_ev(k, tail, k->seq, UP_RING_DONE);
	struct up_ring_event *f = sim_ev(k, tail + 1, k->seq, UP_RING_DONE);

	a->state = f->state = 2;
	f->slot = k->pair_case == PAIR_BAD_ORDER ? 0 : 1;
	a->done.count = k->armed_req.count;
	f->done.count = k->run[1].count;
	a->done.status = f->done.status = status;
	if (!status) {
		unsigned count = f->done.count;

		a->done.isolated = a->done.pageout = ~0U;
		if (k->pair_case == PAIR_NO_DRAIN)
			a->done.reclaimed = ~0U;
		if (k->pair_case == PAIR_PREFIX || k->pair_case == PAIR_FILE_ERROR)
			a->done.reclaimed = 3U;
		if (k->spare_calls && k->pair_case != PAIR_FEW && k->pair_case != PAIR_ANON_IDLE)
			a->spare_slot = UP_RING_ANON_SPARE | k->spare_slot;
		for (unsigned i = 0; i < a->done.count; i++) {
			uint16_t slot = i == 31 && a->spare_slot ? k->spare_slot : k->armed_req.slot[i];

			if (!(a->done.reclaimed & (1U << i))) {
				k->drain_avail = true;
				k->drain_slot_ok[slot] = k->swapcache_clean[slot] = true;
			}
		}
		k->drain_seq = k->seq;
		k->drain_ring_gen = k->generation;
		if (k->pair_case == PAIR_FILE_ERROR) {
			f->done.status = -ESTALE;
		} else {
			if (k->pair_case == PAIR_ZERO || k->pair_case == PAIR_NO_DRAIN)
				count = 0;
			if (k->pair_case == PAIR_PREFIX)
				count = 7;
			if (k->pair_case == PAIR_BAD_SHORT)
				count = 31;
			if ((count == 32 && k->pair_case != PAIR_FILE_IDLE) ||
			    k->pair_case == PAIR_BAD_SHORT)
				f->spare_slot = k->file_spare;
			if (k->pair_case == PAIR_BAD_FILE_SLOT)
				f->spare_slot = k->run[1].slot[31];
			f->done.count = count;
			f->done.isolated = f->done.reclaimed = count == 32 ? ~0U : (1U << count) - 1;
			if (k->pair_case == PAIR_PREFIX || k->pair_case == PAIR_FILE_HOT) {
				f->done.recent = 1U << (count - 1);
				f->done.reclaimed &= ~f->done.recent;
			}
		}
	}
	k->job_phase = 0;
	__atomic_store_n(&k->cq->tail, tail + 2, __ATOMIC_RELEASE);
	sim_wake(k);
}

static int sim_arm_swap_file(void *priv, const struct up_ring_swap_file *options)
{
	struct sim_kernel *k = priv;
	uint32_t head = k->cq->sq_head;

	CHECK(k->pair_case && options->slot == 0);
	CHECK(!options->reserved && options->file_spare < RD_SLOTS);
	k->file_spare = options->file_spare;
	CHECK(options->flags == (k->pair_case == PAIR_NO_SPARE ? 0 : UP_RING_SWAP_FILE_SPARE));
	if (k->pair_case == PAIR_UNSUPPORTED)
		return -ENOTTY;
	k->spare_calls = !!options->flags;
	k->spare_slot = options->slot;
	k->armed_req = k->sq->cmd[head & (UP_RING_SQ_SIZE - 1)];
	k->run[1] = k->sq->cmd[(head + 1) & (UP_RING_SQ_SIZE - 1)];
	CHECK(k->armed_req.count == 32 && k->armed_req.slot[31] == 101);
	CHECK(k->run[1].seq == k->seq && k->armed_req.seq == k->seq);
	for (unsigned i = 0; i < k->run[1].count; i++)
		CHECK(k->run[1].slot[i] >= UP_MGLRU_PAGES &&
		      k->run[1].slot[i] < UP_MGLRU_PAGES + k->file_cold);
	k->job_phase = 1;
	__atomic_store_n(&k->cq->sq_head, head + 2, __ATOMIC_RELEASE);
	if (k->pair_case != PAIR_CANCEL)
		sim_finish_pair(k, 0);
	return 0;
}

static int sim_arm_bg_swap(void *priv)
{
	struct sim_kernel *k = priv;

	return k->bg_swap_rc ? k->bg_swap_rc : sim_arm_swap_common(k, true);
}

static int sim_drain(void *priv)
{
	struct sim_kernel *k = priv;
	uint32_t head = k->cq->sq_head, tail = k->cq->tail, i, j;
	struct up_mglru_apply req;
	struct up_ring_event *e;
	int rc = 0;

	if (k->revoked)
		return -ESTALE;
	if (k->job_phase != 0)
		return -EBUSY;
	k->drains++;
	req = k->sq->cmd[head & (UP_RING_SQ_SIZE - 1U)];
	if (req.reserved != 0 || req.count < 1U || req.count > UP_MGLRU_BATCH) {
		k->drain_proto_bug = true;
		rc = -EINVAL;
	} else if (!k->drain_avail || k->generation != k->drain_ring_gen ||
		   req.seq != k->drain_seq) {
		rc = -ESTALE;
	} else {
		for (i = 0; i < req.count; i++) {
			uint16_t sl = req.slot[i];

			if (sl >= UP_MGLRU_PAGES || !k->drain_slot_ok[sl]) {
				k->drain_proto_bug = true;
				rc = -EINVAL;
				break;
			}
			for (j = 0; j < i; j++) {
				if (req.slot[j] == sl) {
					k->drain_proto_bug = true;
					rc = -EINVAL;
					break;
				}
			}
			if (rc)
				break;
		}
	}

	e = sim_ev(k, tail, req.seq, UP_RING_DONE);
	e->done.status = rc;
	e->done.count = req.count;
	if (rc == 0) {
		k->drain_avail = false;
		for (i = 0; i < req.count; i++) {
			uint16_t sl = req.slot[i];
			uint32_t bit = 1U << i;

			if (k->swapcache_clean[sl]) {
				if (sl < sim_hot_anon(k))
					k->hot_reclaimed_bug = true;
				e->done.isolated |= bit;
				e->done.reclaimed |= bit;
				k->swapcache_clean[sl] = false;
			}
		}
	}
	__atomic_store_n(&k->cq->sq_head, head + 1U, __ATOMIC_RELEASE);
	__atomic_store_n(&k->cq->tail, tail + 1U, __ATOMIC_RELEASE);
	sim_wake(k);
	return 0;
}

static int sim_arm_bg(void *priv)
{
	struct sim_kernel *k = priv;
	uint32_t head = k->cq->sq_head, i, valid;

	if (k->revoked)
		return -ESTALE;
	if (k->job_phase != 0)
		return -EBUSY;
	k->armed_req = k->sq->cmd[head & (UP_RING_SQ_SIZE - 1U)];
	for (i = 0; i < k->armed_req.count; i++) {
		uint16_t sl = k->armed_req.slot[i];

		/* Must ONLY nominate cold INACTIVE file slots [8192+48 .. 8192+63]! */
		if (sl < UP_MGLRU_PAGES + 48U || sl >= UP_MGLRU_PAGES + 64U)
			k->non_cold_nominated_bug = true;
	}
	k->ready = 0;
	k->job_phase = 1;
	k->arm_bgs++;
	k->arm_time_ns = mono_ns();
	__atomic_store_n(&k->cq->sq_head, head + 1U, __ATOMIC_RELEASE);

	valid = k->armed_req.count == 32U ? ~0U : ((1U << k->armed_req.count) - 1U);
	sim_complete_charge(k, 0, valid, 0, valid, 0);
	return 0;
}

static void sim_finish_run(struct sim_kernel *k, int code)
{
	uint32_t n = k->run_index++, tail = k->cq->tail;
	const struct up_mglru_apply *req = &k->run[n];
	struct up_ring_event *e = sim_ev(k, tail, req->seq, UP_RING_DONE);

	e->slot = (uint16_t)n;
	if (n == 1U && k->mode == CHG_RUN_BAD_INDEX)
		e->slot = 0;
	e->state = (uint16_t)k->run_count;
	e->done.count = req->count;
	e->done.status = code;
	if (!code) {
		uint32_t mask = req->count == 32U ? ~0U : (1U << req->count) - 1U;

		e->done.reclaimed = e->done.isolated = mask;
		if (k->switch_last && k->spare_slot && k->run_index == k->run_count) {
			e->spare_slot = k->spare_slot;
			if (k->spare_hot) {
				e->done.reclaimed = e->done.isolated = 0x7fffffffU;
				e->done.recent = 0x80000000U;
			}
		}
		if (k->mode == CHG_PARTIAL_FIRST && n == 0) {
			e->done.isolated &= ~1U;
			e->done.reclaimed &= ~3U;
			e->done.recent = 2U;
		}
		for (uint32_t i = 0; i < req->count; i++) {
			uint16_t sl = e->spare_slot && i == 31 ? e->spare_slot : req->slot[i];

			if (e->done.reclaimed & (1U << i)) {
				k->live_state[1][sl - UP_MGLRU_PAGES] = 0;
				k->live_pa[sl] = 0;
				k->generation++;
			}
		}
	}
	if (k->run_index == k->run_count) {
		k->run_count = 0;
		k->job_phase = 0;
	}
	__atomic_store_n(&k->cq->tail, tail + 1U, __ATOMIC_RELEASE);
	sim_wake(k);
}

static int sim_arm_file_run(void *priv)
{
	struct sim_kernel *k = priv;
	uint32_t head = k->cq->sq_head;
	uint32_t tail = __atomic_load_n(&k->sq->tail, __ATOMIC_ACQUIRE);
	uint32_t nr = tail - head;
	bool seen[UP_MGLRU_PAGES] = { false };

	if (k->mode == CHG_RUN_UNSUPPORTED)
		return -ENOTTY;
	if (k->job_phase || !nr || nr > UP_RING_FILE_RUN_MAX)
		return -EINVAL;
	for (uint32_t n = 0; n < nr; n++) {
		const struct up_mglru_apply *req = &k->sq->cmd[(head + n) & (UP_RING_SQ_SIZE - 1U)];

		if (!req->count || req->count > UP_MGLRU_BATCH || req->seq != k->ready)
			return -EINVAL;
		for (uint32_t i = 0; i < req->count; i++) {
			uint32_t idx = req->slot[i] - UP_MGLRU_PAGES;

			if (idx < 32U || idx >= k->pages[1] || seen[idx] ||
			    !(k->live_state[1][idx] & UP_MGLRU_PRESENT)) {
				k->non_cold_nominated_bug = true;
				return -EINVAL;
			}
			seen[idx] = true;
		}
		k->run[n] = *req;
	}
	k->ready = 0;
	k->runs++;
	k->run_count = nr;
	k->run_index = 0;
	k->spare_slot = 0;
	k->job_phase = 1;
	__atomic_store_n(&k->cq->sq_head, tail, __ATOMIC_RELEASE);
	if (k->mode == CHG_NONE_TIMEOUT)
		return 0;
	if (k->mode == CHG_REVOKE_WHILE_ARMED_IDLE) {
		sim_do_revoke(k);
		return 0;
	}
	for (uint32_t n = 0; n < nr; n++) {
		if (n == 2U) {
			if (k->mode == CHG_RUN_TWO_THEN_TIMEOUT)
				break;
			if (k->mode == CHG_RUN_TWO_THEN_SIGNAL) {
				char sig = SIGTERM;

				(void)!write(k->sig_pfd[1], &sig, 1);
				break;
			}
			if (k->mode == CHG_TIMEOUT_WHILE_RUNNING_STUCK) {
				k->job_phase = 2;
				break;
			}
		}
		sim_finish_run(k, k->mode == CHG_RUN_EXTRA_CLEAR && n ? -ESTALE : 0);
	}
	return 0;
}

static int sim_cancel(void *priv)
{
	struct sim_kernel *k = priv;

	/* Real kernel still executes UP_RING_CANCEL on an accepted ARM after revoke;
	 * returns -EBUSY if reclaim is actively running, or -ENOENT if idle. */
	if (k->job_phase == 2) {
		k->cancel_ebusy++;
		return -EBUSY;
	}
	if (k->job_phase == 0)
		return -ENOENT;
	k->cancels++;
	if (k->pair_case == PAIR_CANCEL) {
		sim_finish_pair(k, -ECANCELED);
	} else if (k->run_count) {
		while (k->run_count)
			sim_finish_run(k, -ECANCELED);
	} else {
		sim_complete_charge(k, -ECANCELED, 0, 0, 0, 0);
	}
	return 0;
}

static int sim_poll(void *priv, int *revents_out)
{
	struct sim_kernel *k = priv;
	uint32_t used;
	int mask = 0;

	sim_drain_pipe(k);
	if (k->job_phase != 0) {
		k->poll_calls_while_armed++;
		if (k->job_phase == 2 && k->mode == CHG_REVOKE_WHILE_RUNNING_OK &&
		    k->finish_after_ebusy > 0 &&
		    k->cancel_ebusy >= k->finish_after_ebusy) {
			uint32_t valid = k->armed_req.count == 32U ? ~0U :
					 ((1U << k->armed_req.count) - 1U);
			uint32_t iso = valid & ~(1U << 3);
			uint32_t rec = iso & ~(1U << 2);

			sim_complete_charge(k, 0, iso, 0, rec, 1U << 2);
		} else if (k->mode == CHG_DELAYED_AFTER_INVAL &&
			   mono_ns() - k->arm_time_ns >= 12000000ULL) {
			int code = k->delayed_codes[k->delayed_idx < 3U ? k->delayed_idx++ : 2U];
			uint32_t valid = k->armed_req.count == 32U ? ~0U :
					 ((1U << k->armed_req.count) - 1U);

			sim_complete_charge(k, code, code == 0 ? valid : 0, 0,
					    code == 0 ? valid : 0, 0);
		} else if (k->mode == CHG_DELAYED_AFTER_INVAL) {
			/* Keep pipe readable to simulate level-triggered EPOLLIN! */
			sim_wake(k);
		}
	}
	used = k->cq->tail - __atomic_load_n(&k->sq->cq_head, __ATOMIC_ACQUIRE);
	if (k->revoked) {
		*revents_out = (used ? POLLIN : 0) | POLLHUP | POLLERR;
		return 0;
	}
	if (used || k->generation != k->ring_gen)
		mask |= POLLIN;
	*revents_out = mask;
	return 0;
}

static void sim_init(struct sim_kernel *k, enum charge_mode mode)
{
	uint32_t i;

	memset(k, 0, sizeof(*k));
	k->mode = mode;
	k->cq = calloc(1, sizeof(*k->cq));
	k->sq = calloc(1, sizeof(*k->sq));
	CHECK(k->cq && k->sq);
	CHECK(pipe(k->pfd) == 0);
	CHECK(pipe(k->sig_pfd) == 0);
	CHECK(fcntl(k->pfd[0], F_SETFL, O_NONBLOCK) == 0);
	CHECK(fcntl(k->pfd[1], F_SETFL, O_NONBLOCK) == 0);
	CHECK(fcntl(k->sig_pfd[0], F_SETFL, O_NONBLOCK) == 0);
	CHECK(fcntl(k->sig_pfd[1], F_SETFL, O_NONBLOCK) == 0);
	k->cq->version = UP_RING_VERSION;
	k->cq->nid = 0;
	k->pages[0] = 16;
	k->pages[1] = 64;

	/* Initial touch of all 16 anon + 64 file pages before ENABLE. */
	for (i = 0; i < 16U; i++) {
		k->live_state[0][i] = UP_MGLRU_PRESENT | UP_MGLRU_YOUNG | UP_MGLRU_ELIGIBLE;
		k->live_pa[i] = sim_pa(i + 1U);
	}
	for (i = 0; i < 64U; i++) {
		k->live_state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_YOUNG | UP_MGLRU_ELIGIBLE;
		k->live_pa[UP_MGLRU_PAGES + i] = sim_pa(1000U + i);
	}
}

static void sim_free(struct sim_kernel *k)
{
	if (k->pfd[0] >= 0)
		close(k->pfd[0]);
	if (k->pfd[1] >= 0)
		close(k->pfd[1]);
	if (k->sig_pfd[0] >= 0)
		close(k->sig_pfd[0]);
	if (k->sig_pfd[1] >= 0)
		close(k->sig_pfd[1]);
	free(k->cq);
	free(k->sq);
}

static int sim_peek(void *priv, struct up_ring_peek *view)
{
	struct sim_kernel *k = priv;

	k->peeks++;
	CHECK(k->job_phase == 1 && view->seq == k->armed_req.seq);
	/* Old nominees just got hot. Only the complementary set is cold. */
	for (uint32_t i = 32, n = 0; i < k->pages[1]; i++) {
		bool selected = false;

		for (uint32_t j = 0; j < k->armed_req.count; j++)
			selected |= k->armed_req.slot[j] == UP_MGLRU_PAGES + i;
		if (!selected && (!k->insufficient || n < 31)) {
			view->cold[i / 64] |= UINT64_C(1) << (i % 64);
			n++;
		}
	}
	return k->peek_rc;
}

static int sim_replace(void *priv, const struct up_mglru_apply *next)
{
	struct sim_kernel *k = priv;

	k->replacements++;
	CHECK(k->job_phase == 1 && k->armed_req.seq == next->seq);
	CHECK(next->count == 32 && k->armed_req.count == next->count);
	if (!k->replace_rc)
		k->armed_req = *next;
	/* DONE can arrive while the ioctl is returning, in either order. */
	if (!k->replace_rc || k->replace_rc == -ENOENT)
		sim_complete_charge(k, 0, 1U, 0, 1U, 0);
	if (k->replace_rc == -EBUSY)
		k->job_phase = 2;
	return k->replace_rc;
}

/* Test a disjoint handoff. Earlier nominees are excluded and the entire
 * original suffix has become hot since ARM_FILE_RUN. */
static void sim_run_excluded(const struct sim_kernel *k, bool *seen)
{
	for (uint32_t n = 0; n < k->run_count; n++)
		for (uint32_t i = 0; i < k->run[n].count; i++)
			seen[k->run[n].slot[i] - UP_MGLRU_PAGES] = true;
}

static int sim_peek_run(void *priv, struct up_ring_run_peek *query)
{
	struct sim_kernel *k = priv;
	bool seen[UP_MGLRU_PAGES] = { false };

	if (k->cools)
		k->cool_peek_ns = mono_ns();
	k->peeks++;
	CHECK(k->job_phase == 1 && query->view.seq == k->seq);
	CHECK(query->index == k->run_index && query->batches == k->run_count);
	sim_run_excluded(k, seen);
	for (uint32_t i = 32; i < k->pages[1]; i++)
		if (!seen[i] && !(k->cools && k->cool_hot && i == k->cool_bit))
			query->view.cold[i / 64] |= UINT64_C(1) << (i % 64);
	return k->peek_rc;
}

static int sim_cool_run(void *priv, struct up_ring_run_cool *query)
{
	struct sim_kernel *k = priv;
	bool seen[UP_MGLRU_PAGES] = { false };

	k->cools++;
	CHECK(k->job_phase == 1 && k->run_index == 1 && k->run_count == 4);
	CHECK(k->peeks == 1 && k->replacements == 1 && !k->trims);
	CHECK(query->index == k->run_index && query->batches == k->run_count && query->seq == k->seq);
	sim_run_excluded(k, seen);
	CHECK(k->cool_bit >= 32 && k->cool_bit < k->pages[1] && !seen[k->cool_bit]);
	query->marked[k->cool_bit / 64] = UINT64_C(1) << (k->cool_bit % 64);
	if (k->second_cool) {
		CHECK(k->second_cool < k->pages[1] && !seen[k->second_cool]);
		query->marked[k->second_cool / 64] |= UINT64_C(1) << (k->second_cool % 64);
	}
	/* Publish a real DONE at the new cursor before userspace gets the
	 * stale return. The partially assembled observation is unusable.
	 */
	if (k->cool_rc == -ESTALE)
		sim_finish_run(k, 0);
	k->cool_return_ns = mono_ns();
	return k->cool_rc;
}

static int sim_replace_suffix(struct sim_kernel *k, const struct up_ring_run_replace *next,
			      bool trim)
{
	bool seen[UP_MGLRU_PAGES] = { false };
	struct up_mglru_apply zero = { 0 };

	k->replacements++;
	k->trims += trim;
	CHECK(k->job_phase == 1 && next->index == k->run_index && next->batches == k->run_count);
	sim_run_excluded(k, seen);
	for (uint32_t n = 0; n < UP_RING_FILE_RUN_MAX; n++) {
		const struct up_mglru_apply *req = &next->cmd[n];

		if (n < k->run_index || n >= k->run_count) {
			CHECK(!memcmp(&zero, req, sizeof(zero)));
			continue;
		}
		CHECK(req->seq == k->seq && k->run[n].count == 32);
		if (trim && n + 1 == k->run_count)
			CHECK(req->count && req->count < 32);
		else
			CHECK(req->count == 32);
		for (uint32_t i = 0; i < req->count; i++) {
			uint32_t idx = req->slot[i] - UP_MGLRU_PAGES;

			if (idx < 32 || idx >= k->pages[1] || seen[idx])
				return -EINVAL;
			seen[idx] = true;
		}
	}
	if (!k->replace_rc)
		for (uint32_t n = k->run_index; n < k->run_count; n++)
			k->run[n] = next->cmd[n];
	/* A claim on either side of the commit publishes DONE before the
	 * ioctl returns. On -ESTALE the old order remains authoritative. */
	if (!k->defer_claim)
		sim_finish_run(k, 0);
	return k->replace_rc;
}

static int sim_replace_run(void *priv, const struct up_ring_run_replace *next)
{
	return sim_replace_suffix(priv, next, false);
}

static int sim_replace_trim(void *priv, const struct up_ring_run_replace *next)
{
	return sim_replace_suffix(priv, next, true);
}

static int sim_replace_spare(void *priv, const struct up_ring_run_spare *next)
{
	struct sim_kernel *k = priv;
	uint32_t idx = next->slot - UP_MGLRU_PAGES;

	k->spare_calls++;
	CHECK(!next->reserved && !k->spare_slot && k->cools == 1 && k->peeks == 2);
	CHECK(idx == k->cool_bit || idx == k->second_cool);
	for (unsigned i = next->run.index; i < k->run_count; i++)
		for (unsigned j = 0; j < next->run.cmd[i].count; j++)
			CHECK(next->run.cmd[i].slot[j] != next->slot);
	if (!k->replace_rc)
		k->spare_slot = next->slot;
	return sim_replace_suffix(k, &next->run, false);
}

static struct up_ring_client *sim_client(struct sim_kernel *k)
{
	struct up_ring_ops ops = {
		.refresh = sim_refresh,
		.resync = sim_resync,
		.check_poll = sim_poll,
		.arm = sim_arm,
		.cancel = sim_cancel,
		.priv = k,
		.arm_swap = sim_arm_swap,
		.arm_swap_spare = sim_arm_swap_spare,
		.arm_swap_file = sim_arm_swap_file,
		.arm_bg = sim_arm_bg,
		.drain = sim_drain,
		.arm_file_run = sim_arm_file_run,
		.arm_bg_swap = sim_arm_bg_swap,
		.peek = sim_peek,
		.replace = sim_replace,
		.peek_run = sim_peek_run,
		.replace_run = sim_replace_run,
		.replace_trim = sim_replace_trim,
		.cool_run = sim_cool_run,
		.replace_spare = sim_replace_spare,
	};
	int err = -1;
	struct up_ring_client *r = up_ring_open_custom(k->pfd[0], k->cq, k->sq, &ops, &err);

	CHECK(r != NULL && err == 0);
	return r;
}

/* Ensure transcript contains no raw hex addresses (only the 4 mask keys use 0x). */
static void check_no_address_leak(const char *log)
{
	const char *p = log;

	while ((p = strstr(p, "0x")) != NULL) {
		bool ok = (p >= log + 9 && !memcmp(p - 9, "isolated=", 9)) ||
			  (p >= log + 8 && !memcmp(p - 8, "pageout=", 8)) ||
			  (p >= log + 10 && !memcmp(p - 10, "reclaimed=", 10)) ||
			  (p >= log + 7 && !memcmp(p - 7, "recent=", 7));

		CHECK(ok);
		p += 2;
	}
}

static void test_multi_round_cold_reclaim_and_partial_accounting(void)
{
	struct sim_kernel k;
	struct up_ring_client *ring;
	struct rd_cfg cfg = {
		.ring_fd = 3,
		.interval_ms = 3,
		.hold_ms = 100,
		.batch = 8,
		.swappiness = 0,
		.max_samples = 11,
	};
	struct rd_ctx ctx;
	char *buf = NULL;
	size_t len = 0;
	FILE *out = open_memstream(&buf, &len);
	uint32_t i, cold_left = 0, hot_left = 0;
	int err = 0;

	sim_init(&k, CHG_PARTIAL_FIRST);
	ring = sim_client(&k);
	CHECK(rd_init(&ctx, &cfg, ring, k.sig_pfd[0], &err) == 0);
	CHECK(rd_run_loop(&ctx, out) == 0);
	fclose(out);

	CHECK(!k.hot_reclaimed_bug && !k.non_cold_nominated_bug);
	/* First batch reclaimed 6 of 8 (2 rejected); subsequent rounds reclaim the rest
	 * including the 2 rejected cold pages once aged back to min_seq! */
	for (i = 0; i < 32U; i++)
		hot_left += (k.live_state[1][i] & UP_MGLRU_PRESENT) != 0;
	for (i = 32U; i < 64U; i++)
		cold_left += (k.live_state[1][i] & UP_MGLRU_PRESENT) != 0;

	CHECK(hot_left == 32U);
	CHECK(ctx.confirmed_total == 32U - cold_left);
	CHECK(ctx.confirmed_total >= 30U);
	CHECK(ctx.rejected_total == 2U);
	CHECK(upm_get_stats(ctx.v)->reclaimed == ctx.confirmed_total);
	CHECK(upm_get_stats(ctx.v)->rejected[UPM_REJ_ACTIVATED] == 1U);
	CHECK(upm_get_stats(ctx.v)->rejected[UPM_REJ_BUSY] == 1U);
	CHECK(strstr(buf, "READY status=ok ") != NULL);
	CHECK(strstr(buf, "ARMED status=ok ") != NULL);
	CHECK(strstr(buf, "DONE status=ok code=0 ") != NULL);
	CHECK(strstr(buf, "EXIT status=ok reason=max_samples ") != NULL);
	check_no_address_leak(buf);

	rd_free(&ctx);
	up_ring_close(ring);
	sim_free(&k);
	free(buf);
}

static void test_hold_timeout_cancel_and_resume(void)
{
	struct sim_kernel k;
	struct up_ring_client *ring;
	struct rd_cfg cfg = {
		.ring_fd = 3,
		.interval_ms = 3,
		.hold_ms = 18,
		.batch = 8,
		.swappiness = 0,
		.max_dones = 2,
	};
	struct rd_ctx ctx;
	char *buf = NULL;
	size_t len = 0;
	FILE *out = open_memstream(&buf, &len);
	int err = 0;

	sim_init(&k, CHG_NONE_TIMEOUT);
	ring = sim_client(&k);
	CHECK(rd_init(&ctx, &cfg, ring, k.sig_pfd[0], &err) == 0);
	CHECK(rd_run_loop(&ctx, out) == 0);
	fclose(out);

	CHECK(k.cancels == 2U && ctx.canceled_total == 2U);
	CHECK(ctx.confirmed_total == 0 && ctx.rejected_total == 16U);
	CHECK(ctx.samples >= 4U);	/* resumed periodic REFRESH after first CANCEL */
	CHECK(!k.non_cold_nominated_bug);
	CHECK(strstr(buf, "DONE status=canceled code=-125 ") != NULL);
	CHECK(strstr(buf, "reason=timeout_cancel") != NULL);
	CHECK(strstr(buf, "EXIT status=ok reason=max_dones ") != NULL);
	check_no_address_leak(buf);

	rd_free(&ctx);
	up_ring_close(ring);
	sim_free(&k);
	free(buf);
}

static void test_pre_done_invalidation_no_busyloop_and_error_dones(void)
{
	struct sim_kernel k;
	struct up_ring_client *ring;
	struct rd_cfg cfg = {
		.ring_fd = 3,
		.interval_ms = 3,
		.hold_ms = 200,
		.batch = 8,
		.swappiness = 0,
		.max_dones = 3,
	};
	struct rd_ctx ctx;
	char *buf = NULL;
	size_t len = 0;
	FILE *out = open_memstream(&buf, &len);
	int err = 0;

	sim_init(&k, CHG_DELAYED_AFTER_INVAL);
	k.delayed_codes[0] = -EAGAIN;
	k.delayed_codes[1] = -ETIMEDOUT;
	k.delayed_codes[2] = 0;
	ring = sim_client(&k);
	CHECK(rd_init(&ctx, &cfg, ring, k.sig_pfd[0], &err) == 0);
	CHECK(rd_run_loop(&ctx, out) == 0);
	fclose(out);

	/* Muting ring_fd prevented a busy-loop across the three 12ms windows! */
	CHECK(ctx.muted_wakeups >= 3U);
	CHECK(k.poll_calls_while_armed < 40U);
	CHECK(ctx.confirmed_total == 8U && ctx.rejected_total == 16U);
	CHECK(strstr(buf, "DONE status=again code=-11 ") != NULL);
	CHECK(strstr(buf, "DONE status=timedout code=-110 ") != NULL);
	CHECK(strstr(buf, "DONE status=ok code=0 ") != NULL);
	check_no_address_leak(buf);

	rd_free(&ctx);
	up_ring_close(ring);
	sim_free(&k);
	free(buf);
}

static void test_signal_while_armed_revoke_and_gap_reset(void)
{
	/* 1. Signal arriving while ARMED cancels cleanly before exiting. */
	{
		struct sim_kernel k;
		struct up_ring_client *ring;
		struct rd_cfg cfg = {
			.ring_fd = 3,
			.interval_ms = 3,
			.hold_ms = 500,
			.batch = 8,
			.swappiness = 0,
		};
		struct rd_ctx ctx;
		char *buf = NULL;
		size_t len = 0;
		FILE *out = open_memstream(&buf, &len);
		int err = 0;

		sim_init(&k, CHG_SEND_SIGNAL);
		ring = sim_client(&k);
		CHECK(rd_init(&ctx, &cfg, ring, k.sig_pfd[0], &err) == 0);
		CHECK(rd_run_loop(&ctx, out) == 0);
		fclose(out);

		CHECK(k.job_phase == 0 && k.cancels == 1U);
		CHECK(strstr(buf, "reason=shutdown_cancel") != NULL);
		CHECK(strstr(buf, "EXIT status=ok reason=signal ") != NULL);
		check_no_address_leak(buf);

		rd_free(&ctx);
		up_ring_close(ring);
		sim_free(&k);
		free(buf);
	}

	/* 2. Sequence gap triggers MGLRU reset, and REVOKE exits boundedly. */
	{
		struct sim_kernel k;
		struct up_ring_client *ring;
		struct rd_cfg cfg = {
			.ring_fd = 3,
			.interval_ms = 3,
			.hold_ms = 100,
			.batch = 8,
			.swappiness = 0,
		};
		struct rd_ctx ctx;
		char *buf = NULL;
		size_t len = 0;
		FILE *out = open_memstream(&buf, &len);
		int err = 0;

		sim_init(&k, CHG_IMMEDIATE_OK);
		k.inject_gap_once = true;
		cfg.max_samples = 5;
		ring = sim_client(&k);
		CHECK(rd_init(&ctx, &cfg, ring, k.sig_pfd[0], &err) == 0);
		CHECK(rd_run_loop(&ctx, out) == 0);
		fclose(out);
		CHECK(ctx.resets == 1U && strstr(buf, " gap=1 ") != NULL);
		rd_free(&ctx);
		up_ring_close(ring);
		sim_free(&k);
		free(buf);
	}

	{
		struct sim_kernel k;
		struct up_ring_client *ring;
		struct rd_cfg cfg = {
			.ring_fd = 3,
			.interval_ms = 3,
			.hold_ms = 100,
			.batch = 8,
			.swappiness = 0,
		};
		struct rd_ctx ctx;
		char *buf = NULL;
		size_t len = 0;
		FILE *out = open_memstream(&buf, &len);
		int err = 0;

		sim_init(&k, CHG_REVOKE_AFTER_2);
		ring = sim_client(&k);
		CHECK(rd_init(&ctx, &cfg, ring, k.sig_pfd[0], &err) == 0);
		CHECK(rd_run_loop(&ctx, out) == 0);
		fclose(out);
		CHECK(strstr(buf, "EXIT status=revoked reason=revoked ") != NULL);
		rd_free(&ctx);
		up_ring_close(ring);
		sim_free(&k);
		free(buf);
	}
}

static int run_cli_case(const char *fd_arg, struct rd_cfg *cfg_out, bool *saw_usage_out)
{
	const char *argv[] = {
		"upager-ringd",
		"--ring-fd", fd_arg,
		"--interval-ms", "10",
		"--batch", "8",
		"--swappiness", "0",
	};
	char *buf = NULL;
	size_t len = 0;
	FILE *out = open_memstream(&buf, &len);
	int rc;

	CHECK(out != NULL);
	rc = rd_parse_cli(9, argv, cfg_out, out);
	fclose(out);
	if (saw_usage_out)
		*saw_usage_out = buf && strstr(buf, "ERROR status=usage ") != NULL;
	free(buf);
	return rc;
}

static void test_cli_and_fd_setsize_bounds(void)
{
	struct rd_cfg parsed;
	bool saw_usage = false;
	char s_low_ok[32], s_max_ok[32], s_at_lim[32], s_above_lim[32];
	int devnull;

	snprintf(s_max_ok, sizeof(s_max_ok), "%d", FD_SETSIZE - 1);
	snprintf(s_at_lim, sizeof(s_at_lim), "%d", FD_SETSIZE);
	snprintf(s_above_lim, sizeof(s_above_lim), "%d", FD_SETSIZE + 1);

	/* CLI early rejection of out-of-range / malformed --ring-fd values. */
	CHECK(run_cli_case(s_at_lim, &parsed, &saw_usage) == 2 && saw_usage);
	CHECK(run_cli_case(s_above_lim, &parsed, &saw_usage) == 2 && saw_usage);
	CHECK(run_cli_case("1048576", &parsed, &saw_usage) == 2 && saw_usage);
	CHECK(run_cli_case("-1", &parsed, &saw_usage) == 2 && saw_usage);
	CHECK(run_cli_case("+1", &parsed, &saw_usage) == 2 && saw_usage);
	CHECK(run_cli_case("", &parsed, &saw_usage) == 2 && saw_usage);

	devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
	CHECK(devnull >= 0 && devnull < FD_SETSIZE);
	snprintf(s_low_ok, sizeof(s_low_ok), "%d", devnull);
	CHECK(run_cli_case(s_low_ok, &parsed, &saw_usage) == 0 && !saw_usage &&
	      parsed.ring_fd == devnull);

	/* Boundary FD_SETSIZE - 1: accepted when open, covering CLI, custom_ring, and sig_fd. */
	if (fcntl(FD_SETSIZE - 1, F_GETFD) < 0 && errno == EBADF) {
		int bfd;

		CHECK(run_cli_case(s_max_ok, &parsed, &saw_usage) == 2 && saw_usage);
		bfd = fcntl(devnull, F_DUPFD_CLOEXEC, FD_SETSIZE - 1);
		if (bfd == FD_SETSIZE - 1) {
			CHECK(run_cli_case(s_max_ok, &parsed, &saw_usage) == 0 &&
			      parsed.ring_fd == FD_SETSIZE - 1);
			close(bfd);
		} else if (bfd >= 0) {
			close(bfd);
		}

		/* custom_ring poll_fd == FD_SETSIZE - 1 runs select() cleanly. */
		{
			struct sim_kernel k;
			struct up_ring_ops ops;
			struct up_ring_client *ring;
			struct rd_cfg cfg = {
				.ring_fd = 3,
				.interval_ms = 2,
				.hold_ms = 50,
				.batch = 4,
				.swappiness = 0,
				.max_samples = 1,
			};
			struct rd_ctx ctx;
			int hi_pfd, err = 0;

			sim_init(&k, CHG_IMMEDIATE_OK);
			hi_pfd = fcntl(k.pfd[0], F_DUPFD_CLOEXEC, FD_SETSIZE - 1);
			if (hi_pfd == FD_SETSIZE - 1) {
				char *buf = NULL;
				size_t len = 0;
				FILE *out = open_memstream(&buf, &len);

				ops = (struct up_ring_ops){
					.refresh = sim_refresh,
					.resync = sim_resync,
					.check_poll = sim_poll,
					.arm = sim_arm,
					.cancel = sim_cancel,
					.priv = &k,
				};
				ring = up_ring_open_custom(hi_pfd, k.cq, k.sq, &ops, &err);
				CHECK(ring != NULL && err == 0);
				CHECK(rd_init(&ctx, &cfg, ring, -1, &err) == 0);
				CHECK(rd_run_loop(&ctx, out) == 0);
				fclose(out);
				CHECK(strstr(buf, "EXIT status=ok reason=max_samples ") != NULL);
				rd_free(&ctx);
				up_ring_close(ring);
				free(buf);
			}
			if (hi_pfd >= 0)
				close(hi_pfd);
			sim_free(&k);
		}

		/* sig_fd == FD_SETSIZE - 1 wakes select() and exits cleanly on signal. */
		{
			struct sim_kernel k;
			struct up_ring_client *ring;
			struct rd_cfg cfg = {
				.ring_fd = 3,
				.interval_ms = 50,
				.hold_ms = 100,
				.batch = 4,
				.swappiness = 0,
			};
			struct rd_ctx ctx;
			int hi_sfd, err = 0;

			sim_init(&k, CHG_IMMEDIATE_OK);
			ring = sim_client(&k);
			hi_sfd = fcntl(k.sig_pfd[0], F_DUPFD_CLOEXEC, FD_SETSIZE - 1);
			if (hi_sfd == FD_SETSIZE - 1) {
				char *buf = NULL;
				size_t len = 0;
				FILE *out = open_memstream(&buf, &len);
				char sig = SIGINT;

				(void)!write(k.sig_pfd[1], &sig, 1);
				CHECK(rd_init(&ctx, &cfg, ring, hi_sfd, &err) == 0);
				CHECK(rd_run_loop(&ctx, out) == 0);
				fclose(out);
				CHECK(strstr(buf, "EXIT status=ok reason=signal ") != NULL);
				rd_free(&ctx);
				free(buf);
			}
			if (hi_sfd >= 0)
				close(hi_sfd);
			up_ring_close(ring);
			sim_free(&k);
		}
	}

	/* rd_init & pre-FD_SET checks across ring, signal, timer, and custom_ring. */
	{
		struct sim_kernel k;
		struct up_ring_ops ops;
		struct up_ring_client *ring_neg, *ring_hi, *ring_ok;
		struct rd_cfg cfg = {
			.ring_fd = FD_SETSIZE,
			.interval_ms = 2,
			.hold_ms = 50,
			.batch = 4,
			.swappiness = 0,
			.max_samples = 1,
		};
		struct rd_ctx ctx;
		int err = 0;

		sim_init(&k, CHG_IMMEDIATE_OK);
		ops = (struct up_ring_ops){
			.refresh = sim_refresh,
			.resync = sim_resync,
			.check_poll = sim_poll,
			.arm = sim_arm,
			.cancel = sim_cancel,
			.priv = &k,
		};

		/* 1. Real ring_fd out of range (< 0 or >= FD_SETSIZE) rejected by rd_init. */
		CHECK(rd_init(&ctx, &cfg, NULL, -1, &err) == -1 && err == -EINVAL);
		cfg.ring_fd = -1;
		CHECK(rd_init(&ctx, &cfg, NULL, -1, &err) == -1 && err == -EINVAL);
		cfg.ring_fd = 3;

		/* 2. Signal fd >= FD_SETSIZE rejected by rd_init. */
		ring_ok = sim_client(&k);
		CHECK(rd_init(&ctx, &cfg, ring_ok, FD_SETSIZE, &err) == -1 && err == -EINVAL);
		CHECK(rd_init(&ctx, &cfg, ring_ok, FD_SETSIZE + 5, &err) == -1 && err == -EINVAL);

		/* 3. custom_ring poll_fd >= FD_SETSIZE rejected by rd_init; poll_fd == -1 allowed. */
		ring_hi = up_ring_open_custom(FD_SETSIZE, k.cq, k.sq, &ops, &err);
		CHECK(ring_hi != NULL && err == 0);
		CHECK(rd_init(&ctx, &cfg, ring_hi, -1, &err) == -1 && err == -EINVAL);

		ring_neg = up_ring_open_custom(-1, k.cq, k.sq, &ops, &err);
		CHECK(ring_neg != NULL && err == 0);
		CHECK(rd_init(&ctx, &cfg, ring_neg, -1, &err) == 0);
		{
			char *buf = NULL;
			size_t len = 0;
			FILE *out = open_memstream(&buf, &len);

			CHECK(rd_run_loop(&ctx, out) == 0);
			fclose(out);
			CHECK(strstr(buf, "EXIT status=ok reason=max_samples ") != NULL);
			free(buf);
		}
		rd_free(&ctx);

		/* 4. Pre-FD_SET guard in rd_run_loop catches mutated timer, sig, and ring fds. */
		CHECK(rd_init(&ctx, &cfg, ring_ok, -1, &err) == 0);
		{
			int saved_tfd = ctx.timer_fd;
			char *buf = NULL;
			size_t len = 0;
			FILE *out;

			ctx.timer_fd = FD_SETSIZE;
			out = open_memstream(&buf, &len);
			CHECK(rd_run_loop(&ctx, out) == 1);
			fclose(out);
			CHECK(strstr(buf, "EXIT status=error reason=fatal ") != NULL);
			free(buf);

			buf = NULL;
			len = 0;
			ctx.timer_fd = -1;
			out = open_memstream(&buf, &len);
			CHECK(rd_run_loop(&ctx, out) == 1);
			fclose(out);
			CHECK(strstr(buf, "EXIT status=error reason=fatal ") != NULL);
			free(buf);

			buf = NULL;
			len = 0;
			ctx.timer_fd = saved_tfd;
			ctx.sig_fd = FD_SETSIZE;
			out = open_memstream(&buf, &len);
			CHECK(rd_run_loop(&ctx, out) == 1);
			fclose(out);
			CHECK(strstr(buf, "EXIT status=error reason=fatal ") != NULL);
			free(buf);

			buf = NULL;
			len = 0;
			ctx.sig_fd = -1;
			ctx.ring = ring_hi;
			out = open_memstream(&buf, &len);
			CHECK(rd_run_loop(&ctx, out) == 1);
			fclose(out);
			CHECK(strstr(buf, "EXIT status=error reason=fatal ") != NULL);
			free(buf);

			ctx.ring = ring_ok;
		}
		rd_free(&ctx);

		/* 5. Real open fd >= FD_SETSIZE: CLI early reject, real ring_fd reject,
		 *    and real timerfd_create() >= FD_SETSIZE reject without fd leak. */
		{
			struct rlimit rl;

			if (getrlimit(RLIMIT_NOFILE, &rl) == 0 &&
			    rl.rlim_max > (rlim_t)FD_SETSIZE) {
				struct rlimit raised = rl;
				rlim_t want = (rlim_t)FD_SETSIZE + 32;
				int hi_open;

				raised.rlim_cur = rl.rlim_max < want ? rl.rlim_max : want;
				if (setrlimit(RLIMIT_NOFILE, &raised) == 0) {
					hi_open = fcntl(devnull, F_DUPFD_CLOEXEC, FD_SETSIZE);
					if (hi_open >= FD_SETSIZE) {
						char s_hi[32];

						CHECK(fcntl(hi_open, F_GETFD) >= 0);
						snprintf(s_hi, sizeof(s_hi), "%d", hi_open);
						CHECK(run_cli_case(s_hi, &parsed, &saw_usage) == 2 &&
						      saw_usage);
						cfg.ring_fd = hi_open;
						CHECK(rd_init(&ctx, &cfg, NULL, -1, &err) == -1 &&
						      err == -EINVAL);
						cfg.ring_fd = 3;
						close(hi_open);
					}

					/* Exhaust fds < FD_SETSIZE so timerfd_create() >= FD_SETSIZE. */
					{
						int *fill = calloc((size_t)FD_SETSIZE + 8U,
								   sizeof(*fill));
						size_t nfill = 0, idx;
						bool filled_low = false;

						if (fill) {
							while (nfill < (size_t)FD_SETSIZE + 8U) {
								int dfd = dup(devnull);

								if (dfd < 0)
									break;
								if (dfd >= FD_SETSIZE) {
									close(dfd);
									filled_low = true;
									break;
								}
								fill[nfill++] = dfd;
							}
							if (filled_low) {
								CHECK(rd_init(&ctx, &cfg, ring_ok,
									      -1, &err) == -1 &&
								      err == -EINVAL);
								CHECK(fcntl(FD_SETSIZE, F_GETFD) < 0 &&
								      errno == EBADF);
							}
							for (idx = 0; idx < nfill; idx++)
								close(fill[idx]);
							free(fill);
						}
					}
					(void)setrlimit(RLIMIT_NOFILE, &rl);
				}
			}
		}

		up_ring_close(ring_neg);
		up_ring_close(ring_hi);
		up_ring_close(ring_ok);
		sim_free(&k);
	}

	close(devnull);
}

static void test_armed_revoke_cancel_ebusy_and_unsettled_exit(void)
{
	/* 1. Unconsumed when revoked: HUP/ERR keeps armed accounting, actively executes
	 *    UP_RING_CANCEL -> real -ECANCELED DONE (no synthetic -ESTALE), and exits revoked. */
	{
		struct sim_kernel k;
		struct up_ring_client *ring;
		struct rd_cfg cfg = {
			.ring_fd = 3,
			.interval_ms = 3,
			.hold_ms = 800,
			.batch = 8,
			.swappiness = 0,
		};
		struct rd_ctx ctx;
		char *buf = NULL;
		size_t len = 0;
		FILE *out = open_memstream(&buf, &len);
		int err = 0;

		sim_init(&k, CHG_REVOKE_WHILE_ARMED_IDLE);
		ring = sim_client(&k);
		CHECK(rd_init(&ctx, &cfg, ring, k.sig_pfd[0], &err) == 0);
		CHECK(rd_run_loop(&ctx, out) == 0);
		fclose(out);

		CHECK(k.job_phase == 0 && k.cancels == 1U);
		CHECK(ctx.armed_total == 1U && ctx.dones == 1U && ctx.canceled_total == 1U);
		CHECK(ctx.confirmed_total == 0U && ctx.rejected_total == 8U);
		CHECK(ctx.unsettled_picks == 0U && upm_selected_count(ctx.v) == 0U);
		CHECK(strstr(buf, "DONE status=canceled code=-125 ") != NULL);
		CHECK(strstr(buf, "reason=revoke_cancel") != NULL);
		CHECK(strstr(buf, "status=stale") == NULL);
		CHECK(strstr(buf, "UNSETTLED ") == NULL);
		CHECK(strstr(buf, "EXIT status=revoked reason=revoked ") != NULL);
		check_no_address_leak(buf);

		rd_free(&ctx);
		up_ring_close(ring);
		sim_free(&k);
		free(buf);
	}

	/* 2. Actively running (-EBUSY) when revoked, then real CQ DONE arrives within
	 *    bounded retries: settles real reclaimed/rejected counts and exits revoked. */
	{
		struct sim_kernel k;
		struct up_ring_client *ring;
		struct rd_cfg cfg = {
			.ring_fd = 3,
			.interval_ms = 3,
			.hold_ms = 800,
			.batch = 8,
			.swappiness = 0,
			.max_cancel_retries = 10,
		};
		struct rd_ctx ctx;
		char *buf = NULL;
		size_t len = 0;
		FILE *out = open_memstream(&buf, &len);
		int err = 0;

		sim_init(&k, CHG_REVOKE_WHILE_RUNNING_OK);
		k.finish_after_ebusy = 3U;
		ring = sim_client(&k);
		CHECK(rd_init(&ctx, &cfg, ring, k.sig_pfd[0], &err) == 0);
		CHECK(rd_run_loop(&ctx, out) == 0);
		fclose(out);

		CHECK(k.job_phase == 0 && k.cancel_ebusy == 3U && k.cancels == 0U);
		CHECK(k.poll_calls_while_armed < 20U);	/* muted HUP prevented busy-spin */
		CHECK(ctx.armed_total == 1U && ctx.dones == 1U && ctx.canceled_total == 0U);
		CHECK(ctx.confirmed_total == 6U && ctx.rejected_total == 2U);
		CHECK(ctx.unsettled_picks == 0U && upm_selected_count(ctx.v) == 0U);
		CHECK(upm_get_stats(ctx.v)->reclaimed == 6U);
		CHECK(strstr(buf, "DONE status=ok code=0 ") != NULL);
		CHECK(strstr(buf, "confirmed=6 rejected=2 reason=charge") != NULL);
		CHECK(strstr(buf, "status=stale") == NULL);
		CHECK(strstr(buf, "UNSETTLED ") == NULL);
		CHECK(strstr(buf, "EXIT status=revoked reason=revoked ") != NULL);
		check_no_address_leak(buf);

		rd_free(&ctx);
		up_ring_close(ring);
		sim_free(&k);
		free(buf);
	}

	/* 3. Actively running (-EBUSY) when revoked and still unfinished at retry limit:
	 *    must NOT emit fake DONE or charge; must report UNSETTLED and exit failure. */
	{
		struct sim_kernel k;
		struct up_ring_client *ring;
		struct rd_cfg cfg = {
			.ring_fd = 3,
			.interval_ms = 3,
			.hold_ms = 800,
			.batch = 8,
			.swappiness = 0,
			.max_cancel_retries = 5,
		};
		struct rd_ctx ctx;
		char *buf = NULL;
		size_t len = 0;
		FILE *out = open_memstream(&buf, &len);
		int err = 0;

		sim_init(&k, CHG_REVOKE_WHILE_RUNNING_STUCK);
		ring = sim_client(&k);
		CHECK(rd_init(&ctx, &cfg, ring, k.sig_pfd[0], &err) == 0);
		CHECK(rd_run_loop(&ctx, out) == 1);
		fclose(out);

		CHECK(k.cancel_ebusy == 5U && k.cancels == 0U);
		CHECK(up_ring_is_armed(ring) && up_ring_is_revoked(ring));
		CHECK(ctx.armed_total == 1U && ctx.dones == 0U && ctx.canceled_total == 0U);
		CHECK(ctx.confirmed_total == 0U && ctx.rejected_total == 0U);
		CHECK(ctx.unsettled_picks == 8U && upm_selected_count(ctx.v) == 8U);
		CHECK(strstr(buf, "\nDONE ") == NULL);
		CHECK(strstr(buf, "reason=charge") == NULL);
		CHECK(strstr(buf, "status=stale") == NULL);
		CHECK(strstr(buf, "UNSETTLED status=error errno=16 epoch=3 count=8 ") != NULL);
		CHECK(strstr(buf, "retries=5 reason=revoke_busy") != NULL);
		CHECK(strstr(buf, "EXIT status=error reason=unsettled ") != NULL);
		CHECK(strstr(buf, " unsettled=8\n") != NULL);
		check_no_address_leak(buf);

		rd_free(&ctx);
		up_ring_close(ring);
		sim_free(&k);
		free(buf);
	}

	/* 4. Hold-timeout and signal shutdown hitting persistent -EBUSY past retry limit
	 *    also report UNSETTLED and exit with failure without fake -ESTALE DONE. */
	{
		struct sim_kernel k;
		struct up_ring_client *ring;
		struct rd_cfg cfg = {
			.ring_fd = 3,
			.interval_ms = 3,
			.hold_ms = 12,
			.batch = 8,
			.swappiness = 0,
			.max_cancel_retries = 4,
		};
		struct rd_ctx ctx;
		char *buf = NULL;
		size_t len = 0;
		FILE *out = open_memstream(&buf, &len);
		int err = 0;

		sim_init(&k, CHG_TIMEOUT_WHILE_RUNNING_STUCK);
		ring = sim_client(&k);
		CHECK(rd_init(&ctx, &cfg, ring, k.sig_pfd[0], &err) == 0);
		CHECK(rd_run_loop(&ctx, out) == 1);
		fclose(out);

		CHECK(k.cancel_ebusy == 4U && ctx.dones == 0U && ctx.unsettled_picks == 8U);
		CHECK(strstr(buf, "\nDONE ") == NULL);
		CHECK(strstr(buf, "UNSETTLED status=error errno=16 ") != NULL);
		CHECK(strstr(buf, "retries=4 reason=cancel_busy") != NULL);
		CHECK(strstr(buf, "EXIT status=error reason=unsettled ") != NULL);
		check_no_address_leak(buf);

		rd_free(&ctx);
		up_ring_close(ring);
		sim_free(&k);
		free(buf);
	}

	{
		struct sim_kernel k;
		struct up_ring_client *ring;
		struct rd_cfg cfg = {
			.ring_fd = 3,
			.interval_ms = 3,
			.hold_ms = 500,
			.batch = 8,
			.swappiness = 0,
			.max_cancel_retries = 4,
		};
		struct rd_ctx ctx;
		char *buf = NULL;
		size_t len = 0;
		FILE *out = open_memstream(&buf, &len);
		int err = 0;

		sim_init(&k, CHG_SIGNAL_WHILE_RUNNING_STUCK);
		ring = sim_client(&k);
		CHECK(rd_init(&ctx, &cfg, ring, k.sig_pfd[0], &err) == 0);
		CHECK(rd_run_loop(&ctx, out) == 1);
		fclose(out);

		CHECK(k.cancel_ebusy == 4U && ctx.dones == 0U && ctx.unsettled_picks == 8U);
		CHECK(strstr(buf, "\nDONE ") == NULL);
		CHECK(strstr(buf, "UNSETTLED status=error errno=16 ") != NULL);
		CHECK(strstr(buf, "retries=4 reason=shutdown_busy") != NULL);
		CHECK(strstr(buf, "EXIT status=error reason=unsettled ") != NULL);
		check_no_address_leak(buf);

		rd_free(&ctx);
		up_ring_close(ring);
		sim_free(&k);
		free(buf);
	}
}

static void sim_setup_anon_swap(struct sim_kernel *k, enum anon_sim_case ac)
{
	uint32_t i;

	sim_init(k, CHG_IMMEDIATE_OK);
	k->wl = WL_ANON_SWAP;
	k->anon_case = ac;
	k->pages[0] = 64;
	k->pages[1] = 32;
	for (i = 0; i < 64U; i++) {
		k->live_state[0][i] = UP_MGLRU_PRESENT | UP_MGLRU_YOUNG |
				      UP_MGLRU_ELIGIBLE | UP_MGLRU_DIRTY |
				      UP_MGLRU_ACTIVE;
		k->live_pa[i] = sim_pa(i + 1U);
	}
	for (i = 0; i < 32U; i++) {
		k->live_state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_YOUNG |
				      UP_MGLRU_ELIGIBLE | UP_MGLRU_ACTIVE;
		k->live_pa[UP_MGLRU_PAGES + i] = sim_pa(1000U + i);
	}
}

static void test_anon_arm_swap_and_drain_cycle(void)
{
	struct sim_kernel k;
	struct up_ring_client *ring;
	struct rd_cfg cfg = {
		.ring_fd = 3,
		.interval_ms = 3,
		.hold_ms = 120,
		.batch = 8,
		.swappiness = 100,	/* verifies anon mode overrides to homogeneous anon */
		.max_dones = 2,
		.mode = RD_MODE_ANON,
		.drain_enabled = true,
		.drain_ms = 8,
	};
	struct rd_ctx ctx;
	char *buf = NULL;
	size_t len = 0;
	FILE *out = open_memstream(&buf, &len);
	uint32_t i, hot_anon_pres = 0, file_pres = 0;
	const char *p_done1, *p_drain1;
	int err = 0;

	sim_setup_anon_swap(&k, ANON_PARTIAL_AND_DRAIN);
	ring = sim_client(&k);
	CHECK(rd_init(&ctx, &cfg, ring, k.sig_pfd[0], &err) == 0);
	CHECK(rd_run_loop(&ctx, out) == 0);
	fclose(out);

	CHECK(!k.hot_reclaimed_bug && !k.non_cold_nominated_bug && !k.drain_proto_bug);
	/* No REFRESH may ever occur during the --drain-ms timer wait! */
	CHECK(k.refreshes_while_drain_avail == 0U);
	CHECK(k.arm_swaps == 2U && k.arms == 0U && k.arm_bgs == 0U && k.drains == 2U);

	for (i = 0; i < 32U; i++) {
		hot_anon_pres += ((k.live_state[0][i] & UP_MGLRU_PRESENT) &&
				  !(k.live_state[0][i] & UP_MGLRU_SWAPPED));
		file_pres += (k.live_state[1][i] & UP_MGLRU_PRESENT) != 0;
	}
	CHECK(hot_anon_pres == 32U && file_pres == 32U);

	/* Wave 1: 2 charge confirmed + 4 drain confirmed = 6 confirmed, 1 recent + 1 busy = 2 rejected.
	 * Wave 2: 2 charge confirmed + 6 drain confirmed = 8 confirmed, 0 rejected. */
	CHECK(ctx.confirm_errors == 0U);
	CHECK(ctx.charge_confirmed_total == 4U);
	CHECK(ctx.drain_runs_total == 2U);
	CHECK(ctx.drain_confirmed_total == 10U);
	CHECK(ctx.drain_unreclaimed_total == 1U);
	CHECK(ctx.confirmed_total == 14U);
	CHECK(ctx.rejected_total == 2U);
	CHECK(upm_selected_count(ctx.v) == 0U && upm_selfcheck(ctx.v) == 0);
	CHECK(upm_get_stats(ctx.v)->reclaimed == 14U);
	CHECK(upm_get_stats(ctx.v)->rejected[UPM_REJ_ACTIVATED] == 1U);
	CHECK(upm_get_stats(ctx.v)->rejected[UPM_REJ_BUSY] == 1U);

	CHECK(strstr(buf, "READY status=ok window=4 ring_fd=3 interval_ms=3 hold_ms=120 "
			  "swappiness=100 batch=8 slots=16384 mode=anon drain=1 drain_ms=8\n") != NULL);
	p_done1 = strstr(buf, "DONE status=ok code=0 ");
	p_drain1 = strstr(buf, "DRAIN status=ok code=0 ");
	CHECK(p_done1 != NULL && p_drain1 != NULL && p_done1 < p_drain1);
	CHECK(strstr(buf, "confirmed=2 rejected=1 reason=charge pending=5 pageout_unreclaimed=5\n") != NULL);
	CHECK(strstr(buf, "reclaimed=0x00000017 recent=0x00000000 charge_confirmed=2 "
			  "drain_confirmed=4 unreclaimed=1 rejected=1 reason=drain\n") != NULL);
	CHECK(strstr(buf, " charge_confirmed=4 drain_runs=2 drain_confirmed=10 "
			  "drain_unreclaimed=1\n") != NULL);
	check_no_address_leak(buf);

	rd_free(&ctx);
	up_ring_close(ring);
	sim_free(&k);
	free(buf);
}

static void test_anon_drain_estale_no_candidates_and_shutdown(void)
{
	/* 1. DRAIN returning -ESTALE (mapping invalidation during wait) is legal and non-fatal. */
	{
		struct sim_kernel k;
		struct up_ring_client *ring;
		struct rd_cfg cfg = {
			.ring_fd = 3,
			.interval_ms = 3,
			.hold_ms = 120,
			.batch = 8,
			.swappiness = 201,
			.max_dones = 2,
			.mode = RD_MODE_ANON,
			.drain_enabled = true,
			.drain_ms = 5,
		};
		struct rd_ctx ctx;
		char *buf = NULL;
		size_t len = 0;
		FILE *out = open_memstream(&buf, &len);
		int err = 0;

		sim_setup_anon_swap(&k, ANON_DRAIN_ESTALE);
		ring = sim_client(&k);
		CHECK(rd_init(&ctx, &cfg, ring, k.sig_pfd[0], &err) == 0);
		CHECK(rd_run_loop(&ctx, out) == 0);
		fclose(out);

		CHECK(!k.non_cold_nominated_bug && !k.drain_proto_bug);
		CHECK(k.arm_swaps == 2U && k.drains == 2U);
		CHECK(ctx.charge_confirmed_total == 0U);
		CHECK(ctx.drain_confirmed_total == 8U);		/* wave 1 stale (0), wave 2 ok (8) */
		CHECK(ctx.drain_unreclaimed_total == 8U);
		CHECK(ctx.rejected_total == 8U);
		CHECK(upm_selected_count(ctx.v) == 0U && upm_selfcheck(ctx.v) == 0);
		CHECK(strstr(buf, "DRAIN status=stale code=-116 ") != NULL);
		CHECK(strstr(buf, "DRAIN status=ok code=0 ") != NULL);
		CHECK(strstr(buf, "EXIT status=ok reason=max_dones ") != NULL);
		check_no_address_leak(buf);

		rd_free(&ctx);
		up_ring_close(ring);
		sim_free(&k);
		free(buf);
	}

	/* 2. Empty (pageout & ~reclaimed) emits DRAIN status=none without calling UP_RING_DRAIN. */
	{
		struct sim_kernel k;
		struct up_ring_client *ring;
		struct rd_cfg cfg = {
			.ring_fd = 3,
			.interval_ms = 3,
			.hold_ms = 120,
			.batch = 8,
			.swappiness = 201,
			.max_dones = 2,
			.mode = RD_MODE_ANON,
			.drain_enabled = true,
			.drain_ms = 0,
		};
		struct rd_ctx ctx;
		char *buf = NULL;
		size_t len = 0;
		FILE *out = open_memstream(&buf, &len);
		int err = 0;

		sim_setup_anon_swap(&k, ANON_NO_CANDIDATES);
		ring = sim_client(&k);
		CHECK(rd_init(&ctx, &cfg, ring, k.sig_pfd[0], &err) == 0);
		CHECK(rd_run_loop(&ctx, out) == 0);
		fclose(out);

		CHECK(k.arm_swaps == 2U && k.drains == 0U);
		CHECK(ctx.charge_confirmed_total == 8U && ctx.drain_runs_total == 0U);
		CHECK(ctx.drain_confirmed_total == 0U && ctx.drain_unreclaimed_total == 0U);
		CHECK(upm_selected_count(ctx.v) == 0U && upm_selfcheck(ctx.v) == 0);
		CHECK(strstr(buf, "DRAIN status=none code=0 ") != NULL);
		CHECK(strstr(buf, "reason=no_candidates\n") != NULL);
		check_no_address_leak(buf);

		rd_free(&ctx);
		up_ring_close(ring);
		sim_free(&k);
		free(buf);
	}

	/* 3. Signal arriving during --drain-ms timer wait cancels pending DRAIN cleanly. */
	{
		struct sim_kernel k;
		struct up_ring_client *ring;
		struct rd_cfg cfg = {
			.ring_fd = 3,
			.interval_ms = 3,
			.hold_ms = 120,
			.batch = 8,
			.swappiness = 201,
			.mode = RD_MODE_ANON,
			.drain_enabled = true,
			.drain_ms = 500,
		};
		struct rd_ctx ctx;
		char *buf = NULL;
		size_t len = 0;
		FILE *out = open_memstream(&buf, &len);
		int err = 0;

		sim_setup_anon_swap(&k, ANON_SIGNAL_DURING_DRAIN);
		ring = sim_client(&k);
		CHECK(rd_init(&ctx, &cfg, ring, k.sig_pfd[0], &err) == 0);
		CHECK(rd_run_loop(&ctx, out) == 0);
		fclose(out);

		CHECK(k.arm_swaps == 1U && k.drains == 0U);
		CHECK(ctx.charge_confirmed_total == 2U && ctx.rejected_total == 6U);
		CHECK(ctx.drain_unreclaimed_total == 6U);
		CHECK(upm_selected_count(ctx.v) == 0U && upm_selfcheck(ctx.v) == 0);
		CHECK(strstr(buf, "DRAIN status=canceled code=-125 ") != NULL);
		CHECK(strstr(buf, "reason=shutdown_cancel\n") != NULL);
		CHECK(strstr(buf, "EXIT status=ok reason=signal ") != NULL);
		check_no_address_leak(buf);

		rd_free(&ctx);
		up_ring_close(ring);
		sim_free(&k);
		free(buf);
	}

	/* 4. Anon mode without --drain-ms never issues DRAIN and settles immediately at DONE. */
	{
		struct sim_kernel k;
		struct up_ring_client *ring;
		struct rd_cfg cfg = {
			.ring_fd = 3,
			.interval_ms = 3,
			.hold_ms = 120,
			.batch = 8,
			.swappiness = 201,
			.max_dones = 1,
			.mode = RD_MODE_ANON,
			.drain_enabled = false,
		};
		struct rd_ctx ctx;
		char *buf = NULL;
		size_t len = 0;
		FILE *out = open_memstream(&buf, &len);
		int err = 0;

		sim_setup_anon_swap(&k, ANON_PARTIAL_AND_DRAIN);
		ring = sim_client(&k);
		CHECK(rd_init(&ctx, &cfg, ring, k.sig_pfd[0], &err) == 0);
		CHECK(rd_run_loop(&ctx, out) == 0);
		fclose(out);

		CHECK(k.arm_swaps == 1U && k.drains == 0U);
		CHECK(ctx.confirmed_total == 2U && ctx.rejected_total == 6U);
		CHECK(ctx.drain_unreclaimed_total == 5U);
		CHECK(upm_selected_count(ctx.v) == 0U);
		CHECK(strstr(buf, "mode=anon drain=0 drain_ms=0\n") != NULL);
		CHECK(strstr(buf, "confirmed=2 rejected=6 reason=charge pending=0 "
				  "pageout_unreclaimed=5\n") != NULL);
		CHECK(strstr(buf, "\nDRAIN ") == NULL);
		check_no_address_leak(buf);

		rd_free(&ctx);
		up_ring_close(ring);
		sim_free(&k);
		free(buf);
	}
}

static void test_bg_inactive_file_only_and_cli_modes(void)
{
	/* 1. Background mode selects ONLY inactive cold file slots via UP_RING_ARM_BG. */
	{
		struct sim_kernel k;
		struct up_ring_client *ring;
		struct rd_cfg cfg = {
			.ring_fd = 3,
			.interval_ms = 3,
			.hold_ms = 120,
			.batch = 8,
			.swappiness = 100,	/* verifies bg mode forces file-only */
			.max_samples = 6,
			.mode = RD_MODE_BG,
		};
		struct rd_ctx ctx;
		char *buf = NULL;
		size_t len = 0;
		FILE *out = open_memstream(&buf, &len);
		uint32_t i, active_file_pres = 0, inactive_file_pres = 0;
		int err = 0;

		sim_init(&k, CHG_IMMEDIATE_OK);
		k.wl = WL_BG_INACTIVE_FILE;
		/* [0..15] hot active, [16..47] cold YOUNG=0 but ACTIVE=1, [48..63] cold inactive */
		for (i = 0; i < 48U; i++) {
			k.live_state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE |
					     UP_MGLRU_ACTIVE | (i < 16U ? UP_MGLRU_YOUNG : 0);
		}
		for (i = 48U; i < 64U; i++)
			k.live_state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE;

		ring = sim_client(&k);
		CHECK(rd_init(&ctx, &cfg, ring, k.sig_pfd[0], &err) == 0);
		CHECK(rd_run_loop(&ctx, out) == 0);
		fclose(out);

		CHECK(!k.non_cold_nominated_bug && !k.hot_reclaimed_bug);
		CHECK(k.arm_bgs == 2U && k.arms == 0U && k.arm_swaps == 0U);
		for (i = 0; i < 48U; i++)
			active_file_pres += (k.live_state[1][i] & UP_MGLRU_PRESENT) != 0;
		for (i = 48U; i < 64U; i++)
			inactive_file_pres += (k.live_state[1][i] & UP_MGLRU_PRESENT) != 0;
		CHECK(active_file_pres == 48U && inactive_file_pres == 0U);
		CHECK(ctx.confirmed_total == 16U && ctx.rejected_total == 0U);
		/* After the 16 inactive cold pages are reclaimed, sample 5 scans the
		 * 32 cold-but-ACTIVE file pages at min_seq and skips all of them! */
		CHECK(upm_get_stats(ctx.v)->ineligible_moves >= 32U);
		CHECK(strstr(buf, "mode=bg drain=0 drain_ms=0\n") != NULL);
		CHECK(strstr(buf, "reason=kswapd\n") != NULL);
		check_no_address_leak(buf);

		rd_free(&ctx);
		up_ring_close(ring);
		sim_free(&k);
		free(buf);
	}

	/* 2. CLI validation for --mode and --drain-ms combinations. */
	{
		struct rd_cfg parsed;
		int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
		char s_fd[32];

		CHECK(devnull >= 0 && devnull < FD_SETSIZE);
		snprintf(s_fd, sizeof(s_fd), "%d", devnull);

		{
			const char *argv_ok1[] = {
				"upager-ringd", "--ring-fd", s_fd, "--interval-ms", "10",
				"--batch", "8", "--swappiness", "201",
				"--drain-ms", "50", "--mode", "anon",
			};
			char *b = NULL;
			size_t l = 0;
			FILE *o = open_memstream(&b, &l);

			CHECK(rd_parse_cli(13, argv_ok1, &parsed, o) == 0);
			fclose(o);
			free(b);
			CHECK(parsed.mode == RD_MODE_ANON && parsed.drain_enabled &&
			      parsed.drain_ms == 50U);
		}
		{
			const char *argv_ok2[] = {
				"upager-ringd", "--ring-fd", s_fd, "--interval-ms", "10",
				"--batch", "8", "--swappiness", "0", "--mode", "bg",
			};
			char *b = NULL;
			size_t l = 0;
			FILE *o = open_memstream(&b, &l);

			CHECK(rd_parse_cli(11, argv_ok2, &parsed, o) == 0);
			fclose(o);
			free(b);
			CHECK(parsed.mode == RD_MODE_BG && !parsed.drain_enabled);
		}
		{
			/* --drain-ms without --mode anon must fail with usage error (2). */
			const char *argv_bad1[] = {
				"upager-ringd", "--ring-fd", s_fd, "--interval-ms", "10",
				"--batch", "8", "--swappiness", "0", "--drain-ms", "50",
			};
			const char *argv_bad2[] = {
				"upager-ringd", "--ring-fd", s_fd, "--interval-ms", "10",
				"--batch", "8", "--swappiness", "0",
				"--mode", "bg", "--drain-ms", "50",
			};
			const char *argv_bad3[] = {
				"upager-ringd", "--ring-fd", s_fd, "--interval-ms", "10",
				"--batch", "8", "--swappiness", "201",
				"--mode", "anon", "--drain-ms", "9001",
			};
			const char *argv_bad4[] = {
				"upager-ringd", "--ring-fd", s_fd, "--interval-ms", "10",
				"--batch", "8", "--swappiness", "0", "--mode", "swap",
			};
			char *b = NULL;
			size_t l = 0;
			FILE *o;

			o = open_memstream(&b, &l);
			CHECK(rd_parse_cli(11, argv_bad1, &parsed, o) == 2);
			fclose(o);
			CHECK(b && strstr(b, "ERROR status=usage ") != NULL);
			free(b);

			b = NULL;
			l = 0;
			o = open_memstream(&b, &l);
			CHECK(rd_parse_cli(13, argv_bad2, &parsed, o) == 2);
			fclose(o);
			free(b);

			b = NULL;
			l = 0;
			o = open_memstream(&b, &l);
			CHECK(rd_parse_cli(13, argv_bad3, &parsed, o) == 2);
			fclose(o);
			free(b);

			b = NULL;
			l = 0;
			o = open_memstream(&b, &l);
			CHECK(rd_parse_cli(11, argv_bad4, &parsed, o) == 2);
			fclose(o);
			free(b);
		}
		close(devnull);
	}
}

static void test_bg_swap_mode(void)
{
	for (unsigned trial = 0; trial < 2; trial++) {
		struct sim_kernel k;
		struct up_ring_client *r;
		struct rd_ctx c;
		struct rd_cfg cfg = {
			.ring_fd = 3, .interval_ms = 2, .hold_ms = 50, .batch = 8,
			.mode = RD_MODE_BG_ANON, .drain_enabled = true, .drain_ms = 2,
			.max_samples = 8, .max_dones = 1,
		};
		int err;
		char *buf = NULL;
		size_t len = 0;
		FILE *out = open_memstream(&buf, &len);

		sim_setup_anon_swap(&k, ANON_PARTIAL_AND_DRAIN);
		for (unsigned i = 48; i < 64; i++)
			k.live_state[0][i] &= (uint16_t)~UP_MGLRU_ACTIVE;
		k.bg_swap_rc = trial ? -EINVAL : 0;
		r = sim_client(&k);
		CHECK(rd_init(&c, &cfg, r, k.sig_pfd[0], &err) == 0);
		CHECK(rd_run_loop(&c, out) == (int)trial);
		fclose(out);
		CHECK(!k.arm_swaps && !k.arms && !k.arm_bgs);
		CHECK(!k.non_cold_nominated_bug && !k.drain_proto_bug);
		CHECK(!k.refreshes_while_drain_avail && !upm_selected_count(c.v));
		CHECK(strstr(buf, " mode=bg-anon drain=1 drain_ms=2") != NULL);
		if (!trial) {
			CHECK(k.arm_bg_swaps == 1 && k.drains == 1);
			CHECK(c.charge_confirmed_total == 2 && c.drain_confirmed_total == 4);
			CHECK(c.confirmed_total == 6 && c.rejected_total == 2);
			CHECK(strstr(buf, "reason=kswapd pending=5") != NULL);
		} else {
			CHECK(!k.arm_bg_swaps && !k.drains && !c.dones);
			CHECK(c.rejected_total == 8 && !c.confirmed_total);
			CHECK(strstr(buf, "ARMED status=arm_error ") != NULL);
		}
		check_no_address_leak(buf);
		rd_free(&c);
		up_ring_close(r);
		sim_free(&k);
		free(buf);
	}
}

static void test_run_cli(void)
{
	struct rd_cfg cfg;
	int fd = open("/dev/null", O_RDONLY);
	char fdstr[16];
	const char *args[] = {
		"upager-ringd", "--ring-fd", fdstr, "--batch", "32",
		"--interval-ms", "10", "--swappiness", "0",
		"--file-batches", "4", "--mode", "file",
	};
	FILE *out = tmpfile();

	CHECK(fd >= 0 && out != NULL);
	snprintf(fdstr, sizeof(fdstr), "%d", fd);
	CHECK(rd_parse_cli(9, args, &cfg, out) == 0 && cfg.file_batches == 1);
	CHECK(rd_parse_cli(13, args, &cfg, out) == 0 && cfg.file_batches == 4);
	args[10] = "1";
	CHECK(rd_parse_cli(13, args, &cfg, out) == 0 && cfg.file_batches == 1);
	args[10] = "5";
	CHECK(rd_parse_cli(13, args, &cfg, out) == 2);
	args[10] = "0";
	CHECK(rd_parse_cli(13, args, &cfg, out) == 2);
	args[10] = "2";
	args[12] = "bg";
	CHECK(rd_parse_cli(13, args, &cfg, out) == 2);
	args[12] = "bg-anon";
	CHECK(rd_parse_cli(13, args, &cfg, out) == 2);
	args[12] = "anon";
	CHECK(rd_parse_cli(13, args, &cfg, out) == 2);
	args[9] = "--tie-seed";
	args[10] = "0";
	CHECK(rd_parse_cli(13, args, &cfg, out) == 0 && cfg.random_ties && !cfg.tie_seed);
	args[10] = "4294967295";
	CHECK(rd_parse_cli(13, args, &cfg, out) == 0 && cfg.tie_seed == UINT32_MAX);
	args[10] = "4294967296";
	CHECK(rd_parse_cli(13, args, &cfg, out) == 2);
	args[10] = "-1";
	CHECK(rd_parse_cli(13, args, &cfg, out) == 2);
	args[10] = "5";
	args[11] = "--tie-seed";
	args[12] = "9";
	CHECK(rd_parse_cli(13, args, &cfg, out) == 2);
	fclose(out);
	close(fd);
}

static void test_seeded_coverage(void)
{
	struct rd_cfg cfg = {
		.ring_fd = 3, .interval_ms = 50, .hold_ms = 500, .batch = 32,
		.random_ties = true, .tie_seed = 12345,
	};
	struct sim_kernel k;
	struct up_ring_client *r;
	struct rd_ctx c;
	FILE *out = tmpfile();
	int err;

	sim_init(&k, CHG_IMMEDIATE_OK);
	k.inject_gap_once = true;
	r = sim_client(&k);
	CHECK(out && rd_init(&c, &cfg, r, k.sig_pfd[0], &err) == 0);
	for (unsigned i = 0; i < 3; i++)
		CHECK(!rd_step_unarmed(&c, false, out));
	CHECK(c.resets == 1 && c.epochs_since_reset == 1 && !c.draws);
	CHECK(!rd_step_unarmed(&c, false, out));
	/* A missed timer deadline also discards the prior warm-up. */
	c.sampling_gap = true;
	CHECK(!rd_step_unarmed(&c, false, out));
	CHECK(c.resets == 2 && c.epochs_since_reset == 1 && !c.draws);
	CHECK(!rd_step_unarmed(&c, false, out));
	/* Of the 32 cold slots, one changes identity, one loses its PA,
	 * one aliases another, and one just became young. */
	k.live_pa[UP_MGLRU_PAGES + 32] = sim_pa(2000);
	k.live_pa[UP_MGLRU_PAGES + 33] = 0;
	k.live_pa[UP_MGLRU_PAGES + 34] = k.live_pa[UP_MGLRU_PAGES + 35];
	k.live_state[1][36] |= UP_MGLRU_YOUNG;
	CHECK(!rd_step_unarmed(&c, false, out));
	CHECK(c.armed && c.npicks == 27 && c.draws == 1);
	for (unsigned i = 0; i < c.npicks; i++)
		CHECK(c.picks[i].cookie == UP_MGLRU_PAGES + 37 + i);
	CHECK(!rd_disarm_for_shutdown(&c, out));
	CHECK(c.confirmed_total == 27 && !k.non_cold_nominated_bug && !k.hot_reclaimed_bug);
	rd_free(&c);
	up_ring_close(r);
	sim_free(&k);
	fclose(out);
}

static void test_run_mode(enum charge_mode mode, uint32_t cold, uint32_t limit,
			  uint32_t armed, uint32_t done, uint32_t confirmed,
			  uint32_t rejected, uint32_t pending)
{
	struct sim_kernel k;
	struct rd_cfg cfg = {
		.ring_fd = 3, .interval_ms = 2, .hold_ms = 8, .batch = 32,
		.file_batches = 4, .max_samples = 9, .max_dones = limit,
		.max_cancel_retries = 3,
	};
	struct rd_ctx c;
	struct up_ring_client *r;
	char *buf = NULL;
	size_t len = 0;
	FILE *out = open_memstream(&buf, &len);
	int err, expected = pending || mode == CHG_RUN_UNSUPPORTED;
	bool first_run = false;
	uint32_t issued = 0, outstanding = 0, next = 0, consumed = 0;
	const char *line;

	sim_init(&k, mode);
	k.pages[1] = 32U + cold;
	for (uint32_t i = 32; i < k.pages[1]; i++) {
		k.live_state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_YOUNG | UP_MGLRU_ELIGIBLE;
		k.live_pa[UP_MGLRU_PAGES + i] = sim_pa(1000U + i);
	}
	r = sim_client(&k);
	CHECK(rd_init(&c, &cfg, r, k.sig_pfd[0], &err) == 0);
	CHECK(rd_run_loop(&c, out) == expected);
	fclose(out);
	CHECK(!k.non_cold_nominated_bug && !k.hot_reclaimed_bug);
	CHECK(!k.arms && !k.arm_swaps && !k.arm_bgs && !k.drains);
	CHECK(c.runs == k.runs && c.runs == up_ring_get_stats(r)->arm_file_runs);
	CHECK(c.armed_total == armed && c.dones == done);
	CHECK(c.confirmed_total == confirmed && c.rejected_total == rejected);
	CHECK(c.unsettled_picks == pending && upm_selected_count(c.v) == pending);
	CHECK(up_ring_is_armed(r) == (pending != 0));
	CHECK(upm_selfcheck(c.v) == 0 && !c.add_errors && !c.confirm_errors);
	CHECK(upm_get_stats(c.v)->reclaimed == confirmed);
	CHECK(upm_get_stats(c.v)->selected == confirmed + rejected + pending);
	CHECK(strstr(buf, " slots=16384 file_batches=4\n") != NULL);
	CHECK(strstr(buf, "DRAIN ") == NULL);
	if (mode == CHG_RUN_UNSUPPORTED) {
		CHECK(strstr(buf, "ARMED status=arm_error ") != NULL);
		CHECK(strstr(buf, "EXIT status=error reason=fatal ") != NULL);
		CHECK(strstr(buf, " runs=0\n") != NULL);
	}
	if (mode == CHG_PARTIAL_FIRST) {
		CHECK(upm_get_stats(c.v)->rejected[UPM_REJ_ACTIVATED] == 1);
		CHECK(upm_get_stats(c.v)->rejected[UPM_REJ_BUSY] == 1);
	}
	if (mode == CHG_RUN_TWO_THEN_SIGNAL || mode == CHG_RUN_TWO_THEN_TIMEOUT ||
	    mode == CHG_REVOKE_WHILE_ARMED_IDLE) {
		CHECK(k.cancels == 1 && c.canceled_total == rejected / 32U);
		CHECK(strstr(buf, mode == CHG_RUN_TWO_THEN_SIGNAL ? "reason=shutdown_cancel" :
			     mode == CHG_RUN_TWO_THEN_TIMEOUT ? "reason=timeout_cancel" :
			     "reason=revoke_cancel") != NULL);
	}
	if (pending)
		CHECK(strstr(buf, "EXIT status=error reason=unsettled ") != NULL);
	if (mode == CHG_RUN_EXTRA_CLEAR)
		CHECK(strstr(buf, "DONE status=stale ") != NULL);
	check_no_address_leak(buf);
	for (line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
		unsigned idx, nr;
		const char *suffix = strstr(line, " run_index=");

		if (!strncmp(line, "SAMPLE ", 7)) {
			const char *s = strstr(line, " slots=");
			const char *upm = strstr(line, " upm=");

			CHECK(!outstanding);
			if (!first_run && s && upm && strstr(line, " picks=128 ")) {
				uint32_t commas = 0;

				for (; s < upm; s++)
					commas += *s == ',';
				CHECK(commas == 127U);
				first_run = true;
			}
		} else if (!strncmp(line, "ARMED status=ok ", 16) || !strncmp(line, "DONE ", 5)) {
			CHECK(suffix && sscanf(suffix, " run_index=%u run_count=%u", &idx, &nr) == 2);
			if (!suffix || sscanf(suffix, " run_index=%u run_count=%u", &idx, &nr) != 2)
				break;
			CHECK(nr >= 1 && nr <= 4 && idx < nr);
			if (line[0] == 'A') {
				CHECK(idx == outstanding);
				outstanding++;
				issued++;
			} else {
				CHECK(idx == next && nr == outstanding + next);
				consumed++;
				next++;
				if (!--outstanding)
					next = 0;
			}
		}
	}
	if (cold >= 128 && limit >= 4)
		CHECK(first_run);
	CHECK(issued == armed && consumed == done && outstanding == armed - done);
	rd_free(&c);
	up_ring_close(r);
	sim_free(&k);
	free(buf);
}

static void test_file_runs(void)
{
	test_run_cli();
	/* Full runs, one-command runs, partial tails and max-dones clipping. */
	test_run_mode(CHG_IMMEDIATE_OK, 128, 4, 4, 4, 128, 0, 0);
	test_run_mode(CHG_IMMEDIATE_OK, 256, 8, 8, 8, 256, 0, 0);
	test_run_mode(CHG_IMMEDIATE_OK, 7, 1, 1, 1, 7, 0, 0);
	test_run_mode(CHG_IMMEDIATE_OK, 75, 3, 3, 3, 75, 0, 0);
	test_run_mode(CHG_IMMEDIATE_OK, 128, 2, 2, 2, 64, 0, 0);
	test_run_mode(CHG_PARTIAL_FIRST, 128, 4, 4, 4, 126, 2, 0);
	test_run_mode(CHG_RUN_EXTRA_CLEAR, 128, 4, 4, 4, 32, 96, 0);
	test_run_mode(CHG_RUN_TWO_THEN_TIMEOUT, 128, 4, 4, 4, 64, 64, 0);
	test_run_mode(CHG_RUN_TWO_THEN_SIGNAL, 128, 4, 4, 4, 64, 64, 0);
	test_run_mode(CHG_REVOKE_WHILE_ARMED_IDLE, 128, 4, 4, 4, 0, 128, 0);
	test_run_mode(CHG_RUN_BAD_INDEX, 128, 4, 4, 1, 32, 0, 96);
	test_run_mode(CHG_TIMEOUT_WHILE_RUNNING_STUCK, 128, 4, 4, 2, 64, 0, 64);
	test_run_mode(CHG_RUN_UNSUPPORTED, 128, 4, 0, 0, 0, 128, 0);
}

static void test_access_cli(void)
{
	struct rd_cfg cfg;
	const char *args[] = {
		"upager-ringd", "--ring-fd", "0", "--batch", "32",
		"--interval-ms", "10", "--swappiness", "0",
		"--access-feed", "disabled", "--tie-seed", "1",
		"--access-feed", "auto",
	};
	FILE *out = tmpfile();

	CHECK(out != NULL);
	CHECK(rd_parse_cli(11, args, &cfg, out) == 2); /* no seed */
	CHECK(rd_parse_cli(13, args, &cfg, out) == 0 && !strcmp(cfg.feed_mode, "disabled"));
	CHECK(rd_parse_cli(15, args, &cfg, out) == 2); /* duplicate */
	args[10] = "auto";
	CHECK(rd_parse_cli(13, args, &cfg, out) == 0 && !strcmp(cfg.feed_mode, "auto"));
	args[10] = "all-loads";
	CHECK(rd_parse_cli(13, args, &cfg, out) == 0 && !strcmp(cfg.feed_mode, "all-loads"));
	args[10] = "software";
	CHECK(rd_parse_cli(13, args, &cfg, out) == 2);
	args[10] = "auto";
	args[2] = "4"; /* reserved for the sealed registration */
	CHECK(rd_parse_cli(13, args, &cfg, out) == 2);
	fclose(out);
}

static int scope_case(const uint64_t scope[4], size_t bytes, int seals, struct rd_cfg *cfg)
{
	int fd = memfd_create("scope-test", MFD_ALLOW_SEALING | MFD_CLOEXEC);
	int rc;

	CHECK(fd >= 0);
	CHECK(write(fd, scope, bytes) == (ssize_t)bytes);
	CHECK(fcntl(fd, F_ADD_SEALS, seals) == 0);
	rc = rd_read_scope(fd, cfg);
	CHECK(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
	return rc;
}

static void test_access_scope(void)
{
	const int seals = F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
	struct rd_cfg cfg = { 0 };
	uint64_t scope[4] = { getppid(), 0x4000000, 0x6000000, 0 };

	CHECK(scope_case(scope, 24, seals, &cfg) == 0);
	CHECK(!memcmp(scope, cfg.scope, sizeof(cfg.scope)));
	CHECK(scope_case(scope, 16, seals, &cfg) == -EINVAL);
	CHECK(scope_case(scope, 32, seals, &cfg) == -EINVAL);
	CHECK(scope_case(scope, 24, 0, &cfg) == -EINVAL);
	CHECK(scope_case(scope, 24, seals & ~F_SEAL_WRITE, &cfg) == -EINVAL);
	CHECK(scope_case(scope, 24, seals & ~F_SEAL_SHRINK, &cfg) == -EINVAL);
	CHECK(scope_case(scope, 24, seals & ~F_SEAL_GROW, &cfg) == -EINVAL);
	scope[0]++;
	CHECK(scope_case(scope, 24, seals, &cfg) == -EINVAL);
	scope[0]--;
	scope[2]++;
	CHECK(scope_case(scope, 24, seals, &cfg) == -EINVAL);
	scope[2] = scope[1] + 4096;
	CHECK(scope_case(scope, 24, seals, &cfg) == -EINVAL);
}

/* Feed a synthetic positive after the real ring inventory was assembled.
 * The disabled feed never makes a perf syscall. The selector sees one
 * stable cold hit, one new mapping, and one already-young page. */
static void test_access_join(void)
{
	struct rd_cfg cfg = {
		.ring_fd = 3, .interval_ms = 50, .hold_ms = 500, .batch = 32,
		.random_ties = true, .tie_seed = 12345, .feed_mode = "disabled",
		.scope = { getppid(), 0x4000000, 0x6000000 },
	};
	struct sim_kernel k;
	struct up_ring_client *r;
	struct rd_ctx c;
	struct upm_page_info pi;
	FILE *out = tmpfile();
	int err;

	sim_init(&k, CHG_IMMEDIATE_OK);
	k.pages[0] = k.pages[1] = AP_FEED_HALF;
	r = sim_client(&k);
	CHECK(out && !rd_init(&c, &cfg, r, k.sig_pfd[0], &err));
	CHECK(!rd_step_unarmed(&c, false, out));
	CHECK(c.feed && !c.feed->active);
	for (int step = 0; step < 4; step++) {
		struct ap_report report = {
			.source = "pebs", .reason = "ok", .samples = 3, .valid = 3,
		};

		report.hits[1][0] = report.hits[1][32] = report.hits[1][33] = 1;
		if (step == 0)
			c.sampling_gap = true;
		if (step == 1)
			k.has_last = false;
		if (step == 3)
			k.live_pa[UP_MGLRU_PAGES + 33] = sim_pa(8000);
		CHECK(!up_ring_refresh(r, c.ep));
		CHECK(!rd_process_epoch(&c, out, &report, true));
		if (step < 2) {
			CHECK(!strcmp(report.source, "pte") && !strcmp(report.reason, "scope_gap"));
			CHECK(!report.hits[1][32] && !c.armed);
		} else {
			CHECK(!strcmp(report.source, "pebs"));
			CHECK(upm_page_info(c.v, UP_MGLRU_PAGES + 32, &pi) == UPM_OK &&
			      !pi.eligible && !pi.selected);
		}
	}
	CHECK(c.armed && c.npicks == 30 && c.draws == 1 && !c.feed->active);
	for (unsigned i = 0; i < c.npicks; i++)
		CHECK(c.picks[i].cookie == UP_MGLRU_PAGES + 34 + i);
	CHECK(!rd_disarm_for_shutdown(&c, out));
	CHECK(c.confirmed_total == 30 && !k.non_cold_nominated_bug && !k.hot_reclaimed_bug);
	rd_free(&c);
	up_ring_close(r);
	sim_free(&k);
	fclose(out);
}

static void test_grid_cli(void)
{
	struct rd_cfg cfg;
	const char *args[] = {
		"upager-ringd", "--ring-fd", "0", "--batch", "32", "--interval-ms", "250",
		"--swappiness", "0", "--tie-seed", "1", "--access-feed", "disabled",
		"--offer-ms", "8000", "--start-ns", "12345678901", "--mode", "file",
	};
	const char *feeds[] = { "disabled", "host-shadow", "host-protect" };
	const char *bad_offer[] = { "0", "249", "7999", "8250", "60001", "-8000", "8000ms" };
	const char *bad_start[] = { "", "0", "01", "-1", "+2", "3x", "18446744073709551616" };
	char max_start[32], overflow[32];
	FILE *out = tmpfile();

	CHECK(out != NULL);
	if (!out)
		return;
	/* Neither the ordinary daemon nor a seeded feed opts into the grid. */
	CHECK(rd_parse_cli(9, args, &cfg, out) == 0 && !cfg.offer_ms && !cfg.start_ns);
	for (unsigned i = 0; i < sizeof(feeds) / sizeof(feeds[0]); i++) {
		args[12] = feeds[i];
		CHECK(rd_parse_cli(13, args, &cfg, out) == 0 && !cfg.offer_ms && !cfg.start_ns);
		CHECK(rd_parse_cli(17, args, &cfg, out) == 0 && cfg.offer_ms == 8000 &&
		      cfg.start_ns == UINT64_C(12345678901) && !strcmp(cfg.feed_mode, feeds[i]));
	}
	args[12] = "disabled";
	CHECK(rd_parse_cli(15, args, &cfg, out) == 2);
	args[13] = "--start-ns";
	CHECK(rd_parse_cli(15, args, &cfg, out) == 2);
	args[13] = "--offer-ms";
	for (unsigned i = 0; i < sizeof(bad_offer) / sizeof(bad_offer[0]); i++) {
		args[14] = bad_offer[i];
		CHECK(rd_parse_cli(17, args, &cfg, out) == 2);
	}
	args[14] = "60000";
	for (unsigned i = 0; i < sizeof(bad_start) / sizeof(bad_start[0]); i++) {
		args[16] = bad_start[i];
		CHECK(rd_parse_cli(17, args, &cfg, out) == 2);
	}
	snprintf(max_start, sizeof(max_start), "%" PRIu64, INT64_MAX - RD_TICK_NS);
	snprintf(overflow, sizeof(overflow), "%" PRIu64, INT64_MAX - RD_TICK_NS + 1);
	args[16] = overflow;
	CHECK(rd_parse_cli(17, args, &cfg, out) == 2);
	args[16] = max_start;
	CHECK(rd_parse_cli(19, args, &cfg, out) == 0 && cfg.offer_ms == 60000 &&
	      cfg.start_ns == INT64_MAX - RD_TICK_NS);

	/* Change exactly one option pair from the complete, valid file command. */
	const struct { int pos; const char *name, *value; } bad[] = {
		{ 17, "--offer-ms", "8000" }, { 17, "--start-ns", "1" },
		{ 17, "--mode", "anon" }, { 17, "--mode", "bg" }, { 17, "--mode", "bg-anon" },
		{ 17, "--file-batches", "2" }, { 5, "--interval-ms", "251" },
		{ 9, "--hold-ms", "3000" }, { 11, "--hold-ms", "3000" },
		{ 11, "--access-feed", "auto" }, { 11, "--access-feed", "all-loads" },
		{ 11, "--access-feed", "host-linux" },
	};
	for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		int pos = bad[i].pos;
		const char *name = args[pos], *value = args[pos + 1];

		args[pos] = bad[i].name;
		args[pos + 1] = bad[i].value;
		CHECK(rd_parse_cli(19, args, &cfg, out) == 2);
		args[pos] = name;
		args[pos + 1] = value;
	}
	fclose(out);
}

static void test_grid_sample(void)
{
	for (unsigned n = 0; n < 2; n++) {
		struct rd_ctx c = { .cfg = { .start_ns = 1000000000, .offer_ms = n ? 60000 : 8000 } };
		uint64_t first = UINT64_C(1125000000), period = n ? 240 : 32;

		CHECK(rd_grid_sample(&c, first - 1) == -1);
		CHECK(rd_grid_sample(&c, first) == 0 && c.grid_index == 0);
		c.samples++;
		CHECK(rd_grid_sample(&c, first + RD_TICK_NS - 1) == -1);
		CHECK(rd_grid_sample(&c, first + RD_TICK_NS) == 1);
		CHECK(rd_grid_sample(&c, first) == -1 && c.grid_index == 1);
		/* A delayed wakeup can skip ticks. A wrapped phase keeps its
		 * absolute index so old offers cannot be replayed.
		 */
		CHECK(rd_grid_sample(&c, first + 12 * RD_TICK_NS) == RD_FIRST_FEED);
		CHECK(rd_grid_sample(&c, first + 14 * RD_TICK_NS) == RD_OFFER_TICK);
		CHECK(rd_grid_sample(&c, first + period * RD_TICK_NS - 1) == (int)period - 1);
		CHECK(rd_grid_sample(&c, first + period * RD_TICK_NS) == 0 &&
		      c.grid_index == period);
		CHECK(rd_grid_sample(&c, first + (2 * period + 14) * RD_TICK_NS) ==
		      RD_OFFER_TICK && c.grid_index == 2 * period + 14);
	}
}

static void test_grid_timer(void)
{
	struct rd_ctx c = { .cfg = { .interval_ms = 250, .offer_ms = 8000, .start_ns = 1 } };
	struct itimerspec its = { 0 };
	uint64_t before, after, remaining, deadline;

	c.timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	CHECK(c.timer_fd >= 0);
	if (c.timer_fd < 0)
		return;
	/* A stale origin must not start a new workload or replay old offers. */
	CHECK(rd_grid_timer(&c, true) == -1);
	CHECK(!timerfd_gettime(c.timer_fd, &its) && !its.it_value.tv_sec &&
	      !its.it_value.tv_nsec && !its.it_interval.tv_sec && !its.it_interval.tv_nsec);
	CHECK(!rearm_periodic_timer(&c));
	before = mono_ns();
	CHECK(!timerfd_gettime(c.timer_fd, &its));
	after = mono_ns();
	CHECK(!its.it_interval.tv_sec && its.it_interval.tv_nsec == 250000000L);
	CHECK(!its.it_value.tv_sec && its.it_value.tv_nsec <= 250000000L);
	/* The expiry bracket must contain a point on the original 250 ms grid.
	 * Use the observed syscall duration instead of a sleep or jitter bound.
	 */
	remaining = its.it_value.tv_nsec;
	deadline = 1 + RD_TICK_NS / 2;
	deadline += (after + remaining - deadline) / RD_TICK_NS * RD_TICK_NS;
	CHECK(before + remaining <= deadline && deadline <= after + remaining);

	c.cfg.start_ns = mono_ns() + UINT64_C(10000000000);
	CHECK(!rd_grid_timer(&c, true));
	before = mono_ns();
	CHECK(!timerfd_gettime(c.timer_fd, &its));
	after = mono_ns();
	remaining = its.it_value.tv_sec * UINT64_C(1000000000) + its.it_value.tv_nsec;
	deadline = c.cfg.start_ns + RD_TICK_NS / 2;
	CHECK(before + remaining <= deadline && deadline <= after + remaining);
	CHECK(!its.it_interval.tv_sec && its.it_interval.tv_nsec == 250000000L);

	c.cfg.offer_ms = 0;
	c.cfg.start_ns = 0;
	c.cfg.interval_ms = 17;
	CHECK(!rearm_periodic_timer(&c) && !timerfd_gettime(c.timer_fd, &its));
	CHECK(!its.it_interval.tv_sec && its.it_interval.tv_nsec == 17000000L);
	CHECK(!close(c.timer_fd));
	c.timer_fd = -1;
	CHECK(rd_grid_timer(&c, false) == -1);
}

/* Custom clients bypass the CLI. Test them without opening hardware feeds. */
static void test_grid_init(void)
{
	struct rd_cfg valid = {
		.interval_ms = 250, .batch = 32, .offer_ms = 8000, .start_ns = 1,
		.random_ties = true, .feed_mode = "disabled",
		.scope = { getppid(), 0x4000000, 0x6000000 },
	};
	struct sim_kernel k;
	struct rd_ctx c;
	int err, rc;

	sim_init(&k, CHG_IMMEDIATE_OK);
	struct up_ring_client *ring = sim_client(&k);
	rc = rd_init(&c, &valid, ring, k.sig_pfd[0], &err);
	CHECK(!rc && !err && c.cfg.file_batches == 1 && c.feed && !c.feed->active);
	if (!rc)
		rd_free(&c);
	struct rd_cfg bad[12];

	for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
		bad[i] = valid;
	bad[0].offer_ms = 249;	/* A sub-tick period would give a zero divisor. */
	bad[1].offer_ms = 0;
	bad[2].start_ns = 0;
	bad[3].start_ns = INT64_MAX - RD_TICK_NS + 1;
	bad[4].offer_ms = 8250;
	bad[5].offer_ms = 61000;
	bad[6].interval_ms = 249;
	bad[7].mode = RD_MODE_ANON;
	bad[8].mode = RD_MODE_BG;
	bad[9].file_batches = 2;
	bad[10].feed_mode = NULL;
	bad[11].drain_enabled = true;
	for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		rc = rd_init(&c, &bad[i], ring, k.sig_pfd[0], &err);
		CHECK(rc == -1 && err == -EINVAL);
		if (!rc)
			rd_free(&c);
	}
	up_ring_close(ring);
	sim_free(&k);
}

static void test_renewal(void)
{
	int fd = open("/dev/null", O_RDONLY), err;
	char num[16];
	const char *argv[] = {
		"upager-ringd", "--ring-fd", num, "--batch", "8", "--interval-ms", "100",
		"--swappiness", "0", "--tie-seed", "71", "--renew-on-timeout", "1",
		"--hold-ms", "100",
	};
	struct rd_cfg cfg, good;
	struct sim_kernel k;
	struct rd_ctx c;
	FILE *out = tmpfile();

	CHECK(fd >= 0 && out);
	snprintf(num, sizeof(num), "%d", fd);
	CHECK(!rd_parse_cli(15, argv, &good, out) && good.renew_on_timeout);
	argv[14] = "99";
	CHECK(rd_parse_cli(15, argv, &cfg, out) == 2);
	argv[13] = "--mode";
	argv[14] = "anon";
	CHECK(rd_parse_cli(15, argv, &cfg, out) == 2);
	argv[13] = "--renew-on-timeout";
	argv[14] = "1";
	CHECK(rd_parse_cli(15, argv, &cfg, out) == 2);
	argv[12] = "0";
	CHECK(rd_parse_cli(13, argv, &cfg, out) == 2);
	close(fd);
	cfg = good;
	cfg.random_ties = false;
	CHECK(!rd_grid_valid(&cfg));
	cfg = good;
	cfg.file_batches = 2;
	CHECK(!rd_grid_valid(&cfg));
	cfg = good;
	cfg.feed_mode = "host-protect";
	CHECK(!rd_grid_valid(&cfg));

	/* Cancellation returns all cookies to the observation pool. A real
	 * completion racing the deadline must not be treated as a withdrawal.
	 */
	for (unsigned charged = 0; charged <= 1; charged++) {
		sim_init(&k, charged ? CHG_IMMEDIATE_OK : CHG_NONE_TIMEOUT);
		struct up_ring_client *r = sim_client(&k);
		struct itimerspec next;

		CHECK(!rd_init(&c, &good, r, k.sig_pfd[0], &err));
		for (unsigned i = 0; i < 3; i++)
			CHECK(!rd_step_unarmed(&c, false, out));
		CHECK(c.armed && c.npicks == 8 && upm_selected_count(c.v) == 8);
		uint64_t cookie = c.picks[0].cookie;
		c.arm_deadline_ns = 1;
		CHECK(!rd_step_armed(&c, false, true, out));
		CHECK(!c.armed && !upm_selected_count(c.v) && !c.confirm_errors);
		CHECK(c.confirmed_total == 8 * charged && c.rejected_total == 8 * (1 - charged));
		CHECK(c.canceled_total == 1 - charged && c.dones == 1);
		CHECK(!timerfd_gettime(c.timer_fd, &next));
		CHECK(next.it_interval.tv_nsec == 100000000L);
		if (!charged) {
			struct upm_page_info page;

			CHECK(!upm_page_info(c.v, cookie, &page) && !page.eligible && !page.selected);
			k.live_state[1][cookie - UP_MGLRU_PAGES] |= UP_MGLRU_YOUNG;
			CHECK(!rd_step_unarmed(&c, false, out));
			CHECK(c.armed && c.last_seq == 4 && c.draws == 2);
			for (unsigned i = 0; i < c.npicks; i++)
				CHECK(c.picks[i].cookie != cookie);
			CHECK(!rd_disarm_for_shutdown(&c, out));
			CHECK(c.canceled_total == 2 && !c.armed && !upm_selected_count(c.v));
		}
		rd_free(&c);
		up_ring_close(r);
		sim_free(&k);
	}
	fclose(out);
}

static void test_replace(void)
{
	int fd = open("/dev/null", O_RDONLY), err;
	char number[16];
	const char *argv[] = {
		"upager-ringd", "--ring-fd", number, "--batch", "32", "--interval-ms", "100",
		"--swappiness", "0", "--tie-seed", "71", "--replace-ms", "100",
		"--hold-ms", "2000", "--renew-on-timeout", "1",
		"--replace-rounds", "2", "--replace-rounds", "2",
	};
	FILE *out = tmpfile();
	struct rd_cfg cfg, good;

	CHECK(out && fd >= 0);
	snprintf(number, sizeof(number), "%d", fd);
	CHECK(!rd_parse_cli(15, argv, &good, out) && good.replace_ms == 100);
	CHECK(good.replace_rounds == 0);
	CHECK(rd_parse_cli(17, argv, &cfg, out) == 2);
	argv[15] = "--replace-ms";
	argv[16] = "110";
	CHECK(rd_parse_cli(17, argv, &cfg, out) == 2);
	argv[12] = "99";
	CHECK(rd_parse_cli(15, argv, &cfg, out) == 2);
	argv[12] = "2000";
	CHECK(rd_parse_cli(15, argv, &cfg, out) == 2);
	argv[12] = "100";
	argv[15] = "--file-batches";
	argv[16] = "2";
	CHECK(!rd_parse_cli(17, argv, &cfg, out) && cfg.file_batches == 2);
	CHECK(!rd_parse_cli(19, argv, &cfg, out) && cfg.replace_rounds == 2);
	CHECK(rd_parse_cli(21, argv, &cfg, out) == 2);
	argv[18] = "3";
	CHECK(rd_parse_cli(19, argv, &cfg, out) == 2);
	argv[16] = "4";
	CHECK(!rd_parse_cli(17, argv, &cfg, out) && cfg.file_batches == 4);
	CHECK(!rd_parse_cli(19, argv, &cfg, out) && cfg.replace_rounds == 3);
	argv[18] = "4";
	CHECK(!rd_parse_cli(19, argv, &cfg, out) && cfg.replace_rounds == 4);
	argv[18] = "5";
	CHECK(rd_parse_cli(19, argv, &cfg, out) == 2);
	argv[18] = "1";
	CHECK(rd_parse_cli(19, argv, &cfg, out) == 2);
	argv[18] = "0";
	CHECK(rd_parse_cli(19, argv, &cfg, out) == 2);
	argv[18] = "2";
	argv[11] = "--max-dones";
	CHECK(rd_parse_cli(19, argv, &cfg, out) == 2);
	argv[11] = "--replace-ms";
	argv[16] = "5";
	CHECK(rd_parse_cli(17, argv, &cfg, out) == 2);
	argv[16] = "2";
	argv[17] = "--trim-last";
	argv[18] = "1";
	CHECK(!rd_parse_cli(19, argv, &cfg, out) && cfg.trim_last && !cfg.replace_rounds);
	CHECK(!rd_parse_cli(21, argv, &cfg, out) && cfg.trim_last && cfg.replace_rounds == 2);
	argv[19] = "--trim-last";
	argv[20] = "1";
	CHECK(rd_parse_cli(21, argv, &cfg, out) == 2);
	argv[18] = "0";
	CHECK(rd_parse_cli(19, argv, &cfg, out) == 2);
	argv[18] = "2";
	CHECK(rd_parse_cli(19, argv, &cfg, out) == 2);
	argv[18] = "1";
	argv[16] = "1";
	CHECK(rd_parse_cli(19, argv, &cfg, out) == 2);
	argv[16] = "2";
	argv[11] = "--max-dones";
	CHECK(rd_parse_cli(19, argv, &cfg, out) == 2);
	argv[11] = "--replace-ms";
	argv[4] = "31";
	CHECK(rd_parse_cli(19, argv, &cfg, out) == 2);
	close(fd);
	cfg = good;
	cfg.batch = 31;
	CHECK(!rd_grid_valid(&cfg));
	cfg = good;
	cfg.mode = RD_MODE_BG;
	CHECK(!rd_grid_valid(&cfg));
	cfg = good;
	cfg.feed_mode = "host-protect";
	CHECK(!rd_grid_valid(&cfg));
	cfg = good;
	cfg.file_batches = 2;
	CHECK(rd_grid_valid(&cfg));
	cfg.file_batches = UP_RING_FILE_RUN_MAX + 1;
	CHECK(!rd_grid_valid(&cfg));

	for (unsigned which = 0; which < 8; which++) {
		struct sim_kernel k;
		struct rd_ctx c;
		struct upm_page_info page;

		sim_init(&k, which == 6 ? CHG_IMMEDIATE_OK : CHG_NONE_TIMEOUT);
		k.pages[1] = 96;
		for (unsigned i = 64; i < k.pages[1]; i++) {
			k.live_state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_YOUNG | UP_MGLRU_ELIGIBLE;
			k.live_pa[UP_MGLRU_PAGES + i] = sim_pa(1000U + i);
		}
		struct up_ring_client *r = sim_client(&k);
		k.replace_rc = which == 1 ? -ENOENT : which == 2 ? -EBUSY :
			       which == 3 ? -ESTALE : 0;
		k.insufficient = which == 4;
		k.peek_rc = which == 5 ? -EAGAIN : 0;
		CHECK(!rd_init(&c, &good, r, k.sig_pfd[0], &err));
		for (unsigned i = 0; i < 3; i++)
			CHECK(!rd_step_unarmed(&c, false, out));
		CHECK(c.armed && c.npicks == 32 && upm_selected_count(c.v) == 32);
		uint64_t end = c.arm_deadline_ns;
		uint16_t first = k.armed_req.slot[0];

		CHECK(end - c.replace_at_ns == 1900000000ULL);
		c.replace_at_ns = 1;
		c.priority_pending = which == 7;
		CHECK(!rd_step_armed(&c, false, true, out));
		CHECK(k.peeks == (which < 6) && k.replacements == (which < 4));
		CHECK(c.arm_deadline_ns == end && k.arms == 1 && k.refreshes == 3);
		CHECK(c.draws == (which < 4 ? 2U : 1U));
		CHECK((k.armed_req.slot[0] != first) == (which == 0));
		if (which >= 2 && which <= 5) {
			CHECK(c.armed && !c.replace_at_ns && c.picks[0].cookie == first);
			CHECK(!rd_step_armed(&c, false, true, out));
			CHECK(k.peeks == 1 && !k.cancels && !c.dones);
			sim_complete_charge(&k, 0, 1, 0, 1, 0);
			CHECK(!rd_step_armed(&c, true, false, out));
		}
		CHECK(!c.armed && !upm_selected_count(c.v) && !c.confirm_errors);
		CHECK(c.armed_total == 1 && c.dones == 1 && k.cancels == (which == 7));
		CHECK(!k.hot_reclaimed_bug && !k.non_cold_nominated_bug);
		CHECK(c.confirmed_total == (which == 6 ? 32U : which == 7 ? 0U : 1U));
		CHECK(c.confirmed_total + c.rejected_total == 32);
		if (which < 6)
			CHECK(upm_page_info(c.v, k.armed_req.slot[0], &page) == UPM_E_NOENT);
		if (!which)
			CHECK(!upm_page_info(c.v, first, &page) && !page.selected);
		rd_free(&c);
		up_ring_close(r);
		sim_free(&k);
	}
	fclose(out);
}

/* Publish a prefix before the timer fires. The REPLACE_RUN callback
 * races the next claim, then the daemon settles every remaining DONE. */
static void test_replace_run(unsigned batches, unsigned before, unsigned cold, int outcome,
			     bool trim)
{
	struct rd_cfg cfg = {
		.ring_fd = 3, .interval_ms = 100, .hold_ms = 2000, .batch = 32,
		.file_batches = 4, .max_dones = batches, .replace_ms = 100,
		.random_ties = true, .tie_seed = 71, .trim_last = trim,
	};
	struct sim_kernel k;
	struct rd_ctx c;
	struct up_ring_client *r;
	struct up_mglru_apply old[UP_RING_FILE_RUN_MAX];
	unsigned pages = cold < batches * 32 ? cold : batches * 32;
	bool full = pages == batches * 32;
	bool peek = full && before < batches;
	bool submit = peek && outcome != -ENODATA;
	bool adopted = submit && !outcome;
	unsigned needed = 32 * (batches - before), pool = cold - pages;
	bool shrink = trim && submit && pool < needed;
	unsigned dropped = adopted && shrink ? needed - pool : 0;
	char *buf = NULL;
	size_t len = 0;
	FILE *out = open_memstream(&buf, &len);
	int err;

	sim_init(&k, CHG_NONE_TIMEOUT);
	k.replace_rc = outcome;
	if (dropped && batches - before > 1)
		cfg.replace_rounds = 2;
	k.pages[1] = 32 + cold;
	for (unsigned i = 64; i < k.pages[1]; i++) {
		k.live_state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_YOUNG | UP_MGLRU_ELIGIBLE;
		k.live_pa[UP_MGLRU_PAGES + i] = sim_pa(1000U + i);
	}
	r = sim_client(&k);
	CHECK(!rd_init(&c, &cfg, r, k.sig_pfd[0], &err));
	for (unsigned i = 0; i < 3; i++)
		CHECK(!rd_step_unarmed(&c, false, out));
	CHECK(c.armed && c.run_count == batches && c.npicks == pages && k.run_count == batches);
	CHECK(c.draws == batches && upm_selected_count(c.v) == pages);
	CHECK((c.replace_at_ns != 0) == full);
	uint64_t end = c.arm_deadline_ns;
	memcpy(old, k.run, sizeof(old));
	for (unsigned n = 0; n < before; n++)
		sim_finish_run(&k, 0);
	if (full)
		c.replace_at_ns = 1;
	CHECK(!rd_step_armed(&c, before != 0, true, out));
	CHECK(k.peeks == peek && k.replacements == submit && k.trims == shrink);
	CHECK(c.trimmed_total == dropped && c.run_size[batches - 1] == k.run[batches - 1].count);
	CHECK(c.npicks + c.confirmed_total + dropped == pages);
	CHECK(!c.next_replace_ns);
	CHECK(c.draws == batches + (submit ? batches - before : 0));
	CHECK(c.run_index == before + submit && c.dones == c.run_index);
	CHECK(c.arm_deadline_ns == end && (!c.armed || !c.replace_at_ns));
	CHECK(!k.cancels && !up_ring_is_revoked(r) && k.refreshes == 3 && k.runs == 1);
	for (unsigned n = 0, pos = 0; n < batches; n++) {
		CHECK((memcmp(&old[n], &k.run[n], sizeof(old[n])) != 0) == (adopted && n >= before));
		if (n >= c.run_index)
			for (unsigned i = 0; i < k.run[n].count; i++)
				CHECK(c.picks[pos++].cookie == k.run[n].slot[i]);
	}
	CHECK(upm_selected_count(c.v) == c.npicks && !upm_selfcheck(c.v));
	while (k.run_count)
		sim_finish_run(&k, 0);
	if (c.armed)
		CHECK(!rd_step_armed(&c, true, false, out));
	CHECK(!c.armed && !up_ring_is_armed(r) && !upm_selected_count(c.v));
	CHECK(c.confirmed_total == pages - dropped && !c.rejected_total && !c.confirm_errors);
	CHECK(c.dones == batches && c.armed_total == batches && !c.unsettled_picks);
	CHECK(!upm_selfcheck(c.v) && upm_get_stats(c.v)->reclaimed == pages - dropped);
	CHECK(upm_get_stats(c.v)->selected == pages + (adopted ? needed - dropped : 0));
	for (unsigned n = 0; n < batches; n++) {
		struct upm_page_info page;
		uint16_t victim = k.run[n].slot[0];

		CHECK(upm_page_info(c.v, victim, &page) == UPM_E_NOENT);
		CHECK(!up_ring_slot_since(r, k.seq, victim));
		if (adopted && n >= before) {
			CHECK(!upm_page_info(c.v, old[n].slot[0], &page) && !page.selected);
			/* The superseded page kept its identity from the first warmup. */
			CHECK(up_ring_slot_since(r, k.seq, old[n].slot[0]) == 1);
		}
	}
	fclose(out);
	const char *line = strstr(buf, "HANDOFF ");

	CHECK((line != NULL) == peek);
	if (line) {
		char result[64], cursor[64];

		snprintf(result, sizeof(result), " rc=%d adopted=%u slots=", outcome, adopted ? 1U : 0U);
		snprintf(cursor, sizeof(cursor), " index=%u batches=%u\n", before, batches);
		CHECK(strstr(line, result) && strstr(line, cursor) && !strstr(line + 1, "HANDOFF "));
	}
	rd_free(&c);
	up_ring_close(r);
	sim_free(&k);
	free(buf);
}

/* The shortened last command still receives one real CANCEL completion.
 * The unoffered slot belongs only to trimmed_total. */
static void test_trim_timeout(void)
{
	struct rd_cfg cfg = {
		.ring_fd = 3, .interval_ms = 10, .hold_ms = 250, .batch = 32,
		.file_batches = 2, .max_dones = 2, .max_samples = 9,
		.replace_ms = 20, .replace_rounds = 2, .trim_last = true,
		.random_ties = true, .tie_seed = 71,
	};
	struct sim_kernel k;
	struct rd_ctx c;
	struct up_ring_client *r;
	char *buf = NULL;
	size_t len = 0;
	FILE *out = open_memstream(&buf, &len);
	int err;

	sim_init(&k, CHG_NONE_TIMEOUT);
	k.pages[1] = 32 + 64 + 63;
	for (unsigned i = 64; i < k.pages[1]; i++) {
		k.live_state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_YOUNG | UP_MGLRU_ELIGIBLE;
		k.live_pa[UP_MGLRU_PAGES + i] = sim_pa(1000U + i);
	}
	r = sim_client(&k);
	CHECK(!rd_init(&c, &cfg, r, k.sig_pfd[0], &err));
	CHECK(!rd_run_loop(&c, out));
	fclose(out);
	CHECK(k.peeks == 1 && k.trims == 1 && k.replacements == 1 && k.cancels == 1);
	CHECK(c.dones == 2 && c.confirmed_total == 32 && c.rejected_total == 31);
	CHECK(c.canceled_total == 1 && c.trimmed_total == 1 && !c.unsettled_picks);
	CHECK(!c.armed && !up_ring_is_armed(r) && !upm_selected_count(c.v));
	CHECK(!upm_selfcheck(c.v) && !c.confirm_errors);
	CHECK(strstr(buf, " replace_rounds=2 trim_last=1\n") != NULL);
	CHECK(strstr(buf, "DONE status=canceled ") && strstr(buf, " count=31 slots="));
	CHECK(strstr(buf, "confirmed=0 rejected=31 reason=timeout_cancel run_index=1 run_count=2\n"));
	CHECK(strstr(buf, "EXIT status=ok reason=max_dones ") && strstr(buf, " runs=1 trimmed=1\n"));
	rd_free(&c);
	up_ring_close(r);
	sim_free(&k);
	free(buf);
}

static void test_replace_rounds(bool stale)
{
	struct rd_cfg cfg = {
		.ring_fd = 3, .interval_ms = 100, .hold_ms = 4000, .batch = 32,
		.file_batches = 4, .replace_ms = 1200, .replace_rounds = 2,
		.random_ties = true, .tie_seed = 71,
	};
	struct sim_kernel k;
	struct rd_ctx c;
	struct up_ring_client *r;
	struct up_mglru_apply original[4], first[4];
	struct itimerspec timer = { 0 };
	FILE *out = tmpfile();
	int err;

	sim_init(&k, CHG_NONE_TIMEOUT);
	/* Three disjoint sets let both handoffs succeed even if the policy
	 * excludes every page marked hot at the preceding peek. */
	k.pages[1] = 32 + 3 * 128;
	for (unsigned i = 64; i < k.pages[1]; i++) {
		k.live_state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_YOUNG | UP_MGLRU_ELIGIBLE;
		k.live_pa[UP_MGLRU_PAGES + i] = sim_pa(1000U + i);
	}
	r = sim_client(&k);
	CHECK(!rd_init(&c, &cfg, r, k.sig_pfd[0], &err));
	for (unsigned i = 0; i < 3; i++)
		CHECK(!rd_step_unarmed(&c, false, out));
	CHECK(c.armed && c.npicks == 128 && k.run_count == 4 && c.replace_at_ns);
	uint64_t end = c.arm_deadline_ns;

	memcpy(original, k.run, sizeof(original));
	k.defer_claim = true;
	c.replace_at_ns = 1;
	CHECK(!rd_step_armed(&c, false, true, out));
	CHECK(k.peeks == 1 && k.replacements == 1 && !c.dones && !c.run_index);
	CHECK(!c.replace_at_ns && c.arm_deadline_ns == end && c.draws == 8);
	memcpy(first, k.run, sizeof(first));
	for (unsigned n = 0; n < 4; n++) {
		CHECK(memcmp(&original[n], &first[n], sizeof(first[n])));
		CHECK(c.picks[32 * n].cookie == first[n].slot[0]);
	}
	/* Repeated timer wakeups at the same cursor cannot trigger another
	 * PEEK. Only settlement of a new DONE permits the next attempt. */
	CHECK(!rd_step_armed(&c, false, true, out));
	CHECK(k.peeks == 1 && k.replacements == 1 && !c.replace_at_ns && !c.dones);
	sim_finish_run(&k, 0);
	CHECK(!rd_step_armed(&c, true, false, out));
	CHECK(c.run_index == 1 && c.dones == 1 && c.confirmed_total == 32);
	CHECK(c.replace_at_ns && c.replace_at_ns < end && c.arm_deadline_ns == end);
	/* A ring-only wakeup must actually reprogram the one-shot timerfd
	 * for the next attempt instead of sleeping until the hold deadline. */
	CHECK(!timerfd_gettime(c.timer_fd, &timer));
	CHECK(!timer.it_interval.tv_sec && !timer.it_interval.tv_nsec &&
	      (timer.it_value.tv_sec || timer.it_value.tv_nsec) && timer.it_value.tv_sec < 2);
	CHECK(k.peeks == 1 && k.replacements == 1 && !up_ring_slot_since(r, k.seq, first[0].slot[0]));

	/* The second ioctl races a claim. On -ESTALE keep the first adopted
	 * suffix, including the order for the DONE published in the callback. */
	k.defer_claim = false;
	k.replace_rc = stale ? -ESTALE : 0;
	c.replace_at_ns = 1;
	CHECK(!rd_step_armed(&c, false, true, out));
	CHECK(k.peeks == 2 && k.replacements == 2 && c.run_index == 2 && c.dones == 2);
	CHECK(!c.replace_at_ns && c.arm_deadline_ns == end && c.draws == 11);
	CHECK(!memcmp(&first[0], &k.run[0], sizeof(first[0])));
	for (unsigned n = 1; n < 4; n++) {
		CHECK((memcmp(&first[n], &k.run[n], sizeof(first[n])) == 0) == stale);
		if (n >= 2)
			for (unsigned i = 0; i < 32; i++)
				CHECK(c.picks[(n - 2) * 32 + i].cookie == k.run[n].slot[i]);
	}
	CHECK(!up_ring_slot_since(r, k.seq, k.run[1].slot[0]));
	CHECK(c.npicks == 64 && upm_selected_count(c.v) == 64 && !upm_selfcheck(c.v));
	sim_finish_run(&k, 0);
	CHECK(!rd_step_armed(&c, true, true, out));
	CHECK(!c.replace_at_ns && c.arm_deadline_ns == end && k.peeks == 2);
	sim_finish_run(&k, 0);
	CHECK(!rd_step_armed(&c, true, false, out));
	CHECK(!c.armed && !up_ring_is_armed(r) && !upm_selected_count(c.v));
	CHECK(c.dones == 4 && c.confirmed_total == 128 && !c.rejected_total && !c.confirm_errors);
	CHECK(!upm_selfcheck(c.v) && upm_get_stats(c.v)->selected == (stale ? 256U : 352U));
	CHECK(!k.cancels && k.runs == 1 && k.refreshes == 3 && k.peeks == 2 && k.replacements == 2);
	rd_free(&c);
	up_ring_close(r);
	sim_free(&k);
	fclose(out);
}

static void test_cool_cli(void)
{
	int fd = open("/dev/null", O_RDONLY), err;
	char number[16];
	const char *argv[] = {
		"upager-ringd", "--ring-fd", number, "--batch", "32", "--interval-ms", "100",
		"--swappiness", "0", "--tie-seed", "71", "--replace-ms", "500",
		"--hold-ms", "2000", "--file-batches", "4", "--trim-last", "1",
		"--replace-rounds", "2", "--cool-ms", "250", "--cool-ms", "250",
		"--spare-last", "1",
	};
	struct rd_cfg cfg, good;
	struct sim_kernel k;
	struct rd_ctx c;
	struct up_ring_client *r;
	char *buf = NULL;
	size_t len = 0;
	FILE *out = open_memstream(&buf, &len);

	CHECK(fd >= 0 && out);
	snprintf(number, sizeof(number), "%d", fd);
	CHECK(!rd_parse_cli(21, argv, &cfg, out) && !cfg.cool_ms);
	CHECK(!rd_parse_cli(23, argv, &good, out) && good.cool_ms == 250);
	CHECK(rd_parse_cli(25, argv, &cfg, out) == 2);
	argv[23] = "--spare-last";
	argv[24] = "1";
	CHECK(!rd_parse_cli(25, argv, &cfg, out) && cfg.spare_last);
	CHECK(rd_parse_cli(27, argv, &cfg, out) == 2);
	argv[24] = "0";
	CHECK(rd_parse_cli(25, argv, &cfg, out) == 2);
	argv[24] = "1";
	argv[21] = "--max-dones";
	CHECK(rd_parse_cli(25, argv, &cfg, out) == 2);
	argv[21] = "--cool-ms";
	argv[22] = "0";
	CHECK(rd_parse_cli(23, argv, &cfg, out) == 2);
	argv[22] = "99";
	CHECK(rd_parse_cli(23, argv, &cfg, out) == 2);
	argv[22] = "100";
	CHECK(!rd_parse_cli(23, argv, &cfg, out));
	argv[22] = "500";
	CHECK(!rd_parse_cli(23, argv, &cfg, out));
	argv[22] = "501";
	CHECK(rd_parse_cli(23, argv, &cfg, out) == 2);
	argv[22] = "250";
	argv[20] = "3";
	CHECK(rd_parse_cli(23, argv, &cfg, out) == 2);
	argv[19] = "--max-dones";
	CHECK(rd_parse_cli(23, argv, &cfg, out) == 2);
	argv[19] = "--replace-rounds";
	argv[20] = "2";
	argv[17] = "--max-dones";
	CHECK(rd_parse_cli(23, argv, &cfg, out) == 2);
	good.max_samples = 1;
	sim_init(&k, CHG_NONE_TIMEOUT);
	r = sim_client(&k);
	CHECK(!rd_init(&c, &good, r, k.sig_pfd[0], &err));
	CHECK(!rd_run_loop(&c, out) && !k.cools);
	fclose(out);
	CHECK(strstr(buf, " replace_rounds=2 trim_last=1 cool_ms=250\n"));
	rd_free(&c);
	up_ring_close(r);
	sim_free(&k);
	close(fd);
	free(buf);
}

enum cool_test { COOL_OK, COOL_SHORT, COOL_FAULT, COOL_HOT, COOL_RACE, COOL_EQUAL };

/* Independently check the fixed-width, high-word-first file mask. */
static bool cool_mask_matches(const char *line, unsigned pages, unsigned bit, bool set)
{
	const char *mask = line ? strstr(line, " mask=") : NULL;
	unsigned digits = 16 * ((pages + 63) / 64);

	if (!mask || mask >= line + strcspn(line, "\n") || bit >= pages)
		return false;
	mask += 6;
	if (strcspn(mask, "\n") != digits)
		return false;
	for (unsigned i = 0; i < digits; i++) {
		char digit = set && i == bit / 4 ? "1248"[bit % 4] : '0';

		if (mask[digits - 1 - i] != digit)
			return false;
	}
	return true;
}

static void test_cool_window(enum cool_test which)
{
	struct rd_cfg cfg = {
		.ring_fd = 3, .interval_ms = 100, .hold_ms = 5000, .batch = 32,
		.file_batches = 4, .replace_ms = 1200, .replace_rounds = 2,
		.trim_last = true, .cool_ms = 250, .random_ties = true, .tie_seed = 71,
	};
	struct sim_kernel k;
	struct rd_ctx c;
	struct up_ring_client *r;
	struct upm_page_info page;
	char *buf = NULL;
	size_t len = 0;
	FILE *out = open_memstream(&buf, &len);
	uint64_t end, start, before;
	uint16_t candidate;
	unsigned added = which == COOL_OK || which == COOL_EQUAL;
	bool failed = which == COOL_FAULT || which == COOL_RACE;
	int err;

	if (which == COOL_EQUAL)
		cfg.replace_ms = cfg.cool_ms;
	/* 128 original nominees. The first new suffix takes 96 of the
	 * 159 alternatives. Only 63 ordinary candidates remain at index 2. */
	sim_init(&k, CHG_NONE_TIMEOUT);
	k.pages[1] = 32 + 128 + 96 + 63;
	for (unsigned i = 64; i < k.pages[1]; i++) {
		k.live_state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_YOUNG | UP_MGLRU_ELIGIBLE;
		k.live_pa[UP_MGLRU_PAGES + i] = sim_pa(1000U + i);
	}
	r = sim_client(&k);
	CHECK(!rd_init(&c, &cfg, r, k.sig_pfd[0], &err));
	for (unsigned i = 0; i < 3; i++)
		CHECK(!rd_step_unarmed(&c, false, out));
	CHECK(c.armed && c.npicks == 128 && k.run_count == 4 && c.armed_seq == 3);
	end = c.arm_deadline_ns;
	candidate = k.run[1].slot[0];
	k.cool_bit = candidate - UP_MGLRU_PAGES;
	k.cool_rc = which == COOL_FAULT ? -EFAULT : which == COOL_RACE ? -ESTALE : 0;
	k.cool_hot = which == COOL_HOT;
	k.defer_claim = true;
	sim_finish_run(&k, 0);
	c.replace_at_ns = 1;
	CHECK(!rd_step_armed(&c, true, true, out));
	if (which != COOL_RACE)
		CHECK(c.run_index == 1 && c.npicks == 96 && c.confirmed_total == 32);
	CHECK(k.peeks == 1 && k.replacements == 1 && !k.trims && k.cools == 1);
	CHECK(!upm_page_info(c.v, candidate, &page) && !page.selected && !page.eligible);
	CHECK(c.arm_deadline_ns == end);
	if (!failed)
		CHECK(c.cool_start_ns >= k.cool_return_ns && c.cool_start_ns <= mono_ns());
	if (which != COOL_RACE) {
		CHECK(!c.replace_at_ns);
		sim_finish_run(&k, 0);
		CHECK(!rd_step_armed(&c, true, false, out));
	}
	CHECK(c.run_index == 2 && c.npicks == 64 && c.replace_at_ns && c.confirmed_total == 64);
	if (which == COOL_EQUAL)
		CHECK(c.replace_at_ns == c.cool_start_ns + UINT64_C(250000000));
	/* Advance just the observation clock in this offline simulation.
	 * The ioctl failure and the short observation must never add a slot. */
	if (!failed)
		c.cool_start_ns = mono_ns() - (which == COOL_SHORT ? 0 : UINT64_C(250000000));
	start = c.cool_start_ns;
	c.replace_at_ns = 1;
	before = mono_ns();
	CHECK(!rd_step_armed(&c, false, true, out));
	CHECK(k.peeks == 2 && k.replacements == 2 && k.cools == 1);
	CHECK(k.trims == 1 - added && c.trimmed_total == 1 - added);
	CHECK(c.arm_deadline_ns == end && c.npicks == 63 + added && !c.replace_at_ns);
	CHECK(c.run_size[3] == 31 + added && k.run[3].count == c.run_size[3]);
	for (unsigned i = 0; i < c.npicks; i++)
		CHECK((c.picks[i].cookie == candidate) == (added && i == 63));
	CHECK(!upm_page_info(c.v, candidate, &page) && page.selected == added);
	while (k.run_count)
		sim_finish_run(&k, 0);
	CHECK(!rd_step_armed(&c, true, false, out));
	CHECK(!c.armed && c.dones == 4 && c.confirmed_total == 127 + added && !c.rejected_total);
	CHECK(!c.confirm_errors && !upm_selfcheck(c.v) && !upm_selected_count(c.v));
	CHECK((up_ring_slot_since(r, k.seq, candidate) == 0) == added);
	fclose(out);
	const char *cool = strstr(buf, "COOL seq=3 index=1 ");
	const char *first = strstr(buf, "HANDOFF ");
	const char *second = first ? strstr(first + 1, "HANDOFF ") : NULL;
	const char *window = second ? strstr(second, " window_ns=") : NULL;
	uint64_t elapsed = 0;
	unsigned cooled, logged;
	int rc;

	CHECK(first && cool && second && first < cool && cool < second && !strstr(second + 1, "HANDOFF "));
	CHECK(cool && sscanf(cool, "COOL seq=3 index=1 rc=%d marked=%u", &rc, &logged) == 2 &&
	      rc == k.cool_rc && logged == !failed);
	CHECK(window && sscanf(window, " window_ns=%" SCNu64 " cooled=%u added=%u",
			       &elapsed, &cooled, &logged) == 3 && logged == added && cooled == added);
	CHECK(cool_mask_matches(cool, k.pages[1], k.cool_bit, !failed));
	CHECK(cool_mask_matches(window, k.pages[1], k.cool_bit, added));
	if (!failed)
		CHECK(elapsed >= before - start && elapsed <= k.cool_peek_ns - start);
	else
		CHECK(!start && !elapsed);
	rd_free(&c);
	up_ring_close(r);
	sim_free(&k);
	free(buf);
}

enum spare_case {
	SP_UNUSED, SP_USED, SP_BOTH_HOT, SP_ONE_ONLY, SP_STALE, SP_CANCEL,
	SP_CANCEL_LAST, SP_EARLY, SP_WRONG,
};

static void test_spare(enum spare_case which)
{
	struct rd_cfg cfg = {
		.ring_fd = 3, .interval_ms = 100, .hold_ms = 5000, .batch = 32,
		.file_batches = 4, .max_dones = 4, .replace_ms = 1200, .replace_rounds = 2,
		.trim_last = true, .cool_ms = 250, .spare_last = true,
		.random_ties = true, .tie_seed = 15,
	};
	struct sim_kernel k;
	struct rd_ctx c;
	struct up_ring_client *r;
	struct upm_page_info page;
	struct up_mglru_apply old[2];
	char *buf = NULL, expected[192];
	size_t len = 0;
	FILE *out = open_memstream(&buf, &len);
	bool offered = which != SP_ONE_ONLY, accepted = offered && which != SP_STALE;
	bool used = which == SP_USED || which == SP_BOTH_HOT;
	unsigned canceled = which == SP_CANCEL ? 2U : which == SP_CANCEL_LAST ? 1U : 0U;
	unsigned confirmed = 128 - 32 * canceled - (which == SP_BOTH_HOT);
	unsigned rejected = 32 * canceled + used + (which == SP_BOTH_HOT);
	uint16_t primary, spare;
	int err;

	/* Two previously excluded slots cool. Leave 63 ordinary candidates
	 * at the second cursor to force one primary and at most one spare.
	 */
	sim_init(&k, CHG_NONE_TIMEOUT);
	k.pages[1] = 32 + 128 + 96 + 63;
	for (unsigned i = 64; i < k.pages[1]; i++) {
		k.live_state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_YOUNG | UP_MGLRU_ELIGIBLE;
		k.live_pa[UP_MGLRU_PAGES + i] = sim_pa(1000U + i);
	}
	r = sim_client(&k);
	CHECK(!rd_init(&c, &cfg, r, k.sig_pfd[0], &err));
	for (unsigned i = 0; i < 3; i++)
		CHECK(!rd_step_unarmed(&c, false, out));
	CHECK(c.armed && c.npicks == 128 && k.run_count == 4);
	k.cool_bit = k.run[1].slot[0] - UP_MGLRU_PAGES;
	if (offered)
		k.second_cool = k.run[1].slot[1] - UP_MGLRU_PAGES;
	k.defer_claim = true;
	sim_finish_run(&k, 0);
	c.replace_at_ns = 1;
	CHECK(!rd_step_armed(&c, true, true, out));
	CHECK(!k.spare_calls && !c.spare.nr_pages && k.cools == 1 && c.draws == 7);
	sim_finish_run(&k, 0);
	CHECK(!rd_step_armed(&c, true, false, out));
	CHECK(c.run_index == 2 && c.npicks == 64 && c.confirmed_total == 64);
	memcpy(old, k.run + 2, sizeof(old));
	if (which == SP_STALE) {
		k.replace_rc = -ESTALE;
		k.defer_claim = false; /* old DONE published during the failed ioctl */
	}
	c.cool_start_ns = mono_ns() - UINT64_C(250000000);
	c.replace_at_ns = 1;
	CHECK(!rd_step_armed(&c, false, true, out));
	primary = k.run[3].slot[31];
	spare = k.spare_slot;
	CHECK(k.peeks == 2 && k.replacements == 2 && k.spare_calls == offered);
	CHECK(c.spare.nr_pages == accepted && c.spare.cookie == spare && primary != spare);
	CHECK(c.draws == (which == SP_STALE ? 7U : 9U + accepted));
	CHECK(c.npicks == (which == SP_STALE ? 32U : 64U) && !c.trimmed_total);
	CHECK(upm_selected_count(c.v) == c.npicks + accepted && !upm_selfcheck(c.v));
	if (which == SP_STALE)
		CHECK(!memcmp(old, k.run + 2, sizeof(old)));
	if (accepted)
		CHECK(!upm_page_info(c.v, spare, &page) && page.selected);
	k.switch_last = used;
	k.spare_hot = which == SP_BOTH_HOT;
	if (which == SP_WRONG || which == SP_EARLY) {
		if (which == SP_WRONG)
			sim_finish_run(&k, 0);
		uint32_t pos = k.cq->tail;

		sim_finish_run(&k, 0);
		k.cq->event[pos & (UP_RING_CQ_SIZE - 1)].spare_slot =
			which == SP_WRONG ? primary : spare;
		CHECK(rd_step_armed(&c, true, false, out) == -1 && c.unsettled_reported);
		CHECK(c.unsettled_picks == (which == SP_WRONG ? 32U : 64U));
		CHECK(!c.spare.nr_pages && upm_selected_count(c.v) == c.unsettled_picks);
		CHECK(!upm_page_info(c.v, spare, &page) && !page.selected && !page.eligible);
		CHECK(c.confirmed_total + c.unsettled_picks == 128 && !c.rejected_total);
		CHECK(!strstr(buf, "SPARE primary=") && strstr(buf, "reason=poll_error"));
		CHECK(!rd_reset_mglru(&c) && !upm_selected_count(c.v) && !c.spare.nr_pages);
		goto done;
	}
	if (canceled) {
		if (which == SP_CANCEL_LAST) {
			sim_finish_run(&k, 0);
			c.arm_deadline_ns = 0;
			CHECK(!rd_step_armed(&c, true, true, out));
		} else {
			CHECK(!rd_disarm_for_shutdown(&c, out));
		}
		CHECK(k.cancels == 1 && c.canceled_total == canceled);
	} else {
		while (k.run_count)
			sim_finish_run(&k, 0);
	}
	CHECK(!rd_run_loop(&c, out));
	CHECK(!c.armed && !c.npicks && !c.spare.nr_pages && c.dones == 4);
	CHECK(c.confirmed_total == confirmed && c.rejected_total == rejected);
	CHECK(!c.confirm_errors && !upm_selected_count(c.v) && !upm_selfcheck(c.v));
	CHECK(upm_get_stats(c.v)->rejected[UPM_REJ_ACTIVATED] == rejected - 32 * canceled);
	CHECK(upm_get_stats(c.v)->selected == (which == SP_STALE ? 224U : 288U + accepted));
	CHECK(strstr(buf, " cool_ms=250 spare_last=1\n"));
	snprintf(expected, sizeof(expected), " spare=%u spare_seed=%u\n", spare, accepted ? 24U : 0U);
	CHECK(strstr(buf, expected));
	snprintf(expected, sizeof(expected), " confirmed=%u rejected=%u resets=0 ", confirmed, rejected);
	CHECK(strstr(buf, expected));
	if (accepted) {
		snprintf(expected, sizeof(expected), "SPARE primary=%u spare=%u used=%u\nDONE ",
			 primary, spare, (unsigned)used);
		const char *line = strstr(buf, expected);

		CHECK(line && !strstr(line + 1, "SPARE primary="));
		snprintf(expected, sizeof(expected), ",%u isolated=", used ? spare : primary);
		CHECK(line && strstr(line, expected));
		if (!used) {
			CHECK(!upm_page_info(c.v, spare, &page) && !page.selected && !page.eligible);
		} else {
			CHECK(!upm_page_info(c.v, primary, &page) && !page.selected);
			CHECK(up_ring_slot_since(r, k.seq, primary) != 0);
			CHECK((up_ring_slot_since(r, k.seq, spare) == 0) == (which == SP_USED));
			CHECK(line && strstr(line, which == SP_USED ?
				"recent=0x00000000 confirmed=32 rejected=0 " :
				"recent=0x80000000 confirmed=31 rejected=1 "));
		}
	} else {
		CHECK(!strstr(buf, "SPARE primary="));
	}
done:
	fclose(out);
	rd_free(&c);
	up_ring_close(r);
	sim_free(&k);
	free(buf);
}

static void test_swap_spare_cli(void)
{
	int fd = open("/dev/null", O_RDONLY);
	char number[16];
	const char *argv[] = {
		"ringd", "--ring-fd", number, "--interval-ms", "250", "--batch", "32",
		"--swappiness", "100", "--mode", "anon", "--swap-spare", "1",
		"--tie-seed", "0", "--drain-ms", "300",
	};
	struct rd_cfg cfg;
	char *buf = NULL;
	size_t len = 0;
	FILE *out = open_memstream(&buf, &len);

	CHECK(fd >= 0 && out);
	snprintf(number, sizeof(number), "%d", fd);
	CHECK(rd_parse_cli(13, argv, &cfg, out) == 2);
	CHECK(!rd_parse_cli(15, argv, &cfg, out) && cfg.swap_spare && !cfg.drain_enabled);
	CHECK(!rd_parse_cli(17, argv, &cfg, out) && cfg.swap_spare && cfg.drain_ms == 300);
	for (unsigned i = 0; i < 3; i++) {
		argv[10] = (const char *[]){ "file", "bg", "bg-anon" }[i];
		CHECK(rd_parse_cli(15, argv, &cfg, out) == 2);
	}
	argv[10] = "anon";
	argv[6] = "31";
	CHECK(rd_parse_cli(15, argv, &cfg, out) == 2);
	argv[6] = "32";
	argv[12] = "0";
	CHECK(rd_parse_cli(15, argv, &cfg, out) == 2);
	argv[12] = "1";
	argv[15] = "--swap-spare";
	argv[16] = "1";
	CHECK(rd_parse_cli(17, argv, &cfg, out) == 2);
	argv[15] = "--file-batches";
	CHECK(rd_parse_cli(17, argv, &cfg, out) == 2);
	argv[15] = "--access-feed";
	argv[16] = "disabled";
	CHECK(rd_parse_cli(17, argv, &cfg, out) == 2);
	close(fd);
	fclose(out);
	free(buf);
}

/* A younger generation may itself be selectable after a full draw.
 * A direct second draw would take it, but the spare must not.
 */
static void test_swap_spare_generation(void)
{
	struct rd_ctx c = {
		.cfg = { .mode = RD_MODE_ANON, .file_batches = 1, .batch = 32,
			 .random_ties = true, .swap_spare = true },
		.epochs_since_reset = 3, .v = rd_new_vec(),
	};
	struct upm_page p = { .type = UPM_ANON, .flags = UPM_F_ELIGIBLE | UPM_F_SWAPCACHE };
	struct upm_pick next;

	for (p.cookie = 0; p.cookie < 32; p.cookie++)
		CHECK(!upm_add(c.v, &p));
	p.flags = UPM_F_ELIGIBLE;
	CHECK(!upm_add(c.v, &p) && !upm_age(c.v, UPM_SWAPPINESS_ANON_ONLY));
	CHECK(!strcmp(rd_select_picks(&c, UPM_SWAPPINESS_ANON_ONLY), "ok"));
	CHECK(c.npicks == 32 && c.draws == 1 && !c.spare.nr_pages);
	CHECK(!upm_select_seeded(c.v, UPM_SWAPPINESS_ANON_ONLY, UPM_MAX_BATCH, &next, 1, NULL, 1));
	CHECK(next.cookie == 32 && next.seq > c.picks[31].seq && !upm_selfcheck(c.v));
	upm_destroy(c.v);
}

static void test_swap_spare(enum swap_case which)
{
	struct rd_cfg cfg = {
		.ring_fd = 3, .interval_ms = 20, .hold_ms = 500, .batch = 32,
		.swappiness = 100, .max_dones = 1, .max_samples = 10, .mode = RD_MODE_ANON,
		.random_ties = true, .tie_seed = which == SW_ZERO ? 5 : 15, .swap_spare = true,
		.drain_enabled = which != SW_NO_DRAIN, .drain_ms = 300,
	};
	struct sim_kernel k;
	struct rd_ctx c;
	struct up_ring_client *r;
	struct upm_page_info page;
	bool offered = which != SW_SHORT;
	bool used = offered && which != SW_CANCEL && which != SW_UNUSED;
	unsigned immediate = which == SW_CANCEL ? 0 : 2 + (which == SW_RECLAIMED);
	unsigned pending = which == SW_CANCEL ? 0 : 32 - immediate - (which == SW_BOTH_HOT);
	unsigned drained = !cfg.drain_enabled || which == SW_STALE_DRAIN ? 0 : pending;
	unsigned confirmed = immediate + drained;
	unsigned rejected = 32 + used - confirmed;
	uint16_t primary, spare;
	char *buf = NULL, expected[128];
	size_t len = 0;
	FILE *out = open_memstream(&buf, &len);
	int err, rc = 0;

	sim_setup_anon_swap(&k, ANON_WITH_SPARE);
	k.swap_case = which;
	r = sim_client(&k);
	CHECK(!rd_init(&c, &cfg, r, k.sig_pfd[0], &err));
	for (unsigned i = 0; i < 10 && !c.armed && !rc; i++)
		rc = rd_step_unarmed(&c, false, out);
	CHECK(k.spare_calls == offered && c.draws == 1U + offered);
	spare = k.spare_slot;
	if (offered) {
		/* Independent draw from sorted remainder, including valid slot 0. */
		CHECK(spare == (which == SW_ZERO ? 0 : 18));
		snprintf(expected, sizeof(expected), " spare=%u spare_seed=%u\n",
			 spare, cfg.tie_seed + 1);
		CHECK(strstr(buf, expected));
	} else {
		CHECK(strstr(buf, " spare=- spare_seed=0\n"));
	}
	if (which == SW_UNSUPPORTED || which == SW_BAD_ACK) {
		CHECK(rc == -1 && !k.arm_swaps && !c.dones && !c.spare.nr_pages);
		CHECK(!upm_page_info(c.v, spare, &page) && !page.selected && !page.eligible);
		CHECK(!c.confirmed_total && !strstr(buf, "SPARE primary="));
		CHECK(c.armed == (which == SW_BAD_ACK) && up_ring_is_armed(r) == c.armed);
		CHECK(c.unsettled_picks == (c.armed ? 32U : 0U));
		CHECK(c.rejected_total + c.unsettled_picks == 32);
		goto done;
	}
	CHECK(!rc && c.armed && k.arm_swaps == 1 && c.npicks == 32);
	CHECK(c.spare.nr_pages == offered && upm_selected_count(c.v) == 32U + offered);
	primary = k.armed_req.slot[31];
	if (offered) {
		CHECK(primary == (which == SW_ZERO ? 4 : 20));
		CHECK(c.spare.type == UPM_ANON && c.spare.seq == c.picks[31].seq);
		for (unsigned i = 0; i < 32; i++)
			CHECK(spare != k.armed_req.slot[i]);
	}
	if (which >= SW_WRONG_SLOT) {
		struct up_ring_event *e = &k.cq->event[(k.cq->tail - 1) & (UP_RING_CQ_SIZE - 1)];

		if (which == SW_WRONG_SEQ)
			e->seq++;
		else
			e->spare_slot = which == SW_NO_TAG ? spare : UP_RING_ANON_SPARE | primary;
		CHECK(rd_step_armed(&c, true, false, out) == -1 && c.unsettled_picks == 32);
		CHECK(!c.spare.nr_pages && !c.dones && !c.confirmed_total && !c.rejected_total);
		CHECK(!strstr(buf, "SPARE primary=") && strstr(buf, "reason=poll_error"));
		CHECK(!upm_page_info(c.v, spare, &page) && !page.selected && !page.eligible);
		goto done;
	}
	if (which == SW_CANCEL)
		CHECK(!rd_disarm_for_shutdown(&c, out) && k.cancels == 1 && c.canceled_total == 1);
	else
		CHECK(!rd_step_armed(&c, true, false, out));
	CHECK(!c.armed && !c.npicks && !c.spare.nr_pages && c.dones == 1);
	CHECK(c.charge_confirmed_total == immediate && c.confirmed_total == immediate);
	CHECK(c.drain_count == (cfg.drain_enabled ? pending : 0));
	CHECK(upm_selected_count(c.v) == c.drain_count);
	if (c.drain_pending) {
		for (unsigned i = 0; i < c.drain_count; i++) {
			unsigned pos = i + 2;
			uint16_t slot = used && pos == 31 ? spare : k.armed_req.slot[pos];

			CHECK(c.drain_picks[i].cookie == slot);
		}
		if (which == SW_STALE_DRAIN)
			k.generation++;
		CHECK(!rd_step_drain(&c, out));
		CHECK(k.drains == 1 && !c.drain_count && !c.drain_pending);
	}
	CHECK(!rd_run_loop(&c, out) && strstr(buf, " swap_spare=1\n"));
	CHECK(!k.non_cold_nominated_bug && !k.hot_reclaimed_bug && !k.drain_proto_bug);
	CHECK(c.confirmed_total == confirmed && c.rejected_total == rejected);
	CHECK(c.drain_confirmed_total == drained && c.drain_unreclaimed_total == pending - drained);
	CHECK(upm_get_stats(c.v)->rejected[UPM_REJ_ACTIVATED] == (unsigned)used + (which == SW_BOTH_HOT));
	snprintf(expected, sizeof(expected), " confirmed=%u rejected=%u resets=0 ", confirmed, rejected);
	CHECK(strstr(buf, expected));
	if (offered) {
		snprintf(expected, sizeof(expected), "SPARE primary=%u spare=%u used=%u\nDONE ",
			 primary, spare, (unsigned)used);
		const char *line = strstr(buf, expected);

		CHECK(line && !strstr(line + 1, "SPARE primary="));
		snprintf(expected, sizeof(expected), ",%u isolated=", used ? spare : primary);
		const char *end = line ? strchr(strchr(line, '\n') + 1, '\n') : NULL;

		CHECK(end && strstr(line, expected) && strstr(line, expected) < end);
		if (!used)
			CHECK(!upm_page_info(c.v, spare, &page) && !page.selected && !page.eligible);
		else
			CHECK(!upm_page_info(c.v, primary, &page) && !page.selected);
	} else {
		CHECK(!strstr(buf, "SPARE primary="));
	}
done:
	CHECK(!c.confirm_errors && !upm_selfcheck(c.v));
	CHECK(upm_selected_count(c.v) == c.unsettled_picks);
	if (c.unsettled_picks)
		CHECK(!rd_reset_mglru(&c) && !upm_selected_count(c.v) && !c.spare.nr_pages);
	fclose(out);
	rd_free(&c);
	up_ring_close(r);
	sim_free(&k);
	free(buf);
}

static void test_swap_file_cli(void)
{
	int fd = open("/dev/null", O_RDONLY);
	char number[16];
	const char *argv[] = {
		"ringd", "--ring-fd", number, "--batch", "32", "--interval-ms", "250",
		"--swappiness", "201", "--tie-seed", "159", "--mode", "anon",
		"--swap-file", "32", "--drain-ms", "300", "--swap-spare", "1",
		"--max-dones", "2", "--swap-file-spare", "1", "--swap-file-spare", "1",
	};
	struct rd_cfg cfg;
	FILE *out = tmpfile();

	CHECK(fd >= 0 && out);
	snprintf(number, sizeof(number), "%d", fd);
	CHECK(rd_parse_cli(15, argv, &cfg, out) == 2);
	CHECK(!rd_parse_cli(17, argv, &cfg, out) && cfg.swap_file == 32 && !cfg.swap_spare);
	CHECK(!rd_parse_cli(21, argv, &cfg, out) && cfg.swap_file == 32 && cfg.swap_spare);
	CHECK(!rd_parse_cli(23, argv, &cfg, out) && cfg.swap_file_spare);
	CHECK(rd_parse_cli(25, argv, &cfg, out) == 2);
	argv[22] = "0";
	CHECK(rd_parse_cli(23, argv, &cfg, out) == 2);
	argv[22] = "1";
	argv[14] = "31";
	CHECK(rd_parse_cli(23, argv, &cfg, out) == 2);
	argv[13] = "--swap-file-spare";
	argv[14] = "1";
	CHECK(rd_parse_cli(17, argv, &cfg, out) == 2);
	argv[13] = "--swap-file";
	argv[14] = "0";
	CHECK(rd_parse_cli(17, argv, &cfg, out) == 2);
	argv[14] = "33";
	CHECK(rd_parse_cli(17, argv, &cfg, out) == 2);
	argv[14] = "1";
	argv[16] = "1";
	CHECK(!rd_parse_cli(17, argv, &cfg, out) && cfg.swap_file == 1 && cfg.drain_ms == 1);
	argv[16] = "0";
	CHECK(rd_parse_cli(17, argv, &cfg, out) == 2);
	argv[16] = "300";
	argv[8] = "200";
	CHECK(rd_parse_cli(17, argv, &cfg, out) == 2);
	argv[8] = "201";
	argv[4] = "31";
	CHECK(rd_parse_cli(17, argv, &cfg, out) == 2);
	argv[4] = "32";
	argv[12] = "bg-anon";
	CHECK(rd_parse_cli(17, argv, &cfg, out) == 2);
	argv[12] = "anon";
	argv[17] = "--swap-file";
	CHECK(rd_parse_cli(19, argv, &cfg, out) == 2);
	argv[17] = "--access-feed";
	argv[18] = "disabled";
	CHECK(rd_parse_cli(19, argv, &cfg, out) == 2);
	argv[9] = "--max-samples";
	CHECK(rd_parse_cli(17, argv, &cfg, out) == 2);
	close(fd);
	fclose(out);
}

static void test_swap_file(enum pair_case which, bool want_spare)
{
	struct rd_cfg cfg = {
		.ring_fd = 3, .interval_ms = 250, .hold_ms = 3000, .batch = 32,
		.swappiness = 201, .max_dones = which == PAIR_LIMIT ? 1 : 2, .max_samples = 4,
		.mode = RD_MODE_ANON, .random_ties = true, .tie_seed = 159,
		.drain_enabled = true, .drain_ms = 300, .swap_spare = which != PAIR_NO_SPARE,
		.swap_file = !want_spare && which == PAIR_NO_SPARE ? 1 : 32,
		.swap_file_spare = want_spare,
	};
	struct sim_kernel k;
	struct rd_ctx c;
	struct up_ring_client *r;
	bool paired = which != PAIR_NO_FILE && which != PAIR_LIMIT;
	bool switched = cfg.swap_spare && which != PAIR_FEW && which != PAIR_CANCEL &&
			which != PAIR_ANON_IDLE;
	bool active = which == PAIR_PREFIX;
	unsigned offered = !paired ? 0 : which == PAIR_FEW ? 5 : cfg.swap_file;
	unsigned reserve = !want_spare || offered < 32 || which == PAIR_EXACT ? 0 :
			   cfg.swap_spare ? 8193 : 8202;
	unsigned prefix = which == PAIR_ZERO || which == PAIR_NO_DRAIN ? 0 :
			  which == PAIR_PREFIX ? 7 : offered;
	bool file_used = reserve && prefix == 32 && which != PAIR_FILE_IDLE &&
			 which != PAIR_FILE_ERROR && which != PAIR_CANCEL;
	unsigned file_ok = which == PAIR_FILE_ERROR || which == PAIR_CANCEL ? 0 :
			   prefix - (which == PAIR_PREFIX || which == PAIR_FILE_HOT);
	unsigned anon_ok = which == PAIR_NO_DRAIN ? 32 :
			   which == PAIR_PREFIX || which == PAIR_FILE_ERROR || !paired ? 2 : 0;
	unsigned pending = which == PAIR_CANCEL ? 0 : 32 - anon_ok;
	unsigned charge = anon_ok + file_ok;
	unsigned rejected = switched + file_used + prefix - file_ok + (which == PAIR_CANCEL ? 32 : 0);
	struct upm_page_info page;
	char *buf = NULL, expected[160];
	size_t len = 0;
	FILE *out = open_memstream(&buf, &len);
	int err;

	sim_setup_anon_swap(&k, ANON_WITH_SPARE);
	k.pair_case = which;
	k.swap_case = SW_USED;
	k.file_cold = which == PAIR_NO_FILE ? 0 : which == PAIR_FEW ? 5 :
		      which == PAIR_EXACT ? 32 : 128;
	k.pages[0] = k.pages[1] = 256;
	for (unsigned i = 0; i < 256; i++) {
		k.live_state[0][i] = k.live_state[0][0];
		k.live_state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_YOUNG | UP_MGLRU_ELIGIBLE |
				      (active ? UP_MGLRU_ACTIVE : 0);
		k.live_pa[i] = sim_pa(i + 1);
		k.live_pa[UP_MGLRU_PAGES + i] = sim_pa(1000 + i);
	}
	r = sim_client(&k);
	CHECK(!rd_init(&c, &cfg, r, k.sig_pfd[0], &err));
	for (unsigned i = 0; i < 3; i++)
		CHECK(!rd_step_unarmed(&c, false, out) && !c.armed);
	CHECK(rd_step_unarmed(&c, false, out) == (which == PAIR_UNSUPPORTED ? -1 : 0));
	CHECK(k.file_spare == reserve);
	if (which == PAIR_UNSUPPORTED) {
		CHECK(!c.armed && !c.confirmed_total && c.rejected_total == 64);
		CHECK(!c.spare.nr_pages && !upm_selected_count(c.v) && !k.arm_swaps);
		goto done;
	}
	CHECK(c.armed && c.npicks == 32 + offered && c.run_count == 1U + paired);
	CHECK(upm_selected_count(c.v) == c.npicks + cfg.swap_spare + !!reserve);
	CHECK(c.draws == 1U + cfg.swap_spare + paired + !!reserve && c.armed_total == 1U + paired);
	CHECK(up_ring_get_stats(r)->arm_swap_files == paired && k.arm_swaps == !paired);
	if (cfg.swap_spare)
		CHECK(strstr(buf, " spare=0 spare_seed=160"));
	if (paired) {
		CHECK(c.picks[32].seq == 1U + active && c.picks[32].type == UPM_FILE);
		CHECK(k.run[1].count == offered && c.run_size[1] == offered);
		CHECK(strstr(buf, " run_index=0 run_count=2\nARMED "));
		if (reserve) {
			CHECK(c.file_spare.type == UPM_FILE && c.file_spare.seq == c.picks[63].seq);
			CHECK(!upm_page_info(c.v, reserve, &page) && page.selected);
			snprintf(expected, sizeof(expected),
				 " hold_ms=3000 spare=%u spare_seed=%u run_index=1 run_count=2\n",
				 reserve, cfg.swap_spare ? 162 : 161);
			CHECK(strstr(buf, expected));
		} else if (want_spare) {
			CHECK(strstr(buf, " hold_ms=3000 spare=- spare_seed=0 run_index=1 run_count=2\n"));
		} else {
			CHECK(strstr(buf, " hold_ms=3000 run_index=1 run_count=2\n"));
		}
		if (offered == 32 && which != PAIR_EXACT)
			CHECK(k.run[1].slot[0] == (cfg.swap_spare ? 8294 : 8192) &&
			      k.run[1].slot[31] == 8304);
	} else {
		CHECK(!strstr(buf, "run_index="));
	}
	if (which == PAIR_BAD_ORDER || which == PAIR_BAD_SHORT || which == PAIR_BAD_FILE_SLOT) {
		CHECK(rd_step_armed(&c, true, false, out) == -1 && c.unsettled_picks == 64);
		CHECK(!c.dones && !c.confirmed_total && !c.spare.nr_pages && !k.drains);
		goto done;
	}
	if (which == PAIR_MUTATED || which == PAIR_PREFIX) {
		struct up_mglru_result res;
		bool got;
		int code;

		CHECK(!up_ring_poll_armed(r, &res, &code, &got) && got && !code);
		CHECK(!settle_done(&c, &res, code, "charge", out));
		CHECK(c.armed && c.run_index == 1 && c.npicks == offered && c.dones == 1);
		CHECK(!c.drain_pending && c.drain_count == pending && !k.drains);
		CHECK(upm_selected_count(c.v) == offered + pending + !!reserve);
		CHECK(!c.spare.nr_pages && c.file_spare.nr_pages == !!reserve);
		if (which == PAIR_MUTATED) {
			k.cq->event[k.sq->cq_head & (UP_RING_CQ_SIZE - 1)].seq++;
			CHECK(rd_step_armed(&c, true, false, out) == -1 && c.unsettled_picks == 32);
			CHECK(!c.drain_count && !k.drains && c.drain_unreclaimed_total == pending);
			CHECK(c.dones == 1 && !c.confirmed_total && c.rejected_total == 33);
			goto done;
		}
	}
	if (which == PAIR_CANCEL)
		CHECK(!rd_disarm_for_shutdown(&c, out) && k.cancels == 1 && c.canceled_total == 2);
	else
		CHECK(!rd_step_armed(&c, true, false, out));
	CHECK(!c.armed && c.dones == 1U + paired && !c.npicks && !c.spare.nr_pages);
	CHECK(c.confirmed_total == charge && c.charge_confirmed_total == charge);
	CHECK(c.rejected_total == rejected && upm_selected_count(c.v) == pending);
	CHECK(c.drain_count == pending && c.drain_pending == !!pending);
	for (unsigned i = prefix; i < offered; i++)
		CHECK(!upm_page_info(c.v, k.run[1].slot[i], &page) && !page.selected && !page.eligible);
	if (pending) {
		CHECK(c.drain_picks[pending - 1].cookie == (switched ? 0 : 101));
		CHECK(c.drain_charge_confirmed == charge && !rd_step_drain(&c, out));
	}
	CHECK(!rd_run_loop(&c, out) && k.refreshes == 4 && k.drains == !!pending);
	CHECK(!!strstr(buf, " swap_file_spare=1\n") == want_spare);
	CHECK(!k.drain_proto_bug && c.confirmed_total == charge + pending);
	CHECK(c.drain_confirmed_total == pending && !upm_selected_count(c.v));
	if (reserve) {
		snprintf(expected, sizeof(expected), "SPARE primary=8304 spare=%u used=%u\nDONE ",
			 reserve, (unsigned)file_used);
		const char *line = strstr(buf, expected);

		CHECK(line && !strstr(line + 1, "SPARE primary="));
		if (!file_used) {
			CHECK(!upm_page_info(c.v, reserve, &page) && !page.selected && !page.eligible);
		} else {
			CHECK(!upm_page_info(c.v, 8304, &page) && !page.selected);
			CHECK(up_ring_slot_since(r, k.seq, 8304) != 0);
			CHECK((up_ring_slot_since(r, k.seq, reserve) != 0) == (which == PAIR_FILE_HOT));
			snprintf(expected, sizeof(expected), ",%u isolated=", reserve);
			CHECK(line && strstr(line, expected));
			CHECK(line && strstr(line, which == PAIR_FILE_HOT ?
				"recent=0x80000000 confirmed=31 rejected=1 reason=charge run_index=1" :
				"recent=0x00000000 confirmed=32 rejected=0 reason=charge run_index=1"));
		}
	} else {
		CHECK(!strstr(buf, "SPARE primary=8"));
	}
	if (paired) {
		snprintf(expected, sizeof(expected), " run_index=1 run_count=2 withdrawn=%u\n",
			 offered - prefix);
		const char *tail = strstr(buf, expected);
		const char *drain = strstr(buf, "DRAIN status=");

		CHECK(tail && (which == PAIR_CANCEL ? !drain : drain && drain > tail));
		if (!prefix)
			CHECK(strstr(buf, "DONE status=ok code=0 epoch=4 count=0 slots=- "));
		if (drain) {
			snprintf(expected, sizeof(expected), " charge_confirmed=%u drain_confirmed=%u ",
				 charge, pending);
			CHECK(strstr(drain, expected));
		}
	}
done:
	CHECK(!c.file_spare.nr_pages);
	CHECK(!c.confirm_errors && !upm_selfcheck(c.v));
	CHECK(upm_selected_count(c.v) == c.unsettled_picks);
	fclose(out);
	rd_free(&c);
	up_ring_close(r);
	sim_free(&k);
	free(buf);
}

int main(void)
{
	test_swap_file_cli();
	for (enum pair_case which = PAIR_FULL; which <= PAIR_MUTATED; which++)
		test_swap_file(which, false);
	for (enum pair_case which = PAIR_FULL; which <= PAIR_BAD_FILE_SLOT; which++)
		test_swap_file(which, true);
	test_swap_spare_cli();
	test_swap_spare_generation();
	for (enum swap_case which = SW_UNUSED; which <= SW_WRONG_SEQ; which++)
		test_swap_spare(which);
	for (enum spare_case which = SP_UNUSED; which <= SP_WRONG; which++)
		test_spare(which);
	test_replace();
	test_cool_cli();
	test_cool_window(COOL_OK);
	test_cool_window(COOL_SHORT);
	test_cool_window(COOL_FAULT);
	test_cool_window(COOL_HOT);
	test_cool_window(COOL_RACE);
	test_cool_window(COOL_EQUAL);
	test_replace_rounds(false);
	test_replace_rounds(true);
	test_trim_timeout();
	test_replace_run(1, 0, 64, 0, false);
	test_replace_run(2, 0, 128, 0, false);
	test_replace_run(3, 1, 159, -ENODATA, false);
	test_replace_run(3, 1, 75, 0, false);
	test_replace_run(4, 0, 256, 0, false);
	test_replace_run(4, 1, 224, 0, false);
	test_replace_run(4, 1, 224, -ESTALE, false);
	test_replace_run(4, 3, 160, 0, false);
	test_replace_run(4, 4, 128, 0, false);
	/* A 64-page suffix gets pools of 32, 33, 63 and 64 pages. */
	test_replace_run(3, 1, 128, -ENODATA, true);
	test_replace_run(3, 1, 129, 0, true);
	test_replace_run(3, 1, 159, 0, true);
	test_replace_run(3, 1, 160, 0, true);
	test_replace_run(3, 1, 75, 0, true);
	test_replace_run(4, 0, 255, -ESTALE, true);
	test_replace_run(2, 1, 95, 0, true);
	test_renewal();
	test_grid_cli();
	test_grid_init();
	test_grid_sample();
	test_grid_timer();
	test_access_cli();
	test_access_scope();
	test_access_join();
	test_multi_round_cold_reclaim_and_partial_accounting();
	test_hold_timeout_cancel_and_resume();
	test_pre_done_invalidation_no_busyloop_and_error_dones();
	test_signal_while_armed_revoke_and_gap_reset();
	test_cli_and_fd_setsize_bounds();
	test_armed_revoke_cancel_ebusy_and_unsettled_exit();
	test_anon_arm_swap_and_drain_cycle();
	test_anon_drain_estale_no_candidates_and_shutdown();
	test_bg_inactive_file_only_and_cli_modes();
	test_file_runs();
	test_seeded_coverage();
	test_bg_swap_mode();
	printf("test-ringd: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
