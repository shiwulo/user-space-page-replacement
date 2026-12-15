// SPDX-License-Identifier: GPL-2.0
/* Synthetic parser fixtures only. This program never opens a PMU. */
#include "access-pmu.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static struct ap_window fresh(void)
{
	return (struct ap_window){
		.scope = { .pid = 7, .tid = 9, .mm = 31, .generation = 2, .base = 16384 },
		.start_ns = 200, .end_ns = 300,
	};
}

static struct ap_sample record(void)
{
	return (struct ap_sample){
		.header = { .type = PERF_RECORD_SAMPLE, .misc = PERF_RECORD_MISC_USER,
			    .size = sizeof(struct ap_sample) },
		.pid = 7, .tid = 9, .time = 200, .addr = 16384,
	};
}

static void attribution(void)
{
	struct ap_window w = fresh();
	struct ap_scope live = w.scope;
	struct ap_sample rec[11];

	assert(ap_parse(&w, &live, NULL, 0));
	assert(!ap_complete(&w, &live));
	for (unsigned i = 0; i < 11; i++)
		rec[i] = record();
	rec[1].addr += AP_PAGES * AP_PAGE_BYTES - 1;
	rec[1].time = 299;
	rec[2].addr += 77;
	rec[3].pid++;
	rec[4].tid++;
	rec[5].header.misc = PERF_RECORD_MISC_KERNEL;
	rec[6].time = 199;
	rec[7].time = 300;
	rec[8].addr = 0;
	rec[9].addr--;
	rec[10].addr += AP_PAGES * AP_PAGE_BYTES;
	assert(ap_parse(&w, &live, (const uint8_t *)rec, sizeof(rec)));
	assert(w.samples == 11 && w.valid == 3 && w.invalid == 1);
	assert(w.foreign == 3 && w.stale == 2 && w.outside == 2);
	assert(w.hits[0] == 2 && w.hits[AP_PAGES - 1] == 1 && !w.hits[1]);
	assert(!ap_complete(&w, &live));

	w = fresh();
	assert(ap_parse(&w, &live, (const uint8_t *)rec, sizeof(rec[0]) * 3));
	assert(ap_complete(&w, &live));
	/* Same address used by a new mapping, or PID reuse after exec. */
	for (unsigned i = 0; i < 3; i++) {
		struct ap_scope replaced = live;
		if (i == 0)
			replaced.generation++;
		if (i == 1)
			replaced.mm++;
		struct ap_scope *current = i == 2 ? NULL : &replaced;

		assert(!ap_complete(&w, current));
		struct ap_window stale = fresh();
		assert(ap_parse(&stale, current, (const uint8_t *)rec, sizeof(rec[0])));
		assert(stale.stale == 1 && !stale.valid && !stale.hits[0]);
	}
}

static void loss(void)
{
	struct ap_window first = fresh(), next = fresh();
	struct ap_loss state = { 0 };
	struct {
		struct perf_event_header h;
		uint64_t id, count;
	} drops = { { PERF_RECORD_LOST, 0, 24 }, 3, 7 };
	struct {
		struct perf_event_header h;
		uint64_t count;
	} hw = { { PERF_RECORD_LOST_SAMPLES, 0, 16 }, 9 };
	struct ap_sample t = record();

	assert(ap_parse(&first, &first.scope, (uint8_t *)&hw, sizeof(hw)));
	assert(ap_settle_loss(&first, &state, 7) && first.lost == 16);
	assert(ap_parse(&next, &next.scope, (uint8_t *)&drops, sizeof(drops)));
	assert(next.ring_lost == 7 && next.lost == 7);
	assert(ap_settle_loss(&next, &state, 8) && next.lost == 1);
	next = fresh();
	assert(!ap_settle_loss(&next, &state, 7) && next.malformed);
	next = fresh();
	t.header.type = PERF_RECORD_THROTTLE;
	assert(ap_parse(&next, &next.scope, (uint8_t *)&t, sizeof(t)));
	t.header.type = PERF_RECORD_UNTHROTTLE;
	assert(ap_parse(&next, &next.scope, (uint8_t *)&t, sizeof(t)));
	t = record();
	assert(ap_parse(&next, &next.scope, (uint8_t *)&t, sizeof(t)));
	assert(next.throttled == 2 && !ap_complete(&next, &next.scope));
}

static void ring_wrap(void)
{
	struct ap_window w = fresh();
	struct ap_sample s = record();
	struct perf_event_mmap_page *m = calloc(1, AP_PAGE_BYTES + AP_RING_BYTES);
	uint8_t *raw = malloc(AP_RING_BYTES);

	assert(m && raw);
	uint8_t *ring = (uint8_t *)m + AP_PAGE_BYTES;
	m->data_offset = AP_PAGE_BYTES;
	m->data_size = AP_RING_BYTES;
	for (size_t cut = 1; cut <= sizeof(s); cut++) {
		m->data_tail = AP_RING_BYTES - cut;
		m->data_head = m->data_tail + sizeof(s);
		memcpy(ring + m->data_tail, &s, cut);
		memcpy(ring, (uint8_t *)&s + cut, sizeof(s) - cut);
		assert(ap_snapshot(&w, m, raw) == sizeof(s));
		assert(m->data_head == m->data_tail && !memcmp(raw, &s, sizeof(s)));
	}
	assert(ap_parse(&w, &w.scope, raw, sizeof(s)));
	assert(ap_complete(&w, &w.scope));
	m->data_head += AP_RING_BYTES + 1;
	assert(!ap_snapshot(&w, m, raw) && w.overflow == 1);
	assert(!ap_complete(&w, &w.scope));
	m->data_offset++;
	assert(!ap_snapshot(&w, m, raw) && w.malformed);
	free(raw);
	free(m);
}

static void malformed(void)
{
	struct ap_sample sample = record();
	struct ap_window w = fresh();

	for (size_t n = 1; n < sizeof(sample); n++) {
		w = fresh();
		assert(!ap_parse(&w, &w.scope, (uint8_t *)&sample, n) && w.malformed);
	}
	sample.header.size = 0;
	assert(!ap_parse(&w, &w.scope, (uint8_t *)&sample, sizeof(sample)));
	sample.header.type = PERF_RECORD_COMM;
	sample.header.size = sizeof(sample);
	assert(!ap_parse(&w, &w.scope, (uint8_t *)&sample, sizeof(sample)));
	assert(!ap_parse(&w, &w.scope, (uint8_t *)&sample, AP_RING_BYTES + 1));
}

int main(void)
{
	attribution();
	loss();
	ring_wrap();
	malformed();
	puts("ACCESS_PMU_SYNTH parser=ok scope=ok losses=ok wrap=ok malformed=ok");
	return 0;
}
