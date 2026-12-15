// SPDX-License-Identifier: GPL-2.0
/* Isolated KVM guest test for UP_PRE_MGLRU_ENABLE_ANON and shared-ring
 * anonymous UP_RING_ARM_SWAP / MADV_DONTNEED CLEAR (POLLPRI) / UP_RING_CANCEL /
 * re-sample & re-arm / UP_PRE_MGLRU_REVOKE without memory.max pressure.
 * Never prints raw VA, PA, swap entry, or PFN.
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

#ifndef UP_PRE_MGLRU_ENABLE_ANON
#define UP_PRE_MGLRU_ENABLE_ANON _IOW(0xb7, 123, __u32)
#endif

#define ROOT_CG_PROCS "/sys/fs/cgroup/cgroup.procs"
#define CG "/sys/fs/cgroup/pagerlab/"

enum {
	PAGE = 4096,
	TEST_PAGES = 64,
	TEST_LEN = TEST_PAGES * PAGE,
	OUT_PAGES = 8,
	OUT_LEN = OUT_PAGES * PAGE,
	ROOT_TEST_PAGES = 4,
	ROOT_TEST_LEN = ROOT_TEST_PAGES * PAGE,
	NOM_PICK_LIMIT = 56,
	NOM_COUNT = 4,
	CLEAR_START = 60,
	CLEAR_COUNT = 2,
	KNOWN_STATE_MASK = UP_MGLRU_PRESENT | UP_MGLRU_YOUNG | UP_MGLRU_SWAPPED |
			   UP_MGLRU_ACTIVE | UP_MGLRU_WORKINGSET | UP_MGLRU_ELIGIBLE |
			   UP_MGLRU_DIRTY | UP_MGLRU_WRITEBACK | UP_MGLRU_REFS_MASK |
			   UP_MGLRU_UNSUPPORTED,
};

static const unsigned anon_picks[3] = { 3, 27, 58 };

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
	fclose(f);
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

	check(!mincore(area, TEST_LEN, vec), "mincore64");
	for (unsigned i = 0; i < TEST_PAGES; i++)
		if (vec[i] & 1)
			mask |= UINT64_C(1) << i;
	return mask;
}

static unsigned resident_count(unsigned char *area, unsigned pages)
{
	unsigned char vec[TEST_PAGES];
	unsigned count = 0;

	check(pages <= TEST_PAGES && !mincore(area, (size_t)pages * PAGE, vec), "mincore count");
	for (unsigned i = 0; i < pages; i++)
		count += (unsigned)(vec[i] & 1U);
	return count;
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

static uint32_t load_u32_acq(const __u32 *p)
{
	return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

static void store_u32_rel(__u32 *p, uint32_t v)
{
	__atomic_store_n(p, v, __ATOMIC_RELEASE);
}

static int select_readable(int fd, int timeout_ms)
{
	fd_set rfds;
	struct timeval tv = {
		.tv_sec = timeout_ms / 1000,
		.tv_usec = (timeout_ms % 1000) * 1000,
	};

	check(fd >= 0 && fd < FD_SETSIZE, "select fd");
	FD_ZERO(&rfds);
	FD_SET(fd, &rfds);
	int rc = select(fd + 1, &rfds, NULL, NULL, &tv);

	check(rc >= 0, "select readable");
	return rc > 0 && FD_ISSET(fd, &rfds);
}

static int select_read_except(int fd, int timeout_ms, int *read_out, int *except_out)
{
	fd_set rfds, efds;
	struct timeval tv = {
		.tv_sec = timeout_ms / 1000,
		.tv_usec = (timeout_ms % 1000) * 1000,
	};

	check(fd >= 0 && fd < FD_SETSIZE, "select re/ex fd");
	FD_ZERO(&rfds);
	FD_ZERO(&efds);
	FD_SET(fd, &rfds);
	FD_SET(fd, &efds);
	int rc = select(fd + 1, &rfds, NULL, &efds, &tv);

	check(rc >= 0, "select read/except");
	*read_out = (rc > 0 && FD_ISSET(fd, &rfds)) ? 1 : 0;
	*except_out = (rc > 0 && FD_ISSET(fd, &efds)) ? 1 : 0;
	return rc;
}

/* Verify in an isolated child migrated to root cgroup that ENABLE_ANON is rejected. */
static void verify_root_cgroup_rejected(int ctl)
{
	pid_t child = fork();

	check(child >= 0, "fork root cg");
	if (!child) {
		int fd = open(ROOT_CG_PROCS, O_WRONLY | O_CLOEXEC);

		if (fd < 0 || write(fd, "0", 1) != 1)
			_exit(10);
		close(fd);

		void *g = NULL;
		size_t glen = 0;
		unsigned char *p = alloc_guarded_anon(ROOT_TEST_LEN, &g, &glen);

		for (size_t i = 0; i < ROOT_TEST_LEN; i += PAGE)
			p[i] = tag(i);

		int rfd = ioctl(ctl, UP_PRE_REGION_CREATE);
		struct up_anon_region reg = {
			.start = (uintptr_t)p,
			.pages = ROOT_TEST_PAGES,
			.reserved = 0,
		};
		uint32_t nid = 0;

		if (rfd < 0 || ioctl(rfd, UP_PRE_REGION_SET, &reg) != 0)
			_exit(11);
		errno = 0;
		int rc = ioctl(rfd, UP_PRE_MGLRU_ENABLE_ANON, &nid);
		int err = errno;

		close(rfd);
		munmap(g, glen);
		_exit((rc == -1 && err != 0) ? 0 : 1);
	}

	int status = 0;

	check(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
	      WEXITSTATUS(status) == 0, "root cgroup enable_anon rejected");
}

/* Verify legacy EPOCH + APPLY anon-only scope on an isolated ENABLE_ANON fd. */
static void verify_legacy_epoch_anon(int ctl, unsigned char *file, unsigned char *scratch)
{
	void *guard = NULL;
	size_t guard_len = 0;
	unsigned char *ep_anon = alloc_guarded_anon(TEST_LEN, &guard, &guard_len);

	for (size_t i = 0; i < TEST_LEN; i++)
		ep_anon[i] = tag(i);
	check(resident_mask64(ep_anon) == UINT64_MAX, "ep_anon resident");
	check(!madvise(scratch, PAGE, MADV_COLD), "ep_anon drain");

	int rfd = ioctl(ctl, UP_PRE_REGION_CREATE);
	struct up_anon_region reg = {
		.start = (uintptr_t)ep_anon,
		.pages = TEST_PAGES,
		.reserved = 0,
	};
	uint32_t nid = 0;

	check(rfd >= 0, "ep region create");
	check(!ioctl(rfd, UP_PRE_REGION_SET, &reg), "ep region set");
	check(!ioctl(rfd, UP_PRE_MGLRU_ENABLE_ANON, &nid), "ep enable anon");

	struct up_mglru_epoch *ep = calloc(1, sizeof(*ep));

	check(ep != NULL, "calloc ep");
	memset(ep, 0xa5, sizeof(*ep));
	struct up_mglru_query q = {
		.data = (uintptr_t)ep,
		.bytes = sizeof(*ep),
		.reserved = 0,
	};
	check(!ioctl(rfd, UP_PRE_MGLRU_EPOCH, &q), "ep ioctl epoch");
	check(ep->seq == 1 && ep->nid == 0 && ep->reserved == 0 &&
	      ep->pages[0] == TEST_PAGES && ep->pages[1] == 0, "ep header pages=[64,0]");

	unsigned anon_present = 0;
	int tail_zero = 1;
	int file_row_zero = 1;

	for (unsigned i = 0; i < TEST_PAGES; i++) {
		uint16_t st = ep->state[0][i];

		check((st & ~KNOWN_STATE_MASK) == 0, "ep known state");
		if (st & UP_MGLRU_PRESENT)
			anon_present++;
	}
	for (unsigned i = TEST_PAGES; i < UP_MGLRU_PAGES; i++)
		if (ep->state[0][i] != 0)
			tail_zero = 0;
	for (unsigned i = 0; i < UP_MGLRU_PAGES; i++)
		if (ep->state[1][i] != 0)
			file_row_zero = 0;
	check(anon_present == TEST_PAGES && tail_zero && file_row_zero, "ep state rows");

	/* Nominating a file slot (>= UP_MGLRU_PAGES) on ENABLE_ANON must fail with -EINVAL. */
	struct up_mglru_apply bad_apply;

	memset(&bad_apply, 0, sizeof(bad_apply));
	bad_apply.seq = 1;
	bad_apply.count = 1;
	bad_apply.slot[0] = UP_MGLRU_PAGES;
	check(ioctl(rfd, UP_PRE_MGLRU_APPLY, &bad_apply) == -1 && errno == EINVAL,
	      "ep apply file slot einval");

	/* FILE_SET cannot extend an ENABLE_ANON fd even after revocation. */
	check(!ioctl(rfd, UP_PRE_MGLRU_REVOKE), "ep revoke");
	struct up_anon_region file_reg = {
		.start = (uintptr_t)file,
		.pages = TEST_PAGES,
		.reserved = 0,
	};
	check(ioctl(rfd, UP_PRE_REGION_FILE_SET, &file_reg) == -1 &&
	      (errno == EBUSY || errno == ESTALE), "ep post-revoke file_set rejected");

	printf("MGLRU_ANON_EPOCH seq=1 anon_pages=%u file_pages=0 anon_present=%u "
	       "file_row_zero=%d tail_zero=%d apply_file_einval=1 post_revoke_file_rej=1\n",
	       (unsigned)TEST_PAGES, anon_present, file_row_zero, tail_zero);
	fflush(stdout);

	free(ep);
	close(rfd);
	munmap(guard, guard_len);
}

struct refresh_stats {
	uint64_t seq;
	uint32_t pages[2];
	uint32_t full;
	uint32_t adds, mods, dels, changes;
	uint32_t anon_young, anon_elig;
	uint32_t file_events;
	uint64_t anon_mod_mask, anon_del_mask;
	int all_young_cleared, all_young_set;
};

static void drain_refresh(const struct up_ring_cq *cq, struct up_ring_sq *sq,
			  uint32_t *cq_head, uint16_t inv[TEST_PAGES],
			  struct refresh_stats *st)
{
	uint32_t tail = load_u32_acq(&cq->tail);
	uint32_t head = *cq_head;
	uint32_t avail = tail - head;
	uint64_t seen_add = 0;

	check(avail >= 2 && avail <= UP_RING_CQ_SIZE, "cq avail");
	memset(st, 0, sizeof(*st));
	st->all_young_cleared = 1;
	st->all_young_set = 1;

	const struct up_ring_event *ev = &cq->event[head & (UP_RING_CQ_SIZE - 1)];

	check(ev->op == UP_RING_BEGIN && ev->reserved == 0, "ring begin");
	st->seq = (uint64_t)ev->seq;
	st->pages[0] = ev->begin.pages[0];
	st->pages[1] = ev->begin.pages[1];
	st->full = ev->begin.full;
	if (st->full)
		memset(inv, 0, TEST_PAGES * sizeof(uint16_t));
	head++;

	int saw_end = 0;

	while (head != tail) {
		ev = &cq->event[head & (UP_RING_CQ_SIZE - 1)];
		head++;
		check(ev->reserved == 0 && (uint64_t)ev->seq == st->seq, "event seq/reserved");
		if (ev->op == UP_RING_END) {
			st->changes = ev->end.changes;
			saw_end = 1;
			break;
		}
		if (ev->slot >= UP_MGLRU_PAGES) {
			st->file_events++;
			check(0, "unexpected file slot event on anon-only ring");
		}
		unsigned idx = ev->slot;

		check(idx < TEST_PAGES, "anon slot range");
		if (ev->op == UP_RING_ADD || ev->op == UP_RING_MOD) {
			uint16_t s = ev->state;
			uint64_t pa = (uint64_t)ev->page.phys_addr;

			check(s != 0 && (s & UP_MGLRU_PRESENT) &&
			      !(s & (UP_MGLRU_SWAPPED | UP_MGLRU_UNSUPPORTED)), "event state");
			check((pa & ((uint64_t)PAGE - 1)) == 0, "pa page aligned");
			if (s & UP_MGLRU_ELIGIBLE)
				st->anon_elig++;
			else
				check(pa == 0, "non-eligible pa zero");

			if (s & UP_MGLRU_YOUNG) {
				st->anon_young++;
				st->all_young_cleared = 0;
			} else {
				st->all_young_set = 0;
			}
			inv[idx] = s;
			if (ev->op == UP_RING_ADD) {
				check((seen_add & (UINT64_C(1) << idx)) == 0, "dup add");
				seen_add |= UINT64_C(1) << idx;
				st->adds++;
			} else {
				st->anon_mod_mask |= UINT64_C(1) << idx;
				st->mods++;
			}
		} else if (ev->op == UP_RING_DEL) {
			check(ev->state == 0 && ev->page.phys_addr == 0, "del zero");
			inv[idx] = 0;
			st->anon_del_mask |= UINT64_C(1) << idx;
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

static int try_failed_arm_ioctl(int ring_fd, unsigned long req,
				const struct up_ring_cq *cq, struct up_ring_sq *sq,
				uint32_t cq_head, uint32_t sq_tail,
				const struct up_mglru_apply *cmd, int require_einval)
{
	sq->cmd[sq_tail & (UP_RING_SQ_SIZE - 1)] = *cmd;
	store_u32_rel(&sq->tail, sq_tail + 1);
	errno = 0;
	int rc = ioctl(ring_fd, req, 0);
	int err = errno;

	/* Failed ARM must not consume SQ or emit CQ events. */
	check(load_u32_acq(&cq->sq_head) == sq_tail, "failed arm sq intact");
	check(load_u32_acq(&cq->tail) == cq_head, "failed arm cq empty");
	store_u32_rel(&sq->tail, sq_tail);
	if (rc != -1)
		return 0;
	if (require_einval)
		return err == EINVAL;
	return err == EINVAL || err == EACCES || err == EOPNOTSUPP;
}

int main(int argc, char **argv)
{
	check(argc == 1 || (argc == 2 && !strcmp(argv[1], "mglru-anon")), "args");

	cpu_set_t cpus;
	unsigned char *scratch = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
				      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	check(scratch != MAP_FAILED, "scratch");
	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	check(!sched_setaffinity(0, sizeof(cpus), &cpus), "pin cpu0");
	*(volatile unsigned char *)scratch = 1;

	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	int disk = open("/dev/vdb", O_RDONLY | O_CLOEXEC);

	check(ctl >= 0 && disk >= 0, "open devices");

	/* 1. Root cgroup rejection before entering /sys/fs/cgroup/pagerlab. */
	verify_root_cgroup_rejected(ctl);

	/* Migrate into non-root target cgroup pagerlab; memory.max remains untouched ("max"). */
	control(CG "cgroup.procs", "0");

	void *anon_guard = NULL, *out_guard = NULL;
	size_t anon_guard_len = 0, out_guard_len = 0;
	unsigned char *anon = alloc_guarded_anon(TEST_LEN, &anon_guard, &anon_guard_len);
	unsigned char *outside = alloc_guarded_anon(OUT_LEN, &out_guard, &out_guard_len);
	unsigned char *file = map_file_slice(disk, 0, TEST_LEN);

	for (size_t i = 0; i < TEST_LEN; i++)
		anon[i] = tag(i);
	for (size_t i = 0; i < OUT_LEN; i++)
		outside[i] = tag(TEST_LEN + i);

	unsigned char sink = 0;

	for (size_t i = 0; i < TEST_LEN; i += PAGE)
		sink ^= ((volatile const unsigned char *)file)[i];
	(void)sink;

	check(resident_mask64(anon) == UINT64_MAX, "initial anon resident");
	check(resident_count(outside, OUT_PAGES) == OUT_PAGES, "initial outside resident");
	check(resident_mask64(file) == UINT64_MAX, "initial file resident");
	check(!madvise(scratch, PAGE, MADV_COLD), "drain lru");

	struct up_anon_region anon_reg = {
		.start = (uintptr_t)anon,
		.pages = TEST_PAGES,
		.reserved = 0,
	};
	struct up_anon_region file_reg = {
		.start = (uintptr_t)file,
		.pages = TEST_PAGES,
		.reserved = 0,
	};
	uint32_t nid = 0;
	uint32_t bad_nid = 1;

	/* Unbound region fd must reject ENABLE_ANON. */
	int rfd_unb = ioctl(ctl, UP_PRE_REGION_CREATE);

	check(rfd_unb >= 0, "create unbound");
	check(ioctl(rfd_unb, UP_PRE_MGLRU_ENABLE_ANON, &nid) == -1 &&
	      (errno == EINVAL || errno == ESTALE || errno == EXDEV), "unbound enable_anon");
	close(rfd_unb);

	/* Wrong VMA modes (shared file and shared anon) must fail REGION_SET. */
	int rfd_vma = ioctl(ctl, UP_PRE_REGION_CREATE);
	unsigned char *shmem = mmap(NULL, ROOT_TEST_LEN, PROT_READ | PROT_WRITE,
				    MAP_SHARED | MAP_ANONYMOUS, -1, 0);

	check(rfd_vma >= 0 && shmem != MAP_FAILED, "create vma neg");
	shmem[0] = 1;
	struct up_anon_region shmem_reg = {
		.start = (uintptr_t)shmem,
		.pages = ROOT_TEST_PAGES,
		.reserved = 0,
	};
	check(ioctl(rfd_vma, UP_PRE_REGION_SET, &file_reg) == -1 &&
	      (errno == EINVAL || errno == EACCES), "region_set file vma");
	check(ioctl(rfd_vma, UP_PRE_REGION_SET, &shmem_reg) == -1 &&
	      (errno == EINVAL || errno == EACCES), "region_set shmem vma");
	munmap(shmem, ROOT_TEST_LEN);
	close(rfd_vma);

	/* Dual-range fd (REGION_SET + REGION_FILE_SET) must reject ENABLE_ANON. */
	int rfd_dual = ioctl(ctl, UP_PRE_REGION_CREATE);

	check(rfd_dual >= 0, "create dual");
	check(!ioctl(rfd_dual, UP_PRE_REGION_SET, &anon_reg), "dual set anon");
	check(!ioctl(rfd_dual, UP_PRE_REGION_FILE_SET, &file_reg), "dual set file");
	check(ioctl(rfd_dual, UP_PRE_MGLRU_ENABLE_ANON, &nid) == -1 &&
	      errno == EXDEV, "dual enable_anon rejected");
	close(rfd_dual);

	/* Primary anon-only region fd (REGION_SET only, no FILE_SET). */
	int rfd = ioctl(ctl, UP_PRE_REGION_CREATE);

	check(rfd >= 0, "create primary rfd");
	check(!ioctl(rfd, UP_PRE_REGION_SET, &anon_reg), "primary set anon");

	/* Ring before enable -> -EACCES; legacy dual-range ENABLE without FILE_SET -> fail. */
	check(ioctl(rfd, UP_PRE_MGLRU_RING, 0) == -1 && errno == EACCES, "pre-enable ring");
	check(ioctl(rfd, UP_PRE_MGLRU_ENABLE, &nid) == -1 &&
	      (errno == EINVAL || errno == ESTALE || errno == EACCES || errno == EXDEV),
	      "legacy dual enable without file_set");
	check(ioctl(rfd, UP_PRE_MGLRU_ENABLE_ANON, &bad_nid) == -1 &&
	      (errno == EINVAL || errno == ENODEV || errno == ENOENT), "bad nid enable_anon");
	check(ioctl(rfd, UP_PRE_MGLRU_ENABLE_ANON, NULL) == -1 && errno == EFAULT,
	      "null arg enable_anon");

	pid_t non_owner = fork();

	check(non_owner >= 0, "fork non-owner enable");
	if (!non_owner) {
		int rc = ioctl(rfd, UP_PRE_MGLRU_ENABLE_ANON, &nid);

		_exit((rc == -1 && errno == EXDEV) ? 0 : 1);
	}
	int status = 0;

	check(waitpid(non_owner, &status, 0) == non_owner && WIFEXITED(status) &&
	      WEXITSTATUS(status) == 0, "non-owner enable_anon exdev");

	/* Enable anon-only MGLRU in non-root cgroup pagerlab. */
	check(!ioctl(rfd, UP_PRE_MGLRU_ENABLE_ANON, &nid), "enable_anon ok");

	/* Duplicate ENABLE_ANON -> -EBUSY; cross-mode ENABLE -> fail; append FILE_SET -> -EBUSY. */
	check(ioctl(rfd, UP_PRE_MGLRU_ENABLE_ANON, &nid) == -1 && errno == EBUSY,
	      "dup enable_anon ebusy");
	check(ioctl(rfd, UP_PRE_MGLRU_ENABLE, &nid) == -1 &&
	      errno == EXDEV, "dup legacy enable after enable_anon");
	check(ioctl(rfd, UP_PRE_REGION_FILE_SET, &file_reg) == -1 && errno == EBUSY,
	      "append file_set after enable_anon ebusy");

	printf("MGLRU_ANON_ENABLE root_cg_rej=1 unbound_rej=1 bad_vma_rej=1 dual_range_rej=1 "
	       "pre_ring_eacces=1 legacy_enable_rej=1 bad_nid_rej=1 non_owner_exdev=1 "
	       "null_arg_efault=1 enable_ok=1 dup_anon_ebusy=1 dup_dual_rej=1 file_set_ebusy=1\n");
	fflush(stdout);

	/* Verify legacy EPOCH pages=[64,0] & APPLY file-slot rejection on an isolated fd. */
	verify_legacy_epoch_anon(ctl, file, scratch);

	/* Ring open controls on primary ENABLE_ANON fd. */
	check(ioctl(rfd, UP_PRE_MGLRU_RING, 1UL) == -1 && errno == EINVAL, "ring bad arg");
	pid_t ring_child = fork();

	check(ring_child >= 0, "fork non-owner ring");
	if (!ring_child) {
		int rc = ioctl(rfd, UP_PRE_MGLRU_RING, 0);

		_exit((rc == -1 && errno == EXDEV) ? 0 : 1);
	}
	check(waitpid(ring_child, &status, 0) == ring_child && WIFEXITED(status) &&
	      WEXITSTATUS(status) == 0, "non-owner ring exdev");

	int ring_fd = ioctl(rfd, UP_PRE_MGLRU_RING, 0);

	check(ring_fd >= 0, "ring open");
	check(ioctl(rfd, UP_PRE_MGLRU_RING, 0) == -1 && errno == EBUSY, "dup ring open");

	struct up_mglru_epoch *dummy_ep = calloc(1, sizeof(*dummy_ep));

	check(dummy_ep != NULL, "dummy ep");
	struct up_mglru_query dq = { .data = (uintptr_t)dummy_ep, .bytes = sizeof(*dummy_ep) };

	check(ioctl(rfd, UP_PRE_MGLRU_EPOCH, &dq) == -1 && errno == EBUSY,
	      "epoch while ring open");
	free(dummy_ep);

	size_t cq_len = page_round_up(sizeof(struct up_ring_cq));
	size_t sq_len = page_round_up(sizeof(struct up_ring_sq));
	void *cq_map = mmap(NULL, cq_len, PROT_READ, MAP_SHARED, ring_fd, 0);
	struct up_ring_sq *sq = mmap(NULL, sq_len, PROT_READ | PROT_WRITE, MAP_SHARED,
				     ring_fd, (off_t)UP_RING_SQ_PGOFF * PAGE);

	check(cq_map != MAP_FAILED && sq != MAP_FAILED, "ring mmap");
	const struct up_ring_cq *cq = (const struct up_ring_cq *)cq_map;

	check(cq->version == UP_RING_VERSION && cq->nid == 0 && cq->flags == 0 &&
	      cq->reserved == 0 && cq->tail == 0 && cq->sq_head == 0 && cq->overflows == 0,
	      "cq header");

	uint32_t cq_head = 0, sq_tail = 0;
	uint16_t inv[TEST_PAGES] = { 0 };
	struct refresh_stats r1, r2, r3, r4, r5, r6, r_re;

	/* Refresh 1: full snapshot with pages=[64, 0], 64 anon ADDs, 0 file events. */
	check(!ioctl(ring_fd, UP_RING_REFRESH, 0), "refresh 1");
	check(select_readable(ring_fd, 50), "readable r1");
	drain_refresh(cq, sq, &cq_head, inv, &r1);
	check(r1.seq == 1 && r1.full == 1 && r1.pages[0] == TEST_PAGES && r1.pages[1] == 0 &&
	      r1.adds == TEST_PAGES && r1.mods == 0 && r1.dels == 0 &&
	      r1.changes == TEST_PAGES && r1.file_events == 0 &&
	      r1.anon_young > 0 && r1.anon_elig >= NOM_COUNT * 2, "r1 checks");
	check(!select_readable(ring_fd, 20), "drained timeout r1");

	printf("MGLRU_ANON_R1 ring_open_ok=1 bad_arg_einval=1 non_owner_exdev=1 "
	       "dup_ring_ebusy=1 epoch_ebusy=1 seq=%" PRIu64 " full=%u anon_pages=%u "
	       "file_pages=%u adds=%u mods=%u dels=%u changes=%u file_events=%u "
	       "anon_young=%u anon_elig=%u drained_timeout=1\n",
	       r1.seq, r1.full, r1.pages[0], r1.pages[1], r1.adds, r1.mods, r1.dels,
	       r1.changes, r1.file_events, r1.anon_young, r1.anon_elig);
	fflush(stdout);

	/* Refresh 2: quiet -> clears initial young bits. */
	check(!ioctl(ring_fd, UP_RING_REFRESH, 0), "refresh 2");
	check(select_readable(ring_fd, 50), "readable r2");
	drain_refresh(cq, sq, &cq_head, inv, &r2);
	check(r2.seq == 2 && r2.full == 0 && r2.pages[0] == TEST_PAGES && r2.pages[1] == 0 &&
	      r2.adds == 0 && r2.dels == 0 && r2.mods == r1.anon_young &&
	      r2.all_young_cleared && r2.file_events == 0, "r2 checks");
	for (unsigned i = 0; i < TEST_PAGES; i++)
		check(!(inv[i] & UP_MGLRU_YOUNG), "r2 inv cold");

	/* Refresh 3: quiet -> 0 changes. */
	check(!ioctl(ring_fd, UP_RING_REFRESH, 0), "refresh 3");
	check(select_readable(ring_fd, 50), "readable r3");
	drain_refresh(cq, sq, &cq_head, inv, &r3);
	check(r3.seq == 3 && r3.full == 0 && r3.pages[0] == TEST_PAGES && r3.pages[1] == 0 &&
	      r3.changes == 0 && r3.file_events == 0, "r3 zero changes");

	/* Re-read 3 distinct anonymous pages and observe exact young MOD transitions. */
	uint64_t want_touch = 0;

	__asm__ volatile("" ::: "memory");
	for (unsigned i = 0; i < 3; i++) {
		size_t off = (size_t)anon_picks[i] * PAGE;

		check(((volatile const unsigned char *)anon)[off] == tag(off), "touch anon pick");
		want_touch |= UINT64_C(1) << anon_picks[i];
	}
	__asm__ volatile("" ::: "memory");

	check(!ioctl(ring_fd, UP_RING_REFRESH, 0), "refresh 4");
	check(select_readable(ring_fd, 50), "readable r4");
	drain_refresh(cq, sq, &cq_head, inv, &r4);
	check(r4.seq == 4 && r4.full == 0 && r4.pages[0] == TEST_PAGES && r4.pages[1] == 0 &&
	      r4.adds == 0 && r4.dels == 0 && r4.mods == 3 && r4.changes == 3 &&
	      r4.anon_mod_mask == want_touch && r4.all_young_set && r4.file_events == 0,
	      "r4 exact young mods");

	/* Refresh 5: quiet -> clears those 3 young bits so all 64 anon pages are cold. */
	check(!ioctl(ring_fd, UP_RING_REFRESH, 0), "refresh 5");
	check(select_readable(ring_fd, 50), "readable r5");
	drain_refresh(cq, sq, &cq_head, inv, &r5);
	check(r5.seq == 5 && r5.full == 0 && r5.pages[0] == TEST_PAGES && r5.pages[1] == 0 &&
	      r5.adds == 0 && r5.dels == 0 && r5.mods == 3 && r5.changes == 3 &&
	      r5.anon_mod_mask == want_touch && r5.all_young_cleared && r5.file_events == 0,
	      "r5 clear young mods");
	for (unsigned i = 0; i < TEST_PAGES; i++)
		check(!(inv[i] & UP_MGLRU_YOUNG), "r5 inv cold");

	printf("MGLRU_ANON_YOUNG r2_seq=%" PRIu64 " r2_mods=%u r2_cleared=1 r3_seq=%" PRIu64
	       " r3_changes=%u r4_seq=%" PRIu64 " r4_mods=%u r4_mask=%016" PRIx64
	       " r4_young=1 r5_seq=%" PRIu64 " r5_mods=%u r5_mask=%016" PRIx64 " r5_cleared=1\n",
	       r2.seq, r2.mods, r3.seq, r3.changes,
	       r4.seq, r4.mods, r4.anon_mod_mask,
	       r5.seq, r5.mods, r5.anon_mod_mask);
	fflush(stdout);

	/* Pick 4 cold eligible anonymous slots in [0, NOM_PICK_LIMIT), disjoint from CLEAR slots. */
	uint16_t nom_slots[NOM_COUNT];
	unsigned found_nom = 0;
	uint64_t nom_mask = 0;
	uint64_t clear_mask = 0;

	for (unsigned i = 0; i < CLEAR_COUNT; i++)
		clear_mask |= UINT64_C(1) << (CLEAR_START + i);

	for (unsigned i = 0; i < NOM_PICK_LIMIT && found_nom < NOM_COUNT; i++) {
		uint16_t s = inv[i];

		if ((s & UP_MGLRU_PRESENT) && (s & UP_MGLRU_ELIGIBLE) && !(s & UP_MGLRU_YOUNG)) {
			nom_slots[found_nom++] = (uint16_t)i;
			nom_mask |= UINT64_C(1) << i;
		}
	}
	check(found_nom == NOM_COUNT && (nom_mask & clear_mask) == 0, "picked 4 cold anon slots");

	/* Negative controls on ring file-slot nominations and file-only ARM modes. */
	check(ioctl(ring_fd, UP_RING_ARM_SWAP, 1UL) == -1 && errno == EINVAL,
	      "arm_swap nonzero arg");

	struct up_mglru_apply bad_cmd;

	memset(&bad_cmd, 0, sizeof(bad_cmd));
	bad_cmd.seq = r5.seq;
	bad_cmd.count = 1;
	bad_cmd.slot[0] = UP_MGLRU_PAGES;
	check(try_failed_arm_ioctl(ring_fd, UP_RING_ARM_SWAP, cq, sq, cq_head, sq_tail,
				   &bad_cmd, 1), "arm_swap file slot einval");

	memset(&bad_cmd, 0, sizeof(bad_cmd));
	bad_cmd.seq = r5.seq;
	bad_cmd.count = 2;
	bad_cmd.slot[0] = nom_slots[0];
	bad_cmd.slot[1] = UP_MGLRU_PAGES;
	check(try_failed_arm_ioctl(ring_fd, UP_RING_ARM_SWAP, cq, sq, cq_head, sq_tail,
				   &bad_cmd, 1), "arm_swap mixed file slot einval");

	memset(&bad_cmd, 0, sizeof(bad_cmd));
	bad_cmd.seq = r5.seq;
	bad_cmd.count = 1;
	bad_cmd.slot[0] = nom_slots[0];
	check(try_failed_arm_ioctl(ring_fd, UP_RING_ARM, cq, sq, cq_head, sq_tail,
				   &bad_cmd, 0), "arm file-only mode on anon slot");
	check(try_failed_arm_ioctl(ring_fd, UP_RING_ARM_BG, cq, sq, cq_head, sq_tail,
				   &bad_cmd, 0), "arm_bg file-only mode on anon slot");

	bad_cmd.slot[0] = UP_MGLRU_PAGES;
	check(try_failed_arm_ioctl(ring_fd, UP_RING_ARM, cq, sq, cq_head, sq_tail,
				   &bad_cmd, 0), "arm file-only mode on file slot");
	check(try_failed_arm_ioctl(ring_fd, UP_RING_ARM_BG, cq, sq, cq_head, sq_tail,
				   &bad_cmd, 0), "arm_bg file-only mode on file slot");

	/* UP_RING_ENTER with a file slot must reject without isolating or reclaiming anything. */
	sq->cmd[sq_tail & (UP_RING_SQ_SIZE - 1)] = bad_cmd;
	store_u32_rel(&sq->tail, sq_tail + 1);
	errno = 0;
	int enter_rc = ioctl(ring_fd, UP_RING_ENTER, 0);

	if (enter_rc == 0) {
		sq_tail++;
		check(load_u32_acq(&cq->sq_head) == sq_tail, "enter file sq_head");
		check(load_u32_acq(&cq->tail) - cq_head == 1, "enter file one done");
		struct up_ring_event enter_done = cq->event[cq_head & (UP_RING_CQ_SIZE - 1)];

		cq_head++;
		store_u32_rel(&sq->cq_head, cq_head);
		check(enter_done.op == UP_RING_DONE && enter_done.reserved == 0 &&
		      (uint64_t)enter_done.seq == r5.seq &&
		      enter_done.done.status == -EINVAL &&
		      enter_done.done.isolated == 0 && enter_done.done.reclaimed == 0 &&
		      enter_done.done.pageout == 0, "enter file done -EINVAL");
	} else {
		check(errno == EINVAL || errno == EACCES || errno == EOPNOTSUPP,
		      "enter file ioctl err");
		check(load_u32_acq(&cq->sq_head) == sq_tail &&
		      load_u32_acq(&cq->tail) == cq_head, "enter file intact");
		store_u32_rel(&sq->tail, sq_tail);
	}

	/* Refresh 6: clean epoch seq=6 before UP_RING_ARM_SWAP. */
	check(!ioctl(ring_fd, UP_RING_REFRESH, 0), "refresh 6");
	drain_refresh(cq, sq, &cq_head, inv, &r6);
	check(r6.seq == 6 && r6.full == 0 && r6.pages[0] == TEST_PAGES &&
	      r6.pages[1] == 0 && r6.changes == 0, "r6 clean");
	check(ioctl(ring_fd, UP_RING_CANCEL, 0) == -1 && errno == ENOENT, "empty cancel enoent");

	printf("MGLRU_ANON_GUARD arm_swap_bad_arg_einval=1 arm_swap_file_einval=1 "
	       "arm_swap_mixed_einval=1 arm_file_only_rej=1 arm_bg_file_only_rej=1 "
	       "enter_file_rej=1 empty_cancel_enoent=1 ready_seq=%" PRIu64 "\n", r6.seq);
	fflush(stdout);

	/* 2. Nominate 4 cold anonymous pages via UP_RING_ARM_SWAP with NO memory.max pressure. */
	struct up_mglru_apply arm_cmd;

	memset(&arm_cmd, 0, sizeof(arm_cmd));
	arm_cmd.seq = r6.seq;
	arm_cmd.count = NOM_COUNT;
	for (unsigned i = 0; i < NOM_COUNT; i++)
		arm_cmd.slot[i] = nom_slots[i];

	sq->cmd[sq_tail & (UP_RING_SQ_SIZE - 1)] = arm_cmd;
	sq_tail++;
	store_u32_rel(&sq->tail, sq_tail);
	check(!ioctl(ring_fd, UP_RING_ARM_SWAP, 0), "arm_swap ok");
	check(load_u32_acq(&cq->sq_head) == sq_tail, "arm_swap sq_head");
	check(load_u32_acq(&cq->tail) == cq_head, "arm_swap no immediate done");

	/* While armed, non-CANCEL ring operations return -EBUSY and poll suppresses idle hints. */
	sq->cmd[sq_tail & (UP_RING_SQ_SIZE - 1)] = arm_cmd;
	store_u32_rel(&sq->tail, sq_tail + 1);
	check(ioctl(ring_fd, UP_RING_REFRESH, 0) == -1 && errno == EBUSY, "armed refresh ebusy");
	check(ioctl(ring_fd, UP_RING_RESYNC, 0) == -1 && errno == EBUSY, "armed resync ebusy");
	check(ioctl(ring_fd, UP_RING_ARM_SWAP, 0) == -1 && errno == EBUSY, "armed arm_swap ebusy");
	check(ioctl(ring_fd, UP_RING_ENTER, 0) == -1 && errno == EBUSY, "armed enter ebusy");
	check(load_u32_acq(&cq->sq_head) == sq_tail, "armed busy sq intact");
	store_u32_rel(&sq->tail, sq_tail);

	int idle_r = 0, idle_e = 0;
	int idle_sel = select_read_except(ring_fd, 0, &idle_r, &idle_e);
	struct pollfd idle_pfd = { .fd = ring_fd, .events = POLLIN | POLLPRI | POLLOUT };
	int idle_prc = poll(&idle_pfd, 1, 0);

	check(idle_sel == 0 && !idle_r && !idle_e && idle_prc == 0 && idle_pfd.revents == 0,
	      "armed idle quiet");

	/* madvise(MADV_DONTNEED) on a disjoint VMA in the same mm must emit NO signal. */
	check(!madvise(outside, 2 * (size_t)PAGE, MADV_DONTNEED), "madvise outside dontneed");
	unsigned out_res_after = resident_count(outside, OUT_PAGES);
	unsigned out_zapped = OUT_PAGES - out_res_after;

	check(out_zapped == 2, "outside 2 pages zapped");

	int out_r = 0, out_e = 0;
	int out_sel = select_read_except(ring_fd, 20, &out_r, &out_e);
	struct pollfd out_pfd = { .fd = ring_fd, .events = POLLIN | POLLPRI | POLLOUT };
	int out_prc = poll(&out_pfd, 1, 0);
	int out_no_done = (load_u32_acq(&cq->tail) == cq_head) ? 1 : 0;

	check(out_sel == 0 && !out_r && !out_e && out_prc == 0 && out_pfd.revents == 0 &&
	      out_no_done && resident_mask64(anon) == UINT64_MAX, "outside dontneed no signal");

	printf("MGLRU_ANON_ARM seq=%" PRIu64 " count=%u nom_mask=%016" PRIx64
	       " sq_head_adv=1 busy_ebusy=1 idle_quiet=1 out_zapped=%u out_select_rc=%d "
	       "out_read=%d out_except=%d out_poll_revents=0x%x out_no_done=%d\n",
	       r6.seq, (unsigned)NOM_COUNT, nom_mask, out_zapped, out_sel,
	       out_r, out_e, (unsigned)out_pfd.revents, out_no_done);
	fflush(stdout);

	/* madvise(MADV_DONTNEED) on non-nominated in-region slots -> CLEAR -> immediate POLLPRI. */
	check(!madvise(anon + (size_t)CLEAR_START * PAGE, (size_t)CLEAR_COUNT * PAGE,
		       MADV_DONTNEED), "madvise in-region dontneed");

	uint64_t expected_res_after_clear = UINT64_MAX & ~clear_mask;
	uint64_t res_after_clear = resident_mask64(anon);

	check(res_after_clear == expected_res_after_clear, "in-region clear mincore");
	unsigned clear_zapped = (unsigned)__builtin_popcountll(~res_after_clear);
	unsigned nom_resident = (unsigned)__builtin_popcountll(res_after_clear & nom_mask);

	int clr_r = 0, clr_e = 0;
	int clr_sel = select_read_except(ring_fd, 0, &clr_r, &clr_e);
	struct pollfd clr_pfd = { .fd = ring_fd, .events = POLLIN | POLLPRI | POLLOUT };
	int clr_prc = poll(&clr_pfd, 1, 0);
	uint32_t clr_cq_avail = load_u32_acq(&cq->tail) - cq_head;

	errno = 0;
	int clr_ref_rc = ioctl(ring_fd, UP_RING_REFRESH, 0);
	int clr_ref_err = clr_ref_rc == -1 ? errno : 0;

	int only_pollpri = (clr_prc == 1 && clr_pfd.revents == POLLPRI) ? 1 : 0;
	int no_hup_err = ((clr_pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) == 0) ? 1 : 0;
	int no_done = (clr_cq_avail == 0) ? 1 : 0;
	int still_armed_ebusy = (clr_ref_rc == -1 && clr_ref_err == EBUSY) ? 1 : 0;

	if (clr_sel != 1 || clr_e != 1 || clr_r != 0 || !only_pollpri ||
	    !no_hup_err || !no_done || !still_armed_ebusy) {
		printf("MGLRU_ANON_CLEAR madvise_diff=1 sel_rc=%d except_ready=%d read_ready=%d "
		       "poll_rc=%d revents=0x%x pollpri=%d pollin=%d pollout=%d pollhup=%d "
		       "pollerr=%d cq_avail=%u refresh_rc=%d refresh_errno=%d\n",
		       clr_sel, clr_e, clr_r, clr_prc, (unsigned)clr_pfd.revents,
		       (clr_pfd.revents & POLLPRI) ? 1 : 0,
		       (clr_pfd.revents & POLLIN) ? 1 : 0,
		       (clr_pfd.revents & POLLOUT) ? 1 : 0,
		       (clr_pfd.revents & POLLHUP) ? 1 : 0,
		       (clr_pfd.revents & POLLERR) ? 1 : 0,
		       clr_cq_avail, clr_ref_rc, clr_ref_err);
		fflush(stdout);
		fprintf(stderr, "madvise DONTNEED semantics differed from expected POLLPRI-only\n");
		return 1;
	}

	printf("MGLRU_ANON_CLEAR clear_mask=%016" PRIx64 " clear_zapped=%u nom_resident=%u "
	       "sel_rc=%d except_ready=%d read_ready=%d poll_rc=%d only_pollpri=%d "
	       "no_hup_err=%d no_done=%d still_armed_ebusy=%d\n",
	       clear_mask, clear_zapped, nom_resident, clr_sel, clr_e, clr_r,
	       clr_prc, only_pollpri, no_hup_err, no_done, still_armed_ebusy);
	fflush(stdout);

	/* UP_RING_CANCEL must produce exact ONE real -ECANCELED DONE with zero reclaim work. */
	check(!ioctl(ring_fd, UP_RING_CANCEL, 0), "cancel after clear");
	uint32_t cancel_avail = load_u32_acq(&cq->tail) - cq_head;

	check(cancel_avail == 1, "exact one done after cancel");
	struct up_ring_event cancel_done = cq->event[cq_head & (UP_RING_CQ_SIZE - 1)];

	cq_head++;
	store_u32_rel(&sq->cq_head, cq_head);
	check(cancel_done.op == UP_RING_DONE && cancel_done.reserved == 0, "cancel done op");
	uint64_t cancel_seq = (uint64_t)cancel_done.seq;
	int status_ecanceled = (cancel_done.done.status == -ECANCELED) ? 1 : 0;
	int zero_work = (cancel_done.done.isolated == 0 && cancel_done.done.reclaimed == 0 &&
			 cancel_done.done.pageout == 0 && cancel_done.done.recent == 0) ? 1 : 0;

	check(cancel_seq == r6.seq && status_ecanceled && zero_work, "cancel done fields");
	check(ioctl(ring_fd, UP_RING_CANCEL, 0) == -1 && errno == ENOENT,
	      "second cancel enoent");
	uint32_t extra_done = load_u32_acq(&cq->tail) - cq_head;

	check(extra_done == 0, "no extra done");
	check(resident_mask64(anon) == expected_res_after_clear, "no eviction on cancel");

	printf("MGLRU_ANON_CANCEL cancel_ok=1 cq_avail=%u done_seq=%" PRIu64
	       " status_ecanceled=%d zero_work=%d second_cancel_enoent=1 extra_done=%u evicted=0\n",
	       cancel_avail, cancel_seq, status_ecanceled, zero_work, extra_done);
	fflush(stdout);

	/* Re-sample and verify cold anonymous pages remain re-selectable via UP_RING_ARM_SWAP. */
	check(!ioctl(ring_fd, UP_RING_REFRESH, 0), "resample refresh");
	check(select_readable(ring_fd, 50), "readable resample");
	drain_refresh(cq, sq, &cq_head, inv, &r_re);
	check(r_re.seq > r6.seq && r_re.pages[0] == TEST_PAGES && r_re.pages[1] == 0 &&
	      r_re.file_events == 0, "resample header");
	if (r_re.full)
		check(r_re.adds == TEST_PAGES - CLEAR_COUNT && r_re.dels == 0, "resample full");
	else
		check(r_re.dels == CLEAR_COUNT && r_re.anon_del_mask == clear_mask, "resample del");

	uint64_t inv_present_mask = 0;
	uint64_t inv_elig_mask = 0;

	for (unsigned i = 0; i < TEST_PAGES; i++) {
		if (inv[i] & UP_MGLRU_PRESENT)
			inv_present_mask |= UINT64_C(1) << i;
		if ((inv[i] & UP_MGLRU_PRESENT) && (inv[i] & UP_MGLRU_ELIGIBLE) &&
		    !(inv[i] & UP_MGLRU_YOUNG))
			inv_elig_mask |= UINT64_C(1) << i;
	}
	unsigned present_cnt = (unsigned)__builtin_popcountll(inv_present_mask);
	int cleared_absent = ((inv_present_mask & clear_mask) == 0 &&
			      inv_present_mask == expected_res_after_clear) ? 1 : 0;
	unsigned nom_elig = (unsigned)__builtin_popcountll(inv_elig_mask & nom_mask);

	check(present_cnt == TEST_PAGES - CLEAR_COUNT && cleared_absent &&
	      nom_elig == NOM_COUNT, "resample inventory");

	/* Cleared slot cannot be armed. */
	memset(&bad_cmd, 0, sizeof(bad_cmd));
	bad_cmd.seq = r_re.seq;
	bad_cmd.count = 1;
	bad_cmd.slot[0] = CLEAR_START;
	check(try_failed_arm_ioctl(ring_fd, UP_RING_ARM_SWAP, cq, sq, cq_head, sq_tail,
				   &bad_cmd, 1), "cleared slot arm_swap einval");

	/* Previously cancelled cold slots are re-selectable on the new epoch. */
	arm_cmd.seq = r_re.seq;
	sq->cmd[sq_tail & (UP_RING_SQ_SIZE - 1)] = arm_cmd;
	sq_tail++;
	store_u32_rel(&sq->tail, sq_tail);
	check(!ioctl(ring_fd, UP_RING_ARM_SWAP, 0), "rearm swap ok");
	check(load_u32_acq(&cq->sq_head) == sq_tail && load_u32_acq(&cq->tail) == cq_head,
	      "rearm sq/cq");

	int re_r = 0, re_e = 0;
	int re_sel = select_read_except(ring_fd, 0, &re_r, &re_e);
	struct pollfd re_pfd = { .fd = ring_fd, .events = POLLIN | POLLPRI | POLLOUT };
	int re_prc = poll(&re_pfd, 1, 0);
	int rearm_quiet = (re_sel == 0 && !re_r && !re_e && re_prc == 0 &&
			   re_pfd.revents == 0) ? 1 : 0;

	check(rearm_quiet, "rearm quiet no stale pollpri");

	/* Cancel re-armed batch cleanly before revocation/close. */
	check(!ioctl(ring_fd, UP_RING_CANCEL, 0), "cancel rearm");
	check(load_u32_acq(&cq->tail) - cq_head == 1, "rearm cancel one done");
	struct up_ring_event re_done = cq->event[cq_head & (UP_RING_CQ_SIZE - 1)];

	cq_head++;
	store_u32_rel(&sq->cq_head, cq_head);
	check(re_done.op == UP_RING_DONE && re_done.reserved == 0 &&
	      (uint64_t)re_done.seq == r_re.seq && re_done.done.status == -ECANCELED &&
	      re_done.done.isolated == 0 && re_done.done.reclaimed == 0 &&
	      re_done.done.pageout == 0 && re_done.done.recent == 0, "rearm cancel done");

	printf("MGLRU_ANON_REARM seq=%" PRIu64 " full=%u anon_pages=%u file_pages=%u "
	       "adds=%u mods=%u dels=%u changes=%u present=%u cleared_absent=%d nom_elig=%u "
	       "cleared_slot_einval=1 rearm_ok=1 rearm_quiet=%d rearm_cancel_ecanceled=1\n",
	       r_re.seq, r_re.full, r_re.pages[0], r_re.pages[1],
	       r_re.adds, r_re.mods, r_re.dels, r_re.changes,
	       present_cnt, cleared_absent, nom_elig, rearm_quiet);
	fflush(stdout);

	/* Final revocation -> poll reports POLLHUP | POLLERR, ring ioctls return -ESTALE. */
	check(!ioctl(rfd, UP_PRE_MGLRU_REVOKE), "revoke");
	struct pollfd rev_pfd = { .fd = ring_fd, .events = POLLIN | POLLPRI };
	int rev_prc = poll(&rev_pfd, 1, 50);
	int poll_hup = (rev_prc == 1 && (rev_pfd.revents & POLLHUP) != 0) ? 1 : 0;
	int poll_err = (rev_prc == 1 && (rev_pfd.revents & POLLERR) != 0) ? 1 : 0;
	int no_pollpri = ((rev_pfd.revents & POLLPRI) == 0) ? 1 : 0;

	check(poll_hup && poll_err && no_pollpri, "revoke poll hup err");
	check(ioctl(ring_fd, UP_RING_REFRESH, 0) == -1 && errno == ESTALE, "revoke refresh estale");
	check(ioctl(ring_fd, UP_RING_RESYNC, 0) == -1 && errno == ESTALE, "revoke resync estale");

	sq->cmd[sq_tail & (UP_RING_SQ_SIZE - 1)] = arm_cmd;
	store_u32_rel(&sq->tail, sq_tail + 1);
	check(ioctl(ring_fd, UP_RING_ARM_SWAP, 0) == -1 && errno == ESTALE,
	      "revoke arm_swap estale");
	check(ioctl(ring_fd, UP_RING_ENTER, 0) == -1 && errno == ESTALE, "revoke enter estale");
	check(ioctl(rfd, UP_PRE_REGION_FILE_SET, &file_reg) == -1 &&
	      (errno == EBUSY || errno == ESTALE), "post-revoke file_set rejected");

	printf("MGLRU_ANON_REVOKE poll_hup=%d poll_err=%d no_pollpri=%d refresh_estale=1 "
	       "resync_estale=1 arm_swap_estale=1 enter_estale=1 post_revoke_file_rej=1\n",
	       poll_hup, poll_err, no_pollpri);
	fflush(stdout);

	/* Verify zero reclaim / zero pressure and intact data on all 62 remaining pages. */
	check(resident_mask64(anon) == expected_res_after_clear, "final mincore before readback");
	for (unsigned p = 0; p < TEST_PAGES; p++) {
		if (clear_mask & (UINT64_C(1) << p))
			continue;
		size_t base_off = (size_t)p * PAGE;

		for (size_t off = base_off; off < base_off + PAGE; off++)
			check(anon[off] == tag(off), "anon readback");
	}
	uint64_t final_res = resident_mask64(anon);
	unsigned final_res_cnt = (unsigned)__builtin_popcountll(final_res);
	unsigned nom_evicted = NOM_COUNT - (unsigned)__builtin_popcountll(final_res & nom_mask);

	check(final_res == expected_res_after_clear && final_res_cnt == TEST_PAGES - CLEAR_COUNT &&
	      nom_evicted == 0, "final residency");

	unsigned long max_ev = counter(CG "memory.events", "max");
	unsigned long oom_ev = counter(CG "memory.events", "oom");
	unsigned long oom_kill = counter(CG "memory.events", "oom_kill");

	check(max_ev == 0 && oom_ev == 0 && oom_kill == 0, "zero pressure events");

	printf("MGLRU_ANON_COMPLETE data_ok=1 resident=%u nom_evicted=%u reclaimed=0 "
	       "max_events=%lu oom=%lu oom_kill=%lu\n",
	       final_res_cnt, nom_evicted, max_ev, oom_ev, oom_kill);
	fflush(stdout);

	munmap(sq, sq_len);
	munmap(cq_map, cq_len);
	close(ring_fd);
	close(rfd);
	munmap(file, TEST_LEN);
	munmap(out_guard, out_guard_len);
	munmap(anon_guard, anon_guard_len);
	munmap(scratch, PAGE);
	close(disk);
	close(ctl);
	return 0;
}
