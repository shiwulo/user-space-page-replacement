// SPDX-License-Identifier: GPL-2.0
/* Disposable ext4 guest only. Test selective insertion without reclaim.
 * Physical page numbers are private to the probe and are never printed.
 */
#define _GNU_SOURCE
#include <inttypes.h>
#include <linux/kernel-page-flags.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>

#include "upager_file.h"
#include "upager_ring.h"

#define CG "/sys/fs/cgroup/pagerlab"
#define TEST(expr) do { \
	if (!(expr)) { \
		fprintf(stderr, "REJOIN_FAIL line=%d errno=%d\n", __LINE__, errno); \
		exit(1); \
	} \
} while (0)

enum { PAGE = 4096, START = 16, COUNT = 8, TOTAL = 258, READS = 12 };
static const unsigned int positions[READS] = {
	0, 16, 17, 15, 18, 19, 24, 20, 21, 257, 22, 23
};
static struct up_mglru_epoch image;
static uint64_t identity[READS];

static void pin(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	TEST(!sched_setaffinity(0, sizeof(set), &set) && sched_getcpu() == cpu);
}

static uint64_t now(void)
{
	struct timespec ts;

	TEST(!clock_gettime(CLOCK_MONOTONIC, &ts));
	return ts.tv_sec * UINT64_C(1000000000) + ts.tv_nsec;
}

static void settle(void)
{
	struct timespec t = { .tv_nsec = 200000000 };

	TEST(!nanosleep(&t, NULL));
}

static uint64_t read_word(int fd, uint64_t index)
{
	uint64_t value;

	TEST(pread(fd, &value, sizeof(value), index * 8) == sizeof(value));
	return value;
}

/* Confirm each mapping still has the frame whose flags we read. */
static void check_flags(int pm, int flags, const unsigned char *area,
			unsigned int targets, unsigned int others)
{
	unsigned int in_scope = 0, outside = 0;

	for (unsigned int i = 0; i < READS; i++) {
		unsigned int p = positions[i];
		uint64_t offset = (uintptr_t)area / PAGE + p;
		uint64_t entry = read_word(pm, offset);
		uint64_t frame = entry & ((UINT64_C(1) << 55) - 1);
		uint64_t bits;

		TEST((entry >> 62) == 2 && frame && (!identity[i] || identity[i] == frame));
		identity[i] = frame;
		for (unsigned int j = 0; j < i; j++)
			TEST(identity[j] != frame);
		bits = read_word(flags, frame);
		TEST((bits & (UINT64_C(1) << KPF_MMAP)) && entry == read_word(pm, offset));
		if (bits & (UINT64_C(1) << KPF_LRU)) {
			if (p >= START && p < START + COUNT)
				in_scope++;
			else
				outside++;
		}
	}
	TEST(in_scope == targets && outside == others);
}

static void sample(struct up_ring_client *ring, unsigned int seq, bool eligible)
{
	int rc = seq == 1 ? up_ring_resync(ring, &image) : up_ring_refresh(ring, &image);

	TEST(!rc && image.seq == seq && !image.pages[0] && image.pages[1] == COUNT);
	for (unsigned int i = 0; i < COUNT; i++) {
		uint16_t s = image.state[1][i];

		TEST((s & UP_MGLRU_PRESENT) && !(s & (UP_MGLRU_UNSUPPORTED | UP_MGLRU_SWAPPED)));
		TEST(!!(s & UP_MGLRU_ELIGIBLE) == eligible);
		TEST(up_ring_slot_since(ring, seq, UP_MGLRU_PAGES + i) == (eligible ? seq : 0));
	}
}

int main(int argc, char **argv)
{
	uint64_t start, elapsed;
	int pm, flags, fd, ringfd, err, marker;
	bool early, enabled;
	unsigned char *area, *spare, vec[TOTAL];
	struct up_ring_client *ring;
	struct stat st;

	TEST(argc == 2);
	early = !strcmp(argv[1], "regular-rejoin-close");
	enabled = strcmp(argv[1], "regular-rejoin-off") != 0;
	TEST(early || !enabled || !strcmp(argv[1], "regular-rejoin") ||
	     !strcmp(argv[1], "regular-rejoin-quiet"));
	pin(1);
	fd = open(CG "/cgroup.procs", O_WRONLY);
	TEST(fd >= 0 && write(fd, "0", 1) == 1 && !close(fd) && !stat(CG, &st));
	pm = open("/proc/self/pagemap", O_RDONLY);
	flags = open("/proc/kpageflags", O_RDONLY);
	marker = open("/dev/kmsg", O_WRONLY);
	fd = open("/mnt/pages.bin", O_RDONLY);
	TEST(fd >= 0 && pm >= 0 && flags >= 0 && marker >= 0);
	area = mmap(NULL, TOTAL * PAGE, PROT_READ, MAP_SHARED, fd, 0);
	TEST(area != MAP_FAILED && !madvise(area, TOTAL * PAGE, MADV_RANDOM));
	TEST(!mincore(area, TOTAL * PAGE, vec));
	for (unsigned int i = 0; i < READS; i++)
		TEST(!(vec[positions[i]] & 1));
	spare = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	TEST(spare != MAP_FAILED);
	ringfd = upager_file_ring(area + START * PAGE, COUNT, 0);
	TEST(ringfd >= 0 && !close(fd));
	ring = up_ring_attach(ringfd, &err);
	TEST(ring);

	/* Drain before the first read only. Leave the mixed batch pending. */
	pin(0);
	TEST(!madvise(spare, PAGE, MADV_COLD));
	for (unsigned int i = 0; i < READS; i++) {
		unsigned int p = positions[i];
		unsigned int off = p * PAGE;

		TEST(((volatile unsigned char *)area)[off] == 1 + (p * 13 + off / 251) % 251);
	}
	pin(1);
	check_flags(pm, flags, area, 0, 0);
	sample(ring, 1, false);
	settle();
	check_flags(pm, flags, area, 0, 0);

	/* Two immediately consecutive successful refreshes must coalesce.
	 * In the close case all ring references go away before insertion.
	 */
	start = now();
	sample(ring, 2, false);
	sample(ring, 3, false);
	if (early) {
		up_ring_close(ring);
		TEST(!close(ringfd));
	}
	elapsed = now() - start;
	TEST(elapsed < 40000000);
	TEST(dprintf(marker, "UP_REJOIN_TEST ready early=%u\n", (unsigned int)early) > 0);
	check_flags(pm, flags, area, 0, 0);
	settle();
	check_flags(pm, flags, area, enabled ? COUNT : 0, 0);
	if (!early) {
		sample(ring, 4, enabled);
		up_ring_close(ring);
		TEST(!close(ringfd));
	}
	/* A lost reference would also leave KPF_LRU clear. Check that the
	 * ordinary local drain can still insert every remaining page.
	 */
	pin(0);
	TEST(!madvise(spare, PAGE, MADV_COLD));
	pin(1);
	check_flags(pm, flags, area, COUNT, READS - COUNT);
	printf("REJOIN_FILE cgid=%" PRIu64 " first=16 count=8 outside=4 resync=0 refresh=2 "
	       "early=%u issue_ns=%" PRIu64 " lru=%u other_lru=0 stable=12 post_drain=12\n",
	       (uint64_t)st.st_ino, (unsigned int)early, elapsed, enabled ? COUNT : 0);
	return 0;
}
