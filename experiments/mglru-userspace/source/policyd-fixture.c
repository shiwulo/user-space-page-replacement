// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include "policy-load.h"
#include <linux/upager_batch.h>
#include <sys/ioctl.h>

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
	int stall = !strcmp(argv[1], "stream-stall");
	int stream = stall || !strcmp(argv[1], "stream");
	pid_t load = fork();
	check(load >= 0, "load");
	if (!load) {
		close(ready[0]);
		close(resume[1]);
		_exit(workload(ready[1], resume[0]));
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
	pid_t daemon = fork();
	check(daemon >= 0, "policy");
	if (!daemon) {
		check(dup2(log, 1) == 1, "stdout");
		execl("/bin/upager-policyd", "upager-policyd", "--cgroup", CG,
		      "--policy", stream ? "random" : argv[1], stream ? "--prefetch" : NULL, NULL);
		_exit(127);
	}
	close(log);
	for (int i = 0; i < PHASES; i++) {
		if (i || !stream)
			await_fd(ready[0]);
		for (int j = 0; j < 60 && counter(CG "memory.stat", "file") != LEN; j++)
			usleep(50000);
		check(counter(CG "memory.stat", "file") == LEN, "charge");
		unsigned goal = !i ? 2 : (stream ? 0 : stages() + 1);
		for (int j = 0; goal && j < 400 && stages() < goal; j++)
			usleep(10000);
		unsigned gen = stream && i ? 0 : stages();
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
		control(CG "memory.max", stream ? "29360128" : "31457280");
		control(CG "memory.max", "max");
		unsigned absent = PAGES - resident(p, PAGES);
		printf("WAVE phase=%d generation=%u absent=%u\n", i, gen, absent);
		fflush(stdout);
		if (i + 1 == PHASES)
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
