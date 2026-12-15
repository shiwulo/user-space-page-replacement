// SPDX-License-Identifier: GPL-2.0
/* cc -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
 *    -no-pie upager_mglru.c test-mglru-ties.c -o test-mglru-ties
 */
#include "upager_mglru.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
	fprintf(stderr, "failed at line %d: %s\n", __LINE__, #x); \
	exit(1); \
} } while (0)
#define EL UPM_F_ELIGIBLE

static struct upm_vec *new_vec(uint32_t capacity)
{
	struct upm_cfg cfg = { .window = 4, .capacity = capacity, .shadow_capacity = 32 };
	struct upm_vec *v = upm_create(&cfg, NULL);

	CHECK(v);
	return v;
}

static void add(struct upm_vec *v, uint64_t id, uint32_t type, uint32_t refs, uint32_t flags)
{
	struct upm_page p = { .cookie = id, .type = type, .refs = refs, .flags = flags };

	CHECK(upm_add(v, &p) == UPM_OK);
}

static void draw_run(uint64_t seed, bool reverse, uint64_t first[32])
{
	struct upm_vec *v = new_vec(128);
	struct upm_select_info si;
	struct upm_pick picks[32];
	struct upm_page dup = { .cookie = 0, .type = UPM_ANON };
	bool seen[128] = { 0 };
	uint32_t i, batch;

	for (i = 0; i < 128; i++)
		add(v, reverse ? 127 - i : i, UPM_FILE, 0, EL);
	CHECK(upm_add(v, &dup) == UPM_E_DUP);
	for (batch = 0; batch < 4; batch++) {
		CHECK(upm_select_seeded(v, 0, 4096, picks, 32, &si, seed + batch) == UPM_OK);
		CHECK(si.picked == 32 && si.scanned == 128 - batch * 32);
		CHECK(si.tie_size == (batch == 3 ? 0 : si.scanned));
		CHECK(si.tie_drawn == (batch == 3 ? 0 : 32));
		for (i = 0; i < 32; i++) {
			uint64_t id = picks[i].cookie;

			CHECK(id < 128 && !seen[id]);
			seen[id] = true;
			CHECK(picks[i].type == UPM_FILE && !picks[i].seq && !picks[i].tier);
			CHECK(picks[i].nr_pages == 1);
			if (!batch)
				first[i] = id;
		}
	}
	CHECK(upm_selected_count(v) == 128 && !upm_get_stats(v)->reclaimed);
	CHECK(!upm_selfcheck(v));
	upm_destroy(v);
}

static void replay(void)
{
	static const uint64_t expected[32] = {
		32, 8, 35, 78, 67, 90, 76, 20, 111, 23, 77, 41, 40, 1, 108, 85,
		6, 31, 30, 121, 101, 114, 10, 33, 115, 69, 15, 72, 3, 13, 68, 113
	};
	uint64_t a[32], b[32], c[32];
	uint32_t i;

	draw_run(12345, false, a);
	draw_run(12345, true, b);
	draw_run(67890, false, c);
	CHECK(!memcmp(a, expected, sizeof(a)) && !memcmp(a, b, sizeof(a)));
	for (i = 0; i < 32; i++)
		CHECK(c[i] != a[0]); /* Different membership, not just different order. */
}

/* Only 3 of the 6 equally ranked active pages form the cutoff. */
static void ranks(uint64_t seed)
{
	struct upm_vec *v = new_vec(32);
	struct upm_obs hot = { .cookie = 17, .type = UPM_FILE, .young = true, .eligible = true };
	struct upm_pick picks[6];
	struct upm_select_info si;
	uint32_t i;

	for (i = 0; i < 12; i++) {
		add(v, i, UPM_FILE, 0, EL);
		CHECK(!upm_set_cost(v, i, i < 3 ? 2 : i < 9 ? 1 : 0));
	}
	add(v, 12, UPM_FILE, 1, EL); /* Same tier, higher refs. */
	add(v, 13, UPM_FILE, 2, EL);
	add(v, 14, UPM_FILE, 0, 0);
	add(v, 15, UPM_ANON, 0, EL | UPM_F_SWAPCACHE);
	add(v, 16, UPM_FILE, 0, EL | UPM_F_WORKINGSET);
	add(v, 17, UPM_FILE, 0, EL);
	CHECK(!upm_observe(v, &hot) && !upm_observe(v, &hot));
	CHECK(!upm_select_seeded(v, 0, 32, picks, 6, &si, seed));
	CHECK(si.scanned == 15 && si.ineligible_pages == 1);
	CHECK(si.picked == 6 && si.tie_size == 6 && si.tie_drawn == 3);
	for (i = 0; i < 3; i++) {
		CHECK(picks[i].cookie == 9 + i);
		CHECK(picks[3 + i].cookie >= 3 && picks[3 + i].cookie < 9);
	}
	CHECK(!upm_selfcheck(v));
	upm_destroy(v);
}

static void boundaries(void)
{
	struct upm_vec *v = new_vec(6);
	struct upm_select_info si;
	struct upm_pick picks[3];
	uint32_t i;

	for (i = 0; i < 6; i++)
		add(v, i, UPM_FILE, i >= 3, EL);
	CHECK(!upm_select_seeded(v, 0, 6, picks, 3, &si, 12345));
	CHECK(!si.tie_size && !si.tie_drawn && si.picked == 3);
	for (i = 0; i < 3; i++)
		CHECK(picks[i].cookie == i);
	/* The first generated word is zero. For bound 3 it must be
	 * rejected. The next word, 0xe220a8397b1dcdaf, selects offset 1. */
	CHECK(!upm_select_seeded(v, 0, 3, picks, 1, &si, -UINT64_C(0x9e3779b97f4a7c15)));
	CHECK(si.tie_size == 3 && si.tie_drawn == 1 && picks[0].cookie == 4);
	CHECK(!upm_selfcheck(v));
	upm_destroy(v);
}

static void settlement(void)
{
	struct upm_vec *v = new_vec(8);
	struct upm_select_info si;
	struct upm_pick picks[8];
	const struct upm_stats *s = upm_get_stats(v);
	uint32_t i;

	for (i = 0; i < 5; i++)
		add(v, i, UPM_FILE, 0, EL);
	CHECK(!upm_select_seeded(v, 0, 8, picks, 3, &si, 0));
	CHECK(si.picked == 3 && si.tie_size == 5 && si.tie_drawn == 3);
	CHECK(upm_set_cost(v, picks[0].cookie, 1) == UPM_E_STATE);
	CHECK(!upm_reject(v, picks[0].cookie, UPM_REJ_ACTIVATED));
	CHECK(!upm_invalidate(v, picks[1].cookie));
	CHECK(upm_confirm(v, picks[1].cookie) == UPM_E_NOENT);
	CHECK(upm_set_cost(v, picks[1].cookie, 2) == UPM_E_NOENT);
	CHECK(!upm_confirm(v, picks[2].cookie));
	CHECK(!upm_selected_count(v) && s->reclaimed_pages == 1 && s->rejected_pages == 1);
	add(v, picks[2].cookie, UPM_FILE, 0, EL | UPM_F_REFAULT | UPM_F_ACTIVE);
	CHECK(s->refault_hits == 1 && s->refault_recent == 1);
	CHECK(!upm_select_seeded(v, 0, 8, picks, 8, &si, 0));
	CHECK(si.picked == 2 && !si.tie_size && !si.tie_drawn);
	CHECK(!upm_selfcheck(v));
	upm_destroy(v);
}

static void budgets(void)
{
	struct upm_vec *v = new_vec(UPM_MAX_BATCH + 1);
	struct upm_select_info si;
	struct upm_pick picks[128];
	struct upm_page huge = { .cookie = UINT64_MAX, .nr_pages = 2, .type = UPM_FILE };
	uint32_t i;

	CHECK(!upm_add(v, &huge));
	CHECK(upm_select_seeded(v, 0, 1, picks, 1, &si, 0) == UPM_E_INVAL);
	CHECK(!upm_selected_count(v) && !upm_invalidate(v, huge.cookie));
	for (i = 0; i <= UPM_MAX_BATCH; i++)
		add(v, i, UPM_FILE, 0, EL);
	CHECK(!upm_select_seeded(v, 0, UINT64_MAX, picks, 128, &si, UINT64_MAX));
	CHECK(si.scanned == UPM_MAX_BATCH && si.picked == UPM_MIN_BATCH);
	CHECK(si.tie_size == UPM_MAX_BATCH && si.tie_drawn == UPM_MIN_BATCH);
	for (i = 0; i < si.picked; i++)
		CHECK(picks[i].cookie < UPM_MAX_BATCH);
	CHECK(!upm_selfcheck(v));
	upm_destroy(v);

	v = new_vec(8);
	add(v, 0, UPM_FILE, 0, 0);
	add(v, 1, UPM_FILE, 0, 0);
	for (i = 2; i < 8; i++)
		add(v, i, UPM_ANON, 0, EL | UPM_F_SWAPCACHE);
	CHECK(!upm_select_seeded(v, 100, 5, picks, 2, &si, 9));
	CHECK(si.type == UPM_ANON && si.picked == 2 && si.tie_size == 3);
	CHECK(si.scanned == 5 && si.ineligible_pages == 2);
	CHECK(picks[0].cookie < 5 && picks[1].cookie < 5);
	CHECK(!upm_selfcheck(v));
	upm_destroy(v);
}

int main(void)
{
	uint64_t seed;

	replay();
	for (seed = 0; seed < 256; seed++)
		ranks(seed);
	boundaries();
	settlement();
	budgets();
	puts("test-mglru-ties PASS replay four_batches ranks=256 boundaries settlement budgets");
	return 0;
}
