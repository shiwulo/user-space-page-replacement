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
	uint64_t arm_time_ns;

	enum charge_mode mode;
	uint32_t refreshes, arms, cancels, cancel_ebusy, finish_after_ebusy;
	uint32_t poll_calls_while_armed;
	uint32_t delayed_idx;
	int delayed_codes[4];
	bool inject_gap_once;
	bool hot_reclaimed_bug, non_cold_nominated_bug;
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

static void sim_touch_workload(struct sim_kernel *k)
{
	uint32_t i;

	/* Workload repeatedly reads hot file half [0..31] and odd anon slots;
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
	k->armed_req = k->sq->cmd[head & (UP_RING_SQ_SIZE - 1U)];
	for (i = 0; i < k->armed_req.count; i++) {
		uint16_t sl = k->armed_req.slot[i];

		if (sl < UP_MGLRU_PAGES + 32U || sl >= UP_MGLRU_PAGES + 64U)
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
	sim_complete_charge(k, -ECANCELED, 0, 0, 0, 0);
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

static struct up_ring_client *sim_client(struct sim_kernel *k)
{
	struct up_ring_ops ops = {
		.refresh = sim_refresh,
		.resync = sim_resync,
		.check_poll = sim_poll,
		.arm = sim_arm,
		.cancel = sim_cancel,
		.priv = k,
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

int main(void)
{
	test_multi_round_cold_reclaim_and_partial_accounting();
	test_hold_timeout_cancel_and_resume();
	test_pre_done_invalidation_no_busyloop_and_error_dones();
	test_signal_while_armed_revoke_and_gap_reset();
	test_cli_and_fd_setsize_bounds();
	test_armed_revoke_cancel_ebusy_and_unsettled_exit();
	printf("test-ringd: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
