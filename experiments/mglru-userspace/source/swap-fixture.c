// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include "batch-test.h"
#include <linux/upager_batch.h>
#include <sys/ioctl.h>
#include <sched.h>

enum { PAGES = 8192, LEN = PAGES * PAGE };

static void control(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY);
	ssize_t n = strlen(value);

	check(fd >= 0 && write(fd, value, n) == n, path);
	close(fd);
}

static unsigned long value(const char *path)
{
	FILE *f = fopen(path, "r");
	unsigned long v;

	check(f && fscanf(f, "%lu", &v) == 1, path);
	fclose(f);
	return v;
}

static void wait_idle(void)
{
	unsigned idle = 0;

	for (unsigned i = 0; i < 200; i++) {
		unsigned reads, writes;
		FILE *f = fopen("/sys/block/vda/inflight", "r");

		check(f && fscanf(f, "%u %u", &reads, &writes) == 2, "inflight");
		fclose(f);
		idle = reads || writes ? 0 : idle + 1;
		if (idle == 3)
			return;
		usleep(10000);
	}
	check(0, "swap device busy");
}

static int staged(void)
{
	FILE *f = fopen("/swap.log", "r");
	char line[256];
	int n = 0;

	check(f != NULL, "log");
	while (fgets(line, sizeof(line), f))
		if (!strncmp(line, "STAGED ", 7) && strchr(line, '\n'))
			n++;
	fclose(f);
	return n;
}

int main(int argc, char **argv)
{
	int ready[2], resume[2];
	unsigned char *p = mmap(NULL, LEN, PROT_READ | PROT_WRITE,
				MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);

	check(argc == 2 && p != MAP_FAILED && !pipe2(ready, O_CLOEXEC) &&
	      !pipe2(resume, O_CLOEXEC), "setup");
	int pipeline = !strcmp(argv[1], "swap-pipe");
	int cascade = pipeline || !strcmp(argv[1], "swap-cascade");
	int hot = cascade || !strcmp(argv[1], "swap-hot") || !strcmp(argv[1], "swap-warm");
	int recycle = !strcmp(argv[1], "swap-recycle");
	int native = !strcmp(argv[1], "swap-native") || !strcmp(argv[1], "swap-warm");
	pid_t load = fork();
	check(load >= 0, "load");
	if (!load) {
		close(ready[0]);
		close(resume[1]);
		unsigned char *scratch = NULL;
		if (hot) {
			cpu_set_t cpus;

			CPU_ZERO(&cpus);
			CPU_SET(1, &cpus);
			check(!sched_setaffinity(0, sizeof(cpus), &cpus), "pin");
			scratch = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
				       MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
			check(scratch != MAP_FAILED, "scratch");
			*scratch = 1;
			check(!resident(p, PAGES), "prefault mincore stack");
		}
		control(CG "cgroup.procs", "0");
		for (unsigned i = 0; i < LEN; i++)
			p[i] = tag(i);
		check(!madvise(p, LEN, MADV_COLD) && resident(p, PAGES) == PAGES, "cold");
		if (hot) {
			int mem = open("/proc/self/mem", O_RDONLY);
			unsigned char c;

			check(mem >= 0, "warm fd");
			for (unsigned pass = 0; pass < 3; pass++)
				for (unsigned i = 0; i < LEN; i += PAGE)
					check(pread(mem, &c, 1, (off_t)(uintptr_t)(p + i)) == 1 &&
					      c == tag(i), "warm");
			close(mem);
			check(!madvise(scratch, PAGE, MADV_COLD), "drain");
		}
		signal_fd(ready[1]);
		await_fd(resume[0]);
		for (unsigned i = 0; i < LEN; i++)
			if (p[i] != tag(i))
				_exit(1);
		_exit(0);
	}
	close(ready[1]);
	close(resume[0]);
	await_fd(ready[0]);
	if (hot) {
		for (int i = 0; i < 60 && counter(CG "memory.stat", "active_anon") < LEN; i++)
			usleep(50000);
		unsigned long active = counter(CG "memory.stat", "active_anon");
		unsigned long inactive = counter(CG "memory.stat", "inactive_anon");

		printf("ANON_START active=%lu inactive=%lu\n", active, inactive);
		fflush(stdout);
		check(active == LEN && !inactive, "active baseline");
	}
	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	int cg = open(CG, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
	check(ctl >= 0 && cg >= 0, "control");
	control(CG "memory.swap.max", "0");
	check(ioctl(ctl, hot ? UP_PRE_BIND_CHAIN_ANON : UP_PRE_BIND_ANON, &cg) == -1 && errno == ENOSPC, "swap off");
	control(CG "memory.swap.max", "max");
	char path[80];
	snprintf(path, sizeof(path), "/proc/%d/pagemap", load);
	int pm = open(path, O_RDONLY | O_CLOEXEC);
	check(pm >= 0 && !counter(CG "memory.stat", "swapcached") &&
	      !counter(CG "memory.stat", "pgsteal") && !value(CG "memory.swap.current"), "baseline");
	unsigned long bg = counter("/proc/vmstat", "pgscan_kswapd");
	unsigned long file = counter("/proc/vmstat", "pgsteal_file");
	unsigned long anon = counter("/proc/vmstat", "pgsteal_anon");
	unsigned long current;
	int phases = !strcmp(argv[1], "swap-drain") ? 2 : 1;
	for (int phase = 0; phase < phases; phase++) {
		printf("SWAP_PHASE id=%d\n", phase);
		int log = open("/swap.log", O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
		check(log >= 0, "open log");
		pid_t daemon = native ? -1 : fork();
		check(native || daemon >= 0, "policy");
		if (!daemon) {
			check(dup2(log, 1) == 1, "stdout");
			if (hot) {
				execl("/bin/upager-policyd", "upager-policyd", "--cgroup", CG,
				      "--policy", pipeline ? "pipeline" : cascade ? "cascade" : "random", "--age-anon", "--follow-all", NULL);
				_exit(127);
			}
			execl("/bin/upager-policyd", "upager-policyd", "--cgroup", CG,
			      "--policy", recycle ? "recycle" : phase ? "drain" : "cold", "--prefetch", "--anon", NULL);
			_exit(127);
		}
		close(log);
		if (!native) {
			for (int i = 0; i < 300 && staged() < (phase || hot ? 1 : 2); i++)
				usleep(10000);
			check(phase || hot ? staged() >= 1 : staged() == 2, "preselection");
		}
		control(CG "memory.max", phase ? "29360128" : "31457280");
		current = value(CG "memory.current");
		control(CG "memory.max", "max");
		if (!native)
			check(!kill(daemon, SIGTERM) && join(daemon), "stop");
		FILE *f = fopen("/swap.log", "r");
		char line[256];
		check(f != NULL, "log");
		while (fgets(line, sizeof(line), f))
			fputs(line, stdout);
		fclose(f);
		wait_idle();
		printf("POINT steal=%lu out=%lu cached=%lu current=%lu idle=3\n",
		       counter(CG "memory.stat", "pgsteal_direct"), counter(CG "memory.stat", "pswpout"),
		       counter(CG "memory.stat", "swapcached") / PAGE, current);
		fflush(stdout);
	}
	unsigned present = 0, swapped = 0;
	for (unsigned i = 0; i < PAGES; i++) {
		uint64_t entry;
		off_t pos = (off_t)((uintptr_t)p / PAGE + i) * 8;
		check(pread(pm, &entry, 8, pos) == 8, "pagemap");
		swapped += (entry >> 62) & 1;
		present += entry >> 63;
	}
	file = counter("/proc/vmstat", "pgsteal_file") - file;
	anon = counter("/proc/vmstat", "pgsteal_anon") - anon;
	bg = counter("/proc/vmstat", "pgscan_kswapd") - bg;
	unsigned long scan = counter(CG "memory.stat", "pgscan_direct");
	unsigned long out = counter(CG "memory.stat", "pswpout");
	unsigned long cached = counter(CG "memory.stat", "swapcached");

	check(present + swapped == PAGES && anon + cached / PAGE == swapped &&
	      value(CG "memory.swap.current") == swapped * PAGE &&
	      counter(CG "memory.stat", "pgsteal_direct") == anon &&
	      counter(CG "memory.stat", "pgscan") == scan && !file && !bg &&
	      anon > 0 && anon <= out && out <= swapped, "swap totals");
	if (hot)
		printf("ANON_END refill=%lu deact=%lu\n", counter(CG "memory.stat", "pgrefill"),
		       counter(CG "memory.stat", "pgdeactivate"));
	printf("ACCOUNT direct_scan=%lu bytes=%lu swap=%lu in=%lu zero=%lu lazy=%lu\n",
	       scan, current, value(CG "memory.swap.current"), counter(CG "memory.stat", "pswpin"),
	       counter(CG "memory.stat", "swpout_zero"), counter(CG "memory.stat", "pglazyfreed"));
	printf("SWAP present=%u swapped=%u cached=%lu scan=%lu steal=%lu direct=%lu "
	       "anon=%lu file=%lu bg=%lu out=%lu\n", present, swapped,
	       counter(CG "memory.stat", "swapcached") / PAGE,
	       counter(CG "memory.stat", "pgscan"), counter(CG "memory.stat", "pgsteal"),
	       counter(CG "memory.stat", "pgsteal_direct"), anon, file, bg,
	       counter(CG "memory.stat", "pswpout"));
	signal_fd(resume[1]);
	check(join(load) && !counter(CG "memory.events", "oom_kill"), "load");
	puts("SWAP_COMPLETE data_ok=1 oom=0 disabled_rejected=1");
	return 0;
}
