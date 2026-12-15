// SPDX-License-Identifier: GPL-2.0
/* Two sleeping workers, one cgroup, one or two tickets and one memory.reclaim write. */
#include <linux/fs.h>

struct dual_worker {
	unsigned offset;
	pid_t pid;
	int pm, resume, touched;
	unsigned char *anon, *file;
};

struct dual_lrus {
	unsigned long ia, fi, af, aa;
};

static void read_lrus(const char *path, struct dual_lrus out[2])
{
	static const char *const names[] = {
		"inactive_anon", "inactive_file", "active_file", "active_anon"
	};
	unsigned long lru[4][2] = {};
	unsigned seen = 0;
	char line[256], key[64], extra;
	FILE *f = fopen(path, "r");

	check(f != NULL, "dual numa_stat");
	while (fgets(line, sizeof(line), f)) {
		unsigned long a, b;

		if (sscanf(line, "%63s N0=%lu N1=%lu %c", key, &a, &b, &extra) != 3)
			continue;
		for (unsigned i = 0; i < 4; i++) {
			if (strcmp(key, names[i]))
				continue;
			check(!(seen & (1U << i)), "duplicate dual class");
			seen |= 1U << i;
			lru[i][0] = a;
			lru[i][1] = b;
		}
	}
	check(feof(f) && !ferror(f) && !fclose(f) && seen == 15, "dual classes");
	for (unsigned i = 0; i < 2; i++)
		out[i] = (struct dual_lrus){lru[0][i], lru[1][i], lru[2][i], lru[3][i]};
}

static void dual_lrus(struct dual_lrus out[2])
{
	read_lrus(CG "memory.numa_stat", out);
}

/* Verify the first half before faulting the second, so reversed placement
 * cannot hide behind identical aggregate counts on the two nodes.
 */
static void dual_ready(unsigned workers)
{
	for (unsigned i = 0; i < 60; i++) {
		struct dual_lrus lru[2];
		unsigned matches = 0;

		dual_lrus(lru);
		for (unsigned j = 0; j < 2; j++) {
			unsigned long cold = j < workers ? COLD_LEN : 0;
			unsigned long hot = j < workers ? LEN - COLD_LEN : 0;

			matches += lru[j].ia == cold && lru[j].fi == cold &&
				   lru[j].af == hot && lru[j].aa == hot;
		}
		if (matches == 2)
			return;
		usleep(50000);
	}
	check(0, "dual placement");
}

static void dual_start_at(struct dual_worker *w, unsigned cpu, unsigned region, int disk, const char *procs)
{
	int ready[2], resume[2];
	char path[80];

	w->anon = mmap(NULL, LEN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	w->offset = region * LEN;
	w->file = mmap(NULL, LEN, PROT_READ, MAP_SHARED, disk, w->offset);
	check(w->anon != MAP_FAILED && w->file != MAP_FAILED &&
	      !madvise(w->file, LEN, MADV_RANDOM), "dual maps");
	check(!pipe2(ready, O_CLOEXEC) && !pipe2(resume, O_CLOEXEC), "dual pipes");
	w->pid = fork();
	check(w->pid >= 0, "dual fork");
	if (!w->pid) {
		close(ready[0]);
		close(resume[1]);
		target_node = cpu;
		load_data(w->anon, w->file, disk, ready[1], resume[0], w->offset, procs);
	}
	close(ready[1]);
	close(resume[0]);
	await_fd(ready[0]);
	if (both_readers || (touch_side >= 0 && (unsigned)touch_side == region))
		w->touched = ready[0];
	else
		close(ready[0]);
	w->resume = resume[1];
	snprintf(path, sizeof(path), "/proc/%d/pagemap", w->pid);
	w->pm = open(path, O_RDONLY | O_CLOEXEC);
	check(w->pm >= 0, "dual pagemap");
}

static void dual_start(struct dual_worker *w, unsigned nid, int disk)
{
	dual_start_at(w, nid, nid, disk, CG "cgroup.procs");
	dual_ready(nid + 1);
}

static struct state dual_snapshot(unsigned point, struct dual_worker w[2])
{
	struct state part[2], total = {};
	struct dual_lrus lru[2];

	for (unsigned i = 0; i < 2; i++) {
		part[i] = mapping_state(w[i].pm, w[i].anon, w[i].file);
		total.present += part[i].present;
		total.swapped += part[i].swapped;
		total.disk += part[i].disk;
	}
	total = report_state(point ? "after" : "before", total);
	dual_lrus(lru);
	for (unsigned i = 0; i < 2; i++) {
		struct state *s = &part[i];
		struct dual_lrus *l = &lru[i];

		printf("MIX_DUAL point=%u nid=%u offset=%u present=%u swapped=%u resident=%u "
		       "inactive_anon=%lu inactive_file=%lu active_file=%lu active_anon=%lu\n",
		       point, i, i * LEN, s->present, s->swapped, s->disk, l->ia, l->fi, l->af, l->aa);
		check(s->present + s->swapped == PAGES && l->fi + l->af == s->disk * PAGE &&
		      l->ia + l->aa >= s->present * PAGE && l->ia + l->aa <= LEN, "dual accounting");
		if (!point)
			check(s->present == PAGES && s->disk == PAGES && l->ia == COLD_LEN &&
			      l->fi == COLD_LEN && l->af == LEN - COLD_LEN && l->aa == LEN - COLD_LEN,
			      "dual initial population");
	}
	check(lru[0].ia + lru[1].ia == total.ia && lru[0].fi + lru[1].fi == total.fi &&
	      lru[0].af + lru[1].af == total.af && lru[0].aa + lru[1].aa == total.aa,
	      "dual totals");
	return total;
}

static int dual_wave(int disk, int nid, int pair)
{
	struct dual_worker workers[2] = {};
	unsigned long long size;
	int readonly;
	cpu_set_t cpus;

	setvbuf(stdout, NULL, _IOLBF, 0);
	check(disk >= 0 && !ioctl(disk, BLKGETSIZE64, &size) && size == 2ULL * LEN &&
	      !ioctl(disk, BLKROGET, &readonly) && readonly, "dual readonly disk");
	check(!posix_fadvise(disk, 0, 2 * LEN, POSIX_FADV_RANDOM), "dual random");
	control("/proc/sys/vm/swappiness", "100");
	if (!access("/proc/sys/kernel/numa_balancing", F_OK))
		control("/proc/sys/kernel/numa_balancing", "0");
	/* Keep the initiating CPU identical when switching ticket nodes. */
	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	check(!sched_setaffinity(0, sizeof(cpus), &cpus), "dual controller CPU");
	anon_pages = PAGES;
	target_node = nid;
	for (unsigned i = 0; i < 2; i++)
		dual_start(&workers[i], i, disk);
	struct state a = dual_snapshot(0, workers);
	check(!a.swap && !a.cache && !a.swapped, "dual swap baseline");
	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	int cg = open(CG, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

	check(ctl >= 0 && cg >= 0, "dual controller");
	node_bind_guards(ctl, cg, nid);
	printf("MIX_DUAL_GUARDS nid=%d rejected=4\n", nid);
	if (pair == 3) {
		peer_guards(ctl, cg);
		close(ctl);
		close(cg);
	} else if (pair) {
		pair_wave(ctl, cg, nid, pair == 2);
		close(ctl);
		close(cg);
	} else {
		close(ctl);
		close(cg);
		pid_t daemon = start_quota("proactive-half", 1);

		proactive_write(0, daemon);
	}
	struct state z = dual_snapshot(1, workers);
	if (pair == 3)
		check(a.present == z.present && a.disk == z.disk && !z.swapped &&
		      a.out == z.out && a.ia == z.ia && a.fi == z.fi && a.aa == z.aa && a.af == z.af,
		      "peer guard disturbance");
	check(z.scan == a.scan && z.steal == a.steal && z.bg == a.bg &&
	      z.swap == z.swapped * PAGE && z.in == a.in, "dual proactive");
	for (unsigned i = 0; i < 2; i++) {
		signal_fd(workers[i].resume);
		check(join(workers[i].pid), "dual readback");
		printf("MIX_DUAL_READ nid=%u data_ok=1\n", i);
	}
	check(!counter(CG "memory.events", "oom") && !counter(CG "memory.events", "oom_kill"),
	      "dual oom");
	puts("MIX_READ data_ok=1 oom=0 killed=0");
	return 0;
}
