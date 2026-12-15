// SPDX-License-Identifier: GPL-2.0
/* Isolated, disposable KVM guest test for UP_PRE_MGLRU_{ENABLE,EPOCH,REVOKE}. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/upager_batch.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define CG "/sys/fs/cgroup/pagerlab/"

enum {
	PAGE = 4096,
	TEST_PAGES = 64,
	TEST_LEN = TEST_PAGES * PAGE,
	KNOWN_STATE_MASK = UP_MGLRU_PRESENT | UP_MGLRU_YOUNG | UP_MGLRU_SWAPPED |
			   UP_MGLRU_ACTIVE | UP_MGLRU_WORKINGSET | UP_MGLRU_ELIGIBLE |
			   UP_MGLRU_DIRTY | UP_MGLRU_WRITEBACK | UP_MGLRU_REFS_MASK |
			   UP_MGLRU_UNSUPPORTED,
};

static void check(int ok, const char *why)
{
	if (!ok) {
		perror(why);
		exit(2);
	}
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

static unsigned resident(unsigned char *area, unsigned pages)
{
	unsigned char vec[TEST_PAGES];
	unsigned n = 0;

	check(pages <= sizeof(vec) && !mincore(area, (size_t)pages * PAGE, vec), "mincore");
	for (unsigned i = 0; i < pages; i++)
		n += vec[i] & 1;
	return n;
}

static unsigned char tag(size_t i)
{
	return (unsigned char)(1 + (i / PAGE * 13 + i / 251) % 251);
}

static const unsigned anon_picks[3] = { 3, 27, 58 };
static const unsigned file_picks[3] = { 5, 31, 61 };

static void control(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	ssize_t n = (ssize_t)strlen(value);

	check(fd >= 0 && write(fd, value, (size_t)n) == n, path);
	close(fd);
}

static uint64_t expected_mask(const unsigned picks[3])
{
	uint64_t m = 0;

	for (unsigned i = 0; i < 3; i++)
		m |= UINT64_C(1) << picks[i];
	return m;
}

/* Surround an anonymous mapping with PROT_NONE guards so adjacent VMAs never merge. */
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

static void touch_pair(unsigned char *anon, unsigned char *file, off_t file_off,
		       unsigned char *scratch)
{
	for (size_t i = 0; i < TEST_LEN; i++)
		anon[i] = tag((size_t)file_off + i);
	for (size_t i = 0; i < TEST_LEN; i++)
		check(((volatile unsigned char *)file)[i] == tag((size_t)file_off + i), "file touch");
	check(resident(anon, TEST_PAGES) == TEST_PAGES &&
	      resident(file, TEST_PAGES) == TEST_PAGES, "resident");
	/* Drain per-CPU folio_batch onto memcg LRU lists without touching test PTEs. */
	check(!madvise(scratch, PAGE, MADV_COLD), "drain");
}

static int create_bound_region(int ctl, unsigned char *anon, unsigned char *file)
{
	int rfd = ioctl(ctl, UP_PRE_REGION_CREATE);
	struct up_anon_region reg = { .start = (uintptr_t)anon, .pages = TEST_PAGES, .reserved = 0 };

	check(rfd >= 0, "region create");
	check(!ioctl(rfd, UP_PRE_REGION_SET, &reg), "region set anon");
	reg.start = (uintptr_t)file;
	check(!ioctl(rfd, UP_PRE_REGION_FILE_SET, &reg), "region set file");
	return rfd;
}

struct epoch_summary {
	uint64_t seq;
	uint32_t nid;
	uint32_t pages[2];
	unsigned present[2];
	unsigned eligible[2];
	unsigned swapped;
	unsigned unsupported;
	uint64_t young_mask[2];
	int tail_zero;
};

static void sample_epoch(int rfd, struct up_mglru_epoch *ep, struct epoch_summary *out)
{
	struct up_mglru_query q = {
		.data = (uintptr_t)ep,
		.bytes = sizeof(*ep),
		.reserved = 0,
	};

	/* Poison buffer before ioctl to prove reserved and tail entries are zeroed by kernel. */
	memset(ep, 0xa5, sizeof(*ep));
	check(!ioctl(rfd, UP_PRE_MGLRU_EPOCH, &q), "mglru epoch");
	check(ep->reserved == 0, "epoch reserved");
	check(ep->nid == 0 && ep->pages[0] == TEST_PAGES && ep->pages[1] == TEST_PAGES,
	      "epoch header");

	memset(out, 0, sizeof(*out));
	out->seq = ep->seq;
	out->nid = ep->nid;
	out->pages[0] = ep->pages[0];
	out->pages[1] = ep->pages[1];
	out->tail_zero = 1;

	for (unsigned k = 0; k < 2; k++) {
		for (unsigned i = 0; i < TEST_PAGES; i++) {
			uint16_t st = ep->state[k][i];

			check((st & ~KNOWN_STATE_MASK) == 0, "unknown state bits");
			if (st & UP_MGLRU_PRESENT)
				out->present[k]++;
			if (st & UP_MGLRU_ELIGIBLE)
				out->eligible[k]++;
			if (st & UP_MGLRU_SWAPPED)
				out->swapped++;
			if (st & UP_MGLRU_UNSUPPORTED)
				out->unsupported++;
			if (st & UP_MGLRU_YOUNG)
				out->young_mask[k] |= UINT64_C(1) << i;
		}
		for (unsigned i = TEST_PAGES; i < UP_MGLRU_PAGES; i++) {
			if (ep->state[k][i] != 0)
				out->tail_zero = 0;
		}
	}
	check(out->tail_zero == 1, "tail zero");
	check(out->present[0] == TEST_PAGES && out->present[1] == TEST_PAGES, "present");
	check(out->eligible[0] > 0 && out->eligible[1] > 0, "eligible");
	check(out->swapped == 0 && out->unsupported == 0, "clean state");
}

static void print_epoch(const struct epoch_summary *s)
{
	printf("MGLRU_EPOCH seq=%" PRIu64 " nid=%u anon_pages=%u file_pages=%u "
	       "anon_present=%u file_present=%u anon_eligible=%u file_eligible=%u "
	       "anon_young=%016" PRIx64 " file_young=%016" PRIx64
	       " tail_zero=%d swapped=%u unsupported=%u\n",
	       s->seq, s->nid, s->pages[0], s->pages[1],
	       s->present[0], s->present[1], s->eligible[0], s->eligible[1],
	       s->young_mask[0], s->young_mask[1],
	       s->tail_zero, s->swapped, s->unsupported);
	fflush(stdout);
}

int main(void)
{
	cpu_set_t cpus;
	struct up_mglru_epoch *ep = calloc(1, sizeof(*ep));
	unsigned char *scratch = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
				      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	check(ep != NULL && scratch != MAP_FAILED, "alloc");
	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	check(!sched_setaffinity(0, sizeof(cpus), &cpus), "pin cpu0");
	*(volatile unsigned char *)scratch = 1;

	/* Join non-root target cgroup before touching test pages and enabling MGLRU. */
	control(CG "cgroup.procs", "0");

	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	int disk = open("/dev/vdb", O_RDONLY | O_CLOEXEC);
	check(ctl >= 0 && disk >= 0, "open devices");

	/* Primary region: 64 private anonymous pages + 64 read-only MAP_SHARED /dev/vdb pages. */
	void *guard1 = NULL;
	size_t guard1_len = 0;
	unsigned char *anon = alloc_guarded_anon(TEST_LEN, &guard1, &guard1_len);
	unsigned char *file = map_file_slice(disk, 0, TEST_LEN);
	touch_pair(anon, file, 0, scratch);

	/* Negative controls on an unbound region fd and invalid node id. */
	int rfd_neg = ioctl(ctl, UP_PRE_REGION_CREATE);
	uint32_t bad_nid = 1;
	struct up_mglru_query q = {
		.data = (uintptr_t)ep,
		.bytes = sizeof(*ep),
		.reserved = 0,
	};
	uint32_t nid = 0;

	check(rfd_neg >= 0, "region create neg");
	check(ioctl(rfd_neg, UP_PRE_MGLRU_EPOCH, &q) == -1 && errno == EACCES,
	      "unbound epoch");
	check(ioctl(rfd_neg, UP_PRE_MGLRU_ENABLE, &nid) == -1 &&
	      (errno == EXDEV || errno == ESTALE || errno == EINVAL),
	      "unbound enable");
	close(rfd_neg);

	int rfd = create_bound_region(ctl, anon, file);

	/* Negative control: EPOCH before ENABLE must fail with -EACCES. */
	check(ioctl(rfd, UP_PRE_MGLRU_EPOCH, &q) == -1 && errno == EACCES, "pre-enable epoch");

	/* Negative control: offline/non-existent nid on 1-node guest must fail. */
	check(ioctl(rfd, UP_PRE_MGLRU_ENABLE, &bad_nid) == -1 &&
	      (errno == EINVAL || errno == ENODEV || errno == ENOENT),
	      "invalid nid enable");

	/* Enable directly without legacy ALLOW_EPOCH / ALLOW_FILE_MAP. */
	check(!ioctl(rfd, UP_PRE_MGLRU_ENABLE, &nid), "mglru enable");

	/* Negative control: duplicate ENABLE must fail with -EBUSY. */
	check(ioctl(rfd, UP_PRE_MGLRU_ENABLE, &nid) == -1 && errno == EBUSY, "duplicate enable");

	/* Negative control: legacy UP_PRE_REGION_EPOCH remains blocked without ALLOW_EPOCH. */
	struct up_region_epoch legacy_ep;
	check(ioctl(rfd, UP_PRE_REGION_EPOCH, &legacy_ep) == -1 && errno == EACCES,
	      "legacy epoch blocked");

	/* Negative controls: invalid query reserved/bytes must fail with -EINVAL and not advance seq. */
	q.reserved = 1;
	check(ioctl(rfd, UP_PRE_MGLRU_EPOCH, &q) == -1 && errno == EINVAL, "query reserved");
	q.reserved = 0;

	q.bytes = sizeof(*ep) - 1;
	check(ioctl(rfd, UP_PRE_MGLRU_EPOCH, &q) == -1 && errno == EINVAL, "query bytes small");
	q.bytes = sizeof(*ep) + 1;
	check(ioctl(rfd, UP_PRE_MGLRU_EPOCH, &q) == -1 && errno == EINVAL, "query bytes large");
	q.bytes = 0;
	check(ioctl(rfd, UP_PRE_MGLRU_EPOCH, &q) == -1 && errno == EINVAL, "query bytes zero");
	q.bytes = sizeof(*ep);

	q.data = 0;
	check(ioctl(rfd, UP_PRE_MGLRU_EPOCH, &q) == -1 && (errno == EFAULT || errno == EINVAL),
	      "query null data");
	q.data = (uintptr_t)ep;

	/* Epoch 1 (seq=1): initial walk clears young bits and flushes TLB. */
	struct epoch_summary s1, s2, s3, s4;
	sample_epoch(rfd, ep, &s1);
	check(s1.seq == 1 && s1.young_mask[0] != 0 && s1.young_mask[1] != 0, "epoch 1");
	print_epoch(&s1);

	/* Epoch 2 (seq=2): quiet re-sample without touching pages; both classes must be zero. */
	sample_epoch(rfd, ep, &s2);
	check(s2.seq == 2 && s2.young_mask[0] == 0 && s2.young_mask[1] == 0, "epoch 2 quiet");
	print_epoch(&s2);

	/* Touch exactly 3 distinct pages in anon and 3 distinct pages in file. */
	__asm__ volatile("" ::: "memory");
	for (unsigned i = 0; i < 3; i++) {
		size_t off = (size_t)anon_picks[i] * PAGE;
		check(((volatile unsigned char *)anon)[off] == tag(off), "read anon pick");
	}
	for (unsigned i = 0; i < 3; i++) {
		size_t off = (size_t)file_picks[i] * PAGE;
		check(((volatile unsigned char *)file)[off] == tag(off), "read file pick");
	}
	__asm__ volatile("" ::: "memory");

	/* Epoch 3 (seq=3): exact young bitmaps for the 3+3 touched pages. */
	uint64_t want_anon = expected_mask(anon_picks);
	uint64_t want_file = expected_mask(file_picks);
	sample_epoch(rfd, ep, &s3);
	check(s3.seq == 3 && s3.young_mask[0] == want_anon && s3.young_mask[1] == want_file,
	      "epoch 3 picks");
	print_epoch(&s3);

	/* Epoch 4 (seq=4): quiet again; both classes return to zero. */
	sample_epoch(rfd, ep, &s4);
	check(s4.seq == 4 && s4.young_mask[0] == 0 && s4.young_mask[1] == 0, "epoch 4 quiet");
	print_epoch(&s4);

	/* Negative control: owner REVOKE makes both original and dup fd return -ESTALE. */
	int dup_fd = dup(rfd);
	check(dup_fd >= 0, "dup rfd");
	check(!ioctl(rfd, UP_PRE_MGLRU_REVOKE), "revoke");
	check(ioctl(rfd, UP_PRE_MGLRU_EPOCH, &q) == -1 && errno == ESTALE, "revoked same fd");
	check(ioctl(dup_fd, UP_PRE_MGLRU_EPOCH, &q) == -1 && errno == ESTALE, "revoked dup fd");
	check(ioctl(rfd, UP_PRE_MGLRU_ENABLE, &nid) == -1 &&
	      (errno == EBUSY || errno == ESTALE), "reenable after revoke");
	close(dup_fd);
	close(rfd);

	/* Independent region fd #2: unmap + MAP_FIXED remap anon at same VA -> old fd EPOCH=-ESTALE. */
	void *guard2 = NULL;
	size_t guard2_len = 0;
	unsigned char *anon2 = alloc_guarded_anon(TEST_LEN, &guard2, &guard2_len);
	unsigned char *file2 = map_file_slice(disk, TEST_LEN, TEST_LEN);
	touch_pair(anon2, file2, TEST_LEN, scratch);

	int rfd2 = create_bound_region(ctl, anon2, file2);
	check(!ioctl(rfd2, UP_PRE_MGLRU_ENABLE, &nid), "enable rfd2");
	struct epoch_summary s_anon_remap;
	sample_epoch(rfd2, ep, &s_anon_remap);
	check(s_anon_remap.seq == 1, "rfd2 seq 1");

	check(!munmap(anon2, TEST_LEN), "munmap anon2");
	/* Absorb any LIFO anon_vma slab reuse before remapping at the same VA. */
	unsigned char *decoy = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
				    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	check(decoy != MAP_FAILED, "decoy");
	*(volatile unsigned char *)decoy = 7;

	check(mmap(anon2, TEST_LEN, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == anon2, "remap anon2");
	for (size_t i = 0; i < TEST_LEN; i += PAGE)
		anon2[i] = tag(i);
	check(ioctl(rfd2, UP_PRE_MGLRU_EPOCH, &q) == -1 && errno == ESTALE, "anon remap stale");
	close(rfd2);
	munmap(decoy, PAGE);
	munmap(file2, TEST_LEN);
	munmap(guard2, guard2_len);

	/* Independent region fd #3: unmap + MAP_FIXED remap file at same VA (different offset) -> -ESTALE. */
	void *guard3 = NULL;
	size_t guard3_len = 0;
	unsigned char *anon3 = alloc_guarded_anon(TEST_LEN, &guard3, &guard3_len);
	unsigned char *file3 = map_file_slice(disk, 2 * TEST_LEN, TEST_LEN);
	touch_pair(anon3, file3, 2 * TEST_LEN, scratch);

	int rfd3 = create_bound_region(ctl, anon3, file3);
	check(!ioctl(rfd3, UP_PRE_MGLRU_ENABLE, &nid), "enable rfd3");
	struct epoch_summary s_file_remap;
	sample_epoch(rfd3, ep, &s_file_remap);
	check(s_file_remap.seq == 1, "rfd3 seq 1");

	check(!munmap(file3, TEST_LEN), "munmap file3");
	check(mmap(file3, TEST_LEN, PROT_READ, MAP_SHARED | MAP_FIXED,
		   disk, 3 * TEST_LEN) == file3 &&
	      !madvise(file3, TEST_LEN, MADV_RANDOM), "remap file3");
	for (size_t i = 0; i < TEST_LEN; i += PAGE)
		check(((volatile unsigned char *)file3)[i] == tag(3 * TEST_LEN + i), "touch file3");
	check(ioctl(rfd3, UP_PRE_MGLRU_EPOCH, &q) == -1 && errno == ESTALE, "file remap stale");
	close(rfd3);
	munmap(file3, TEST_LEN);
	munmap(guard3, guard3_len);

	/* Verify primary region data integrity after all epoch walks and TLB flushes. */
	for (size_t i = 0; i < TEST_LEN; i++)
		check(anon[i] == tag(i) && file[i] == tag(i), "data integrity");

	printf("MGLRU_NEG unbound_rejected=1 bad_nid_rejected=1 "
	       "pre_enable_eacces=1 dup_enable_ebusy=1 legacy_eacces=1 "
	       "bad_reserved_einval=1 bad_bytes_einval=3 bad_null_rejected=1 "
	       "revoke_estale=1 revoke_dup_estale=1 reenable_rejected=1 "
	       "anon_remap_seq=%" PRIu64 " anon_remap_estale=1 "
	       "file_remap_seq=%" PRIu64 " file_remap_estale=1\n",
	       s_anon_remap.seq, s_file_remap.seq);
	printf("MGLRU_COMPLETE data_ok=1 oom=%lu\n", counter(CG "memory.events", "oom_kill"));
	fflush(stdout);

	munmap(file, TEST_LEN);
	munmap(guard1, guard1_len);
	munmap(scratch, PAGE);
	close(disk);
	close(ctl);
	free(ep);
	return 0;
}
