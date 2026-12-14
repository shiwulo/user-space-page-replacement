// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include "policy-load.h"
#include <linux/upager_batch.h>
#include <sys/ioctl.h>
#include <sched.h>
#include "upager_select_batch.h"

static unsigned selected[4096];

static int nominate(int disk, int empty, int parity)
{
	struct up_batch_offer offers[UP_BG_WINDOWS];
	struct up_batch_reply r[UP_BG_WINDOWS] = {};
	unsigned char seen[PAGES] = {};
	unsigned n = 0;
	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR);
	int cg = open(CG, O_DIRECTORY | O_RDONLY);
	int fd = ioctl(ctl, UP_PRE_BIND_AGE_FILE, &cg);

	check(fd >= 0 && read(fd, offers, sizeof(offers)) == sizeof(offers), "age snapshot");
	close(ctl);
	close(cg);
	for (unsigned w = 0; w < UP_BG_WINDOWS; w++) {
		struct up_batch_offer *q = &offers[w];
		uint64_t masks[UP_BATCH_WORDS];

		check(q->count == 512 && q->limit == 256, "window");
		for (unsigned i = 0; i < q->count; i++)
			check((q->flags[i] & (UP_BATCH_FILE | UP_BATCH_ACTIVE | UP_BATCH_DIRTY)) ==
			      (UP_BATCH_FILE | UP_BATCH_ACTIVE), "class");
		r[w].seq = q->seq;
		check(!up_select_batch(q->flags, q->count, empty ? 0 : q->limit,
				       UP_POLICY_RANDOM, 927351 + q->seq, masks), "select");
		unsigned base = n;
		for (unsigned j = 0; j < 512; j += 64) {
			struct up_pre_indices ix = { .window = w, .fd = disk, .seq = q->seq, .start = j };

			check(!ioctl(fd, UP_PRE_INDICES, &ix) && ix.count == 64, "indices");
			for (unsigned k = 0; k < 64; k++) {
				uint64_t page = ix.index[k];

				check(page < PAGES && !seen[page], "unique");
				seen[page] = 1;
				if (parity >= 0 ? (page % 2 == (unsigned)parity && n - base < q->limit) :
				    !!(masks[j / 64] & (UINT64_C(1) << k))) {
					r[w].mask[j / 64] |= UINT64_C(1) << k;
					check(n < 4096, "quota");
					selected[n++] = page;
				}
			}
		}
	}
	check((parity >= 0 ? n > 2048 : n == (empty ? 0 : 4096)) && write(fd, r, sizeof(r)) == sizeof(r), "submit");
	return fd;
}

static pid_t start_policy(void)
{
	int log = open("/aging.log", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);

	check(log >= 0, "log");
	pid_t pid = fork();
	check(pid >= 0, "daemon");
	if (!pid) {
		check(dup2(log, 1) == 1, "stdout");
		execl("/bin/upager-policyd", "upager-policyd", "--cgroup", CG,
		      "--policy", "random", "--age-file", NULL);
		_exit(127);
	}
	close(log);
	for (int i = 0; i < 300; i++) {
		FILE *f = fopen("/aging.log", "r");
		char line[256];

		check(f != NULL, "log");
		int ready = fgets(line, sizeof(line), f) && !strncmp(line, "STAGED ", 7);
		fclose(f);
		if (ready)
			return pid;
		usleep(10000);
	}
	check(0, "daemon readiness");
	return -1;
}

int main(int argc, char **argv)
{
	int ready[2], resume[2];
	int disk = open("/dev/vdb", O_RDONLY | O_CLOEXEC);
	unsigned char *p = map_data(disk);

	check(argc == 2 && !pipe2(ready, O_CLOEXEC) && !pipe2(resume, O_CLOEXEC), "pipes");
	pid_t child = fork();
	check(child >= 0, "fork");
	if (!child) {
		close(ready[0]);
		close(resume[1]);
		cpu_set_t cpus;
		CPU_ZERO(&cpus);
		CPU_SET(1, &cpus);
		check(!sched_setaffinity(0, sizeof(cpus), &cpus), "pin");
		unsigned char *scratch = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
					      MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
		check(scratch != MAP_FAILED, "scratch");
		*scratch = 1;
		control(CG "cgroup.procs", "0");
		unsigned char c;
		for (unsigned i = 0; i < LEN; i++)
			if (p[i] != tag(i))
				_exit(3);
		check(!madvise(p, LEN, MADV_COLD), "cold");
		for (int pass = 0; pass < 3; pass++)
			for (unsigned i = 0; i < LEN; i += PAGE)
				check(pread(disk, &c, 1, i) == 1 && c == tag(i), "warm");
		/* Flush this CPU's pending activation batch without cooling vdb. */
		check(!madvise(scratch, PAGE, MADV_COLD), "drain");
		signal_fd(ready[1]);
		await_fd(resume[0]);
		for (unsigned i = 0; i < LEN; i++)
			if (p[i] != tag(i))
				_exit(4);
		_exit(0);
	}
	close(ready[1]);
	close(resume[0]);
	await_fd(ready[0]);
	for (int i = 0; i < 60 && counter(CG "memory.stat", "active_file") != LEN; i++)
		usleep(50000);
	printf("HOT active=%lu inactive=%lu resident=%u\n", counter(CG "memory.stat", "active_file"),
	       counter(CG "memory.stat", "inactive_file"), resident(p, PAGES));
	fflush(stdout);
	unsigned long bg = counter("/proc/vmstat", "pgscan_kswapd");
	unsigned long anon = counter("/proc/vmstat", "pgsteal_anon");
	int parity = !strcmp(argv[1], "hot-even") ? 0 : !strcmp(argv[1], "hot-odd") ? 1 : -1;
	pid_t daemon = !strcmp(argv[1], "hot-daemon") ? start_policy() : -1;
	int fd = daemon > 0 || !strcmp(argv[1], "hot-native") ? -1 :
		 nominate(disk, !strcmp(argv[1], "hot-empty"), parity);
	control(CG "memory.max", "33030144");
	control(CG "memory.max", "max");
	if (daemon > 0) {
		check(!kill(daemon, SIGTERM) && join(daemon), "daemon stop");
		FILE *f = fopen("/aging.log", "r");
		char line[256];

		check(f != NULL, "log");
		while (fgets(line, sizeof(line), f))
			fputs(line, stdout);
		fclose(f);
	}
	struct up_pre_stats b = {};
	unsigned aged = 0, matched = 0;
	if (fd >= 0) {
		check(!ioctl(fd, UP_PRE_RETIRE, &b) && !ioctl(fd, UP_PRE_AGED, &aged), "retire");
		check(!close(fd) && b.direct == b.taken && !b.kswapd && !b.reclaimed &&
		      b.taken <= 4096 && !b.dropped, "stats");
	}
	unsigned char vec[PAGES];
	check(!mincore(p, LEN, vec), "mincore");
	for (unsigned i = 0; i < b.taken; i++)
		matched += !(vec[selected[i]] & 1);
	unsigned odd = 0;
	for (unsigned i = 1; i < PAGES; i += 2)
		odd += !(vec[i] & 1);
	printf("AGED selected=%u taken=%u isolated=%u aged=%u queued=%u fallback=%llu "
	       "refill=%lu deact=%lu steal=%lu direct=%lu absent=%u matched=%u odd=%u anon=%lu bg=%lu\n",
	       b.selected, b.taken, b.isolated, aged, b.queued, b.fallback,
	       counter(CG "memory.stat", "pgrefill"), counter(CG "memory.stat", "pgdeactivate"),
	       counter(CG "memory.stat", "pgsteal"), counter(CG "memory.stat", "pgsteal_direct"),
	       PAGES - resident(p, PAGES), matched, odd, counter("/proc/vmstat", "pgsteal_anon") - anon,
	       counter("/proc/vmstat", "pgscan_kswapd") - bg);
	signal_fd(resume[1]);
	check(join(child) && !counter(CG "memory.events", "oom_kill"), "readback");
	puts("HOT_COMPLETE data_ok=1 oom=0");
	return 0;
}
