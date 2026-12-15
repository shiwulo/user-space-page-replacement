// SPDX-License-Identifier: GPL-2.0
/*
 * upager-mglrud: user space MGLRU driver for the MGLRU observation/apply ABI.
 *
 *   upager-mglrud --region-fd N --swappiness S --batch B     (B in 1..32)
 *
 * The region fd was ENABLEd by its owner and is inherited across exec.  Commands
 * arrive one per line on stdin: sample | evict | quit.  Every command prints
 * exactly one line on stdout, key=value fields in a fixed order, flushed at once.
 * No PFN, address or swap entry is read or printed: slots are logical offsets,
 * anon index i or UP_MGLRU_PAGES + file index.
 *
 * sample: take a new epoch, feed anon and file observations to the user space
 *         MGLRU (window 4), age by user policy, then select picks (none during
 *         the first epoch after start/reset, so a page needs two epochs to
 *         prove it is cold).  Picks of an earlier sample that were never
 *         applied are put back first.
 * evict:  apply exactly the picks of the latest sample with one APPLY, read
 *         RESULT, confirm reclaimed entries, reject the rest.  Never substitutes
 *         another page.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <linux/upager_batch.h>

#include "upager_mglru.h"

#define D_WINDOW	4U
#define D_SLOTS		(2U * UP_MGLRU_PAGES)

struct d_ops {
	int (*epoch)(void *priv, struct up_mglru_epoch *e);
	int (*apply)(void *priv, const struct up_mglru_apply *a);
	int (*result)(void *priv, struct up_mglru_result *r);
	void *priv;
};

struct d_ctx {
	const struct d_ops *ops;
	uint32_t swappiness, batch;
	struct upm_vec *v;
	struct up_mglru_epoch *ep;	/* heap: larger than a stack frame should be */
	uint64_t last_seq;
	uint32_t last_nid;
	bool have_epoch, have_sample;
	uint32_t epochs_since_reset;
	uint8_t last_refs[D_SLOTS];
	struct upm_pick picks[UP_MGLRU_BATCH];
	uint32_t npicks;
	uint64_t picks_seq;
	uint64_t resets, released, invalidated_total, add_errors, confirm_errors;
};

static struct upm_vec *new_vec(void)
{
	struct upm_cfg c = { .window = D_WINDOW, .capacity = D_SLOTS, .shadow_capacity = D_SLOTS };

	return upm_create(&c, NULL);
}

static int d_init(struct d_ctx *c, const struct d_ops *ops, uint32_t sw, uint32_t batch)
{
	memset(c, 0, sizeof(*c));
	c->ops = ops;
	c->swappiness = sw;
	c->batch = batch;
	c->v = new_vec();
	c->ep = calloc(1, sizeof(*c->ep));
	return c->v && c->ep ? 0 : -1;
}

static void d_free(struct d_ctx *c)
{
	upm_destroy(c->v);
	free(c->ep);
}

/* A sequence gap, node change or failed epoch invalidates all history. */
static int d_reset(struct d_ctx *c)
{
	struct upm_vec *n = new_vec();

	if (!n)
		return -1;
	upm_destroy(c->v);
	c->v = n;
	memset(c->last_refs, 0, sizeof(c->last_refs));
	c->npicks = 0;
	c->epochs_since_reset = 0;
	c->have_sample = false;
	c->resets++;
	return 0;
}

static void fmt_slots(char *buf, size_t n, const struct upm_pick *p, uint32_t cnt)
{
	size_t off = 0;
	uint32_t i;

	buf[0] = '-';
	buf[1] = 0;
	for (i = 0; i < cnt && off + 8 < n; i++)
		off += (size_t)snprintf(buf + off, n - off, "%s%" PRIu64, i ? "," : "",
					p[i].cookie);
}

static void release_picks(struct d_ctx *c)
{
	uint32_t i;

	for (i = 0; i < c->npicks; i++)
		if (upm_reject(c->v, c->picks[i].cookie, UPM_REJ_KEEP) == UPM_OK)
			c->released++;
	c->npicks = 0;
}

static int d_sample(struct d_ctx *c, FILE *out)
{
	struct up_mglru_epoch *e = c->ep;
	uint32_t kind, i, young = 0, inval = 0, present[2] = { 0, 0 };
	bool gap = false, aged = false;
	const char *upm = "ok";
	char slots[512];
	int rc;

	release_picks(c);
	memset(e, 0, sizeof(*e));
	rc = c->ops->epoch(c->ops->priv, e);
	if (rc < 0) {
		int err = errno;

		fprintf(out, "SAMPLE status=epoch_error errno=%d epoch=0 nid=0 anon_pages=0 file_pages=0 "
			"anon_present=0 file_present=0 young=0 invalidated=0 tracked=%u gap=0 aged=0 "
			"max_seq=%" PRIu64 " min_anon=%" PRIu64 " min_file=%" PRIu64 " nr_gens=%u picks=0 "
			"slots=- upm=none\n", err, upm_tracked(c->v), upm_max_seq(c->v),
			upm_min_seq(c->v, UPM_ANON), upm_min_seq(c->v, UPM_FILE),
			upm_nr_gens(c->v, UPM_FILE));
		fflush(out);
		/* a failed walk may have consumed young bits: history is unreliable */
		return d_reset(c) ? -1 : 0;
	}
	if (e->pages[0] > UP_MGLRU_PAGES || e->pages[1] > UP_MGLRU_PAGES) {
		fprintf(out, "SAMPLE status=bad_epoch errno=0 epoch=%" PRIu64 " nid=%u anon_pages=%u "
			"file_pages=%u anon_present=0 file_present=0 young=0 invalidated=0 tracked=%u gap=0 "
			"aged=0 max_seq=%" PRIu64 " min_anon=%" PRIu64 " min_file=%" PRIu64 " nr_gens=%u "
			"picks=0 slots=- upm=none\n", (uint64_t)e->seq, e->nid, e->pages[0], e->pages[1],
			upm_tracked(c->v), upm_max_seq(c->v), upm_min_seq(c->v, UPM_ANON),
			upm_min_seq(c->v, UPM_FILE), upm_nr_gens(c->v, UPM_FILE));
		fflush(out);
		return d_reset(c) ? -1 : 0;
	}
	if (c->have_epoch && (e->seq != c->last_seq + 1 || e->nid != c->last_nid)) {
		gap = true;
		if (d_reset(c))
			return -1;
	}
	c->have_epoch = true;
	c->last_seq = e->seq;
	c->last_nid = e->nid;

	for (kind = 0; kind < 2; kind++) {
		for (i = 0; i < e->pages[kind]; i++) {
			uint16_t s = e->state[kind][i];
			uint32_t slot = kind * UP_MGLRU_PAGES + i, refs;
			bool pres = (s & UP_MGLRU_PRESENT) && !(s & UP_MGLRU_SWAPPED) &&
				    !(s & UP_MGLRU_UNSUPPORTED);
			bool elig = (s & UP_MGLRU_ELIGIBLE) && !(s & UP_MGLRU_WRITEBACK);
			bool yg = pres && (s & UP_MGLRU_YOUNG);
			struct upm_page_info pi;
			bool known = upm_page_info(c->v, slot, &pi) == UPM_OK;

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
				struct upm_page p = { .cookie = slot, .type = kind, .refs = refs, .nr_pages = 1,
					.flags = (elig ? UPM_F_ELIGIBLE : 0) |
						 ((s & UP_MGLRU_WORKINGSET) ? UPM_F_WORKINGSET : 0) |
						 ((s & UP_MGLRU_ACTIVE) ? UPM_F_ACTIVE : 0) | UPM_F_REFAULT };

				if (upm_add(c->v, &p) != UPM_OK) {
					c->add_errors++;
					continue;
				}
				c->last_refs[slot] = (uint8_t)refs;
				if (yg)
					upm_observe(c->v, &(struct upm_obs){ .cookie = slot, .type = kind,
						    .young = true, .eligible = elig });
			} else {
				struct upm_obs o = { .cookie = slot, .type = kind, .young = yg, .eligible = elig,
					.fd_accesses = refs > c->last_refs[slot] ? refs - c->last_refs[slot] : 0 };

				if (upm_observe(c->v, &o) != UPM_OK)
					c->add_errors++;
				c->last_refs[slot] = (uint8_t)refs;
			}
		}
		/* slots past this epoch's page count no longer exist */
		for (; i < UP_MGLRU_PAGES; i++) {
			uint32_t slot = kind * UP_MGLRU_PAGES + i;
			struct upm_page_info pi;

			if (c->last_refs[slot] || upm_page_info(c->v, slot, &pi) == UPM_OK)
				if (upm_invalidate(c->v, slot) == UPM_OK)
					inval++;
			c->last_refs[slot] = 0;
		}
	}
	c->invalidated_total += inval;
	c->epochs_since_reset++;

	if (upm_should_age(c->v, c->swappiness, NULL)) {
		upm_age(c->v, c->swappiness);
		aged = true;
	}
	if (c->epochs_since_reset < 2) {
		upm = "warmup";	/* one epoch proves nothing about coldness */
	} else {
		struct upm_select_info si;
		int st = upm_select(c->v, c->swappiness, UPM_MAX_BATCH, c->picks, c->batch, &si);

		c->npicks = si.picked;
		c->picks_seq = e->seq;
		upm = st == UPM_OK ? "ok" : st == UPM_NEED_AGING ? "need_aging" :
		      st == UPM_NO_CANDIDATE ? "no_candidate" : "error";
	}
	c->have_sample = true;
	fmt_slots(slots, sizeof(slots), c->picks, c->npicks);
	fprintf(out, "SAMPLE status=ok errno=0 epoch=%" PRIu64 " nid=%u anon_pages=%u file_pages=%u "
		"anon_present=%u file_present=%u young=%u invalidated=%u tracked=%u gap=%d aged=%d "
		"max_seq=%" PRIu64 " min_anon=%" PRIu64 " min_file=%" PRIu64 " nr_gens=%u picks=%u "
		"slots=%s upm=%s\n", (uint64_t)e->seq, e->nid, e->pages[0], e->pages[1], present[0],
		present[1], young, inval, upm_tracked(c->v), gap, aged, upm_max_seq(c->v),
		upm_min_seq(c->v, UPM_ANON), upm_min_seq(c->v, UPM_FILE), upm_nr_gens(c->v, UPM_FILE),
		c->npicks, slots, upm);
	fflush(out);
	return 0;
}

static void evict_line(FILE *out, const char *status, int err, uint64_t seq, uint32_t cnt,
		       const char *slots, uint32_t iso, uint32_t po, uint32_t rec, uint32_t recent,
		       uint32_t confirmed, uint32_t rejected, int rereads)
{
	fprintf(out, "EVICT status=%s errno=%d epoch=%" PRIu64 " count=%u slots=%s isolated=0x%08x "
		"pageout=0x%08x reclaimed=0x%08x recent=0x%08x confirmed=%u rejected=%u rereads=%d\n",
		status, err, seq, cnt, slots, iso, po, rec, recent, confirmed, rejected, rereads);
	fflush(out);
}

static void reject_all(struct d_ctx *c, uint32_t *rejected)
{
	uint32_t i;

	for (i = 0; i < c->npicks; i++)
		if (upm_reject(c->v, c->picks[i].cookie, UPM_REJ_KEEP) == UPM_OK)
			(*rejected)++;
	c->npicks = 0;
}

static int d_evict(struct d_ctx *c, FILE *out)
{
	struct up_mglru_apply a;
	struct up_mglru_result r = { 0 };
	uint32_t n = c->npicks, i, confirmed = 0, rejected = 0, valid;
	uint64_t seq = c->picks_seq;
	int rc;
	char slots[512];

	fmt_slots(slots, sizeof(slots), c->picks, n);
	if (!c->have_sample) {
		evict_line(out, "no_sample", 0, 0, 0, "-", 0, 0, 0, 0, 0, 0, 0);
		return 0;
	}
	if (!n) {
		evict_line(out, "no_picks", 0, seq, 0, "-", 0, 0, 0, 0, 0, 0, 0);
		return 0;
	}
	memset(&a, 0, sizeof(a));
	a.seq = seq;
	a.count = n;
	for (i = 0; i < n; i++)
		a.slot[i] = (uint16_t)c->picks[i].cookie;
	rc = c->ops->apply(c->ops->priv, &a);
	if (rc < 0) {
		int err = errno;

		reject_all(c, &rejected);
		evict_line(out, "apply_error", err, seq, n, slots, 0, 0, 0, 0, 0, rejected, 0);
		return 0;
	}
	rc = c->ops->result(c->ops->priv, &r);
	if (rc < 0) {
		int err = errno;

		reject_all(c, &rejected);
		evict_line(out, "result_error", err, seq, n, slots, 0, 0, 0, 0, 0, rejected, 0);
		return 0;
	}
	valid = n >= 32 ? 0xffffffffU : (1U << n) - 1;
	/* RESULT is an immutable snapshot of APPLY's synchronous outcome.
	 * recent may overlap isolated (detected at final PTL check), but never
	 * reclaimed or pageout; reclaimed and pageout must stay inside isolated.
	 */
	if (r.seq != seq || r.count != n || r.reserved ||
	    ((r.isolated | r.pageout | r.reclaimed | r.recent) & ~valid) ||
	    ((r.reclaimed | r.pageout) & ~r.isolated) ||
	    (r.recent & (r.reclaimed | r.pageout))) {
		reject_all(c, &rejected);
		evict_line(out, "result_mismatch", 0, seq, n, slots, r.isolated, r.pageout, r.reclaimed,
			   r.recent, 0, rejected, 0);
		return 0;
	}
	for (i = 0; i < n; i++) {
		uint64_t ck = c->picks[i].cookie;

		if (r.reclaimed & (1U << i)) {
			if (upm_confirm(c->v, ck) == UPM_OK)
				confirmed++;
			else
				c->confirm_errors++;
		} else {
			enum upm_reject_reason why = (r.recent & (1U << i)) ? UPM_REJ_ACTIVATED :
						     !(r.isolated & (1U << i)) ? UPM_REJ_BUSY : UPM_REJ_KEEP;

			if (upm_reject(c->v, ck, why) == UPM_OK)
				rejected++;
		}
	}
	c->npicks = 0;
	evict_line(out, "ok", 0, seq, n, slots, r.isolated, r.pageout, r.reclaimed, r.recent, confirmed,
		   rejected, 0);
	return 0;
}

/* Returns 1 to continue, 0 on quit. */
static int d_command(struct d_ctx *c, const char *line, FILE *out)
{
	if (!strcmp(line, "sample"))
		return d_sample(c, out) ? -1 : 1;
	if (!strcmp(line, "evict"))
		return d_evict(c, out) ? -1 : 1;
	if (!strcmp(line, "quit")) {
		release_picks(c);
		fprintf(out, "QUIT status=ok resets=%" PRIu64 " released=%" PRIu64 " invalidated=%" PRIu64
			" add_errors=%" PRIu64 " confirm_errors=%" PRIu64 "\n", c->resets, c->released,
			c->invalidated_total, c->add_errors, c->confirm_errors);
		fflush(out);
		return 0;
	}
	fprintf(out, "ERROR status=bad_command line=%.32s\n", line);
	fflush(out);
	return 1;
}

#ifndef UPAGER_MGLRUD_NO_MAIN
struct fd_priv { int fd; };

static int real_epoch(void *p, struct up_mglru_epoch *e)
{
	struct up_mglru_query q = { .data = (uintptr_t)e, .bytes = sizeof(*e) };

	return ioctl(((struct fd_priv *)p)->fd, UP_PRE_MGLRU_EPOCH, &q);
}

static int real_apply(void *p, const struct up_mglru_apply *a)
{
	return ioctl(((struct fd_priv *)p)->fd, UP_PRE_MGLRU_APPLY, a);
}

static int real_result(void *p, struct up_mglru_result *r)
{
	return ioctl(((struct fd_priv *)p)->fd, UP_PRE_MGLRU_RESULT, r);
}

static int parse_u32(const char *s, uint32_t max, uint32_t *out)
{
	char *end;
	unsigned long v;

	errno = 0;
	v = strtoul(s, &end, 10);
	if (errno || end == s || *end || v > max)
		return -1;
	*out = (uint32_t)v;
	return 0;
}

int main(int argc, char **argv)
{
	uint32_t fd = UINT32_MAX, sw = UINT32_MAX, batch = 0;
	struct fd_priv fp;
	struct d_ops ops = { real_epoch, real_apply, real_result, &fp };
	struct d_ctx ctx;
	char line[128];
	int i;

	for (i = 1; i + 1 < argc; i += 2) {
		if (!strcmp(argv[i], "--region-fd") && parse_u32(argv[i + 1], 1 << 20, &fd))
			fd = UINT32_MAX;
		else if (!strcmp(argv[i], "--swappiness") && parse_u32(argv[i + 1], 201, &sw))
			sw = UINT32_MAX;
		else if (!strcmp(argv[i], "--batch") && parse_u32(argv[i + 1], 32, &batch))
			batch = 0;
	}
	if (argc != 7 || fd == UINT32_MAX || sw == UINT32_MAX || batch < 1 || batch > 32 ||
	    fcntl((int)fd, F_GETFD) < 0) {
		fprintf(stdout, "ERROR status=usage msg=upager-mglrud --region-fd N --swappiness 0..201 "
			"--batch 1..32\n");
		fflush(stdout);
		return 2;
	}
	fp.fd = (int)fd;
	if (d_init(&ctx, &ops, sw, batch)) {
		fprintf(stdout, "ERROR status=nomem\n");
		fflush(stdout);
		return 1;
	}
	fprintf(stdout, "READY status=ok window=%u swappiness=%u batch=%u slots=%u\n", D_WINDOW, sw,
		batch, D_SLOTS);
	fflush(stdout);
	while (fgets(line, sizeof(line), stdin)) {
		int rc;

		line[strcspn(line, "\r\n")] = 0;
		if (!line[0])
			continue;
		rc = d_command(&ctx, line, stdout);
		if (rc <= 0) {
			d_free(&ctx);
			return rc < 0 ? 1 : 0;
		}
	}
	release_picks(&ctx);
	d_free(&ctx);
	return 0;
}
#endif
