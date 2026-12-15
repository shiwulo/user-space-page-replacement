// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/upager_batch.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "upager_select_batch.h"

enum policy {
	ANON, FILE_FIRST, BALANCED, PLAN_ANON, PLAN_FILE, PLAN_BALANCED, PLAN_ONLY,
	WIDE_ANON, WIDE_FILE, WIDE_BALANCED, TRI_FULL, TRI_HALF, TRI_EARLY, TRI_LIGHT, TRI_TRIM, TRI_SLIM,
	QUAD_FULL, QUAD_HALF, TAIL_FULL, TAIL_HALF, BG_HALF, BG_WIDE, PROACTIVE_HALF, BG_DEEP, PROACTIVE_AA_FULL, PROACTIVE_AA_75, BG_RESERVE, BG_ALT, BG_SIX, BG_SIX_SPLIT, BG_FOLLOW, BG_FOLLOW_ZERO, BG_FOLLOW_EVEN, BG_FLEX, BG_COMPACT, BG_TRIM, BG_FILE, BG_SPAN, BG_SPAN_HALF, BG_SPAN_CAP, BG_SPAN_FIRST, BG_SPAN_LAST, BG_PAIR, BG_LONG, BG_LOG, BG_REUSE, BG_REUSE_ZERO, BG_REUSE_NEW, BG_REUSE_AUDIT, BG_ORDER_CACHE, BG_ORDER_WRITE, BG_WATCH_CACHE, BG_WATCH_WRITE, BG_WATCH_SPLIT, BG_KEEP_LOW, BG_KEEP_HIGH, BG_LFU, BG_LRU, BG_LFU_LIVE, BG_LRU_LIVE, BG_LFU_TWO, BG_LRU_TWO, POLICY_COUNT
};
static const char *const policies[] = {
	"anon", "file", "balanced", "plan-anon", "plan-file", "plan-balanced", "plan-only",
	"wide-anon", "wide-file", "wide-balanced", "tri-full", "tri-half", "tri-early", "tri-light", "tri-trim", "tri-slim",
	"quad-full", "quad-half", "tail-full", "tail-half", "bg-half", "bg-wide", "proactive-half", "bg-deep", "proactive-aa-full", "proactive-aa-75", "bg-reserve", "bg-alt", "bg-six", "bg-six-split", "bg-follow", "bg-follow-zero", "bg-follow-even", "bg-flex", "bg-compact", "bg-trim", "bg-file", "bg-span", "bg-span-half", "bg-span-cap", "bg-span-first", "bg-span-last", "bg-pair", "bg-long", "bg-log", "bg-reuse", "bg-reuse-zero", "bg-reuse-new", "bg-reuse-audit", "bg-order-cache", "bg-order-write", "bg-watch-cache", "bg-watch-write", "bg-watch-split", "bg-keep-low", "bg-keep-high", "bg-lfu", "bg-lru", "bg-lfu-live", "bg-lru-live", "bg-lfu-two", "bg-lru-two"
};
static const char *const names[] = {"anon", "file", "active", "active_anon"};

static int64_t now_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		return -1;
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

union wire_reply {
	struct up_quota_reply quota;
	struct up_wide_reply wide;
	struct up_tri_reply tri;
	struct up_quad_reply quad;
	struct up_direct_reply direct;
	struct up_direct_choice choice;
	struct up_direct_promote promote;
	struct up_bg_wide_reply bg;
	struct up_bg_deep_reply deep;
	struct up_bg_alt_reply alt;
	struct up_bg_six_reply six;
	struct up_bg_follow_reply follow;
	struct up_bg_flex_reply flex;
	struct up_bg_compact_reply compact;
	struct up_bg_file_reply files;
	struct up_bg_span_reply span;
	struct up_bg_pair_reply pair;
	struct up_bg_long_reply longer;
	struct up_bg_reuse_reply reuse;
	struct up_bg_order_reply ordered;
	struct up_bg_map_reply mapped;
};

/* Ordered page offsets for a single mapping, oldest first. */
static uint64_t history[32];
static unsigned history_len;

static int append_history(const char *text, unsigned start)
{
	unsigned used = start;
	for (;;) {
		uint64_t value = 0;
		unsigned digits = 0;

		if (used == 32)
			return EINVAL;
		while (*text >= '0' && *text <= '9') {
			unsigned digit = *text++ - '0';

			if (++digits > 20 || value > (UINT64_MAX - digit) / 10)
				return EINVAL;
			value = value * 10 + digit;
		}
		if (!digits)
			return EINVAL;
		history[used++] = value;
		if (!*text) {
			history_len = used;
			return 0;
		}
		if (*text++ != ',')
			return EINVAL;
	}
}

static int parse_history(const char *text)
{
	return append_history(text, 0);
}

static int history_fd = -1;

static int live_mode(enum policy p)
{
	return p == BG_LFU_LIVE || p == BG_LRU_LIVE;
}

static int valid_pipe_end(int fd, int mode)
{
	struct stat st;
	int flags = fcntl(fd, F_GETFL);

	return fd > 2 && flags >= 0 && (flags & O_NONBLOCK) &&
	       (flags & O_ACCMODE) == mode && !fstat(fd, &st) && S_ISFIFO(st.st_mode);
}

/* One atomic line before the second decision. Never wait for a producer. */
static int update_history(int fd)
{
	char line[32 * 21 + 1];
	ssize_t n = read(fd, line, sizeof(line));

	if (n < 0)
		return errno;
	if (!n || n == sizeof(line) || line[n - 1] != '\n' || memchr(line, 0, n))
		return EINVAL;
	line[n - 1] = 0;
	return append_history(line, history_len);
}

static int two_mode(enum policy p)
{
	return p == BG_LFU_TWO || p == BG_LRU_TWO;
}

static int history_mode(enum policy p)
{
	return p == BG_LFU || p == BG_LRU || live_mode(p) || two_mode(p);
}

static unsigned history_score(uint64_t index, enum policy p)
{
	unsigned count = 0, last = 0;

	for (unsigned i = 0; i < history_len; i++)
		if (history[i] == index) {
			count++;
			last = i + 1;
		}
	return (p == BG_LFU || p == BG_LFU_LIVE || p == BG_LFU_TWO ? count * 33 : 0) + last;
}

static void report_history(uint64_t gen)
{
	printf("QD_HISTORY gen=%" PRIu64 " ids=", gen);
	for (unsigned i = 0; i < history_len; i++)
		printf("%s%" PRIu64, i ? "," : "", history[i]);
	putchar('\n');
}

static int joint_mode(enum policy p)
{
	return history_mode(p) || p == BG_KEEP_LOW || p == BG_KEEP_HIGH;
}

static int split_mode(enum policy p)
{
	return joint_mode(p) || p == BG_WATCH_SPLIT;
}

static int watch_mode(enum policy p)
{
	return p == BG_WATCH_CACHE || p == BG_WATCH_WRITE || split_mode(p);
}

static int order_mode(enum policy p)
{
	return watch_mode(p) || p == BG_ORDER_CACHE || p == BG_ORDER_WRITE;
}

static struct up_bg_reuse_reply *reuse_wire(union wire_reply *buf, enum policy p)
{
	return order_mode(p) ? &buf->ordered.base : &buf->reuse;
}

static int reuse_mode(enum policy p)
{
	return order_mode(p) || p == BG_REUSE || p == BG_REUSE_ZERO || p == BG_REUSE_NEW || p == BG_REUSE_AUDIT;
}

/* Reserve slots for potential new writes in the same order as the
 * initial FIFO. A clean unmapped swap entry can already be reclaimed.
 */
static void allow_new(struct up_bg_reuse_reply *reply, const struct up_batch_offer *q)
{
	unsigned left = UP_REUSE_MAX;

	memset(reply->allow, 0, sizeof(reply->allow));
	for (unsigned w = 0; w < UP_LONG_ANON_WINDOWS && left; w++) {
		for (unsigned i = 0; i < UP_BATCH_MAX && left; i++) {
			unsigned f = q[w].flags[i];

			if ((f & (UP_BATCH_DIRTY | UP_BATCH_UNMAPPED_SWAP)) == UP_BATCH_UNMAPPED_SWAP)
				continue;
			reply->allow[w][i / 64] |= UINT64_C(1) << (i % 64);
			left--;
		}
	}
}

/* Stable partition across all IA windows. No kernel sort or comparison. */
static void order_anon(struct up_bg_order_reply *r, const struct up_batch_offer *q, enum policy p)
{
	unsigned n = 0, groups = split_mode(p) ? 3 : 2;

	allow_new(&r->base, q);
	for (unsigned pass = 0; pass < groups; pass++) {
		for (unsigned i = 0; i < UP_ORDER_SLOTS; i++) {
			unsigned f = q[i / UP_BATCH_MAX].flags[i % UP_BATCH_MAX];
			int cached = (f & (UP_BATCH_DIRTY | UP_BATCH_UNMAPPED_SWAP)) == UP_BATCH_UNMAPPED_SWAP;

			unsigned rank = cached != (p == BG_ORDER_CACHE || p == BG_WATCH_CACHE);

			if (split_mode(p)) {
				__u64 word = r->base.allow[i / UP_BATCH_MAX][i % UP_BATCH_MAX / 64];

				/* Start eligible writes, then release clean pages before the rest. */
				rank = (word >> (i % 64)) & 1 ? 0 : cached ? 1 : 2;
			}
			if (rank == pass)
				r->order[n++] = i;
		}
	}
}

static void report_order(uint64_t gen, const struct up_bg_order_reply *r)
{
	for (unsigned i = 0; i < UP_ORDER_SLOTS; i += 128) {
		printf("QD_ORDER gen=%" PRIu64 " start=%u slots=", gen, i);
		for (unsigned j = 0; j < 128; j++)
			printf("%04x", (unsigned)r->order[i + j]);
		putchar('\n');
	}
}

static int node_pages = -1;

static int follow_mode(enum policy p)
{
	return p == BG_FOLLOW || p == BG_FOLLOW_ZERO || p == BG_FOLLOW_EVEN || p == BG_FLEX;
}

static int six_mode(enum policy p)
{
	return p == BG_SIX || p == BG_SIX_SPLIT || follow_mode(p);
}

static int deep_mode(enum policy p)
{
	return p == BG_DEEP || p == BG_RESERVE || p == BG_ALT || six_mode(p);
}

static int proactive_mode(enum policy p)
{
	return p == PROACTIVE_HALF || p == PROACTIVE_AA_FULL || p == PROACTIVE_AA_75;
}

struct reply {
	struct up_batch_reply *masks;
	__u16 *anon, *file;
	size_t size;
	unsigned windows; /* per class */
	unsigned offers;
	unsigned max_budget;
	__u16 *age, *age_anon, *alt_file;
};

static struct reply reply_for(union wire_reply *buf, enum policy p)
{
	memset(buf, 0, sizeof(*buf));
	if (reuse_mode(p)) {
		struct up_bg_long_reply *base = &reuse_wire(buf, p)->base;

		/* All arms select every IA slot. The fixed prefix needs no flags.
		 */
		if (p == BG_REUSE)
			memset(buf->reuse.allow, 0xff, UP_REUSE_MAX / 8);
		return (struct reply){ base->masks, base->anon, base->file,
				       order_mode(p) ? sizeof(buf->ordered) : sizeof(buf->reuse),
				       UP_LONG_ANON_WINDOWS, UP_LONG_WINDOWS, 2048, NULL, NULL, NULL };
	}
	if (p >= BG_LONG)
		return (struct reply){ buf->longer.masks, buf->longer.anon, buf->longer.file,
				       sizeof(buf->longer), UP_LONG_ANON_WINDOWS, UP_LONG_WINDOWS,
				       2048, NULL, NULL, NULL };
	if (p == BG_PAIR)
		return (struct reply){ buf->pair.masks, buf->pair.anon, buf->pair.file,
				       sizeof(buf->pair), UP_PAIR_ANON_WINDOWS, UP_PAIR_WINDOWS,
				       2048, NULL, NULL, NULL };
	if (p >= BG_SPAN)
		return (struct reply){ buf->span.masks, NULL, buf->span.file,
				       sizeof(buf->span), UP_SPAN_WINDOWS, UP_SPAN_WINDOWS,
				       2048, NULL, NULL, NULL };
	if (p == BG_FILE)
		return (struct reply){ buf->files.masks, NULL, buf->files.file,
				       sizeof(buf->files), UP_FILE_WINDOWS, UP_FILE_WINDOWS,
				       2048, NULL, NULL, NULL };
	if (p == BG_COMPACT || p == BG_TRIM)
		return (struct reply){ buf->compact.masks, buf->compact.anon, buf->compact.file,
				       sizeof(buf->compact), 2, UP_COMPACT_WINDOWS, 512,
				       buf->compact.age, buf->compact.age_anon, NULL };
	if (p == BG_FLEX) {
		struct up_bg_flex_reply *d = &buf->flex;

		d->node_pages = 32;
		return (struct reply){ d->masks, d->anon, d->file, sizeof(*d),
				       6, UP_FLEX_WINDOWS, 2048, d->age, d->age_anon, d->alt_file };
	}
	if (six_mode(p)) {
		struct up_bg_six_reply *d = follow_mode(p) ? &buf->follow.base : &buf->six;

		/* Follow bits index the compacted active file queue. */
		if (follow_mode(p)) {
			buf->follow.node_pages = node_pages < 0 ? 32 : node_pages;
			memset(buf->follow.allow, p == BG_FOLLOW ? 0xff : p == BG_FOLLOW_EVEN ? 0x55 : 0,
			       sizeof(buf->follow.allow));
		}
		return (struct reply){ d->masks, d->anon, d->file,
				       follow_mode(p) ? sizeof(buf->follow) : sizeof(*d),
				       6, UP_BG_SIX_WINDOWS, 2048, d->age, d->age_anon, d->alt_file };
	}
	if (deep_mode(p)) {
		struct up_bg_deep_reply *d = p == BG_ALT ? &buf->alt.primary : &buf->deep;

		return (struct reply){ d->masks, d->anon, d->file,
				       p == BG_ALT ? sizeof(buf->alt) : sizeof(*d),
				       4, UP_QUAD_WINDOWS, 2048,
				       d->age, d->age_anon, p == BG_ALT ? buf->alt.alt_file : NULL };
	}
	if (p == BG_WIDE)
		return (struct reply){ buf->bg.masks, buf->bg.anon, buf->bg.file,
				       sizeof(buf->bg), 4, UP_QUAD_WINDOWS, 1024,
				       buf->bg.age, buf->bg.age_anon, NULL };
	if (p >= QUAD_FULL)
		return (struct reply){ buf->quad.masks, buf->quad.anon, buf->quad.file,
				       sizeof(buf->quad), 4, 16, 512, buf->quad.age, buf->quad.age_anon, NULL };
	if (p >= TRI_FULL)
		return (struct reply){ buf->tri.masks, buf->tri.anon, buf->tri.file,
				       sizeof(buf->tri), 4, 12, 512, buf->tri.age, NULL, NULL };
	if (p >= WIDE_ANON)
		return (struct reply){ buf->wide.masks, buf->wide.anon, buf->wide.file,
				       sizeof(buf->wide), 4, 8, 512, NULL, NULL, NULL };
	return (struct reply){ buf->quota.masks, buf->quota.anon, buf->quota.file,
			       sizeof(buf->quota), 1, 2, 512, NULL, NULL, NULL };
}

/* Keep scan-loop budgets independent of the post-scan rebalance. */
static struct reply direct_reply_for(union wire_reply *buf, enum policy p)
{
	struct up_quad_reply *q = &buf->direct.base;

	memset(buf, 0, sizeof(*buf));
	buf->direct.tail_pages = p == TAIL_FULL ? 8 : 4;
	return (struct reply){ q->masks, q->anon, q->file, sizeof(buf->direct),
			       4, UP_QUAD_WINDOWS, 512, q->age, q->age_anon, NULL };
}

static unsigned picks_per_window(enum policy p)
{
	return deep_mode(p) || p >= BG_FILE ? 448 : 384;
}

static unsigned file_picks(enum policy p, unsigned n)
{
	return p == BG_SPAN_HALF ? (n + 1) / 2 : n;
}

static int pooled, pool_files, watch_pool, cap_control, dual_choice;
static const char *pool_policy;
static int file_refs, file_actions;

/* Flex doubles the IA width and lets each class end independently. */
static unsigned flex_class(unsigned k)
{
	return k < UP_FLEX_ANON_WINDOWS ? 0 : 1 + (k - UP_FLEX_ANON_WINDOWS) / 6;
}

static unsigned flex_start(unsigned kind)
{
	return kind ? UP_FLEX_ANON_WINDOWS + (kind - 1) * 6 : 0;
}

static int prepare_flex(const struct up_batch_offer *q, struct up_bg_flex_reply *d, uint64_t last)
{
	unsigned active = 0;

	_Static_assert(UP_FLEX_WINDOWS == UP_FLEX_ANON_WINDOWS + 3 * 6, "flex classes");
	_Static_assert(UP_FOLLOW_WORDS * 64 == 6 * 448, "follow slots");
	if (q[0].seq <= last || q[0].seq > UINT64_MAX - (UP_FLEX_WINDOWS - 1))
		return EPROTO;
	memset(d->first, 0, sizeof(d->first));
	memset(d->allow, 0, sizeof(d->allow));
	for (unsigned k = 0; k < UP_FLEX_WINDOWS; k++) {
		unsigned kind = flex_class(k), window = k - flex_start(kind);
		unsigned file = kind == 1 || kind == 2;
		unsigned required = (file ? UP_BATCH_FILE : 0) | (kind >= 2 ? UP_BATCH_ACTIVE : 0);
		unsigned allowed = UP_BATCH_REFERENCED |
			(file ? 0 : UP_BATCH_DIRTY | UP_BATCH_UNMAPPED_SWAP);
		unsigned count = q[k].count, limit = kind == 2 && count > 448 ? 448 : count;
		unsigned skip = kind >= 2 && !window && count == UP_BATCH_MAX ? 64 : 0;
		uint64_t mask[UP_BATCH_WORDS];

		if (q[k].seq != q[0].seq + k || count > UP_BATCH_MAX || q[k].limit != limit ||
		    (!window && !count) || (window && count && q[k-1].count != UP_BATCH_MAX))
			return EPROTO;
		for (unsigned i = 0; i < count; i++) {
			unsigned f = q[k].flags[i];

			if ((f & ~allowed) != required)
				return EPROTO;
			if (!kind && (f & (UP_BATCH_DIRTY | UP_BATCH_UNMAPPED_SWAP)) == UP_BATCH_UNMAPPED_SWAP)
				d->first[k][i / 64] |= UINT64_C(1) << (i % 64);
		}
		if (up_select_batch(q[k].flags + skip, count - skip, limit, UP_POLICY_COLD_FIRST,
				    UINT64_C(927351) + q[k].seq, mask))
			return EPROTO;
		if (skip) {
			memmove(mask + 1, mask, (UP_BATCH_WORDS - 1) * sizeof(*mask));
			mask[0] = 0;
		}
		d->masks[k].seq = q[k].seq;
		memcpy(d->masks[k].mask, mask, sizeof(mask));
		if (kind == 2)
			for (unsigned i = 0; i < UP_BATCH_WORDS; i++)
				active += __builtin_popcountll(mask[i]);
	}
	for (unsigned i = 0; i < active; i++)
		d->allow[i / 64] |= UINT64_C(1) << (i % 64);
	for (unsigned b = 1; b <= 2048; b++) {
		d->file[b] = b / 3;
		d->anon[b] = b - d->file[b];
		d->age[b] = d->age_anon[b] = (b + 1) / 2;
	}
	return 0;
}

/* Re-evaluate the balance from the current selection on every renewal.
 * Keep the original budget as table index, even for a reduced scan.
 */
static void service_volume(struct up_bg_flex_reply *d, unsigned percent)
{
	int cached = 0;

	for (unsigned k = 0; k < UP_FLEX_ANON_WINDOWS && !cached; k++)
		for (unsigned j = 0; j < UP_BATCH_WORDS; j++)
			if (d->first[k][j] & d->masks[k].mask[j]) {
				cached = 1;
				break;
			}
	for (unsigned b = 1; b <= 2048; b++) {
		unsigned v = (b * percent + 99) / 100;
		unsigned file;

		if (cached)
			file = v / 3;
		else if (b > 1024)
			file = (v + 1) / 2;
		else if (b > 512)
			file = v - v / 3;
		else {
			file = (3 * v + 2) / 4;
			if (v > 1 && file == v)
				file--;
		}
		d->file[b] = file;
		d->anon[b] = v - file;
	}
}

/* Positional control. Keep every selected page and budget unchanged,
 * moving up to 16 window-five pages behind the first three windows.
 */
static void probe_first(struct up_bg_flex_reply *d)
{
	memset(d->first, 0, sizeof(d->first));
	for (unsigned i = 0; i < 3; i++)
		memcpy(d->first[i], d->masks[i].mask, sizeof(d->first[i]));
	d->first[5][0] = d->masks[5].mask[0] & UINT64_C(0xffff);
}

static int prepare(const struct up_batch_offer *q, struct reply r,
		   enum policy policy, uint64_t last)
{
	const int span = policy >= BG_SPAN;
	const int deep = deep_mode(policy);
	const int follow = follow_mode(policy);
	const unsigned alt_max = policy == BG_SIX_SPLIT || follow ? 1024 : 512;
	const unsigned large_file = policy == BG_DEEP ? 576 : 384;
	const int trim = policy == BG_TRIM || policy >= BG_FILE;

	if (q[0].seq <= last || q[0].seq > UINT64_MAX - (r.offers - 1))
		return EPROTO;
	for (unsigned k = 0; k < r.offers; k++) {
		unsigned kind = policy >= BG_PAIR ? k >= r.windows :
				policy >= BG_FILE ? 1 : k / r.windows;
		unsigned file = kind == 1 || kind == 2;
		unsigned required = (file ? UP_BATCH_FILE : 0) | (kind >= 2 ? UP_BATCH_ACTIVE : 0);
		uint64_t mask[8];

		unsigned count = q[k].count;
		unsigned limit = span ? file_picks(policy, count) : picks_per_window(policy);

		if (q[k].seq != q[0].seq + k || !count || count > 512 ||
		    (count != 512 && (!span || k + 1 != r.offers)) ||
		    q[k].limit != (pooled || span ? count : limit))
			return EPROTO;
		for (unsigned i = 0; i < count; i++) {
			unsigned f = q[k].flags[i];
			unsigned allowed = UP_BATCH_REFERENCED |
				(file ? 0 : UP_BATCH_DIRTY | UP_BATCH_UNMAPPED_SWAP);

			if ((f & ~allowed) != required)
				return EPROTO;
		}
		/* Allow early native active-only scans to take the LRU tail. */
		unsigned skip = kind >= 2 && k % r.windows == 0 ? 64 : 0;

		if (up_select_batch(q[k].flags + skip, count - skip, limit, UP_POLICY_COLD_FIRST,
				    UINT64_C(927351) + q[k].seq, mask))
			return EPROTO;
		if (skip) {
			memmove(mask + 1, mask, 7 * sizeof(*mask));
			mask[0] = 0;
		}
		if ((policy == BG_SPAN_FIRST && !k) || (policy >= BG_PAIR && k == r.windows))
			mask[0] &= ~UINT64_C(1);
		if (policy == BG_SPAN_LAST && k + 1 == r.offers)
			mask[(count - 1) / 64] &= ~(UINT64_C(1) << ((count - 1) % 64));
		r.masks[k].seq = q[k].seq;
		memcpy(r.masks[k].mask, mask, sizeof(mask));
	}
	if (r.age_anon) {
		for (unsigned b = 1; b <= r.max_budget; b++)
			r.age_anon[b] = policy == PROACTIVE_AA_75 ? b - b / 4 :
				(policy == QUAD_FULL || policy == TAIL_FULL || policy == PROACTIVE_AA_FULL) ? b : (b + 1) / 2;
		policy = TRI_LIGHT;
	}
	if (r.age) {
		for (unsigned b = 1; b <= r.max_budget; b++)
			r.age[b] = (policy == TRI_FULL || policy == TRI_EARLY) ? b : (b + 1) / 2;
		if (policy == TRI_TRIM || policy == TRI_SLIM) {
			for (unsigned b = 1; b <= r.max_budget; b++) {
				unsigned total = policy == TRI_TRIM ? (3 * b + 3) / 4 : (b + 1) / 2;
				unsigned file = (3 * total + 2) / 4;

				if (file == total && total > 1)
					file--;
				r.anon[b] = total - file;
				r.file[b] = file;
			}
			return 0;
		}
		policy = WIDE_FILE;
	}
	if (policy >= BG_PAIR) {
		/* Independent identity tables. Only one inactive class per pass. */
		for (unsigned b = 1; b <= r.max_budget; b++)
			r.anon[b] = r.file[b] = b;
		return 0;
	}
	if (trim) {
		for (unsigned b = 1; b <= r.max_budget; b++)
			r.file[b] = policy == BG_SPAN_CAP && b > 512 ? 0 : b;
		return 0;
	}
	if (policy == PLAN_ONLY) {
		for (unsigned b = 1; b <= 384; b++)
			r.file[b] = b;
		return 0;
	}
	if (policy >= PLAN_ANON) {
		policy -= policy >= WIDE_ANON ? WIDE_ANON : PLAN_ANON;
		r.anon[1] = policy != FILE_FIRST;
		r.file[1] = policy == FILE_FIRST;
	}
	for (unsigned b = 2; b <= r.max_budget; b++) {
		unsigned h = (3 * b + 2) / 4;

		if (r.alt_file && b >= 4 && b <= alt_max)
			r.alt_file[b] = (2 * b + 6) / 7;

		/* Scale down the file share before the large balanced pass.
		 * Leave the original tables intact for non-follow tickets.
		 */
		if (follow && b > 512 && b <= 1024) {
			r.anon[b] = b / 3;
			r.file[b] = b - r.anon[b];
			continue;
		}
		if (deep && b > 1024) {
			r.file[b] = follow ? (b + 1) / 2 : large_file;
			r.anon[b] = b - r.file[b];
			continue;
		}

		if (h >= b)
			h = b - 1;
		r.anon[b] = policy == BALANCED ? (b + 1) / 2 : policy == ANON ? h : b - h;
		r.file[b] = b - r.anon[b];
	}
	return 0;
}

static uint64_t age_hash(const __u16 *age, unsigned max_budget)
{
	uint64_t hash = UINT64_C(14695981039346656037);

	for (unsigned i = 0; i <= max_budget; i++)
		for (unsigned j = 0; j < 16; j += 8)
			hash = (hash ^ ((age[i] >> j) & 255)) * UINT64_C(1099511628211);
	return hash;
}

static void staged(uint64_t gen, const struct up_batch_offer *q, struct reply r, enum policy p)
{
	uint64_t hash = UINT64_C(14695981039346656037);

	for (unsigned i = 0; i <= r.max_budget; i++) {
		uint32_t pair = (r.anon ? r.anon[i] : 0) | ((uint32_t)r.file[i] << 16);

		for (unsigned j = 0; j < 32; j += 8)
			hash = (hash ^ ((pair >> j) & 255)) * UINT64_C(1099511628211);
	}
	unsigned capacity = 0, pair_file = 0, flex[4] = {};
	int file_only = p >= BG_FILE && p < BG_PAIR;
	for (unsigned k = 0; k < r.offers; k++) {
		unsigned kind = file_only ? 1 : k / r.windows, window = k % r.windows;

		if (p == BG_FLEX) {
			kind = flex_class(k);
			window = k - flex_start(kind);
			for (unsigned i = 0; i < UP_BATCH_WORDS; i++)
				flex[kind] += __builtin_popcountll(r.masks[k].mask[i]);
		} else if (k < r.windows)
			capacity += p >= BG_SPAN ? file_picks(p, q[k].count) : picks_per_window(p);
		else if (p >= BG_PAIR) {
			kind = 1;
			window = k - r.windows;
			for (unsigned i = 0; i < UP_BATCH_WORDS; i++)
				pair_file += __builtin_popcountll(r.masks[k].mask[i]);
		}
		printf("QD_PICK gen=%" PRIu64 " name=%s", gen, names[kind]);
		if (r.windows > 1)
			printf(" window=%u", window);
		printf(" seq=%llu flags=", q[k].seq);
		for (unsigned i = 0; i < q[k].count; i++)
			putchar("0123456789abcdef"[q[k].flags[i] & 15]);
		printf(" mask=");
		for (unsigned i = 0; i < 8; i++)
			printf("%016llx", r.masks[k].mask[i]);
		putchar('\n');
	}
	if (p == BG_SPAN_FIRST || p == BG_SPAN_LAST)
		capacity--;
	unsigned file_start = p == BG_FLEX ? flex_start(1) : file_only ? 0 : r.windows;
	unsigned active = picks_per_window(p) * r.windows;

	printf("QD_STAGED gen=%" PRIu64 " policy=%s seq_anon=%llu seq_file=%llu hash=%016" PRIx64
	       " anon=%u file=%u", gen, policies[p], file_only ? 0ULL : q[0].seq, q[file_start].seq,
	       hash, p == BG_FLEX ? flex[0] : file_only ? 0 : capacity,
	       p == BG_FLEX ? flex[1] : p >= BG_PAIR ? pair_file : capacity);
	if (r.age)
		printf(" seq_active=%llu active=%u age_hash=%016" PRIx64,
		       q[file_start + r.windows].seq, p == BG_FLEX ? flex[2] : active, age_hash(r.age, r.max_budget));
	if (r.age_anon)
		printf(" seq_active_anon=%llu active_anon=%u age_anon_hash=%016" PRIx64,
		       q[file_start + 2 * r.windows].seq, p == BG_FLEX ? flex[3] : active, age_hash(r.age_anon, r.max_budget));
	if (r.alt_file)
		printf(" alt_hash=%016" PRIx64, age_hash(r.alt_file, r.max_budget));
	putchar('\n');
}

static void report_first(uint64_t gen, const struct up_bg_flex_reply *wire)
{
	for (unsigned w = 0; w < UP_FLEX_ANON_WINDOWS; w++) {
		printf("QD_FIRST gen=%" PRIu64 " window=%u mask=", gen, w);
		for (unsigned i = 0; i < UP_BATCH_WORDS; i++)
			printf("%016llx", (unsigned long long)wire->first[w][i]);
		putchar('\n');
	}
}

static int report_follow(int fd, uint64_t gen, const __u64 *allow, unsigned pages)
{
	struct up_follow_info info, again;

	if (ioctl(fd, UP_PRE_FOLLOW_INFO, &info) || ioctl(fd, UP_PRE_FOLLOW_INFO, &again))
		return errno;
	if (memcmp(&info, &again, sizeof(info)))
		return EPROTO;
	for (unsigned i = 0; i < UP_FOLLOW_WORDS; i++)
		if (info.saved[i] & ~allow[i])
			return EPROTO;
	printf("QD_FOLLOW gen=%" PRIu64 " allow=", gen);
	for (unsigned i = 0; i < UP_FOLLOW_WORDS; i++)
		printf("%016llx", (unsigned long long)allow[i]);
	printf(" saved=");
	for (unsigned i = 0; i < UP_FOLLOW_WORDS; i++)
		printf("%016llx", (unsigned long long)info.saved[i]);
	putchar('\n');
	printf("QD_NODE_AGE gen=%" PRIu64 " pages=%u calls=%u before=%u assigned=%u "
	       "taken=%u isolated=%u aged=%u\n", gen, pages, info.calls,
	       info.node.before, info.node.assigned, info.node.taken, info.node.isolated, info.node.aged);
	return ferror(stdout) ? EIO : 0;
}

static void report_misses(uint64_t gen, const struct up_order_misses *m)
{
	const __u64 (*maps[])[UP_BATCH_WORDS] = {
		m->busy, m->mapped, m->writeback, m->dirty, m->stale, m->other
	};
	static const char *const names[] = { "busy", "mapped", "writeback", "dirty", "stale", "other" };

	for (unsigned i = 0; i < UP_LONG_ANON_WINDOWS; i++) {
		printf("QD_MISS gen=%" PRIu64 " window=%u", gen, i);
		for (unsigned k = 0; k < 6; k++) {
			printf(" %s=", names[k]);
			for (unsigned j = 0; j < UP_BATCH_WORDS; j++)
				printf("%016llx", maps[k][i][j]);
		}
		putchar('\n');
	}
}

static void report_audit(uint64_t gen, const struct up_reuse_audit *audit)
{
	const __u64 (*maps[])[UP_BATCH_WORDS] = {
		audit->mapped, audit->ready, audit->busy, audit->other
	};
	static const char *const names[] = { "mapped", "ready", "busy", "other" };

	for (unsigned i = 0; i < UP_LONG_ANON_WINDOWS; i++) {
		printf("QD_AUDIT gen=%" PRIu64 " window=%u", gen, i);
		for (unsigned k = 0; k < 4; k++) {
			printf(" %s=", names[k]);
			for (unsigned j = 0; j < UP_BATCH_WORDS; j++)
				printf("%016llx", maps[k][i][j]);
		}
		putchar('\n');
	}
}

static void report_reuse(uint64_t gen, const struct up_bg_reuse_reply *wire,
			 const struct up_reuse_info *info)
{
	const struct up_pre_stats *s = &info->retry;
	const __u64 (*maps[])[UP_BATCH_WORDS] = {
		wire->allow, info->sent, info->saved, info->consumed, info->isolated, info->reclaimed
	};
	static const char *const labels[] = {
		"allow", "sent", "saved", "consumed", "isolated", "reclaimed"
	};

	for (unsigned i = 0; i < UP_LONG_ANON_WINDOWS; i++) {
		printf("QD_REUSE gen=%" PRIu64 " window=%u", gen, i);
		for (unsigned k = 0; k < sizeof(maps) / sizeof(maps[0]); k++) {
			printf(" %s=", labels[k]);
			for (unsigned j = 0; j < UP_BATCH_WORDS; j++)
				printf("%016llx", maps[k][i][j]);
		}
		putchar('\n');
	}
	printf("QD_RETRY gen=%" PRIu64 " selected=%u taken=%u queued=%u dropped=%u "
	       "isolated=%u reclaimed=%u direct=%u kswapd=%u fallback=%llu\n",
	       gen, s->selected, s->taken, s->queued, s->dropped, s->isolated,
	       s->reclaimed, s->direct, s->kswapd, s->fallback);
}

static int report(uint64_t gen, const char *reason, unsigned waits,
		  const struct up_tail_result *ledger, unsigned classes, enum policy p,
		  const __u32 *proactive, const struct up_quota_round *more,
		  const struct up_direct_extra *extra,
		  const struct up_bg_reuse_reply *wire, const struct up_reuse_info *info)
{
	const struct up_quad_result *result = &ledger->quad;
	const struct up_quota_result *q = &result->tri.base;
	struct up_pre_stats anon = q->anon;
	const struct up_pre_stats *stats[] = {
		&anon, &q->file, &result->tri.active, &result->active_anon
	};
	unsigned out = 0, max = extra ? 128 : more ? 64 + UP_LOG_EXTRA : 64;

	if ((extra && (classes != 4 || (p != TAIL_FULL && p != TAIL_HALF))) ||
	    !!more != (p >= BG_LOG) || q->count > max ||
	    !!wire != reuse_mode(p) || !!info != reuse_mode(p))
		return EPROTO;
	if (info) {
		/* Rows already count both visits. Keep the initial ledger immutable. */
		const struct up_pre_stats *s = &info->retry;

		anon.selected += s->selected;
		anon.taken += s->taken;
		anon.queued += s->queued;
		anon.dropped += s->dropped;
		anon.isolated += s->isolated;
		anon.reclaimed += s->reclaimed;
		anon.direct += s->direct;
		anon.kswapd += s->kswapd;
		anon.fallback += s->fallback;
	}
	if (extra) {
		const struct up_quota_round zero = {};
		const struct up_age_row empty = {};

		for (unsigned i = q->count; i < max; i++) {
			const struct up_quota_round *row = i < 64 ? &q->rows[i] : &extra->rows[i - 64];
			const struct up_age_row *af = i < 64 ? &result->tri.aging[i] : &extra->active[i - 64];
			const struct up_age_row *aa = i < 64 ? &result->aging_anon[i] : &extra->active_anon[i - 64];

			if (memcmp(row, &zero, sizeof(zero)) || memcmp(af, &empty, sizeof(empty)) ||
			    memcmp(aa, &empty, sizeof(empty)))
				return EPROTO;
		}
		more = extra->rows;
	} else if (more) {
		struct up_quota_round zero = {};

		for (unsigned i = q->count > 64 ? q->count : 64; i < max; i++)
			if (memcmp(&more[i - 64], &zero, sizeof(zero)))
				return EPROTO;
	}
	printf("QD_RETIRE gen=%" PRIu64 " reason=%s waits=%u count=%u overflow=%u\n",
	       gen, reason, waits, q->count, q->overflow);
	for (unsigned i = 0; i < q->count; i++) {
		const struct up_quota_round *r = i < 64 ? &q->rows[i] : &more[i - 64];

		printf("QD_ROW gen=%" PRIu64 " idx=%u before_anon=%u before_file=%u cap_anon=%u "
		       "cap_file=%u priority=%u assigned_anon=%u assigned_file=%u taken_anon=%u "
		       "taken_file=%u isolated_anon=%u isolated_file=%u reclaimed_anon=%u "
		       "reclaimed_file=%u pageout=%u\n", gen, i, r->before_anon, r->before_file,
		       r->cap_anon, r->cap_file, r->priority, r->assigned_anon, r->assigned_file,
		       r->taken_anon, r->taken_file, r->isolated_anon, r->isolated_file,
		       r->reclaimed_anon, r->reclaimed_file, r->pageout);
		for (unsigned k = 2; (i < 64 || extra) && k < classes; k++) {
			const struct up_age_row *a;

			if (i < 64)
				a = k == 2 ? &result->tri.aging[i] : &result->aging_anon[i];
			else
				a = k == 2 ? &extra->active[i - 64] : &extra->active_anon[i - 64];

			printf("%s gen=%" PRIu64 " idx=%u before=%u assigned=%u taken=%u "
			       "isolated=%u aged=%u\n", k == 2 ? "QD_AGE" : "QD_AGE_ANON", gen, i,
			       a->before, a->assigned, a->taken, a->isolated, a->aged);
		}
		out += r->pageout;
	}
	if (p >= TAIL_FULL) {
		const struct up_age_row *a = &ledger->tail;

		printf("QD_TAIL gen=%" PRIu64 " calls=%u before=%u assigned=%u taken=%u "
		       "isolated=%u aged=%u reserved=%u\n", gen, ledger->calls, a->before,
		       a->assigned, a->taken, a->isolated, a->aged, ledger->reserved);
	}
	for (unsigned k = 0; k < classes; k++) {
		const struct up_pre_stats *s = stats[k];

		printf("QD_CLASS gen=%" PRIu64 " name=%s selected=%u taken=%u queued=%u dropped=%u "
		       "isolated=%u reclaimed=%u direct=%u kswapd=%u fallback=%llu",
		       gen, names[k], s->selected, s->taken, s->queued, s->dropped,
		       s->isolated, s->reclaimed, s->direct, s->kswapd, s->fallback);
		if (proactive_mode(p))
			printf(" proactive=%u", proactive[k]);
		putchar('\n');
		if (proactive_mode(p) && (s->direct || s->kswapd || proactive[k] != s->taken))
			return EPROTO;
	}
	if (info)
		report_reuse(gen, wire, info);
	printf("QD_DONE gen=%" PRIu64 " pageout=%u\n", gen, out);
	if (ferror(stdout))
		return EIO;
	if (p == BG_COMPACT || p >= BG_FILE || p == BG_TRIM || p == BG_HALF || p == BG_WIDE || deep_mode(p)) {
		for (unsigned k = 0; k < classes; k++)
			if (stats[k]->direct || stats[k]->kswapd != stats[k]->taken)
				return EPROTO;
	}
	return q->overflow ? EOVERFLOW : 0;
}

static int watch(int ep, int fd, unsigned mask)
{
	struct epoll_event e = { .events = mask, .data.fd = fd };

	return epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e) ? errno : 0;
}

/* Keep the pipe readable until process exit, even across retire retries. */
static volatile sig_atomic_t stop_fd;

static void request_stop(int signo)
{
	int saved = errno;

	(void)signo;
	while (write(stop_fd, "!", 1) < 0 && errno == EINTR)
		;
	errno = saved;
}

static int stop_pipe(void)
{
	struct sigaction action = { .sa_handler = request_stop, .sa_flags = SA_RESTART };
	int fds[2];

	if (pipe2(fds, O_CLOEXEC | O_NONBLOCK))
		return -1;
	stop_fd = fds[1];
	sigemptyset(&action.sa_mask);
	sigaddset(&action.sa_mask, SIGINT);
	sigaddset(&action.sa_mask, SIGTERM);
	if (sigaction(SIGINT, &action, NULL) || sigaction(SIGTERM, &action, NULL) ||
	    sigprocmask(SIG_UNBLOCK, &action.sa_mask, NULL))
		return -1;
	return fds[0];
}

enum event { TIMER, STOP, PRI };

/* The retired ticket is closed. Only the latched stop pipe can wake us. */
static int wait_stop(int sig)
{
	struct pollfd fd = { .fd = sig, .events = POLLIN };

	while (poll(&fd, 1, -1) < 0)
		if (errno != EINTR)
			return errno;
	return fd.revents & POLLIN ? 0 : EIO;
}

static int wait_event(int ep, int sig, int64_t until, enum event *why)
{
	for (;;) {
		struct epoll_event e[2];
		int64_t now = now_ms();

		if (now < 0)
			return errno;
		int n = epoll_wait(ep, e, 2, until > now ? (int)(until - now) : 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return errno;
		}
		*why = TIMER;
		for (int i = 0; i < n; i++) {
			if (e[i].events & (EPOLLERR | EPOLLHUP))
				return EIO;
			if (e[i].data.fd == sig)
				*why = STOP;
			else if (*why != STOP)
				*why = PRI;
		}
		return 0;
	}
}

static int retire_cmd(int fd, unsigned long cmd, void *q, unsigned *waits)
{
	int64_t start = now_ms();

	if (start < 0)
		return errno;
	while (ioctl(fd, cmd, q)) {
		if (errno != EAGAIN && errno != EINTR)
			return errno;
		int64_t now = now_ms();
		if (now < 0)
			return errno;
		if (now - start >= 2000 || *waits >= 2000)
			return ETIMEDOUT;
		(*waits)++;
		usleep(1000);
	}
	return 0;
}

static int retire(int fd, struct up_quota_result *q, unsigned *waits)
{
	return retire_cmd(fd, UP_PRE_QUOTA_RETIRE, q, waits);
}

static void print_bg_stop(uint64_t gen, const struct up_bg_stop *s)
{
	static const char *const names[] = {"anon", "file", "active", "active_anon"};

	printf("QD_BG_STOP gen=%llu reason=%u accepted=%u priority=%u age_mask=%u",
	       (unsigned long long)gen, s->reason, s->accepted, s->priority, s->age_mask);
	for (unsigned i = 0; i < 4; i++)
		printf(" before_%s=%llu", names[i], (unsigned long long)s->before[i]);
	printf(" cap_anon=%llu cap_file=%llu", (unsigned long long)s->cap[0],
	       (unsigned long long)s->cap[1]);
	for (unsigned i = 0; i < 4; i++)
		printf(" want_%s=%u", names[i], s->want[i]);
	for (unsigned i = 0; i < 4; i++)
		printf(" left_%s=%u", names[i], s->left[i]);
	putchar('\n');
}

static void refresh_log(uint64_t gen, uint64_t errors[3])
{
	printf("QD_REFRESH gen=%" PRIu64 " again=%" PRIu64 " busy=%" PRIu64 " intr=%" PRIu64 "\n",
	       gen, errors[0], errors[1], errors[2]);
	errors[0] = errors[1] = errors[2] = 0;
}

/* Preserve the highest ranked page(s). Frequency ties use the last access, unseen pages
 * tie in offer order. The mapping defines the coordinate system. */
static uint64_t keep_best(const struct up_batch_offer *offers, const struct reply *r,
			const uint64_t ids[UP_SPAN_WINDOWS][512], enum policy p)
{
	unsigned best = 0, slot = 0, score = 0;
	int found = 0;

	for (unsigned w = 0; w < UP_SPAN_WINDOWS; w++)
		for (unsigned i = 0; i < offers[r->windows + w].count; i++) {
			unsigned rank = history_mode(p) ? history_score(ids[w][i], p) : 0;

			if (!(r->masks[r->windows + w].mask[i / 64] & (UINT64_C(1) << (i % 64))))
				continue;
			if (!found || (history_mode(p) ? rank > score :
			    p == BG_KEEP_LOW ? ids[w][i] < ids[best][slot] :
					       ids[w][i] > ids[best][slot])) {
				found = 1;
				best = w;
				slot = i;
				score = rank;
			}
		}
	if (found)
		r->masks[r->windows + best].mask[slot / 64] &= ~(UINT64_C(1) << (slot % 64));
	return found ? ids[best][slot] : UINT64_MAX;
}

static uint64_t keep_offset(const struct up_batch_offer *offers, const struct reply *r,
			const uint64_t ids[UP_SPAN_WINDOWS][512], enum policy p)
{
	r->masks[r->windows].mask[0] |= 1;
	uint64_t best = keep_best(offers, r, ids, p);

	if (two_mode(p))
		keep_best(offers, r, ids, p);
	return best;
}

static int warm_best, retry_clock, pair_retry, mirror_retry;

static void report_map(uint64_t gen, const struct up_bg_map_reply *m)
{
	for (unsigned i = 0; i < UP_REUSE_MAX / 2; i += 128) {
		printf("QD_MAP gen=%" PRIu64 " start=%u slots=", gen, i);
		for (unsigned j = i; j < i + 128; j++)
			printf("%04x", (unsigned)m->partner[j]);
		putchar('\n');
	}
}

static void report_pairs(uint64_t gen, const struct up_retry_pairs *pairs)
{
	const __u64 *map[] = {pairs->checked, pairs->blocked, pairs->both, pairs->switched};
	const char *labels[] = {"checked", "blocked", "both", "switched"};

	printf("QD_PAIRS gen=%" PRIu64, gen);
	for (unsigned i = 0; i < 4; i++) {
		printf(" %s=", labels[i]);
		for (unsigned j = 0; j < 8; j++)
			printf("%016llx", map[i][j]);
	}
	putchar('\n');
}

static int read_stamps(int fd, struct up_retry_stamps stamps[2], int early)
{
	const unsigned long cmds[] = {UP_PRE_SAVED_NS, UP_PRE_RETRY_NS};
	struct up_retry_stamps again;

	for (unsigned i = 0; i < 2; i++) {
		int rc = ioctl(fd, cmds[i], &stamps[i]);

		if (early) {
			if (rc != -1 || errno != EAGAIN)
				return EPROTO;
			continue;
		}
		if (rc || ioctl(fd, cmds[i], &again))
			return errno;
		if (memcmp(&stamps[i], &again, sizeof(again)))
			return EPROTO;
	}
	return 0;
}

static int report_stamps(uint64_t gen, const struct up_retry_stamps stamps[2],
			 const struct up_pre_stats *retry)
{
	for (unsigned k = 0; k < 2; k++) {
		const __u64 *v = stamps[k].ns;
		unsigned size = k ? retry->taken : retry->selected;

		if (size > UP_REUSE_MAX)
			return EPROTO;
		printf("QD_CLOCK gen=%" PRIu64 " pass=%u count=%u\n", gen, k, size);
		for (unsigned j = 0; j < UP_REUSE_MAX; j++) {
			if (!!v[j] != (j < size))
				return EPROTO;
			if (j < size && (!j || v[j-1] != v[j])) {
				unsigned end = j + 1;

				while (end < size && v[end] == v[j])
					end++;
				printf("QD_STAMP gen=%" PRIu64 " pass=%u start=%u count=%u ns=%llu\n",
				       gen, k, j, end - j, v[j]);
			}
		}
	}
	return ferror(stdout) ? EIO : 0;
}

/* Optional bounded reads on the supplied mapping. No waiting in reclaim. */
static int read_best(int disk, uint64_t index)
{
	long page = sysconf(_SC_PAGESIZE);
	int rc = 0;

	if (page <= 0 || index > INT64_MAX / (uint64_t)page)
		return EOVERFLOW;
	void *scratch = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (scratch == MAP_FAILED)
		return errno;
	for (unsigned i = 0; i < 3; i++) {
		ssize_t n = pread(disk, scratch, 1, (off_t)(index * page));

		if (n != 1) {
			rc = n < 0 ? errno : EIO;
			break;
		}
	}
	if (!rc && madvise(scratch, page, MADV_COLD))
		rc = errno;
	if (munmap(scratch, page) && !rc)
		rc = errno;
	if (!rc)
		printf("QD_WARM gen=2 index=%" PRIu64 " reads=3\n", index);
	return rc;
}

static int log_offsets(const struct up_batch_offer *offers, const struct reply *reply,
		       uint64_t gen, const uint64_t ids[UP_SPAN_WINDOWS][512])
{
	unsigned base = reply->offers == UP_LONG_WINDOWS ? UP_LONG_ANON_WINDOWS : 0;

	for (unsigned w = 0; w < reply->offers - base; w++) {
		unsigned n = offers[base + w].count;

		for (unsigned j = 0; j < n; j += 32) {
			printf("QD_INDEX gen=%" PRIu64 " seq=%llu start=%u ids=", gen, offers[base + w].seq, j);
			for (unsigned k = j; k < n && k < j + 32; k++)
				printf("%s%" PRIu64, k == j ? "" : ",", ids[w][k]);
			putchar('\n');
		}
	}
	return ferror(stdout) ? EIO : 0;
}

/* Resolve indices while the offers are live. Nothing is printed on failure. */
static int file_offsets(int fd, int disk, const struct up_batch_offer *offers,
			const struct reply *reply, uint64_t gen, enum policy p, uint64_t *best)
{
	uint64_t ids[UP_SPAN_WINDOWS][512];
	unsigned base = joint_mode(p) ? UP_LONG_ANON_WINDOWS : 0;

	if (reply->offers != base + UP_SPAN_WINDOWS)
		return EPROTO;

	for (unsigned w = 0; w < UP_SPAN_WINDOWS; w++) {
		unsigned n = offers[base + w].count;

		for (unsigned j = 0; j < n; j += 64) {
			struct up_pre_indices ix = { .fd = disk, .window = base + w,
				.seq = offers[base + w].seq, .start = j };

			if (ioctl(fd, UP_PRE_INDICES, &ix))
				return errno;
			if (ix.count != (n - j < 64 ? n - j : 64))
				return EPROTO;
			memcpy(&ids[w][j], ix.index, ix.count * sizeof(ids[w][j]));
		}
	}
	if (joint_mode(p))
		*best = keep_offset(offers, reply, ids, p);
	if (history_mode(p))
		report_history(gen);
	return log_offsets(offers, reply, gen, ids);
}

static int log_times(int fd, uint64_t gen, const struct up_quota_result *ledger)
{
	struct up_scope_times times, again;
	const struct up_cluster_time zero = {};

	if (ioctl(fd, UP_PRE_SCOPE_TIMES, &times) || ioctl(fd, UP_PRE_SCOPE_TIMES, &again))
		return errno;
	if (ledger->count > 64 || memcmp(&times, &again, sizeof(times)))
		return EPROTO;
	for (unsigned i = 0; i < 64; i++) {
		const struct up_cluster_time *t = &times.first[i];

		if (i >= ledger->count ||
		    (!ledger->rows[i].taken_anon && !ledger->rows[i].taken_file)) {
			if (memcmp(&zero, t, sizeof(zero)))
				return EPROTO;
			continue;
		}
		printf("QD_CLUSTER gen=%" PRIu64 " idx=%u pid=%u cpu=%u file=%u pages=%u start_ns=%llu end_ns=%llu\n",
		       gen, i, t->pid, t->cpu, t->file, t->pages, t->start_ns, t->end_ns);
	}
	return ferror(stdout) ? EIO : 0;
}

/* Anonymous windows are resolved against the worker's bound region. */
static int sample_young, sample_file, delta_file;
static unsigned char previous_file[2048], older_file[2048];
static int use_older;
static uint64_t young_masks[8][UP_BATCH_MAX / 64];
static int epoch_fd = -1, flush_epoch, range_epoch;
static int region_fd = -1;

static int valid_epoch_fd(int fd)
{
	char path[64], target[80];
	int len, end = 0, pid;

	if (fd < 3 || (fcntl(fd, F_GETFL) & O_ACCMODE) != O_WRONLY)
		return 0;
	snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
	len = readlink(path, target, sizeof(target)-1);
	if (len < 1 || len >= (int)sizeof(target)-1)
		return 0;
	target[len] = 0;
	return sscanf(target, "/proc/%9d/clear_refs%n", &pid, &end) == 1 &&
	       end == len && pid > 1 && pid != getpid();
}

static __u64 region_ids[8][UP_BATCH_MAX];

static int region_offsets(int fd, const struct up_batch_offer *q)
{
	for (unsigned k = 0; k < 8; k++) {
		unsigned w = k < 4 ? k : k + 8;

		for (unsigned j = 0; j < UP_BATCH_MAX; j += 64) {
			struct up_pre_indices ix = { .fd = region_fd, .window = w, .seq = q[w].seq, .start = j };

			if (ioctl(fd, sample_young ? UP_PRE_REGION_YOUNG : UP_PRE_REGION_INDICES, &ix))
				return errno;
			if (ix.count != 64)
				return EPROTO;
			young_masks[k][j/64] = 0;
			for (unsigned b = 0; b < ix.count; b++) {
				if (sample_young && (ix.index[b] & UP_PRE_YOUNG_FLAG)) {
					young_masks[k][j/64] |= UINT64_C(1) << b;
					ix.index[b] &= ~UP_PRE_YOUNG_FLAG;
				}
				if (ix.index[b] >= 8192)
					return ERANGE;
			}
			memcpy(&region_ids[k][j], ix.index, sizeof(ix.index));
		}
	}
	return 0;
}

static void log_region(uint64_t gen)
{
	for (unsigned k = 0; k < 8; k++)
		for (unsigned j = 0; j < UP_BATCH_MAX; j += 64) {
			if (sample_young)
				printf("QD_YOUNG gen=%" PRIu64 " window=%u start=%u mask=%016" PRIx64 "\n",
				       gen, k < 4 ? k : k+8, j, young_masks[k][j/64]);
			printf("QD_REGION gen=%" PRIu64 " window=%u start=%u ids=", gen, k < 4 ? k : k+8, j);
			for (unsigned b = 0; b < 64; b++)
				printf("%04llx", region_ids[k][j+b]);
			putchar('\n');
		}
}

static int proactive_lane;
static unsigned anon_percent, scan_percent, start_percent;
static int auto_percent, auto_volume, adaptive_age, mapped_age;

/* Favor the less protected class for demotion. Keep the boosted target
 * within one cluster wherever the kernel lower bound permits it.
 */
static void direct_age(struct up_direct_reply *d, int protect_file)
{
	for (unsigned b = 1; b <= 512; b++) {
		unsigned half = (b + 1) / 2, more = b - b / 4;

		if (more > 32)
			more = half > 32 ? half : 32;
		d->base.age[b] = protect_file ? half : more;
		d->base.age_anon[b] = protect_file ? more : half;
	}
	d->tail_pages = protect_file ? 6 : 4;
}

/* Both queues receive at least one page when the request allows it.
 * Ties favor file. A single page always goes to file.
 */
static void split_direct(struct reply r, unsigned percent, unsigned volume)
{
	for (unsigned b = 1; b <= r.max_budget; b++) {
		unsigned total = (b * volume + 99) / 100;
		unsigned a = (total * percent + 49) / 100;

		r.anon[b] = total == 1 ? 0 : !a ? 1 : a == total ? total - 1 : a;
		r.file[b] = total - r.anon[b];
	}
}

static unsigned avoid_every;
static const char *avoid_bitmap;
static int lock_tries = -1, try_report;
static int anon_bank = -1, recent_bank, observe_bank, retain_bank;
static unsigned char previous_anon[1024], older_anon[1024];
static unsigned char exclusions[4096];

/* A private, single-use pipe between sequential owners of the same region.
 * Only mapping offsets cross the handoff. Never import a kernel ticket.
 */
static int save_heat = -1, load_heat = -1, save_file_map;
static unsigned char file_history[3][2048];

/* Preserve the full authorized file sample for handoff only. */
static int keep_file_map(const struct up_region_file_epoch *map, uint64_t gen)
{
	unsigned char *slot = file_history[(gen-1)%3];
	unsigned count = 0;

	if (map->first > 8192 || (map->first & 7))
		return ERANGE;
	for (unsigned i = 0; i < sizeof(map->accessed); i++)
		count += __builtin_popcount(map->accessed[i]);
	if (count != map->base.young[1])
		return EPROTO;
	memset(slot, 0, sizeof(file_history[0]));
	memcpy(slot + map->first/8, map->accessed, sizeof(map->accessed));
	return 0;
}
struct heat_sample {
	uint32_t version, node;
	uint64_t group;
	unsigned char file[2048], anon[1024];
};
_Static_assert(sizeof(struct heat_sample) <= PIPE_BUF, "atomic heat transfer");
static struct heat_sample last_three;

static int transfer_heat(int fd, int load, int nid, uint64_t group)
{
	struct heat_sample data;
	unsigned char extra;

	if (load) {
		if (read(fd, &data, sizeof(data)) != sizeof(data) ||
		    read(fd, &extra, 1) != 0 || data.version != 1 ||
		    data.node != (unsigned)nid || data.group != group)
			return EINVAL;
		memcpy(older_file, data.file, sizeof(older_file));
		memcpy(older_anon, data.anon, sizeof(older_anon));
		use_older = 1;
	} else {
		last_three.version = 1;
		last_three.node = nid;
		last_three.group = group;
		if (write(fd, &last_three, sizeof(last_three)) != sizeof(last_three))
			return EIO;
	}
	return 0;
}

/* Keep observations by mapping offset, independent of ticket order. */
static void remember_window(void)
{
	if (save_heat >= 0) {
		memcpy(last_three.file, older_file, sizeof(older_file));
		memcpy(last_three.anon, older_anon, sizeof(older_anon));
	}
	memcpy(older_file, previous_file, sizeof(older_file));
	memcpy(older_anon, previous_anon, sizeof(older_anon));
	memcpy(previous_file, exclusions, sizeof(previous_file));
	memset(previous_anon, 0, sizeof(previous_anon));
	for (unsigned k = 0; k < 8; k++)
		for (unsigned j = 0; j < UP_BATCH_MAX; j++) {
			unsigned page = region_ids[k][j];

			if (young_masks[k][j/64] & (UINT64_C(1) << (j%64)))
				previous_anon[page/8] |= 1U << (page%8);
		}
	if (save_heat >= 0) {
		for (unsigned i = 0; i < sizeof(previous_file); i++)
			last_three.file[i] |= previous_file[i] | older_file[i];
		for (unsigned i = 0; i < sizeof(previous_anon); i++)
			last_three.anon[i] |= previous_anon[i] | older_anon[i];
	}
}

/* The oldest observations are a preference. Fill any shortfall
 * from the end of the offer so that a short FIFO prefix stays cold.
 * Never add pages protected by the current or previous sample.
 */
struct history_spares {
	uint64_t mask[4][UP_BATCH_WORDS];
};

static unsigned fill_history(struct up_batch_reply *first,
			     const struct history_spares *spares, unsigned left)
{
	for (int k = 3; k >= 0 && left; k--)
		for (int w = UP_BATCH_WORDS - 1; w >= 0 && left; w--) {
			uint64_t bits = spares->mask[k][w];

			while (bits && left) {
				uint64_t pick = UINT64_C(1) << (63 - __builtin_clzll(bits));

				first[k].mask[w] |= pick;
				bits ^= pick;
				left--;
			}
		}
	return left;
}

static int select_anon(struct reply r)
{
	unsigned left = 0;
	struct history_spares spares;

	for (unsigned k = 0; k < 8; k++) {
		struct up_batch_reply *m = &r.masks[k < 4 ? k : k+8];
		unsigned picked = 0;

		if (k % 4 == 0) {
			memset(&spares, 0, sizeof(spares));
			left = 1536;
		}
		memset(m->mask, 0, sizeof(m->mask));
		for (unsigned j = k == 4 ? 64 : 0; j < 512 && picked < (pooled ? left : 384); j++) {
			unsigned page = region_ids[k][j];

			if (sample_young) {
				if (range_epoch == 2 && (previous_anon[page/8] & (1U << (page%8))))
					continue;
				if (young_masks[k][j/64] & (UINT64_C(1) << (j%64)))
					continue;
				if (use_older && (older_anon[page/8] & (1U << (page%8)))) {
					spares.mask[k%4][j/64] |= UINT64_C(1) << (j%64);
					continue;
				}
			} else if (!observe_bank && ((exclusions[2048 + 1024*anon_bank + page/8] |
			     previous_anon[page/8] | older_anon[page/8]) & (1U << (page%8))))
				continue;
			m->mask[j/64] |= UINT64_C(1) << (j%64);
			picked++;
		}
		if (pooled)
			left -= picked;
		if (pooled && use_older && k % 4 == 3 && left)
			left = fill_history(m - 3, &spares, left);
		if (pooled ? (k % 4 == 3 && left) : picked != 384)
			return ENOSPC;
	}
	return 0;
}

static int read_exclusions(const char *path)
{
	struct stat st;
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	int len = anon_bank < 0 ? 2048 : 4096;
	int rc = 0;

	if (fd < 0)
		return errno;
	if (fstat(fd, &st))
		rc = errno;
	else if (!S_ISREG(st.st_mode) || st.st_size != len ||
		 read(fd, exclusions, len) != len)
		rc = EINVAL;
	close(fd);
	return rc;
}

static void report_exclusions(uint64_t gen)
{
	for (unsigned i = 0; i < (anon_bank < 0 ? 2048U : 4096U); i += 256) {
		printf("QD_EXCLUDE gen=%" PRIu64 " byte=%u bits=", gen, i);
		for (unsigned j = i; j < i + 256; j++)
			printf("%02x", (unsigned)exclusions[j]);
		putchar('\n');
	}
}

static __u64 file_ids[8][UP_BATCH_MAX];

/* Count only marked pages in this ticket, across all four file windows. */
static unsigned count_marked(void)
{
	unsigned n = 0;

	for (unsigned k = 0; k < 4; k++)
		for (unsigned j = 0; j < UP_BATCH_MAX; j++) {
			uint64_t page = file_ids[k][j];

			if (!delta_file || !(previous_file[page/8] & (1U << (page%8))))
				n += (exclusions[page / 8] >> (page % 8)) & 1U;
		}
	return n;
}

static unsigned heat_percent(unsigned marked)
{
	return marked >= 96 ? 25 : 12;
}

static int select_stride(int fd, int disk, const struct up_batch_offer *q, struct reply r)
{
	unsigned left = 0;
	struct history_spares spares;

	if (sample_file)
		memset(exclusions, 0, sizeof(exclusions));
	for (unsigned k = 0; k < (mapped_age ? 8U : 4U); k++) {
		unsigned w = k + 4, selected = 0;
		if (k % 4 == 0) {
			memset(&spares, 0, sizeof(spares));
			left = 1536;
		}
		unsigned target = pool_files ? left : pooled ? 384 : q[w].limit;
		struct up_batch_reply *m = &r.masks[w];

		memset(m->mask, 0, sizeof(m->mask));
		for (unsigned j = 0; j < UP_BATCH_MAX; j += 64) {
			struct up_pre_indices ix = { .fd = disk, .window = w, .seq = q[w].seq, .start = j };

			if (sample_file)
				ix.fd = region_fd;
			if (ioctl(fd, sample_file ? UP_PRE_FILE_YOUNG : k >= 4 ? UP_PRE_ACTIVE_INDICES : UP_PRE_INDICES, &ix))
				return errno;
			if (ix.count != 64)
				return EPROTO;
			if (sample_file)
				for (unsigned i = 0; i < ix.count; i++) {
					uint64_t page = ix.index[i] & ~UP_PRE_YOUNG_FLAG;

					if (page >= 16384)
						return ERANGE;
					if (ix.index[i] & UP_PRE_YOUNG_FLAG)
						exclusions[page/8] |= 1U << (page%8);
					ix.index[i] = page;
				}
			if (avoid_bitmap)
				for (unsigned i = 0; i < ix.count; i++)
					if (ix.index[i] >= 16384)
						return ERANGE;
			memcpy(&file_ids[k][j], ix.index, sizeof(ix.index));
		}
		for (unsigned j = k == 4 ? 64 : 0; j < UP_BATCH_MAX && selected < target; j++) {
			uint64_t page = file_ids[k][j];

			if (range_epoch == 2 && (previous_file[page/8] & (1U << (page%8))))
				continue;
			if ((sample_file || avoid_bitmap) ? (exclusions[page / 8] & (1U << (page % 8))) :
			    !(page % avoid_every))
				continue;
			if (use_older && (older_file[page/8] & (1U << (page%8)))) {
				spares.mask[k%4][j/64] |= UINT64_C(1) << (j%64);
				continue;
			}
			m->mask[j / 64] |= UINT64_C(1) << (j % 64);
			selected++;
		}
		if (pool_files)
			left -= selected;
		if (pool_files && use_older && k % 4 == 3 && left)
			left = fill_history(m - 3, &spares, left);
		if (pool_files ? (k % 4 == 3 && left) : selected != target)
			return ENOSPC;
	}
	return 0;
}

static void log_stride(uint64_t gen, struct reply r)
{
	for (unsigned k = 0; k < (mapped_age ? 8U : 4U); k++) {
		for (unsigned j = 0; j < UP_BATCH_MAX; j += 32) {
			printf("QD_STRIDE gen=%" PRIu64 " window=%u start=%u mask=%08x ids=",
			       gen, k + 4, j, (unsigned)(r.masks[k + 4].mask[j / 64] >> (j % 64)));
			for (unsigned i = 0; i < 32; i++)
				printf("%016llx", file_ids[k][j + i]);
			putchar('\n');
		}
	}
}

static int serve(int ctl, int cg, int ep, int sig, enum policy p, int single, int nid, int scope, int show_stop, int refresh, int probe, int disk)
{
	static const char *const reasons[] = {"timer", "stop", "pri"};
	const int cycle = refresh && p == BG_FOLLOW;
	const int service = refresh && p == BG_FLEX;
	int conserve_file = 0;
	uint64_t errors[3] = {};
	uint64_t gen = 0, last = 0, retries = 0;
	int trim_initial = pool_policy && !strcmp(pool_policy, "feedback-start");
	int extend = trim_initial || (pool_policy && !strcmp(pool_policy, "feedback-history"));
	int feedback = extend || (pool_policy && !strcmp(pool_policy, "feedback"));
	unsigned prior_marked = 0, prior_reclaimed = 0;
	int64_t next = 0;
	enum event why;
	struct stat group = {};

	if ((save_heat >= 0 || load_heat >= 0) && fstat(cg, &group))
		return errno;
	if (load_heat >= 0 && transfer_heat(load_heat, 1, nid, group.st_ino))
		return EINVAL;
	for (;;) {
		struct up_batch_offer q[UP_FLEX_WINDOWS];
		union wire_reply buf;
		struct reply r = scope == 5 ? direct_reply_for(&buf, p) : reply_for(&buf, p);
		uint64_t best = UINT64_MAX;
		size_t bytes = r.offers * sizeof(*q);
		struct up_proactive_result result = {};
		struct up_bg_log_result log = {};
		struct up_direct_result direct = {};
		struct up_reuse_info reuse = {};
		struct up_reuse_audit audit = {};
		struct up_order_misses misses = {};
		struct up_retry_stamps stamps[2];
		struct up_retry_pairs pairs;
		unsigned waits = 0;
		int rc = wait_event(ep, sig, next, &why);

		if (rc)
			return rc;
		if (why == STOP)
			break;
		int64_t start = now_ms();
		if (start < 0)
			return errno;
		if (avoid_bitmap) {
			rc = read_exclusions(avoid_bitmap);
			if (rc)
				return rc;
		}
		struct up_node_bind node = { .cgfd = cg, .nid = nid };
		int fd = nid >= 0 ? ioctl(ctl, pooled ? UP_PRE_BIND_DIRECT_POOL :
				       lock_tries == 0 ? UP_PRE_BIND_DIRECT_ONCE :
				       lock_tries > 0 ? UP_PRE_BIND_DIRECT_TRY :
				       (auto_volume || scan_percent) ? UP_PRE_BIND_DIRECT_VOLUME :
				       scope == 5 ? UP_PRE_BIND_DIRECT_LONG :
				       scope == 4 ? UP_PRE_BIND_DIRECT_AUDIT :
				       scope == 3 ? UP_PRE_BIND_DIRECT_SCOPE :
				       scope == 2 ? UP_PRE_BIND_TIMED : scope ? UP_PRE_BIND_SCOPE : UP_PRE_BIND_NODE, &node) :
			 ioctl(ctl, proactive_mode(p) ? UP_PRE_BIND_PROACTIVE :
			       mirror_retry ? UP_PRE_BIND_BG_MAP :
			       pair_retry ? UP_PRE_BIND_BG_PARTNER :
			       retry_clock ? UP_PRE_BIND_BG_CLOCK :
			       order_mode(p) ? UP_PRE_BIND_BG_ORDER :
			       p == BG_REUSE_AUDIT ? UP_PRE_BIND_BG_AUDIT :
			       reuse_mode(p) ? UP_PRE_BIND_BG_REUSE :
			       p == BG_LOG ? UP_PRE_BIND_BG_LOG :
			       p == BG_LONG ? UP_PRE_BIND_BG_LONG :
			       p == BG_PAIR ? UP_PRE_BIND_BG_PAIR :
			       p >= BG_SPAN ? UP_PRE_BIND_BG_SPAN :
			       p == BG_FILE ? UP_PRE_BIND_BG_FILE :
			       p == BG_TRIM ? UP_PRE_BIND_BG_TRIM :
			       p == BG_COMPACT ? UP_PRE_BIND_BG_COMPACT :
			       service ? UP_PRE_BIND_BG_VOLUME :
			       p == BG_FLEX ? UP_PRE_BIND_BG_FLEX :
			       follow_mode(p) ? UP_PRE_BIND_BG_FOLLOW :
			       six_mode(p) ? UP_PRE_BIND_BG_SIX :
			       p == BG_ALT ? UP_PRE_BIND_BG_ALT :
			       deep_mode(p) ? UP_PRE_BIND_BG_DEEP :
			       p == BG_WIDE ? UP_PRE_BIND_BG_WIDE :
			       p == BG_HALF ? UP_PRE_BIND_BG_TAIL :
			       p >= TAIL_FULL ? UP_PRE_BIND_TAIL :
			       r.age_anon ? UP_PRE_BIND_QUAD :
			       p >= TRI_TRIM ? UP_PRE_BIND_BUDGET :
			       p >= TRI_EARLY ? UP_PRE_BIND_EARLY :
			       r.age ? UP_PRE_BIND_TRI : p >= WIDE_ANON ? UP_PRE_BIND_WIDE :
			       p >= PLAN_ANON ? UP_PRE_BIND_PLAN : UP_PRE_BIND_QUOTA, &cg);
		if (fd < 0) {
			if (errno != EAGAIN && errno != EBUSY && errno != EINTR)
				return errno;
			if (refresh) {
				unsigned bucket = errno == EAGAIN ? 0 : errno == EBUSY ? 1 : 2;

				if (!errors[bucket]++ && !bucket)
					printf("QD_AGAIN after=%" PRIu64 "\n", gen);
			}
			retries++;
			next = start + 50;
			continue;
		}
		unsigned lane = 2;
		unsigned lane_cmd = proactive_lane ? UP_PRE_PROACTIVE_LANE : UP_PRE_DIRECT_LANE;
		int show_lane = proactive_lane || try_report == 3;

		if (!pool_policy && show_lane &&
		    (ioctl(fd, lane_cmd, &lane) != -1 || errno != EAGAIN)) {
			close(fd);
			return EPROTO;
		}
		if (!pool_policy && try_report >= 2) {
			struct up_direct_misses early;

			if (ioctl(fd, UP_PRE_DIRECT_MISSES, &early) != -1 || errno != EAGAIN) {
				close(fd);
				return EPROTO;
			}
		}
		if (!pool_policy && try_report) {
			struct up_direct_tries early;

			if (ioctl(fd, UP_PRE_DIRECT_TRIES, &early) != -1 || errno != EAGAIN) {
				close(fd);
				return EPROTO;
			}
		}
		if (retry_clock && (read_stamps(fd, stamps, 1) ||
		    ioctl(fd, UP_PRE_RETRY_PAIRS, &pairs) != -1 ||
		    errno != (pair_retry ? EAGAIN : EOPNOTSUPP))) {
			close(fd);
			return EPROTO;
		}
		if (file_actions) {
			struct up_file_actions early;

			if (ioctl(fd, UP_PRE_FILE_ACTIONS, &early) != -1 || errno != EAGAIN) {
				close(fd);
				return EPROTO;
			}
		}
		if (file_refs) {
			struct up_file_refs early;

			if (ioctl(fd, UP_PRE_FILE_REFS, &early) != -1 || errno != EAGAIN) {
				close(fd);
				return EPROTO;
			}
		}
		if (!pool_policy && scope >= 3) {
			struct up_file_paths early;

			if (ioctl(fd, UP_PRE_FILE_PATHS, &early) != -1 ||
			    errno != (scope >= 4 ? EAGAIN : EOPNOTSUPP)) {
				close(fd);
				return EPROTO;
			}
		}
		if (scope == 2) {
			struct up_scope_times early;

			if (ioctl(fd, UP_PRE_SCOPE_TIMES, &early) != -1 || errno != EAGAIN) {
				close(fd);
				return EPROTO;
			}
		}
		ssize_t n = read(fd, q, bytes);
		if (n < 0 || (size_t)n != bytes)
			rc = n < 0 ? errno : EPROTO;
		if (!rc)
			rc = p == BG_FLEX ? prepare_flex(q, &buf.flex, last) : prepare(q, r, p, last);
		if (!rc && service)
			service_volume(&buf.flex, scan_percent);
		if (!rc && probe && p == BG_FLEX)
			probe_first(&buf.flex);
		if (!rc && order_mode(p))
			order_anon(&buf.ordered, q, p);
		if (!rc && mirror_retry) {
			for (unsigned j = 0; j < UP_REUSE_MAX / 2; j++)
				buf.mapped.partner[j] = UP_REUSE_MAX - 1 - j;
			r.size = sizeof(buf.mapped);
		}
		if (!rc && (p == BG_REUSE_NEW || p == BG_REUSE_AUDIT))
			allow_new(&buf.reuse, q);
		if (!rc && gen == 1 && live_mode(p)) {
			rc = update_history(history_fd);
			if (rc) {
				if (close(fd))
					return errno;
				printf("QD_REJECT gen=2 history_errno=%d\n", rc);
				return rc;
			}
		}
		if (!rc && (sample_file || avoid_every || avoid_bitmap))
			rc = select_stride(fd, disk, q, r);
		else if (!rc && disk >= 0)
			rc = file_offsets(fd, disk, q, &r, gen + 1, p, &best);
		if (!rc && region_fd >= 0)
			rc = region_offsets(fd, q);
		if (!rc && (sample_young || anon_bank >= 0))
			rc = select_anon(r);
		unsigned marked = 0;
		if (!rc && auto_percent) {
			marked = count_marked();
			/* Carry heat across one consumed epoch only. */
			anon_percent = heat_percent(feedback && prior_reclaimed &&
						    prior_marked > marked ? prior_marked : marked);
			if (adaptive_age)
				direct_age(&buf.direct, anon_percent == 25);
			if (auto_volume) {
				scan_percent = anon_percent == 25 && !(feedback && prior_reclaimed) ? 75 : 100;
				if (trim_initial && !gen && !marked)
					scan_percent = start_percent ? start_percent : 75;
			}
		}
		if (!rc && anon_percent)
			split_direct(r, anon_percent, scan_percent ? scan_percent : 100);
		/* Guest negative control. Native caps still apply at consumption. */
		if (!rc && cap_control && gen == 3) {
			anon_percent = 0;
			scan_percent = 100;
			for (unsigned b = 1; b <= r.max_budget; b++) {
				r.anon[b] = 0;
				r.file[b] = b;
			}
		}
		if (!rc && conserve_file)
			for (unsigned b = 4; b <= 512; b++)
				r.alt_file[b] = (b + 4) / 5;
		if (!rc && dual_choice) {
			r.size = sizeof(buf.choice);
			for (unsigned b = 0; b <= r.max_budget; b++) {
				buf.choice.prefer_anon[b] = 0;
				buf.choice.prefer_file[b] = b;
			}
			if (!pool_policy && !gen) {
				buf.choice.prefer_file[512]++;
				if (write(fd, &buf, r.size) != -1 || errno != EINVAL)
					rc = EPROTO;
				buf.choice.prefer_file[512]--;
				buf.choice.reserved = 1;
				if (write(fd, &buf, r.size) != -1 || errno != EINVAL)
					rc = EPROTO;
				buf.choice.reserved = 0;
			}
		}
		if (!rc && file_refs == 3 && !gen) {
			buf.promote.action = 2;
			if (write(fd, &buf, sizeof(buf.promote)) != -1 || errno != EINVAL)
				rc = EPROTO;
			buf.promote.action = UP_FILE_PROMOTE;
			buf.promote.reserved = 1;
			if (!rc && (write(fd, &buf, sizeof(buf.promote)) != -1 || errno != EINVAL))
				rc = EPROTO;
			buf.promote.reserved = 0;
		}
		if (!rc && file_refs > 1 && prior_reclaimed) {
			buf.promote.action = UP_FILE_PROMOTE;
			r.size = sizeof(buf.promote);
		}
		if (!rc && !pool_policy && pooled && !gen) {
			/* Same grand total, wrong boundaries for both file queues. */
			if (!(r.masks[4].mask[0] & 1) || (r.masks[8].mask[0] & 1))
				rc = EPROTO;
			else {
				r.masks[4].mask[0] ^= 1;
				r.masks[8].mask[0] ^= 1;
				if (write(fd, &buf, r.size) != -1 || errno != EINVAL)
					rc = EPROTO;
				r.masks[4].mask[0] ^= 1;
				r.masks[8].mask[0] ^= 1;
			}
		}
		if (!rc)
			rc = watch(ep, fd, EPOLLPRI);
		if (!rc)
			rc = wait_event(ep, sig, 0, &why);
		if (!rc && why != STOP) {
			n = write(fd, &buf, r.size);
			if (n < 0 || (size_t)n != r.size)
				rc = n < 0 ? errno : EPROTO;
			else if (warm_best && gen == 1)
				rc = read_best(disk, best);
		}
		if (rc || why == STOP) {
			if (close(fd) && !rc)
				return errno;
			if (rc)
				return rc;
			break;
		}
		if (show_lane && (ioctl(fd, lane_cmd, &lane) || lane > 1)) {
			close(fd);
			return EPROTO;
		}
		if (epoch_fd >= 0) {
			ssize_t wrote = write(epoch_fd, "1", 1);

			if (wrote != 1) {
				int error = wrote < 0 ? errno : EIO;

				close(fd);
				return error;
			}
		}
		if (flush_epoch && ioctl(region_fd, UP_PRE_REGION_FLUSH, NULL)) {
			int error = errno;

			close(fd);
			return error;
		}
		struct up_region_epoch epoch = {};
		struct up_region_file_epoch file_map;

		if (save_file_map) {
			if (ioctl(region_fd, UP_PRE_REGION_FILE_EPOCH, &file_map) ||
			    (rc = keep_file_map(&file_map, gen+1))) {
				int error = rc ? rc : errno;

				close(fd);
				return error;
			}
			epoch = file_map.base;
		} else if (range_epoch && ioctl(region_fd, UP_PRE_REGION_EPOCH, &epoch)) {
			int error = errno;

			close(fd);
			return error;
		}
		last = q[r.offers - 1].seq;
		if (!gen && nid >= 0)
			printf("QD_%s nid=%d\n", scope ? "SCOPE" : "NODE", nid);
		if (refresh)
			refresh_log(gen + 1, errors);
		staged(++gen, q, r, p);
		if (p == BG_FLEX)
			report_first(gen, &buf.flex);
		if (range_epoch)
			printf("QD_REARM gen=%" PRIu64 " anon=%u file=%u young_anon=%u young_file=%u\n",
			       gen, epoch.present[0], epoch.present[1], epoch.young[0], epoch.young[1]);
		if (save_file_map) {
			/* Keep every log line below the guest's 1024 byte reader. */
			for (unsigned i = 0; i < sizeof(file_map.accessed); i += 256) {
				printf("QD_FILE_MAP gen=%" PRIu64 " first=%llu byte=%u bits=", gen,
				       (unsigned long long)file_map.first, i);
				for (unsigned j = 0; j < 256; j++)
					printf("%02x", file_map.accessed[i+j]);
				putchar('\n');
			}
		}
		if (epoch_fd >= 0)
			printf("QD_EPOCH gen=%" PRIu64 " written=1\n", gen);
		if (flush_epoch)
			printf("QD_FLUSH gen=%" PRIu64 " ranges=2\n", gen);
		if (sample_file || avoid_bitmap)
			report_exclusions(gen);
		if (sample_file || avoid_every || avoid_bitmap)
			log_stride(gen, r);
		if (region_fd >= 0)
			log_region(gen);
		/* Advance only after a successful commit. */
		if (pooled && gen == 1)
			printf("QD_POOL classes=4 budget=1536 rejected=%u\n", !pool_policy ? 1U : 0U);
		if (range_epoch == 2) {
			remember_window();
			printf("QD_WINDOW gen=%" PRIu64 " previous=%" PRIu64 "\n", gen, gen-1);
		}
		if (delta_file) {
			printf("QD_DELTA gen=%" PRIu64 " previous=%" PRIu64 "\n", gen, gen-1);
			memcpy(previous_file, exclusions, sizeof(previous_file));
		}
		if (retain_bank)
			memcpy(older_anon, previous_anon, sizeof(older_anon));
		if (recent_bank)
			memcpy(previous_anon, exclusions + 2048 + 1024*anon_bank, sizeof(previous_anon));
		if (lock_tries >= 0)
			printf("QD_TRY gen=%" PRIu64 " extra=%d\n", gen, lock_tries);
		if (scope == 5)
			printf("QD_PLAN gen=%" PRIu64 " tail=%u\n", gen, buf.direct.tail_pages);
		if (auto_percent)
			printf("QD_HEAT gen=%" PRIu64 " marked=%u\n", gen, marked);
		if (extend)
			printf("QD_EXTEND gen=%" PRIu64 " extra=%d\n", gen, use_older);
		if (feedback)
			printf("QD_FEEDBACK gen=%" PRIu64 " prior_marked=%u prior_file=%u\n",
			       gen, prior_marked, prior_reclaimed);
		if (dual_choice)
			printf("QD_CHOICE gen=%" PRIu64 " file_first=1 rejected=%u\n", gen, !pool_policy && gen == 1 ? 2U : 0U);
		if (file_refs > 1)
			printf("QD_PROMOTE gen=%" PRIu64 " enabled=%u rejected=%u\n",
			       gen, prior_reclaimed ? 1U : 0U, file_refs == 3 && gen == 1 ? 2U : 0U);
		if (cap_control && gen == 4)
			puts("QD_CAP gen=4 file_only=1");
		if (anon_percent)
			printf("QD_RATIO gen=%" PRIu64 " percent=%u\n", gen, anon_percent);
		if (scan_percent)
			printf("QD_VOLUME gen=%" PRIu64 " percent=%u\n", gen, scan_percent);
		rc = wait_event(ep, sig, start + 1400, &why);
		int err = scope == 5 ? retire_cmd(fd, UP_PRE_DIRECT_RETIRE, &direct, &waits) :
			  p >= BG_LOG ? retire_cmd(fd, UP_PRE_LOG_RETIRE, &log, &waits) :
			  proactive_mode(p) ? retire_cmd(fd, UP_PRE_PROACTIVE_RETIRE, &result, &waits) :
			  p >= TAIL_FULL ? retire_cmd(fd, UP_PRE_TAIL_RETIRE, &result.base, &waits) :
			  r.age_anon ? retire_cmd(fd, UP_PRE_QUAD_RETIRE, &result.base.quad, &waits) :
			  r.age ? retire_cmd(fd, UP_PRE_TRI_RETIRE, &result.base.quad.tri, &waits) :
			  retire(fd, &result.base.quad.tri.base, &waits);
		struct up_bg_stop stop = {}, repeat = {};

		if (!err && reuse_mode(p)) {
			struct up_reuse_info again;

			if (ioctl(fd, UP_PRE_REUSE_INFO, &reuse) || ioctl(fd, UP_PRE_REUSE_INFO, &again))
				err = errno;
			else if (memcmp(&reuse, &again, sizeof(reuse)))
				err = EPROTO;
		}
		if (!err && retry_clock)
			err = read_stamps(fd, stamps, 0);
		if (!err && pair_retry) {
			struct up_retry_pairs again;

			if (ioctl(fd, UP_PRE_RETRY_PAIRS, &pairs) || ioctl(fd, UP_PRE_RETRY_PAIRS, &again))
				err = errno;
			else if (memcmp(&pairs, &again, sizeof(pairs)))
				err = EPROTO;
		}
		if (!err && watch_mode(p)) {
			struct up_order_misses again;

			if (ioctl(fd, UP_PRE_ORDER_MISSES, &misses) ||
			    ioctl(fd, UP_PRE_ORDER_MISSES, &again))
				err = errno;
			else if (memcmp(&misses, &again, sizeof(misses)))
				err = EPROTO;
		}
		if (!err && p == BG_REUSE_AUDIT) {
			struct up_reuse_audit again;

			if (ioctl(fd, UP_PRE_REUSE_AUDIT, &audit) ||
			    ioctl(fd, UP_PRE_REUSE_AUDIT, &again))
				err = errno;
			else if (memcmp(&audit, &again, sizeof(audit)))
				err = EPROTO;
		}
		if (!err && follow_mode(p))
			err = p == BG_FLEX ? report_follow(fd, gen, buf.flex.allow, buf.flex.node_pages) :
				report_follow(fd, gen, buf.follow.allow, buf.follow.node_pages);
		if (!err && show_stop) {
			if (ioctl(fd, UP_PRE_BG_STOP, &stop) || ioctl(fd, UP_PRE_BG_STOP, &repeat))
				err = errno;
			else if (memcmp(&stop, &repeat, sizeof(stop)))
				err = EPROTO;
		}
		if (!err && show_lane) {
			unsigned after;

			if (ioctl(fd, lane_cmd, &after) || after != lane)
				err = EPROTO;
			else
				printf("QD_LANE gen=%" PRIu64 " slot=%u\n", gen, lane);
		}
		if (!err && try_report >= 2) {
			struct up_direct_misses a, b;

			if (ioctl(fd, UP_PRE_DIRECT_MISSES, &a) || ioctl(fd, UP_PRE_DIRECT_MISSES, &b))
				err = errno;
			else if (memcmp(&a, &b, sizeof(a)))
				err = EPROTO;
			else
				printf("QD_EXHAUST gen=%" PRIu64 " passes=%llu tails=%llu anon=%llu file=%llu "
				       "active=%llu active_anon=%llu\n", gen, a.passes, a.tails, a.anon, a.file,
				       a.active, a.active_anon);
		}
		if (!err && try_report) {
			struct up_direct_tries a, b;

			if (ioctl(fd, UP_PRE_DIRECT_TRIES, &a) || ioctl(fd, UP_PRE_DIRECT_TRIES, &b))
				err = errno;
			else if (memcmp(&a, &b, sizeof(a)))
				err = EPROTO;
			else
				for (unsigned i = 0; i < 4; i++)
					printf("QD_ACQUIRED gen=%" PRIu64 " depth=%u scan=%llu tail=%llu\n",
					       gen, i+1, (unsigned long long)a.scan[i], (unsigned long long)a.tail[i]);
		}
		if (!err && scope >= 4) {
			struct up_file_paths paths, again;

			if (ioctl(fd, UP_PRE_FILE_PATHS, &paths) || ioctl(fd, UP_PRE_FILE_PATHS, &again))
				err = errno;
			else if (memcmp(&paths, &again, sizeof(paths)))
				err = EPROTO;
			else
				printf("QD_PATHS gen=%" PRIu64 " freed=%u kept=%u busy=%u referenced=%u "
				       "unmap=%u missing=%u remove_failed=%u\n", gen, paths.freed, paths.kept,
				       paths.busy, paths.referenced, paths.unmap, paths.missing, paths.remove_failed);
		}
		if (!err && file_refs) {
			struct up_file_refs refs, again;

			if (ioctl(fd, UP_PRE_FILE_REFS, &refs) || ioctl(fd, UP_PRE_FILE_REFS, &again))
				err = errno;
			else if (memcmp(&refs, &again, sizeof(refs)))
				err = EPROTO;
			else
				printf("QD_REFS gen=%" PRIu64 " locked=%u indeterminate=%u positive=%u\n",
				       gen, refs.locked, refs.indeterminate, refs.positive);
		}
		if (!err && file_actions) {
			struct up_file_actions counts, again;

			if (ioctl(fd, UP_PRE_FILE_ACTIONS, &counts) ||
			    ioctl(fd, UP_PRE_FILE_ACTIONS, &again))
				err = errno;
			else if (memcmp(&counts, &again, sizeof(counts)) ||
				 counts.promoted != (file_refs > 1 && prior_reclaimed ? counts.eligible : 0))
				err = EPROTO;
			else
				printf("QD_ACTIONS gen=%" PRIu64 " eligible=%u promoted=%u\n",
				       gen, counts.eligible, counts.promoted);
		}
		if (!err && scope == 2)
			err = log_times(fd, gen, &result.base.quad.tri.base);
		if (close(fd) && !rc)
			rc = errno;
		if (err)
			return err;
		if (rc)
			return rc;
		if (mirror_retry)
			report_map(gen, &buf.mapped);
		if (pair_retry)
			report_pairs(gen, &pairs);
		if (order_mode(p))
			report_order(gen, &buf.ordered);
		rc = report(gen, reasons[why], waits,
			    scope == 5 ? &direct.base : p >= BG_LOG ? &log.base : &result.base,
			    p >= BG_FILE || p == BG_FLEX ? 4 : r.offers / r.windows, p, result.proactive,
			    p >= BG_LOG ? log.more : NULL, scope == 5 ? &direct.extra : NULL,
			    reuse_mode(p) ? reuse_wire(&buf, p) : NULL,
			    reuse_mode(p) ? &reuse : NULL);
		if (rc)
			return rc;
		if (feedback) {
			prior_marked = marked;
			prior_reclaimed = direct.base.quad.tri.base.file.reclaimed;
			use_older = extend && prior_reclaimed;
		}
		if (show_stop)
			print_bg_stop(gen, &stop);
		if (p == BG_REUSE_AUDIT)
			report_audit(gen, &audit);
		if (watch_mode(p))
			report_misses(gen, &misses);
		if (retry_clock) {
			rc = report_stamps(gen, stamps, &reuse.retry);
			if (rc)
				return rc;
		}
		/* Only a completed main scan changes the next cycle's layout. */
		if (cycle && result.base.quad.tri.base.count)
			p = BG_FLEX;
		if (refresh && p == BG_ALT && why == PRI)
			conserve_file = stop.left[1] < stop.left[0];
		if (why == STOP)
			break;
		if (!refresh && (single || p == BG_COMPACT || p >= BG_FILE || p == BG_TRIM || p == BG_HALF || p == BG_WIDE || deep_mode(p)) && gen == 2) {
			rc = wait_stop(sig);
			if (rc)
				return rc;
			break;
		}
		next = 0;
		/* Give the native pass that ended this plan a head start.
		 * This is a cooldown, not a completion notification.
		 */
		if (p >= PLAN_ANON && why == PRI) {
			next = now_ms();
			if (next < 0)
				return errno;
			next += 50;
		}
	}
	if (save_file_map)
		for (unsigned i = 0; i < sizeof(last_three.file); i++)
			last_three.file[i] = file_history[0][i] | file_history[1][i] | file_history[2][i];
	if (save_heat >= 0 && (!gen || transfer_heat(save_heat, 0, nid, group.st_ino)))
		return EIO;
	if (refresh)
		refresh_log(0, errors);
	printf("QD_STOP staged=%" PRIu64 " retired=%" PRIu64 " retries=%" PRIu64 "\n",
	       gen, gen, retries);
	return ferror(stdout) ? EIO : 0;
}

static int parse_node(const char *s)
{
	int n = 0;

	if (!*s || (*s == '0' && s[1]))
		return -1;
	for (; *s; s++) {
		if (*s < '0' || *s > '9')
			return -1;
		int digit = *s - '0';

		if (n > (INT_MAX - digit) / 10)
			return -1;
		n = 10 * n + digit;
	}
	return n;
}

int main(int argc, char **argv)
{
	const char *path = NULL, *name = NULL, *mapping = NULL, *events = NULL;
	mirror_retry = argc > 1 && !strcmp(argv[argc - 1], "--retry-mirror");
	pair_retry = mirror_retry || (argc > 1 && !strcmp(argv[argc - 1], "--retry-pair"));
	retry_clock = pair_retry || (argc > 1 && !strcmp(argv[argc - 1], "--retry-clock"));
	argc -= retry_clock;
	warm_best = argc == 10 && !strcmp(argv[9], "--warm-best");
	int single = warm_best || ((argc == 6 || argc == 8 || argc == 10 || argc == 12 || argc == 14 || argc == 16 || argc == 18 || argc == 20) && !strcmp(argv[argc - 1], "--single-wave"));
	int nid = -1, scope = 0, i;
	enum policy p;

	for (i = 1; i + 1 < argc - single; i += 2) {
		if (!strcmp(argv[i], "--cgroup") && !path)
			path = argv[i + 1];
		else if (!strcmp(argv[i], "--history-fd") && history_fd < 0) {
			history_fd = parse_node(argv[i + 1]);
			if (!valid_pipe_end(history_fd, O_RDONLY))
				break;
		} else if (!strcmp(argv[i], "--history") && !events)
			events = argv[i + 1];
		else if (!strcmp(argv[i], "--mapping") && !mapping)
			mapping = argv[i + 1];
		else if (!strcmp(argv[i], "--avoid-bitmap") && !avoid_bitmap && !avoid_every)
			avoid_bitmap = argv[i+1];
		else if ((!strcmp(argv[i], "--retain-bank") || !strcmp(argv[i], "--observe-bank") || !strcmp(argv[i], "--anon-bank") || !strcmp(argv[i], "--recent-bank")) &&
			 anon_bank < 0) {
			retain_bank = !strcmp(argv[i], "--retain-bank");
			observe_bank = !strcmp(argv[i], "--observe-bank");
			recent_bank = retain_bank || !strcmp(argv[i], "--recent-bank");
			anon_bank = parse_node(argv[i+1]);
			if (anon_bank < 0 || anon_bank > 1)
				return 2;
		} else if (!strcmp(argv[i], "--sample-file") && !sample_file &&
			   (!strcmp(argv[i+1], "1") || !strcmp(argv[i+1], "delta"))) {
			delta_file = !strcmp(argv[i+1], "delta");
			sample_file = 1;
		} else if (!strcmp(argv[i], "--sample-young") && !sample_young && !strcmp(argv[i+1], "1")) {
			sample_young = 1;
		} else if (!strcmp(argv[i], "--try-report") && !try_report &&
			   (!strcmp(argv[i+1], "1") || !strcmp(argv[i+1], "both") || !strcmp(argv[i+1], "lane"))) {
			try_report = !strcmp(argv[i+1], "lane") ? 3 : !strcmp(argv[i+1], "both") ? 2 : 1;
		} else if (!strcmp(argv[i], "--lock-tries") && lock_tries < 0 &&
			   (!strcmp(argv[i+1], "4") || !strcmp(argv[i+1], "0"))) {
			lock_tries = argv[i+1][0] - '0';
		} else if (!strcmp(argv[i], "--file-actions") && !file_actions && !strcmp(argv[i+1], "1")) {
			file_actions = 1;
		} else if (!strcmp(argv[i], "--file-refs") && !file_refs &&
			   (!strcmp(argv[i+1], "1") || !strcmp(argv[i+1], "promote") ||
			    !strcmp(argv[i+1], "promote-test"))) {
			file_refs = !strcmp(argv[i+1], "1") ? 1 :
				    !strcmp(argv[i+1], "promote") ? 2 : 3;
		} else if (!strcmp(argv[i], "--pool-policy") && !pool_policy &&
			   (!strcmp(argv[i+1], "feedback-start") || !strcmp(argv[i+1], "feedback-history") ||
			    !strcmp(argv[i+1], "feedback") || !strcmp(argv[i+1], "file-first") || !strcmp(argv[i+1], "adaptive"))) {
			pool_policy = argv[i+1];
		} else if (!strcmp(argv[i], "--range-epoch") && !range_epoch &&
			   (!strcmp(argv[i+1], "1") || !strcmp(argv[i+1], "2") ||
			    !strcmp(argv[i+1], "pool") || !strcmp(argv[i+1], "all") || !strcmp(argv[i+1], "watch") ||
			    !strcmp(argv[i+1], "cap") || !strcmp(argv[i+1], "choice"))) {
			dual_choice = !strcmp(argv[i+1], "choice");
			cap_control = !strcmp(argv[i+1], "cap");
			watch_pool = dual_choice || cap_control || !strcmp(argv[i+1], "watch");
			pool_files = watch_pool || !strcmp(argv[i+1], "all");
			pooled = pool_files || !strcmp(argv[i+1], "pool");
			range_epoch = pooled ? 2 : argv[i+1][0] - '0';
		} else if (!strcmp(argv[i], "--flush-epoch") && !flush_epoch && !strcmp(argv[i+1], "1")) {
			flush_epoch = 1;
		} else if (!strcmp(argv[i], "--start-percent") && !start_percent) {
			int percent = parse_node(argv[i+1]);

			if (percent < 50 || percent > 100)
				return 2;
			start_percent = percent;
		} else if ((!strcmp(argv[i], "--save-heat") || !strcmp(argv[i], "--save-file-map")) &&
			   save_heat < 0) {
			save_file_map = !strcmp(argv[i], "--save-file-map");
			save_heat = parse_node(argv[i+1]);
			if (!valid_pipe_end(save_heat, O_WRONLY))
				return 2;
		} else if (!strcmp(argv[i], "--load-heat") && load_heat < 0) {
			load_heat = parse_node(argv[i+1]);
			if (!valid_pipe_end(load_heat, O_RDONLY))
				return 2;
		} else if (!strcmp(argv[i], "--epoch-fd") && epoch_fd < 0) {
			epoch_fd = parse_node(argv[i+1]);
			if (!valid_epoch_fd(epoch_fd))
				return 2;
		} else if (!strcmp(argv[i], "--region-fd") && region_fd < 0) {
			region_fd = parse_node(argv[i+1]);
			if (region_fd < 0)
				return 2;
		} else if (!strcmp(argv[i], "--age") && !adaptive_age &&
			 (!strcmp(argv[i+1], "auto") || !strcmp(argv[i+1], "mapped"))) {
			adaptive_age = 1;
			mapped_age = !strcmp(argv[i+1], "mapped");
		}
		else if (!strcmp(argv[i], "--scan-percent") && !scan_percent && !auto_volume) {
			if (!strcmp(argv[i + 1], "auto")) {
				auto_volume = 1;
				continue;
			}
			int percent = parse_node(argv[i + 1]);

			if (percent < 50 || percent > 100)
				return 2;
			scan_percent = percent;
		} else if (!strcmp(argv[i], "--anon-percent") && !anon_percent && !auto_percent) {
			if (!strcmp(argv[i + 1], "auto")) {
				auto_percent = 1;
				continue;
			}
			int percent = parse_node(argv[i + 1]);

			if (percent < 1 || percent > 99)
				return 2;
			anon_percent = percent;
		} else if (!strcmp(argv[i], "--avoid-every") && !avoid_every && !avoid_bitmap) {
			int step = parse_node(argv[i + 1]);

			if (step < 4)
				return 2;
			avoid_every = step;
		} else if (!strcmp(argv[i], "--node-pages") && node_pages < 0) {
			node_pages = parse_node(argv[i + 1]);
			if (node_pages < 0 || node_pages > 32)
				return 2;
		} else if (!strcmp(argv[i], "--policy") && !name)
			name = argv[i + 1];
		else if ((!strcmp(argv[i], "--node") || !strcmp(argv[i], "--scope") || !strcmp(argv[i], "--timed-scope") || !strcmp(argv[i], "--lane-scope") ||
			  !strcmp(argv[i], "--direct-scope") || !strcmp(argv[i], "--direct-audit") ||
			  !strcmp(argv[i], "--direct-long")) && nid < 0) {
			proactive_lane = !strcmp(argv[i], "--lane-scope");
			scope = !strcmp(argv[i], "--direct-long") ? 5 :
				!strcmp(argv[i], "--direct-audit") ? 4 : !strcmp(argv[i], "--direct-scope") ? 3 :
				(proactive_lane || !strcmp(argv[i], "--timed-scope")) ? 2 : !strcmp(argv[i], "--scope");
			nid = parse_node(argv[i + 1]);
			if (nid < 0)
				break;
		} else {
			break;
		}
	}
	if ((save_heat >= 0 && (!pool_policy || strcmp(pool_policy, "feedback-history"))) ||
	    ((start_percent || load_heat >= 0) && (!pool_policy || strcmp(pool_policy, "feedback-start"))))
		return 2;
	if (file_refs > 1 && (!pool_policy || (strcmp(pool_policy, "feedback") &&
					       strcmp(pool_policy, "feedback-history") &&
					       strcmp(pool_policy, "feedback-start"))))
		return 2;
	if ((file_actions && !file_refs) || (file_refs && !pool_policy))
		return 2;
	if (pool_policy) {
		if (pooled || range_epoch != 2 || !mapped_age || lock_tries != 0)
			return 2;
		pooled = pool_files = watch_pool = 1;
		dual_choice = strcmp(pool_policy, "adaptive") != 0;
	}
	int probe = name && !strcmp(name, "bg-cycle-probe");
	int cycle = probe || (name && !strcmp(name, "bg-cycle"));
	int service = name && !strcmp(name, "bg-service");
	int refresh = cycle || service || (name && !strcmp(name, "bg-refresh"));
	if (service) {
		/* This mode accepts no fixture, history or placement options. */
		if (single || retry_clock || auto_volume || i != argc)
			return 2;
		for (int k = 1; k < argc; k += 2)
			if (strcmp(argv[k], "--cgroup") && strcmp(argv[k], "--policy") &&
			    strcmp(argv[k], "--scan-percent"))
				return 2;
		if (!scan_percent)
			scan_percent = 100;
		name = "bg-flex";
	} else if (refresh)
		name = cycle ? "bg-follow" : "bg-alt";
	int show_stop = name && !strcmp(name, "bg-stop");
	if (show_stop)
		name = "bg-deep";
	if (name && !strcmp(name, "bg-compact-stop")) {
		show_stop = 1;
		name = "bg-compact";
	}
	for (p = ANON; p < POLICY_COUNT && name && strcmp(name, policies[p]); p++)
		;
	if ((p == BG_FLEX && !service) || (cycle && node_pages >= 0 && node_pages != 32) ||
	    (node_pages >= 0 && !follow_mode(p)) ||
	    (retry_clock && !watch_mode(p)) || (warm_best && !two_mode(p)) || (history_fd >= 0) != live_mode(p) || !!events != history_mode(p) || (events && parse_history(events)) ||
	    (pooled && lock_tries != 0) || (range_epoch && (epoch_fd >= 0 || !sample_file || delta_file)) || (flush_epoch && epoch_fd < 0) || (epoch_fd >= 0 && (!sample_file || delta_file || epoch_fd == region_fd)) ||
	    (sample_young && (region_fd < 0 || anon_bank >= 0)) || (try_report && lock_tries < 0) || (lock_tries >= 0 && !auto_volume) || (anon_bank >= 0 && region_fd < 0) || (region_fd >= 0 && !mapped_age) || (adaptive_age && (!auto_volume || p != TAIL_HALF)) || (auto_volume && !auto_percent) || (scan_percent && !service && !anon_percent && !auto_percent) ||
	    ((anon_percent || auto_percent) && scope != 5) || ((avoid_every || avoid_bitmap) && scope < 4) || (scope == 5 && !avoid_bitmap && !sample_file) ||
	    (sample_file && (!sample_young || avoid_every || avoid_bitmap || mapping)) ||
	    !!mapping != (avoid_bitmap || avoid_every || joint_mode(p) || p == BG_SPAN_FIRST || p == BG_SPAN_LAST) ||
	    (refresh && single) || i != argc - single || !path || !name || p >= POLICY_COUNT ||
	    (scope >= 3 ? (p != TAIL_HALF && p != TAIL_FULL) : nid >= 0 && !proactive_mode(p))) {
		fprintf(stderr, "usage: upager-quota --cgroup PATH --policy "
			"file|anon|balanced|plan-file|plan-anon|plan-balanced|plan-only|wide-file|wide-anon|wide-balanced|tri-full|tri-half|tri-early|tri-light|tri-trim|tri-slim|quad-full|quad-half|tail-full|tail-half|bg-half|bg-wide|proactive-half|bg-deep|bg-stop|bg-reserve|bg-alt|bg-six|bg-six-split|bg-follow|bg-follow-zero|bg-follow-even|bg-cycle|bg-cycle-probe|bg-service|bg-compact|bg-trim|bg-file|bg-span|bg-span-half|bg-span-cap|bg-span-first|bg-span-last|bg-pair|bg-long|bg-log|bg-reuse|bg-reuse-zero|bg-reuse-new|bg-reuse-audit|bg-order-cache|bg-order-write|bg-watch-cache|bg-watch-write|bg-watch-split|bg-keep-low|bg-keep-high|bg-lfu|bg-lru|bg-lfu-live|bg-lru-live|bg-lfu-two|bg-lru-two|bg-compact-stop|bg-refresh|proactive-aa-full|proactive-aa-75 [--node-pages 0..32 (follow policies only, 0 uses native node aging)] [--node N | --scope N | --timed-scope N | --lane-scope N (proactive policies only) | --direct-scope N | --direct-audit N | --direct-long N (requires bitmap) (tail policies only)] [--mapping PATH (file retention)] [--region-fd FD (requires mapped)] [--sample-file 1 --sample-young 1 --lock-tries 0 --range-epoch 2 --pool-policy adaptive|file-first|feedback|feedback-history|feedback-start] [--start-percent 50..100] [--save-heat FD | --save-file-map FD | --load-heat FD] [--file-refs 1|promote (promote requires feedback, feedback-history or feedback-start)] [--file-actions 1 (requires file-refs)] [--anon-bank or --recent-bank 0|1 (requires region fd and 4096-byte bitmap)] [--age auto|mapped (requires tail-half and automatic scan)] [--scan-percent 50..100|auto (auto requires --anon-percent auto, bg-service accepts 50..100 only, default 100)] [--anon-percent auto|1..99 (direct-long only)] [--avoid-every N | --avoid-bitmap PATH (direct audit)] [--history PAGE,... (LFU/LRU only)] [--history-fd FD (live only)] [--single-wave | --warm-best (two only)] [--retry-clock | --retry-pair | --retry-mirror]\n");
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	int sig = stop_pipe();
	if (sig < 0)
		goto fail;
	int ep = epoll_create1(EPOLL_CLOEXEC);
	if (ep < 0)
		goto fail;
	int cg = open(path, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
	if (cg < 0)
		goto fail;
	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	if (ctl < 0)
		goto fail;
	int disk = mapping ? open(mapping, O_RDONLY | O_CLOEXEC) : -1;
	if (mapping && disk < 0)
		goto fail;
	int rc = watch(ep, sig, EPOLLIN);
	if (!rc)
		rc = serve(ctl, cg, ep, sig, p, single, nid, scope, watch_pool || show_stop || p >= BG_FILE || p == BG_TRIM || p == BG_RESERVE || p == BG_ALT || six_mode(p), refresh, probe, disk);
	if (disk >= 0)
		close(disk);
	close(ctl);
	close(cg);
	close(ep);
	if (!rc)
		return 0;
	errno = rc;
fail:
	perror("upager-quota");
	return 1;
}
