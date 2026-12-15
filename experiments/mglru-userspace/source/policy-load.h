// SPDX-License-Identifier: GPL-2.0
#ifndef UP_POLICY_LOAD_H
#define UP_POLICY_LOAD_H
#include "batch-test.h"
#include <sys/prctl.h>
#include <sched.h>

enum { PHASES = 3, PAGES = 8192, LEN = PAGES * PAGE };

static void control(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY);
	ssize_t n = strlen(value);

	check(fd >= 0 && write(fd, value, n) == n, path);
	close(fd);
}

static unsigned char *map_data(int fd)
{
	unsigned char *p = mmap(NULL, LEN, PROT_READ, MAP_SHARED, fd, 0);

	check(p != MAP_FAILED && !madvise(p, LEN, MADV_RANDOM), "disk map");
	return p;
}

static inline int report_hot(unsigned char *p, int ready, unsigned first)
{
	unsigned char bits[PAGES / 8] = {};

	for (unsigned i = first; i < PAGES; i += 4) {
		if (((volatile unsigned char *)p)[i * PAGE] != tag(i * PAGE))
			return 1;
		bits[i / 8] |= 1u << (i % 8);
	}
	check(write(ready, bits, sizeof(bits)) == sizeof(bits), "access bitmap");
	return 0;
}

static inline int traced_workload(int ready, int resume, int stripe, int rotate, int ahead, int phases)
{
	prctl(PR_SET_NAME, "page-load");
	unsigned char *p = map_data(open("/dev/vdb", O_RDONLY));
	cpu_set_t cpus;

	CPU_ZERO(&cpus);
	CPU_SET(1, &cpus);
	check(!sched_setaffinity(0, sizeof(cpus), &cpus), "load CPU");
	/* Fault the mincore result buffer before entering the measured group. */
	(void)resident(p, PAGES);
	control(CG "cgroup.procs", "0");

	for (int phase = 0; phase <= phases; phase++) {
		int early = ahead && phase && phase < phases && stripe >= 0;
		unsigned first = rotate ? (stripe + phase) % 2 : stripe;

		if (early && report_hot(p, ready, first))
			return 1;
		for (unsigned i = 0; i < LEN; i++)
			if (p[i] != tag(i))
				return 1;
		if (phase == phases)
			break;
		if (!early && stripe >= 0 && report_hot(p, ready, first))
			return 1;
		check(!madvise(p, LEN, MADV_COLD) && resident(p, PAGES) == PAGES, "reset");
		signal_fd(ready);
		await_fd(resume);
	}
	return 0;
}

static inline int workload(int ready, int resume)
{
	return traced_workload(ready, resume, -1, 0, 0, PHASES);
}
#endif
