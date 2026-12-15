// SPDX-License-Identifier: GPL-2.0
/* Offline tests for upager-mglrud.c with a fake kernel; no guest, no ioctl.
 * cc -std=c11 -Wall -Wextra -Werror -I../../../include/uapi [-fsanitize=address,undefined] \
 *    upager_mglru.c test-mglrud.c -o test-mglrud
 */
#define UPAGER_MGLRUD_NO_MAIN 1
#include "upager-mglrud.c"

static int failures, checks;

#define CHECK(c) do { \
	checks++; \
	if (!(c)) { \
		failures++; \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
	} \
} while (0)

struct fake {
	uint64_t seq;
	uint32_t nid, pages[2];
	uint16_t state[2][UP_MGLRU_PAGES];
	int fail_epoch, fail_apply, fail_result;
	int apply_calls, result_calls;
	struct up_mglru_apply last;
	uint32_t reclaim_mask;		/* bits of the request that the kernel frees */
	uint32_t isolate_mask, pageout_mask, recent_mask;
	int raw_result;			/* bypass masking to inject invalid RESULT masks */
	struct up_mglru_result raw;
	int seq_skew;
};

static int f_epoch(void *p, struct up_mglru_epoch *e)
{
	struct fake *f = p;

	if (f->fail_epoch) {
		errno = EIO;
		return -1;
	}
	f->seq++;
	e->seq = f->seq;
	e->nid = f->nid;
	e->pages[0] = f->pages[0];
	e->pages[1] = f->pages[1];
	memcpy(e->state, f->state, sizeof(f->state));
	return 0;
}

static int f_apply(void *p, const struct up_mglru_apply *a)
{
	struct fake *f = p;

	f->apply_calls++;
	f->result_calls = 0;
	if (f->fail_apply) {
		errno = EBUSY;
		return -1;
	}
	f->last = *a;
	return 0;
}

static int f_result(void *p, struct up_mglru_result *r)
{
	struct fake *f = p;
	uint32_t valid = f->last.count >= 32 ? ~0U : (1U << f->last.count) - 1;

	if (f->fail_result) {
		errno = EIO;
		return -1;
	}
	f->result_calls++;
	if (f->raw_result) {
		*r = f->raw;
		return 0;
	}
	memset(r, 0, sizeof(*r));
	r->seq = f->last.seq + f->seq_skew;
	r->count = f->last.count;
	r->isolated = f->isolate_mask & valid;
	r->recent = f->recent_mask & valid;
	r->reclaimed = f->reclaim_mask & r->isolated;
	r->pageout = f->pageout_mask & r->isolated;
	if (r->reclaimed) {
		uint32_t i;

		for (i = 0; i < f->last.count; i++)
			if (r->reclaimed & (1U << i)) {
				uint32_t s = f->last.slot[i];

				f->state[s / UP_MGLRU_PAGES][s % UP_MGLRU_PAGES] = 0;
			}
	}
	return 0;
}

struct run {
	struct fake f;
	struct d_ctx c;
	struct d_ops ops;
	char *buf;
	size_t len;
	FILE *out;
};

static void fill_default(struct fake *f)
{
	uint32_t i;

	memset(f, 0, sizeof(*f));
	f->nid = 0;
	f->pages[0] = 16;
	f->pages[1] = 64;
	f->reclaim_mask = ~0U;
	f->isolate_mask = ~0U;
	for (i = 0; i < 16; i++)
		f->state[0][i] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE | (i % 2 ? UP_MGLRU_YOUNG : 0);
	for (i = 0; i < 64; i++)	/* first half hot, second half cold */
		f->state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE | (i < 32 ? UP_MGLRU_YOUNG : 0);
}

static void run_init(struct run *r, uint32_t sw, uint32_t batch)
{
	memset(r, 0, sizeof(*r));
	fill_default(&r->f);
	r->ops = (struct d_ops){ f_epoch, f_apply, f_result, &r->f };
	CHECK(d_init(&r->c, &r->ops, sw, batch) == 0);
}

static void run_free(struct run *r)
{
	free(r->buf);
	d_free(&r->c);
}

static const char *cmd(struct run *r, const char *line)
{
	free(r->buf);
	r->buf = NULL;
	r->len = 0;
	r->out = open_memstream(&r->buf, &r->len);
	CHECK(r->out != NULL);
	CHECK(d_command(&r->c, line, r->out) == 1);
	CHECK(fclose(r->out) == 0);
	r->out = NULL;
	return r->buf;
}

/* value of key in the last line, or -1 */
static long long val(const char *line, const char *key)
{
	char pat[32];
	const char *p;

	snprintf(pat, sizeof(pat), " %s=", key);
	p = strstr(line, pat);
	return p ? strtoll(p + strlen(pat), NULL, 0) : -1;
}

static int has(const char *line, const char *s)
{
	return strstr(line, s) != NULL;
}

static int parse_slots(const char *line, uint32_t *out, uint32_t max)
{
	const char *p = strstr(line, " slots=");
	uint32_t n = 0;

	if (!p)
		return -1;
	p += 7;
	if (*p == '-')
		return 0;
	while (*p && *p != ' ' && n < max) {
		out[n++] = (uint32_t)strtoul(p, (char **)&p, 10);
		if (*p == ',')
			p++;
	}
	return (int)n;
}

static int line_count(const char *s)
{
	int n = 0;

	for (; *s; s++)
		n += *s == '\n';
	return n;
}

static void test_cold_hot_cycle(void)
{
	struct run r;
	uint32_t s[32], seen[64] = { 0 };
	int n, round, total = 0;
	const char *o;

	run_init(&r, 0, 8);
	o = cmd(&r, "sample");
	CHECK(has(o, "SAMPLE status=ok ") && val(o, "picks") == 0 && has(o, "upm=warmup"));
	CHECK(val(o, "tracked") == 80 && val(o, "anon_present") == 16 && val(o, "file_present") == 64);
	CHECK(line_count(o) == 1 && o[strlen(o) - 1] == '\n');
	for (round = 0; round < 8; round++) {
		o = cmd(&r, "sample");
		n = parse_slots(o, s, 32);
		CHECK(n == val(o, "picks"));
		if (!n) {
			CHECK(has(o, "upm=ok") == 0);
			break;
		}
		for (int i = 0; i < n; i++) {	/* only cold file slots: 8192+32..8192+63 */
			CHECK(s[i] >= UP_MGLRU_PAGES + 32 && s[i] < UP_MGLRU_PAGES + 64);
			seen[s[i] - UP_MGLRU_PAGES]++;
		}
		o = cmd(&r, "evict");
		CHECK(has(o, "EVICT status=ok ") && val(o, "count") == n && val(o, "confirmed") == n &&
		      val(o, "rejected") == 0);
		CHECK(r.f.last.count == (uint32_t)n && r.f.last.seq == (uint64_t)val(o, "epoch"));
		for (int i = 0; i < n; i++)
			CHECK(r.f.last.slot[i] == s[i]);	/* exactly the nominated slots */
		total += n;
	}
	CHECK(total == 32 && r.f.apply_calls == 4);
	for (int i = 32; i < 64; i++)
		CHECK(seen[i] == 1);
	/* hot pages and all anon observations survive */
	o = cmd(&r, "sample");
	CHECK(val(o, "tracked") == 16 + 32 && val(o, "picks") == 0);
	run_free(&r);
}

static void test_partial_result(void)
{
	struct run r;
	uint32_t s[32];
	const char *o;
	struct upm_page_info pi;

	run_init(&r, 0, 6);
	cmd(&r, "sample");
	o = cmd(&r, "sample");
	CHECK(parse_slots(o, s, 32) == 6);
	r.f.isolate_mask = 0x0f;		/* entries 4,5 not isolated; entry 1 isolated+recent */
	r.f.reclaim_mask = 0x05;		/* entries 0 and 2 are freed */
	r.f.recent_mask = 0x02;			/* entry 1 was recently used (overlaps isolated) */
	o = cmd(&r, "evict");
	CHECK(val(o, "confirmed") == 2 && val(o, "rejected") == 4 && val(o, "reclaimed") == 0x5);
	CHECK(val(o, "isolated") == 0x0f && val(o, "recent") == 0x2 && val(o, "pageout") == 0);
	CHECK(val(o, "rereads") == 0 && r.f.result_calls == 1);
	CHECK(upm_page_info(r.c.v, s[0], &pi) == UPM_E_NOENT && upm_page_info(r.c.v, s[2], &pi) == UPM_E_NOENT);
	CHECK(upm_page_info(r.c.v, s[1], &pi) == UPM_OK && !pi.selected);
	CHECK(upm_get_stats(r.c.v)->reclaimed == 2 && upm_get_stats(r.c.v)->rejected[UPM_REJ_ACTIVATED] == 1 &&
	      upm_get_stats(r.c.v)->rejected[UPM_REJ_BUSY] == 2 && upm_get_stats(r.c.v)->rejected[UPM_REJ_KEEP] == 1);
	o = cmd(&r, "evict");		/* nothing left to apply */
	CHECK(has(o, "status=no_picks") && r.f.apply_calls == 1);
	run_free(&r);
}

static void test_errors_and_safety(void)
{
	struct run r;
	const char *o;
	uint32_t s[32];

	run_init(&r, 0, 4);
	o = cmd(&r, "evict");
	CHECK(has(o, "status=no_sample") && r.f.apply_calls == 0);
	cmd(&r, "sample");
	o = cmd(&r, "sample");
	CHECK(val(o, "picks") == 4);
	/* APPLY failure keeps the pages tracked and selects nothing else */
	r.f.fail_apply = 1;
	o = cmd(&r, "evict");
	CHECK(has(o, "status=apply_error") && val(o, "errno") == EBUSY && val(o, "rejected") == 4);
	CHECK(upm_selected_count(r.c.v) == 0 && upm_tracked(r.c.v) == 80);
	r.f.fail_apply = 0;
	/* a result for the wrong epoch is not trusted */
	o = cmd(&r, "sample");
	CHECK(val(o, "picks") == 4);
	r.f.seq_skew = 1;
	o = cmd(&r, "evict");
	CHECK(has(o, "status=result_mismatch") && val(o, "confirmed") == 0 && val(o, "rejected") == 4);
	r.f.seq_skew = 0;
	/* invalid RESULT masks must all trigger result_mismatch and reject all */
	{
		struct up_mglru_result bads[] = {
			/* 0: wrong count */
			{ .count = 3, .isolated = 0x7, .reclaimed = 0x7 },
			/* 1: non-zero reserved */
			{ .count = 4, .isolated = 0xf, .reclaimed = 0xf, .reserved = 1 },
			/* 2: out-of-range bit above count */
			{ .count = 4, .isolated = 0x1f, .reclaimed = 0xf },
			/* 3: reclaimed outside isolated */
			{ .count = 4, .isolated = 0x3, .reclaimed = 0x7 },
			/* 4: pageout outside isolated */
			{ .count = 4, .isolated = 0x3, .pageout = 0x4 },
			/* 5: recent overlapping reclaimed */
			{ .count = 4, .isolated = 0xf, .reclaimed = 0x3, .recent = 0x2 },
			/* 6: recent overlapping pageout */
			{ .count = 4, .isolated = 0xf, .pageout = 0x4, .recent = 0x4 },
		};
		for (size_t k = 0; k < sizeof(bads) / sizeof(bads[0]); k++) {
			o = cmd(&r, "sample");
			if (val(o, "picks") == 0)
				o = cmd(&r, "sample");
			CHECK(val(o, "picks") == 4);
			r.f.raw_result = 1;
			r.f.raw = bads[k];
			r.f.raw.seq = (uint64_t)val(o, "epoch");
			o = cmd(&r, "evict");
			CHECK(has(o, "status=result_mismatch") && val(o, "confirmed") == 0 &&
			      val(o, "rejected") == 4 && val(o, "rereads") == 0);
			r.f.raw_result = 0;
		}
	}
	/* zero isolated with zero reclaimed is valid ok, all rejected as BUSY */
	o = cmd(&r, "sample");
	if (val(o, "picks") == 0)
		o = cmd(&r, "sample");
	CHECK(val(o, "picks") == 4);
	r.f.isolate_mask = 0;
	r.f.reclaim_mask = 0;
	o = cmd(&r, "evict");
	CHECK(has(o, "status=ok") && val(o, "confirmed") == 0 && val(o, "rejected") == 4);
	r.f.isolate_mask = ~0U;
	r.f.reclaim_mask = ~0U;
	/* RESULT failure */
	o = cmd(&r, "sample");
	CHECK(val(o, "picks") == 4);
	r.f.fail_result = 1;
	o = cmd(&r, "evict");
	CHECK(has(o, "status=result_error") && val(o, "errno") == EIO && val(o, "confirmed") == 0);
	r.f.fail_result = 0;
	/* unapplied picks are put back by the next sample, not counted as reclaimed */
	o = cmd(&r, "sample");
	CHECK(val(o, "picks") == 4 && parse_slots(o, s, 32) == 4);
	o = cmd(&r, "sample");
	CHECK(r.c.released == 4 && upm_get_stats(r.c.v)->reclaimed == 0);
	/* EPOCH failure drops history */
	r.f.fail_epoch = 1;
	o = cmd(&r, "sample");
	CHECK(has(o, "status=epoch_error") && val(o, "errno") == EIO && val(o, "picks") == 0 &&
	      upm_tracked(r.c.v) == 0);
	r.f.fail_epoch = 0;
	o = cmd(&r, "sample");
	CHECK(has(o, "upm=warmup") && val(o, "picks") == 0);
	/* bad page counts */
	r.f.pages[1] = UP_MGLRU_PAGES + 1;
	o = cmd(&r, "sample");
	CHECK(has(o, "status=bad_epoch") && val(o, "picks") == 0 && upm_tracked(r.c.v) == 0);
	r.f.pages[1] = 64;
	o = cmd(&r, "bogus");
	CHECK(has(o, "ERROR status=bad_command line=bogus"));
	o = cmd(&r, "sample");
	CHECK(has(o, "SAMPLE"));
	run_free(&r);
}

static void test_gap_and_staleness(void)
{
	struct run r;
	const char *o;
	uint32_t s[32];
	struct upm_page_info pi;

	run_init(&r, 0, 8);
	cmd(&r, "sample");
	o = cmd(&r, "sample");
	CHECK(val(o, "gap") == 0 && val(o, "picks") == 8);
	r.f.seq += 5;			/* the kernel advanced epochs we never saw */
	o = cmd(&r, "sample");
	CHECK(val(o, "gap") == 1 && has(o, "upm=warmup") && val(o, "picks") == 0 && val(o, "tracked") == 80);
	CHECK(r.c.resets == 1 && r.c.released == 8);
	/* node change is also a discontinuity */
	r.f.nid = 1;
	o = cmd(&r, "sample");
	CHECK(val(o, "gap") == 1 && val(o, "picks") == 0);
	o = cmd(&r, "sample");
	CHECK(val(o, "picks") == 8 && parse_slots(o, s, 32) == 8);
	/* a picked page is swapped out by someone else, another is unsupported, one disappears */
	r.f.state[1][s[0] - UP_MGLRU_PAGES] = UP_MGLRU_SWAPPED;
	r.f.state[1][s[1] - UP_MGLRU_PAGES] = UP_MGLRU_PRESENT | UP_MGLRU_UNSUPPORTED;
	r.f.state[1][s[2] - UP_MGLRU_PAGES] = 0;
	r.f.pages[0] = 10;	/* anon slots 10..15 vanished */
	o = cmd(&r, "sample");
	CHECK(val(o, "invalidated") == 3 + 6);
	CHECK(upm_page_info(r.c.v, s[0], &pi) == UPM_E_NOENT && upm_page_info(r.c.v, s[1], &pi) == UPM_E_NOENT &&
	      upm_page_info(r.c.v, s[2], &pi) == UPM_E_NOENT);
	CHECK(upm_page_info(r.c.v, 12, &pi) == UPM_E_NOENT);
	{
		uint32_t t[32];
		int n = parse_slots(o, t, 32);

		for (int i = 0; i < n; i++)
			CHECK(t[i] != s[0] && t[i] != s[1] && t[i] != s[2]);
	}
	run_free(&r);
}

static void test_no_candidate_never_picks_hot(void)
{
	struct run r;
	const char *o;
	int i;

	run_init(&r, 0, 8);
	for (i = 0; i < 64; i++)
		r.f.state[1][i] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE | UP_MGLRU_YOUNG;
	for (i = 0; i < 6; i++) {
		o = cmd(&r, "sample");
		CHECK(val(o, "picks") == 0);
		CHECK(has(o, "slots=-"));
	}
	o = cmd(&r, "evict");
	CHECK(has(o, "status=no_picks") && r.f.apply_calls == 0);
	/* ineligible and writeback pages are never nominated either */
	for (i = 0; i < 64; i++)
		r.f.state[1][i] = UP_MGLRU_PRESENT | (i % 2 ? UP_MGLRU_ELIGIBLE | UP_MGLRU_WRITEBACK : 0);
	for (i = 0; i < 4; i++) {
		o = cmd(&r, "sample");
		CHECK(val(o, "picks") == 0);
	}
	CHECK(upm_get_stats(r.c.v)->selected == 0);
	run_free(&r);
}

static void test_pageout_not_reclaimed(void)
{
	struct run r;
	uint32_t s[32];
	const char *o;
	struct upm_page_info pi;

	run_init(&r, 0, 3);
	cmd(&r, "sample");
	o = cmd(&r, "sample");
	CHECK(parse_slots(o, s, 32) == 3);
	/* pageout submitted without reclaimed must never count as reclaimed, and RESULT is read once */
	r.f.isolate_mask = 0x7;
	r.f.pageout_mask = 0x3;
	r.f.reclaim_mask = 0x4;
	o = cmd(&r, "evict");
	CHECK(has(o, "EVICT status=ok ") && val(o, "rereads") == 0 && r.f.result_calls == 1);
	CHECK(val(o, "pageout") == 0x3 && val(o, "reclaimed") == 0x4);
	CHECK(val(o, "confirmed") == 1 && val(o, "rejected") == 2);
	CHECK(upm_get_stats(r.c.v)->reclaimed == 1 && upm_get_stats(r.c.v)->rejected[UPM_REJ_KEEP] == 2);
	CHECK(upm_page_info(r.c.v, s[0], &pi) == UPM_OK && !pi.selected);
	CHECK(upm_page_info(r.c.v, s[1], &pi) == UPM_OK && !pi.selected);
	CHECK(upm_page_info(r.c.v, s[2], &pi) == UPM_E_NOENT);
	run_free(&r);
}

static void test_swappiness_anon_only_and_anon_observed(void)
{
	struct run r;
	const char *o;
	uint32_t s[32];
	int n, i;

	run_init(&r, 201, 8);
	/* anon: first 8 cold, rest hot */
	for (i = 0; i < 16; i++)
		r.f.state[0][i] = UP_MGLRU_PRESENT | UP_MGLRU_ELIGIBLE | (i < 8 ? 0 : UP_MGLRU_YOUNG);
	/* Sample 1: warmup; newly added anon pages start in active gen (max_seq - 1 = 2) */
	o = cmd(&r, "sample");
	CHECK(has(o, "upm=warmup") && val(o, "picks") == 0);
	/* Sample 2: hot anon promoted to seq=3; empty gens 0..1 advance min_anon->2 -> need_aging */
	o = cmd(&r, "sample");
	CHECK(has(o, "upm=need_aging") && val(o, "picks") == 0 && val(o, "min_anon") == 2);
	/* Sample 3: upm_age() advances max_seq->4; cold anon in seq=2 become evictable */
	o = cmd(&r, "sample");
	n = parse_slots(o, s, 32);
	CHECK(val(o, "aged") == 1 && val(o, "max_seq") == 4 && n == 8);
	for (i = 0; i < n; i++)
		CHECK(s[i] < 8);	/* anon index only, and only cold ones */
	/* Anon pageout without reclaimed is not confirmed */
	r.f.isolate_mask = 0xff;
	r.f.pageout_mask = 0xff;
	r.f.reclaim_mask = 0;
	o = cmd(&r, "evict");
	CHECK(has(o, "EVICT status=ok ") && val(o, "pageout") == 0xff && val(o, "reclaimed") == 0 &&
	      val(o, "confirmed") == 0 && val(o, "rejected") == 8 && val(o, "rereads") == 0 &&
	      r.f.result_calls == 1);
	run_free(&r);
}

int main(void)
{
	test_cold_hot_cycle();
	test_partial_result();
	test_errors_and_safety();
	test_gap_and_staleness();
	test_no_candidate_never_picks_hot();
	test_pageout_not_reclaimed();
	test_swappiness_anon_only_and_anon_observed();
	printf("test-mglrud: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
