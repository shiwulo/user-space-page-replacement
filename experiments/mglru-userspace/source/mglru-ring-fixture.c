// SPDX-License-Identifier: GPL-2.0
/* Isolated KVM guest test for UP_PRE_MGLRU_RING shared-memory CQ/SQ UAPI
 * (UP_RING_REFRESH / UP_RING_RESYNC / UP_RING_ENTER / poll / mmap controls).
 * Prints only aggregate counts and bitmasks; never prints raw VA, PA, or PFN.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/upager_batch.h>
#include <poll.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <unistd.h>

#define CG "/sys/fs/cgroup/pagerlab/"

enum {
	PAGE = 4096,
	TEST_PAGES = 64,
	TEST_LEN = TEST_PAGES * PAGE,
	OV_PAGES = 4096,
	OV_LEN = OV_PAGES * PAGE,
};

static const unsigned anon_picks[3] = { 3, 27, 58 };
static const unsigned file_picks[3] = { 5, 31, 61 };
static const unsigned cold_evict[4] = { 0, 1, 2, 4 };

static void check(int ok, const char *why)
{
	if (!ok) {
		perror(why);
		exit(2);
	}
}

static void control(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	ssize_t n = (ssize_t)strlen(value);

	check(fd >= 0 && write(fd, value, (size_t)n) == n, path);
	close(fd);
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
	fprintf(stderr, "missing counter %s\n", key);
	exit(2);
}

static size_t page_round_up(size_t n)
{
	return (n + (size_t)PAGE - 1) & ~((size_t)PAGE - 1);
}

static unsigned char tag(size_t i)
{
	return (unsigned char)(1 + (i / PAGE * 13 + i / 251) % 251);
}

static uint64_t resident_mask64(unsigned char *area)
{
	unsigned char vec[TEST_PAGES];
	uint64_t mask = 0;

	check(!mincore(area, TEST_LEN, vec), "mincore");
	for (unsigned i = 0; i < TEST_PAGES; i++)
		if (vec[i] & 1)
			mask |= UINT64_C(1) << i;
	return mask;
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

static uint32_t load_u32_acq(const __u32 *p)
{
	return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

static uint64_t load_u64_acq(const __u64 *p)
{
	return (uint64_t)__atomic_load_n(p, __ATOMIC_ACQUIRE);
}

static void store_u32_rel(__u32 *p, uint32_t v)
{
	__atomic_store_n(p, v, __ATOMIC_RELEASE);
}

struct refresh_stats {
	uint64_t seq;
	uint32_t pages[2];
	uint32_t full;
	uint32_t adds, mods, dels, changes;
	uint32_t anon_young, file_young;
	uint32_t anon_elig, file_elig;
	uint64_t anon_mod_mask, file_mod_mask;
	uint64_t del_file_mask;
	int pa_aligned, pa_unique, pa_zero_nonelig;
	int all_young_cleared, all_young_set;
};

static void drain_refresh(const struct up_ring_cq *cq, struct up_ring_sq *sq,
			  uint32_t *cq_head, uint16_t inv[2][TEST_PAGES],
			  struct refresh_stats *st)
{
	uint32_t tail = load_u32_acq(&cq->tail);
	uint32_t head = *cq_head;
	uint32_t avail = tail - head;
	uint64_t seen_add[2] = { 0, 0 };
	uint64_t elig_pas[2 * TEST_PAGES];
	unsigned n_elig_pa = 0;

	check(avail >= 2 && avail <= UP_RING_CQ_SIZE, "cq avail");
	memset(st, 0, sizeof(*st));
	st->pa_aligned = 1;
	st->pa_unique = 1;
	st->pa_zero_nonelig = 1;
	st->all_young_cleared = 1;
	st->all_young_set = 1;

	/* First event must be UP_RING_BEGIN. */
	const struct up_ring_event *ev = &cq->event[head & (UP_RING_CQ_SIZE - 1)];
	check(ev->op == UP_RING_BEGIN && ev->reserved == 0, "ring begin");
	st->seq = ev->seq;
	st->pages[0] = ev->begin.pages[0];
	st->pages[1] = ev->begin.pages[1];
	st->full = ev->begin.full;
	if (st->full)
		memset(inv, 0, 2 * TEST_PAGES * sizeof(uint16_t));
	head++;

	int saw_end = 0;
	while (head != tail) {
		ev = &cq->event[head & (UP_RING_CQ_SIZE - 1)];
		head++;
		check(ev->reserved == 0 && ev->seq == st->seq, "event seq/reserved");
		if (ev->op == UP_RING_END) {
			st->changes = ev->end.changes;
			saw_end = 1;
			break;
		}
		unsigned kind = ev->slot >= UP_MGLRU_PAGES ? 1 : 0;
		unsigned idx = ev->slot % UP_MGLRU_PAGES;
		check(idx < TEST_PAGES, "event slot range");

		if (ev->op == UP_RING_ADD || ev->op == UP_RING_MOD) {
			uint16_t s = ev->state;
			uint64_t pa = ev->page.phys_addr;

			check(s != 0 && (s & UP_MGLRU_PRESENT) &&
			      !(s & (UP_MGLRU_SWAPPED | UP_MGLRU_UNSUPPORTED)), "event state");
			if (s & UP_MGLRU_ELIGIBLE) {
				if (pa == 0 || (pa & ((uint64_t)PAGE - 1)) != 0)
					st->pa_aligned = 0;
				for (unsigned k = 0; k < n_elig_pa; k++)
					if (elig_pas[k] == pa)
						st->pa_unique = 0;
				if (n_elig_pa < 2 * TEST_PAGES)
					elig_pas[n_elig_pa++] = pa;
				if (kind == 0)
					st->anon_elig++;
				else
					st->file_elig++;
			} else {
				if (pa != 0)
					st->pa_zero_nonelig = 0;
			}
			if (s & UP_MGLRU_YOUNG) {
				if (kind == 0)
					st->anon_young++;
				else
					st->file_young++;
				st->all_young_cleared = 0;
			} else {
				st->all_young_set = 0;
			}
			inv[kind][idx] = s;
			if (ev->op == UP_RING_ADD) {
				check((seen_add[kind] & (UINT64_C(1) << idx)) == 0, "dup add");
				seen_add[kind] |= UINT64_C(1) << idx;
				st->adds++;
			} else {
				if (kind == 0)
					st->anon_mod_mask |= UINT64_C(1) << idx;
				else
					st->file_mod_mask |= UINT64_C(1) << idx;
				st->mods++;
			}
		} else if (ev->op == UP_RING_DEL) {
			check(ev->state == 0 && ev->page.phys_addr == 0, "del zero");
			inv[kind][idx] = 0;
			if (kind == 1)
				st->del_file_mask |= UINT64_C(1) << idx;
			st->dels++;
		} else {
			check(0, "unexpected cq op");
		}
	}
	check(saw_end && head == tail, "exact refresh batch");
	check(st->changes == st->adds + st->mods + st->dels, "changes count");
	*cq_head = head;
	store_u32_rel(&sq->cq_head, head);
}

static void submit_and_enter(int ring_fd, const struct up_ring_cq *cq, struct up_ring_sq *sq,
			     uint32_t *cq_head, uint32_t *sq_tail,
			     const struct up_mglru_apply *cmd, struct up_ring_event *done_out)
{
	uint32_t sq_head_before = load_u32_acq(&cq->sq_head);
	check((uint32_t)(*sq_tail - sq_head_before) < UP_RING_SQ_SIZE, "sq space");

	sq->cmd[*sq_tail & (UP_RING_SQ_SIZE - 1)] = *cmd;
	(*sq_tail)++;
	store_u32_rel(&sq->tail, *sq_tail);

	check(!ioctl(ring_fd, UP_RING_ENTER, 0), "ring enter");
	check(load_u32_acq(&cq->sq_head) == *sq_tail, "sq_head advanced");

	uint32_t cq_tail = load_u32_acq(&cq->tail);
	check((uint32_t)(cq_tail - *cq_head) == 1, "one done event");
	*done_out = cq->event[*cq_head & (UP_RING_CQ_SIZE - 1)];
	check(done_out->op == UP_RING_DONE && done_out->reserved == 0, "done op");
	(*cq_head)++;
	store_u32_rel(&sq->cq_head, *cq_head);
}

static void run_overflow_resync(int ctl, int disk, unsigned char *scratch,
				size_t cq_len, size_t sq_len)
{
	void *guard = NULL;
	size_t guard_len = 0;
	unsigned char *anon = alloc_guarded_anon(OV_LEN, &guard, &guard_len);
	unsigned char *file = map_file_slice(disk, 0, OV_LEN);

	for (size_t i = 0; i < OV_LEN; i += PAGE) {
		anon[i] = tag(i);
		check(((volatile unsigned char *)file)[i] == tag(i), "ov touch file");
	}
	check(!madvise(scratch, PAGE, MADV_COLD), "ov drain");

	int rfd = create_bound_region(ctl, anon, file, OV_PAGES);
	uint32_t nid = 0;
	check(!ioctl(rfd, UP_PRE_MGLRU_ENABLE, &nid), "ov enable");
	int ring_fd = ioctl(rfd, UP_PRE_MGLRU_RING, 0);
	check(ring_fd >= 0, "ov ring open");

	const struct up_ring_cq *cq = mmap(NULL, cq_len, PROT_READ, MAP_SHARED, ring_fd, 0);
	struct up_ring_sq *sq = mmap(NULL, sq_len, PROT_READ | PROT_WRITE, MAP_SHARED,
				     ring_fd, (off_t)UP_RING_SQ_PGOFF * PAGE);
	check(cq != MAP_FAILED && sq != MAP_FAILED, "ov mmap");

	/* Do not advance sq->cq_head; alternate touches & refreshes until CQ overflows (>32768). */
	unsigned refreshes = 0;
	int hit_enospc = 0;
	for (unsigned round = 0; round < 10; round++) {
		if (round > 0 && (round % 2) == 0) {
			for (size_t i = 0; i < OV_LEN; i += PAGE) {
				(void)((volatile unsigned char *)anon)[i];
				(void)((volatile unsigned char *)file)[i];
			}
		}
		refreshes++;
		if (ioctl(ring_fd, UP_RING_REFRESH, 0) == -1) {
			check(errno == ENOSPC, "ov expected enospc");
			hit_enospc = 1;
			break;
		}
	}
	check(hit_enospc == 1, "ov hit enospc");
	uint32_t flags_before = load_u32_acq(&cq->flags);
	uint64_t overflows = load_u64_acq(&cq->overflows);
	check((flags_before & UP_RING_OVERFLOW) != 0 && overflows >= 1, "ov flag/counter");

	/* Discard unread CQ entries, then call UP_RING_RESYNC to rebuild full inventory. */
	uint32_t cq_head = load_u32_acq(&cq->tail);
	store_u32_rel(&sq->cq_head, cq_head);
	check(!ioctl(ring_fd, UP_RING_RESYNC, 0), "ov resync");

	uint32_t flags_after = load_u32_acq(&cq->flags);
	check((flags_after & UP_RING_OVERFLOW) == 0, "ov flag cleared");

	uint32_t tail = load_u32_acq(&cq->tail);
	uint32_t avail = tail - cq_head;
	check(avail == 2 + 2 * OV_PAGES, "ov resync event count");

	const struct up_ring_event *ev = &cq->event[cq_head & (UP_RING_CQ_SIZE - 1)];
	check(ev->op == UP_RING_BEGIN && ev->begin.full == 1 &&
	      ev->begin.pages[0] == OV_PAGES && ev->begin.pages[1] == OV_PAGES, "ov begin");
	uint64_t resync_seq = ev->seq;
	cq_head++;

	uint32_t resync_adds = 0;
	for (unsigned i = 0; i < 2 * OV_PAGES; i++) {
		ev = &cq->event[cq_head & (UP_RING_CQ_SIZE - 1)];
		cq_head++;
		check(ev->op == UP_RING_ADD && ev->seq == resync_seq &&
		      (ev->state & UP_MGLRU_PRESENT), "ov add");
		resync_adds++;
	}
	ev = &cq->event[cq_head & (UP_RING_CQ_SIZE - 1)];
	cq_head++;
	check(ev->op == UP_RING_END && ev->seq == resync_seq &&
	      ev->end.changes == 2 * OV_PAGES && cq_head == tail, "ov end");
	store_u32_rel(&sq->cq_head, cq_head);

	printf("MGLRU_RING_OVERFLOW pages=%u refreshes=%u enospc=1 flag_set=1 overflows=%" PRIu64
	       " resync_ok=1 flag_cleared=1 resync_full=1 resync_adds=%u resync_changes=%u\n",
	       OV_PAGES, refreshes, overflows, resync_adds, ev->end.changes);
	fflush(stdout);

	munmap(sq, sq_len);
	munmap((void *)cq, cq_len);
	close(ring_fd);
	close(rfd);
	munmap(file, OV_LEN);
	munmap(guard, guard_len);
}

int main(void)
{
	cpu_set_t cpus;
	unsigned char *scratch = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
				      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	check(scratch != MAP_FAILED, "scratch");
	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	check(!sched_setaffinity(0, sizeof(cpus), &cpus), "pin cpu0");
	*(volatile unsigned char *)scratch = 1;

	control(CG "cgroup.procs", "0");

	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	int disk = open("/dev/vdb", O_RDONLY | O_CLOEXEC);
	check(ctl >= 0 && disk >= 0, "open devices");

	void *guard = NULL;
	size_t guard_len = 0;
	unsigned char *anon = alloc_guarded_anon(TEST_LEN, &guard, &guard_len);
	unsigned char *file = map_file_slice(disk, 0, TEST_LEN);
	for (size_t i = 0; i < TEST_LEN; i++) {
		anon[i] = tag(i);
		check(((volatile unsigned char *)file)[i] == tag(i), "initial file touch");
	}
	check(resident_mask64(anon) == UINT64_MAX && resident_mask64(file) == UINT64_MAX,
	      "initial resident");
	check(!madvise(scratch, PAGE, MADV_COLD), "drain");

	int rfd = create_bound_region(ctl, anon, file, TEST_PAGES);

	/* Ring open before ENABLE must fail with -EACCES. */
	check(ioctl(rfd, UP_PRE_MGLRU_RING, 0) == -1 && errno == EACCES, "ring pre-enable");

	uint32_t nid = 0;
	check(!ioctl(rfd, UP_PRE_MGLRU_ENABLE, &nid), "enable");

	/* Non-zero arg to UP_PRE_MGLRU_RING must fail with -EINVAL. */
	check(ioctl(rfd, UP_PRE_MGLRU_RING, 1UL) == -1 && errno == EINVAL, "ring bad arg");

	/* Non-owner calling UP_PRE_MGLRU_RING must fail with -EXDEV (child exits before refresh). */
	pid_t child = fork();
	check(child >= 0, "fork non-owner");
	if (!child) {
		int rc = ioctl(rfd, UP_PRE_MGLRU_RING, 0);
		_exit((rc == -1 && errno == EXDEV) ? 0 : 1);
	}
	int status = 0;
	check(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
	      WEXITSTATUS(status) == 0, "non-owner exdev");

	/* Owner opens single ring_fd; second open must fail with -EBUSY. */
	int ring_fd = ioctl(rfd, UP_PRE_MGLRU_RING, 0);
	check(ring_fd >= 0, "ring open");
	check(ioctl(rfd, UP_PRE_MGLRU_RING, 0) == -1 && errno == EBUSY, "dup ring open");

	/* Legacy EPOCH while ring is open must fail with -EBUSY. */
	struct up_mglru_epoch *dummy_ep = calloc(1, sizeof(*dummy_ep));
	check(dummy_ep != NULL, "dummy ep");
	struct up_mglru_query dq = { .data = (uintptr_t)dummy_ep, .bytes = sizeof(*dummy_ep) };
	check(ioctl(rfd, UP_PRE_MGLRU_EPOCH, &dq) == -1 && errno == EBUSY, "epoch while ring open");
	free(dummy_ep);

	printf("MGLRU_RING_OPEN pre_enable_eacces=1 bad_arg_einval=1 non_owner_exdev=1 "
	       "dup_ring_ebusy=1 epoch_busy=1\n");
	fflush(stdout);

	/* mmap and mprotect negative controls on ring_fd. */
	size_t cq_len = page_round_up(sizeof(struct up_ring_cq));
	size_t sq_len = page_round_up(sizeof(struct up_ring_sq));
	off_t sq_off = (off_t)UP_RING_SQ_PGOFF * PAGE;

	check(mmap(NULL, cq_len, PROT_READ | PROT_WRITE, MAP_SHARED, ring_fd, 0) == MAP_FAILED,
	      "writable cq");
	check(mmap(NULL, cq_len, PROT_READ, MAP_PRIVATE, ring_fd, 0) == MAP_FAILED,
	      "private cq");
	check(mmap(NULL, sq_len, PROT_READ | PROT_WRITE, MAP_PRIVATE, ring_fd, sq_off) == MAP_FAILED,
	      "private sq");
	check(mmap(NULL, PAGE, PROT_READ, MAP_SHARED, ring_fd, PAGE) == MAP_FAILED,
	      "bad off cq");
	check(mmap(NULL, sq_len, PROT_READ | PROT_WRITE, MAP_SHARED, ring_fd, sq_off + PAGE) ==
	      MAP_FAILED, "bad off sq");
	check(mmap(NULL, PAGE, PROT_READ, MAP_SHARED, ring_fd, 0) == MAP_FAILED,
	      "bad len cq");
	check(mmap(NULL, sq_len + PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, ring_fd, sq_off) ==
	      MAP_FAILED, "bad len sq");

	const struct up_ring_cq *cq = mmap(NULL, cq_len, PROT_READ, MAP_SHARED, ring_fd, 0);
	struct up_ring_sq *sq = mmap(NULL, sq_len, PROT_READ | PROT_WRITE, MAP_SHARED,
				     ring_fd, sq_off);
	check(cq != MAP_FAILED && sq != MAP_FAILED, "valid ring mmap");
	check(mprotect((void *)cq, cq_len, PROT_READ | PROT_WRITE) == -1 && errno == EACCES,
	      "mprotect cq");
	check(cq->version == UP_RING_VERSION && cq->nid == 0 && cq->flags == 0 &&
	      cq->reserved == 0 && cq->tail == 0 && cq->sq_head == 0 && cq->overflows == 0,
	      "cq header");

	printf("MGLRU_RING_MMAP writable_cq=1 mprotect_cq=1 private_cq=1 private_sq=1 "
	       "bad_off_cq=1 bad_off_sq=1 bad_len_cq=1 bad_len_sq=1 hdr_ok=1\n");
	fflush(stdout);

	/* Ring emits no events until owner calls REFRESH; empty ENTER returns -EAGAIN. */
	check(!select_readable(ring_fd, 20), "initial select timeout");
	check(ioctl(ring_fd, UP_RING_ENTER, 0) == -1 && errno == EAGAIN, "empty enter");
	printf("MGLRU_RING_INIT idle_timeout=1 empty_enter_eagain=1\n");
	fflush(stdout);

	uint32_t cq_head = 0, sq_tail = 0;
	uint16_t inv[2][TEST_PAGES] = { { 0 } };
	struct refresh_stats r1, r2, r3, r4, r5;

	/* Refresh 1: FULL, 128 ADD, END, young>0, eligible>0, PA aligned & unique. */
	check(!ioctl(ring_fd, UP_RING_REFRESH, 0), "refresh 1");
	check(select_readable(ring_fd, 50), "select after r1");
	drain_refresh(cq, sq, &cq_head, inv, &r1);
	check(r1.seq == 1 && r1.full == 1 && r1.pages[0] == TEST_PAGES &&
	      r1.pages[1] == TEST_PAGES && r1.adds == 2 * TEST_PAGES &&
	      r1.mods == 0 && r1.dels == 0 && r1.changes == 2 * TEST_PAGES &&
	      r1.anon_young > 0 && r1.file_young > 0 &&
	      r1.anon_elig > 0 && r1.file_elig > 0 &&
	      r1.pa_aligned && r1.pa_unique && r1.pa_zero_nonelig, "r1 checks");
	check(!select_readable(ring_fd, 20), "select timeout after r1 drain");

	printf("MGLRU_RING_R1 seq=%" PRIu64 " full=%u anon_pages=%u file_pages=%u adds=%u mods=%u "
	       "dels=%u changes=%u anon_young=%u file_young=%u anon_elig=%u file_elig=%u "
	       "pa_aligned=%d pa_unique=%d pa_zero_nonelig=%d drained_timeout=1\n",
	       r1.seq, r1.full, r1.pages[0], r1.pages[1], r1.adds, r1.mods, r1.dels, r1.changes,
	       r1.anon_young, r1.file_young, r1.anon_elig, r1.file_elig,
	       r1.pa_aligned, r1.pa_unique, r1.pa_zero_nonelig);
	fflush(stdout);

	/* Refresh 2: quiet after R1 cleared young -> MODs clearing young, zero young left. */
	check(!ioctl(ring_fd, UP_RING_REFRESH, 0), "refresh 2");
	check(select_readable(ring_fd, 50), "select after r2");
	drain_refresh(cq, sq, &cq_head, inv, &r2);
	check(r2.seq == 2 && r2.full == 0 && r2.adds == 0 && r2.dels == 0 &&
	      r2.mods == r1.anon_young + r1.file_young && r2.all_young_cleared &&
	      r2.pa_aligned && r2.pa_zero_nonelig, "r2 checks");
	for (unsigned k = 0; k < 2; k++)
		for (unsigned i = 0; i < TEST_PAGES; i++)
			check(!(inv[k][i] & UP_MGLRU_YOUNG), "inv young cleared");

	printf("MGLRU_RING_R2 seq=%" PRIu64 " full=%u adds=%u mods=%u dels=%u changes=%u "
	       "all_young_cleared=%d pa_aligned=%d\n",
	       r2.seq, r2.full, r2.adds, r2.mods, r2.dels, r2.changes,
	       r2.all_young_cleared, r2.pa_aligned);
	fflush(stdout);

	/* Refresh 3: quiet with no touches -> 0 changes. */
	check(!ioctl(ring_fd, UP_RING_REFRESH, 0), "refresh 3");
	check(select_readable(ring_fd, 50), "select after r3");
	drain_refresh(cq, sq, &cq_head, inv, &r3);
	check(r3.seq == 3 && r3.full == 0 && r3.adds == 0 && r3.mods == 0 &&
	      r3.dels == 0 && r3.changes == 0, "r3 zero changes");

	printf("MGLRU_RING_R3 seq=%" PRIu64 " full=%u adds=%u mods=%u dels=%u changes=%u\n",
	       r3.seq, r3.full, r3.adds, r3.mods, r3.dels, r3.changes);
	fflush(stdout);

	/* Touch exactly 3 distinct anon pages and 3 distinct file pages. */
	__asm__ volatile("" ::: "memory");
	for (unsigned i = 0; i < 3; i++) {
		size_t aoff = (size_t)anon_picks[i] * PAGE;
		size_t foff = (size_t)file_picks[i] * PAGE;
		check(((volatile unsigned char *)anon)[aoff] == tag(aoff), "touch anon 3");
		check(((volatile unsigned char *)file)[foff] == tag(foff), "touch file 3");
	}
	__asm__ volatile("" ::: "memory");

	/* Refresh 4: exact 3+3 MOD events matching touched pages. */
	uint64_t want_anon = (UINT64_C(1) << 3) | (UINT64_C(1) << 27) | (UINT64_C(1) << 58);
	uint64_t want_file = (UINT64_C(1) << 5) | (UINT64_C(1) << 31) | (UINT64_C(1) << 61);
	check(!ioctl(ring_fd, UP_RING_REFRESH, 0), "refresh 4");
	check(select_readable(ring_fd, 50), "select after r4");
	drain_refresh(cq, sq, &cq_head, inv, &r4);
	check(r4.seq == 4 && r4.full == 0 && r4.adds == 0 && r4.mods == 6 &&
	      r4.dels == 0 && r4.changes == 6 && r4.anon_mod_mask == want_anon &&
	      r4.file_mod_mask == want_file && r4.all_young_set, "r4 exact mods");

	printf("MGLRU_RING_R4 seq=%" PRIu64 " full=%u adds=%u mods=%u dels=%u changes=%u "
	       "anon_mod=%016" PRIx64 " file_mod=%016" PRIx64 " all_young_set=%d\n",
	       r4.seq, r4.full, r4.adds, r4.mods, r4.dels, r4.changes,
	       r4.anon_mod_mask, r4.file_mod_mask, r4.all_young_set);
	fflush(stdout);

	/* SQ commands: stale -> -ESTALE, dup -> -EINVAL, cold clean file -> 0 + mincore, replay -> -ESTALE. */
	struct up_mglru_apply cmd;
	struct up_ring_event done;

	memset(&cmd, 0, sizeof(cmd));
	cmd.seq = 1;
	cmd.count = 1;
	cmd.slot[0] = UP_MGLRU_PAGES;
	submit_and_enter(ring_fd, cq, sq, &cq_head, &sq_tail, &cmd, &done);
	check(done.seq == 1 && done.done.status == -ESTALE && done.done.reclaimed == 0, "sq stale");

	memset(&cmd, 0, sizeof(cmd));
	cmd.seq = 4;
	cmd.count = 2;
	cmd.slot[0] = UP_MGLRU_PAGES;
	cmd.slot[1] = UP_MGLRU_PAGES;
	submit_and_enter(ring_fd, cq, sq, &cq_head, &sq_tail, &cmd, &done);
	check(done.seq == 4 && done.done.status == -EINVAL && done.done.reclaimed == 0, "sq dup");

	uint64_t file_before = resident_mask64(file);
	uint64_t anon_before = resident_mask64(anon);
	check(file_before == UINT64_MAX && anon_before == UINT64_MAX, "before sq evict");

	memset(&cmd, 0, sizeof(cmd));
	cmd.seq = 4;
	cmd.count = 4;
	uint64_t expected_evict_mask = 0;
	for (unsigned i = 0; i < 4; i++) {
		cmd.slot[i] = (uint16_t)(UP_MGLRU_PAGES + cold_evict[i]);
		expected_evict_mask |= UINT64_C(1) << cold_evict[i];
	}
	submit_and_enter(ring_fd, cq, sq, &cq_head, &sq_tail, &cmd, &done);
	uint64_t file_after = resident_mask64(file);
	uint64_t anon_after = resident_mask64(anon);
	uint64_t file_evicted = file_before & ~file_after;
	uint64_t anon_evicted = anon_before & ~anon_after;
	check(done.seq == 4 && done.done.status == 0 && done.done.count == 4 &&
	      done.done.isolated == 0xf && done.done.reclaimed == 0xf &&
	      done.done.pageout == 0 && done.done.recent == 0 &&
	      file_evicted == expected_evict_mask && anon_evicted == 0, "sq evict ok");

	/* Replay already-consumed seq=4 -> DONE.status == -ESTALE. */
	memset(&cmd, 0, sizeof(cmd));
	cmd.seq = 4;
	cmd.count = 1;
	cmd.slot[0] = UP_MGLRU_PAGES + 6;
	submit_and_enter(ring_fd, cq, sq, &cq_head, &sq_tail, &cmd, &done);
	check(done.seq == 4 && done.done.status == -ESTALE, "sq replay stale");

	/* Refresh 5 observes exact 4 DELs for the evicted cold file pages. */
	check(!ioctl(ring_fd, UP_RING_REFRESH, 0), "refresh 5");
	drain_refresh(cq, sq, &cq_head, inv, &r5);
	check(r5.seq == 5 && r5.full == 0 && r5.dels == 4 &&
	      r5.del_file_mask == expected_evict_mask, "r5 dels");

	/* Recent re-touch on file[6] before SQ enter -> DONE.status=0, recent=1, isolated=0, kept. */
	__asm__ volatile("" ::: "memory");
	check(((volatile unsigned char *)file)[6 * PAGE] == tag(6 * PAGE), "touch recent 6");
	__asm__ volatile("" ::: "memory");
	memset(&cmd, 0, sizeof(cmd));
	cmd.seq = 5;
	cmd.count = 1;
	cmd.slot[0] = UP_MGLRU_PAGES + 6;
	submit_and_enter(ring_fd, cq, sq, &cq_head, &sq_tail, &cmd, &done);
	check(done.seq == 5 && done.done.status == 0 && done.done.count == 1 &&
	      done.done.recent == 1 && done.done.isolated == 0 && done.done.reclaimed == 0 &&
	      done.done.pageout == 0 && (resident_mask64(file) & (UINT64_C(1) << 6)),
	      "sq recent");

	/* Bad SQ/CQ indices must fail with -EINVAL. */
	store_u32_rel(&sq->tail, sq_tail + UP_RING_SQ_SIZE + 1);
	check(ioctl(ring_fd, UP_RING_ENTER, 0) == -1 && errno == EINVAL, "bad sq tail");
	store_u32_rel(&sq->tail, sq_tail);

	store_u32_rel(&sq->cq_head, cq_head + 1);
	check(ioctl(ring_fd, UP_RING_REFRESH, 0) == -1 && errno == EINVAL, "bad cq head");
	store_u32_rel(&sq->cq_head, cq_head);

	check(ioctl(ring_fd, UP_RING_ENTER, 0) == -1 && errno == EAGAIN, "empty enter again");

	printf("MGLRU_RING_SQ stale_estale=1 dup_einval=1 evict_status=0 evict_count=4 "
	       "isolated=0x%08x reclaimed=0x%08x pageout=0x%08x recent=0x%08x "
	       "file_evicted=%016" PRIx64 " anon_evicted=%016" PRIx64
	       " replay_estale=1 del_seq=%" PRIu64 " del_count=%u del_mask=%016" PRIx64
	       " recent_status=%d recent_mask=0x%08x recent_kept=1 "
	       "bad_sq_tail_einval=1 bad_cq_head_einval=1 empty_again_eagain=1\n",
	       0xfU, 0xfU, 0U, 0U, file_evicted, anon_evicted,
	       r5.seq, r5.dels, r5.del_file_mask,
	       done.done.status, done.done.recent);
	fflush(stdout);

	/* Full readback verification of primary 64+64 working set. */
	for (size_t i = 0; i < TEST_LEN; i++)
		check(anon[i] == tag(i) && file[i] == tag(i), "primary readback");
	check(resident_mask64(anon) == UINT64_MAX && resident_mask64(file) == UINT64_MAX,
	      "post readback resident");

	/* Revoke authorization -> poll reports POLLHUP | POLLERR, ioctls return -ESTALE. */
	check(!ioctl(rfd, UP_PRE_MGLRU_REVOKE), "revoke");
	struct pollfd pfd = { .fd = ring_fd, .events = POLLIN };
	check(poll(&pfd, 1, 50) == 1 &&
	      (pfd.revents & (POLLHUP | POLLERR)) == (POLLHUP | POLLERR), "poll hup err");
	check(ioctl(ring_fd, UP_RING_REFRESH, 0) == -1 && errno == ESTALE, "refresh revoked");
	sq->cmd[sq_tail & (UP_RING_SQ_SIZE - 1)] = cmd;
	store_u32_rel(&sq->tail, sq_tail + 1);
	check(ioctl(ring_fd, UP_RING_ENTER, 0) == -1 && errno == ESTALE, "enter revoked");

	printf("MGLRU_RING_REVOKE poll_hup=1 poll_err=1 refresh_estale=1 enter_estale=1\n");
	fflush(stdout);

	munmap(sq, sq_len);
	munmap((void *)cq, cq_len);
	close(ring_fd);
	close(rfd);
	munmap(file, TEST_LEN);
	munmap(guard, guard_len);

	/* Dedicated CQ overflow and UP_RING_RESYNC verification on a 4096+4096 region. */
	run_overflow_resync(ctl, disk, scratch, cq_len, sq_len);

	unsigned long oom = counter(CG "memory.events", "oom_kill");
	printf("MGLRU_RING_COMPLETE data_ok=1 oom=%lu\n", oom);
	fflush(stdout);
	check(oom == 0, "oom");

	munmap(scratch, PAGE);
	close(disk);
	close(ctl);
	return 0;
}
