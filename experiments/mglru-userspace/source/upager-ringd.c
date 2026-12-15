// SPDX-License-Identifier: GPL-2.0
/*
 * upager-ringd: resident user-space MGLRU daemon driven by timerfd + select()
 *               over the shared-memory CQ/SQ ring (UP_RING_REFRESH/ARM/CANCEL).
 *
 *   upager-ringd --ring-fd N --interval-ms M --batch B --swappiness S \
 *                [--hold-ms H] [--max-samples K] [--max-dones K] \
 *                [--mode file|anon|bg|bg-anon] [--drain-ms D] [--file-batches 1..4]
 *
 * With --tie-seed N, --access-feed accepts a sealed owner registration
 * on fd 4. Success adds positive evidence only. In the resident file
 * experiment --offer-ms and --start-ns set the period and CLOCK_MONOTONIC
 * origin. The workload never supplies the hot half or a list of victims.
 * --renew-on-timeout 1 is for a single seeded PTE file batch. It requests
 * a new inventory right after a canceled hold, subject to stop limits.
 * --replace-ms tries an in-place update of all pending full direct file
 * batches using a read-only PTE snapshot. Optional --replace-rounds permits
 * more attempts after new DONEs. The original deadline is fixed.
 * With --trim-last 1, only the final command may shrink if cold pages
 * cannot fill the entire suffix. A shortened run is never revised again.
 * --cool-ms starts an optional PTE observation after the first replacement.
 * A later PEEK can supply cooled alternatives strictly for the missing tail.
 * --spare-last 1 can add an alternative for the final cooled primary.
 * --swap-spare 1 can add a same-generation alternate to a seeded
 * direct anonymous batch of 32. DRAIN follows the effective pageouts.
 * --swap-file N can submit up to N cold file slots alongside a direct
 * anonymous batch. Only the prefix returned by the second DONE was used.
 * --swap-file-spare 1 permits a separate same-generation file alternative
 * when the submitted file list and the consumed prefix both have 32 slots.
 * Only DONE decides whether that extra nomination was used.
 * No stdin prompt.  Attaches to an inherited ring_fd opened by the non-root
 * memcg owner after ENABLE.  Uses timerfd + select() to refresh delta state,
 * feeds anon & file observations into user-space MGLRU (window=4), pre-arms
 * 1..32 homogeneous nominations (UP_RING_ARM for file, UP_RING_ARM_SWAP for
 * anon, UP_RING_ARM_BG for inactive-file background kswapd, UP_RING_ARM_BG_SWAP
 * for inactive-anon background kswapd). Optional direct file runs pre-arm
 * up to four commands on one inventory with UP_RING_ARM_FILE_RUN. Holds up to
 * hold_ms (muting empty-CQ invalidation wakeups to prevent busy-loops),
 * actively cancels expired holds via UP_RING_CANCEL (-ECANCELED), optionally
 * performs one-shot post-ARM_SWAP / post-ARM_BG_SWAP clean-swapcache
 * UP_RING_DRAIN after --drain-ms without resampling, and settles upm_confirm /
 * upm_reject strictly from actual reclaimed masks.  Never logs or prints any
 * VA, PA, PFN or swap entry; preserves default file-only output compatibility.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include <linux/upager_batch.h>

#include "upager_mglru.h"
#include "upager_ring.h"
#include "access-feed.h"

#define RD_SCOPE_FD 4
#define RD_WINDOW		4U
#define RD_SLOTS		(2U * UP_MGLRU_PAGES)
#define RD_WARMUP_EPOCHS	2U
#define RD_DEFAULT_HOLD_MS	500U
#define RD_MUTE_SLICE_MS	5U
#define RD_MAX_CANCEL_RETRIES	50U
#define RD_MAX_PICKS		(UP_RING_FILE_RUN_MAX * UP_MGLRU_BATCH)
#define RD_SLOT_TEXT		(8U * RD_MAX_PICKS + 1U)

enum rd_mode {
	RD_MODE_FILE = 0,
	RD_MODE_ANON = 1,
	RD_MODE_BG = 2,
	RD_MODE_BG_ANON = 3,
};

struct rd_cfg {
	int ring_fd;
	uint32_t interval_ms;
	uint32_t hold_ms;
	uint32_t batch;
	uint32_t file_batches;
	uint32_t swappiness;
	uint32_t max_samples;
	uint32_t max_dones;
	uint32_t max_cancel_retries;
	enum rd_mode mode;
	bool drain_enabled;
	uint32_t drain_ms;
	bool random_ties;
	bool renew_on_timeout;
	uint32_t replace_ms;
	uint32_t replace_rounds;
	uint32_t cool_ms;
	bool trim_last;
	bool spare_last;
	bool swap_spare;
	uint32_t swap_file;
	bool swap_file_spare;
	uint32_t tie_seed;
	uint32_t offer_ms;
	uint64_t start_ns;
	const char *feed_mode;
	uint64_t scope[3]; /* parent pid, anonymous start, file start */
};

struct rd_ctx {
	struct rd_cfg cfg;
	struct ap_feed *feed;
	struct up_ring_client *ring;
	bool owns_ring;
	int timer_fd;
	int sig_fd;		/* read end of signal self-pipe, or -1 */
	struct upm_vec *v;
	struct up_mglru_epoch *ep;
	uint64_t last_seq;
	uint32_t last_nid;
	bool have_epoch;
	uint32_t epochs_since_reset;
	uint64_t missed_ticks, draws;
	uint64_t grid_index;
	bool sampling_gap;
	bool scope_checked;
	uint64_t scope_generation;
	uint8_t last_refs[RD_SLOTS];

	/* Outstanding ARMED batch state */
	bool armed;
	bool ring_poll_muted;
	bool revoke_pending;
	bool priority_pending;
	bool unsettled_reported;
	uint64_t arm_deadline_ns;
	uint64_t replace_at_ns;
	uint64_t next_replace_ns;
	uint32_t replace_attempts;
	uint32_t cool_index;
	uint64_t cool_start_ns;
	uint64_t cool_eligible[RD_SLOTS / 64];
	uint64_t armed_seq;
	uint32_t npicks;
	/* FIFO of still-selected cookies. A file run shares one deadline. */
	struct upm_pick picks[RD_MAX_PICKS];
	struct upm_pick spare;	/* Separate from the FIFO until a confirmed switch. */
	struct upm_pick file_spare; /* Optional second command of ARM_SWAP_FILE. */
	uint64_t swap_spare_seed, file_spare_seed;
	uint32_t run_count, run_index, run_size[UP_RING_FILE_RUN_MAX];
	uint32_t cancel_busy_retries;
	uint32_t unsettled_picks;

	/* Pending one-shot UP_RING_DRAIN state after ARM_SWAP DONE.code == 0 */
	bool drain_pending;
	uint64_t drain_seq;
	uint32_t drain_charge_confirmed;
	uint32_t drain_count;
	struct upm_pick drain_picks[UP_MGLRU_BATCH];

	/* Accounting */
	uint64_t samples, armed_total, dones, canceled_total;
	uint64_t runs;
	uint64_t trimmed_total;
	uint64_t confirmed_total, rejected_total;
	uint64_t charge_confirmed_total, drain_runs_total;
	uint64_t drain_confirmed_total, drain_unreclaimed_total;
	uint64_t resets, invalidated_total, add_errors, confirm_errors;
	uint64_t muted_wakeups;
};

static bool rd_fd_selectable(int fd)
{
	return fd >= 0 && fd < FD_SETSIZE;
}

static bool rd_monitored_fds_valid(const struct rd_ctx *c)
{
	int rfd;

	if (!c || !c->ring || !rd_fd_selectable(c->timer_fd))
		return false;
	rfd = up_ring_fd(c->ring);
	if ((rfd >= 0 && !rd_fd_selectable(rfd)) ||
	    (c->sig_fd >= 0 && !rd_fd_selectable(c->sig_fd)))
		return false;
	return true;
}

static uint32_t rd_max_cancel_retries(const struct rd_ctx *c)
{
	return c->cfg.max_cancel_retries ? c->cfg.max_cancel_retries : RD_MAX_CANCEL_RETRIES;
}

static bool rd_mode_is_anon(enum rd_mode m)
{
	return m == RD_MODE_ANON || m == RD_MODE_BG_ANON;
}

static bool rd_mode_is_bg(enum rd_mode m)
{
	return m == RD_MODE_BG || m == RD_MODE_BG_ANON;
}

static bool rd_file_run(const struct rd_ctx *c)
{
	return c->cfg.file_batches > 1U;
}

static bool rd_swap_file_pair(const struct rd_ctx *c)
{
	return c->cfg.swap_file && c->run_count == 2;
}

static const char *rd_mode_name(enum rd_mode m)
{
	if (m == RD_MODE_ANON)
		return "anon";
	if (m == RD_MODE_BG)
		return "bg";
	if (m == RD_MODE_BG_ANON)
		return "bg-anon";
	return "file";
}

static uint32_t rd_target_type(const struct rd_ctx *c)
{
	return rd_mode_is_anon(c->cfg.mode) ? UPM_ANON : UPM_FILE;
}

static uint32_t rd_policy_swappiness(const struct rd_ctx *c)
{
	if (rd_mode_is_anon(c->cfg.mode))
		return UPM_SWAPPINESS_ANON_ONLY;
	return UPM_MIN_SWAPPINESS;
}

static const char *rd_active_done_reason(const struct rd_ctx *c)
{
	return rd_mode_is_bg(c->cfg.mode) ? "kswapd" : "charge";
}

static uint32_t popcount_u32(uint32_t x)
{
	uint32_t n = 0;

	while (x) {
		x &= x - 1U;
		n++;
	}
	return n;
}

static uint64_t mono_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int set_timer_ms(int tfd, uint64_t first_ns, uint32_t period_ms)
{
	struct itimerspec its;

	memset(&its, 0, sizeof(its));
	if (first_ns == 0)
		first_ns = 1000ULL;	/* 1 us immediate trigger */
	its.it_value.tv_sec = (time_t)(first_ns / 1000000000ULL);
	its.it_value.tv_nsec = (long)(first_ns % 1000000000ULL);
	if (period_ms) {
		its.it_interval.tv_sec = (time_t)(period_ms / 1000U);
		its.it_interval.tv_nsec = (long)((period_ms % 1000U) * 1000000UL);
	}
	return timerfd_settime(tfd, 0, &its, NULL);
}

/* One absolute timer grid for the lifetime of a paced file daemon.
 * Keep taking PTE observations between offers. The feeder only spans
 * the two intervals that immediately precede an offer. A completed or
 * expired ARM returns to the next future tick without replaying old ones.
 */
#define RD_TICK_NS UINT64_C(250000000)
#define RD_FIRST_FEED 12U
#define RD_OFFER_TICK (RD_FIRST_FEED + 2U)

static bool rd_grid_valid(const struct rd_cfg *cfg)
{
	if ((cfg->swap_spare || cfg->swap_file) &&
	    (cfg->mode != RD_MODE_ANON || cfg->batch != UP_MGLRU_BATCH ||
	    !cfg->random_ties || cfg->feed_mode || cfg->file_batches > 1))
		return false;
	if (cfg->swap_file && (cfg->swap_file > UP_MGLRU_BATCH ||
	    cfg->swappiness != UPM_SWAPPINESS_ANON_ONLY || !cfg->drain_enabled ||
	    !cfg->drain_ms || cfg->drain_ms > 9000))
		return false;
	if (cfg->swap_file_spare && cfg->swap_file != UP_MGLRU_BATCH)
		return false;
	if (cfg->spare_last && !cfg->cool_ms)
		return false;
	if (cfg->cool_ms && (!cfg->trim_last || cfg->replace_rounds != 2 ||
	    cfg->cool_ms < cfg->interval_ms || cfg->cool_ms > cfg->replace_ms))
		return false;
	if (cfg->trim_last && (!cfg->replace_ms || cfg->file_batches < 2))
		return false;
	if (cfg->replace_rounds && (!cfg->replace_ms || cfg->replace_rounds < 2 ||
	    cfg->replace_rounds > cfg->file_batches || cfg->replace_rounds > UP_RING_FILE_RUN_MAX))
		return false;
	if (cfg->renew_on_timeout || cfg->replace_ms) {
		uint32_t hold = cfg->hold_ms ? cfg->hold_ms : RD_DEFAULT_HOLD_MS;

		if (cfg->replace_ms && (cfg->renew_on_timeout || cfg->batch != UP_MGLRU_BATCH ||
		    cfg->replace_ms < cfg->interval_ms || cfg->replace_ms >= hold))
			return false;
		/* One submission. No hardware window or DRAIN here. */
		return !cfg->offer_ms && !cfg->start_ns && cfg->random_ties &&
		       cfg->mode == RD_MODE_FILE &&
		       cfg->file_batches <= (cfg->replace_ms ? UP_RING_FILE_RUN_MAX : 1U) &&
		       !cfg->feed_mode && !cfg->drain_enabled && cfg->interval_ms &&
		       hold >= 5 && hold <= 9000 && hold >= cfg->interval_ms;
	}
	if (!cfg->offer_ms)
		return !cfg->start_ns;
	return cfg->start_ns && cfg->start_ns <= INT64_MAX - RD_TICK_NS &&
	       cfg->offer_ms >= 8000 && cfg->offer_ms <= 60000 && !(cfg->offer_ms % 1000) &&
	       cfg->interval_ms == 250 && cfg->mode == RD_MODE_FILE && !cfg->drain_enabled &&
	       cfg->file_batches <= 1 && cfg->random_ties && cfg->feed_mode &&
	       (ap_host_tagged(cfg->feed_mode) || !strcmp(cfg->feed_mode, "disabled"));
}

static int rd_grid_timer(struct rd_ctx *c, bool initial)
{
	uint64_t first = c->cfg.start_ns + RD_TICK_NS / 2;
	uint64_t now = mono_ns();
	struct itimerspec its = { .it_interval.tv_nsec = RD_TICK_NS };

	if (first <= now) {
		if (initial)
			return -1;
		first += ((now - first) / RD_TICK_NS + 1) * RD_TICK_NS;
	}
	its.it_value.tv_sec = first / UINT64_C(1000000000);
	its.it_value.tv_nsec = first % UINT64_C(1000000000);
	return timerfd_settime(c->timer_fd, TFD_TIMER_ABSTIME, &its, NULL);
}

static int rd_grid_sample(struct rd_ctx *c, uint64_t now)
{
	uint64_t first = c->cfg.start_ns + RD_TICK_NS / 2;
	uint64_t index;

	if (now < first)
		return -1;
	index = (now - first) / RD_TICK_NS;
	if (c->samples && index <= c->grid_index)
		return -1;
	c->grid_index = index;
	return index % (c->cfg.offer_ms / 250U);
}

static void rd_grid_feed(struct rd_ctx *c, int tick)
{
	struct rd_cfg *cfg = &c->cfg;

	if (!ap_host_tagged(cfg->feed_mode))
		return;
	if (tick == RD_FIRST_FEED) {
		ap_feed_close(c->feed);
		if (ap_feed_open(c->feed, cfg->feed_mode, (pid_t)cfg->scope[0],
				 cfg->scope[1], cfg->scope[2]))
			return;
	}
	if ((tick == RD_FIRST_FEED || tick == RD_FIRST_FEED + 1) && c->feed->host)
		(void)ap_feed_start(c->feed);
}

/* At an offer, report the eligible oldest generation before the selector
 * mutates it. Four words cover the registered file slots in this mode.
 */
static void rd_grid_pool(struct rd_ctx *c)
{
	uint64_t mask[4] = { 0 };
	uint64_t seq = upm_min_seq(c->v, UPM_FILE);
	unsigned int tier = upm_get_tier_idx(c->v, UPM_FILE);

	for (unsigned int i = 0; i < AP_FEED_HALF; i++) {
		struct upm_page_info p;

		if (upm_page_info(c->v, UP_MGLRU_PAGES + i, &p) == UPM_OK &&
		    p.seq == seq && p.eligible && p.tier <= tier &&
		    p.refs + p.workingset != UPM_REFS_MAX + 1)
			mask[i / 64] |= UINT64_C(1) << (i % 64);
	}
	fprintf(stderr, "PACE_POOL epoch=%" PRIu64 " generation=%" PRIu64
		" tier=%u mask=%016" PRIx64 "%016" PRIx64 "%016" PRIx64 "%016" PRIx64 "\n",
		c->last_seq, seq, tier, mask[3], mask[2], mask[1], mask[0]);
}

static void drain_fd(int fd)
{
	uint8_t buf[64];

	while (read(fd, buf, sizeof(buf)) > 0)
		;
}

static struct upm_vec *rd_new_vec(void)
{
	struct upm_cfg c = {
		.window = RD_WINDOW,
		.capacity = RD_SLOTS,
		.shadow_capacity = RD_SLOTS,
	};

	return upm_create(&c, NULL);
}

/* The inherited descriptor is consumed before signal pipes or timerfds can
 * reuse fd 4. Check seals before size so the registration cannot race pread.
 */
static int rd_read_scope(int fd, struct rd_cfg *cfg)
{
	const int mask = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
	int seals = fcntl(fd, F_GET_SEALS);
	uint64_t scope[3];
	struct stat st;
	int rc = -EINVAL;

	if (seals >= 0 && (seals & mask) == mask && !fstat(fd, &st) &&
	    S_ISREG(st.st_mode) && st.st_size == (off_t)sizeof(scope) &&
	    pread(fd, scope, sizeof(scope), 0) == (ssize_t)sizeof(scope) &&
	    scope[0] && scope[0] == (uint64_t)getppid() &&
	    scope[1] && scope[2] && !((scope[1] | scope[2]) % AP_PAGE_BYTES) &&
	    scope[1] <= (UINT64_C(1) << 56) - AP_FEED_SPAN &&
	    scope[2] <= (UINT64_C(1) << 56) - AP_FEED_SPAN &&
	    (scope[1] + AP_FEED_SPAN <= scope[2] || scope[2] + AP_FEED_SPAN <= scope[1])) {
		memcpy(cfg->scope, scope, sizeof(scope));
		rc = 0;
	}
	close(fd);
	return rc;
}

static void rd_close_feed(struct rd_ctx *c)
{
	if (c->feed) {
		ap_feed_close(c->feed);
		free(c->feed);
		c->feed = NULL;
	}
}

static int rd_init(struct rd_ctx *c, const struct rd_cfg *cfg,
		   struct up_ring_client *custom_ring, int sig_read_fd, int *err_out)
{
	int err = 0;

	memset(c, 0, sizeof(*c));
	if (!cfg || !rd_grid_valid(cfg) || (cfg->feed_mode && !cfg->random_ties) ||
	    cfg->file_batches > UP_RING_FILE_RUN_MAX ||
	    (ap_host_tagged(cfg->feed_mode) && cfg->mode != RD_MODE_FILE) ||
	    (cfg->file_batches > 1U && cfg->mode != RD_MODE_FILE) ||
	    !cfg->batch || cfg->batch > UP_MGLRU_BATCH ||
	    (sig_read_fd >= 0 && !rd_fd_selectable(sig_read_fd))) {
		if (err_out)
			*err_out = -EINVAL;
		return -1;
	}
	c->cfg = *cfg;
	if (!c->cfg.file_batches)
		c->cfg.file_batches = 1;
	if (!c->cfg.hold_ms)
		c->cfg.hold_ms = RD_DEFAULT_HOLD_MS;
	c->timer_fd = -1;
	c->sig_fd = sig_read_fd;

	if (custom_ring) {
		int rfd = up_ring_fd(custom_ring);

		if (rfd >= 0 && !rd_fd_selectable(rfd)) {
			if (err_out)
				*err_out = -EINVAL;
			return -1;
		}
		c->ring = custom_ring;
		c->owns_ring = false;
	} else {
		if (!rd_fd_selectable(cfg->ring_fd)) {
			if (err_out)
				*err_out = -EINVAL;
			return -1;
		}
		c->ring = up_ring_attach(cfg->ring_fd, &err);
		if (!c->ring) {
			if (err_out)
				*err_out = err;
			return -1;
		}
		c->owns_ring = true;
		if (!rd_fd_selectable(up_ring_fd(c->ring))) {
			err = -EINVAL;
			goto fail;
		}
	}

	c->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	if (c->timer_fd < 0) {
		err = -errno;
		goto fail;
	}
	if (!rd_fd_selectable(c->timer_fd)) {
		err = -EINVAL;
		goto fail;
	}
	c->v = rd_new_vec();
	c->ep = calloc(1, sizeof(*c->ep));
	if (!c->v || !c->ep) {
		err = -ENOMEM;
		goto fail;
	}
	if (cfg->feed_mode) {
		c->feed = calloc(1, sizeof(*c->feed));
		if (!c->feed) {
			err = -ENOMEM;
			goto fail;
		}
		c->feed->fd = -1;
		c->feed->reason = "missing_window";
		if (cfg->scope[0] != (uint64_t)getppid() ||
		    (!(cfg->offer_ms && ap_host_tagged(cfg->feed_mode)) &&
		     ap_feed_open(c->feed, cfg->feed_mode, (pid_t)cfg->scope[0],
				  cfg->scope[1], cfg->scope[2])) ||
		    cfg->scope[0] != (uint64_t)getppid()) {
			err = -EINVAL;
			goto fail;
		}
	}
	if (err_out)
		*err_out = 0;
	return 0;

fail:
	rd_close_feed(c);
	if (c->timer_fd >= 0)
		close(c->timer_fd);
	upm_destroy(c->v);
	free(c->ep);
	if (c->owns_ring)
		up_ring_close(c->ring);
	memset(c, 0, sizeof(*c));
	if (err_out)
		*err_out = err;
	return -1;
}

static void rd_free(struct rd_ctx *c)
{
	rd_close_feed(c);
	if (c->timer_fd >= 0)
		close(c->timer_fd);
	upm_destroy(c->v);
	free(c->ep);
	if (c->owns_ring)
		up_ring_close(c->ring);
}

static int rd_reset_mglru(struct rd_ctx *c)
{
	struct upm_vec *n = rd_new_vec();

	if (!n)
		return -1;
	upm_destroy(c->v);
	c->v = n;
	memset(c->last_refs, 0, sizeof(c->last_refs));
	c->npicks = 0;
	c->spare = (struct upm_pick){ 0 };
	c->file_spare = (struct upm_pick){ 0 };
	c->drain_count = 0;
	c->drain_pending = false;
	c->epochs_since_reset = 0;
	c->resets++;
	return 0;
}

static void fmt_slots(char *buf, size_t n, const struct upm_pick *p, uint32_t cnt)
{
	size_t off = 0;
	uint32_t i;

	buf[0] = '-';
	buf[1] = 0;
	for (i = 0; i < cnt && off + 8U < n; i++)
		off += (size_t)snprintf(buf + off, n - off, "%s%" PRIu64,
					i ? "," : "", p[i].cookie);
}

static uint32_t reject_picks(struct rd_ctx *c, uint32_t count)
{
	uint32_t i, rej = 0;

	for (i = 0; i < count; i++) {
		if (upm_reject(c->v, c->picks[i].cookie, UPM_REJ_KEEP) == UPM_OK)
			rej++;
	}
	c->rejected_total += rej;
	return rej;
}

static void rd_end_record(const struct rd_ctx *c, uint32_t index, FILE *out)
{
	if (rd_file_run(c) || rd_swap_file_pair(c))
		fprintf(out, " run_index=%u run_count=%u", index, c->run_count);
	fputc('\n', out);
}

static const char *done_status_name(int code)
{
	if (code == 0)
		return "ok";
	if (code == -ECANCELED)
		return "canceled";
	if (code == -ESTALE)
		return "stale";
	if (code == -EAGAIN)
		return "again";
	if (code == -ETIMEDOUT)
		return "timedout";
	return "error";
}

static void rd_fail_unsettled(struct rd_ctx *c, int err_code, const char *reason, FILE *out);

static void rd_withdraw_pick(struct rd_ctx *c, struct upm_pick *pick)
{
	if (!pick->nr_pages)
		return;
	if (upm_withdraw(c->v, pick->cookie) != UPM_OK)
		c->confirm_errors++;
	*pick = (struct upm_pick){ 0 };
}

static void rd_withdraw_spares(struct rd_ctx *c)
{
	rd_withdraw_pick(c, &c->spare);
	rd_withdraw_pick(c, &c->file_spare);
}

static int rd_settle_spare(struct rd_ctx *c, const struct up_mglru_result *res,
			   int done_code, FILE *out)
{
	bool pair = rd_swap_file_pair(c);
	bool file_tail = pair && c->run_index == 1;
	bool target = pair || c->run_index + 1 == c->run_count;
	bool used = res->spare_slot != 0;
	struct upm_pick *spare = file_tail ? &c->file_spare : &c->spare;
	struct upm_pick *primary = &c->picks[UP_MGLRU_BATCH - 1];
	uint32_t tag = c->cfg.swap_spare && !file_tail ? UP_RING_ANON_SPARE : 0U;
	uint64_t cookie;

	/* Slot zero is a valid anonymous pick. Only DONE carries the tag. */
	if (used && (done_code || !target || !spare->nr_pages || res->count != UP_MGLRU_BATCH ||
	    res->spare_slot != (spare->cookie | tag)))
		return -EPROTO;
	if (!target || !spare->nr_pages)
		return 0;
	if (c->npicks != UP_MGLRU_BATCH + (pair && !file_tail ? c->run_size[1] : 0) ||
	    c->run_size[c->run_index] != UP_MGLRU_BATCH)
		return -EPROTO;
	cookie = primary->cookie;
	if (used) {
		/* Bit 31 belongs entirely to the spare. The switch itself is
		 * the evidence that the primary failed its final young check.
		 */
		if (upm_reject(c->v, cookie, UPM_REJ_ACTIVATED) != UPM_OK)
			return -EPROTO;
		c->rejected_total++;
		*primary = *spare;
	} else if (upm_withdraw(c->v, spare->cookie) != UPM_OK) {
		return -EPROTO;
	}
	fprintf(out, "SPARE primary=%" PRIu64 " spare=%" PRIu64 " used=%u\n",
		cookie, spare->cookie, (unsigned)used);
	*spare = (struct upm_pick){ 0 };
	return 0;
}

static int settle_done(struct rd_ctx *c, const struct up_mglru_result *res,
		       int done_code, const char *reason, FILE *out)
{
	bool file_tail = rd_swap_file_pair(c) && c->run_index == 1;
	uint32_t submitted = c->run_size[c->run_index];
	uint32_t total_picks = file_tail && !done_code ? res->count : submitted;
	uint32_t valid_mask = submitted == 32U ? 0xffffffffU :
			      (submitted ? ((1U << submitted) - 1U) : 0U);
	uint32_t i, confirmed = 0, rejected = 0;
	uint32_t iso = done_code == 0 ? res->isolated : 0;
	uint32_t po = done_code == 0 ? res->pageout : 0;
	uint32_t rec = done_code == 0 ? res->reclaimed : 0;
	uint32_t recent = done_code == 0 ? res->recent : 0;
	uint32_t po_unrec_mask = done_code == 0 ? ((po & ~rec) & valid_mask) : 0U;
	uint32_t pageout_unreclaimed = popcount_u32(po_unrec_mask);
	bool hold_drain = (!file_tail && done_code == 0 && rd_mode_is_anon(c->cfg.mode) &&
			   c->cfg.drain_enabled);
	char slots[512];

	if (total_picks > submitted) {
		rd_fail_unsettled(c, -EPROTO, "file_count", out);
		return -1;
	}
	if (rd_settle_spare(c, res, done_code, out)) {
		rd_fail_unsettled(c, -EPROTO, "spare", out);
		return -1;
	}
	fmt_slots(slots, sizeof(slots), c->picks, total_picks);
	if (!file_tail) {
		c->drain_count = 0;
		c->drain_pending = false;
		c->drain_seq = hold_drain ? c->armed_seq : 0;
		c->drain_charge_confirmed = 0;
	}
	/* A successful file DONE only consumes the prefix actually tried.
	 * The unused suffix conveys no heat or reclaim outcome. */
	for (i = total_picks; i < submitted; i++)
		if (upm_withdraw(c->v, c->picks[i].cookie) != UPM_OK)
			c->confirm_errors++;

	if (done_code == 0) {
		for (i = 0; i < total_picks; i++) {
			uint64_t ck = c->picks[i].cookie;
			uint32_t bit = 1U << i;

			if (rec & bit) {
				if (upm_confirm(c->v, ck) == UPM_OK)
					confirmed++;
				else
					c->confirm_errors++;
			} else if (hold_drain && (po & bit)) {
				c->drain_picks[c->drain_count++] = c->picks[i];
			} else {
				enum upm_reject_reason why =
					(recent & bit) ? UPM_REJ_ACTIVATED :
					!(iso & bit) ? UPM_REJ_BUSY : UPM_REJ_KEEP;

				if (upm_reject(c->v, ck, why) == UPM_OK)
					rejected++;
			}
		}
		c->confirmed_total += confirmed;
		c->charge_confirmed_total += confirmed;
		c->rejected_total += rejected;
		if (!hold_drain)
			c->drain_unreclaimed_total += pageout_unreclaimed;
	} else if (done_code == -ECANCELED && c->cfg.renew_on_timeout) {
		/* A withdrawn nomination was never isolated. Do not promote a
		 * page merely because a deadline expired before any pressure.
		 */
		for (i = 0; i < total_picks; i++) {
			if (upm_withdraw(c->v, c->picks[i].cookie) == UPM_OK)
				rejected++;
			else
				c->confirm_errors++;
		}
		c->rejected_total += rejected;
		c->canceled_total++;
	} else {
		rejected = reject_picks(c, total_picks);
		if (done_code == -ECANCELED)
			c->canceled_total++;
	}

	if (rd_mode_is_anon(c->cfg.mode) && !file_tail) {
		fprintf(out, "DONE status=%s code=%d epoch=%" PRIu64 " count=%u slots=%s "
			"isolated=0x%08x pageout=0x%08x reclaimed=0x%08x recent=0x%08x "
			"confirmed=%u rejected=%u reason=%s pending=%u pageout_unreclaimed=%u",
			done_status_name(done_code), done_code, c->armed_seq,
			total_picks, slots, iso, po, rec, recent,
			confirmed, rejected, reason, c->drain_count, pageout_unreclaimed);
		rd_end_record(c, c->run_index, out);
	} else {
		fprintf(out, "DONE status=%s code=%d epoch=%" PRIu64 " count=%u slots=%s "
			"isolated=0x%08x pageout=0x%08x reclaimed=0x%08x recent=0x%08x "
			"confirmed=%u rejected=%u reason=%s",
			done_status_name(done_code), done_code, c->armed_seq,
			total_picks, slots, iso, po, rec, recent,
			confirmed, rejected, reason);
		if (file_tail)
			fprintf(out, " run_index=1 run_count=2 withdrawn=%u\n", submitted - total_picks);
		else
			rd_end_record(c, c->run_index, out);
	}
	fflush(out);

	if (c->drain_seq)
		c->drain_charge_confirmed += confirmed;
	c->npicks -= submitted;
	c->run_index++;
	c->dones++;
	c->cancel_busy_retries = 0;
	if (c->run_index < c->run_count) {
		memmove(c->picks, c->picks + submitted, c->npicks * sizeof(*c->picks));
		/* Only a real completion can authorize the next cursor. If
		 * several are ready, consume all before sampling the remainder.
		 */
		if (c->next_replace_ns && !done_code) {
			c->replace_at_ns = c->next_replace_ns;
			c->next_replace_ns = 0;
		}
		return 0;
	}
	c->armed = false;
	c->ring_poll_muted = false;

	/* Only the anonymous DONE opens this receipt. A file error does not
	 * erase it. Do not schedule DRAIN until both commands have settled. */
	if (c->drain_seq) {
		if (c->drain_count == 0) {
			fprintf(out, "DRAIN status=none code=0 epoch=%" PRIu64 " count=0 slots=- "
				"isolated=0x00000000 pageout=0x00000000 reclaimed=0x00000000 "
				"recent=0x00000000 charge_confirmed=%u drain_confirmed=0 "
				"unreclaimed=0 rejected=0 reason=no_candidates\n",
				c->armed_seq, c->drain_charge_confirmed);
			fflush(out);
		} else {
			c->drain_pending = true;
		}
	}
	return 0;
}

/* Execute one-shot UP_RING_DRAIN on c->drain_picks[0..drain_count-1] and settle
 * strictly in DRAIN submission slot order (never original ARM_SWAP bit order).
 * Returns 0 to continue, 1 on revoked ring, -1 on fatal protocol error. */
static int rd_execute_drain(struct rd_ctx *c, FILE *out)
{
	struct up_mglru_apply req;
	struct up_mglru_result res;
	uint32_t j, d_cnt = c->drain_count, confirmed = 0, rejected = 0, unrec;
	uint32_t iso = 0, po = 0, rec = 0, recent = 0;
	const char *st_name = "ok";
	int done_code = 0, rc;
	char slots[512];

	fmt_slots(slots, sizeof(slots), c->drain_picks, d_cnt);
	memset(&req, 0, sizeof(req));
	req.seq = c->drain_seq;
	req.count = d_cnt;
	for (j = 0; j < d_cnt; j++)
		req.slot[j] = (uint16_t)c->drain_picks[j].cookie;

	memset(&res, 0, sizeof(res));
	rc = up_ring_drain(c->ring, &req, &res, &done_code);
	c->drain_runs_total++;

	if (rc == 0 && done_code == 0) {
		iso = res.isolated;
		po = res.pageout;
		rec = res.reclaimed;
		recent = res.recent;
		for (j = 0; j < d_cnt; j++) {
			uint64_t ck = c->drain_picks[j].cookie;
			uint32_t bit = 1U << j;

			if (rec & bit) {
				if (upm_confirm(c->v, ck) == UPM_OK)
					confirmed++;
				else
					c->confirm_errors++;
			} else {
				enum upm_reject_reason why =
					(recent & bit) ? UPM_REJ_ACTIVATED :
					!(iso & bit) ? UPM_REJ_BUSY : UPM_REJ_KEEP;

				if (upm_reject(c->v, ck, why) == UPM_OK)
					rejected++;
			}
		}
		st_name = "ok";
	} else {
		for (j = 0; j < d_cnt; j++) {
			if (upm_reject(c->v, c->drain_picks[j].cookie, UPM_REJ_KEEP) == UPM_OK)
				rejected++;
		}
		if (rc < 0) {
			done_code = rc;
			st_name = (rc == -ESTALE) ? "stale" : "ioctl_error";
		} else {
			st_name = done_status_name(done_code);
		}
	}

	unrec = d_cnt - confirmed;
	c->confirmed_total += confirmed;
	c->drain_confirmed_total += confirmed;
	c->rejected_total += rejected;
	c->drain_unreclaimed_total += unrec;
	c->drain_count = 0;
	c->drain_pending = false;

	fprintf(out, "DRAIN status=%s code=%d epoch=%" PRIu64 " count=%u slots=%s "
		"isolated=0x%08x pageout=0x%08x reclaimed=0x%08x recent=0x%08x "
		"charge_confirmed=%u drain_confirmed=%u unreclaimed=%u rejected=%u "
		"reason=drain\n",
		st_name, done_code, c->drain_seq, d_cnt, slots,
		iso, po, rec, recent,
		c->drain_charge_confirmed, confirmed, unrec, rejected);
	fflush(out);

	if (up_ring_is_revoked(c->ring))
		return 1;
	if (rc < 0 && rc != -ENOSPC)
		return -1;
	return 0;
}

static void rd_cancel_pending_drain(struct rd_ctx *c, FILE *out)
{
	uint32_t j, d_cnt = c->drain_count, rejected = 0;
	char slots[512];

	if (!c->drain_pending)
		return;
	fmt_slots(slots, sizeof(slots), c->drain_picks, d_cnt);
	for (j = 0; j < d_cnt; j++) {
		if (upm_reject(c->v, c->drain_picks[j].cookie, UPM_REJ_KEEP) == UPM_OK)
			rejected++;
	}
	c->rejected_total += rejected;
	c->drain_unreclaimed_total += d_cnt;
	c->drain_count = 0;
	c->drain_pending = false;

	fprintf(out, "DRAIN status=canceled code=%d epoch=%" PRIu64 " count=%u slots=%s "
		"isolated=0x00000000 pageout=0x00000000 reclaimed=0x00000000 recent=0x00000000 "
		"charge_confirmed=%u drain_confirmed=0 unreclaimed=%u rejected=%u "
		"reason=shutdown_cancel\n",
		-ECANCELED, c->drain_seq, d_cnt, slots,
		c->drain_charge_confirmed, d_cnt, rejected);
	fflush(out);
}

static void rd_log_tie(struct rd_ctx *c, const struct upm_pick *pick,
		       const struct upm_select_info *si, uint64_t seed, uint32_t budget)
{
	fprintf(stderr, "ACCESS_TIE source=%s epoch=%" PRIu64
		" seed=%" PRIu64 " type=%u generation=%" PRIu64
		" scanned=%" PRIu64 " tie=%u drawn=%u nominated=%u budget=%u\n",
		c->cfg.feed_mode && !strcmp(c->cfg.feed_mode, "host-protect") ?
		"pte_host" : "pte", c->last_seq, seed, si->type, pick->seq, si->scanned,
		si->tie_size, si->tie_drawn, si->picked, budget);
	c->draws++;
}

/* A full draw may itself advance min_seq. Never borrow an alternate
 * from a younger generation. ST_SELECTED excludes all primaries. */
static int rd_select_spare(struct rd_ctx *c, const struct upm_pick *primary,
			   struct upm_pick *spare, uint64_t *spare_seed)
{
	uint32_t sw = primary->type == UPM_ANON ? UPM_SWAPPINESS_ANON_ONLY : UPM_MIN_SWAPPINESS;
	uint64_t seed = (uint64_t)c->cfg.tie_seed + c->draws;
	struct upm_select_info si;

	if (upm_min_seq(c->v, primary->type) != primary->seq)
		return 0;
	if (upm_select_seeded(c->v, sw, UPM_MAX_BATCH, spare, 1, &si, seed) < 0)
		return -1;
	if (si.picked) {
		*spare_seed = seed;
		rd_log_tie(c, spare, &si, seed, 1);
	}
	return 0;
}

static int rd_select_swap_file(struct rd_ctx *c)
{
	struct upm_pick *next = c->picks + c->npicks;
	uint64_t seed = (uint64_t)c->cfg.tie_seed + c->draws;
	struct upm_select_info si;

	/* Anonymous aging can leave the oldest file generation empty.
	 * A zero-scan pass skips the empty generations. Retry only then,
	 * without aging or spending another seed or scan budget. */
	for (unsigned pass = 0; pass < 2; pass++) {
		uint64_t oldest = upm_min_seq(c->v, UPM_FILE);

		if (upm_select_seeded(c->v, UPM_MIN_SWAPPINESS, UPM_MAX_BATCH,
				      next, c->cfg.swap_file, &si, seed) < 0)
			return -1;
		if (si.picked || si.scanned || si.need_aging || upm_min_seq(c->v, UPM_FILE) == oldest)
			break;
	}
	if (si.picked) {
		rd_log_tie(c, next, &si, seed, c->cfg.swap_file);
		c->run_size[c->run_count++] = si.picked;
		c->npicks += si.picked;
		if (c->cfg.swap_file_spare && si.picked == UP_MGLRU_BATCH)
			return rd_select_spare(c, &next[si.picked - 1], &c->file_spare,
					       &c->file_spare_seed);
	}
	return 0;
}

/* Keep the per-command MGLRU decisions in FIFO order. Never age between
 * calls: ST_SELECTED keeps the earlier nominations out of subsequent scans. */
static const char *rd_select_picks(struct rd_ctx *c, uint32_t pol_sw)
{
	const char *status = "no_candidate";

	c->npicks = c->run_count = c->run_index = 0;
	if (c->epochs_since_reset <= RD_WARMUP_EPOCHS)
		return "warmup";
	while (c->run_count < c->cfg.file_batches &&
	       (!c->cfg.max_dones || c->dones + c->run_count < c->cfg.max_dones)) {
		struct upm_select_info si;
		struct upm_pick *next = c->picks + c->npicks;
		uint64_t seed = (uint64_t)c->cfg.tie_seed + c->draws;
		int st;

		if (c->cfg.random_ties)
			st = upm_select_seeded(c->v, pol_sw, UPM_MAX_BATCH, next,
					       c->cfg.batch, &si, seed);
		else
			st = upm_select(c->v, pol_sw, UPM_MAX_BATCH, next, c->cfg.batch, &si);

		if (st < 0)
			goto error;
		if (!si.picked) {
			if (!c->npicks && st == UPM_NEED_AGING)
				status = "need_aging";
			break;
		}
		if (c->cfg.random_ties)
			rd_log_tie(c, next, &si, seed, c->cfg.batch);
		c->run_size[c->run_count++] = si.picked;
		c->npicks += si.picked;
		status = "ok";
		if (si.need_aging)
			break;
	}
	if (c->cfg.swap_spare && c->npicks == UP_MGLRU_BATCH &&
	    rd_select_spare(c, &c->picks[c->npicks - 1], &c->spare, &c->swap_spare_seed))
		goto error;
	if (c->cfg.swap_file && c->npicks &&
	    (!c->cfg.max_dones || c->dones + 2 <= c->cfg.max_dones) && rd_select_swap_file(c))
		goto error;
	return status;
error:
	rd_withdraw_spares(c);
	reject_picks(c, c->npicks);
	c->npicks = c->run_count = 0;
	return "error";
}

static int schedule_armed_slice(struct rd_ctx *c);

static int rd_submit_picks(struct rd_ctx *c, FILE *out)
{
	struct up_mglru_apply req[UP_RING_FILE_RUN_MAX] = { 0 };
	uint32_t n, i, offset = 0;
	int rc;

	c->armed_seq = c->ep->seq;
	for (n = 0; n < c->run_count; n++) {
		req[n].seq = c->armed_seq;
		req[n].count = c->run_size[n];
		for (i = 0; i < req[n].count; i++)
			req[n].slot[i] = (uint16_t)c->picks[offset++].cookie;
	}
	if (rd_swap_file_pair(c)) {
		const struct up_ring_swap_file options = {
			.flags = c->spare.nr_pages ? UP_RING_SWAP_FILE_SPARE : 0,
			.slot = (uint16_t)c->spare.cookie,
			.file_spare = (uint16_t)c->file_spare.cookie,
		};

		rc = up_ring_arm_swap_file(c->ring, req, &options);
	} else if (rd_file_run(c))
		rc = up_ring_arm_file_run(c->ring, req, c->run_count);
	else if (c->cfg.swap_spare && c->spare.nr_pages)
		rc = up_ring_arm_swap_spare(c->ring, req, (uint16_t)c->spare.cookie);
	else if (c->cfg.mode == RD_MODE_ANON)
		rc = up_ring_arm_swap(c->ring, req);
	else if (c->cfg.mode == RD_MODE_BG)
		rc = up_ring_arm_bg(c->ring, req);
	else if (c->cfg.mode == RD_MODE_BG_ANON)
		rc = up_ring_arm_bg_swap(c->ring, req);
	else
		rc = up_ring_arm(c->ring, req);
	if (!rc) {
		c->armed = true;
		c->ring_poll_muted = false;
		c->revoke_pending = c->priority_pending = false;
		c->cancel_busy_retries = 0;
		c->arm_deadline_ns = mono_ns() + (uint64_t)c->cfg.hold_ms * 1000000ULL;
		c->replace_at_ns = 0;
		c->next_replace_ns = 0;
		c->replace_attempts = 0;
		c->cool_start_ns = 0;
		if (c->cfg.replace_ms && c->npicks == UP_MGLRU_BATCH * c->run_count)
			c->replace_at_ns = c->arm_deadline_ns -
				(uint64_t)(c->cfg.hold_ms - c->cfg.replace_ms) * 1000000ULL;
		c->armed_total += c->run_count;
		if (c->cfg.offer_ms)
			fprintf(stderr, "PACE_ARM epoch=%" PRIu64 " at_ns=%" PRIu64 "\n",
				c->armed_seq, mono_ns());
		if (rd_file_run(c))
			c->runs++;
	}
	offset = 0;
	for (n = 0; n < c->run_count; n++) {
		char slots[512];

		fmt_slots(slots, sizeof(slots), c->picks + offset, req[n].count);
		fprintf(out, "ARMED status=%s errno=%d epoch=%" PRIu64 " count=%u "
			"slots=%s hold_ms=%u", rc ? "arm_error" : "ok", -rc,
			c->armed_seq, req[n].count, slots, c->cfg.hold_ms);
		if (n ? c->cfg.swap_file_spare : c->cfg.swap_spare) {
			const struct upm_pick *spare = n ? &c->file_spare : &c->spare;

			if (spare->nr_pages)
				fprintf(out, " spare=%" PRIu64 " spare_seed=%" PRIu64,
					spare->cookie, n ? c->file_spare_seed : c->swap_spare_seed);
			else
				fputs(" spare=- spare_seed=0", out);
		}
		rd_end_record(c, n, out);
		offset += req[n].count;
	}
	fflush(out);
	if (!rc)
		return schedule_armed_slice(c);
	if (up_ring_is_armed(c->ring)) {
		c->armed = true;
		rd_fail_unsettled(c, rc, "arm_ack", out);
		return -1;
	}
	rd_withdraw_spares(c);
	reject_picks(c, c->npicks);
	c->npicks = 0;
	if (up_ring_is_revoked(c->ring))
		return 1;
	if ((rd_file_run(c) || c->cfg.swap_spare || c->cfg.swap_file) &&
	    rc != -ESTALE && rc != -EAGAIN && rc != -ENOSPC && rc != -EBUSY)
		return -1;
	if (c->cfg.mode == RD_MODE_BG_ANON &&
	    (rc == -ENOTTY || rc == -EOPNOTSUPP || rc == -ENOSYS || rc == -EINVAL))
		return -1;
	return 0;
}

/* This experiment uses a single owner on vCPU 0 and an independently
 * registered inventory. The host has no guest process identifier. Both
 * the physical page and the window-specific byte offset must agree with
 * a live file slot. A failed check leaves the PTE policy untouched.
 */
static bool rd_scope_continues(struct rd_ctx *c, bool periodic, bool registered)
{
	struct up_ring_scope q = {
		.seq = c->ep->seq, .owner_tgid = c->cfg.scope[0],
		.anon_start = c->cfg.scope[1], .file_start = c->cfg.scope[2],
	};
	bool valid = periodic && registered &&
		     !ioctl(up_ring_fd(c->ring), UP_RING_CHECK_SCOPE, &q);
	bool same = valid && c->scope_checked && q.generation == c->scope_generation;

	c->scope_checked = valid;
	c->scope_generation = q.generation;
	fprintf(stderr, "ACCESS_SCOPE epoch=%" PRIu64 " checked=%u continuous=%u\n",
		(uint64_t)c->ep->seq, valid, same);
	return same;
}

/* Feed reconstructed epoch into user-space MGLRU, select cold picks and ARM.
 * Returns 0 to continue, 1 on clean revoke, -1 on fatal error. */
static int rd_process_epoch(struct rd_ctx *c, FILE *out, struct ap_report *report,
			    bool periodic)
{
	const struct up_mglru_epoch *e = c->ep;
	bool full = up_ring_last_batch_full(c->ring);
	bool gap = false, aged = false;
	uint32_t kind, i, young = 0, inval = 0, present[2] = { 0, 0 };
	const char *upm = "ok";
	uint32_t unknown = 0, fresh = 0, available = 0;
	unsigned used = 0, extra = 0;
	bool tagged = ap_host_tagged(c->cfg.feed_mode);
	bool registered = e->pages[0] == AP_FEED_HALF && e->pages[1] == AP_FEED_HALF &&
			  c->feed && c->cfg.scope[0] == (uint64_t)getppid();
	char slots[RD_SLOT_TEXT];

	bool paced = c->cfg.offer_ms != 0;
	uint64_t now = paced ? mono_ns() : 0;
	int tick = paced ? rd_grid_sample(c, now) : 0;
	unsigned int low = 0, high = 0;

	if (paced && (!periodic || !registered || tick < 0))
		return -1;
	if (c->have_epoch && (full || e->seq != c->last_seq + 1U ||
			      e->nid != c->last_nid || c->sampling_gap)) {
		gap = true;
		if (rd_reset_mglru(c))
			return -1;
	}
	bool same = tagged && rd_scope_continues(c, periodic, registered);

	if (c->feed && report->reason && !strcmp(report->reason, "host_only")) {
		unsigned matched = 0, anon = 0, hot = 0, lower = 0;
		const struct ap_host_pages *h = &report->host_pages;
		uint64_t mask[4] = { 0 };
		bool protect = tagged && !strcmp(c->cfg.feed_mode, "host-protect");

		if (registered && !gap && c->have_epoch && !full && periodic && (!tagged || same)) {
			for (unsigned j = 0; j < h->n; j++) {
				uint16_t slot;
				uint64_t since;
				unsigned type, page;

				if (up_ring_lookup_pa(c->ring, (uint64_t)h->pfn[j] << 12, &slot))
					continue;
				since = up_ring_slot_since(c->ring, e->seq, slot);
				if (!since || since >= e->seq)
					continue;
				type = slot / UP_MGLRU_PAGES;
				page = slot % UP_MGLRU_PAGES;
				if (tagged) {
					if (type != UPM_FILE || page != h->tag[j])
						continue;
					mask[page / 64] |= UINT64_C(1) << (page % 64);
					if (protect)
						report->hits[type][page] = 1;
				}
				matched++;
				anon += type == UPM_ANON;
				lower += type == UPM_FILE && page < AP_FEED_HALF / 2;
				hot += !!(e->state[type][page] & UP_MGLRU_YOUNG);
			}
		}
		if (tagged) {
			fprintf(stderr, "ACCESS_TAG epoch=%" PRIu64 " armed_ns=%" PRIu64
				" stop_ns=%" PRIu64 " reply_ns=%" PRIu64 " mask=%016" PRIx64
				"%016" PRIx64 "%016" PRIx64 "%016" PRIx64 "\n",
				(uint64_t)e->seq, h->armed_ns, h->stop_ns, h->elapsed_ns,
				mask[3], mask[2], mask[1], mask[0]);
			/* Count transmitted pairs separately from raw host samples. */
			report->samples = h->n;
			report->valid = matched;
			report->outside = h->n - matched;
			if (!same || gap || !c->have_epoch || full || !periodic)
				report->reason = "scope_gap";
			else if (matched && protect) {
				report->source = "host_pebs";
				report->reason = "ok";
			} else {
				report->reason = matched ? "shadow" : "no_match";
			}
		}
		fprintf(stderr, "ACCESS_GPA epoch=%" PRIu64 " matched=%u anon=%u file_low=%u"
			" file_high=%u young=%u\n", (uint64_t)e->seq, matched, anon, lower,
			matched - anon - lower, hot);
	}
	/* The hardware interval ended before REFRESH. A discontinuity in
	 * either stream invalidates the join even if the virtual range matches.
	 */
	if (c->feed && (!registered || gap || !c->have_epoch || full || !periodic) &&
	    strcmp(report->source, "pte")) {
		report->source = "pte";
		report->reason = "scope_gap";
		memset(report->hits, 0, sizeof(report->hits));
	}
	c->have_epoch = true;
	c->sampling_gap = false;
	c->last_seq = e->seq;
	c->last_nid = e->nid;
	if (c->cfg.cool_ms)
		memset(c->cool_eligible, 0, sizeof(c->cool_eligible));

	for (kind = 0; kind < 2U; kind++) {
		for (i = 0; i < e->pages[kind]; i++) {
			uint16_t s = e->state[kind][i];
			uint32_t slot = kind * UP_MGLRU_PAGES + i, refs;
			bool pres = (s & UP_MGLRU_PRESENT) && !(s & UP_MGLRU_SWAPPED) &&
				    !(s & UP_MGLRU_UNSUPPORTED);
			bool excl_active = (c->cfg.mode == RD_MODE_BG && kind == UPM_FILE) ||
					   (c->cfg.mode == RD_MODE_BG_ANON && kind == UPM_ANON);
			bool elig = pres && (s & UP_MGLRU_ELIGIBLE) &&
				    !(s & UP_MGLRU_WRITEBACK) &&
				    !(excl_active && (s & UP_MGLRU_ACTIVE));
			bool yg = pres && (s & UP_MGLRU_YOUNG);
			bool sampled = false;
			struct upm_page_info pi;
			bool known = upm_page_info(c->v, slot, &pi) == UPM_OK;

			if (paced && yg && kind == UPM_FILE) {
				low += i < AP_FEED_HALF / 2;
				high += i >= AP_FEED_HALF / 2;
			}
			if (c->cfg.random_ties) {
				uint64_t since = up_ring_slot_since(c->ring, e->seq, slot);

				/* Unknown coverage never contributes a cold vote. A new
				 * identity must survive a full interval before selection. */
				unknown += !pres || !since;
				fresh += since && since == e->seq;
				if (known && (!since || since == e->seq)) {
					if (upm_invalidate(c->v, slot) != UPM_OK)
						return -1;
					c->last_refs[slot] = 0;
					known = false;
					inval++;
				}
				if (pres && !since) {
					/* No identity for refault or ranking. Count the
					 * observation without restoring a shadow. */
					present[kind]++;
					young += yg;
					continue;
				}
				/* PMU positives can only protect a still-known page.
				 * Never turn the absence of a sample into eligibility. */
				sampled = registered && pres && known && since && since < e->seq &&
					  report->hits[kind][i];
				used += sampled;
				extra += sampled && !yg;
				elig = elig && !yg && !sampled && since && since < e->seq && known;
				if (c->cfg.cool_ms && elig && kind == UPM_FILE)
					c->cool_eligible[slot / 64] |= UINT64_C(1) << (slot % 64);
				available += elig && kind == rd_target_type(c);
			}
			if (!pres) {
				if (known && upm_invalidate(c->v, slot) == UPM_OK)
					inval++;
				c->last_refs[slot] = 0;
				continue;
			}
			present[kind]++;
			young += yg;
			refs = (s & UP_MGLRU_REFS_MASK) >> UP_MGLRU_REFS_SHIFT;
			if (refs > UPM_REFS_MAX)
				refs = UPM_REFS_MAX;

			if (!known) {
				struct upm_page p = {
					.cookie = slot,
					.type = kind,
					.refs = refs,
					.nr_pages = 1,
					.flags = (elig ? UPM_F_ELIGIBLE : 0) |
						 ((s & UP_MGLRU_WORKINGSET) ? UPM_F_WORKINGSET : 0) |
						 ((s & UP_MGLRU_ACTIVE) ? UPM_F_ACTIVE : 0) |
						 UPM_F_REFAULT,
				};

				if (upm_add(c->v, &p) != UPM_OK) {
					c->add_errors++;
					continue;
				}
				c->last_refs[slot] = (uint8_t)refs;
				if (yg) {
					struct upm_obs o = {
						.cookie = slot,
						.type = kind,
						.young = true,
						.eligible = elig,
					};
					if (upm_observe(c->v, &o) != UPM_OK)
						c->add_errors++;
				}
			} else {
				struct upm_obs o = {
					.cookie = slot,
					.type = kind,
					.young = yg || sampled,
					.eligible = elig,
					.fd_accesses = refs > c->last_refs[slot] ?
						       refs - c->last_refs[slot] : 0,
				};

				if (upm_observe(c->v, &o) != UPM_OK)
					c->add_errors++;
				c->last_refs[slot] = (uint8_t)refs;
			}
			if (c->cfg.random_ties &&
			    upm_set_cost(c->v, slot, (s & UP_MGLRU_ACTIVE ? 1U : 0U) |
					 (s & UP_MGLRU_DIRTY ? 2U : 0U)) != UPM_OK)
				return -1;
		}
		for (; i < UP_MGLRU_PAGES; i++) {
			uint32_t slot = kind * UP_MGLRU_PAGES + i;
			struct upm_page_info pi;

			if (c->last_refs[slot] || upm_page_info(c->v, slot, &pi) == UPM_OK) {
				if (upm_invalidate(c->v, slot) == UPM_OK)
					inval++;
			}
			c->last_refs[slot] = 0;
		}
	}
	c->invalidated_total += inval;
	c->epochs_since_reset++;
	c->samples++;

	if (c->feed) {
		fprintf(stderr, "ACCESS_FEED mode=%s source=%s reason=%s epoch=%" PRIu64
			" errno=%d samples=%u valid=%u invalid=%u lost=%" PRIu64
			" overflow=%u used=%u extra=%u foreign=%u stale=%u outside=%u"
			" throttled=%u malformed=%u\n",
			c->cfg.feed_mode, report->source, report->reason, c->last_seq,
			report->err, report->samples, report->valid, report->invalid,
			report->lost, report->overflow, used, extra, report->foreign,
			report->stale, report->outside, report->throttled, report->malformed);
	}
	if (c->cfg.random_ties) {
		fprintf(stderr, "ACCESS_SAMPLE source=pte epoch=%" PRIu64
			" young=%u unknown=%u fresh=%u available=%u missed=%" PRIu64
			" gap=%u overflows=%" PRIu64 " refaults=%" PRIu64 "\n",
			c->last_seq, young, unknown, fresh, available, c->missed_ticks,
			gap, up_ring_get_stats(c->ring)->overflows, upm_get_stats(c->v)->refault_hits);
		if (c->add_errors)
			return -1;
	}

	{
		uint32_t pol_sw = rd_policy_swappiness(c);

		if ((paced && tick % 4 == 3) || upm_should_age(c->v, pol_sw, NULL)) {
			if (upm_age(c->v, pol_sw) != UPM_OK)
				return -1;
			aged = true;
		}

		if (paced)
			fprintf(stderr, "PACE epoch=%" PRIu64 " tick=%" PRIu64
				" at_ns=%" PRIu64 " low=%u high=%u\n",
				c->last_seq, c->grid_index, now, low, high);
		if (!paced || tick == RD_OFFER_TICK) {
			if (paced)
				rd_grid_pool(c);
			upm = rd_select_picks(c, pol_sw);
		} else {
			upm = "observing";
		}
	}

	/* Start before the owner sees SAMPLE and can begin its next accesses.
	 * No event spans ARM, cancellation or DRAIN. After any such transition
	 * the next timer rebuilds the baseline before restarting the feed. */
	if (registered && periodic && !c->npicks && strcmp(upm, "error")) {
		if (paced)
			rd_grid_feed(c, tick);
		else
			(void)ap_feed_start(c->feed);
	}
	fmt_slots(slots, sizeof(slots), c->picks, c->npicks);
	fprintf(out, "SAMPLE status=ok errno=0 sample=%" PRIu64 " epoch=%" PRIu64 " nid=%u "
		"full=%d anon_pages=%u file_pages=%u anon_present=%u file_present=%u "
		"young=%u invalidated=%u tracked=%u gap=%d aged=%d max_seq=%" PRIu64 " "
		"min_anon=%" PRIu64 " min_file=%" PRIu64 " nr_gens=%u picks=%u slots=%s upm=%s\n",
		c->samples, (uint64_t)e->seq, e->nid, full ? 1 : 0, e->pages[0], e->pages[1],
		present[0], present[1], young, inval, upm_tracked(c->v), gap ? 1 : 0,
		aged ? 1 : 0, upm_max_seq(c->v), upm_min_seq(c->v, UPM_ANON),
		upm_min_seq(c->v, UPM_FILE), upm_nr_gens(c->v, rd_target_type(c)),
		c->npicks, slots, upm);
	fflush(out);

	if (!strcmp(upm, "error"))
		return -1;
	return c->npicks ? rd_submit_picks(c, out) : 0;
}

static int rd_step_unarmed(struct rd_ctx *c, bool via_readable, FILE *out)
{
	bool updated = false;
	struct ap_report report = { 0 };
	int rc;

	if (c->feed)
		ap_feed_finish(c->feed, !via_readable && !c->sampling_gap, &report);
	if (via_readable) {
		rc = up_ring_on_readable(c->ring, c->ep, &updated);
		if (rc == 0 && !updated)
			return 0;
	} else {
		rc = up_ring_refresh(c->ring, c->ep);
	}

	if (rc < 0) {
		if (rc == -ESTALE)
			return 1;
		if (c->cfg.random_ties)
			c->sampling_gap = true;
		if (rc == -EAGAIN)
			return 0;	/* transient invalidating spin: wait for next tick */
		c->samples++;
		fprintf(out, "SAMPLE status=refresh_error errno=%d sample=%" PRIu64 " epoch=0 nid=0 "
			"full=0 anon_pages=0 file_pages=0 anon_present=0 file_present=0 young=0 "
			"invalidated=0 tracked=%u gap=0 aged=0 max_seq=%" PRIu64 " "
			"min_anon=%" PRIu64 " min_file=%" PRIu64 " nr_gens=%u picks=0 slots=- upm=none\n",
			-rc, c->samples, upm_tracked(c->v), upm_max_seq(c->v),
			upm_min_seq(c->v, UPM_ANON), upm_min_seq(c->v, UPM_FILE),
			upm_nr_gens(c->v, rd_target_type(c)));
		fflush(out);
		return -1;
	}
	return rd_process_epoch(c, out, &report, !via_readable);
}

static int rearm_periodic_timer(struct rd_ctx *c)
{
	if (c->cfg.offer_ms)
		return rd_grid_timer(c, false);
	return set_timer_ms(c->timer_fd,
			    (uint64_t)c->cfg.interval_ms * 1000000ULL,
			    c->cfg.interval_ms);
}

static int schedule_armed_slice(struct rd_ctx *c)
{
	uint64_t now = mono_ns();
	uint64_t due = c->replace_at_ns ? c->replace_at_ns : c->arm_deadline_ns;
	uint64_t rem = due > now ? due - now : 1000ULL;
	uint64_t slice = (uint64_t)RD_MUTE_SLICE_MS * 1000000ULL;

	if (c->ring_poll_muted && rem > slice)
		rem = slice;
	return set_timer_ms(c->timer_fd, rem, 0);
}

static void rd_fail_unsettled(struct rd_ctx *c, int err_code, const char *reason, FILE *out)
{
	int pos_err = err_code < 0 ? -err_code : (err_code > 0 ? err_code : EIO);
	char slots[RD_SLOT_TEXT];

	if (c->unsettled_reported)
		return;
	/* No trustworthy final result. Keep the original FIFO unresolved,
	 * drop the auxiliary selection, and never claim a switch or credit.
	 */
	rd_withdraw_spares(c);
	/* A malformed second result makes DRAIN unavailable. Resolve only
	 * the known anonymous pageouts, without claiming any new credit. */
	if (rd_swap_file_pair(c) && c->run_index == 1 && c->drain_count) {
		c->drain_pending = true;
		rd_cancel_pending_drain(c, out);
	}
	fmt_slots(slots, sizeof(slots), c->picks, c->npicks);
	fprintf(out, "UNSETTLED status=error errno=%d epoch=%" PRIu64 " count=%u slots=%s "
		"retries=%u reason=%s\n",
		pos_err, c->armed_seq, c->npicks, slots, c->cancel_busy_retries, reason);
	fflush(out);
	c->unsettled_picks = c->npicks;
	c->unsettled_reported = true;
}

static int rd_step_drain(struct rd_ctx *c, FILE *out)
{
	int rc = rd_execute_drain(c, out);

	if (rc != 0)
		return rc;
	return rearm_periodic_timer(c) < 0 ? -1 : 0;
}

static int rd_after_armed_settled(struct rd_ctx *c, int code, FILE *out)
{
	if (c->drain_pending) {
		if (c->revoke_pending || up_ring_is_revoked(c->ring)) {
			int drc = rd_execute_drain(c, out);

			return drc < 0 ? -1 : 1;
		}
		return set_timer_ms(c->timer_fd,
				    (uint64_t)c->cfg.drain_ms * 1000000ULL,
				    0) < 0 ? -1 : 0;
	}
	if (c->revoke_pending || up_ring_is_revoked(c->ring))
		return 1;
	if (c->cfg.renew_on_timeout && code == -ECANCELED && !c->priority_pending) {
		if (c->confirm_errors || upm_selected_count(c->v))
			return -1;
		/* Re-enter select so signals and stop limits still take precedence.
		 * The next tick takes a fresh inventory and rechecks identity.
		 */
		if (mono_ns() >= c->arm_deadline_ns)
			return set_timer_ms(c->timer_fd, 1000ULL, c->cfg.interval_ms);
	}
	return rearm_periodic_timer(c) < 0 ? -1 : 0;
}

static const char *rd_done_reason(const struct rd_ctx *c, int code, bool shutdown)
{
	if (code != -ECANCELED)
		return rd_active_done_reason(c);
	if (shutdown)
		return "shutdown_cancel";
	if (c->revoke_pending)
		return "revoke_cancel";
	return c->priority_pending ? "stale_cancel" : "timeout_cancel";
}

/* File-relative masks only. No address or frame information. */
static void rd_cool_mask(struct rd_ctx *c, FILE *out, const uint64_t *bits)
{
	uint32_t words = (c->ep->pages[UPM_FILE] + 63) / 64;

	fputs(" mask=", out);
	while (words)
		fprintf(out, "%016" PRIx64, bits[UP_MGLRU_PAGES / 64 + --words]);
}

static void rd_cool_start(struct rd_ctx *c, FILE *out, const uint64_t *cold)
{
	struct up_ring_run_cool q;
	unsigned marked = 0;
	int rc = up_ring_cool_run(c->ring, &q);

	/* The window starts only after the TLB flush and result copy. Require
	 * original eligibility, loss of cold status at the first PEEK, and
	 * a positive young observation. A failed mark yields no candidates.
	 */
	c->cool_start_ns = rc ? 0 : mono_ns();
	c->cool_index = c->run_index;
	if (!rc) {
		uint64_t earliest = c->cool_start_ns + (uint64_t)c->cfg.cool_ms * 1000000ULL;

		/* REPLACE and the TLB flush consumed part of the timer interval.
		 * Preserve the original deadline. If too little time remains,
		 * the regular attempt may still trim without using this sample.
		 */
		if (earliest > c->next_replace_ns && earliest < c->arm_deadline_ns)
			c->next_replace_ns = earliest;
	}
	for (uint32_t i = 0; i < UP_MGLRU_PAGES / 64; i++) {
		uint32_t word = UP_MGLRU_PAGES / 64 + i;

		c->cool_eligible[word] &= rc ? 0 : q.marked[i] & ~cold[word];
		marked += __builtin_popcountll(c->cool_eligible[word]);
	}
	fprintf(out, "COOL seq=%" PRIu64 " index=%u rc=%d marked=%u",
		c->armed_seq, c->run_index, rc, marked);
	rd_cool_mask(c, out, c->cool_eligible);
	fputc('\n', out);
}

/* Stage policy changes separately. A racing claim may already have
 * published a DONE on return from either ioctl, even on success.
 */
static void rd_replace(struct rd_ctx *c, FILE *out)
{
	struct up_mglru_apply req[UP_RING_FILE_RUN_MAX] = { 0 };
	struct up_ring_run_peek query;
	struct upm_pick next[RD_MAX_PICKS];
	struct upm_pick spare = { 0 };
	struct upm_select_info si[UP_RING_FILE_RUN_MAX] = { 0 };
	uint32_t pending = c->run_count - c->run_index;
	uint32_t selected = 0;
	uint64_t cold[RD_SLOTS / 64] = { 0 };
	uint64_t cooled[RD_SLOTS / 64] = { 0 };
	uint64_t window_ns = 0;
	uint32_t available = 0, added = 0;
	uint64_t seed = (uint64_t)c->cfg.tie_seed + c->draws;
	uint32_t count = 0;
	struct upm_vec *copy;
	char slots[RD_SLOT_TEXT] = "-";
	int rc;

	_Static_assert(UPM_REPLACE_PAGES == UP_MGLRU_BATCH, "replacement size");
	_Static_assert(UPM_REPLACE_BATCHES == UP_RING_FILE_RUN_MAX, "run length");
	c->replace_at_ns = 0;
	c->replace_attempts++;
	if (pending > 1 && c->replace_attempts < c->cfg.replace_rounds) {
		uint64_t due = mono_ns() + (uint64_t)c->cfg.replace_ms * 1000000ULL;

		if (due < c->arm_deadline_ns)
			c->next_replace_ns = due;
	}
	if (c->cfg.cool_ms && c->cool_start_ns && c->run_index > c->cool_index) {
		uint64_t now = mono_ns();

		if (now > c->cool_start_ns)
			window_ns = now - c->cool_start_ns;
	}
	rc = rd_file_run(c) ? up_ring_peek_run(c->ring, &query) :
			     up_ring_peek(c->ring, &query.view);
	if (rc)
		goto report;
	if (query.view.seq != c->armed_seq || !pending || pending > UP_RING_FILE_RUN_MAX ||
	    c->npicks != pending * UP_MGLRU_BATCH ||
	    (rd_file_run(c) && (query.index != c->run_index || query.batches != c->run_count))) {
		rc = -ESTALE;
		goto report;
	}
	for (uint32_t i = 0; i < UP_MGLRU_PAGES / 64; i++) {
		cold[UP_MGLRU_PAGES / 64 + i] = query.view.cold[i];
		count += __builtin_popcountll(query.view.cold[i]);
	}
	if (c->cfg.cool_ms && window_ns >= (uint64_t)c->cfg.cool_ms * 1000000ULL) {
		for (uint32_t i = UP_MGLRU_PAGES / 64; i < RD_SLOTS / 64; i++) {
			cooled[i] = c->cool_eligible[i] & cold[i];
			available += __builtin_popcountll(cooled[i]);
		}
		if (c->cfg.spare_last && c->replace_attempts == 2)
			copy = upm_replace_file_spare(c->v, c->picks, pending, cold, cooled,
						      RD_SLOTS / 64, seed, next, si, &spare);
		else
			copy = upm_replace_file_cooled(c->v, c->picks, pending, cold, cooled,
						       RD_SLOTS / 64, seed, next, si);
	} else if (c->cfg.trim_last)
		copy = upm_replace_file_trim(c->v, c->picks, pending, cold,
					     RD_SLOTS / 64, seed, next, si);
	else
		copy = upm_replace_file_run(c->v, c->picks, pending, cold,
					    RD_SLOTS / 64, seed, next, si);
	if (!copy) {
		rc = si[0].status == UPM_NO_CANDIDATE ? -ENODATA :
		     si[0].status == UPM_E_NOMEM ? -ENOMEM : -EINVAL;
		goto report;
	}
	for (uint32_t n = 0; n < pending; n++) {
		req[n].seq = c->armed_seq;
		req[n].count = si[n].picked;
		for (uint32_t i = 0; i < req[n].count; i++)
			req[n].slot[i] = (uint16_t)next[selected++].cookie;
	}
	fmt_slots(slots, sizeof(slots), next, selected);
	if (mono_ns() >= c->arm_deadline_ns)
		rc = -ETIMEDOUT;
	else if (spare.nr_pages)
		rc = up_ring_replace_spare(c->ring, req, pending, (uint16_t)spare.cookie);
	else if (c->cfg.trim_last && selected < c->npicks)
		rc = up_ring_replace_trim(c->ring, req, pending);
	else if (rd_file_run(c))
		rc = up_ring_replace_run(c->ring, req, pending);
	else
		rc = up_ring_replace(c->ring, req);
	if (!c->cfg.spare_last || !rc)
		c->draws += pending + !!spare.nr_pages;
	if (!rc) {
		upm_destroy(c->v);
		c->v = copy;
		c->spare = spare;
		if (selected > si[0].scanned)
			added = selected - si[0].scanned;
		if (selected < c->npicks) {
			c->trimmed_total += c->npicks - selected;
			c->run_size[c->run_count - 1] = req[pending - 1].count;
			c->npicks = selected;
			c->next_replace_ns = 0;
		}
		memcpy(c->picks, next, c->npicks * sizeof(*next));
	} else {
		upm_destroy(copy);
	}
report:
	fprintf(out, "HANDOFF seq=%" PRIu64 " cold=%u pool=%" PRIu64 " seed=%" PRIu64
		" rc=%d adopted=%u slots=%s",
		c->armed_seq, count, si[0].scanned, seed, rc, !rc, slots);
	if (rd_file_run(c))
		fprintf(out, " index=%u batches=%u", c->run_index, c->run_count);
	if (c->cfg.cool_ms && c->replace_attempts == 2) {
		fprintf(out, " window_ns=%" PRIu64 " cooled=%u added=%u", window_ns,
			available, added);
		rd_cool_mask(c, out, cooled);
		if (c->cfg.spare_last)
			fprintf(out, " spare=%" PRIu64 " spare_seed=%" PRIu64,
				c->spare.cookie, c->spare.nr_pages ? seed + pending : UINT64_C(0));
	}
	fputc('\n', out);
	if (!rc && c->cfg.cool_ms && c->replace_attempts == 1 && c->next_replace_ns &&
	    mono_ns() < c->arm_deadline_ns)
		rd_cool_start(c, out, cold);
	fflush(out);
}

/* Handle ring_fd or timer_fd wakeup while ARMED. Drain every currently
 * published result before trying CANCEL. No deadline extension per DONE. */
static int rd_step_armed(struct rd_ctx *c, bool ring_ready, bool timer_ready, FILE *out)
{
	struct up_mglru_result res;
	int code, rc;
	bool got, progressed = false;

	for (;;) {
		rc = up_ring_poll_armed(c->ring, &res, &code, &got);
		if (rc == -ESTALE) {
			c->revoke_pending = true;
			c->ring_poll_muted = true;
		} else if (rc < 0) {
			rd_fail_unsettled(c, rc, "poll_error", out);
			return -1;
		}
		if (!got) {
			if (!c->revoke_pending && !c->priority_pending &&
			    mono_ns() < c->arm_deadline_ns) {
				if (c->replace_at_ns && mono_ns() >= c->replace_at_ns) {
					rd_replace(c, out);
					timer_ready = true;
					continue; /* Recheck DONE before sleeping or canceling. */
				}
				/* Avoid spinning on an empty level-triggered wakeup. */
				if (ring_ready && !progressed && !c->ring_poll_muted) {
					c->ring_poll_muted = true;
					c->muted_wakeups++;
				}
				if (!timer_ready && !c->ring_poll_muted &&
				    !(progressed && c->replace_at_ns))
					return 0;
				return schedule_armed_slice(c) < 0 ? -1 : 0;
			}
			if (c->cancel_busy_retries >= rd_max_cancel_retries(c)) {
				rd_fail_unsettled(c, -EBUSY,
						  c->revoke_pending ? "revoke_busy" : "cancel_busy",
						  out);
				return -1;
			}
			rc = up_ring_cancel(c->ring, &res, &code);
			if (rc == -EBUSY) {
				if (++c->cancel_busy_retries >= rd_max_cancel_retries(c))
					continue; /* Final CQ check without another CANCEL. */
				c->ring_poll_muted = true;
				return set_timer_ms(c->timer_fd,
						    (uint64_t)RD_MUTE_SLICE_MS * 1000000ULL, 0);
			}
			if (rc < 0) {
				rd_fail_unsettled(c, rc, c->revoke_pending ?
						  "revoke_cancel_error" : "cancel_error", out);
				return -1;
			}
		}
		if (settle_done(c, &res, code, rd_done_reason(c, code, false), out))
			return -1;
		if (!c->armed)
			return rd_after_armed_settled(c, code, out);
		progressed = true;
	}
}

/* Drain the accepted prefix, cancel the remaining suffix and collect ALL
 * real DONEs. A missing result remains unsettled even after revocation. */
static int rd_disarm_for_shutdown(struct rd_ctx *c, FILE *out)
{
	struct up_mglru_result res;
	int code, rc;

	if (c->unsettled_reported)
		return -1;
	while (c->armed) {
		bool got;

		rc = up_ring_poll_armed(c->ring, &res, &code, &got);
		if (rc < 0 && rc != -ESTALE) {
			rd_fail_unsettled(c, rc, "shutdown_error", out);
			return -1;
		}
		if (!got) {
			if (c->cancel_busy_retries >= rd_max_cancel_retries(c)) {
				rd_fail_unsettled(c, -EBUSY, "shutdown_busy", out);
				return -1;
			}
			rc = up_ring_cancel(c->ring, &res, &code);
			if (rc == -EBUSY) {
				struct timespec ts = { 0, (long)RD_MUTE_SLICE_MS * 1000000L };

				if (++c->cancel_busy_retries < rd_max_cancel_retries(c))
					nanosleep(&ts, NULL);
				continue;
			}
			if (rc < 0) {
				rd_fail_unsettled(c, rc, "shutdown_error", out);
				return -1;
			}
		}
		if (settle_done(c, &res, code, rd_done_reason(c, code, true), out))
			return -1;
	}
	rd_cancel_pending_drain(c, out);
	return 0;
}

static int rd_run_loop(struct rd_ctx *c, FILE *out)
{
	const char *exit_status = "ok", *exit_reason = "signal";
	const struct up_ring_stats *rst;
	int rfd = c ? up_ring_fd(c->ring) : -1;
	int exit_code = 0;

	if (!rd_monitored_fds_valid(c)) {
		exit_status = "error";
		exit_reason = "fatal";
		exit_code = 1;
		goto out;
	}

	if (c->cfg.mode == RD_MODE_FILE) {
		fprintf(out, "READY status=ok window=%u ring_fd=%d interval_ms=%u hold_ms=%u "
			"swappiness=%u batch=%u slots=%u",
			RD_WINDOW, c->cfg.ring_fd, c->cfg.interval_ms, c->cfg.hold_ms,
			c->cfg.swappiness, c->cfg.batch, RD_SLOTS);
		if (rd_file_run(c))
			fprintf(out, " file_batches=%u", c->cfg.file_batches);
		if (c->cfg.renew_on_timeout)
			fputs(" renew_on_timeout=1", out);
		if (c->cfg.replace_ms)
			fprintf(out, " replace_ms=%u", c->cfg.replace_ms);
		if (c->cfg.replace_rounds)
			fprintf(out, " replace_rounds=%u", c->cfg.replace_rounds);
		if (c->cfg.trim_last)
			fputs(" trim_last=1", out);
		if (c->cfg.cool_ms)
			fprintf(out, " cool_ms=%u", c->cfg.cool_ms);
		if (c->cfg.spare_last)
			fputs(" spare_last=1", out);
		fputc('\n', out);
	} else {
		fprintf(out, "READY status=ok window=%u ring_fd=%d interval_ms=%u hold_ms=%u "
			"swappiness=%u batch=%u slots=%u mode=%s drain=%u drain_ms=%u%s",
			RD_WINDOW, c->cfg.ring_fd, c->cfg.interval_ms, c->cfg.hold_ms,
			c->cfg.swappiness, c->cfg.batch, RD_SLOTS,
			rd_mode_name(c->cfg.mode), c->cfg.drain_enabled ? 1U : 0U,
			c->cfg.drain_enabled ? c->cfg.drain_ms : 0U,
			c->cfg.swap_spare ? " swap_spare=1" : "");
		if (c->cfg.swap_file)
			fprintf(out, " swap_file=%u", c->cfg.swap_file);
		if (c->cfg.swap_file_spare)
			fputs(" swap_file_spare=1", out);
		fputc('\n', out);
	}
	fflush(out);

	if (c->cfg.offer_ms)
		fprintf(stderr, "PACE_START pid=%ld owner=%ld origin_ns=%" PRIu64 " offer_ms=%u\n",
			(long)getpid(), (long)getppid(), c->cfg.start_ns, c->cfg.offer_ms);
	if ((c->cfg.offer_ms ? rd_grid_timer(c, true) :
	     set_timer_ms(c->timer_fd, 1000ULL, c->cfg.interval_ms)) < 0) {
		exit_status = "error";
		exit_reason = "fatal";
		exit_code = 1;
		goto out;
	}

	for (;;) {
		fd_set rfds, xfds;
		int max_fd;
		/* Paced mode coalesces unarmed invalidation hints into the next
		 * REFRESH. No decisions rely on the previous snapshot. Still
		 * service completion and cancellation promptly while armed.
		 */
		bool watch_ring = !c->drain_pending &&
			(c->armed ? !c->ring_poll_muted : !c->cfg.offer_ms);
		bool ring_ready, timer_ready;
		int n, rc;

		if (!c->armed && !c->drain_pending) {
			if (c->cfg.max_dones && c->dones >= c->cfg.max_dones) {
				exit_status = "ok";
				exit_reason = "max_dones";
				break;
			}
			if (c->cfg.max_samples && c->samples >= c->cfg.max_samples) {
				exit_status = "ok";
				exit_reason = "max_samples";
				break;
			}
		}

		rfd = up_ring_fd(c->ring);
		if (!rd_monitored_fds_valid(c)) {
			exit_status = "error";
			exit_reason = "fatal";
			exit_code = 1;
			break;
		}
		max_fd = c->timer_fd;
		FD_ZERO(&rfds);
		FD_ZERO(&xfds);
		FD_SET(c->timer_fd, &rfds);
		if (watch_ring && rd_fd_selectable(rfd)) {
			FD_SET(rfd, &rfds);
			if ((rd_file_run(c) || c->cfg.replace_ms) && c->armed)
				FD_SET(rfd, &xfds);
			if (rfd > max_fd)
				max_fd = rfd;
		}
		if (rd_fd_selectable(c->sig_fd)) {
			FD_SET(c->sig_fd, &rfds);
			if (c->sig_fd > max_fd)
				max_fd = c->sig_fd;
		}

		n = select(max_fd + 1, &rfds, NULL, &xfds, NULL);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			exit_status = "error";
			exit_reason = "fatal";
			exit_code = 1;
			break;
		}

		if (rd_fd_selectable(c->sig_fd) && FD_ISSET(c->sig_fd, &rfds)) {
			drain_fd(c->sig_fd);
			exit_status = "ok";
			exit_reason = "signal";
			break;
		}

		timer_ready = rd_fd_selectable(c->timer_fd) && FD_ISSET(c->timer_fd, &rfds);
		if (timer_ready) {
			uint64_t ticks;

			/* timerfd coalesces expirations. One wake, at most one
			 * inventory, and no catch-up loop charging empty epochs. */
			if (read(c->timer_fd, &ticks, sizeof(ticks)) != sizeof(ticks)) {
				if (errno == EINTR || errno == EAGAIN)
					continue;
				exit_status = "error";
				exit_reason = "timer";
				exit_code = 1;
				break;
			}
			if (c->cfg.random_ties && !c->armed && !c->drain_pending && ticks > 1) {
				c->missed_ticks += ticks - 1;
				c->sampling_gap = true;
			}
		}
		ring_ready = watch_ring && rd_fd_selectable(rfd) && FD_ISSET(rfd, &rfds);

		if (c->armed) {
			if (watch_ring && rd_fd_selectable(rfd) && FD_ISSET(rfd, &xfds))
				c->priority_pending = true;
			rc = rd_step_armed(c, ring_ready, timer_ready, out);
		} else if (c->drain_pending) {
			rc = timer_ready ? rd_step_drain(c, out) : 0;
		} else if (ring_ready) {
			rc = rd_step_unarmed(c, true, out);
		} else if (timer_ready) {
			rc = rd_step_unarmed(c, false, out);
		} else {
			rc = 0;
		}

		if (rc > 0) {
			exit_status = "revoked";
			exit_reason = "revoked";
			break;
		}
		if (rc < 0) {
			exit_status = "error";
			exit_reason = c->unsettled_reported ? "unsettled" : "fatal";
			exit_code = 1;
			break;
		}
	}

out:
	if (c && rd_disarm_for_shutdown(c, out) < 0) {
		exit_status = "error";
		exit_reason = "unsettled";
		exit_code = 1;
	}
	rst = c ? up_ring_get_stats(c->ring) : NULL;
	fprintf(out, "EXIT status=%s reason=%s samples=%" PRIu64 " armed=%" PRIu64 " "
		"dones=%" PRIu64 " canceled=%" PRIu64 " confirmed=%" PRIu64 " "
		"rejected=%" PRIu64 " resets=%" PRIu64 " resyncs=%" PRIu64 " "
		"empty_wakeups=%" PRIu64,
		exit_status, exit_reason, c ? c->samples : 0, c ? c->armed_total : 0,
		c ? c->dones : 0, c ? c->canceled_total : 0,
		c ? c->confirmed_total : 0, c ? c->rejected_total : 0,
		c ? c->resets : 0, rst ? rst->resyncs : 0,
		(rst ? rst->empty_wakeups : 0) + (c ? c->muted_wakeups : 0));
	if (c && c->unsettled_reported)
		fprintf(out, " unsettled=%u", c->unsettled_picks);
	if (c && rd_file_run(c))
		fprintf(out, " runs=%" PRIu64, c->runs);
	if (c && c->cfg.trim_last)
		fprintf(out, " trimmed=%" PRIu64, c->trimmed_total);
	if (c && c->cfg.mode != RD_MODE_FILE) {
		fprintf(out, " charge_confirmed=%" PRIu64 " drain_runs=%" PRIu64
			" drain_confirmed=%" PRIu64 " drain_unreclaimed=%" PRIu64,
			c->charge_confirmed_total, c->drain_runs_total,
			c->drain_confirmed_total, c->drain_unreclaimed_total);
	}
	fprintf(out, "\n");
	fflush(out);
	return exit_code;
}

static int parse_u32(const char *s, uint32_t min_v, uint32_t max_v, uint32_t *out)
{
	char *end = NULL;
	unsigned long v;

	if (!s || s[0] < '0' || s[0] > '9')
		return -1;
	errno = 0;
	v = strtoul(s, &end, 10);
	if (errno || end == s || *end || v < min_v || v > max_v)
		return -1;
	*out = (uint32_t)v;
	return 0;
}

static int usage_err(FILE *out)
{
	fprintf(out, "ERROR status=usage msg=upager-ringd --ring-fd N --interval-ms 1..60000 "
		"--batch 1..32 --swappiness 0..201 [--hold-ms 5..9000] [--max-samples K] "
		"[--max-dones K] [--mode file|anon|bg|bg-anon] [--drain-ms 0..9000] "
		"[--file-batches 1..4] [--tie-seed 0..4294967295] [--renew-on-timeout 1] "
		"[--replace-ms 1..8999] [--replace-rounds 2..4] [--trim-last 1] "
		"[--cool-ms 1..8999] [--spare-last 1] [--swap-spare 1] [--swap-file 1..32] "
		"[--swap-file-spare 1] "
		"[--offer-ms 8000..60000 --start-ns N] "
		"[--access-feed disabled|auto|all-loads|host-linux|host-shadow|host-protect]\n");
	fflush(out);
	return 2;
}

static int rd_parse_cli(int argc, const char *const *argv, struct rd_cfg *cfg_out, FILE *out)
{
	struct rd_cfg cfg = {
		.ring_fd = -1,
		.hold_ms = RD_DEFAULT_HOLD_MS,
		.file_batches = 1,
	};
	bool got_fd = false, got_int = false, got_batch = false, got_sw = false;
	bool got_file_batches = false;
	int i;

	if (!argv || !cfg_out || argc < 9 || (argc % 2) != 1)
		return usage_err(out);
	for (i = 1; i + 1 < argc; i += 2) {
		uint32_t v = 0;

		if (!strcmp(argv[i], "--ring-fd")) {
			_Static_assert(FD_SETSIZE > 0, "FD_SETSIZE must be positive");
			if (parse_u32(argv[i + 1], 0, (uint32_t)(FD_SETSIZE - 1), &v))
				return usage_err(out);
			cfg.ring_fd = (int)v;
			got_fd = true;
		} else if (!strcmp(argv[i], "--interval-ms")) {
			if (parse_u32(argv[i + 1], 1, 60000, &cfg.interval_ms))
				return usage_err(out);
			got_int = true;
		} else if (!strcmp(argv[i], "--batch")) {
			if (parse_u32(argv[i + 1], 1, UP_MGLRU_BATCH, &cfg.batch))
				return usage_err(out);
			got_batch = true;
		} else if (!strcmp(argv[i], "--file-batches")) {
			if (got_file_batches ||
			    parse_u32(argv[i + 1], 1, UP_RING_FILE_RUN_MAX, &cfg.file_batches))
				return usage_err(out);
			got_file_batches = true;
		} else if (!strcmp(argv[i], "--tie-seed")) {
			if (cfg.random_ties || parse_u32(argv[i + 1], 0, UINT32_MAX, &cfg.tie_seed))
				return usage_err(out);
			cfg.random_ties = true;
		} else if (!strcmp(argv[i], "--renew-on-timeout")) {
			if (cfg.renew_on_timeout || strcmp(argv[i + 1], "1"))
				return usage_err(out);
			cfg.renew_on_timeout = true;
		} else if (!strcmp(argv[i], "--replace-ms")) {
			if (cfg.replace_ms || parse_u32(argv[i + 1], 1, 8999, &cfg.replace_ms))
				return usage_err(out);
		} else if (!strcmp(argv[i], "--replace-rounds")) {
			if (cfg.replace_rounds ||
			    parse_u32(argv[i + 1], 2, UP_RING_FILE_RUN_MAX, &cfg.replace_rounds))
				return usage_err(out);
		} else if (!strcmp(argv[i], "--cool-ms")) {
			if (cfg.cool_ms || parse_u32(argv[i + 1], 1, 8999, &cfg.cool_ms))
				return usage_err(out);
		} else if (!strcmp(argv[i], "--trim-last")) {
			if (cfg.trim_last || strcmp(argv[i + 1], "1"))
				return usage_err(out);
			cfg.trim_last = true;
		} else if (!strcmp(argv[i], "--spare-last")) {
			if (cfg.spare_last || strcmp(argv[i + 1], "1"))
				return usage_err(out);
			cfg.spare_last = true;
		} else if (!strcmp(argv[i], "--swap-spare")) {
			if (cfg.swap_spare || strcmp(argv[i + 1], "1"))
				return usage_err(out);
			cfg.swap_spare = true;
		} else if (!strcmp(argv[i], "--swap-file")) {
			if (cfg.swap_file || parse_u32(argv[i + 1], 1, UP_MGLRU_BATCH, &cfg.swap_file))
				return usage_err(out);
		} else if (!strcmp(argv[i], "--swap-file-spare")) {
			if (cfg.swap_file_spare || strcmp(argv[i + 1], "1"))
				return usage_err(out);
			cfg.swap_file_spare = true;
		} else if (!strcmp(argv[i], "--offer-ms")) {
			if (cfg.offer_ms || parse_u32(argv[i + 1], 8000, 60000, &cfg.offer_ms) ||
			    cfg.offer_ms % 1000)
				return usage_err(out);
		} else if (!strcmp(argv[i], "--start-ns")) {
			const char *s = argv[i + 1];
			char *end;

			if (cfg.start_ns || !s || *s < '1' || *s > '9')
				return usage_err(out);
			errno = 0;
			cfg.start_ns = strtoull(s, &end, 10);
			if (errno || *end || cfg.start_ns > INT64_MAX - RD_TICK_NS)
				return usage_err(out);
		} else if (!strcmp(argv[i], "--access-feed")) {
			const char *mode = argv[i + 1];

			if (cfg.feed_mode || (strcmp(mode, "disabled") && strcmp(mode, "auto") &&
					      strcmp(mode, "all-loads") && strcmp(mode, "host-linux") &&
					      !ap_host_tagged(mode)))
				return usage_err(out);
			cfg.feed_mode = mode;
		} else if (!strcmp(argv[i], "--swappiness")) {
			if (parse_u32(argv[i + 1], 0, 201, &cfg.swappiness))
				return usage_err(out);
			got_sw = true;
		} else if (!strcmp(argv[i], "--hold-ms")) {
			if (parse_u32(argv[i + 1], 5, 9000, &cfg.hold_ms))
				return usage_err(out);
		} else if (!strcmp(argv[i], "--max-samples")) {
			if (parse_u32(argv[i + 1], 0, 1U << 20, &cfg.max_samples))
				return usage_err(out);
		} else if (!strcmp(argv[i], "--max-dones")) {
			if (parse_u32(argv[i + 1], 0, 1U << 20, &cfg.max_dones))
				return usage_err(out);
		} else if (!strcmp(argv[i], "--mode")) {
			if (!strcmp(argv[i + 1], "file"))
				cfg.mode = RD_MODE_FILE;
			else if (!strcmp(argv[i + 1], "anon"))
				cfg.mode = RD_MODE_ANON;
			else if (!strcmp(argv[i + 1], "bg"))
				cfg.mode = RD_MODE_BG;
			else if (!strcmp(argv[i + 1], "bg-anon"))
				cfg.mode = RD_MODE_BG_ANON;
			else
				return usage_err(out);
		} else if (!strcmp(argv[i], "--drain-ms")) {
			if (parse_u32(argv[i + 1], 0, 9000, &cfg.drain_ms))
				return usage_err(out);
			cfg.drain_enabled = true;
		} else {
			return usage_err(out);
		}
	}
	if (!got_fd || !got_int || !got_batch || !got_sw ||
	    !rd_grid_valid(&cfg) ||
	    (cfg.feed_mode && (!cfg.random_ties || cfg.ring_fd == RD_SCOPE_FD)) ||
	    (got_file_batches && cfg.mode != RD_MODE_FILE) ||
	    (cfg.drain_enabled && !rd_mode_is_anon(cfg.mode)) ||
	    !rd_fd_selectable(cfg.ring_fd) ||
	    fcntl(cfg.ring_fd, F_GETFD) < 0)
		return usage_err(out);

	*cfg_out = cfg;
	return 0;
}

#ifndef UPAGER_RINGD_NO_MAIN
static int g_sig_pipe[2] = { -1, -1 };

static void on_signal(int signo)
{
	uint8_t b = (uint8_t)signo;
	int saved = errno;

	if (g_sig_pipe[1] >= 0)
		(void)!write(g_sig_pipe[1], &b, 1);
	errno = saved;
}

static int setup_signals(void)
{
	struct sigaction sa;
	int saved;

	if (pipe(g_sig_pipe) < 0)
		return -1;
	if (!rd_fd_selectable(g_sig_pipe[0])) {
		errno = EINVAL;
		goto fail;
	}
	if (fcntl(g_sig_pipe[0], F_SETFL, O_NONBLOCK) < 0 ||
	    fcntl(g_sig_pipe[1], F_SETFL, O_NONBLOCK) < 0 ||
	    fcntl(g_sig_pipe[0], F_SETFD, FD_CLOEXEC) < 0 ||
	    fcntl(g_sig_pipe[1], F_SETFD, FD_CLOEXEC) < 0)
		goto fail;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	if (sigaction(SIGINT, &sa, NULL) < 0 || sigaction(SIGTERM, &sa, NULL) < 0)
		goto fail;
	signal(SIGPIPE, SIG_IGN);
	return 0;

fail:
	saved = errno;
	close(g_sig_pipe[0]);
	close(g_sig_pipe[1]);
	g_sig_pipe[0] = g_sig_pipe[1] = -1;
	errno = saved;
	return -1;
}

int main(int argc, char **argv)
{
	struct rd_cfg cfg;
	struct rd_ctx ctx;
	int err = 0, rc;

	rc = rd_parse_cli(argc, (const char *const *)argv, &cfg, stdout);
	if (rc != 0)
		return rc;

	if (cfg.feed_mode && rd_read_scope(RD_SCOPE_FD, &cfg)) {
		fprintf(stdout, "ERROR status=scope_invalid errno=%d\n", EINVAL);
		return 1;
	}
	if (setup_signals() < 0) {
		fprintf(stdout, "ERROR status=signal_init errno=%d\n", errno);
		fflush(stdout);
		return 1;
	}
	if (rd_init(&ctx, &cfg, NULL, g_sig_pipe[0], &err) < 0) {
		fprintf(stdout, "ERROR status=attach_failed errno=%d\n", -err);
		fflush(stdout);
		close(g_sig_pipe[0]);
		close(g_sig_pipe[1]);
		return 1;
	}
	rc = rd_run_loop(&ctx, stdout);
	rd_free(&ctx);
	close(g_sig_pipe[0]);
	close(g_sig_pipe[1]);
	return rc;
}
#endif
