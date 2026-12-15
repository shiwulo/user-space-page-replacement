/* SPDX-License-Identifier: GPL-2.0 */
/* PERF_SAMPLE_TID | PERF_SAMPLE_TIME | PERF_SAMPLE_ADDR, sample_id_all=0.
 * Only the owner of a live, unchanged registration may consume page hits.
 * A zero bin means unsampled, never a cold vote. Discard incomplete windows.
 */
#ifndef UPAGER_ACCESS_PMU_H
#define UPAGER_ACCESS_PMU_H

#include <linux/perf_event.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define AP_SAMPLE_TYPE (PERF_SAMPLE_TID | PERF_SAMPLE_TIME | PERF_SAMPLE_ADDR)
#define AP_PAGE_BYTES 4096U
#define AP_PAGES 512U
#define AP_RING_BYTES 65536U

struct ap_scope {
	uint32_t pid, tid;
	uint64_t mm, generation, base;
};

struct ap_sample {
	struct perf_event_header header;
	uint32_t pid, tid;
	uint64_t time, addr;
};
_Static_assert(sizeof(struct ap_sample) == 32, "unexpected sample layout");

struct ap_window {
	struct ap_scope scope;
	uint64_t start_ns, end_ns;
	uint32_t hits[AP_PAGES];
	unsigned samples, valid, invalid, foreign, stale, outside;
	unsigned overflow, malformed, throttled;
	uint64_t lost, ring_lost;
};

static inline bool ap_same_scope(const struct ap_scope *a, const struct ap_scope *b)
{
	return b && a->mm && a->generation && a->base && a->pid && a->tid &&
	       a->mm == b->mm && a->generation == b->generation &&
	       a->pid == b->pid && a->tid == b->tid && a->base == b->base &&
	       !(a->base % AP_PAGE_BYTES) && a->base <= UINT64_MAX - AP_PAGES * AP_PAGE_BYTES;
}

static inline void ap_attribute(struct ap_window *w, const struct ap_scope *live,
				const struct ap_sample *rec)
{
	w->samples++;
	if ((rec->header.misc & PERF_RECORD_MISC_CPUMODE_MASK) != PERF_RECORD_MISC_USER ||
	    rec->pid != w->scope.pid || rec->tid != w->scope.tid)
		w->foreign++;
	else if (!ap_same_scope(&w->scope, live) || rec->time < w->start_ns ||
		 rec->time >= w->end_ns)
		w->stale++;
	else if (!rec->addr)
		w->invalid++;
	else if (rec->addr < w->scope.base ||
		 rec->addr - w->scope.base >= AP_PAGES * AP_PAGE_BYTES)
		w->outside++;
	else {
		w->hits[(rec->addr - w->scope.base) / AP_PAGE_BYTES]++;
		w->valid++;
	}
}

/* Snapshot one finite producer interval before releasing the mmap tail.
 * The caller can archive the unchanged perf records after leaving the timer.
 */
static inline size_t ap_snapshot(struct ap_window *w, struct perf_event_mmap_page *meta,
				 uint8_t raw[AP_RING_BYTES])
{
	uint64_t head = __atomic_load_n(&meta->data_head, __ATOMIC_ACQUIRE);
	uint64_t tail = meta->data_tail;
	uint64_t bytes = head - tail;
	size_t offset = tail % AP_RING_BYTES;
	size_t first = AP_RING_BYTES - offset;
	const uint8_t *ring = (const uint8_t *)meta + AP_PAGE_BYTES;

	if (meta->data_offset != AP_PAGE_BYTES || meta->data_size != AP_RING_BYTES) {
		w->malformed++;
		return 0;
	}
	if (bytes > AP_RING_BYTES) {
		w->overflow++;
		bytes = 0;
	}
	if (first > bytes)
		first = bytes;
	memcpy(raw, ring + offset, first);
	memcpy(raw + first, ring, bytes - first);
	__atomic_store_n(&meta->data_tail, head, __ATOMIC_RELEASE);
	return bytes;
}

static inline bool ap_parse(struct ap_window *w, const struct ap_scope *live,
			    const uint8_t *raw, size_t bytes)
{
	/* One parse per fresh window. PERF_RECORD_LOST_SAMPLES has no id. */
	if (bytes > AP_RING_BYTES || w->end_ns <= w->start_ns || (!raw && bytes))
		goto malformed;
	while (bytes) {
		struct perf_event_header h;
		struct ap_sample sample;
		uint64_t lost;

		if (bytes < sizeof(h))
			goto malformed;
		memcpy(&h, raw, sizeof(h));
		if (h.size > bytes)
			goto malformed;
		switch (h.type) {
		case PERF_RECORD_SAMPLE:
			if (h.size != sizeof(sample))
				goto malformed;
			memcpy(&sample, raw, sizeof(sample));
			ap_attribute(w, live, &sample);
			break;
		case PERF_RECORD_LOST:
		case PERF_RECORD_LOST_SAMPLES:
			if (h.size != (h.type == PERF_RECORD_LOST ? 24 : 16))
				goto malformed;
			memcpy(&lost, raw + h.size - sizeof(lost), sizeof(lost));
			if (!lost || lost > UINT64_MAX - w->lost)
				goto malformed;
			w->lost += lost;
			if (h.type == PERF_RECORD_LOST)
				w->ring_lost += lost;
			break;
		case PERF_RECORD_THROTTLE:
		case PERF_RECORD_UNTHROTTLE:
			if (h.size != 32)
				goto malformed;
			w->throttled++;
			break;
		default:
			goto malformed;
		}
		raw += h.size;
		bytes -= h.size;
	}
	return true;
malformed:
	w->malformed++;
	return false;
}

/* PERF_FORMAT_LOST counts ring drops, including ones for which the
 * PERF_RECORD_LOST record will only be emitted in a subsequent interval.
 * PERF_RECORD_LOST_SAMPLES from the hardware is a separate loss source.
 */
struct ap_loss {
	uint64_t counter, reported;
};

static inline bool ap_settle_loss(struct ap_window *w, struct ap_loss *prior,
				  uint64_t counter)
{
	if (counter < prior->counter || prior->reported > counter ||
	    w->ring_lost > counter - prior->reported ||
	    w->lost - w->ring_lost > UINT64_MAX - (counter - prior->counter)) {
		w->malformed++;
		return false;
	}
	w->lost = (w->lost - w->ring_lost) + (counter - prior->counter);
	prior->reported += w->ring_lost;
	prior->counter = counter;
	return true;
}

static inline bool ap_complete(const struct ap_window *w, const struct ap_scope *live)
{
	return ap_same_scope(&w->scope, live) && w->end_ns > w->start_ns &&
	       w->valid && !w->stale && !w->foreign && !w->overflow &&
	       !w->lost && !w->throttled && !w->malformed;
}
#endif
