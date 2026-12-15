// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include "policy-load.h"
#include <linux/upager_batch.h>
#include <sys/ioctl.h>
#include <sched.h>
#include "upager_select_batch.h"

static unsigned selected[4096], follow[4096];
static int fraction = -1;

static int nominate(int disk, int empty, int parity)
{
	struct up_batch_offer offers[UP_BG_WINDOWS];
	struct up_batch_reply r[2 * UP_BG_WINDOWS] = {};
	unsigned char seen[PAGES] = {};
	unsigned n = 0, approved = 0;
	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR);
	int cg = open(CG, O_DIRECTORY | O_RDONLY);
	int fd = ioctl(ctl, fraction < 0 ? UP_PRE_BIND_AGE_FILE : UP_PRE_BIND_CHAIN, &cg);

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
		r[w].seq = r[w + UP_BG_WINDOWS].seq = q->seq;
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
					if (fraction == 2 || (fraction == 1 && !(n & 1))) {
						r[UP_BG_WINDOWS + w].mask[j / 64] |= UINT64_C(1) << k;
						follow[approved++] = page;
					}
					selected[n++] = page;
				}
			}
		}
	}
	ssize_t bytes = fraction < 0 ? sizeof(r) / 2 : sizeof(r);
	if (fraction >= 0) {
		struct up_pre_chain result;
		struct up_batch_reply *q = &r[UP_BG_WINDOWS];
		uint64_t prior = q->mask[0];

		check(approved == (unsigned)fraction * 2048, "authorized");
		check(write(fd, r, bytes / 2) == -1 && errno == EMSGSIZE, "short");
		q->seq--;
		check(write(fd, r, bytes) == -1 && errno == ESTALE, "stale second");
		q->seq++;
		q->mask[0] = ~r[0].mask[0];
		check(q->mask[0] && write(fd, r, bytes) == -1 && errno == EINVAL, "outside");
		q->mask[0] = prior;
		check(ioctl(fd, UP_PRE_CHAIN, &result) == -1 && errno == EAGAIN, "early stats");
	}
	check(parity >= 0 ? n > 2048 : n == (empty ? 0 : 4096), "quota");
	if (fraction == 2) {
		int start[2], status;

		check(!pipe(start), "writer gate");
		pid_t child = fork();
		check(child >= 0, "writer");
		if (!child) {
			close(start[1]);
			await_fd(start[0]);
			ssize_t rc = write(fd, r, bytes);
			_exit(rc == bytes ? 0 : rc == -1 && errno == ESTALE ? 1 : 2);
		}
		close(start[0]);
		signal_fd(start[1]);
		close(start[1]);
		ssize_t rc = write(fd, r, bytes);
		check(rc == bytes || (rc == -1 && errno == ESTALE), "parent write");
		check(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
		      WEXITSTATUS(status) == (rc == bytes), "exactly one commit");
	} else {
		check(write(fd, r, bytes) == bytes, "submit");
	}
	if (fraction >= 0)
		check(ioctl(fd, UP_PRE_NEXT) == -1 && errno == EBUSY, "no standby");
	return fd;
}

static pid_t start_policy(int paired)
{
	int log = open("/aging.log", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);

	check(log >= 0, "log");
	pid_t pid = fork();
	check(pid >= 0, "daemon");
	if (!pid) {
		check(dup2(log, 1) == 1, "stdout");
		execl("/bin/upager-policyd", "upager-policyd", "--cgroup", CG,
		      "--policy", "random", "--age-file", paired ? "--follow-half" : NULL, NULL);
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
	int expire = !strcmp(argv[1], "hot-expire");
	int fault = !strcmp(argv[1], "hot-fault");
	if (expire || fault || !strcmp(argv[1], "hot-chain"))
		fraction = 2;
	else if (!strcmp(argv[1], "hot-half"))
		fraction = 1;
	else if (!strcmp(argv[1], "hot-zero"))
		fraction = 0;
	int parity = !strcmp(argv[1], "hot-even") ? 0 : !strcmp(argv[1], "hot-odd") ? 1 : -1;
	int paired = !strcmp(argv[1], "hot-paired");
	pid_t daemon = paired || !strcmp(argv[1], "hot-daemon") ? start_policy(paired) : -1;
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
	struct up_pre_chain result = {};
	unsigned aged = 0, matched = 0;
	if (fd >= 0) {
		if (fault)
			check(ioctl(fd, UP_PRE_RETIRE, NULL) == -1 && errno == EFAULT, "copy fault");
		if (fault || expire)
			usleep(2200000);
		check(!ioctl(fd, UP_PRE_RETIRE, &b) && !ioctl(fd, UP_PRE_AGED, &aged), "retire");
		if (fraction >= 0)
			check(!ioctl(fd, UP_PRE_CHAIN, &result), "second stats");
		check(!close(fd) && b.direct == b.taken && !b.kswapd && !b.reclaimed &&
		      b.taken <= 4096 && (expire || !b.dropped), "stats");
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
	if (fraction >= 0) {
		struct up_pre_stats *q = &result.second;
		unsigned prefix = 0;

		check(q->taken <= 4096 && q->taken == q->direct && !q->kswapd && (expire || !q->dropped),
		      "second bounds");
		for (unsigned i = 0; i < q->taken; i++)
			prefix += !(vec[follow[i]] & 1);
		if (fault || expire)
			printf("EXPIRED first=%u second=%u fault=%d\n", b.dropped, q->dropped, fault);
		printf("CHAIN approved=%u cancelled=%u forwarded=%u taken=%u queued=%u "
		       "isolated=%u reclaimed=%u prefix=%u fallback=%llu scan=%lu\n",
		       result.authorized, result.cancelled, q->selected, q->taken, q->queued,
		       q->isolated, q->reclaimed, prefix, q->fallback,
		       counter(CG "memory.stat", "pgscan_direct"));
	}
	signal_fd(resume[1]);
	check(join(child) && !counter(CG "memory.events", "oom_kill"), "readback");
	puts("HOT_COMPLETE data_ok=1 oom=0");
	return 0;
}
