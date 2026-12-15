// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include "policy-load.h"
#include <linux/upager_batch.h>
#include <sys/ioctl.h>
#include <time.h>
#include <sys/eventfd.h>

static unsigned char bits[PAGES / 8];

static void read_hot(int fd, int stripe)
{
	check(read(fd, bits, sizeof(bits)) == sizeof(bits), "access events");
	for (unsigned i = 0; i < sizeof(bits); i++)
		check(bits[i] == (0x11 << stripe), "read set");
}

static void publish_hot(void)
{
	int out = open("/next-history", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);

	check(out >= 0 && write(out, bits, sizeof(bits)) == sizeof(bits) && !close(out) &&
	      !rename("/next-history", "/history"), "publish bitmap");
}

static void absent_ids(unsigned char *p, unsigned phase)
{
	unsigned char vec[PAGES];

	check(!mincore(p, LEN, vec), "presence");
	for (unsigned i = 0; i < PAGES; i += 512) {
		printf("COLD phase=%u start=%u absent=", phase, i);
		for (unsigned j = i; j < i + 512; j++)
			putchar((vec[j] & 1) ? '0' : '1');
		putchar('\n');
	}
}

static uint64_t stamp(void)
{
	struct timespec ts;

	check(!clock_gettime(CLOCK_MONOTONIC, &ts), "clock");
	return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* Observe complete reports. A ticket may already have retired when
 * sampled, so replay must independently confirm both consumptions.
 */
static unsigned current_pair(void)
{
	FILE *f = fopen("/policy.log", "r");
	char line[2304];
	unsigned n = 0, consecutive = 0, retired = 0;
	int same = 0;

	check(f != NULL, "reports");
	while (fgets(line, sizeof(line), f)) {
		if (!strchr(line, '\n'))
			break;
		if (!strncmp(line, "COLD seq=", 9)) {
			char *p = strstr(line, " bitmap=");

			if (p) {
				p += 8;
				same = strspn(p, bits[0] == 0x11 ? "1" : "2") == 2048;
			}
		} else if (!strncmp(line, "STAGED ", 7)) {
			n++;
			consecutive = same ? consecutive + 1 : 0;
			same = 0;
		} else if (!strncmp(line, "RETIRED ", 8)) {
			retired++;
		}
	}
	check(!ferror(f) && !fclose(f), "read reports");
	return consecutive >= 2 && n == retired + 2 ? n : 0;
}

static unsigned stages(void)
{
	FILE *f = fopen("/policy.log", "r");
	char line[256];
	unsigned n = 0;

	check(f != NULL, "log");
	while (fgets(line, sizeof(line), f))
		if (!strncmp(line, "STAGED ", 7) && strchr(line, '\n'))
			n++;
	fclose(f);
	return n;
}

int main(int argc, char **argv)
{
	int ready[2], resume[2], ctl = -1;
	__u64 start = 0, end;

	check(argc == 2 && !pipe2(ready, O_CLOEXEC) && !pipe2(resume, O_CLOEXEC), "pipes");
	int cycle = !strncmp(argv[1], "cycle-", 6);
	int phases = cycle ? 12 : PHASES;
	int ahead = cycle || !strncmp(argv[1], "ahead-", 6);
	int lead = ahead || !strncmp(argv[1], "lead-", 5);
	int wake = lead || !strncmp(argv[1], "wake-", 5);
	int rush = wake || !strncmp(argv[1], "rush-", 5);
	int watch = !strncmp(argv[1], "watch-", 6);
	int timed = watch || !strncmp(argv[1], "timer-", 6);
	int rotate = rush || timed || !strncmp(argv[1], "live-", 5);
	int dual = rotate || !strncmp(argv[1], "dual-", 5);
	const char *kind = argv[1] + (timed || ahead ? 6 : dual ? 5 : 0);
	int stripe = !strcmp(kind, "even") ? 0 : !strcmp(kind, "odd") ? 1 : -1;
	int stall = !strcmp(argv[1], "stream-stall");
	int stream = stall || !strcmp(argv[1], "stream");
	pid_t load = fork();
	check(load >= 0, "load");
	if (!load) {
		close(ready[0]);
		close(resume[1]);
		_exit(traced_workload(ready[1], resume[0], stripe, rotate, ahead, phases));
	}
	close(ready[1]);
	close(resume[0]);
	int log = open("/policy.log", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	check(log >= 0, "log");
	unsigned char *p = map_data(open("/dev/vdb", O_RDONLY | O_CLOEXEC));
	unsigned long anon = counter("/proc/vmstat", "pgsteal_anon");
	unsigned long bg = counter("/proc/vmstat", "pgscan_kswapd");
	if (stream) {
		ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
		check(ctl >= 0 && !ioctl(ctl, UP_PRE_FILE_BUSY, &start), "busy start");
		await_fd(ready[0]);
		check(resident(p, PAGES) == PAGES, "initial load");
	}
	if (stripe >= 0) {
		read_hot(ready[0], stripe);
		publish_hot();
	}
	int notify = wake ? eventfd(0, EFD_NONBLOCK) : -1;
	char arg[24];

	check(!wake || notify >= 0, "notify");
	snprintf(arg, sizeof(arg), "%d", notify);
	pid_t daemon = fork();
	check(daemon >= 0, "policy");
	if (!daemon) {
		check(dup2(log, 1) == 1, "stdout");
		if (stripe >= 0) {
			execl("/bin/upager-policyd", "upager-policyd", "--cgroup", CG, "--policy",
			      "skip-hot", "--mapping", "/dev/vdb", (watch || rush) ? "--watch-bitmap" : rotate ? "--live-bitmap" : "--bitmap",
			      "/history", dual ? "--prefetch" : NULL, wake ? "--eventfd" : NULL, arg, NULL);
			_exit(127);
		}
		execl("/bin/upager-policyd", "upager-policyd", "--cgroup", CG,
		      "--policy", stream ? "random" : argv[1], stream ? "--prefetch" : NULL, NULL);
		_exit(127);
	}
	close(log);
	for (int i = 0; i < phases; i++) {
		uint64_t begin = 0, sync = 0, published = 0;

		if (i && stripe >= 0) {
			read_hot(ready[0], rotate ? (stripe + i) % 2 : stripe);
			if (timed)
				sync = stamp();
			if (lead) {
				publish_hot();
				check(!eventfd_write(notify, 1), "early notification");
				published = stamp();
			}
			if (rotate && !timed && !rush) {
				begin = stamp();
				publish_hot();
			}
		}
		if (i || !stream)
			await_fd(ready[0]);
		for (int j = 0; j < 60 && counter(CG "memory.stat", "file") != LEN; j++)
			usleep(50000);
		check(counter(CG "memory.stat", "file") == LEN, "charge");
		unsigned goal = !i ? 2 : (stream || rush ? 0 : stages() + (rotate ? 3 : dual ? 2 : 1));
		unsigned gen = 0;

		if (timed && i) {
			begin = stamp();
			publish_hot();
			goal = 2;
			for (int j = 0; j < 400 && !(gen = current_pair()); j++)
				usleep(10000);
			printf("COLD update=%d generation=%u duration_ns=%llu sync_ns=%llu\n",
			       i, gen, (unsigned long long)(stamp() - begin), (unsigned long long)(begin - sync));
		} else {
			for (int j = 0; goal && j < 400 && stages() < goal; j++)
				usleep(10000);
			gen = (stream || rush) && i ? 0 : stages();
		}
		check(gen >= goal && resident(p, PAGES) == PAGES, "idle refresh");
		if (stream) {
			printf("COLD phase=%d active=%lu inactive=%lu anon=%lu refill=%lu\n", i,
			       counter(CG "memory.stat", "active_file"), counter(CG "memory.stat", "inactive_file"),
			       counter(CG "memory.stat", "anon"), counter(CG "memory.stat", "pgrefill"));
			fflush(stdout);
		}
		if (stall && !i) {
			int status;

			check(!kill(daemon, SIGSTOP) && waitpid(daemon, &status, WUNTRACED) == daemon &&
			      WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP, "pause");
			check(gen == 2 && stages() == 2, "paused generation");
			puts("PAUSED after=2");
		}
		if (rush && i) {
			if (!lead) {
				publish_hot();
				if (wake)
					check(!eventfd_write(notify, 1), "wake policy");
			}
			begin = stamp();
		}
		control(CG "memory.max", stream ? "29360128" : "31457280");
		if (lead && i)
			printf("COLD pressure=%d elapsed_ns=%llu lead_ns=%llu\n", i,
			       (unsigned long long)(stamp() - begin), (unsigned long long)(begin - published));
		else if (rush && i)
			printf("COLD pressure=%d elapsed_ns=%llu\n", i, (unsigned long long)(stamp() - begin));
		control(CG "memory.max", "max");
		unsigned absent = PAGES - resident(p, PAGES);
		if (stripe >= 0)
			absent_ids(p, i);
		printf("WAVE phase=%d generation=%u absent=%u\n", i, gen, absent);
		fflush(stdout);
		if (i + 1 == phases)
			check(!kill(daemon, SIGTERM) && (!stall || !kill(daemon, SIGCONT)) &&
			      join(daemon), "stop");
		signal_fd(resume[1]);
	}
	check(join(load) && !counter(CG "memory.events", "oom_kill"), "load exit");
	FILE *f = fopen("/policy.log", "r");
	char line[256];
	check(f != NULL, "log");
	while (fgets(line, sizeof(line), f))
		fputs(line, stdout);
	fclose(f);
	if (stream) {
		check(!ioctl(ctl, UP_PRE_FILE_BUSY, &end) && end >= start, "busy end");
		close(ctl);
		printf("CONTENTION file_busy=%llu\n", end - start);
		printf("DIRECT scan=%lu steal=%lu anon=%lu out=%lu refill=%lu\n",
		       counter(CG "memory.stat", "pgscan_direct"),
		       counter(CG "memory.stat", "pgsteal_direct"),
		       counter("/proc/vmstat", "pgsteal_anon") - anon,
		       counter(CG "memory.stat", "pswpout"), counter(CG "memory.stat", "pgrefill"));
	}
	printf("POLICY scan=%lu steal=%lu bg=%lu data_ok=1 oom=0\n",
	       counter(CG "memory.stat", "pgscan"), counter(CG "memory.stat", "pgsteal"),
	       counter("/proc/vmstat", "pgscan_kswapd") - bg);
	return 0;
}
