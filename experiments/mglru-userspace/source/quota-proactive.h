// SPDX-License-Identifier: GPL-2.0
/* One memory.reclaim write from outside the workload cgroup. */
static void proactive_counts(unsigned point)
{
	static const char *const keys[] = {
		"pgscan", "pgsteal", "pgscan_proactive", "pgsteal_proactive",
		"pgscan_direct", "pgsteal_direct", "pgscan_kswapd", "pgsteal_kswapd",
		"pgrefill", "pgdeactivate",
	};

	printf("MIX_PRO_CG point=%u max=%lu oom=%lu oom_kill=%lu", point,
	       counter(CG "memory.events", "max"), counter(CG "memory.events", "oom"),
	       counter(CG "memory.events", "oom_kill"));
	for (unsigned k = 0; k < sizeof(keys) / sizeof(keys[0]); k++)
		printf(" %s=%lu", keys[k], counter(CG "memory.stat", keys[k]));
	putchar('\n');
}

static int proactive_send(void)
{
	static const char request[] = "2097152 swappiness=100";
	int fd = open(CG "memory.reclaim", O_WRONLY | O_CLOEXEC);

	check(fd >= 0, "open memory.reclaim");
	proactive_counts(0);
	uint64_t start = stamp_ns();
	ssize_t n = write(fd, request, sizeof(request) - 1);
	int saved = n < 0 ? errno : 0;
	uint64_t elapsed = stamp_ns() - start;

	printf("MIX_PRO_WRITE bytes=2097152 swappiness=100 written=%zd errno=%d elapsed_ns=%llu\n",
	       n, saved, (unsigned long long)elapsed);
	check(!close(fd), "close memory.reclaim");
	return n == (ssize_t)sizeof(request) - 1 ? 0 : saved ? saved : EIO;
}

static void proactive_write(int guard, pid_t daemon)
{
	int saved = proactive_send();

	if (guard && !saved)
		check(wait_records("QD_DONE ", 2) == 2, "proactive guard cancellation");
	stop_quota(daemon, value(CG "memory.current"), 0);
	errno = saved;
	check(!saved, "write memory.reclaim");
	wait_idle();
	proactive_counts(1);
}

static int proactive_wave(int guard, pid_t daemon, int pm, unsigned char *anon,
			  unsigned char *file, struct state a, int resume, pid_t child)
{
	proactive_write(guard, daemon);
	struct state z = snapshot("after", pm, anon, file);

	check(z.scan == a.scan && z.steal == a.steal && z.bg == a.bg &&
	      z.present + z.swapped == anon_pages && z.swap == z.swapped * PAGE &&
	      z.in == a.in, "proactive window");
	if (target_node >= 0)
		node_placement(target_node, 1);
	signal_fd(resume);
	check(join(child), "proactive readback");
	check(!counter(CG "memory.events", "oom") && !counter(CG "memory.events", "oom_kill"),
	      "proactive oom");
	printf("MIX_READ data_ok=1 oom=0 killed=0\n");
	return 0;
}
