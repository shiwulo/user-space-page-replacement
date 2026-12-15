// SPDX-License-Identifier: GPL-2.0
/* Synthetic offline daemon windows only. Never open a hardware counter. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <linux/perf_event.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <unistd.h>

static uint64_t lost;
static int enabled;
static int mock_ioctl(int fd, unsigned long op, unsigned long arg)
{
	assert(fd == 57 && !arg);
	assert(op == (enabled ? PERF_EVENT_IOC_DISABLE : PERF_EVENT_IOC_ENABLE));
	enabled = !enabled;
	return 0;
}

static ssize_t mock_read(int fd, void *buf, size_t len)
{
	uint64_t counts[2] = { 0, lost };

	assert(fd == 57 && !enabled && len == sizeof(counts));
	memcpy(buf, counts, len);
	return len;
}

#define read mock_read
#define ioctl mock_ioctl
#define syscall(...) (abort(), -1L)
#include "access-feed.h"
#undef read
#undef ioctl
#undef syscall

#define ANON_BASE UINT64_C(0x80000000)
#define FILE_BASE UINT64_C(0x40000000)

static void check_fallback(const struct ap_report *r, const char *reason)
{
	assert(!strcmp(r->source, "pte") && !strcmp(r->reason, reason));
	for (unsigned i = 0; i < AP_FEED_HALF; i++)
		assert(!r->hits[0][i] && !r->hits[1][i]);
}

static void test_args(void)
{
	struct ap_feed f;
	struct ap_report r;
	pid_t owner = getpid() + 1;

	assert(ap_feed_open(&f, "disabled", 0, 0, 0) == 0);
	assert(!f.meta && !ap_feed_start(&f));
	ap_feed_finish(&f, true, &r);
	check_fallback(&r, "disabled");
	ap_feed_close(&f);
	ap_feed_close(&f);
	assert(ap_feed_open(&f, "invalid", owner, ANON_BASE, FILE_BASE) == -EINVAL);
	assert(ap_feed_open(&f, "auto", getpid(), ANON_BASE, FILE_BASE) == -EINVAL);
	assert(ap_feed_open(&f, "auto", 0, ANON_BASE, FILE_BASE) == -EINVAL);
	assert(ap_feed_open(&f, "auto", owner, 0, FILE_BASE) == -EINVAL);
	assert(ap_feed_open(&f, "auto", owner, ANON_BASE, FILE_BASE + 1) == -EINVAL);
	assert(ap_feed_open(&f, "auto", owner, ANON_BASE, ANON_BASE + 4096) == -EINVAL);
	assert(ap_feed_open(&f, "auto", owner, UINT64_MAX - 4095, FILE_BASE) == -EINVAL);
	f.err = ENXIO;
	f.reason = "open_failed";
	assert(!ap_feed_start(&f));
	ap_feed_finish(&f, true, &r);
	check_fallback(&r, "open_failed");
	assert(r.err == ENXIO);
}

static void reset(struct ap_feed *f)
{
	assert(!enabled && !f->active);
	f->meta->data_head = f->meta->data_tail = 0;
	assert(!ap_feed_start(f) && enabled);
	/* Ensure even coarse clocks yield a nonempty half-open interval. */
	f->start_ns -= 1000;
}

static void sample(struct ap_feed *f, uint64_t addr)
{
	struct ap_sample s = {
		.header = { PERF_RECORD_SAMPLE, PERF_RECORD_MISC_USER, sizeof(s) },
		.pid = f->owner, .tid = f->owner, .time = f->start_ns, .addr = addr,
	};
	uint8_t *ring = (uint8_t *)f->meta + AP_PAGE_BYTES;

	assert(f->meta->data_head + sizeof(s) <= AP_RING_BYTES);
	memcpy(ring + f->meta->data_head, &s, sizeof(s));
	f->meta->data_head += sizeof(s);
}

static void test_address_spaces(void)
{
	struct ap_window w = {
		.scope = { .pid = 17, .tid = 17, .mm = 1, .generation = 4,
			   .base = ANON_BASE, .file_base = FILE_BASE },
		.start_ns = 100, .end_ns = 200,
	};
	struct ap_sample s = {
		.header = { PERF_RECORD_SAMPLE, PERF_RECORD_MISC_USER, sizeof(s) },
		.pid = 17, .tid = 17, .time = 123, .addr = FILE_BASE + 4097,
	};
	struct ap_sample saved = s;
	struct ap_scope live = w.scope;

	assert(ap_parse(&w, &live, (uint8_t *)&s, sizeof(s)));
	assert(!memcmp(&s, &saved, sizeof(s)) && w.hits[AP_FEED_HALF + 1] == 1);
	live.file_base += AP_FEED_SPAN;
	ap_attribute(&w, &live, &s);
	live = w.scope;
	live.mm++;
	ap_attribute(&w, &live, &s);
	live = w.scope;
	live.generation++;
	ap_attribute(&w, &live, &s);
	assert(w.stale == 3 && w.valid == 1 && !ap_complete(&w, &live));
	w.scope.file_base = w.scope.base;
	assert(!ap_same_scope(&w.scope, &w.scope));
	w.scope.file_base = w.scope.base + AP_FEED_SPAN;
	assert(ap_same_scope(&w.scope, &w.scope));
	assert(ap_guest_bin(&w.scope, w.scope.file_base) == AP_FEED_HALF);
	assert(ap_guest_bin(&w.scope, UINT64_MAX) == AP_PAGES);
}

static void test_windows(void)
{
	struct ap_feed f = {
		.fd = 57, .owner = 87, .source = "pebs", .base = { ANON_BASE, FILE_BASE },
		.meta = calloc(1, AP_FEED_MAP),
	};
	struct ap_report r;

	assert(f.meta);
	f.meta->data_offset = AP_PAGE_BYTES;
	f.meta->data_size = AP_RING_BYTES;
	ap_feed_finish(&f, true, &r);
	check_fallback(&r, "missing_window");

	reset(&f);
	sample(&f, ANON_BASE);
	sample(&f, ANON_BASE + AP_FEED_SPAN - 1);
	sample(&f, FILE_BASE);
	sample(&f, FILE_BASE + AP_FEED_SPAN - 1);
	sample(&f, FILE_BASE - 1);
	sample(&f, FILE_BASE + AP_FEED_SPAN);
	sample(&f, AP_PAGE_BYTES); /* a real VA that matches a logical coordinate */
	sample(&f, 0);
	for (unsigned i = 0; i < 260; i++)
		sample(&f, FILE_BASE + 4097);
	ap_feed_finish(&f, true, &r);
	assert(!strcmp(r.source, "pebs") && !strcmp(r.reason, "ok"));
	assert(r.valid == 264 && r.samples == 268 && r.unattributed == 4);
	assert(r.outside == 3 && r.invalid == 1 && r.hits[1][1] == 255);
	assert(r.hits[0][0] == 1 && r.hits[0][255] == 1);
	assert(r.hits[1][0] == 1 && r.hits[1][255] == 1);

	reset(&f);
	ap_feed_finish(&f, true, &r);
	check_fallback(&r, "no_samples");
	reset(&f);
	sample(&f, 0);
	ap_feed_finish(&f, true, &r);
	check_fallback(&r, "no_valid_addr");
	reset(&f);
	sample(&f, FILE_BASE);
	ap_feed_finish(&f, false, &r);
	check_fallback(&r, "scope_gap");
	reset(&f);
	sample(&f, ANON_BASE);
	lost = 9;
	ap_feed_finish(&f, true, &r);
	check_fallback(&r, "lost");
	assert(r.lost == 9);
	reset(&f);
	f.meta->data_head = AP_RING_BYTES + 1;
	ap_feed_finish(&f, true, &r);
	check_fallback(&r, "overflow");
	reset(&f);
	sample(&f, ANON_BASE);
	f.meta->data_head--;
	ap_feed_finish(&f, true, &r);
	check_fallback(&r, "malformed");
	reset(&f);
	sample(&f, ANON_BASE);
	f.start_ns++;
	ap_feed_finish(&f, true, &r);
	check_fallback(&r, "sampling_gap");
	assert(r.stale == 1);
	reset(&f);
	f.owner++;
	sample(&f, ANON_BASE);
	f.owner--;
	ap_feed_finish(&f, true, &r);
	check_fallback(&r, "sampling_gap");
	assert(r.foreign == 1);
	reset(&f);
	f.source = "ibs";
	sample(&f, FILE_BASE + 99);
	ap_feed_finish(&f, true, &r);
	assert(!strcmp(r.source, "ibs") && !r.lost && r.hits[1][0] == 1);
	assert(!r.hits[0][0] && !enabled);
	free(f.meta);
}

int main(void)
{
	test_args();
	test_address_spaces();
	test_windows();
	puts("ACCESS_FEED_SYNTH scope=ok timer=ok ranges=ok loss=ok fallback=ok");
	return 0;
}
