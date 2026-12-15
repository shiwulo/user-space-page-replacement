// SPDX-License-Identifier: GPL-2.0
/* Offline tests for upager_mglru.c.  No kernel, guest or controlled data.
 * cc -std=c11 -Wall -Wextra -Werror [-fsanitize=address,undefined] \
 *    upager_mglru.c test-mglru.c -o test-mglru
 */
#include "upager_mglru.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;

#define CHECK(c) do { \
	checks++; \
	if (!(c)) { \
		failures++; \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
	} \
} while (0)

#define EL UPM_F_ELIGIBLE

static struct upm_vec *mk(uint32_t window, uint32_t cap, uint32_t shadow)
{
	struct upm_cfg c = { .window = window, .capacity = cap, .shadow_capacity = shadow };
	int err = 1;
	struct upm_vec *v = upm_create(&c, &err);

	CHECK(v && err == UPM_OK);
	return v;
}

static int addp(struct upm_vec *v, uint64_t ck, uint32_t type, uint32_t refs, uint32_t fl)
{
	struct upm_page p = { .cookie = ck, .type = type, .refs = refs, .flags = fl };

	return upm_add(v, &p);
}

/* oldest generation of a type: file normally, anon needs SWAPCACHE */
static int add_old(struct upm_vec *v, uint64_t ck, uint32_t type, uint32_t refs, uint32_t fl)
{
	return addp(v, ck, type, refs, fl | EL | (type == UPM_ANON ? UPM_F_SWAPCACHE : 0));
}

static int sel(struct upm_vec *v, uint32_t sw, struct upm_pick *pk, uint32_t cap,
	       struct upm_select_info *si)
{
	return upm_select(v, sw, 1 << 20, pk, cap, si);
}

/* Evict n pages of a type (confirm all), leaving one sentinel in the old gen,
 * then optionally refault the first `refault` of them with the given refs.
 */
static uint64_t next_ck = 1000;

static void evict_refault(struct upm_vec *v, uint32_t type, uint32_t n, uint32_t refs,
			  uint32_t refault)
{
	uint64_t base = next_ck;
	struct upm_pick *pk = calloc(n + 1, sizeof(*pk));
	struct upm_select_info si;
	uint32_t i, got = 0, sw = type == UPM_FILE ? 0 : UPM_SWAPPINESS_ANON_ONLY;

	for (i = 0; i <= n; i++)
		CHECK(add_old(v, next_ck++, type, refs, 0) == UPM_OK);
	/* tier cutoff must not hide them: use sentinel-protected cap of n */
	while (got < n) {
		int rc = upm_select(v, sw, 1 << 20, pk + got, n - got, &si);

		CHECK(rc == UPM_OK && si.picked);
		if (rc != UPM_OK)
			break;
		got += si.picked;
	}
	for (i = 0; i < got; i++)
		CHECK(upm_confirm(v, pk[i].cookie) == UPM_OK);
	for (i = 0; i <= n; i++)	/* drop the leftover sentinel, keep min_seq stable */
		(void)upm_invalidate(v, base + i);
	for (i = 0; i < refault && i < got; i++) {
		/* re-add the same cookie as a refault into a young gen */
		CHECK(addp(v, pk[i].cookie, type, 0, EL | UPM_F_REFAULT | UPM_F_ACTIVE) == UPM_OK);
	}
	free(pk);
}

static void test_basic_select_confirm(void)
{
	struct upm_vec *v = mk(4, 64, 16);
	struct upm_pick pk[8];
	struct upm_select_info si;
	const struct upm_stats *st = upm_get_stats(v);
	struct upm_page_info pi;

	CHECK(upm_max_seq(v) == 3 && upm_min_seq(v, 0) == 0 && upm_nr_gens(v, 1) == 4);
	CHECK(add_old(v, 1, UPM_FILE, 0, 0) == UPM_OK);
	CHECK(addp(v, 2, UPM_ANON, 0, EL) == UPM_OK);		/* anon not in swapcache: gen 2 */
	CHECK(upm_page_info(v, 2, &pi) == UPM_OK && pi.seq == 2 && pi.gen_age == 1);
	CHECK(upm_page_info(v, 1, &pi) == UPM_OK && pi.seq == 0 && pi.gen_age == 3);
	CHECK(sel(v, 100, pk, 8, &si) == UPM_OK && si.picked == 1 && pk[0].cookie == 1);
	CHECK(si.type == UPM_FILE && pk[0].type == UPM_FILE);
	CHECK(st->selected == 1 && st->reclaimed == 0 && upm_selected_count(v) == 1);
	CHECK(upm_confirm(v, 1) == UPM_OK);
	CHECK(st->reclaimed == 1 && upm_tracked(v) == 1 && upm_selected_count(v) == 0);
	/* the oldest generation emptied, so min_seq moved before the confirm */
	CHECK(upm_min_seq(v, UPM_FILE) == 2);	/* both empty old gens skipped; anon page holds gen 2 */
	CHECK(upm_hist_evicted(v, upm_min_seq(v, UPM_FILE) % UPM_HIST, UPM_FILE, 0) == 1);
	CHECK(upm_selfcheck(v) == 0);
	upm_destroy(v);
}

static void test_more_than_four_generations(void)
{
	uint32_t w, round;

	for (w = 3; w <= 4; w++) {
		struct upm_vec *v = mk(w, 256, 0);
		uint64_t ck = 1;
		uint32_t gens_seen = 0;

		for (round = 0; round < 12; round++) {
			uint32_t i;

			for (i = 0; i < 6; i++) {
				CHECK(addp(v, ck++, i & 1, round % 3, EL) == UPM_OK);
			}
			CHECK(upm_age(v, 100) == UPM_OK);
			CHECK(upm_nr_gens(v, 0) <= w && upm_nr_gens(v, 1) <= w);
			CHECK(upm_selfcheck(v) == 0);
			if (upm_nr_gens(v, 0) > gens_seen)
				gens_seen = upm_nr_gens(v, 0);
		}
		CHECK(upm_max_seq(v) == (w - 1) + 12);	/* far more than 4 sequence numbers */
		CHECK(gens_seen == w);
		/* oldest pages were carried forward by inc_min_seq, counted as protected */
		CHECK(upm_min_seq(v, 0) > 0 && upm_min_seq(v, 1) > 0);
		CHECK(upm_get_stats(v)->min_seq_incs >= 12);
		upm_destroy(v);
	}
}

static void test_window_two_cannot_evict(void)
{
	struct upm_vec *v = mk(2, 8, 0);
	struct upm_pick pk[2];
	struct upm_select_info si;

	CHECK(add_old(v, 1, UPM_FILE, 0, 0) == UPM_OK);
	CHECK(sel(v, 100, pk, 2, &si) == UPM_NEED_AGING && si.picked == 0);
	CHECK(upm_age(v, 100) == UPM_OK);
	/* kernel: eviction needs at least MIN_NR_GENS+1 generations */
	CHECK(sel(v, 100, pk, 2, &si) == UPM_NEED_AGING);
	CHECK(upm_get_stats(v)->selected == 0);
	upm_destroy(v);
}

static void test_cross_type_and_swappiness_extremes(void)
{
	struct upm_vec *v = mk(4, 64, 0);
	struct upm_pick pk[8];
	struct upm_select_info si;

	CHECK(add_old(v, 1, UPM_ANON, 0, 0) == UPM_OK);
	CHECK(add_old(v, 2, UPM_FILE, 0, 0) == UPM_OK);
	CHECK(sel(v, 0, pk, 8, &si) == UPM_OK && si.picked == 1 && pk[0].cookie == 2);	/* file only */
	CHECK(upm_reject(v, 2, UPM_REJ_BUSY) == UPM_OK);
	CHECK(sel(v, UPM_SWAPPINESS_ANON_ONLY, pk, 8, &si) == UPM_OK && si.picked == 1 &&
	      pk[0].cookie == 1 && pk[0].type == UPM_ANON);
	CHECK(upm_confirm(v, 1) == UPM_OK);
	CHECK(upm_get_type_to_scan(v, 0) == UPM_FILE && upm_get_type_to_scan(v, 1) == UPM_FILE);
	CHECK(upm_get_type_to_scan(v, 200) == UPM_ANON && upm_get_type_to_scan(v, 201) == UPM_ANON);
	/* anon type empty at swappiness 100: falls through to the other type */
	CHECK(add_old(v, 3, UPM_FILE, 0, 0) == UPM_OK);
	CHECK(sel(v, UPM_SWAPPINESS_ANON_ONLY, pk, 8, &si) != UPM_OK && si.picked == 0);
	upm_destroy(v);
}

static void test_swappiness_contrast(void)
{
	/* both types refault equally: the split is decided by the gain, flips near 76 */
	struct upm_vec *v = mk(4, 1024, 512);
	struct upm_ctrl_pos a, f;

	evict_refault(v, UPM_FILE, 100, 0, 100);
	evict_refault(v, UPM_ANON, 100, 0, 100);
	upm_read_ctrl_pos(v, UPM_ANON, UPM_TIERS, 50, &a);
	upm_read_ctrl_pos(v, UPM_FILE, UPM_TIERS, 150, &f);
	CHECK(a.refaulted == 100 && a.total == 100 && f.refaulted == 100 && f.total == 100);
	CHECK(upm_get_type_to_scan(v, 50) == UPM_FILE);
	CHECK(upm_get_type_to_scan(v, 150) == UPM_ANON);
	CHECK(upm_get_type_to_scan(v, 76) == UPM_FILE && upm_get_type_to_scan(v, 77) == UPM_ANON);
	upm_destroy(v);

	/* only file refaults: reclaim anon at any middle swappiness */
	v = mk(4, 1024, 512);
	evict_refault(v, UPM_FILE, 100, 0, 100);
	evict_refault(v, UPM_ANON, 100, 0, 0);
	CHECK(upm_get_type_to_scan(v, 100) == UPM_ANON && upm_get_type_to_scan(v, 2) == UPM_ANON);
	upm_destroy(v);

	/* only anon refaults: keep scanning file */
	v = mk(4, 1024, 512);
	evict_refault(v, UPM_FILE, 100, 0, 0);
	evict_refault(v, UPM_ANON, 100, 0, 100);
	CHECK(upm_get_type_to_scan(v, 100) == UPM_FILE && upm_get_type_to_scan(v, 150) == UPM_FILE);
	upm_destroy(v);
}

static void test_young_and_access_promotion(void)
{
	struct upm_vec *v = mk(4, 32, 0);
	struct upm_page_info pi;
	struct upm_obs o = { .cookie = 1, .type = UPM_FILE, .eligible = true };
	struct upm_pick pk[4];
	struct upm_select_info si;

	CHECK(add_old(v, 1, UPM_FILE, 0, 0) == UPM_OK);
	CHECK(add_old(v, 2, UPM_FILE, 0, 0) == UPM_OK);
	o.young = true;
	CHECK(upm_observe(v, &o) == UPM_OK);	/* first young only marks referenced */
	CHECK(upm_page_info(v, 1, &pi) == UPM_OK && pi.gen_age == 3 && pi.refs == 1 && !pi.workingset);
	CHECK(upm_observe(v, &o) == UPM_OK);	/* second one promotes */
	CHECK(upm_page_info(v, 1, &pi) == UPM_OK && pi.gen_age == 0 && pi.workingset && pi.refs == 0);
	CHECK(upm_get_stats(v)->young_promoted == 1 && upm_get_stats(v)->young_referenced == 1);
	CHECK(sel(v, 0, pk, 4, &si) == UPM_OK && si.picked == 1 && pk[0].cookie == 2);
	/* the promoted page is not nominated and a selected page cannot be observed */
	CHECK(upm_observe(v, &(struct upm_obs){ .cookie = 2, .type = UPM_FILE }) == UPM_E_STATE);
	/* fd accesses: 1 -> referenced, 4 total -> refs 4, a fifth -> workingset */
	CHECK(add_old(v, 3, UPM_ANON, 0, 0) == UPM_OK);
	CHECK(upm_observe(v, &(struct upm_obs){ .cookie = 3, .type = UPM_ANON, .fd_accesses = 1 }) == UPM_OK);
	CHECK(upm_page_info(v, 3, &pi) == UPM_OK && pi.refs == 1 && pi.tier == 0);
	CHECK(upm_observe(v, &(struct upm_obs){ .cookie = 3, .type = UPM_ANON, .fd_accesses = 3 }) == UPM_OK);
	CHECK(upm_page_info(v, 3, &pi) == UPM_OK && pi.refs == 4 && pi.tier == 2 && !pi.workingset);
	CHECK(upm_observe(v, &(struct upm_obs){ .cookie = 3, .type = UPM_ANON, .fd_accesses = 1 }) == UPM_OK);
	CHECK(upm_page_info(v, 3, &pi) == UPM_OK && pi.workingset && pi.tier == 3);
	upm_destroy(v);
}

static void test_tier_protection_and_refault(void)
{
	struct upm_vec *v = mk(4, 2048, 1024);
	struct upm_pick pk[16];
	struct upm_select_info si;
	struct upm_page_info pi;

	CHECK(upm_get_tier_idx(v, UPM_FILE) == 3);	/* no history: no tier is protected */
	evict_refault(v, UPM_FILE, 100, 0, 0);		/* tier 0: evicted, never refaulted */
	evict_refault(v, UPM_FILE, 100, 2, 100);	/* tier 1 (refs 2): all refaulted */
	CHECK(upm_hist_evicted(v, 0, UPM_FILE, 0) == 100);
	CHECK(upm_hist_refaulted(v, 0, UPM_FILE, 1) == 100);
	CHECK(upm_get_tier_idx(v, UPM_FILE) == 0);	/* tiers >= 1 are protected */

	CHECK(add_old(v, 7001, UPM_FILE, 0, 0) == UPM_OK);	/* tier 0 */
	CHECK(add_old(v, 7002, UPM_FILE, 2, 0) == UPM_OK);	/* tier 1 */
	CHECK(add_old(v, 7003, UPM_FILE, 3, 0) == UPM_OK);	/* tier 2 */
	CHECK(add_old(v, 7004, UPM_FILE, 0, 0) == UPM_OK);
	CHECK(upm_observe(v, &(struct upm_obs){ .cookie = 7004, .type = UPM_FILE, .fd_accesses = 5,
			  .eligible = true }) == UPM_OK);	/* refs 4 + workingset: tier 3 */
	CHECK(sel(v, 0, pk, 16, &si) == UPM_OK);
	{
		uint32_t i;
		bool saw[4] = { false, false, false, false };

		for (i = 0; i < si.picked; i++)
			if (pk[i].cookie >= 7001 && pk[i].cookie <= 7004)
				saw[pk[i].cookie - 7001] = true;
		CHECK(saw[0] && !saw[1] && !saw[2] && !saw[3]);
	}
	/* tiers 1 and 2 are counted; the full-ref workingset page is lazily promoted, uncounted */
	CHECK(si.protected_pages == 2 && si.sorted == 3);
	CHECK(upm_page_info(v, 7002, &pi) == UPM_OK && pi.gen_age == 2 && pi.refs == 0);
	CHECK(upm_page_info(v, 7004, &pi) == UPM_OK && pi.gen_age == 2 && pi.workingset);
	CHECK(upm_hist_protected(v, 0, UPM_FILE, 1) == 1 && upm_hist_protected(v, 0, UPM_FILE, 2) == 1 &&
	      upm_hist_protected(v, 0, UPM_FILE, 3) == 0);
	CHECK(upm_selfcheck(v) == 0);
	upm_destroy(v);

	/* a full ref count with workingset is lazily promoted and not counted */
	v = mk(4, 16, 0);
	CHECK(add_old(v, 1, UPM_FILE, 0, 0) == UPM_OK);
	CHECK(upm_observe(v, &(struct upm_obs){ .cookie = 1, .type = UPM_FILE, .fd_accesses = 5,
			  .eligible = true }) == UPM_OK);
	CHECK(add_old(v, 2, UPM_FILE, 0, 0) == UPM_OK);
	CHECK(sel(v, 0, pk, 4, &si) == UPM_OK && si.picked == 1 && pk[0].cookie == 2);
	CHECK(si.sorted == 1 && si.protected_pages == 0 && upm_hist_protected(v, 0, UPM_FILE, 3) == 0);
	CHECK(upm_hist_protected(v, 0, UPM_FILE, 2) == 0);
	upm_destroy(v);
}

static void test_selected_vs_reclaimed_vs_rejected(void)
{
	struct upm_vec *v = mk(4, 64, 8);
	struct upm_pick pk[8];
	struct upm_select_info si;
	struct upm_page_info pi;
	const struct upm_stats *st = upm_get_stats(v);
	uint32_t i;

	for (i = 1; i <= 4; i++)
		CHECK(add_old(v, i, UPM_FILE, 0, 0) == UPM_OK);
	CHECK(sel(v, 0, pk, 3, &si) == UPM_OK && si.picked == 3);
	CHECK(st->selected == 3 && st->reclaimed == 0 && upm_selected_count(v) == 3);
	CHECK(upm_confirm(v, pk[0].cookie) == UPM_OK);
	CHECK(upm_reject(v, pk[1].cookie, UPM_REJ_KEEP) == UPM_OK);
	CHECK(upm_reject(v, pk[2].cookie, UPM_REJ_ACTIVATED) == UPM_OK);
	CHECK(st->selected == 3 && st->reclaimed == 1 && st->rejected[UPM_REJ_KEEP] == 1 &&
	      st->rejected[UPM_REJ_ACTIVATED] == 1);
	/* evicted feedback only for the confirmed one */
	CHECK(upm_hist_evicted(v, 0, UPM_FILE, 0) == 1);
	/* rejected pages never return to the oldest generation */
	CHECK(upm_page_info(v, pk[1].cookie, &pi) == UPM_OK && pi.gen_age == 1 && !pi.selected);
	CHECK(upm_page_info(v, pk[2].cookie, &pi) == UPM_OK && pi.gen_age == 1);
	/* one-way transitions */
	CHECK(upm_confirm(v, pk[0].cookie) == UPM_E_NOENT);
	CHECK(upm_confirm(v, pk[1].cookie) == UPM_E_STATE);
	CHECK(upm_reject(v, pk[1].cookie, UPM_REJ_KEEP) == UPM_E_STATE);
	CHECK(upm_reject(v, pk[1].cookie, (enum upm_reject_reason)9) == UPM_E_INVAL);
	CHECK(upm_selfcheck(v) == 0);
	upm_destroy(v);
}

static void test_withdraw(void)
{
	struct upm_vec *v = mk(4, 4, 8);
	const struct upm_stats *st = upm_get_stats(v);
	struct upm_obs obs = { .type = UPM_FILE, .eligible = true };
	struct upm_pick pick;
	struct upm_page_info pi;
	struct upm_select_info si;
	uint32_t i;

	CHECK(upm_withdraw(NULL, 11) == UPM_E_INVAL);
	CHECK(upm_withdraw(v, 11) == UPM_E_NOENT);
	for (i = 11; i <= 13; i++)
		CHECK(add_old(v, i, UPM_FILE, 3, 0) == UPM_OK);
	CHECK(upm_withdraw(v, 11) == UPM_E_STATE);
	CHECK(sel(v, 0, &pick, 1, &si) == UPM_OK && pick.cookie == 11);
	CHECK(upm_withdraw(v, 11) == UPM_OK);
	CHECK(upm_withdraw(v, 11) == UPM_E_STATE);
	CHECK(upm_confirm(v, 11) == UPM_E_STATE);
	CHECK(upm_reject(v, 11, UPM_REJ_KEEP) == UPM_E_STATE);
	CHECK(upm_page_info(v, 11, &pi) == UPM_OK && !pi.selected && !pi.eligible &&
	      pi.type == UPM_FILE && pi.seq == 0 && pi.refs == 3 && pi.tier == 2);
	CHECK(upm_tracked(v) == 3 && upm_selected_count(v) == 0);
	CHECK(st->selected == 1 && st->rejected[UPM_REJ_KEEP] == 1 && st->rejected_pages == 1 &&
	      !st->rejected[UPM_REJ_ACTIVATED] && !st->reclaimed && !st->refault_hits);
	CHECK(!upm_hist_evicted(v, 0, UPM_FILE, 2) && !upm_hist_refaulted(v, 0, UPM_FILE, 2));
	/* A fresh observation restores eligibility at the original scan position. */
	for (obs.cookie = 11; obs.cookie <= 13; obs.cookie++)
		CHECK(upm_observe(v, &obs) == UPM_OK);
	CHECK(sel(v, 0, &pick, 1, &si) == UPM_OK && pick.cookie == 11);
	CHECK(upm_withdraw(v, 11) == UPM_OK);
	/* A premature scan cannot nominate the withdrawn page. */
	CHECK(sel(v, 0, &pick, 1, &si) == UPM_OK && pick.cookie == 12 && si.ineligible_pages == 1);
	CHECK(upm_confirm(v, 12) == UPM_OK && upm_withdraw(v, 12) == UPM_E_NOENT);
	CHECK(upm_invalidate(v, 11) == UPM_OK);
	CHECK(add_old(v, 11, UPM_FILE, 3, UPM_F_REFAULT) == UPM_OK && !st->refault_hits);
	CHECK(upm_selfcheck(v) == 0);
	upm_destroy(v);
}

static void test_withdraw_after_aging(void)
{
	struct upm_vec *v = mk(4, 4, 4);
	const struct upm_stats *st = upm_get_stats(v);
	struct upm_page page = {
		.cookie = UINT64_MAX, .type = UPM_ANON, .refs = 3, .nr_pages = 4,
		.flags = EL | UPM_F_SWAPCACHE | UPM_F_WORKINGSET,
	};
	struct upm_pick pick;
	struct upm_select_info si;
	struct upm_page_info before, after;
	uint32_t i;

	CHECK(upm_add(v, &page) == UPM_OK);
	CHECK(upm_age(v, UPM_SWAPPINESS_ANON_ONLY) == UPM_OK);
	CHECK(upm_page_info(v, page.cookie, &before) == UPM_OK && before.workingset);
	CHECK(sel(v, UPM_SWAPPINESS_ANON_ONLY, &pick, 1, &si) == UPM_OK && si.picked == 1);
	for (i = 0; i < 5; i++)
		CHECK(upm_age(v, UPM_SWAPPINESS_ANON_ONLY) == UPM_OK);
	CHECK(upm_min_seq(v, UPM_ANON) > before.seq);
	CHECK(upm_withdraw(v, page.cookie) == UPM_OK);
	CHECK(upm_page_info(v, page.cookie, &after) == UPM_OK);
	CHECK(after.seq == upm_min_seq(v, UPM_ANON) && after.seq <= upm_max_seq(v));
	CHECK(after.type == UPM_ANON && after.refs == before.refs && after.tier == before.tier &&
	      after.workingset && !after.selected && !after.eligible && after.nr_pages == 4);
	CHECK(upm_gen_pages(v, UPM_ANON, after.seq) == 4 && !upm_selected_count(v));
	CHECK(st->selected_pages == 4 && st->rejected_pages == 4 && st->rejected[UPM_REJ_KEEP] == 1 &&
	      !st->rejected[UPM_REJ_ACTIVATED] && !st->reclaimed_pages && !st->refault_hits);
	CHECK(upm_selfcheck(v) == 0);
	upm_destroy(v);
}

static void test_withdraw_tie_replay(void)
{
	struct upm_vec *v = mk(4, 128, 32);
	struct upm_pick first[32] = { 0 }, again[32] = { 0 };
	struct upm_select_info si;
	struct upm_obs obs = { .type = UPM_FILE, .eligible = true };
	uint32_t i;

	for (i = 1; i <= 128; i++) {
		CHECK(add_old(v, i, UPM_FILE, 2, 0) == UPM_OK);
		CHECK(upm_set_cost(v, i, i <= 96 ? 1 : 2) == UPM_OK);
	}
	CHECK(upm_select_seeded(v, 0, 4096, first, 32, &si, 12345) == UPM_OK);
	CHECK(si.picked == 32 && si.tie_size == 96 && si.tie_drawn == 32);
	for (i = 32; i > 0; i--)
		CHECK(upm_withdraw(v, first[i - 1].cookie) == UPM_OK);
	CHECK(!upm_selected_count(v) && upm_gen_pages(v, UPM_FILE, 0) == 128);
	/* Re-observe all entries. Losing the cost on withdrawal would split the tie. */
	for (obs.cookie = 1; obs.cookie <= 128; obs.cookie++)
		CHECK(upm_observe(v, &obs) == UPM_OK);
	CHECK(upm_select_seeded(v, 0, 4096, again, 32, &si, 12345) == UPM_OK);
	CHECK(si.picked == 32 && si.tie_size == 96 && si.tie_drawn == 32);
	for (i = 0; i < 32; i++)
		CHECK(again[i].cookie == first[i].cookie && again[i].tier == first[i].tier);
	/* Newly hot pages must leave the draw even if the same seed is reused. */
	for (i = 0; i < 32; i++)
		CHECK(upm_withdraw(v, again[i].cookie) == UPM_OK);
	for (obs.cookie = 1; obs.cookie <= 128; obs.cookie++) {
		obs.young = obs.cookie <= 64;
		CHECK(upm_observe(v, &obs) == UPM_OK);
	}
	CHECK(upm_select_seeded(v, 0, 4096, again, 32, &si, 12345) == UPM_OK);
	CHECK(si.picked == 32 && !si.tie_drawn && upm_get_stats(v)->young_promoted == 64);
	for (i = 0; i < 32; i++)
		CHECK(again[i].cookie > 64 && again[i].cookie <= 96);
	CHECK(upm_selfcheck(v) == 0);
	upm_destroy(v);
}

static void test_replace_file(void)
{
	enum { base = 8192, words = 131 };
	struct upm_vec *v = mk(4, 140, 4), *copy, *ref = mk(4, 64, 0);
	struct upm_pick old[32] = { 0 }, next[32], expected[32];
	struct upm_stats original;
	struct upm_page_info pi;
	struct upm_select_info si;
	uint64_t cold[words] = { [0] = UINT64_MAX, [128] = UINT64_MAX,
				 [129] = UINT64_MAX, [130] = UINT64_MAX };
	uint32_t i;

	/* Keep a real shadow and a mixture of types, generations and costs. */
	CHECK(add_old(v, base - 1, UPM_FILE, 0, 0) == UPM_OK);
	for (i = 0; i < 128; i++) {
		CHECK(add_old(v, base + i, UPM_FILE, 2, 0) == UPM_OK);
		CHECK(upm_set_cost(v, base + i, i >= 112) == UPM_OK);
		if (i >= 64) {
			CHECK(add_old(ref, base + i, UPM_FILE, 2, 0) == UPM_OK);
			CHECK(upm_set_cost(ref, base + i, i >= 112) == UPM_OK);
		}
	}
	CHECK(add_old(v, 0, UPM_ANON, 1, 0) == UPM_OK);
	CHECK(add_old(v, base + 128, UPM_FILE, 0, UPM_F_ACTIVE) == UPM_OK);
	CHECK(addp(v, base + 129, UPM_FILE, 0, 0) == UPM_OK);
	CHECK(add_old(v, UINT64_MAX, UPM_FILE, 2, 0) == UPM_OK);
	CHECK(upm_set_cost(v, UINT64_MAX, 8) == UPM_OK);
	CHECK(sel(v, 0, old, 1, &si) == UPM_OK && old[0].cookie == base - 1);
	CHECK(upm_confirm(v, base - 1) == UPM_OK);
	CHECK(upm_select_seeded(v, 0, 4096, old, 32, &si, 1234) == UPM_OK && si.picked == 32);
	memcpy(&original, upm_get_stats(v), sizeof(original));

	/* Same seed and tie group replay the armed picks, including all old
	 * cookies. A change in the staged shadow map must not reach v.
	 */
	copy = upm_replace_file(v, old, cold, words, 1234, next, &si);
	CHECK(copy && copy != v && si.status == UPM_OK && si.picked == 32 &&
	      si.scanned == 128 && si.tie_size == 112 && si.tie_drawn == 32);
	if (copy) {
		for (i = 0; i < 32; i++)
			CHECK(next[i].cookie == old[i].cookie);
		CHECK(add_old(copy, base - 1, UPM_FILE, 0, UPM_F_REFAULT) == UPM_OK);
		CHECK(upm_get_stats(copy)->refault_hits == 1);
		CHECK(upm_confirm(copy, next[0].cookie) == UPM_OK);
		CHECK(upm_selfcheck(copy) == 0);
		upm_destroy(copy);
	}
	CHECK(upm_page_info(v, base - 1, &pi) == UPM_E_NOENT);
	CHECK(upm_page_info(v, UINT64_MAX, &pi) == UPM_OK && pi.eligible);
	for (i = 0; i < 32; i++)
		CHECK(upm_page_info(v, old[i].cookie, &pi) == UPM_OK && pi.selected && pi.eligible);
	CHECK(!memcmp(&original, upm_get_stats(v), sizeof(original)) && upm_selfcheck(v) == 0);

	/* Narrow to the upper half. Compare against the seeded selector on
	 * exactly those 64 original candidates with the same costs and refs.
	 */
	cold[128] = 0;
	CHECK(upm_select_seeded(ref, 0, 4096, expected, 32, &si, 4321) == UPM_OK);
	copy = upm_replace_file(v, old, cold, words, 4321, next, &si);
	CHECK(copy && si.type == UPM_FILE && si.scanned == 64 && si.picked == 32 &&
	      si.tie_size == 48 && si.tie_drawn == 32);
	if (copy) {
		const struct upm_stats *st = upm_get_stats(copy);

		CHECK(st->observed == original.observed && st->aged == original.aged &&
		      st->refault_hits == original.refault_hits && st->reclaimed == original.reclaimed &&
		      st->young_promoted == original.young_promoted && st->ineligible_moves == original.ineligible_moves);
		CHECK(st->selected == original.selected + 32 && st->rejected[UPM_REJ_KEEP] == 32 &&
		      st->rejected_pages == 32 && upm_selected_count(copy) == 32);
		CHECK(upm_min_seq(copy, UPM_FILE) == upm_min_seq(v, UPM_FILE) &&
		      upm_max_seq(copy) == upm_max_seq(v));
		CHECK(upm_page_info(copy, 0, &pi) == UPM_OK && pi.type == UPM_ANON && pi.eligible);
		CHECK(upm_page_info(copy, UINT64_MAX, &pi) == UPM_OK && !pi.eligible);
		CHECK(upm_page_info(copy, base + 129, &pi) == UPM_OK && !pi.eligible);
		for (i = 0; i < 64; i++)
			CHECK(upm_page_info(copy, base + i, &pi) == UPM_OK && !pi.selected &&
			      !pi.eligible && pi.refs == 2 && pi.tier == 1 && pi.seq == 0);
		for (i = 0; i < 32; i++)
			CHECK(next[i].cookie == expected[i].cookie && next[i].seq == old[0].seq &&
			      next[i].tier == 1 && next[i].type == UPM_FILE && next[i].nr_pages == 1);
		CHECK(!memcmp(&original, upm_get_stats(v), sizeof(original)) && upm_selfcheck(v) == 0);
		upm_destroy(v);
		v = NULL;
		/* Adopted storage survives destruction of the original. */
		CHECK(add_old(copy, base - 1, UPM_FILE, 0, UPM_F_REFAULT) == UPM_OK);
		CHECK(st->refault_hits == 1);
		for (i = 0; i < 32; i++)
			CHECK(upm_confirm(copy, next[i].cookie) == UPM_OK);
		CHECK(!upm_selected_count(copy) && upm_selfcheck(copy) == 0);
		upm_destroy(copy);
	}
	upm_destroy(v);
	upm_destroy(ref);
}

static void test_replace_file_bounds(void)
{
	struct upm_vec *v = mk(4, 64, 0);
	struct upm_pick old[32] = { 0 }, bad[32], next[32], sentinel[32];
	struct upm_select_info si;
	struct upm_stats original;
	uint64_t cold = UINT64_MAX;
	uint32_t i;

	CHECK(!upm_replace_file(NULL, old, &cold, 1, 42, next, &si) && si.status == UPM_E_INVAL);
	CHECK(!upm_replace_file(v, old, &cold, 1, 42, next, &si) && si.status == UPM_E_STATE);
	for (i = 0; i < 64; i++)
		CHECK(add_old(v, i, UPM_FILE, 0, i < 32 ? 0 : UPM_F_ACTIVE) == UPM_OK);
	CHECK(upm_select_seeded(v, 0, 4096, old, 32, &si, 42) == UPM_OK && si.picked == 32);
	CHECK(upm_min_seq(v, UPM_FILE) > old[0].seq);
	memcpy(&original, upm_get_stats(v), sizeof(original));
	memset(sentinel, 0xa5, sizeof(sentinel));
	memcpy(next, sentinel, sizeof(next));
	CHECK(!upm_replace_file(v, old, &cold, 0, 42, next, &si) && si.status == UPM_E_INVAL);
	CHECK(!upm_replace_file(v, old, NULL, 1, 42, next, &si) && si.status == UPM_E_INVAL);
	CHECK(!upm_replace_file(v, old, &cold, 1, 42, old, &si) && si.status == UPM_E_INVAL);
	memcpy(bad, old, sizeof(bad));
	bad[31] = old[0];
	CHECK(!upm_replace_file(v, bad, &cold, 1, 42, next, &si) && si.status == UPM_E_STATE);
	bad[31] = old[31];
	bad[31].seq++;
	CHECK(!upm_replace_file(v, bad, &cold, 1, 42, next, &si) && si.status == UPM_E_STATE);
	bad[31] = old[31];
	bad[31].cookie = UINT64_MAX;
	CHECK(!upm_replace_file(v, bad, &cold, 1, 42, next, &si) && si.status == UPM_E_STATE);
	bad[31] = old[31];
	bad[31].type = UPM_ANON;
	CHECK(!upm_replace_file(v, bad, &cold, 1, 42, next, &si) && si.status == UPM_E_STATE);
	/* Even though min_seq moved, never borrow from the 32 younger pages. */
	cold &= ~UINT64_C(1);
	CHECK(!upm_replace_file(v, old, &cold, 1, 42, next, &si) &&
	      si.status == UPM_NO_CANDIDATE && si.scanned == 31 && !si.picked);
	cold = 0;
	CHECK(!upm_replace_file(v, old, &cold, 1, 42, next, &si) &&
	      si.status == UPM_NO_CANDIDATE && !si.scanned && !si.picked);
	CHECK(!memcmp(next, sentinel, sizeof(next)));
	cold = UINT64_MAX;
	struct upm_vec *copy = upm_replace_file(v, old, &cold, 1, 42, next, &si);
	CHECK(copy && si.scanned == 32 && si.picked == 32 && !si.tie_size && !si.tie_drawn);
	if (copy) {
		for (i = 0; i < 32; i++)
			CHECK(next[i].seq == old[0].seq && next[i].cookie == old[i].cookie);
		CHECK(upm_selfcheck(copy) == 0);
		upm_destroy(copy);
	}
	CHECK(upm_selected_count(v) == 32 && !memcmp(&original, upm_get_stats(v), sizeof(original)));
	CHECK(upm_selfcheck(v) == 0);
	upm_destroy(v);
}

static void test_replace_file_suffix(void)
{
	enum { base = 8192, pages = 256, words = (base + pages) / 64 };
	struct upm_vec *v = mk(4, pages, 128);
	struct upm_pick old[128] = { 0 }, next[96], expected[32];
	struct upm_select_info si[3], draw;
	struct upm_stats original;
	struct upm_page_info pi;
	bool prefix[pages] = { false };
	uint32_t b, half, i, low = 0;

	for (i = 0; i < pages; i++)
		CHECK(add_old(v, base + i, UPM_FILE, 0, 0) == UPM_OK);
	for (b = 0; b < 4; b++) {
		CHECK(upm_select_seeded(v, 0, UPM_MAX_BATCH, old + b * 32, 32,
					&draw, 12345 + b) == UPM_OK);
		CHECK(draw.scanned == pages - b * 32 && draw.picked == 32);
		CHECK(upm_min_seq(v, UPM_FILE) == 0);
	}
	CHECK(upm_gen_pages(v, UPM_FILE, 0) == 128 && upm_selected_count(v) == 128);
	for (i = 0; i < 32; i++) {
		uint64_t index = old[i].cookie - base;

		CHECK(index < pages && !prefix[index]);
		if (index >= pages)
			continue;
		prefix[index] = true;
		low += index < 128;
		CHECK(upm_confirm(v, old[i].cookie) == UPM_OK);
	}
	CHECK(low == 16 && upm_tracked(v) == 224 && upm_selected_count(v) == 96);
	CHECK(upm_gen_pages(v, UPM_FILE, 0) == 128 && upm_min_seq(v, UPM_FILE) == 0);
	CHECK(upm_hist_evicted(v, 0, UPM_FILE, 0) == 32);
	memcpy(&original, upm_get_stats(v), sizeof(original));
	for (half = 0; half < 2; half++) {
		struct upm_vec *ref = mk(4, 128, 0), *copy;
		uint64_t cold[words] = { 0 };
		bool seen[pages] = { false };

		/* Build an independent replay pool after dropping the settled
		 * prefix and all 128 slots of the newly hot half.
		 */
		for (i = half * 128; i < (half + 1) * 128; i++) {
			if (prefix[i])
				continue;
			cold[(base + i) / 64] |= UINT64_C(1) << (i % 64);
			CHECK(add_old(ref, base + i, UPM_FILE, 0, 0) == UPM_OK);
		}
		CHECK(upm_tracked(ref) == 112);
		copy = upm_replace_file_run(v, old + 32, 3, cold, words, 12349, next, si);
		CHECK(copy && upm_selected_count(copy) == 96 && upm_tracked(copy) == 224);
		if (!copy) {
			upm_destroy(ref);
			continue;
		}
		for (b = 0; b < 3; b++) {
			CHECK(upm_select_seeded(ref, 0, UPM_MAX_BATCH, expected, 32,
						&draw, 12349 + b) == UPM_OK);
			CHECK(si[b].status == UPM_OK && si[b].type == UPM_FILE && si[b].picked == 32 &&
			      si[b].scanned == 112 - b * 32 && si[b].tie_size == si[b].scanned &&
			      si[b].tie_drawn == 32 && !si[b].sorted);
			for (i = 0; i < 32; i++) {
				struct upm_pick *p = &next[32 * b + i];
				uint64_t index = p->cookie - base;

				CHECK(p->cookie == expected[i].cookie && p->seq == 0 && p->type == UPM_FILE);
				CHECK(index < pages && index / 128 == half && !seen[index] && !prefix[index]);
				if (index < pages)
					seen[index] = true;
			}
		}
		CHECK(!upm_min_seq(copy, UPM_FILE) && upm_max_seq(copy) == upm_max_seq(v));
		CHECK(upm_gen_pages(copy, UPM_FILE, 0) == 128 && upm_hist_evicted(copy, 0, UPM_FILE, 0) == 32);
		CHECK(upm_get_stats(copy)->rejected[UPM_REJ_KEEP] == 96 &&
		      upm_get_stats(copy)->reclaimed_pages == 32 && !upm_get_stats(copy)->observed);
		for (i = 0; i < 32; i++)
			CHECK(upm_page_info(copy, old[i].cookie, &pi) == UPM_E_NOENT);
		for (i = 0; i < 96; i++)
			CHECK(upm_confirm(copy, next[i].cookie) == UPM_OK);
		CHECK(upm_hist_evicted(copy, 0, UPM_FILE, 0) == 128 && upm_selfcheck(copy) == 0);
		CHECK(add_old(copy, old[0].cookie, UPM_FILE, 0, UPM_F_REFAULT) == UPM_OK);
		CHECK(upm_get_stats(copy)->refault_hits == 1);
		upm_destroy(copy);
		upm_destroy(ref);
	}
	CHECK(!memcmp(&original, upm_get_stats(v), sizeof(original)) && upm_selfcheck(v) == 0);
	CHECK(upm_hist_evicted(v, 0, UPM_FILE, 0) == 32 && upm_selected_count(v) == 96);
	upm_destroy(v);
}

static void test_replace_file_run_errors(void)
{
	struct upm_vec *v = mk(4, 128, 0), *copy;
	struct upm_pick old[128] = { 0 }, bad[129], next[128], sentinel[128];
	struct upm_select_info si[4];
	struct upm_stats original;
	uint64_t cold[2] = { UINT64_MAX, UINT64_MAX };
	uint32_t i;

	for (i = 0; i < 128; i++)
		CHECK(add_old(v, i, UPM_FILE, 0, 0) == UPM_OK);
	for (i = 0; i < 4; i++)
		CHECK(upm_select_seeded(v, 0, UPM_MAX_BATCH, old + 32 * i, 32, si, i) == UPM_OK);
	memcpy(&original, upm_get_stats(v), sizeof(original));
	memset(sentinel, 0xa5, sizeof(sentinel));
	memcpy(next, sentinel, sizeof(next));
	CHECK(!upm_replace_file_run(v, old, 0, cold, 2, 0, next, si) && si->status == UPM_E_INVAL);
	CHECK(!upm_replace_file_run(v, old, 5, cold, 2, 0, next, si) && si->status == UPM_E_INVAL);
	CHECK(!upm_replace_file_run(v, old, UINT32_MAX, cold, 2, 0, next, si) && si->status == UPM_E_INVAL);
	CHECK(!upm_replace_file_run(v, old, 3, cold, 2, 0, next, si) && si->status == UPM_E_STATE);
	memcpy(bad, old, sizeof(old));
	CHECK(!upm_replace_file_run(v, bad, 4, cold, 2, 0, bad + 1, si) && si->status == UPM_E_INVAL);
	bad[127] = bad[0];
	CHECK(!upm_replace_file_run(v, bad, 4, cold, 2, 0, next, si) && si->status == UPM_E_STATE);
	bad[127] = old[127];
	bad[127].nr_pages = 2;
	CHECK(!upm_replace_file_run(v, bad, 4, cold, 2, 0, next, si) && si->status == UPM_E_STATE);
	/* Even one missing page in the last batch cannot publish a partial run. */
	cold[1] >>= 1;
	CHECK(!upm_replace_file_run(v, old, 4, cold, 2, 0, next, si));
	CHECK(si->status == UPM_NO_CANDIDATE && si->scanned == 127 && !si->picked);
	CHECK(!memcmp(&original, upm_get_stats(v), sizeof(original)) && upm_selected_count(v) == 128);
	CHECK(upm_confirm(v, old[0].cookie) == UPM_OK);
	CHECK(!upm_replace_file_run(v, old, 4, cold, 2, 0, next, si) && si->status == UPM_E_STATE);
	CHECK(!memcmp(next, sentinel, sizeof(next)) && upm_selfcheck(v) == 0);
	/* Settling two full batches leaves an exact-fit suffix even though
	 * min_seq advanced at the fourth draw. The last group is not a tie.
	 */
	for (i = 1; i < 64; i++)
		CHECK(upm_confirm(v, old[i].cookie) == UPM_OK);
	cold[1] = UINT64_MAX;
	for (i = 0; i < 64; i++)
		cold[old[i].cookie / 64] &= ~(UINT64_C(1) << (old[i].cookie % 64));
	CHECK(upm_min_seq(v, UPM_FILE) > old[64].seq);
	copy = upm_replace_file_run(v, old + 64, 2, cold, 2, 2, next, si);
	CHECK(copy && si[0].scanned == 64 && si[1].scanned == 32 && !si[1].tie_drawn);
	if (copy) {
		for (i = 0; i < 64; i++)
			CHECK(next[i].cookie == old[64 + i].cookie && next[i].seq == old[64 + i].seq);
		CHECK(upm_selected_count(copy) == 64 && upm_selfcheck(copy) == 0);
		upm_destroy(copy);
	}
	upm_destroy(v);

	/* Two valid batches can span generations when the first emptied its
	 * generation. A replacement must never mix them into one pool.
	 */
	memcpy(next, sentinel, sizeof(next));
	cold[0] = UINT64_MAX;
	v = mk(4, 64, 0);
	for (i = 0; i < 64; i++)
		CHECK(add_old(v, i, UPM_FILE, 0, i < 32 ? 0 : UPM_F_WORKINGSET) == UPM_OK);
	for (i = 0; i < 2; i++)
		CHECK(upm_select_seeded(v, 0, UPM_MAX_BATCH, old + 32 * i, 32, si, i) == UPM_OK);
	CHECK(old[0].seq == 0 && old[32].seq == 1 && upm_selected_count(v) == 64);
	CHECK(!upm_replace_file_run(v, old, 2, cold, 1, 0, next, si) && si->status == UPM_E_STATE);
	CHECK(!memcmp(next, sentinel, sizeof(next)) && upm_selected_count(v) == 64 && upm_selfcheck(v) == 0);
	upm_destroy(v);
}

static void test_replace_file_run_window(void)
{
	struct upm_vec *v = mk(4, UPM_MAX_BATCH + 1, 0), *copy;
	struct upm_pick old[128] = { 0 }, next[128];
	struct upm_select_info si[4], draw[4];
	uint64_t cold[UPM_MAX_BATCH / 64 + 1];
	uint32_t i;

	memset(cold, 0xff, sizeof(cold));
	for (i = 1; i <= UPM_MAX_BATCH; i++)
		CHECK(add_old(v, i, UPM_FILE, 1, 0) == UPM_OK);
	/* The best candidate is just beyond the first scan window. */
	CHECK(add_old(v, 0, UPM_FILE, 0, 0) == UPM_OK);
	for (i = 0; i < 4; i++)
		CHECK(upm_select_seeded(v, 0, UPM_MAX_BATCH, old + 32 * i, 32,
					&draw[i], UINT64_MAX + i) == UPM_OK);
	CHECK(old[32].cookie == 0 && draw[0].scanned == UPM_MAX_BATCH);
	copy = upm_replace_file_run(v, old, 4, cold, UPM_MAX_BATCH / 64 + 1, UINT64_MAX, next, si);
	CHECK(copy && upm_selected_count(copy) == 128);
	if (copy) {
		for (i = 0; i < 4; i++)
			CHECK(si[i].status == UPM_OK && si[i].scanned == draw[i].scanned &&
			      si[i].tie_size == draw[i].tie_size && si[i].tie_drawn == draw[i].tie_drawn);
		for (i = 0; i < 128; i++)
			CHECK(next[i].cookie == old[i].cookie);
		CHECK(upm_selfcheck(copy) == 0);
		upm_destroy(copy);
	}
	upm_destroy(v);
}

static void test_replace_file_trim(void)
{
	static const uint32_t pools[] = { 0, 1, 31, 32, 33, 63, 64, 65 };
	struct upm_vec *v = mk(4, 66, 128);
	struct upm_pick old[64] = { 0 }, next[64], sentinel[64], expected[64];
	struct upm_select_info si[2], draw;
	struct upm_stats original;
	uint32_t i, b, c;

	/* A previously confirmed page leaves a real shadow. The old two
	 * batches take slots 0..63, leaving one spare candidate in this gen.
	 */
	CHECK(add_old(v, 100, UPM_FILE, 0, 0) == UPM_OK);
	for (i = 0; i < 65; i++)
		CHECK(add_old(v, i, UPM_FILE, 2, 0) == UPM_OK);
	CHECK(sel(v, 0, old, 1, &draw) == UPM_OK && old[0].cookie == 100);
	CHECK(upm_confirm(v, 100) == UPM_OK);
	for (b = 0; b < 2; b++)
		CHECK(sel(v, 0, old + b * 32, 32, &draw) == UPM_OK && draw.picked == 32);
	CHECK(old[63].cookie == 63 && upm_selected_count(v) == 64);
	memcpy(&original, upm_get_stats(v), sizeof(original));
	memset(sentinel, 0xa5, sizeof(sentinel));
	for (c = 0; c < sizeof(pools) / sizeof(pools[0]); c++) {
		uint32_t n = pools[c], total = n < 64 ? n : 64;
		uint64_t cold[2] = { 0 };
		struct upm_vec *copy, *ref;
		const struct upm_stats *st;

		for (i = 0; i < n; i++)
			cold[i / 64] |= UINT64_C(1) << (i % 64);
		memcpy(next, sentinel, sizeof(next));
		if (n < 64) {
			CHECK(!upm_replace_file_run(v, old, 2, cold, 2, 11, next, si));
			CHECK(si->status == UPM_NO_CANDIDATE && !memcmp(next, sentinel, sizeof(next)));
		}
		copy = upm_replace_file_trim(v, old, 2, cold, 2, 11, next, si);
		if (n <= 32) {
			CHECK(!copy && si->status == UPM_NO_CANDIDATE && si->scanned == n && !si->picked);
			CHECK(!memcmp(next, sentinel, sizeof(next)));
			continue;
		}
		CHECK(copy && si[0].picked == 32 && si[1].picked == total - 32);
		if (!copy)
			continue;
		if (total < 64)
			CHECK(!memcmp(next + total, sentinel + total, (64 - total) * sizeof(*next)));
		ref = mk(4, n, 0);
		for (i = 0; i < n; i++)
			CHECK(add_old(ref, i, UPM_FILE, 2, 0) == UPM_OK);
		/* The final draw takes every remaining candidate for n <= 64.
		 * At 65 the last 32 of 33 must use the second seed.
		 */
		for (b = 0; b < 2; b++) {
			CHECK(upm_select_seeded(ref, 0, UPM_MAX_BATCH, expected, 32, &draw, 11 + b) == UPM_OK);
			CHECK(si[b].status == UPM_OK && si[b].scanned == n - 32 * b &&
			      si[b].picked == draw.picked && si[b].tie_size == draw.tie_size &&
			      si[b].tie_drawn == draw.tie_drawn);
			for (i = 0; i < draw.picked; i++)
				CHECK(next[32 * b + i].cookie == expected[i].cookie);
		}
		upm_destroy(ref);
		st = upm_get_stats(copy);
		CHECK(upm_selected_count(copy) == total && upm_tracked(copy) == 65);
		CHECK(st->selected_pages == original.selected_pages + total &&
		      st->rejected[UPM_REJ_KEEP] == 64 && st->rejected_pages == 64 &&
		      st->reclaimed_pages == 1 && !st->refault_hits && !st->observed && !st->aged);
		if (n == 63) {
			struct upm_page_info pi;

			CHECK(si[1].picked == 31 && !si[1].tie_drawn);
			CHECK(upm_page_info(copy, 63, &pi) == UPM_OK && !pi.selected && !pi.eligible &&
			      pi.seq == 0 && pi.refs == 2 && pi.tier == 1);
			/* A trimmed live vector cannot masquerade as two full inputs. */
			CHECK(!upm_replace_file_trim(copy, next, 2, cold, 2, 13, expected, si) &&
			      si->status == UPM_E_STATE);
			CHECK(upm_invalidate(copy, 63) == UPM_OK);
			CHECK(add_old(copy, 63, UPM_FILE, 2, UPM_F_REFAULT) == UPM_OK && !st->refault_hits);
		}
		for (i = 0; i < total; i++)
			CHECK(upm_confirm(copy, next[i].cookie) == UPM_OK);
		CHECK(!upm_selected_count(copy) && upm_hist_evicted(copy, 0, UPM_FILE, 1) == total);
		CHECK(add_old(copy, 100, UPM_FILE, 0, UPM_F_REFAULT) == UPM_OK && st->refault_hits == 1);
		CHECK(upm_selfcheck(copy) == 0);
		upm_destroy(copy);
	}
	CHECK(!memcmp(&original, upm_get_stats(v), sizeof(original)) && upm_selected_count(v) == 64);
	CHECK(upm_selfcheck(v) == 0);
	upm_destroy(v);
}

/* For every legal suffix length, one candidate in the final batch is
 * sufficient. Settled prefix slots are absent from the supplied bitmap.
 */
static void test_trim_last_page(void)
{
	struct upm_vec *v = mk(4, 128, 0), *copy;
	struct upm_pick old[128] = { 0 }, next[128];
	struct upm_select_info si[4];
	uint32_t b, i;

	for (i = 0; i < 128; i++)
		CHECK(add_old(v, i, UPM_FILE, 0, 0) == UPM_OK);
	for (b = 0; b < 4; b++)
		CHECK(sel(v, 0, old + 32 * b, 32, si) == UPM_OK && si->picked == 32);
	for (b = 4; b; b--) {
		uint32_t offset = (4 - b) * 32;
		uint64_t cold[2] = { 0 };

		for (i = offset; i < 96; i++)
			cold[i / 64] |= UINT64_C(1) << (i % 64);
		CHECK(!upm_replace_file_trim(v, old + offset, b, cold, 2, 71, next, si));
		CHECK(si->status == UPM_NO_CANDIDATE && si->scanned == (b - 1) * 32);
		cold[1] |= UINT64_C(1) << 32;
		copy = upm_replace_file_trim(v, old + offset, b, cold, 2, 71, next, si);
		CHECK(copy && upm_selected_count(copy) == (b - 1) * 32 + 1);
		if (copy) {
			for (i = 0; i < b; i++)
				CHECK(si[i].picked == (i == b - 1 ? 1U : 32U));
			CHECK(upm_selfcheck(copy) == 0);
			upm_destroy(copy);
		}
		for (i = offset; i < offset + 32; i++)
			CHECK(upm_confirm(v, old[i].cookie) == UPM_OK);
	}
	CHECK(!upm_selected_count(v) && upm_selfcheck(v) == 0);
	upm_destroy(v);
}

/* Replay a run after two claims and two disjoint observation intervals.
 * Only the daemon can certify which slots were excluded for young PTEs.
 */
static void test_replace_file_cooled(void)
{
	enum { base = 8192, words = (base + 256) / 64 };
	struct upm_vec *v = mk(4, 256, 128), *stage, *trim, *copy;
	struct upm_pick old[128] = { 0 }, first[96], ordinary[64], next[64], spare;
	struct upm_select_info si[4];
	struct upm_page_info pi;
	uint64_t cold[words] = { [130] = UINT64_MAX, [131] = UINT64_MAX };
	uint64_t cooled[words] = { 0 };
	uint32_t i;

	for (i = base; i < base + 256; i++)
		CHECK(add_old(v, i, UPM_FILE, 0, 0) == UPM_OK);
	for (i = 0; i < 4; i++)
		CHECK(upm_select_seeded(v, 0, UPM_MAX_BATCH, old + 32 * i, 32, si, 15 + i) == UPM_OK);
	for (i = 0; i < 32; i++) {
		uint64_t slot = old[i].cookie;

		CHECK(upm_confirm(v, slot) == UPM_OK);
		cold[slot / 64] &= ~(UINT64_C(1) << (slot % 64));
	}
	stage = upm_replace_file_run(v, old + 32, 3, cold, words, 19, first, si);
	upm_destroy(v);
	CHECK(stage && si[0].scanned == 108);
	if (!stage)
		return;
	/* The first 128 slots cooled. Slots 128..143 are now hot. */
	cold[128] = cold[129] = UINT64_MAX;
	cold[130] &= ~UINT64_C(0xffff);
	for (i = 0; i < 32; i++) {
		uint64_t a = old[i].cookie, b = first[i].cookie;

		CHECK(upm_confirm(stage, b) == UPM_OK);
		cold[a / 64] &= ~(UINT64_C(1) << (a % 64));
		cold[b / 64] &= ~(UINT64_C(1) << (b % 64));
	}
	cooled[128] = cold[128];
	cooled[129] = cold[129];
	trim = upm_replace_file_trim(stage, first + 32, 2, cold, words, 22, ordinary, si);
	CHECK(trim && si[0].scanned == 63 && si[1].picked == 31);
	copy = upm_replace_file_cooled(stage, first + 32, 2, cold, cooled, words, 22, next, si);
	CHECK(copy && si[0].scanned == 63 && si[0].picked == 32 && si[0].tie_size == 63 &&
	      si[1].scanned == 31 && si[1].picked == 32 && si[1].tie_size == 116 && si[1].tie_drawn == 1);
	if (copy && trim) {
		const struct upm_stats *st = upm_get_stats(copy);

		for (i = 0; i < 63; i++)
			CHECK(next[i].cookie == ordinary[i].cookie);
		/* Independent SplitMix64 replay of the 116-way tie at seed 23. */
		CHECK(next[63].cookie == base + 24 && next[63].seq == 0);
		for (i = base; i < base + 128; i++) {
			if (!(cooled[i / 64] & (UINT64_C(1) << (i % 64))))
				continue;
			CHECK(upm_page_info(copy, i, &pi) == UPM_OK && pi.eligible == (i == base + 24) &&
			      pi.selected == pi.eligible && !pi.refs && !pi.tier);
			CHECK(upm_page_info(stage, i, &pi) == UPM_OK && !pi.selected && !pi.eligible);
		}
		CHECK(st->rejected[UPM_REJ_KEEP] == 160 && st->selected == 288 && st->reclaimed == 64 &&
		      !st->aged && !st->observed && !st->refault_hits && upm_selected_count(copy) == 64);
		for (i = 0; i < 64; i++)
			CHECK(upm_confirm(copy, next[i].cookie) == UPM_OK);
		CHECK(upm_hist_evicted(copy, 0, UPM_FILE, 0) == 128 && upm_selfcheck(copy) == 0);
		CHECK(add_old(copy, old[0].cookie, UPM_FILE, 0, UPM_F_REFAULT) == UPM_OK &&
		      st->refault_hits == 1);
	}
	upm_destroy(copy);
	/* Guest workload: stop touching offsets 0..15 only. Offset 5 was
	 * already reclaimed by the prefix. Of 116 previously young slots,
	 * precisely 15 now pass the independent cold probe.
	 */
	cold[128] &= UINT64_C(0xffff);
	cold[129] = 0;
	CHECK(cold[128] == UINT64_C(0xffdf));
	copy = upm_replace_file_cooled(stage, first + 32, 2, cold, cooled, words, 22, next, si);
	CHECK(copy && si[0].scanned == 63 && si[1].scanned == 31 && si[1].picked == 32 &&
	      si[1].tie_size == 15 && si[1].tie_drawn == 1 && next[63].cookie == base + 1);
	if (copy && trim) {
		for (i = 0; i < 63; i++)
			CHECK(next[i].cookie == ordinary[i].cookie);
		CHECK(upm_page_info(copy, base + 1, &pi) == UPM_OK && pi.eligible && pi.selected);
		CHECK(upm_page_info(copy, base + 24, &pi) == UPM_OK && !pi.eligible && !pi.selected);
		CHECK(upm_page_info(copy, base + 5, &pi) == UPM_E_NOENT);
		CHECK(upm_selfcheck(copy) == 0);
	}
	upm_destroy(copy);
	/* With exactly one hole, seed 23 fills the command as before. Seed
	 * 24 draws from the other 14 eligible cookies in canonical order.
	 */
	CHECK(!upm_replace_file_spare(stage, first + 32, 2, cold, cooled, words, 22,
				      next, si, NULL) && si->status == UPM_E_INVAL);
	CHECK(!upm_replace_file_spare(stage, first + 32, 2, cold, cooled, words, 22,
				      next, si, next + 63) && si->status == UPM_E_INVAL);
	CHECK(!upm_replace_file_spare(stage, first + 32, 2, cold, cooled, words, 22,
				      next, si, first + 33) && si->status == UPM_E_INVAL);
	copy = upm_replace_file_spare(stage, first + 32, 2, cold, cooled, words, 22,
				       next, si, &spare);
	CHECK(copy && spare.nr_pages == 1 && spare.cookie == base + 12 && !spare.seq &&
	      spare.type == UPM_FILE && !spare.tier);
	if (copy) {
		CHECK(si[1].picked == 32 && si[1].tie_size == 15 && si[1].tie_drawn == 1);
		CHECK(next[63].cookie == base + 1 && upm_selected_count(copy) == 65);
		for (i = 0; i < 63; i++)
			CHECK(next[i].cookie == ordinary[i].cookie && next[i].cookie != spare.cookie);
		CHECK(upm_page_info(copy, spare.cookie, &pi) == UPM_OK && pi.selected && pi.eligible);
		CHECK(upm_page_info(stage, spare.cookie, &pi) == UPM_OK && !pi.selected && !pi.eligible);
		CHECK(!upm_selfcheck(copy) && upm_get_stats(copy)->selected == 289);
		CHECK(!upm_withdraw(copy, spare.cookie) && upm_selected_count(copy) == 64);
		CHECK(!upm_page_info(copy, spare.cookie, &pi) && !pi.selected && !pi.eligible);
		for (i = 0; i < 64; i++)
			CHECK(!upm_confirm(copy, next[i].cookie));
		CHECK(!upm_selected_count(copy) && !upm_selfcheck(copy));
	}
	upm_destroy(copy);
	/* Two ordinary holes still fill two primaries. No spare is staged. */
	uint64_t saved = cold[131];

	cold[131] &= saved - 1;
	copy = upm_replace_file_spare(stage, first + 32, 2, cold, cooled, words, 22,
				       next, si, &spare);
	CHECK(copy && si[0].scanned == 62 && si[1].picked == 32 && !spare.nr_pages &&
	      upm_selected_count(copy) == 64 && !upm_selfcheck(copy));
	upm_destroy(copy);
	cold[131] = saved;
	/* Slot 2 was nominated in the initial run but superseded before
	 * claim. A later observation can admit it, unlike a consumed slot.
	 */
	for (i = 32; i < 128 && old[i].cookie != base + 2; i++)
		;
	CHECK(i < 128);
	cooled[128] = UINT64_C(1) << 2;
	copy = upm_replace_file_cooled(stage, first + 32, 2, cold, cooled, words, 22, next, si);
	CHECK(copy && si[1].picked == 32 && !si[1].tie_drawn && next[63].cookie == base + 2);
	upm_destroy(copy);
	spare.nr_pages = 1;
	copy = upm_replace_file_spare(stage, first + 32, 2, cold, cooled, words, 22,
				       next, si, &spare);
	CHECK(copy && !spare.nr_pages && !spare.cookie && next[63].cookie == base + 2 &&
	      si[1].picked == 32 && upm_selected_count(copy) == 64 && !upm_selfcheck(copy));
	upm_destroy(copy);
	upm_destroy(trim);
	CHECK(upm_selected_count(stage) == 64 && upm_hist_evicted(stage, 0, UPM_FILE, 0) == 64 &&
	      upm_selfcheck(stage) == 0);
	upm_destroy(stage);
}

static void test_cooled_bounds(void)
{
	struct upm_vec *v = mk(4, 128, 0), *ref = mk(4, 64, 0), *copy;
	struct upm_pick old[64] = { 0 }, next[64], expected[32];
	struct upm_select_info si[2], draw;
	struct upm_page_info pi;
	uint64_t cold[2] = { UINT64_MAX, UINT64_MAX }, cooled[2] = { UINT64_MAX, UINT64_MAX };
	uint32_t i;

	/* The extra pool outranks every original pick on refs, but may only
	 * fill a shortfall. Put a cost boundary inside the extra pool.
	 */
	for (i = 0; i < 64; i++)
		CHECK(add_old(v, i, UPM_FILE, 3, 0) == UPM_OK);
	for (i = 64; i < 128; i++) {
		uint32_t cost = (i > 64) + (i == 127);

		CHECK(addp(v, i, UPM_FILE, 0, 0) == UPM_OK && upm_set_cost(v, i, cost) == UPM_OK);
		CHECK(add_old(ref, i, UPM_FILE, 0, 0) == UPM_OK && upm_set_cost(ref, i, cost) == UPM_OK);
	}
	for (i = 0; i < 2; i++)
		CHECK(sel(v, 0, old + 32 * i, 32, si) == UPM_OK && si->picked == 32);
	CHECK(!upm_replace_file_cooled(v, old, 2, cold, NULL, 2, 51, next, si) && si->status == UPM_E_INVAL);
	copy = upm_replace_file_cooled(v, old, 2, cold, cooled, 2, 51, next, si);
	CHECK(copy && si[0].scanned == 64 && si[1].picked == 32 && !si[1].tie_drawn);
	if (copy) {
		for (i = 0; i < 64; i++)
			CHECK(next[i].cookie < 64);
		CHECK(upm_page_info(copy, 64, &pi) == UPM_OK && !pi.eligible && !pi.selected);
		upm_destroy(copy);
	}
	cold[0] = UINT32_MAX;
	next[0].cookie = 999;
	CHECK(!upm_replace_file_cooled(v, old, 2, cold, cooled, 2, 51, next, si));
	CHECK(si->status == UPM_NO_CANDIDATE && si->scanned == 32 && !si->picked && next[0].cookie == 999);
	cold[0] |= UINT64_C(1) << 32;
	CHECK(upm_select_seeded(ref, 0, UPM_MAX_BATCH, expected, 31, &draw, 52) == UPM_OK);
	copy = upm_replace_file_cooled(v, old, 2, cold, cooled, 2, 51, next, si);
	CHECK(copy && si[0].scanned == 33 && si[1].scanned == 1 && si[1].picked == 32 &&
	      si[1].tie_size == 62 && si[1].tie_drawn == 30);
	if (copy) {
		for (i = 0; i < 33; i++)
			CHECK(next[i].cookie < 33);
		for (i = 0; i < 31; i++)
			CHECK(next[33 + i].cookie == expected[i].cookie);
		CHECK(upm_selfcheck(copy) == 0);
		upm_destroy(copy);
	}
	cooled[1] = 3;
	next[35].cookie = 999;
	copy = upm_replace_file_cooled(v, old, 2, cold, cooled, 2, 51, next, si);
	CHECK(copy && si[1].picked == 3 && !si[1].tie_drawn && next[33].cookie == 64 &&
	      next[34].cookie == 65 && next[35].cookie == 999 && upm_selected_count(copy) == 35);
	upm_destroy(copy);
	CHECK(upm_selected_count(v) == 64 && !upm_get_stats(v)->rejected_pages && !upm_selfcheck(v));
	upm_destroy(v);
	upm_destroy(ref);
}

static void test_cooled_guards(void)
{
	struct upm_vec *v = mk(4, 256, 256), *copy;
	struct upm_pick old[32] = { 0 }, next[32];
	struct upm_select_info si;
	uint64_t cold = UINT64_MAX ^ UINT64_C(0xf0000000), cooled = UINT64_MAX;
	uint32_t i;

	evict_refault(v, UPM_FILE, 100, 0, 0);
	evict_refault(v, UPM_FILE, 100, 2, 100);
	CHECK(upm_get_tier_idx(v, UPM_FILE) == 0);
	for (i = 0; i < 32; i++)
		CHECK(add_old(v, i, UPM_FILE, 0, 0) == UPM_OK);
	CHECK(addp(v, 32, UPM_FILE, 2, 0) == UPM_OK); /* protected tier */
	CHECK(addp(v, 33, UPM_ANON, 0, UPM_F_SWAPCACHE) == UPM_OK);
	CHECK(addp(v, 34, UPM_FILE, 0, UPM_F_ACTIVE) == UPM_OK);
	CHECK(addp(v, UINT64_MAX, UPM_FILE, 0, 0) == UPM_OK);
	CHECK(addp(v, 35, UPM_FILE, 0, 0) == UPM_OK);
	CHECK(sel(v, 0, old, 32, &si) == UPM_OK && si.picked == 32);
	copy = upm_replace_file_cooled(v, old, 1, &cold, &cooled, 1, 19, next, &si);
	CHECK(copy && si.scanned == 28 && si.picked == 29 && next[28].cookie == 35);
	upm_destroy(copy);
	CHECK(upm_selected_count(v) == 32 && !upm_selfcheck(v));
	upm_destroy(v);
}

static void test_cooled_window(void)
{
	enum { limit = UPM_MAX_BATCH + 32, words = limit / 64 + 1 };
	struct upm_vec *v = mk(4, limit + 1, 0), *copy;
	struct upm_pick old[32] = { 0 }, next[32];
	struct upm_select_info si;
	uint64_t cold[words], cooled[words];
	uint32_t i;

	for (i = 0; i < 32; i++)
		CHECK(add_old(v, i, UPM_FILE, 0, 0) == UPM_OK);
	/* The sole zero-ref supplement would win outside the scan bound. */
	for (i = 32; i <= limit; i++)
		CHECK(addp(v, i, UPM_FILE, i != limit, 0) == UPM_OK);
	CHECK(sel(v, 0, old, 32, &si) == UPM_OK && si.picked == 32);
	memset(cold, 0xff, sizeof(cold));
	memset(cooled, 0xff, sizeof(cooled));
	cold[0] &= ~(UINT64_C(1) << 31);
	copy = upm_replace_file_cooled(v, old, 1, cold, cooled, words, 42, next, &si);
	CHECK(copy && si.scanned == 31 && si.picked == 32 && si.tie_size == UPM_MAX_BATCH &&
	      si.tie_drawn == 1 && next[31].cookie >= 32 && next[31].cookie < limit);
	upm_destroy(copy);
	upm_destroy(v);
}

static void test_errors_and_bounds(void)
{
	struct upm_cfg bad = { .window = 5, .capacity = 4 };
	struct upm_vec *v;
	struct upm_pick pk[2];
	struct upm_select_info si;
	int err = 0;

	CHECK(upm_create(&bad, &err) == NULL && err == UPM_E_INVAL);
	bad.window = 1;
	CHECK(upm_create(&bad, &err) == NULL && err == UPM_E_INVAL);
	bad.window = 4; bad.capacity = 0;
	CHECK(upm_create(&bad, &err) == NULL && err == UPM_E_INVAL);
	v = mk(4, 3, 0);
	CHECK(addp(v, 1, UPM_FILE, 0, EL) == UPM_OK);
	CHECK(addp(v, 1, UPM_ANON, 0, EL) == UPM_E_DUP);		/* duplicate input */
	CHECK(addp(v, 2, 2, 0, EL) == UPM_E_INVAL);			/* bad type */
	CHECK(addp(v, 2, UPM_FILE, 5, EL) == UPM_E_INVAL);		/* refs > 4 */
	CHECK(addp(v, 2, UPM_FILE, 0, 0x80) == UPM_E_INVAL);		/* unknown flag */
	CHECK(addp(v, 2, UPM_FILE, 0, EL) == UPM_OK);
	CHECK(addp(v, 3, UPM_FILE, 0, EL) == UPM_OK);
	CHECK(addp(v, 4, UPM_FILE, 0, EL) == UPM_E_FULL);		/* overflow */
	CHECK(upm_tracked(v) == 3);
	CHECK(upm_observe(v, &(struct upm_obs){ .cookie = 99, .type = UPM_FILE }) == UPM_E_NOENT);
	CHECK(upm_observe(v, &(struct upm_obs){ .cookie = 1, .type = UPM_ANON }) == UPM_E_INVAL);
	CHECK(upm_invalidate(v, 2) == UPM_OK);
	CHECK(upm_invalidate(v, 2) == UPM_E_NOENT);			/* stale */
	CHECK(upm_confirm(v, 2) == UPM_E_NOENT);
	CHECK(upm_confirm(v, 1) == UPM_E_STATE);			/* resident, never selected */
	CHECK(addp(v, 4, UPM_FILE, 0, EL) == UPM_OK);			/* slot reused */
	CHECK(upm_select(v, 202, 10, pk, 2, &si) == UPM_E_INVAL);
	CHECK(upm_select(v, 100, 0, pk, 2, &si) == UPM_E_INVAL);
	CHECK(upm_select(v, 100, 10, pk, 0, &si) == UPM_E_INVAL);
	CHECK(upm_age(v, 999) == UPM_E_INVAL);
	CHECK(upm_get_stats(v)->err_dup == 1 && upm_get_stats(v)->err_full == 1 &&
	      upm_get_stats(v)->err_noent >= 3);
	CHECK(upm_selfcheck(v) == 0);
	upm_destroy(v);
}

static void test_never_nominate_hot(void)
{
	struct upm_vec *v = mk(4, 64, 0);
	struct upm_pick pk[8];
	struct upm_select_info si;
	uint32_t i;

	/* every old page is hot (refs 4 + workingset): nothing may be picked */
	for (i = 0; i < 5; i++) {
		CHECK(add_old(v, 10 + i, UPM_FILE, 0, 0) == UPM_OK);
		CHECK(upm_observe(v, &(struct upm_obs){ .cookie = 10 + i, .type = UPM_FILE,
				  .fd_accesses = 5, .eligible = true }) == UPM_OK);
	}
	CHECK(sel(v, 0, pk, 8, &si) != UPM_OK && si.picked == 0 && si.sorted == 5);
	CHECK(upm_get_stats(v)->selected == 0 && upm_selected_count(v) == 0);
	CHECK(upm_tracked(v) == 5);
	/* ineligible pages are rotated, not picked */
	for (i = 0; i < 5; i++)
		CHECK(addp(v, 100 + i, UPM_FILE, 0, 0) == UPM_OK);	/* oldest gen, not eligible */
	{
		struct upm_vec *w = mk(4, 16, 0);

		for (i = 0; i < 4; i++)
			CHECK(addp(w, 1 + i, UPM_FILE, 0, 0) == UPM_OK);
		CHECK(sel(w, 0, pk, 8, &si) != UPM_OK && si.picked == 0 && si.ineligible_pages == 4);
		CHECK(upm_get_stats(w)->ineligible_moves == 4 && upm_selfcheck(w) == 0);
		upm_destroy(w);
	}
	upm_destroy(v);
}

static void test_aging_need_and_order(void)
{
	struct upm_vec *v = mk(4, 32, 0);
	struct upm_pick pk[8];
	struct upm_select_info si;
	uint64_t n;
	uint32_t i;

	/* three pages in the oldest gen, scanned oldest-first (list tail first) */
	for (i = 1; i <= 3; i++)
		CHECK(add_old(v, i, UPM_FILE, 0, 0) == UPM_OK);
	CHECK(sel(v, 0, pk, 8, &si) == UPM_OK && si.picked == 3);
	CHECK(pk[0].cookie == 1 && pk[1].cookie == 2 && pk[2].cookie == 3);
	for (i = 0; i < 3; i++)
		CHECK(upm_confirm(v, pk[i].cookie) == UPM_OK);
	/* all gens: oldest emptied, min_seq advanced by the select */
	CHECK(upm_min_seq(v, UPM_FILE) >= 1);
	CHECK(upm_nr_gens(v, UPM_FILE) == 2 && upm_should_age(v, 0, &n) && n == 0);
	CHECK(sel(v, 0, pk, 8, &si) == UPM_NEED_AGING && si.need_aging);
	CHECK(upm_age(v, 0) == UPM_OK);
	CHECK(upm_nr_gens(v, UPM_FILE) == 3);
	/* eviction is possible again, yet kernel keeps aging when min_seq + 2 == max_seq - 0 */
	CHECK(upm_should_age(v, 0, &n) == (upm_min_seq(v, UPM_FILE) + 2 == upm_max_seq(v)));
	CHECK(sel(v, 0, pk, 8, &si) != UPM_OK && si.picked == 0);
	CHECK(upm_selfcheck(v) == 0);
	upm_destroy(v);
}

static void test_shadow_bounds_and_stale_refault(void)
{
	struct upm_vec *v = mk(4, 64, 4);
	struct upm_pick pk[16];
	struct upm_select_info si;
	uint32_t i;
	const struct upm_stats *st = upm_get_stats(v);

	for (i = 1; i <= 7; i++)
		CHECK(add_old(v, i, UPM_FILE, 0, 0) == UPM_OK);
	CHECK(sel(v, 0, pk, 6, &si) == UPM_OK && si.picked == 6);
	for (i = 0; i < 6; i++)
		CHECK(upm_confirm(v, pk[i].cookie) == UPM_OK);
	CHECK(st->shadow_dropped == 2);		/* bounded: oldest two forgotten */
	CHECK(addp(v, 1, UPM_FILE, 0, EL | UPM_F_REFAULT) == UPM_OK && st->refault_hits == 0);
	CHECK(addp(v, 6, UPM_FILE, 0, EL | UPM_F_REFAULT) == UPM_OK && st->refault_recent == 1);
	CHECK(upm_hist_refaulted(v, upm_min_seq(v, UPM_FILE) % 4, UPM_FILE, 0) == 1);
	/* a shadow is single use */
	CHECK(upm_invalidate(v, 6) == UPM_OK);
	CHECK(addp(v, 6, UPM_FILE, 0, EL | UPM_F_REFAULT) == UPM_OK && st->refault_hits == 1);
	for (i = 0; i < 6; i++)
		CHECK(upm_age(v, 100) == UPM_OK);
	CHECK(addp(v, 5, UPM_FILE, 0, EL | UPM_F_REFAULT) == UPM_OK);
	CHECK(st->refault_stale == 1 && st->refault_recent == 1);	/* too old to count */
	CHECK(upm_selfcheck(v) == 0);
	upm_destroy(v);
}

static void test_hash_stress(void)
{
	enum { CAP = 256, N = 20000 };
	struct upm_vec *v = mk(4, CAP, 0);
	static uint8_t present[1024];
	uint64_t x = 12345;
	uint32_t i, count = 0;

	for (i = 0; i < N; i++) {
		uint64_t ck;
		int rc;

		x = x * 6364136223846793005ULL + 1442695040888963407ULL;
		ck = (x >> 33) % 1024;
		if (x & 0x100000000ULL) {
			rc = addp(v, ck + 1, (x >> 20) & 1, 0, EL);
			if (present[ck])
				CHECK(rc == UPM_E_DUP);
			else if (count == CAP)
				CHECK(rc == UPM_E_FULL);
			else {
				CHECK(rc == UPM_OK);
				present[ck] = 1;
				count++;
			}
		} else {
			rc = upm_invalidate(v, ck + 1);
			if (present[ck]) {
				CHECK(rc == UPM_OK);
				present[ck] = 0;
				count--;
			} else
				CHECK(rc == UPM_E_NOENT);
		}
		if ((i & 255) == 0)
			CHECK(upm_selfcheck(v) == 0 && upm_tracked(v) == count);
	}
	CHECK(upm_selfcheck(v) == 0);
	upm_destroy(v);
}

int main(void)
{
	test_basic_select_confirm();
	test_more_than_four_generations();
	test_window_two_cannot_evict();
	test_cross_type_and_swappiness_extremes();
	test_swappiness_contrast();
	test_young_and_access_promotion();
	test_tier_protection_and_refault();
	test_selected_vs_reclaimed_vs_rejected();
	test_withdraw();
	test_withdraw_after_aging();
	test_withdraw_tie_replay();
	test_replace_file();
	test_replace_file_bounds();
	test_replace_file_suffix();
	test_replace_file_run_errors();
	test_replace_file_run_window();
	test_replace_file_trim();
	test_trim_last_page();
	test_replace_file_cooled();
	test_cooled_bounds();
	test_cooled_guards();
	test_cooled_window();
	test_errors_and_bounds();
	test_never_nominate_hot();
	test_aging_need_and_order();
	test_shadow_bounds_and_stale_refault();
	test_hash_stress();
	printf("test-mglru: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
