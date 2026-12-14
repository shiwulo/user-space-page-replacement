// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include "batch-test.h"
#include <linux/upager_batch.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <dirent.h>
#include "upager_select_batch.h"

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

static int workload(int ready, int resume)
{
	prctl(PR_SET_NAME, "page-load");
	control(CG "cgroup.procs", "0");
	unsigned char *p = map_data(open("/dev/vdb", O_RDONLY));

	for (int phase = 0; phase <= PHASES; phase++) {
		for (unsigned i = 0; i < LEN; i++)
			if (p[i] != tag(i))
				return 1;
		if (phase == PHASES)
			break;
		check(!madvise(p, LEN, MADV_COLD) && resident(p, PAGES) == PAGES, "reset");
		signal_fd(ready);
		await_fd(resume);
	}
	return 0;
}

static int descriptor_count(void)
{
	DIR *dir = opendir("/proc/self/fd");
	int count = 0;

	check(dir != NULL, "fd list");
	while (readdir(dir))
		count++;
	closedir(dir);
	return count;
}

static int policy(int events, int requests)
{
	prctl(PR_SET_NAME, "page-policy");
	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	int cg = open(CG, O_DIRECTORY | O_RDONLY);
	int root = open("/sys/fs/cgroup", O_DIRECTORY | O_RDONLY);
	int disk = open("/dev/vdb", O_RDONLY);
	unsigned char *p = map_data(disk);
	struct up_batch_reply old[UP_PRE_WINDOWS] = {};
	unsigned long last = 0;

	check(ctl >= 0 && cg >= 0 && root >= 0, "bind fds");
	int ro = open("/sys/kernel/debug/upager_policy", O_RDONLY);
	check(ro >= 0 && ioctl(ro, UP_PRE_BIND, &cg) == -1 && errno == EPERM, "read only");
	close(ro);
	check(!mkdir("/sys/fs/cgroup/empty-test", 0755), "empty group");
	int empty = open("/sys/fs/cgroup/empty-test", O_RDONLY | O_DIRECTORY);
	check(empty >= 0, "empty fd");
	int before = descriptor_count();
	for (unsigned i = 0; i < 64; i++)
		check(ioctl(ctl, UP_PRE_BIND, &empty) == -1 && errno == EAGAIN, "empty bind");
	check(before == descriptor_count(), "descriptor count");
	close(empty);
	check(!rmdir("/sys/fs/cgroup/empty-test"), "remove empty group");
	check(ioctl(ctl, UP_PRE_BIND, &root) == -1 && errno == ENODEV, "root");
	check(ioctl(ctl, UP_PRE_BIND, &disk) == -1, "not a cgroup");
	for (int phase = 0; phase < PHASES; phase++) {
		struct up_batch_offer offers[UP_PRE_WINDOWS];
		struct up_batch_reply r[UP_PRE_WINDOWS] = {};
		unsigned char seen[PAGES] = {}, vec[PAGES];
		unsigned selected[1024], n = 0;
		struct up_pre_stats stats;

		await_fd(requests);
		int fd = ioctl(ctl, UP_PRE_BIND, &cg);
		check(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC), "bind");
		check(ioctl(ctl, UP_PRE_BIND, &cg) == -1 && errno == EBUSY, "busy ticket");
		check(read(fd, offers, sizeof(offers)) == sizeof(offers), "snapshot");
		if (phase)
			check(write(fd, old, sizeof(old)) == -1 && errno == ESTALE, "old selection");
		for (unsigned w = 0; w < UP_PRE_WINDOWS; w++) {
			struct up_batch_offer *q = &offers[w];
			uint64_t masks[UP_BATCH_WORDS];
			check(q->seq > last && q->count == 512 && q->limit == 256, "window");
			last = q->seq;
			r[w].seq = q->seq;
			check(!up_select_batch(q->flags, q->count, q->limit,
					       UP_POLICY_COLD_FIRST, 927351 + last, masks), "select");
			memcpy(r[w].mask, masks, sizeof(masks));
			for (unsigned j = 0; j < 512; j += 64) {
				struct up_pre_indices ix = { .window = w, .fd = disk, .seq = last, .start = j };

				check(!ioctl(fd, UP_PRE_INDICES, &ix) && ix.count == 64, "indices");
				for (unsigned k = 0; k < 64; k++) {
					uint64_t page = ix.index[k];

					check(page < PAGES && !seen[page], "unique offset");
					seen[page] = 1;
					if (masks[j / 64] & (UINT64_C(1) << k)) {
						check(n < 1024, "quota");
						selected[n++] = page;
					}
				}
			}
		}
		check(n == 1024 && write(fd, r, sizeof(r)) == sizeof(r), "submit");
		memcpy(old, r, sizeof(old));
		unsigned long scan = counter(CG "memory.stat", "pgscan");
		unsigned long steal = counter(CG "memory.stat", "pgsteal");
		unsigned long bg = counter("/proc/vmstat", "pgscan_kswapd");
		signal_fd(events);
		await_fd(requests);
		check(!ioctl(fd, UP_PRE_STATS, &stats), "stats");
		scan = counter(CG "memory.stat", "pgscan") - scan;
		steal = counter(CG "memory.stat", "pgsteal") - steal;
		bg = counter("/proc/vmstat", "pgscan_kswapd") - bg;
		unsigned absent = PAGES - resident(p, PAGES), matched = 0;
		check(!mincore(p, LEN, vec) && stats.taken <= n, "mincore");
		for (unsigned i = 0; i < stats.taken; i++)
			matched += !(vec[selected[i]] & 1);
		printf("SERVICE phase=%d seq=%lu selected=%u taken=%u queued=%u pre=%u "
		       "scan=%lu steal=%lu absent=%u matched=%u bg=%lu fallback=%llu\n",
		       phase, last, n, stats.taken, stats.queued, stats.reclaimed,
		       scan, steal, absent, matched, bg, stats.fallback);
		fflush(stdout);
		check(stats.selected == n && stats.taken + stats.queued == n &&
		      stats.taken == stats.isolated && stats.taken == stats.direct &&
		      stats.direct == stats.reclaimed && stats.reclaimed == steal &&
		      scan == steal && steal >= 512 && steal == matched && steal == absent &&
		      !stats.dropped && !stats.kswapd && !stats.fallback && !bg, "accounting");
		check(!close(fd), "retire");
		signal_fd(events);
	}
	return 0;
}

int main(void)
{
	int ready[2], resume[2], events[2], requests[2];

	check(!pipe(ready) && !pipe(resume), "load pipes");
	pid_t load = fork();
	check(load >= 0, "load");
	if (!load) {
		close(ready[0]);
		close(resume[1]);
		_exit(workload(ready[1], resume[0]));
	}
	close(ready[1]);
	close(resume[0]);
	check(!pipe(events) && !pipe(requests), "policy pipes");
	pid_t daemon = fork();
	check(daemon >= 0, "policy");
	if (!daemon) {
		close(ready[0]);
		close(resume[1]);
		close(events[0]);
		close(requests[1]);
		_exit(policy(events[1], requests[0]));
	}
	close(events[1]);
	close(requests[0]);
	for (int i = 0; i < PHASES; i++) {
		await_fd(ready[0]);
		unsigned long bytes = counter(CG "memory.stat", "file");
		for (int retry = 0; bytes != LEN && retry < 60; retry++) {
			usleep(50000);
			bytes = counter(CG "memory.stat", "file");
		}
		printf("READY phase=%d bytes=%lu\n", i, bytes);
		fflush(stdout);
		check(bytes == LEN, "charge");
		signal_fd(requests[1]);
		await_fd(events[0]);
		control(CG "memory.max", "31457280");
		control(CG "memory.max", "max");
		signal_fd(requests[1]);
		await_fd(events[0]);
		signal_fd(resume[1]);
	}
	check(join(daemon) && join(load) && !counter(CG "memory.events", "oom_kill"), "join");
	puts("SERVICE_COMPLETE data_ok=1 oom=0");
	return 0;
}
