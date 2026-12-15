// SPDX-License-Identifier: GPL-2.0
/* Explicit guest-only PTE control. One owner, one mm, one ENABLE lifetime.
 * No direct/background reclaim attribution. All masks describe logical pages.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "upager_mglru.h"
#include "upager_ring.h"

enum {
	PAGE = 4096, PAGES = 64, LEN = PAGES * PAGE, PICKS = 8,
	OFFSET = 16 * 1024 * 1024, PERIOD_MS = 50,
};

#define BIT64(i) (UINT64_C(1) << (i))
#define CHECK(expr) do { \
	if (!(expr)) { \
		fprintf(stderr, "access-pte line %d failed %s (errno %d)\n", \
			__LINE__, #expr, errno); \
		exit(1); \
	} \
} while (0)

struct owner {
	int disk, timer;
	unsigned char *anon, *file;
	size_t offset;
	struct up_ring_client *ring;
	struct up_mglru_epoch epoch;
};

static uint64_t now_ns(void)
{
	struct timespec ts;

	CHECK(!clock_gettime(CLOCK_MONOTONIC, &ts));
	return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + ts.tv_nsec;
}

/* Same byte stream as dual-disk.c. Validate the new offset after address reuse. */
static unsigned char tag(size_t pos)
{
	return 1 + (pos / PAGE * 13 + pos / 251) % 251;
}

static uint64_t resident(const unsigned char *area)
{
	unsigned char vec[PAGES];
	uint64_t mask = 0;

	CHECK(!mincore((void *)area, LEN, vec));
	for (unsigned i = 0; i < PAGES; i++)
		if (vec[i] & 1)
			mask |= BIT64(i);
	return mask;
}

static void touch(const struct owner *o, uint64_t mask)
{
	for (unsigned i = 0; i < PAGES; i++) {
		size_t off = (size_t)i * PAGE;

		if (mask & BIT64(i)) {
			CHECK(((volatile unsigned char *)o->anon)[off] == tag(off));
			CHECK(((volatile unsigned char *)o->file)[off] == tag(o->offset + off));
		}
	}
}

/* The timer signals a boundary. A missed tick, partial scan or resync
 * invalidates this controlled run. Never replay an expired tick as a cold bin.
 */
static void sample(struct owner *o, unsigned seq, uint64_t expected)
{
	struct up_mglru_epoch *ep = &o->epoch;
	uint64_t ticks, tick_ns, young[2] = { 0 };

	CHECK(read(o->timer, &ticks, sizeof(ticks)) == sizeof(ticks) && ticks == 1);
	tick_ns = now_ns();
	CHECK(!up_ring_refresh(o->ring, ep));
	CHECK(ep->seq == seq && ep->nid == 0);
	CHECK(up_ring_last_batch_full(o->ring) == (seq == 1));
	for (unsigned t = 0; t < 2; t++) {
		CHECK(ep->pages[t] == PAGES);
		for (unsigned i = 0; i < PAGES; i++) {
			uint16_t s = ep->state[t][i];

			CHECK((s & UP_MGLRU_PRESENT) &&
			      !(s & (UP_MGLRU_SWAPPED | UP_MGLRU_UNSUPPORTED)));
			if (s & UP_MGLRU_YOUNG)
				young[t] |= BIT64(i);
		}
	}
	printf("ACCESS_PTE_WINDOW source=pte seq=%u ticks=%" PRIu64 " tick_ns=%" PRIu64
	       " anon_young=%016" PRIx64 " file_young=%016" PRIx64 "\n",
	       seq, ticks, tick_ns, young[0], young[1]);
	CHECK(young[0] == expected && young[1] == expected);
}

/* Build a fresh policy vector from a complete PTE window. Compare the
 * observed eligibility and cost rather than hard-coding the cold half.
 */
static struct upm_vec *nominate(struct owner *o, struct up_mglru_apply *req,
				uint64_t seed, struct upm_select_info *si)
{
	struct upm_cfg cfg = {
		.window = UPM_MAX_GENS, .capacity = PAGES, .shadow_capacity = PICKS,
	};
	struct upm_vec *v = upm_create(&cfg, NULL);
	struct upm_pick picks[PICKS];
	uint64_t candidates = 0;
	uint16_t group = 0;

	CHECK(v);
	for (unsigned i = 0; i < PAGES; i++) {
		uint16_t s = o->epoch.state[UPM_FILE][i];
		uint16_t slot = UP_MGLRU_PAGES + i;
		struct upm_page p = {
			.cookie = slot, .type = UPM_FILE, .nr_pages = 1,
			.refs = (s & UP_MGLRU_REFS_MASK) >> UP_MGLRU_REFS_SHIFT,
			.flags = UPM_F_ELIGIBLE,
		};

		if (!(s & UP_MGLRU_ELIGIBLE) ||
		    (s & (UP_MGLRU_YOUNG | UP_MGLRU_DIRTY | UP_MGLRU_WRITEBACK |
			  UP_MGLRU_ACTIVE | UP_MGLRU_WORKINGSET)) ||
		    !up_ring_slot_unique(o->ring, req->seq, slot) ||
		    up_ring_slot_since(o->ring, req->seq, slot) == req->seq)
			continue;
		if (!candidates)
			group = s;
		CHECK(s == group);
		candidates |= BIT64(i);
		CHECK(upm_add(v, &p) == UPM_OK);
	}
	CHECK(__builtin_popcountll(candidates) == 32);
	CHECK(upm_select_seeded(v, UPM_MIN_SWAPPINESS, PAGES, picks, PICKS, si, seed) == UPM_OK);
	CHECK(si->picked == PICKS && si->tie_size == 32 && si->tie_drawn == PICKS);
	for (unsigned j = 0; j < PICKS; j++) {
		CHECK(picks[j].type == UPM_FILE && picks[j].nr_pages == 1 &&
		      picks[j].cookie >= UP_MGLRU_PAGES && picks[j].cookie < UP_MGLRU_PAGES + PAGES);
		req->slot[j] = picks[j].cookie;
		uint64_t bit = BIT64(req->slot[j] - UP_MGLRU_PAGES);

		CHECK(candidates & bit);
		candidates &= ~bit;
	}
	return v;
}

static void verify_batch(struct owner *o, bool remap)
{
	struct up_mglru_apply req = { .seq = o->epoch.seq, .count = PICKS };
	struct up_mglru_result res = {};
	uint64_t seed = remap ? 67890 : 12345;
	struct upm_select_info si;
	struct upm_vec *v = nominate(o, &req, seed, &si);
	uint64_t start, latency, expected = 0, absent;
	int status = 0, rc;

	if (remap) {
		/* The same VA now names a different range of the same block device.
		 * Fault in the replacement before trying the stale command.
		 */
		o->offset += LEN;
		CHECK(mmap(o->file, LEN, PROT_READ, MAP_SHARED | MAP_FIXED,
			   o->disk, o->offset) == o->file);
		CHECK(!madvise(o->file, LEN, MADV_RANDOM));
		touch(o, UINT64_MAX);
	} else {
		size_t off = (size_t)(req.slot[0] - UP_MGLRU_PAGES) * PAGE;

		CHECK(((volatile unsigned char *)o->file)[off] == tag(o->offset + off));
	}
	CHECK(resident(o->file) == UINT64_MAX && resident(o->anon) == UINT64_MAX);
	start = now_ns();
	rc = up_ring_apply(o->ring, &req, &res, &status);
	latency = now_ns() - start;
	CHECK(latency && !res.pageout);
	if (remap) {
		CHECK(rc == -ESTALE && up_ring_is_revoked(o->ring));
		CHECK(!up_ring_slot_unique(o->ring, req.seq, req.slot[0]));
		/* No completion for the revoked command. Only the first
		 * batch contributed masks to the accounting.
		 */
		CHECK(up_ring_get_stats(o->ring)->ev_done == 1);
		CHECK(up_ring_refresh(o->ring, NULL) == -ESTALE);
		CHECK(!res.recent && !res.isolated && !res.reclaimed);
	} else {
		CHECK(!rc && !status && res.seq == req.seq && res.count == PICKS);
		CHECK(res.recent == 1 && res.isolated == 0xfe && res.reclaimed == 0xfe);
	}
	for (unsigned j = 0; j < PICKS; j++) {
		if (res.reclaimed & (1U << j)) {
			expected |= BIT64(req.slot[j] - UP_MGLRU_PAGES);
			CHECK(upm_confirm(v, req.slot[j]) == UPM_OK);
		} else {
			CHECK(upm_reject(v, req.slot[j], remap ? UPM_REJ_KEEP :
					 UPM_REJ_ACTIVATED) == UPM_OK);
		}
	}
	absent = ~resident(o->file);
	CHECK(absent == expected && resident(o->anon) == UINT64_MAX);
	for (size_t i = 0; i < LEN; i++)
		CHECK(o->anon[i] == tag(i) && o->file[i] == tag(o->offset + i));
	CHECK(resident(o->file) == UINT64_MAX && resident(o->anon) == UINT64_MAX);

	/* Count logical refaults only for confirmed pages observed absent
	 * before demand readback, then present in the same registered range.
	 */
	for (unsigned i = 0; i < PAGES; i++) {
		struct upm_page p = {
			.cookie = UP_MGLRU_PAGES + i, .type = UPM_FILE, .nr_pages = 1,
			.flags = UPM_F_REFAULT,
		};
		if (absent & BIT64(i))
			CHECK(upm_add(v, &p) == UPM_OK);
	}
	CHECK(upm_get_stats(v)->refault_hits == (unsigned)__builtin_popcountll(absent));
	CHECK(!upm_selected_count(v) && !upm_selfcheck(v));
	printf("ACCESS_PTE_BATCH mode=%s seq=%" PRIu64 " seed=%" PRIu64
	       " tie=%u nominated=%u slots=", remap ? "remap" : "recent",
	       (uint64_t)req.seq, seed, si.tie_size, req.count);
	for (unsigned j = 0; j < PICKS; j++)
		printf("%s%u", j ? "," : "", req.slot[j]);
	printf(" recent=%02x isolated=%02x pageout=%02x reclaimed=%02x "
	       "evicted=%016" PRIx64 " refault=%" PRIu64 " latency_ns=%" PRIu64
	       " data_ok=1 rc=%d\n", res.recent, res.isolated, res.pageout, res.reclaimed,
	       absent, upm_get_stats(v)->refault_hits, latency, rc);
	upm_destroy(v);
}

int main(void)
{
	struct owner o = { .offset = OFFSET };
	struct up_anon_region reg = { .pages = PAGES };
	struct itimerspec period = {
		.it_interval.tv_nsec = PERIOD_MS * 1000000,
		.it_value.tv_nsec = PERIOD_MS * 1000000,
	};
	const uint64_t low = UINT32_MAX;
	const size_t span = LEN + 2 * PAGE;
	unsigned char *base;
	int ctl, cg, rfd;
	uint32_t nid = 0;
	cpu_set_t cpus;

	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	CHECK(!sched_setaffinity(0, sizeof(cpus), &cpus));
	cg = open("/sys/fs/cgroup/pagerlab/cgroup.procs", O_WRONLY | O_CLOEXEC);
	CHECK(cg >= 0 && write(cg, "0", 1) == 1);
	close(cg);
	ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	o.disk = open("/dev/vdb", O_RDONLY | O_CLOEXEC);
	CHECK(ctl >= 0 && o.disk >= 0 && sysconf(_SC_PAGESIZE) == PAGE);

	base = mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(base != MAP_FAILED);
	o.anon = mmap(base + PAGE, LEN, PROT_READ | PROT_WRITE,
		      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	CHECK(o.anon == base + PAGE);
	o.file = mmap(NULL, LEN, PROT_READ, MAP_SHARED, o.disk, o.offset);
	CHECK(o.file != MAP_FAILED && !madvise(o.file, LEN, MADV_RANDOM));
	for (size_t i = 0; i < LEN; i++)
		o.anon[i] = tag(i);
	touch(&o, UINT64_MAX);
	/* Drain this CPU's pending LRU additions without touching test PTEs. */
	CHECK(!mprotect(base, PAGE, PROT_READ | PROT_WRITE));
	*(volatile unsigned char *)base = 1;
	CHECK(!madvise(base, PAGE, MADV_COLD));
	CHECK(!mprotect(base, PAGE, PROT_NONE));
	rfd = ioctl(ctl, UP_PRE_REGION_CREATE);
	CHECK(rfd >= 0);
	reg.start = (uintptr_t)o.anon;
	CHECK(!ioctl(rfd, UP_PRE_REGION_SET, &reg));
	reg.start = (uintptr_t)o.file;
	CHECK(!ioctl(rfd, UP_PRE_REGION_FILE_SET, &reg));
	CHECK(!ioctl(rfd, UP_PRE_MGLRU_ENABLE, &nid));
	o.ring = up_ring_open(rfd, NULL);
	CHECK(o.ring);

	o.timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
	CHECK(o.timer >= 0 && !timerfd_settime(o.timer, 0, &period, NULL));
	sample(&o, 1, UINT64_MAX);
	sample(&o, 2, 0);
	touch(&o, low);
	sample(&o, 3, low);
	touch(&o, ~low);
	sample(&o, 4, ~low);
	verify_batch(&o, false);
	sample(&o, 5, UINT64_MAX);
	touch(&o, low);
	sample(&o, 6, low);
	verify_batch(&o, true);
	CHECK(!up_ring_get_stats(o.ring)->overflows && !up_ring_get_stats(o.ring)->resyncs);
	printf("ACCESS_PTE_RESULT status=verified source=pte windows=6 period_ms=%d "
	       "overflows=0 revoked=1\n", PERIOD_MS);
	close(o.timer);
	up_ring_close(o.ring);
	close(rfd);
	close(ctl);
	close(o.disk);
	munmap(base, span);
	munmap(o.file, LEN);
	return 0;
}
