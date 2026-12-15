// SPDX-License-Identifier: GPL-2.0
/* Synthetic offers/results. No daemon main, filesystem, ioctl or guest. */
#define main quota_daemon_main
#include "upager-quota.c"
#undef main
#include <assert.h>

static void reuse_sample(struct up_reuse_info *info, struct up_quota_result *z,
			 enum policy policy, unsigned gen)
{
	struct up_pre_stats *s = &info->retry;

	/* Leave 150 initial IA slots for a 686-page reservation. Only
	 * the positive arm has 536 saved pages to complete that row.
	 */
	if (gen == 3) {
		const unsigned file[] = {2048, 1}, anon[] = {2048, 1386, 686};

		z->count = policy != BG_REUSE_ZERO ? 5 : 4;
		for (unsigned i = 0; i < z->count; i++) {
			struct up_quota_round *row = &z->rows[i];

			row->priority = 1;
			if (i < 2) {
				row->before_file = row->cap_file = row->assigned_file = file[i];
				row->taken_file = row->isolated_file = row->reclaimed_file = file[i];
				z->file.taken += file[i];
			} else {
				unsigned n = anon[i - 2];

				row->before_anon = row->cap_anon = row->assigned_anon = n;
				row->taken_anon = row->isolated_anon = n;
				row->pageout = i == 4 ? 150 : n;
				row->reclaimed_anon = n - row->pageout;
				z->anon.taken += row->pageout;
				s->taken += row->reclaimed_anon;
			}
		}
		z->anon.isolated = z->anon.kswapd = z->anon.taken;
		z->file.isolated = z->file.kswapd = z->file.reclaimed = z->file.taken;
	}
	for (unsigned i = 0; i < z->anon.taken; i++) {
		unsigned w = i / 512, j = i % 512 / 64;
		uint64_t bit = UINT64_C(1) << (i % 64);

		info->sent[w][j] |= bit;
		if (policy != BG_REUSE_ZERO && i < 1024) {
			info->saved[w][j] |= bit;
			s->selected++;
		}
		if (i < s->taken) {
			info->consumed[w][j] |= bit;
			info->isolated[w][j] |= bit;
			info->reclaimed[w][j] |= bit;
		}
	}
	s->isolated = s->reclaimed = s->kswapd = s->taken;
	s->queued = s->selected - s->taken;
	assert(s->selected == (policy != BG_REUSE_ZERO && z->count ? 1024U : 0));
	assert(s->taken == (policy != BG_REUSE_ZERO && gen == 3 ? 536U : 0));
}

static void pair_sample(enum policy policy, unsigned gen)
{
	struct up_batch_offer q[UP_LONG_WINDOWS] = {};
	struct up_quota_round more[UP_LOG_EXTRA] = {};
	_Static_assert(_IOC_NR(UP_PRE_LOG_RETIRE) == 52, "extended ledger");
	unsigned count = gen == 1 ? 1 : gen == 2 ? 333 : gen == 3 ? 511 : 512;
	union wire_reply buf;
	struct reply r = reply_for(&buf, policy);
	struct up_tail_result ledger = {};
	struct up_quota_result *z = &ledger.quad.tri.base;
	struct up_bg_stop stop = {};
	struct up_reuse_info reuse = {};
	__u32 proactive[4] = {};

	_Static_assert(_IOC_NR(UP_PRE_BIND_BG_PAIR) == 49, "pair bind");
	_Static_assert(_IOC_NR(UP_PRE_BIND_BG_LONG) == 50, "long bind");
	_Static_assert(_IOC_NR(UP_PRE_BIND_BG_REUSE) == 59, "reuse bind");
	_Static_assert(_IOC_NR(UP_PRE_REUSE_INFO) == 60, "reuse info");
	unsigned last = r.offers - 1;
	assert(r.windows == (policy >= BG_LONG ? 7U : 5U) && r.offers == r.windows + 6);
	assert(r.max_budget == 2048 && r.size == (order_mode(policy) ? 16752U : reuse_mode(policy) ? 9584U :
					  policy >= BG_LONG ? 9136U : 8992U));
	assert(r.anon && r.file && !r.age && !r.age_anon);
	unsigned ia_flags = UP_BATCH_DIRTY | (reuse_mode(policy) ? 0 : UP_BATCH_UNMAPPED_SWAP);
	for (unsigned i = 0; i < r.offers; i++) {
		q[i].seq = r.offers * (gen - 1) + 1 + i;
		q[i].limit = q[i].count = i == last ? count : 512;
		for (unsigned j = 0; j < q[i].count; j++)
			q[i].flags[j] = (i < r.windows ? ia_flags : UP_BATCH_FILE) |
					(j % 4 ? 0 : UP_BATCH_REFERENCED);
	}
	for (unsigned i = 0; i < r.offers; i++) {
		q[i].flags[0] ^= UP_BATCH_FILE;
		assert(prepare(q, r, policy, 0) == EPROTO);
		q[i].flags[0] ^= UP_BATCH_FILE;
		q[i].limit--;
		assert(prepare(q, r, policy, 0) == EPROTO);
		q[i].limit++;
		if (i < last) {
			q[i].count = q[i].limit = 511;
			assert(prepare(q, r, policy, 0) == EPROTO);
			q[i].count = q[i].limit = 512;
		}
	}
	q[last].limit = q[last].count = 0;
	assert(prepare(q, r, policy, 0) == EPROTO);
	q[last].limit = q[last].count = 513;
	assert(prepare(q, r, policy, 0) == EPROTO);
	q[last].limit = q[last].count = count;
	assert(prepare(q, r, policy, q[0].seq) == EPROTO);
	assert(!prepare(q, r, policy, q[0].seq - 1));
	for (unsigned i = 0; i < r.offers; i++) {
		assert(r.masks[i].seq == q[i].seq);
		for (unsigned j = 0; j < 512; j++)
			assert(((r.masks[i].mask[j / 64] >> (j % 64)) & 1) ==
			       (j < q[i].count && !(i == r.windows && j == 0)));
	}
	for (unsigned b = 0; b <= 2048; b++)
		assert(r.anon[b] == b && r.file[b] == b);
	if (order_mode(policy)) {
		struct up_batch_offer mixed[UP_LONG_ANON_WINDOWS] = {};

		for (unsigned i = 0; i < UP_ORDER_SLOTS; i += 2)
			mixed[i / 512].flags[i % 512] = UP_BATCH_UNMAPPED_SWAP;
		order_anon(&buf.ordered, mixed, policy);
		for (unsigned i = 0; i < UP_ORDER_SLOTS; i++) {
			unsigned odd = (i < UP_ORDER_SLOTS / 2) == (policy == BG_ORDER_WRITE || policy == BG_WATCH_WRITE);

			if (split_mode(policy)) {
				unsigned halfway = UP_ORDER_SLOTS / 2;
				unsigned slot = i < 1024 ? 2*i+1 : i < 1024+halfway ?
						2*(i-1024) : 2*(i-halfway)+1;

				assert(buf.ordered.order[i] == slot);
			} else {
				assert(buf.ordered.order[i] == (i * 2) % UP_ORDER_SLOTS + odd);
			}
		}
		order_anon(&buf.ordered, q, policy);
	}
	if (policy == BG_REUSE_NEW || policy == BG_REUSE_AUDIT) {
		struct up_batch_offer clean[UP_LONG_ANON_WINDOWS] = {};

		for (unsigned i = 0; i < UP_LONG_ANON_WINDOWS; i++)
			memset(clean[i].flags, UP_BATCH_UNMAPPED_SWAP, sizeof(clean[i].flags));
		clean[6].flags[511] |= UP_BATCH_DIRTY;
		allow_new(&buf.reuse, clean);
		for (unsigned i = 0; i < UP_LONG_ANON_WINDOWS; i++)
			for (unsigned j = 0; j < UP_BATCH_WORDS; j++)
				assert(buf.reuse.allow[i][j] == (i == 6 && j == 7 ? UINT64_C(1) << 63 : 0));
		allow_new(&buf.reuse, q);
	}
	if (reuse_mode(policy))
		for (unsigned i = 0; i < UP_LONG_ANON_WINDOWS; i++)
			for (unsigned j = 0; j < UP_BATCH_WORDS; j++)
				assert(reuse_wire(&buf, policy)->allow[i][j] == (policy != BG_REUSE_ZERO && i < 2 ? UINT64_MAX : 0));
	const __u16 *padding = reuse_mode(policy) ? reuse_wire(&buf, policy)->base.reserved :
			       policy >= BG_LONG ? buf.longer.reserved : buf.pair.reserved;
	assert(!padding[0] && !padding[1]);
	if (joint_mode(policy)) {
		uint64_t ids[UP_SPAN_WINDOWS][512];

		for (unsigned w = 0; w < UP_SPAN_WINDOWS; w++)
			for (unsigned j = 0; j < q[r.windows + w].count; j++)
				ids[w][j] = ((w * 512 + j) * 997 + 123) % 8192;
		if (history_mode(policy)) {
			assert(parse_history("") && parse_history("1,") && parse_history("1,,2"));
			assert(parse_history("-1") && parse_history("18446744073709551616"));
			assert(!parse_history("18446744073709551615") && history[0] == UINT64_MAX);
			assert(!parse_history("123,1120,123,1120"));
			assert(history_score(1120, BG_LFU) > history_score(123, BG_LFU));
			if (live_mode(policy)) {
				int f[2];
				const char *extra = policy == BG_LFU_LIVE ? "123,123,1120\n" : "1120,123,123,1120\n";

				assert(!parse_history(policy == BG_LFU_LIVE ? "123,1120" : "123"));
				unsigned prior = history_len;

				assert(!pipe2(f, O_NONBLOCK | O_CLOEXEC));
				assert(valid_pipe_end(f[0], O_RDONLY) && !valid_pipe_end(f[1], O_RDONLY));
				assert(update_history(f[0]) == EAGAIN);
				assert(write(f[1], "1,2", 3) == 3 && update_history(f[0]) == EINVAL);
				assert(write(f[1], "1\0\n", 3) == 3 && update_history(f[0]) == EINVAL);
				assert(write(f[1], "1\n2\n", 4) == 4 && update_history(f[0]) == EINVAL);
				char many[64];

				memset(many, '1', sizeof(many));
				for (unsigned i = 1; i < sizeof(many); i += 2)
					many[i] = ',';
				many[63] = '\n';
				assert(write(f[1], many, 64) == 64 && update_history(f[0]) == EINVAL);
				assert(history_len == prior && history[0] == 123);
				if (gen > 1) {
					assert(write(f[1], extra, strlen(extra)) == (ssize_t)strlen(extra));
					assert(!update_history(f[0]) && history_len == 5);
				}
				close(f[1]);
				assert(update_history(f[0]) == EINVAL);
				close(f[0]);
			} else if (two_mode(policy)) {
				assert(!parse_history("123,1120,123,1120,2117,3114"));
			} else {
				assert(!parse_history("123,1120,123,123,1120"));
			}
			report_history(gen);
		}
		keep_offset(q, &r, ids, policy);
		assert(!log_offsets(q, &r, gen, ids));
	}
	staged(gen, q, r, policy);
	z->anon.selected = 512 * r.windows;
	z->file.selected = 2559 + count - two_mode(policy);
	if (gen == 2 || (gen == 3 && !reuse_mode(policy))) {
		z->count = gen == 2 ? (policy >= BG_LOG ? 96 : 64) : 3;
		for (unsigned i = 0; i < z->count; i++) {
			struct up_quota_round *row = i < 64 ? &z->rows[i] : &more[i - 64];

			row->priority = 1;
			if (i & 1) {
				unsigned a = gen == 2 ? 32 : 2048;

				row->before_anon = row->assigned_anon = row->cap_anon = a;
				row->taken_anon = row->isolated_anon = row->pageout = a;
				z->anon.taken += a;
			} else {
				unsigned f = gen == 2 ? 33 : i ? 1 : 2048;

				row->before_file = row->assigned_file = row->cap_file = f;
				row->taken_file = row->isolated_file = row->reclaimed_file = f;
				z->file.taken += f;
			}
		}
		z->anon.isolated = z->anon.kswapd = z->anon.taken;
		z->file.isolated = z->file.kswapd = z->file.reclaimed = z->file.taken;
	}
	if (reuse_mode(policy))
		reuse_sample(&reuse, z, policy, gen);
	z->anon.queued = z->anon.selected - z->anon.taken;
	z->file.queued = z->file.selected - z->file.taken;
	if (z->count) {
		stop.accepted = z->count;
		stop.priority = 1;
		stop.reason = gen == 2 ? UP_BG_STOP_ROWS : UP_BG_STOP_LEFT_ANON;
		stop.before[0] = stop.want[0] = stop.cap[0] = gen == 2 ? 1 :
							 reuse_mode(policy) ? 686 : z->anon.queued + 1;
		stop.left[0] = z->anon.queued + reuse.retry.queued;
		stop.left[1] = z->file.queued;
	}
	if (order_mode(policy))
		report_order(gen, &buf.ordered);
	assert(!report(gen, gen == 1 ? "timer" : gen == 4 ? "stop" : "pri", gen - 1,
		       &ledger, 4, policy, proactive, policy >= BG_LOG ? more : NULL, NULL,
		       reuse_mode(policy) ? reuse_wire(&buf, policy) : NULL, reuse_mode(policy) ? &reuse : NULL));
	print_bg_stop(gen, &stop);
	if (watch_mode(policy)) {
		struct up_order_misses empty = {};

		report_misses(gen, &empty);
	}
	if (policy == BG_REUSE_AUDIT) {
		struct up_reuse_audit empty = {};

		report_audit(gen, &empty);
	}
}

static void file_sample(enum policy policy, unsigned gen)
{
	struct up_batch_offer q[UP_SPAN_WINDOWS] = {};
	int span = policy != BG_FILE;
	unsigned count = gen == 1 ? 1 : gen == 2 ? 333 : gen == 3 ? 511 : 512;
	unsigned capacity = 0;
	union wire_reply buf;
	struct reply r = reply_for(&buf, policy);
	struct up_tail_result ledger = {};
	struct up_quota_result *z = &ledger.quad.tri.base;
	__u32 proactive[4] = {};

	assert(!r.anon && !r.age && !r.age_anon && r.max_budget == 2048);
	assert(r.size == (span ? 4536 : 4464) && r.offers == (span ? 6 : 5) && r.windows == r.offers);
	for (unsigned i = 0; i < r.offers; i++) {
		q[i].seq = 6 * gen + i;
		q[i].count = span && i == 5 ? count : 512;
		q[i].limit = span ? q[i].count : 448;
		capacity += policy == BG_SPAN_HALF ? (q[i].count + 1) / 2 : q[i].limit;
		for (unsigned j = 0; j < q[i].count; j++)
			q[i].flags[j] = UP_BATCH_FILE | (j % 4 ? 0 : UP_BATCH_REFERENCED);
	}
	q[4].flags[511] |= UP_BATCH_ACTIVE;
	assert(prepare(q, r, policy, 0) == EPROTO);
	q[4].flags[511] = UP_BATCH_FILE;
	assert(prepare(q, r, policy, q[0].seq) == EPROTO);
	if (span) {
		q[5].count = q[5].limit = 0;
		assert(prepare(q, r, policy, 0) == EPROTO);
		q[5].count = q[5].limit = 513;
		assert(prepare(q, r, policy, 0) == EPROTO);
		q[5].count = q[5].limit = count;
		q[4].count = q[4].limit = 511;
		assert(prepare(q, r, policy, 0) == EPROTO);
		q[4].count = q[4].limit = 512;
	}
	assert(!prepare(q, r, policy, q[0].seq - 1));
	for (unsigned b = 0; b <= 2048; b++)
		assert(r.file[b] == (policy == BG_SPAN_CAP && b > 512 ? 0 : b));
	for (unsigned i = 0; i < 3; i++)
		assert(!(span ? buf.span.reserved[i] : buf.files.reserved[i]));
	if (policy == BG_SPAN_FIRST || policy == BG_SPAN_LAST) {
		uint64_t ids[UP_SPAN_WINDOWS][512] = {};
		for (unsigned w = 0; w < r.offers; w++)
			for (unsigned j = 0; j < q[w].count; j++)
				ids[w][j] = 512*w+j;
		assert(!log_offsets(q, &r, gen, ids));
		capacity--;
	}
	staged(gen, q, r, policy);
	z->file.selected = capacity;
	if (gen == 2) {
		for (unsigned i = 0; i < 2; i++) {
			struct up_quota_round *row = &z->rows[i];
			unsigned b = i ? (policy == BG_SPAN_CAP ? 512 : policy == BG_SPAN_HALF ? 1024 : 2048) : 1;

			row->priority = i ? 1 : 11;
			row->cap_anon = row->cap_file = row->before_file = row->assigned_file = b;
			row->taken_file = row->isolated_file = row->reclaimed_file = b;
			z->count++;
			z->file.taken += b;
		}
		z->file.kswapd = z->file.reclaimed = z->file.isolated = z->file.taken;
	}
	if (gen == 3)
		z->file.dropped = z->file.selected;
	else
		z->file.queued = z->file.selected - z->file.taken;
	assert(!report(gen, gen == 1 ? "timer" : gen == 4 ? "stop" : "pri", gen - 1, &ledger,
		       4, policy, proactive, NULL, NULL, NULL, NULL));
}

static void check_service_volume(struct up_bg_flex_reply *d, int cold)
{
	const struct up_bg_flex_reply original = *d;

	for (unsigned pct = 50; pct <= 100; pct++) {
		service_volume(d, pct);
		for (unsigned b = 0; b <= 2048; b++) {
			unsigned v = d->anon[b] + d->file[b];
			unsigned a;

			assert(v * 100 >= b * pct && v * 100 < b * pct + 100);
			if (!cold)
				a = (2 * v + 2) / 3;
			else if (b > 1024)
				a = v / 2;
			else if (b > 512)
				a = v / 3;
			else
				a = v <= 1 ? 0 : v == 2 ? 1 : (v + 1) / 4;
			assert(d->anon[b] == a && d->file[b] == v - a);
		}
	}
	assert(!memcmp(d->masks, original.masks, sizeof(d->masks)));
	size_t offset = offsetof(struct up_bg_flex_reply, age);

	assert(!memcmp((const char *)d + offset, (const char *)&original + offset,
		       sizeof(*d) - offset));
}

/* A short last window and empty trailing windows in every class. */
static void flex_sample(int probe, unsigned percent, int cold, unsigned gen)
{
	static const unsigned start[] = { 0, 12, 18, 24, 30 };
	static const unsigned sizes[] = { 5100, 2180, 2333, 1801 };
	static const unsigned expected[] = { 5100, 2180, 2077, 1737 };
	struct up_batch_offer q[UP_FLEX_WINDOWS] = {};
	union wire_reply buf;
	struct reply r = reply_for(&buf, BG_FLEX);
	struct up_bg_flex_reply *d = &buf.flex;

	_Static_assert(UP_FLEX_WINDOWS == 30 && UP_FLEX_ANON_WINDOWS == 12, "flex widths");
	_Static_assert(sizeof(struct up_bg_flex_reply) == 23768, "flex reply");
	assert(r.size == sizeof(*d) && r.offers == 30 && r.windows == 6 && r.max_budget == 2048);
	assert(d->node_pages == 32 && !d->reserved_node);
	for (unsigned kind = 0; kind < 4; kind++) {
		unsigned left = sizes[kind];

		for (unsigned k = start[kind]; k < start[kind + 1]; k++) {
			q[k].seq = 25 + k;
			q[k].count = left > 512 ? 512 : left;
			q[k].limit = kind == 2 && q[k].count > 448 ? 448 : q[k].count;
			left -= q[k].count;
			for (unsigned i = 0; i < q[k].count; i++) {
				unsigned f = kind == 1 || kind == 2 ? UP_BATCH_FILE | (i & 1) :
					     (i & 1) | ((i & 6) << 1);

				q[k].flags[i] = f | (kind >= 2 ? UP_BATCH_ACTIVE : 0);
			}
		}
		assert(!left);
	}
	assert(prepare_flex(q, d, 25) == EPROTO);
	q[29].seq--;
	assert(prepare_flex(q, d, 24) == EPROTO);
	q[29].seq++;
	q[10].count = q[10].limit = 1;
	assert(prepare_flex(q, d, 24) == EPROTO);
	q[10].count = q[10].limit = 0;
	q[18].limit++;
	assert(prepare_flex(q, d, 24) == EPROTO);
	q[18].limit--;
	q[12].flags[0] |= UP_BATCH_DIRTY;
	assert(prepare_flex(q, d, 24) == EPROTO);
	q[12].flags[0] &= ~UP_BATCH_DIRTY;
	assert(!prepare_flex(q, d, 24));
	for (unsigned kind = 0; kind < 4; kind++) {
		unsigned picked = 0;

		for (unsigned k = start[kind]; k < start[kind + 1]; k++) {
			assert(d->masks[k].seq == q[k].seq);
			for (unsigned i = 0; i < 512; i++) {
				unsigned bit = d->masks[k].mask[i/64] >> (i%64) & 1;
				int inside = i < q[k].count;

				picked += bit;
				if (kind != 2 || !inside || k == 18)
					assert(bit == (unsigned)(inside && !(kind >= 2 && k == start[kind] && i < 64)));
				if (!kind)
					assert((d->first[k][i/64] >> (i%64) & 1) == (unsigned)(inside && (i & 6) == 4));
			}
		}
		assert(picked == expected[kind]);
	}
	for (unsigned i = 0; i < 2688; i++)
		assert((d->allow[i/64] >> (i%64) & 1) == (unsigned)(i < expected[2]));
	for (unsigned b = 0; b <= 2048; b++) {
		assert(d->anon[b] == (2*b+2)/3 && d->anon[b] + d->file[b] == b && !d->alt_file[b]);
		assert(d->age[b] == (b+1)/2 && d->age_anon[b] == (b+1)/2);
	}
	if (percent) {
		unsigned last = (gen - 1) * UP_FLEX_WINDOWS;

		for (unsigned k = 0; k < UP_FLEX_WINDOWS; k++) {
			q[k].seq = last + k + 1;
			if (cold && k < UP_FLEX_ANON_WINDOWS)
				for (unsigned i = 0; i < q[k].count; i++)
					q[k].flags[i] |= UP_BATCH_DIRTY;
		}
		assert(!prepare_flex(q, d, last));
		check_service_volume(d, cold);
		service_volume(d, percent);
		staged(gen, q, r, BG_FLEX);
		report_first(gen, d);
		printf("QD_VOLUME gen=%u percent=%u\n", gen, percent);
		return;
	}
	if (probe) {
		struct up_bg_flex_reply original = *d;

		probe_first(d);
		assert(!memcmp(&original, d, offsetof(struct up_bg_flex_reply, first)));
		for (unsigned w = 0; w < UP_FLEX_ANON_WINDOWS; w++)
			for (unsigned j = 0; j < UP_BATCH_WORDS; j++)
				assert(d->first[w][j] == (w < 3 ? UINT64_MAX :
					(w == 5 && !j) ? UINT64_C(0xffff) : 0));
	}
	staged(2, q, r, BG_FLEX);
	report_first(2, d);
	for (unsigned k = 24; k < 30; k++)
		q[k].count = q[k].limit = 0;
	assert(prepare_flex(q, d, 24) == EPROTO);
	/* Short first active window may not skip its leading 64 slots. */
	q[24].count = q[24].limit = 13;
	assert(!prepare_flex(q, d, 24));
	assert(d->masks[24].mask[0] == (1U << 13) - 1);
	/* The positional control clips to a short or absent window. */
	for (unsigned k = 6; k < 12; k++)
		q[k].count = q[k].limit = 0;
	q[5].count = q[5].limit = 7;
	assert(!prepare_flex(q, d, 24));
	probe_first(d);
	assert(d->first[5][0] == 127);
	for (unsigned k = 1; k < 6; k++)
		q[k].count = q[k].limit = 0;
	q[0].count = q[0].limit = 6;
	assert(!prepare_flex(q, d, 24));
	probe_first(d);
	assert(d->first[0][0] == 63);
	for (unsigned k = 1; k < 12; k++)
		for (unsigned j = 0; j < 8; j++)
			assert(!d->first[k][j]);
}

static void sample(enum policy p, unsigned gen)
{
	struct up_batch_offer q[UP_BG_SIX_WINDOWS] = {};
	union wire_reply buf;
	struct reply r = reply_for(&buf, p);
	unsigned n = r.offers;
	const int follow = p == BG_FOLLOW || p == BG_FOLLOW_ZERO || p == BG_FOLLOW_EVEN;
	const int deep = p == BG_DEEP || p == BG_RESERVE || p == BG_ALT || six_mode(p);
	unsigned limit = deep ? 448 : 384;
	struct up_tail_result ledger = {};
	struct up_quad_result *result = &ledger.quad;
	struct up_quota_result *z = &result->tri.base;

	assert(n == (six_mode(p) ? 24 : (p == BG_COMPACT || p == BG_TRIM) ? 8 : p >= QUAD_FULL ? 16 : p >= TRI_FULL ? 12 : p >= WIDE_ANON ? 8 : 2));
	assert(r.max_budget == (deep ? 2048 : p == BG_WIDE ? 1024 : 512));
	assert(r.size == (follow ? sizeof(buf.follow) : six_mode(p) ? sizeof(buf.six) : (p == BG_COMPACT || p == BG_TRIM) ? sizeof(buf.compact) : p == BG_ALT ? sizeof(buf.alt) : deep ? sizeof(buf.deep) : p == BG_WIDE ? sizeof(buf.bg) : p >= QUAD_FULL ? sizeof(buf.quad) :
			  p >= TRI_FULL ? sizeof(buf.tri) : p >= WIDE_ANON ? sizeof(buf.wide) : sizeof(buf.quota)));
	for (unsigned k = 0; k < n; k++) {
		unsigned file = k >= r.windows && k < 3 * r.windows;

		q[k].seq = (p >= WIDE_ANON ? n * (gen - 1) + 1 : 2 * gen) + k;
		q[k].count = 512;
		q[k].limit = limit;
		for (unsigned i = 0; i < 512; i++) {
			unsigned bits[] = {0, 1, 4, 5, 8, 9, 12, 13};

			q[k].flags[i] = file ? UP_BATCH_FILE | (i % 2) : bits[i % 8];
			if (gen == 1)
				q[k].flags[i] = file ? UP_BATCH_FILE : UP_BATCH_DIRTY;
			if (k >= 2 * r.windows)
				q[k].flags[i] |= UP_BATCH_ACTIVE;
		}
	}
	assert(prepare(q, r, p, q[0].seq) == EPROTO);
	uint64_t first = q[0].seq;

	q[0].seq = UINT64_MAX - (n - 2);
	assert(prepare(q, r, p, 0) == EPROTO);
	q[0].seq = first;
	q[2 * r.windows - 1].flags[0] |= UP_BATCH_DIRTY;
	assert(prepare(q, r, p, 0) == EPROTO);
	q[2 * r.windows - 1].flags[0] &= ~UP_BATCH_DIRTY;
	q[0].flags[0] |= UP_BATCH_ACTIVE;
	assert(prepare(q, r, p, 0) == EPROTO);
	q[0].flags[0] &= ~UP_BATCH_ACTIVE;
	q[n - 1].seq--;
	assert(prepare(q, r, p, 0) == EPROTO);
	q[n - 1].seq++;
	q[n - 1].limit--;
	assert(prepare(q, r, p, 0) == EPROTO);
	q[n - 1].limit++;
	q[r.windows - 1].flags[511] |= UP_BATCH_FILE;
	assert(prepare(q, r, p, 0) == EPROTO);
	q[r.windows - 1].flags[511] &= ~UP_BATCH_FILE;
	if (p >= TRI_FULL) {
		q[2*r.windows].flags[0] &= ~UP_BATCH_ACTIVE;
		assert(prepare(q, r, p, 0) == EPROTO);
		q[2*r.windows].flags[0] |= UP_BATCH_ACTIVE;
		q[3*r.windows-1].flags[511] &= ~UP_BATCH_FILE;
		assert(prepare(q, r, p, 0) == EPROTO);
		q[3*r.windows-1].flags[511] |= UP_BATCH_FILE;
		q[2*r.windows-1].flags[0] |= UP_BATCH_ACTIVE;
		assert(prepare(q, r, p, 0) == EPROTO);
		q[2*r.windows-1].flags[0] &= ~UP_BATCH_ACTIVE;
	}
	if (p >= QUAD_FULL) {
		q[3*r.windows].flags[0] &= ~UP_BATCH_ACTIVE;
		assert(prepare(q, r, p, 0) == EPROTO);
		q[3*r.windows].flags[0] |= UP_BATCH_ACTIVE;
		q[4*r.windows-1].flags[511] |= UP_BATCH_FILE;
		assert(prepare(q, r, p, 0) == EPROTO);
		q[4*r.windows-1].flags[511] &= ~UP_BATCH_FILE;
		q[3*r.windows+1].flags[511] |= UP_BATCH_FOLLOWED;
		assert(prepare(q, r, p, 0) == EPROTO);
		q[3*r.windows+1].flags[511] &= ~UP_BATCH_FOLLOWED;
	}
	assert(!prepare(q, r, p, 0));
	for (unsigned k = 0; k < n; k++) {
		unsigned count = 0;

		assert(r.masks[k].seq == q[k].seq);
		for (unsigned j = 0; j < 8; j++)
			count += __builtin_popcountll(r.masks[k].mask[j]);
		assert(count == limit);
	}
	if (p >= TRI_FULL) {
		assert(r.masks[3*r.windows-1].seq == q[3*r.windows-1].seq);
		for (unsigned b = 0; b <= r.max_budget; b++) {
			assert(r.age[b] == ((p == TRI_FULL || p == TRI_EARLY) ? b : (b + 1) / 2));
			unsigned total = p == TRI_TRIM ? b - b / 4 : p == TRI_SLIM ? b - b / 2 : b;
			unsigned a = total < 2 ? 0 : total < 3 ? 1 : (total + 1) / 4;

			if (follow && b > 512)
				a = b / 3;
			if (deep && b > 1024)
				a = follow ? b / 2 : b - (p == BG_DEEP ? 576 : 384);
			if (p == BG_TRIM)
				a = 0;
			assert(r.anon[b] == a && r.file[b] == total - a);
		}
		if (p >= QUAD_FULL) {
			assert(!r.masks[3*r.windows].mask[0]);
			assert(r.masks[4*r.windows-1].seq == q[4*r.windows-1].seq);
			for (unsigned b = 0; b <= r.max_budget; b++)
				assert(r.age_anon[b] == (p == PROACTIVE_AA_75 ? (3 * b + 3) / 4 :
					(p == QUAD_FULL || p == TAIL_FULL || p == PROACTIVE_AA_FULL) ? b : b - b / 2));
			for (unsigned k = 3*r.windows; gen != 1 && k < 4*r.windows; k++) {
				for (unsigned j = k == 3*r.windows; j < 8; j++)
					assert((~r.masks[k].mask[j] & UINT64_C(0x5555555555555555)) == 0);
			}
		}
		assert(!r.masks[2*r.windows].mask[0]);
		for (unsigned k = 2*r.windows; gen != 1 && k < 3*r.windows; k++)
			for (unsigned j = k == 2*r.windows; j < 8; j++)
				assert((~r.masks[k].mask[j] & UINT64_C(0x5555555555555555)) == 0);
	} else if (p >= WIDE_ANON) {
		assert(buf.wide.masks[2*r.windows-1].seq == q[2*r.windows-1].seq);
		assert(buf.wide.anon[512] == (p == WIDE_ANON ? 384 : p == WIDE_FILE ? 128 : 256));
		assert(buf.wide.file[512] == 512 - buf.wide.anon[512]);
	}
	assert(!r.anon[0] && !r.file[0]);
	assert(r.anon[1] == (p == PLAN_ANON || p == PLAN_BALANCED ||
			     p == WIDE_ANON || p == WIDE_BALANCED));
	assert(r.file[1] == (p == PLAN_FILE || p == PLAN_ONLY || p == WIDE_FILE || p >= TRI_FULL));
	for (unsigned b = 2; b <= r.max_budget; b++) {
		if (p == PLAN_ONLY) {
			assert(!r.anon[b] && r.file[b] == (b <= 384 ? b : 0));
			continue;
		}
		if (p == BG_TRIM)
			assert(!r.anon[b] && r.file[b] == b);
		else if (p == TRI_TRIM || p == TRI_SLIM)
			assert(r.anon[b] + r.file[b] >= (b + 1) / 2 && r.anon[b] + r.file[b] <= b);
		else
			assert(r.anon[b] && r.file[b] && r.anon[b] + r.file[b] == b);
		assert(r.anon[b] <= (follow ? 1024 : deep ? (p == BG_DEEP ? 1472 : 1664) : 384));
		assert(r.file[b] <= (follow ? 1024 : p == BG_TRIM || p == BG_WIDE || deep ? 768 : 384));
	}
	staged(gen, q, r, p);
	if (gen == 2) {
		for (unsigned i = 0; i < 2; i++) {
			struct up_quota_round *row = &z->rows[i];
			unsigned b = i ? (deep ? 2048 : p == BG_WIDE ? 1024 : 191) : p >= PLAN_ANON ? 1 : 6;

			row->before_anon = p == BG_TRIM ? 0 : b / 2;
			row->before_file = b - row->before_anon;
			row->cap_anon = row->cap_file = b;
			row->priority = deep && i ? 1 : 9;
			row->assigned_anon = r.anon[b];
			row->assigned_file = r.file[b];
			row->taken_anon = row->assigned_anon - (i && row->assigned_anon > 32);
			row->taken_file = row->assigned_file;
			row->isolated_anon = row->taken_anon - (i && row->taken_anon);
			row->isolated_file = row->taken_file;
			row->pageout = row->isolated_anon;
			row->reclaimed_file = row->isolated_file - i;
			z->anon.taken += row->taken_anon;
			z->file.taken += row->taken_file;
			z->anon.isolated += row->isolated_anon;
			z->file.isolated += row->isolated_file;
			z->file.reclaimed += row->reclaimed_file;
			if (r.age && p != BG_TRIM) {
				struct up_age_row *a = &result->tri.aging[i];

				a->before = i ? r.max_budget : 3;
				a->assigned = r.age[a->before];
				a->taken = a->assigned - i;
				a->isolated = a->taken - i;
				a->aged = a->isolated - i;
				result->tri.active.taken += a->taken;
				result->tri.active.isolated += a->isolated;
			}
			if (r.age_anon && p != BG_TRIM) {
				struct up_age_row *a = &result->aging_anon[i];

				a->before = i ? r.max_budget - 1 : 1;
				a->assigned = r.age_anon[a->before];
				a->taken = i ? 64 : a->assigned;
				a->isolated = a->taken - i;
				a->aged = a->isolated - i;
				result->active_anon.taken += a->taken;
				result->active_anon.isolated += a->isolated;
			}
			z->count++;
		}
	}
	if (p >= TAIL_FULL) {
		union wire_reply ref;
		enum policy twin = (p == BG_COMPACT || p == BG_TRIM) ? p : deep ? BG_WIDE : p == BG_WIDE ? BG_HALF : p == BG_HALF ? TAIL_HALF : (p == TAIL_FULL || p == PROACTIVE_AA_FULL) ? QUAD_FULL : QUAD_HALF;
		struct reply old = reply_for(&ref, twin);

		if (deep) {
			assert(r.size == (follow ? 22568 : six_mode(p) ? 22224 : p == BG_ALT ? 21648 : 17544));
			if (six_mode(p)) {
				const struct up_bg_six_reply *d = follow ? &buf.follow.base : &buf.six;

				assert(r.windows == 6 && r.alt_file == d->alt_file);
				for (unsigned j = 0; j < 3; j++)
					assert(!d->reserved[j]);
			}
			if (follow) {
				_Static_assert(UP_FOLLOW_WORDS == 42, "compacted active-file mask");
				assert(buf.follow.node_pages == 32 && !buf.follow.reserved);
				_Static_assert(sizeof(struct up_follow_info) == 360, "follow info");
				for (unsigned j = 0; j < r.windows * limit; j++) {
					int allow = p == BG_FOLLOW || (p == BG_FOLLOW_EVEN && !(j & 1));

					assert(((buf.follow.allow[j / 64] >> (j % 64)) & 1) == (unsigned)allow);
				}
			}
			if (p == BG_ALT || six_mode(p))
				for (unsigned j = 0; j <= 2048; j++)
					assert(r.alt_file[j] == (j < 4 || j > (p == BG_SIX_SPLIT || follow ? 1024 : 512) ? 0 : (2*j-1)/7+1));
			assert(prepare(q, old, twin, 0) == EPROTO);
			for (unsigned k = 0; k < n; k++)
				q[k].limit = 384;
			assert(prepare(q, r, p, 0) == EPROTO);
			if (six_mode(p)) {
				/* Rebuild the four-window reference by class. */
				assert(prepare(q, old, twin, 0) == EPROTO);
				for (unsigned k = 0; k < old.offers; k++) {
					q[k] = q[k / old.windows * r.windows + k % old.windows];
					q[k].seq = first + k;
				}
			}
		}
		assert(!prepare(q, old, twin, 0));
		if (deep) {
			size_t common = (follow ? 513 : 1025) * sizeof(*r.anon);

			assert(!memcmp(r.anon, old.anon, common));
			assert(!memcmp(r.file, old.file, common));
			assert(!memcmp(r.age, old.age, sizeof(ref.bg.age)));
			assert(!memcmp(r.age_anon, old.age_anon, sizeof(ref.bg.age_anon)));
			unsigned file = p == BG_DEEP ? 576 : 384;

			if (follow) {
				assert(r.anon[1025] == 512 && r.file[1025] == 513);
				assert(r.anon[2048] == 1024 && r.file[2048] == 1024);
			} else {
				assert(r.anon[1025] == 1025 - file && r.file[1025] == file);
				assert(r.anon[2048] == 2048 - file && r.file[2048] == file);
			}
			assert(r.age[2048] == 1024 && r.age_anon[2048] == 1024);
		} else if (p == BG_WIDE) {
			assert(!memcmp(r.masks, old.masks, sizeof(ref.quad.masks)));
			assert(!memcmp(r.anon, old.anon, sizeof(ref.quad.anon)));
			assert(!memcmp(r.file, old.file, sizeof(ref.quad.file)));
			assert(!memcmp(r.age, old.age, sizeof(ref.quad.age)));
			assert(!memcmp(r.age_anon, old.age_anon, sizeof(ref.quad.age_anon)));
		} else {
			if (p == PROACTIVE_AA_75)
				for (unsigned b = 1; b <= 512; b++)
					old.age_anon[b] = (3 * b + 3) / 4;
			assert(r.size == old.size && !memcmp(&buf, &ref, r.size));
		}
		assert(r.age_anon[32] == ((p == TAIL_FULL || p == PROACTIVE_AA_FULL) ? 32 : p == PROACTIVE_AA_75 ? 24 : 16));
		if (gen == 2 && p != BG_TRIM) {
			struct up_age_row *tail = &ledger.tail;

			ledger.calls = 2;
			tail->before = 32 * ledger.calls;
			tail->assigned = r.age_anon[32] * ledger.calls;
			tail->taken = tail->assigned;
			tail->isolated = tail->taken - 1;
			tail->aged = tail->isolated - 1;
			result->active_anon.taken += tail->taken;
			result->active_anon.isolated += tail->isolated;
			assert(result->active_anon.taken == ((p == TAIL_FULL || p == PROACTIVE_AA_FULL) ? 129 : p == PROACTIVE_AA_75 ? 113 : 97));
		}
	}
	__u32 proactive[4] = {};
	struct up_pre_stats *stats[] = { &z->anon, &z->file, &result->tri.active, &result->active_anon };

	for (unsigned k = 0; k < n / r.windows; k++) {
		struct up_pre_stats *s = stats[k];

		if (p == PROACTIVE_HALF || p == PROACTIVE_AA_FULL || p == PROACTIVE_AA_75)
			proactive[k] = s->taken;
		else if (p == BG_COMPACT || p == BG_TRIM || p == BG_HALF || p == BG_TRIM || p == BG_WIDE || deep)
			s->kswapd = s->taken;
		else
			s->direct = s->taken;
		s->selected = limit * r.windows;
		if (gen == 3)
			s->dropped = s->selected;
		else
			s->queued = s->selected - s->taken;
	}
	assert(!report(gen, gen == 1 ? "timer" : gen == 4 ? "stop" : "pri", gen - 1, &ledger,
		       n / r.windows, p, proactive, NULL, NULL, NULL, NULL));
}

static void direct_sample(enum policy p)
{
	union wire_reply buf;
	struct reply r = direct_reply_for(&buf, p);
	struct up_direct_result d = {};
	struct up_quota_result *base = &d.base.quad.tri.base;

	assert(r.size == sizeof(buf.direct) && r.age_anon == buf.direct.base.age_anon);
	assert(buf.direct.tail_pages == (p == TAIL_FULL ? 8 : 4));
	for (unsigned i = 0; i < 3; i++)
		assert(!buf.direct.reserved[i]);
	for (unsigned percent = 1; percent < 100; percent++) {
		split_direct(r, percent, 100);
		assert(!r.anon[0] && !r.file[0] && !r.anon[1] && r.file[1] == 1);
		for (unsigned b = 2; b <= 512; b++) {
			unsigned a = r.anon[b];

			assert(a && r.file[b] && a + r.file[b] == b);
			if (a > 1)
				assert(100 * a < percent * b + 50);
			if (a < b - 1)
				assert(100 * a + 50 >= percent * b);
		}
	}
	for (unsigned volume = 50; volume <= 100; volume++) {
		split_direct(r, 25, volume);
		for (unsigned b = 1; b <= 512; b++) {
			unsigned total = r.anon[b] + r.file[b];

			assert((b + 1) / 2 <= total && total <= b);
			assert(total * 100 >= b * volume && (total - 1) * 100 < b * volume);
			assert(r.file[b] && !!r.anon[b] == (total > 1));
		}
	}
	for (int hot = 0; hot <= 1; hot++) {
		direct_age(&buf.direct, hot);
		assert(buf.direct.tail_pages == (hot ? 6 : 4));
		for (unsigned b = 1; b <= 512; b++) {
			unsigned small = hot ? r.age[b] : r.age_anon[b];
			unsigned large = hot ? r.age_anon[b] : r.age[b];

			assert(small == (b + 1) / 2 && large >= small && large <= b);
			assert(large <= 32 || large == small);
			assert(large >= 32 || large == (3*b + 3) / 4);
		}
	}
	base->count = 129;
	assert(report(1, "stop", 0, &d.base, 4, p, NULL, NULL, &d.extra, NULL, NULL) == EPROTO);
	base->count = 64;
	d.extra.rows[0].taken_file = 3;
	assert(report(1, "stop", 0, &d.base, 4, p, NULL, NULL, &d.extra, NULL, NULL) == EPROTO);
	base->count = 127;
	d.extra.active[63].aged = 5;
	assert(report(1, "stop", 0, &d.base, 4, p, NULL, NULL, &d.extra, NULL, NULL) == EPROTO);
	d.extra.active[63].aged = 0;
	d.extra.active_anon[63].aged = 7;
	assert(report(1, "stop", 0, &d.base, 4, p, NULL, NULL, &d.extra, NULL, NULL) == EPROTO);
	d.extra.active[63].aged = 5;
	base->count = 128;
	assert(!report(1, "stop", 0, &d.base, 4, p, NULL, NULL, &d.extra, NULL, NULL));
}

int main(int argc, char **argv)
{
	assert(argc == 2);
	if (!strcmp(argv[1], "bg-flex") || !strcmp(argv[1], "bg-flex-probe")) {
		flex_sample(!strcmp(argv[1], "bg-flex-probe"), 0, 0, 2);
		return 0;
	}
	if (!strcmp(argv[1], "bg-service") || !strcmp(argv[1], "bg-service-half") ||
	    !strcmp(argv[1], "bg-service-cold") || !strcmp(argv[1], "bg-service-next")) {
		unsigned percent = !strcmp(argv[1], "bg-service") ? 100 :
				   !strcmp(argv[1], "bg-service-half") ? 50 : 75;

		flex_sample(0, percent, !strcmp(argv[1], "bg-service-cold"),
			    !strcmp(argv[1], "bg-service-next") ? 2 : 1);
		return 0;
	}
	if (!strcmp(argv[1], "direct-long")) {
		direct_sample(TAIL_FULL);
		direct_sample(TAIL_HALF);
		return 0;
	}
	for (unsigned p = 0; p < POLICY_COUNT; p++) {
		if (strcmp(argv[1], policies[p]))
			continue;
		for (unsigned i = 1; i <= 4; i++)
			if (p >= BG_PAIR)
				pair_sample(p, i);
			else if (p >= BG_FILE)
				file_sample(p, i);
			else
				sample(p, i);
		puts("QD_STOP staged=4 retired=4 retries=5");
		return 0;
	}
	return 2;
}
