// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include "policy-load.h"
#include <linux/upager_batch.h>
#include <sys/ioctl.h>
#include "upager_select_batch.h"

static unsigned offsets[2][1024];
static unsigned char used[PAGES];
static uint64_t last;

static void submit(int fd, int disk, unsigned slot)
{
	struct up_batch_offer q[UP_PRE_WINDOWS];
	struct up_batch_reply r[UP_PRE_WINDOWS] = {};
	unsigned n = 0;
	unsigned char seen[PAGES] = {};

	check(read(fd, q, sizeof(q)) == sizeof(q), "snapshot");
	for (unsigned w = 0; w < UP_PRE_WINDOWS; w++) {
		uint64_t masks[UP_BATCH_WORDS];

		check(q[w].seq > last && q[w].count == 512 && q[w].limit == 256, "window");
		r[w].seq = last = q[w].seq;
		check(!up_select_batch(q[w].flags, 512, 256, UP_POLICY_RANDOM, last, masks), "rank");
		memcpy(r[w].mask, masks, sizeof(masks));
		for (unsigned j = 0; j < 512; j += 64) {
			struct up_pre_indices ix = { .window = w, .fd = disk, .seq = last, .start = j };

			check(!ioctl(fd, UP_PRE_INDICES, &ix) && ix.count == 64, "indices");
			for (unsigned k = 0; k < 64; k++) {
				uint64_t page = ix.index[k];

				check(page < PAGES && !seen[page] && !used[page], "overlap");
				seen[page] = 1;
				if (masks[j / 64] & (UINT64_C(1) << k)) {
					check(n < 1024, "quota");
					offsets[slot][n++] = page;
					used[page] = 1;
				}
			}
		}
	}
	check(n == 1024 && write(fd, r, sizeof(r)) == sizeof(r), "commit");
}

static unsigned finish(int fd, unsigned slot, const unsigned char *vec, unsigned expired)
{
	struct up_pre_stats b;

	check(!ioctl(fd, UP_PRE_RETIRE, &b), "retire");
	check(b.selected == 1024 && b.taken + b.queued + b.dropped == 1024 &&
	      b.dropped == expired && b.taken == b.direct && !b.kswapd && !b.fallback &&
	      b.taken == b.isolated && b.taken == b.reclaimed, "stats");
	for (unsigned i = 0; i < 1024; i++)
		check(!(vec[offsets[slot][i]] & 1) == (i < b.taken), "prefix");
	check(!close(fd), "close");
	return b.taken;
}

static void pin(unsigned cpu)
{
	cpu_set_t cpus;

	CPU_ZERO(&cpus);
	CPU_SET(cpu, &cpus);
	check(!sched_setaffinity(0, sizeof(cpus), &cpus), "pin");
}

static unsigned contend(int ctl, int fd, unsigned char *p, int phase, int hint)
{
	int sync[2];
	__u64 before, after;
	struct up_pre_stats b;
	unsigned *done = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
			      MAP_SHARED | MAP_ANONYMOUS, -1, 0);

	check(done != MAP_FAILED && !pipe(sync), "observer");
	pin(0);
	pid_t child = fork();
	check(child >= 0, "reader");
	if (!child) {
		close(sync[0]);
		pin(1);
		alarm(3);
		for (unsigned i = 0; !__atomic_load_n(done, __ATOMIC_ACQUIRE); i++) {
			if (hint)
				check(!ioctl(fd, UP_PRE_REMAINING, &b.queued) && b.queued <= 1024, "hint");
			else
				check(!ioctl(fd, UP_PRE_STATS, &b), "poll stats");
			if (i == 100)
				signal_fd(sync[1]);
		}
		_exit(0);
	}
	close(sync[1]);
	await_fd(sync[0]);
	close(sync[0]);
	check(!ioctl(ctl, UP_PRE_FILE_BUSY, &before), "before");
	control(CG "memory.max", "31457280");
	control(CG "memory.max", "max");
	__atomic_store_n(done, 1, __ATOMIC_RELEASE);
	check(join(child) && !munmap(done, PAGE), "observer exit");
	check(!ioctl(ctl, UP_PRE_FILE_BUSY, &after) && after >= before, "after");
	check(!ioctl(fd, UP_PRE_RETIRE, &b) && !close(fd), "retire busy");
	unsigned absent = PAGES - resident(p, PAGES);
	printf("BUSY phase=%d misses=%llu taken=%u isolated=%u reclaimed=%u fallback=%llu absent=%u\n",
	       phase, after - before, b.taken, b.isolated, b.reclaimed, b.fallback, absent);
	check(!b.dropped && b.selected == 1024 && b.taken + b.queued == 1024 &&
	      b.taken == b.direct && b.reclaimed <= absent, "busy totals");
	return absent;
}

int main(int argc, char **argv)
{
	int ready[2], resume[2];
	int hint = argc == 2 && !strcmp(argv[1], "hint");
	int busy = hint || (argc == 2 && !strcmp(argv[1], "busy"));

	check(!pipe(ready) && !pipe(resume), "pipes");
	pid_t load = fork();
	check(load >= 0, "fork");
	if (!load) {
		close(ready[0]);
		close(resume[1]);
		_exit(workload(ready[1], resume[0]));
	}
	close(ready[1]);
	close(resume[0]);
	int disk = open("/dev/vdb", O_RDONLY);
	unsigned char *p = map_data(disk);
	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR);
	int cg = open(CG, O_DIRECTORY | O_RDONLY);
	unsigned long total = 0;

	for (int phase = 0; phase < PHASES; phase++) {
		unsigned char vec[PAGES];

		await_fd(ready[0]);
		for (int j = 0; j < 60 && counter(CG "memory.stat", "file") != LEN; j++)
			usleep(50000);
		check(counter(CG "memory.stat", "file") == LEN, "charge");
		memset(used, 0, sizeof(used));
		int a = ioctl(ctl, UP_PRE_BIND, &cg);
		check(a >= 0 && ioctl(a, UP_PRE_NEXT) == -1 && errno == EBUSY, "early");
		submit(a, disk, 0);
		if (busy) {
			total += contend(ctl, a, p, phase, hint);
			signal_fd(resume[1]);
			continue;
		}
		int tmp = ioctl(a, UP_PRE_NEXT);
		check(tmp >= 0 && !close(tmp), "discard");
		if (phase == 2)
			usleep(2200000);
		int b = ioctl(a, UP_PRE_NEXT);
		check(b >= 0 && (fcntl(b, F_GETFD) & FD_CLOEXEC), "next");
		check(ioctl(a, UP_PRE_NEXT) == -1 && errno == EBUSY, "third");
		if (phase == 1)
			check(!close(a), "promote before commit");
		submit(b, disk, 1);
		control(CG "memory.max", phase ? "31457280" : "29360128");
		control(CG "memory.max", "max");
		check(!mincore(p, LEN, vec), "mincore");
		if (phase != 1)
			check(ioctl(b, UP_PRE_NEXT) == -1 && errno == EBUSY, "old still open");
		unsigned first = phase == 1 ? 0 : finish(a, 0, vec, phase == 2 ? 1024 : 0);
		unsigned second = finish(b, 1, vec, 0);
		unsigned absent = PAGES - resident(p, PAGES);
		total += absent;
		printf("HANDOFF phase=%d first=%u second=%u absent=%u\n", phase, first, second, absent);
		fflush(stdout);
		check(first == (phase ? 0 : 1024) && second && first + second == absent, "handoff");
		signal_fd(resume[1]);
	}
	check(join(load) && !counter(CG "memory.events", "oom_kill"), "readback");
	printf("HANDOFF_COMPLETE total=%lu scan=%lu steal=%lu direct_scan=%lu direct_steal=%lu\n",
	       total, counter(CG "memory.stat", "pgscan"), counter(CG "memory.stat", "pgsteal"),
	       counter(CG "memory.stat", "pgscan_direct"), counter(CG "memory.stat", "pgsteal_direct"));
	return 0;
}
