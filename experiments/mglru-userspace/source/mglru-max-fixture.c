// SPDX-License-Identifier: GPL-2.0
/* Isolated, disposable KVM guest test for armed userspace MGLRU nominations
 * (UP_RING_ARM / UP_RING_CANCEL) triggered by real cgroup v2 memory.max
 * direct charge reclaim (mglru-max-cold0 / mglru-max-cold1).
 *
 * Statically linked with upager_mglru.c so page selection comes from the real
 * userspace MGLRU core rather than hardcoded slots or kernel native reclaim.
 * No raw VA, PA, or PFN is ever printed.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/upager_batch.h>
#include <poll.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "upager_mglru.h"

#ifndef UP_RING_ARM
#define UP_RING_ARM _IO(0xb7, 118)
#endif
#ifndef UP_RING_CANCEL
#define UP_RING_CANCEL _IO(0xb7, 119)
#endif

#define CG "/sys/fs/cgroup/pagerlab/"

enum {
	PAGE = 4096,
	TEST_PAGES = 256,
	HALF_PAGES = 128,
	TEST_LEN = TEST_PAGES * PAGE,
	PRESSURE_PAGES = 512,
	PRESSURE_LEN = PRESSURE_PAGES * PAGE,
	HEADROOM_PAGES = 16,
	WARMUP_ROUNDS = 4,
	ARM_ROUND = 5,
	UPM_WINDOW = 4,
	TRIGGER_TIMEOUT_MS = 10000,
};

struct bm256 {
	uint64_t w[4];
};

struct cg_snapshot {
	unsigned long cur_before;
	unsigned long limit;
	unsigned long cur_after;
	unsigned long setup_max_delta;
	unsigned long setup_steal_delta;
	unsigned long max_delta;
	unsigned long oom_total;
	unsigned long oom_kill_total;
	unsigned long pgscan_direct;
	unsigned long pgsteal_direct;
};

struct refresh_summary {
	uint64_t seq;
	uint32_t pages[2];
	uint32_t full;
	uint32_t adds;
	uint32_t mods;
	uint32_t dels;
	uint32_t changes;
};

static void check(int ok, const char *why)
{
	if (!ok) {
		perror(why);
		exit(2);
	}
}

static size_t page_round_up(size_t n)
{
	return (n + (size_t)PAGE - 1) & ~((size_t)PAGE - 1);
}

static uint32_t load_u32_acq(const __u32 *p)
{
	return atomic_load_explicit((const _Atomic __u32 *)p, memory_order_acquire);
}

static void store_u32_rel(__u32 *p, uint32_t v)
{
	atomic_store_explicit((_Atomic __u32 *)p, v, memory_order_release);
}

static uint64_t now_ns(void)
{
	struct timespec ts;

	check(!clock_gettime(CLOCK_MONOTONIC, &ts), "clock_gettime");
	return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static void control(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	ssize_t n = (ssize_t)strlen(value);

	check(fd >= 0 && write(fd, value, (size_t)n) == n, path);
	close(fd);
}

static unsigned long read_u64_file(const char *path)
{
	FILE *f = fopen(path, "r");
	unsigned long v = 0;

	check(f != NULL && fscanf(f, "%lu", &v) == 1, path);
	fclose(f);
	return v;
}

static unsigned long counter(const char *path, const char *key)
{
	FILE *f = fopen(path, "r");
	char name[128];
	unsigned long value;

	check(f != NULL, path);
	while (fscanf(f, "%127s %lu", name, &value) == 2) {
		if (!strcmp(name, key)) {
			fclose(f);
			return value;
		}
	}
	fprintf(stderr, "missing counter %s in %s\n", key, path);
	exit(2);
}

static void write_full(int fd, const void *buf, size_t n)
{
	const unsigned char *p = buf;

	while (n > 0) {
		ssize_t r = write(fd, p, n);

		if (r < 0 && errno == EINTR)
			continue;
		check(r > 0, "pipe write");
		p += r;
		n -= (size_t)r;
	}
}

static void read_full(int fd, void *buf, size_t n)
{
	unsigned char *p = buf;

	while (n > 0) {
		ssize_t r = read(fd, p, n);

		if (r < 0 && errno == EINTR)
			continue;
		check(r > 0, "pipe read");
		p += r;
		n -= (size_t)r;
	}
}

static unsigned char tag(size_t i)
{
	return (unsigned char)(1 + (i / PAGE * 13 + i / 251) % 251);
}

static unsigned char pressure_tag(unsigned p)
{
	return (unsigned char)(0x5a ^ ((p * 37U + 11U) & 0xffU));
}

/* 256-bit bitmap helpers for exact page-level mincore & nomination checks. */
static void bm_zero(struct bm256 *b)
{
	memset(b, 0, sizeof(*b));
}

static void bm_set(struct bm256 *b, unsigned idx)
{
	check(idx < TEST_PAGES, "bm_set idx");
	b->w[idx / 64] |= UINT64_C(1) << (idx % 64);
}

static bool bm_test(const struct bm256 *b, unsigned idx)
{
	check(idx < TEST_PAGES, "bm_test idx");
	return (b->w[idx / 64] & (UINT64_C(1) << (idx % 64))) != 0;
}

static struct bm256 bm_all(void)
{
	struct bm256 b;

	for (unsigned i = 0; i < 4; i++)
		b.w[i] = UINT64_MAX;
	return b;
}

static struct bm256 bm_half(int cold1)
{
	struct bm256 b;

	bm_zero(&b);
	if (cold1) {
		b.w[2] = UINT64_MAX;
		b.w[3] = UINT64_MAX;
	} else {
		b.w[0] = UINT64_MAX;
		b.w[1] = UINT64_MAX;
	}
	return b;
}

static struct bm256 bm_not(const struct bm256 *a)
{
	struct bm256 r;

	for (unsigned i = 0; i < 4; i++)
		r.w[i] = ~a->w[i];
	return r;
}

static struct bm256 bm_and(const struct bm256 *a, const struct bm256 *b)
{
	struct bm256 r;

	for (unsigned i = 0; i < 4; i++)
		r.w[i] = a->w[i] & b->w[i];
	return r;
}

static struct bm256 bm_andnot(const struct bm256 *a, const struct bm256 *b)
{
	struct bm256 r;

	for (unsigned i = 0; i < 4; i++)
		r.w[i] = a->w[i] & ~b->w[i];
	return r;
}

static bool bm_eq(const struct bm256 *a, const struct bm256 *b)
{
	return memcmp(a, b, sizeof(*a)) == 0;
}

static unsigned bm_popcount(const struct bm256 *a)
{
	unsigned n = 0;

	for (unsigned i = 0; i < 4; i++)
		n += (unsigned)__builtin_popcountll(a->w[i]);
	return n;
}

static void bm_fmt(const struct bm256 *a, char out[65])
{
	int n = snprintf(out, 65, "%016" PRIx64 "%016" PRIx64 "%016" PRIx64 "%016" PRIx64,
			 a->w[3], a->w[2], a->w[1], a->w[0]);

	check(n == 64, "bm_fmt");
}

static struct bm256 resident_bm(unsigned char *area)
{
	unsigned char vec[TEST_PAGES];
	struct bm256 b;

	bm_zero(&b);
	check(!mincore(area, TEST_LEN, vec), "mincore");
	for (unsigned i = 0; i < TEST_PAGES; i++)
		if (vec[i] & 1)
			bm_set(&b, i);
	return b;
}

static unsigned char *alloc_guarded_anon(size_t len, void **guard_base, size_t *guard_len)
{
	size_t total = len + 2 * (size_t)PAGE;
	unsigned char *base = mmap(NULL, total, PROT_NONE,
				   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	check(base != MAP_FAILED, "guard mmap");
	unsigned char *p = mmap(base + PAGE, len, PROT_READ | PROT_WRITE,
				MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	check(p == base + PAGE, "anon mmap");
	(void)madvise(p, len, MADV_NOHUGEPAGE);
	*guard_base = base;
	*guard_len = total;
	return p;
}

static unsigned char *map_file_slice(int disk, off_t off, size_t len)
{
	unsigned char *p = mmap(NULL, len, PROT_READ, MAP_SHARED, disk, off);

	check(p != MAP_FAILED && !madvise(p, len, MADV_RANDOM), "file mmap");
	return p;
}

static int create_bound_region(int ctl, unsigned char *anon, unsigned char *file, unsigned pages)
{
	int rfd = ioctl(ctl, UP_PRE_REGION_CREATE);
	struct up_anon_region reg = { .start = (uintptr_t)anon, .pages = pages, .reserved = 0 };

	check(rfd >= 0, "region create");
	check(!ioctl(rfd, UP_PRE_REGION_SET, &reg), "region set anon");
	reg.start = (uintptr_t)file;
	check(!ioctl(rfd, UP_PRE_REGION_FILE_SET, &reg), "region set file");
	return rfd;
}

static int select_readable(int fd, int timeout_ms)
{
	fd_set rfds;
	struct timeval tv = {
		.tv_sec = timeout_ms / 1000,
		.tv_usec = (timeout_ms % 1000) * 1000,
	};

	FD_ZERO(&rfds);
	FD_SET(fd, &rfds);
	int rc = select(fd + 1, &rfds, NULL, NULL, &tv);

	check(rc >= 0, "select");
	return rc > 0 && FD_ISSET(fd, &rfds);
}

/* Drain one REFRESH BEGIN..END batch from CQ into local inventory mirror. */
static void drain_refresh(const struct up_ring_cq *cq, struct up_ring_sq *sq,
			  uint32_t *cq_head, uint16_t inv[2][TEST_PAGES],
			  struct refresh_summary *out)
{
	uint32_t tail = load_u32_acq(&cq->tail);
	uint32_t avail = tail - *cq_head;

	memset(out, 0, sizeof(*out));
	check(avail >= 2 && avail <= UP_RING_CQ_SIZE, "refresh avail");

	const struct up_ring_event *ev = &cq->event[*cq_head & (UP_RING_CQ_SIZE - 1)];

	check(ev->op == UP_RING_BEGIN && ev->reserved == 0, "begin op");
	out->seq = ev->seq;
	out->pages[0] = ev->begin.pages[0];
	out->pages[1] = ev->begin.pages[1];
	out->full = ev->begin.full;
	check(out->pages[0] == TEST_PAGES && out->pages[1] == TEST_PAGES, "begin pages");
	if (out->full)
		memset(inv, 0, sizeof(uint16_t) * 2 * TEST_PAGES);
	(*cq_head)++;

	int saw_end = 0;
	while (*cq_head != tail) {
		ev = &cq->event[*cq_head & (UP_RING_CQ_SIZE - 1)];
		(*cq_head)++;
		check(ev->seq == out->seq && ev->reserved == 0, "event seq");
		if (ev->op == UP_RING_END) {
			out->changes = ev->end.changes;
			saw_end = 1;
			break;
		}
		unsigned kind = ev->slot >= UP_MGLRU_PAGES ? 1U : 0U;
		unsigned idx = kind ? (unsigned)(ev->slot - UP_MGLRU_PAGES) : (unsigned)ev->slot;

		check(idx < TEST_PAGES, "event slot range");
		if (ev->op == UP_RING_ADD) {
			check(inv[kind][idx] == 0 && ev->state != 0, "add state");
			inv[kind][idx] = ev->state;
			out->adds++;
		} else if (ev->op == UP_RING_MOD) {
			check(inv[kind][idx] != 0 && ev->state != 0, "mod state");
			inv[kind][idx] = ev->state;
			out->mods++;
		} else if (ev->op == UP_RING_DEL) {
			check(inv[kind][idx] != 0 && ev->state == 0, "del state");
			inv[kind][idx] = 0;
			out->dels++;
		} else {
			check(0, "unexpected cq op");
		}
	}
	check(saw_end && *cq_head == tail, "end and drained");
	check(out->changes == out->adds + out->mods + out->dels, "changes count");
	store_u32_rel(&sq->cq_head, *cq_head);
}

/* Feed complete mirrored ring inventory into userspace MGLRU (upager_mglru.c).
 * Note: REFRESH only emits state deltas, so a hot page that stayed YOUNG across
 * consecutive rounds retains UP_MGLRU_YOUNG in inv[][] without emitting a MOD;
 * feeding the full mirror preserves exact per-epoch young observations.
 */
static void feed_mglru(struct upm_vec *v, uint16_t inv[2][TEST_PAGES],
		       uint8_t last_refs[2][TEST_PAGES], uint32_t *young_file_out)
{
	uint32_t yf = 0;

	for (unsigned kind = 0; kind < 2; kind++) {
		for (unsigned i = 0; i < TEST_PAGES; i++) {
			uint16_t s = inv[kind][i];
			uint64_t cookie = (uint64_t)kind * UP_MGLRU_PAGES + i;
			bool pres = (s & UP_MGLRU_PRESENT) && !(s & UP_MGLRU_SWAPPED) &&
				    !(s & UP_MGLRU_UNSUPPORTED);
			bool elig = (s & UP_MGLRU_ELIGIBLE) && !(s & UP_MGLRU_WRITEBACK);
			bool yg = pres && (s & UP_MGLRU_YOUNG);
			struct upm_page_info pi;
			bool known = upm_page_info(v, cookie, &pi) == UPM_OK;

			if (!pres) {
				if (known)
					check(upm_invalidate(v, cookie) == UPM_OK, "upm inval");
				last_refs[kind][i] = 0;
				continue;
			}
			if (kind == 1 && yg)
				yf++;
			uint32_t refs = (s & UP_MGLRU_REFS_MASK) >> UP_MGLRU_REFS_SHIFT;

			if (refs > UPM_REFS_MAX)
				refs = UPM_REFS_MAX;
			if (!known) {
				struct upm_page p = {
					.cookie = cookie,
					.type = kind,
					.refs = refs,
					.nr_pages = 1,
					.flags = (elig ? UPM_F_ELIGIBLE : 0) |
						 ((s & UP_MGLRU_WORKINGSET) ? UPM_F_WORKINGSET : 0) |
						 ((s & UP_MGLRU_ACTIVE) ? UPM_F_ACTIVE : 0) |
						 UPM_F_REFAULT,
				};

				check(upm_add(v, &p) == UPM_OK, "upm_add");
				last_refs[kind][i] = (uint8_t)refs;
				if (yg) {
					struct upm_obs o = {
						.cookie = cookie,
						.type = kind,
						.young = true,
						.eligible = elig,
					};

					check(upm_observe(v, &o) == UPM_OK, "upm_observe init");
				}
			} else {
				uint32_t delta = refs > last_refs[kind][i] ?
						 refs - last_refs[kind][i] : 0;
				struct upm_obs o = {
					.cookie = cookie,
					.type = kind,
					.young = yg,
					.fd_accesses = delta,
					.eligible = elig,
				};

				check(upm_observe(v, &o) == UPM_OK, "upm_observe");
				last_refs[kind][i] = (uint8_t)refs;
			}
		}
	}
	if (upm_should_age(v, 0, NULL))
		check(upm_age(v, 0) == UPM_OK, "upm_age");
	if (young_file_out)
		*young_file_out = yf;
}

/* Select exactly UP_MGLRU_BATCH (32) eligible cold file pages via upm_select(). */
static void select_32_cold_file(struct upm_vec *v, struct upm_pick picks[UP_MGLRU_BATCH],
				unsigned cold_start, struct bm256 *mask_out)
{
	struct upm_select_info si;
	int st = UPM_NEED_AGING;

	for (unsigned tries = 0; tries < 3; tries++) {
		st = upm_select(v, 0, UPM_MAX_BATCH, picks, UP_MGLRU_BATCH, &si);
		if (st == UPM_OK)
			break;
		if (st == UPM_NEED_AGING) {
			check(upm_age(v, 0) == UPM_OK, "upm_age retry");
			continue;
		}
		break;
	}
	check(st == UPM_OK && si.type == UPM_FILE && si.picked == UP_MGLRU_BATCH, "upm_select 32");
	bm_zero(mask_out);
	for (unsigned i = 0; i < UP_MGLRU_BATCH; i++) {
		uint64_t slot = picks[i].cookie;

		check(picks[i].type == UPM_FILE, "pick type file");
		check(slot >= UP_MGLRU_PAGES + cold_start &&
		      slot < UP_MGLRU_PAGES + cold_start + HALF_PAGES, "pick in cold half");
		unsigned idx = (unsigned)(slot - UP_MGLRU_PAGES);

		check(!bm_test(mask_out, idx), "pick unique");
		bm_set(mask_out, idx);
	}
}

static void touch_hot_file(unsigned char *file, unsigned hot_start)
{
	__asm__ volatile("" ::: "memory");
	for (unsigned i = hot_start; i < hot_start + HALF_PAGES; i++) {
		size_t off = (size_t)i * PAGE;

		check(((volatile unsigned char *)file)[off] == tag(off), "touch hot file");
	}
	__asm__ volatile("" ::: "memory");
}

static void build_apply_cmd(struct up_mglru_apply *cmd, uint64_t seq,
			    const struct upm_pick picks[UP_MGLRU_BATCH])
{
	memset(cmd, 0, sizeof(*cmd));
	cmd->seq = seq;
	cmd->count = UP_MGLRU_BATCH;
	for (unsigned i = 0; i < UP_MGLRU_BATCH; i++)
		cmd->slot[i] = (uint16_t)picks[i].cookie;
}

static void poison_sq_slot(struct up_ring_sq *sq, uint32_t pos, unsigned hot_start)
{
	volatile struct up_mglru_apply *dst = &sq->cmd[pos & (UP_RING_SQ_SIZE - 1)];

	dst->seq = 0;
	dst->count = UP_MGLRU_BATCH;
	dst->reserved = 0xdeadbeefU;
	for (unsigned i = 0; i < UP_MGLRU_BATCH; i++)
		dst->slot[i] = (uint16_t)(UP_MGLRU_PAGES + hot_start + i);
	atomic_thread_fence(memory_order_seq_cst);
}

static void drain_single_done(const struct up_ring_cq *cq, struct up_ring_sq *sq,
			      uint32_t *cq_head, struct up_ring_event *done_out)
{
	uint32_t tail = load_u32_acq(&cq->tail);
	uint32_t avail = tail - *cq_head;

	check(avail == 1, "single done event");
	*done_out = cq->event[*cq_head & (UP_RING_CQ_SIZE - 1)];
	check(done_out->op == UP_RING_DONE && done_out->reserved == 0, "done op");
	(*cq_head)++;
	store_u32_rel(&sq->cq_head, *cq_head);
}

static int run_owner_child(const char *mode, int cold1, int to_parent, int from_parent)
{
	unsigned cold_start = cold1 ? HALF_PAGES : 0;
	unsigned hot_start = cold1 ? 0 : HALF_PAGES;
	struct bm256 cold_mask = bm_half(cold1);
	struct bm256 hot_mask = bm_not(&cold_mask);
	struct bm256 full_bm = bm_all();

	cpu_set_t cpus;
	unsigned char *scratch = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
				      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	check(scratch != MAP_FAILED, "scratch");
	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	check(!sched_setaffinity(0, sizeof(cpus), &cpus), "pin cpu0");
	*(volatile unsigned char *)scratch = 1;

	/* Owner enters pagerlab cgroup before touching working set and enabling MGLRU. */
	control(CG "cgroup.procs", "0");

	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	int disk = open("/dev/vdb", O_RDONLY | O_CLOEXEC);
	check(ctl >= 0 && disk >= 0, "open devices");

	void *anon_guard = NULL, *press_guard = NULL;
	size_t anon_guard_len = 0, press_guard_len = 0;
	unsigned char *anon = alloc_guarded_anon(TEST_LEN, &anon_guard, &anon_guard_len);
	unsigned char *file = map_file_slice(disk, 0, TEST_LEN);
	/* Pre-map anonymous pressure buffer untouched so faults only charge pages. */
	unsigned char *pressure = alloc_guarded_anon(PRESSURE_LEN, &press_guard, &press_guard_len);

	for (size_t i = 0; i < TEST_LEN; i++) {
		anon[i] = tag(i);
		check(((volatile unsigned char *)file)[i] == tag(i), "initial file touch");
	}
	check(bm_eq(&(struct bm256){ .w = { resident_bm(anon).w[0], resident_bm(anon).w[1],
					    resident_bm(anon).w[2], resident_bm(anon).w[3] } },
		    &full_bm), "initial anon resident");
	struct bm256 init_file = resident_bm(file);

	check(bm_eq(&init_file, &full_bm), "initial file resident");
	check(!madvise(scratch, PAGE, MADV_COLD), "drain");

	int rfd = create_bound_region(ctl, anon, file, TEST_PAGES);
	uint32_t nid = 0;
	check(!ioctl(rfd, UP_PRE_MGLRU_ENABLE, &nid), "enable");

	int ring_fd = ioctl(rfd, UP_PRE_MGLRU_RING, 0);
	check(ring_fd >= 0, "ring open");

	size_t cq_len = page_round_up(sizeof(struct up_ring_cq));
	size_t sq_len = page_round_up(sizeof(struct up_ring_sq));
	const struct up_ring_cq *cq = mmap(NULL, cq_len, PROT_READ, MAP_SHARED, ring_fd, 0);
	struct up_ring_sq *sq = mmap(NULL, sq_len, PROT_READ | PROT_WRITE, MAP_SHARED,
				     ring_fd, (off_t)UP_RING_SQ_PGOFF * PAGE);
	check(cq != MAP_FAILED && sq != MAP_FAILED, "ring mmap");

	struct upm_cfg cfg = {
		.window = UPM_WINDOW,
		.capacity = 4 * TEST_PAGES,
		.shadow_capacity = 4 * TEST_PAGES,
		.memcg_id = 0,
		.node_id = 0,
	};
	int upm_err = 0;
	struct upm_vec *v = upm_create(&cfg, &upm_err);
	check(v != NULL && upm_err == UPM_OK, "upm_create");

	uint32_t cq_head = 0, sq_tail = 0;
	uint16_t inv[2][TEST_PAGES] = { { 0 } };
	uint8_t last_refs[2][TEST_PAGES] = { { 0 } };
	struct refresh_summary rs;
	uint32_t last_young_file = 0;

	/* Rounds 1..4: warm up userspace MGLRU so hot half promotes and cold half stays oldest. */
	for (unsigned round = 1; round <= WARMUP_ROUNDS; round++) {
		if (round > 1)
			touch_hot_file(file, hot_start);
		check(!ioctl(ring_fd, UP_RING_REFRESH, 0), "warmup refresh");
		check(select_readable(ring_fd, 50), "warmup readable");
		drain_refresh(cq, sq, &cq_head, inv, &rs);
		check(rs.seq == round && rs.full == (round == 1 ? 1U : 0U), "warmup seq");
		feed_mglru(v, inv, last_refs, &last_young_file);
		if (round > 1)
			check(last_young_file == HALF_PAGES, "warmup hot young count");
	}
	check(upm_tracked(v) == 2 * TEST_PAGES && upm_selfcheck(v) == 0, "upm warmup state");

	printf("MGLRU_MAX_PREP mode=%s pages=%u half=%u rounds=%u tracked=%u hot_young=%u "
	       "max_seq=%" PRIu64 " min_file=%" PRIu64 " nr_gens=%u\n",
	       mode, TEST_PAGES, HALF_PAGES, WARMUP_ROUNDS, upm_tracked(v), last_young_file,
	       upm_max_seq(v), upm_min_seq(v, UPM_FILE), upm_nr_gens(v, UPM_FILE));
	fflush(stdout);

	/* Empty CANCEL before any ARM -> -ENOENT. */
	check(ioctl(ring_fd, UP_RING_CANCEL, 0) == -1 && errno == ENOENT, "empty cancel 1");

	/* Select 32 cold file pages on seq=4, test ARM -> busy guards -> CANCEL (-ECANCELED). */
	struct upm_pick cancel_picks[UP_MGLRU_BATCH];
	struct bm256 cancel_mask;
	select_32_cold_file(v, cancel_picks, cold_start, &cancel_mask);

	struct up_mglru_apply cmd;
	build_apply_cmd(&cmd, WARMUP_ROUNDS, cancel_picks);
	sq->cmd[sq_tail & (UP_RING_SQ_SIZE - 1)] = cmd;
	sq_tail++;
	store_u32_rel(&sq->tail, sq_tail);

	check(!ioctl(ring_fd, UP_RING_ARM, 0), "arm cancel test");
	check(load_u32_acq(&cq->sq_head) == sq_tail, "arm advanced sq_head");
	check(load_u32_acq(&cq->tail) == cq_head, "arm emits no immediate done");
	struct bm256 after_arm1 = resident_bm(file);
	check(bm_eq(&after_arm1, &full_bm), "arm1 no eviction");

	/* Post 1 dummy SQ command while checking busy guards so ENTER/ARM cannot fail with EAGAIN. */
	sq->cmd[sq_tail & (UP_RING_SQ_SIZE - 1)] = cmd;
	store_u32_rel(&sq->tail, sq_tail + 1);
	check(ioctl(ring_fd, UP_RING_REFRESH, 0) == -1 && errno == EBUSY, "busy refresh");
	check(ioctl(ring_fd, UP_RING_ENTER, 0) == -1 && errno == EBUSY, "busy enter");
	check(ioctl(ring_fd, UP_RING_ARM, 0) == -1 && errno == EBUSY, "busy arm");
	check(ioctl(ring_fd, UP_RING_RESYNC, 0) == -1 && errno == EBUSY, "busy resync");
	check(load_u32_acq(&cq->sq_head) == sq_tail, "busy did not consume sq");
	store_u32_rel(&sq->tail, sq_tail);

	check(!ioctl(ring_fd, UP_RING_CANCEL, 0), "cancel armed");
	struct up_ring_event cancel_done;
	drain_single_done(cq, sq, &cq_head, &cancel_done);
	check(cancel_done.seq == WARMUP_ROUNDS && cancel_done.done.status == -ECANCELED &&
	      cancel_done.done.isolated == 0 && cancel_done.done.reclaimed == 0 &&
	      cancel_done.done.pageout == 0 && cancel_done.done.recent == 0, "cancel done fields");
	struct bm256 after_cancel = resident_bm(file);
	check(bm_eq(&after_cancel, &full_bm), "cancel no eviction");
	check(ioctl(ring_fd, UP_RING_CANCEL, 0) == -1 && errno == ENOENT, "empty cancel 2");

	/* Put cancelled picks back into userspace MGLRU before fresh epoch seq=5. */
	for (unsigned i = 0; i < UP_MGLRU_BATCH; i++)
		check(upm_reject(v, cancel_picks[i].cookie, UPM_REJ_KEEP) == UPM_OK,
		      "reject cancelled");

	printf("MGLRU_MAX_CANCEL empty_enoent=1 arm_ok=1 sq_head_adv=1 refresh_ebusy=1 "
	       "enter_ebusy=1 arm_ebusy=1 resync_ebusy=1 cancel_ecanceled=1 "
	       "post_cancel_enoent=1 evicted=0\n");
	fflush(stdout);

	/* Round 5 (fresh epoch seq=5): touch hot half, REFRESH, select 32 cold file pages, ARM. */
	touch_hot_file(file, hot_start);
	check(!ioctl(ring_fd, UP_RING_REFRESH, 0), "arm round refresh");
	check(select_readable(ring_fd, 50), "arm round readable");
	drain_refresh(cq, sq, &cq_head, inv, &rs);
	check(rs.seq == ARM_ROUND && rs.full == 0, "arm round seq");
	feed_mglru(v, inv, last_refs, &last_young_file);
	check(last_young_file == HALF_PAGES, "arm round hot young");

	struct upm_pick arm_picks[UP_MGLRU_BATCH];
	struct bm256 nominated_bm;
	select_32_cold_file(v, arm_picks, cold_start, &nominated_bm);

	build_apply_cmd(&cmd, ARM_ROUND, arm_picks);
	uint32_t armed_sq_pos = sq_tail;
	sq->cmd[armed_sq_pos & (UP_RING_SQ_SIZE - 1)] = cmd;
	sq_tail++;
	store_u32_rel(&sq->tail, sq_tail);

	check(!ioctl(ring_fd, UP_RING_ARM, 0), "formal arm");
	check(load_u32_acq(&cq->sq_head) == sq_tail, "formal arm sq_head");

	/* Immediately poison the SQ entry to prove kernel retained a private copy. */
	poison_sq_slot(sq, armed_sq_pos, hot_start);

	int arm_no_done = (load_u32_acq(&cq->tail) == cq_head);
	struct bm256 file_before = resident_bm(file);
	struct bm256 anon_before = resident_bm(anon);
	unsigned arm_evicted = bm_popcount(&(struct bm256){
		.w = { full_bm.w[0] & ~file_before.w[0], full_bm.w[1] & ~file_before.w[1],
		       full_bm.w[2] & ~file_before.w[2], full_bm.w[3] & ~file_before.w[3] }
	});
	check(arm_no_done && arm_evicted == 0 && bm_eq(&anon_before, &full_bm), "pre-pressure arm");

	char nom_hex[65];
	bm_fmt(&nominated_bm, nom_hex);
	printf("MGLRU_MAX_ARM seq=%u picks=%u sq_poisoned=1 no_immediate_done=%d "
	       "pre_evicted=%u nominated=%s\n",
	       ARM_ROUND, UP_MGLRU_BATCH, arm_no_done, arm_evicted, nom_hex);
	fflush(stdout);

	/* Handshake with root parent: parent sets memory.max slightly above memory.current. */
	unsigned char sig = 'R';
	write_full(to_parent, &sig, 1);
	read_full(from_parent, &sig, 1);
	check(sig == 'G', "parent go");

	/* Confirm setting memory.max above memory.current did not fire the armed nomination. */
	int pre_write_no_done = (load_u32_acq(&cq->tail) == cq_head);

	/* Write extra anonymous pressure pages one by one; stop immediately on CQ DONE. */
	uint64_t t0 = now_ns();
	uint64_t elapsed_ms = 0;
	unsigned pages_written = 0;
	int triggered = 0;

	for (unsigned p = 0; p < PRESSURE_PAGES; p++) {
		((volatile unsigned char *)pressure)[(size_t)p * PAGE] = pressure_tag(p);
		pages_written = p + 1;
		if (load_u32_acq(&cq->tail) != cq_head) {
			triggered = 1;
			elapsed_ms = (now_ns() - t0) / UINT64_C(1000000);
			break;
		}
		elapsed_ms = (now_ns() - t0) / UINT64_C(1000000);
		if (elapsed_ms >= TRIGGER_TIMEOUT_MS)
			break;
	}

	/* Notify root parent immediately so it snapshots counters & lifts memory.max. */
	sig = 'D';
	write_full(to_parent, &sig, 1);

	struct cg_snapshot cg;
	read_full(from_parent, &cg, sizeof(cg));

	/* Now memory.max is lifted: safely snapshot mincore and drain CQ DONE. */
	struct bm256 file_after = resident_bm(file);
	struct bm256 anon_after = resident_bm(anon);
	struct bm256 file_evicted = bm_andnot(&file_before, &file_after);
	struct bm256 anon_evicted = bm_andnot(&anon_before, &anon_after);
	struct bm256 hot_evicted_bm = bm_and(&file_evicted, &hot_mask);
	struct bm256 cold_evicted_bm = bm_and(&file_evicted, &cold_mask);

	uint32_t cq_avail = load_u32_acq(&cq->tail) - cq_head;
	struct up_ring_event done_ev;
	memset(&done_ev, 0, sizeof(done_ev));
	int got_done = 0;
	if (triggered && cq_avail >= 1 && cq_avail <= UP_RING_CQ_SIZE) {
		done_ev = cq->event[cq_head & (UP_RING_CQ_SIZE - 1)];
		cq_head++;
		store_u32_rel(&sq->cq_head, cq_head);
		got_done = (done_ev.op == UP_RING_DONE && done_ev.reserved == 0);
	}

	/* Feed confirmation/rejection back into userspace MGLRU. */
	unsigned upm_confirmed = 0, upm_rejected = 0;
	for (unsigned i = 0; i < UP_MGLRU_BATCH; i++) {
		if (got_done && done_ev.done.status == 0 &&
		    (done_ev.done.reclaimed & (1U << i))) {
			if (upm_confirm(v, arm_picks[i].cookie) == UPM_OK)
				upm_confirmed++;
		} else {
			if (upm_reject(v, arm_picks[i].cookie, UPM_REJ_KEEP) == UPM_OK)
				upm_rejected++;
		}
	}
	int upm_ok = (upm_selfcheck(v) == 0);

	/* Full byte-by-byte readback verification of anon, file, and written pressure pages. */
	int data_ok = 1;
	for (size_t i = 0; i < TEST_LEN; i++) {
		if (anon[i] != tag(i) || file[i] != tag(i)) {
			data_ok = 0;
			break;
		}
	}
	int pressure_ok = 1;
	for (unsigned p = 0; p < pages_written; p++) {
		if (pressure[(size_t)p * PAGE] != pressure_tag(p)) {
			pressure_ok = 0;
			break;
		}
	}
	struct bm256 post_file = resident_bm(file);
	struct bm256 post_anon = resident_bm(anon);
	int post_resident = bm_eq(&post_file, &full_bm) && bm_eq(&post_anon, &full_bm);

	unsigned iso_cnt = got_done ? (unsigned)__builtin_popcount(done_ev.done.isolated) : 0;
	unsigned rec_cnt = got_done ? (unsigned)__builtin_popcount(done_ev.done.reclaimed) : 0;
	long scan_extra = (long)cg.pgscan_direct - (long)iso_cnt;
	long steal_extra = (long)cg.pgsteal_direct - (long)rec_cnt;

	unsigned file_evicted_cnt = bm_popcount(&file_evicted);
	unsigned cold_evicted_cnt = bm_popcount(&cold_evicted_bm);
	unsigned hot_evicted_cnt = bm_popcount(&hot_evicted_bm);
	unsigned anon_evicted_cnt = bm_popcount(&anon_evicted);
	int exact_match = bm_eq(&file_evicted, &nominated_bm);

	char ev_hex[65], cold_hex[65], hot_hex[65];
	bm_fmt(&file_evicted, ev_hex);
	bm_fmt(&cold_mask, cold_hex);
	bm_fmt(&hot_mask, hot_hex);

	/* Always print full records BEFORE checking & failing on any mismatch. */
	printf("MGLRU_MAX_DONE pre_write_no_done=%d triggered=%d cq_avail=%u got_done=%d "
	       "pages_written=%u elapsed_ms=%" PRIu64 " seq=%" PRIu64 " status=%d count=%u "
	       "isolated=0x%08x reclaimed=0x%08x pageout=0x%08x recent=0x%08x "
	       "iso_cnt=%u rec_cnt=%u confirmed=%u rejected=%u upm_ok=%d\n",
	       pre_write_no_done, triggered, cq_avail, got_done, pages_written, elapsed_ms,
	       (uint64_t)done_ev.seq, done_ev.done.status, done_ev.done.count,
	       done_ev.done.isolated, done_ev.done.reclaimed, done_ev.done.pageout,
	       done_ev.done.recent, iso_cnt, rec_cnt, upm_confirmed, upm_rejected, upm_ok);
	printf("MGLRU_MAX_MEMCG cur_before=%lu limit=%lu cur_after=%lu setup_max=%lu setup_steal=%lu "
	       "max_events=%lu oom=%lu oom_kill=%lu pgscan_direct=%lu pgsteal_direct=%lu "
	       "scan_extra=%ld steal_extra=%ld\n",
	       cg.cur_before, cg.limit, cg.cur_after, cg.setup_max_delta, cg.setup_steal_delta,
	       cg.max_delta, cg.oom_total, cg.oom_kill_total, cg.pgscan_direct, cg.pgsteal_direct,
	       scan_extra, steal_extra);
	printf("MGLRU_MAX_CHECK mode=%s exact_match=%d evicted_cnt=%u cold_evicted=%u "
	       "hot_evicted=%u anon_evicted=%u cold_mask=%s hot_mask=%s "
	       "nominated=%s file_evicted=%s\n",
	       mode, exact_match, file_evicted_cnt, cold_evicted_cnt, hot_evicted_cnt,
	       anon_evicted_cnt, cold_hex, hot_hex, nom_hex, ev_hex);
	printf("MGLRU_MAX_COMPLETE mode=%s data_ok=%d pressure_ok=%d post_resident=%d "
	       "oom=%lu oom_kill=%lu\n",
	       mode, data_ok, pressure_ok, post_resident, cg.oom_total, cg.oom_kill_total);
	fflush(stdout);

	/* Strict assertions: never relax. */
	int ok = pre_write_no_done && triggered && cq_avail == 1 && got_done &&
		 elapsed_ms < TRIGGER_TIMEOUT_MS && pages_written > 0 &&
		 pages_written <= PRESSURE_PAGES &&
		 done_ev.seq == ARM_ROUND && done_ev.done.status == 0 &&
		 done_ev.done.count == UP_MGLRU_BATCH &&
		 done_ev.done.isolated == 0xffffffffU &&
		 done_ev.done.reclaimed == 0xffffffffU &&
		 done_ev.done.pageout == 0 && done_ev.done.recent == 0 &&
		 upm_confirmed == UP_MGLRU_BATCH && upm_rejected == 0 && upm_ok &&
		 cg.setup_max_delta == 0 && cg.setup_steal_delta == 0 &&
		 cg.max_delta >= 1 && cg.oom_total == 0 && cg.oom_kill_total == 0 &&
		 cg.pgsteal_direct == UP_MGLRU_BATCH && steal_extra == 0 &&
		 cg.pgscan_direct >= cg.pgsteal_direct && scan_extra >= 0 &&
		 exact_match && file_evicted_cnt == UP_MGLRU_BATCH &&
		 cold_evicted_cnt == UP_MGLRU_BATCH && hot_evicted_cnt == 0 &&
		 anon_evicted_cnt == 0 &&
		 data_ok && pressure_ok && post_resident;

	upm_destroy(v);
	munmap(sq, sq_len);
	munmap((void *)cq, cq_len);
	close(ring_fd);
	close(rfd);
	munmap(file, TEST_LEN);
	munmap(anon_guard, anon_guard_len);
	munmap(press_guard, press_guard_len);
	munmap(scratch, PAGE);
	close(disk);
	close(ctl);

	if (!ok) {
		fprintf(stderr, "mglru-max-fixture FAIL: strict verification mismatch\n");
		fflush(stderr);
		return 1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	check(argc == 2 && (!strcmp(argv[1], "mglru-max-cold0") ||
			    !strcmp(argv[1], "mglru-max-cold1")), "usage");
	const char *mode = argv[1];
	int cold1 = !strcmp(mode, "mglru-max-cold1");

	/* Parent stays in root cgroup to read/write cgroup sysfs without charging pagerlab. */
	int c2p[2], p2c[2];
	check(!pipe2(c2p, O_CLOEXEC) && !pipe2(p2c, O_CLOEXEC), "pipes");

	pid_t child = fork();
	check(child >= 0, "fork owner");
	if (!child) {
		close(c2p[0]);
		close(p2c[1]);
		_exit(run_owner_child(mode, cold1, c2p[1], p2c[0]));
	}
	close(c2p[1]);
	close(p2c[0]);

	unsigned char sig = 0;
	read_full(c2p[0], &sig, 1);
	check(sig == 'R', "child ready");

	struct cg_snapshot cg;
	memset(&cg, 0, sizeof(cg));
	cg.cur_before = read_u64_file(CG "memory.current");
	unsigned long max0 = counter(CG "memory.events", "max");
	unsigned long scan0 = counter(CG "memory.stat", "pgscan_direct");
	unsigned long steal0 = counter(CG "memory.stat", "pgsteal_direct");

	cg.limit = (page_round_up(cg.cur_before) + (unsigned long)HEADROOM_PAGES * PAGE);
	char limit_buf[64];
	int ln = snprintf(limit_buf, sizeof(limit_buf), "%lu", cg.limit);
	check(ln > 0 && (size_t)ln < sizeof(limit_buf), "limit fmt");

	control(CG "memory.swap.max", "0");
	control(CG "memory.max", limit_buf);

	/* Verify raising/setting memory.max above memory.current caused zero reclaim. */
	cg.setup_max_delta = counter(CG "memory.events", "max") - max0;
	cg.setup_steal_delta = counter(CG "memory.stat", "pgsteal_direct") - steal0;

	sig = 'G';
	write_full(p2c[1], &sig, 1);

	read_full(c2p[0], &sig, 1);
	check(sig == 'D', "child done");

	cg.cur_after = read_u64_file(CG "memory.current");
	cg.max_delta = counter(CG "memory.events", "max") - max0;
	cg.oom_total = counter(CG "memory.events", "oom");
	cg.oom_kill_total = counter(CG "memory.events", "oom_kill");
	cg.pgscan_direct = counter(CG "memory.stat", "pgscan_direct") - scan0;
	cg.pgsteal_direct = counter(CG "memory.stat", "pgsteal_direct") - steal0;

	control(CG "memory.max", "max");
	control(CG "memory.swap.max", "max");

	write_full(p2c[1], &cg, sizeof(cg));
	close(c2p[0]);
	close(p2c[1]);

	int status = 0;
	check(waitpid(child, &status, 0) == child, "waitpid");
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	return 2;
}
