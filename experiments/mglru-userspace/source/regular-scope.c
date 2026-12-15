// SPDX-License-Identifier: GPL-2.0
/* Isolated guest: one read-only regular file, no anonymous registration. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "upager_ring.h"

enum { PAGE = 4096, PAGES = 64, LEN = PAGES * PAGE, FILE_PAGES = 258 };

#define CHECK(expr) do { \
	if (!(expr)) { \
		fprintf(stderr, "REGULAR_SCOPE_FAIL line=%d errno=%d check=%s\n", \
			__LINE__, errno, #expr); \
		exit(1); \
	} \
} while (0)

static void reject(int region, const char *name, uintptr_t start, unsigned pages,
		   unsigned nid, int expected)
{
	struct up_mglru_file q = { .start = start, .pages = pages, .nid = nid };
	int rc = ioctl(region, UP_PRE_MGLRU_ENABLE_FILE, &q);

	if (rc != -1 || errno != expected) {
		fprintf(stderr, "REGULAR_SCOPE_FAIL case=%s rc=%d errno=%d expected=%d\n",
			name, rc, errno, expected);
		exit(1);
	}
}

static void reject_mapping(int region, const char *name, int fd, off_t offset,
			   unsigned pages, int prot, int flags)
{
	void *addr = mmap(NULL, pages * PAGE, prot, flags, fd, offset);

	CHECK(addr != MAP_FAILED);
	reject(region, name, (uintptr_t)addr, pages, 0, EINVAL);
	CHECK(!munmap(addr, pages * PAGE));
}

static void negative_controls(int region, int file, int disk, uintptr_t start)
{
	char path[64];
	int mem, ro;

	reject(region, "nid", start, PAGES, UINT32_MAX, EINVAL);
	reject(region, "alignment", start + 1, PAGES - 1, 0, EINVAL);
	reject(region, "empty", start, 0, 0, EINVAL);
	reject(region, "limit", start, UP_MGLRU_PAGES + 1, 0, EINVAL);
	reject(region, "wrap", UINTPTR_MAX - PAGE + 1, 1, 0, EINVAL);
	reject(region, "vma_end", start, PAGES + 1, 0, EINVAL);
	/* Both pages lie inside the VMA. The last page lies beyond i_size. */
	reject_mapping(region, "eof", file, (FILE_PAGES - 1) * PAGE, 2, PROT_READ, MAP_SHARED);
	reject_mapping(region, "private", file, PAGE, 1, PROT_READ, MAP_PRIVATE);
	reject_mapping(region, "unreadable", file, PAGE, 1, PROT_NONE, MAP_SHARED);
	reject_mapping(region, "anon", -1, 0, 1, PROT_READ, MAP_ANONYMOUS | MAP_PRIVATE);
	reject_mapping(region, "block", disk, PAGE, 1, PROT_READ, MAP_SHARED);

	/* Keep O_RDONLY and MAP_SHARED while changing to a writable superblock. */
	mem = memfd_create("regular-scope", MFD_CLOEXEC);
	CHECK(mem >= 0 && !ftruncate(mem, PAGE));
	snprintf(path, sizeof(path), "/proc/self/fd/%d", mem);
	ro = open(path, O_RDONLY | O_CLOEXEC);
	CHECK(ro >= 0);
	reject_mapping(region, "writable_fs", ro, 0, 1, PROT_READ, MAP_SHARED);
	close(ro);
	close(mem);
}

static void inventory(const struct up_mglru_epoch *e, uint64_t seq, uint64_t expected)
{
	unsigned clean = 0, unsupported = 0, present = 0;
	uint64_t young = 0;

	CHECK(e->seq == seq && !e->nid && !e->reserved);
	CHECK(!e->pages[0] && e->pages[1] == PAGES);
	for (unsigned i = 0; i < UP_MGLRU_PAGES; i++) {
		uint16_t st = e->state[1][i];

		CHECK(!e->state[0][i]);
		if (i >= PAGES) {
			CHECK(!st);
			continue;
		}
		present += !!(st & UP_MGLRU_PRESENT);
		unsupported += !!(st & UP_MGLRU_UNSUPPORTED);
		clean += (st & UP_MGLRU_ELIGIBLE) &&
			 !(st & (UP_MGLRU_SWAPPED | UP_MGLRU_WRITEBACK | UP_MGLRU_DIRTY));
		if (st & UP_MGLRU_YOUNG)
			young |= UINT64_C(1) << i;
	}
	if (present != PAGES || unsupported || clean != PAGES || young != expected) {
		fprintf(stderr, "REGULAR_SCOPE_FAIL seq=%llu present=%u unsupported=%u "
			"clean_eligible=%u young_mismatches=%d\n", (unsigned long long)seq,
			present, unsupported, clean, __builtin_popcountll(young ^ expected));
		exit(1);
	}
}

static void sample(int region, int file, volatile unsigned char *area)
{
	struct up_mglru_epoch e;
	struct up_mglru_query q = { .data = (uintptr_t)&e, .bytes = sizeof(e) };
	struct up_ring_client *r;
	struct pollfd p;
	int error = 0;

	memset(&e, 0xa5, sizeof(e));
	CHECK(!ioctl(region, UP_PRE_MGLRU_EPOCH, &q));
	inventory(&e, 1, UINT64_MAX);
	r = up_ring_open(region, &error);
	if (!r)
		errno = -error;
	CHECK(r);
	CHECK(ioctl(region, UP_PRE_MGLRU_EPOCH, &q) == -1 && errno == EBUSY);
	CHECK(!up_ring_refresh(r, &e) && up_ring_last_batch_full(r));
	inventory(&e, 2, 0);
	for (unsigned i = 0; i < PAGES; i += 2)
		(void)area[i * PAGE];
	CHECK(!up_ring_refresh(r, &e) && !up_ring_last_batch_full(r));
	inventory(&e, 3, UINT64_C(0x5555555555555555));
	for (unsigned i = 0; i < PAGES; i++) {
		CHECK(!up_ring_slot_since(r, e.seq, i));
		CHECK(up_ring_slot_since(r, e.seq, UP_MGLRU_PAGES + i) == 2);
	}
	CHECK(!up_ring_get_stats(r)->overflows && !up_ring_get_stats(r)->resyncs);

	/* Reuse the VA and inode at a different file offset. */
	CHECK(mmap((void *)area, LEN, PROT_READ, MAP_SHARED | MAP_FIXED,
		   file, 2 * PAGE) == (void *)area);
	(void)area[0];
	p = (struct pollfd){ .fd = up_ring_fd(r), .events = POLLIN };
	CHECK(poll(&p, 1, 0) == 1);
	CHECK((p.revents & (POLLHUP | POLLERR)) == (POLLHUP | POLLERR));
	CHECK(up_ring_refresh(r, NULL) == -ESTALE && up_ring_is_revoked(r));
	up_ring_close(r);
	CHECK(ioctl(region, UP_PRE_MGLRU_EPOCH, &q) == -1 && errno == ESTALE);
}

int main(void)
{
	struct up_mglru_file q = { .pages = PAGES, .nid = 0 };
	struct up_anon_region other = { .pages = 1 };
	struct stat st;
	struct statvfs fs;
	unsigned char *area, *anon;
	int cg, ctl, file, disk, region, bound;
	cpu_set_t cpus;

	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	CHECK(!sched_setaffinity(0, sizeof(cpus), &cpus));
	cg = open("/sys/fs/cgroup/pagerlab/cgroup.procs", O_WRONLY | O_CLOEXEC);
	CHECK(cg >= 0 && write(cg, "0", 1) == 1);
	close(cg);
	ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	file = open("/mnt/pages.bin", O_RDONLY | O_CLOEXEC);
	disk = open("/dev/vdb", O_RDONLY | O_CLOEXEC);
	CHECK(ctl >= 0 && file >= 0 && disk >= 0 && sysconf(_SC_PAGESIZE) == PAGE);
	CHECK(!fstat(file, &st) && S_ISREG(st.st_mode) && st.st_size == FILE_PAGES * PAGE);
	CHECK(!fstatvfs(file, &fs) && (fs.f_flag & ST_RDONLY));
	area = mmap(NULL, LEN, PROT_READ, MAP_SHARED, file, PAGE);
	CHECK(area != MAP_FAILED && !madvise(area, LEN, MADV_RANDOM));
	q.start = (uintptr_t)area;
	region = ioctl(ctl, UP_PRE_REGION_CREATE);
	CHECK(region >= 0);
	negative_controls(region, file, disk, q.start);

	for (unsigned i = 0; i < PAGES; i++)
		(void)((volatile unsigned char *)area)[i * PAGE];
	/* Drain this CPU's pending LRU additions without aging the file. */
	anon = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(anon != MAP_FAILED);
	*(volatile unsigned char *)anon = 1;
	CHECK(!madvise(anon, PAGE, MADV_COLD));

	/* Every failed enable must leave the original descriptor unbound. */
	CHECK(!ioctl(region, UP_PRE_MGLRU_ENABLE_FILE, &q));
	reject(region, "repeat", q.start, q.pages, 0, EBUSY);
	other.start = (uintptr_t)anon;
	CHECK(ioctl(region, UP_PRE_REGION_SET, &other) == -1 && errno == EBUSY);
	bound = ioctl(ctl, UP_PRE_REGION_CREATE);
	CHECK(bound >= 0 && !ioctl(bound, UP_PRE_REGION_SET, &other));
	reject(bound, "already_bound", q.start, q.pages, 0, EBUSY);
	close(bound);
	other.start = q.start;
	CHECK(ioctl(region, UP_PRE_REGION_FILE_SET, &other) == -1 && errno == EBUSY);
	sample(region, file, area);

	close(region);
	close(ctl);
	close(file);
	close(disk);
	CHECK(!munmap(area, LEN) && !munmap(anon, PAGE));
	puts("REGULAR_SCOPE status=verified offset=4096 anon=0 file=64 eligible=64 young=64 "
	     "ring=64 delta=1 nid=EINVAL bounds=EINVAL eof=EINVAL private=EINVAL "
	     "anon_map=EINVAL block=EINVAL repeat=EBUSY extend=EBUSY revoked=ESTALE");
	return 0;
}
