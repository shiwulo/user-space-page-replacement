// SPDX-License-Identifier: GPL-2.0
/* Synthetic offers/results. No daemon main, filesystem, ioctl or guest. */
#define main quota_daemon_main
#include "upager-quota.c"
#undef main
#include <assert.h>

static void sample(enum policy p, unsigned gen)
{
	struct up_batch_offer q[2] = {};
	struct up_quota_reply r;
	struct up_quota_result z = {};

	for (unsigned k = 0; k < 2; k++) {
		q[k].seq = 2 * gen + k;
		q[k].count = 512;
		q[k].limit = 384;
		for (unsigned i = 0; i < 512; i++) {
			unsigned bits[] = {0, 1, 4, 5, 8, 9, 12, 13};

			q[k].flags[i] = k ? UP_BATCH_FILE | (i % 2) : bits[i % 8];
			if (gen == 1)
				q[k].flags[i] = k ? UP_BATCH_FILE : UP_BATCH_DIRTY;
		}
	}
	assert(prepare(q, &r, p, q[0].seq) == EPROTO);
	q[1].flags[0] |= UP_BATCH_DIRTY;
	assert(prepare(q, &r, p, 0) == EPROTO);
	q[1].flags[0] &= ~UP_BATCH_DIRTY;
	q[0].flags[0] |= UP_BATCH_ACTIVE;
	assert(prepare(q, &r, p, 0) == EPROTO);
	q[0].flags[0] &= ~UP_BATCH_ACTIVE;
	assert(!prepare(q, &r, p, 0));
	assert(!r.anon[0] && !r.file[0]);
	assert(r.anon[1] == (p == PLAN_ANON || p == PLAN_BALANCED));
	assert(r.file[1] == (p == PLAN_FILE || p == PLAN_ONLY));
	for (unsigned b = 2; b <= 512; b++) {
		if (p == PLAN_ONLY) {
			assert(!r.anon[b] && r.file[b] == (b <= 384 ? b : 0));
			continue;
		}
		assert(r.anon[b] && r.file[b] && r.anon[b] + r.file[b] == b);
		assert(r.anon[b] <= 384 && r.file[b] <= 384);
	}
	staged(gen, q, &r, p);
	if (gen == 2) {
		for (unsigned i = 0; i < 2; i++) {
			struct up_quota_round *row = &z.rows[i];
			unsigned b = i ? 191 : p >= PLAN_ANON ? 1 : 6;

			row->before_anon = b / 2;
			row->before_file = b - row->before_anon;
			row->cap_anon = row->cap_file = b;
			row->priority = 9;
			row->assigned_anon = r.anon[b];
			row->assigned_file = r.file[b];
			row->taken_anon = row->assigned_anon - (i && row->assigned_anon);
			row->taken_file = row->assigned_file;
			row->isolated_anon = row->taken_anon - (i && row->taken_anon);
			row->isolated_file = row->taken_file;
			row->pageout = row->isolated_anon;
			row->reclaimed_file = row->isolated_file - i;
			z.anon.taken += row->taken_anon;
			z.file.taken += row->taken_file;
			z.anon.isolated += row->isolated_anon;
			z.file.isolated += row->isolated_file;
			z.file.reclaimed += row->reclaimed_file;
			z.count++;
		}
	}
	for (unsigned k = 0; k < 2; k++) {
		struct up_pre_stats *s = k ? &z.file : &z.anon;

		s->direct = s->taken;
		s->selected = 384;
		if (gen == 3)
			s->dropped = 384;
		else
			s->queued = 384 - s->taken;
	}
	assert(!report(gen, gen == 1 ? "timer" : gen == 4 ? "stop" : "pri", gen - 1, &z));
}

int main(int argc, char **argv)
{
	assert(argc == 2);
	for (unsigned p = 0; p <= PLAN_ONLY; p++) {
		if (strcmp(argv[1], policies[p]))
			continue;
		for (unsigned i = 1; i <= 4; i++)
			sample(p, i);
		puts("QD_STOP staged=4 retired=4 retries=5");
		return 0;
	}
	return 2;
}
