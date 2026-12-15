// SPDX-License-Identifier: GPL-2.0
/* Two sibling groups on node zero. In serial mode keep A, B order and
 * exchange only the active-anon policy between the two fresh boots.
 */
#include <sys/stat.h>
#define SCOPE_B "/sys/fs/cgroup/pagerlab-peer/"
#define SCOPE_PARENT "/sys/fs/cgroup/pagerlab-other"
#define SCOPE_OTHER SCOPE_PARENT "/child"
#define SCOPE_N(a) (sizeof(a) / sizeof((a)[0]))

static const char *const scope_stat_keys[] = {
	"swapcached", "pswpout", "pswpin", "inactive_anon", "inactive_file", "active_file",
	"active_anon", "pgscan", "pgsteal", "pgscan_proactive", "pgsteal_proactive",
	"pgscan_direct", "pgsteal_direct", "pgscan_kswapd", "pgsteal_kswapd",
	"pgrefill", "pgdeactivate",
};
static const char *const scope_event_keys[] = { "max", "oom", "oom_kill" };
static const char *const scope_vm_keys[] = {
	"pgscan_anon", "pgscan_file", "pgsteal_anon", "pgsteal_file", "pgscan_kswapd", "pgscan_direct"
};
static const char *const scope_group[] = {CG, SCOPE_B};

struct scope_side {
	struct dual_lrus lru[2];
	unsigned long events[SCOPE_N(scope_event_keys)], stat[SCOPE_N(scope_stat_keys)], swap;
	unsigned present, swapped, resident, offset;
	uint64_t pte[PAGES];
	unsigned char file[PAGES];
};

struct scope_point {
	struct scope_side side[2];
	unsigned long vm[SCOPE_N(scope_vm_keys)];
};

struct scope_write {
	uint64_t ns;
	ssize_t n;
	int error;
};

static void scope_ready(unsigned side)
{
	const char *stat = side ? SCOPE_B "memory.stat" : CG "memory.stat";

	for (unsigned i = 0; i < 60; i++) {
		if (counter(stat, "inactive_anon") == COLD_LEN && counter(stat, "inactive_file") == COLD_LEN &&
		    counter(stat, "active_anon") == LEN - COLD_LEN && counter(stat, "active_file") == LEN - COLD_LEN)
			return;
		usleep(50000);
	}
	check(0, "scope LRU setup");
}

static void scope_sample(struct scope_point *point, struct dual_worker w[2])
{
	zone_keys("/proc/vmstat", scope_vm_keys, SCOPE_N(scope_vm_keys), point->vm);
	for (unsigned i = 0; i < 2; i++) {
		struct scope_side *s = &point->side[i];
		s->offset = w[i].offset;
		off_t off = (off_t)((uintptr_t)w[i].anon / PAGE) * sizeof(uint64_t);

		check(pread(w[i].pm, s->pte, sizeof(s->pte), off) == sizeof(s->pte) &&
		      !mincore(w[i].file, LEN, s->file), "scope page snapshot");
		for (unsigned j = 0; j < PAGES; j++) {
			unsigned type = s->pte[j] >> 62;

			check(type == 1 || type == 2, "scope anonymous PTE");
			if (type == 2)
				check(s->pte[j] & ((UINT64_C(1) << 55) - 1), "scope hidden PFN");
			s->present += type == 2;
			s->swapped += type == 1;
			s->file[j] &= 1;
			s->resident += s->file[j];
		}
		s->swap = value(i ? SCOPE_B "memory.swap.current" : CG "memory.swap.current");
		zone_keys(i ? SCOPE_B "memory.events" : CG "memory.events",
			  scope_event_keys, SCOPE_N(scope_event_keys), s->events);
		zone_keys(i ? SCOPE_B "memory.stat" : CG "memory.stat",
			  scope_stat_keys, SCOPE_N(scope_stat_keys), s->stat);
		if (split_nodes)
			read_lrus(i ? SCOPE_B "memory.numa_stat" : CG "memory.numa_stat", s->lru);
	}
}

static void scope_report(unsigned point, const struct scope_point *p)
{
	const unsigned long *v = p->vm;

	printf("MIX_SCOPE_VM point=%u scan_anon=%lu scan_file=%lu steal_anon=%lu steal_file=%lu "
	       "bg=%lu direct=%lu\n", point, v[0], v[1], v[2], v[3], v[4], v[5]);
	for (unsigned i = 0; i < 2; i++) {
		const struct scope_side *s = &p->side[i];

		if (split_nodes)
			for (unsigned j = 0; j < 2; j++) {
				const struct dual_lrus *l = &s->lru[j];

				printf("MIX_NODE point=%u side=%u nid=%u ia=%lu fi=%lu af=%lu aa=%lu\n",
				       point, i, j, l->ia, l->fi, l->af, l->aa);
			}
		printf("MIX_SCOPE_STATE point=%u side=%u offset=%u present=%u swapped=%u resident=%u "
		       "swap=%lu cached=%lu out=%lu in=%lu", point, i, s->offset, s->present, s->swapped,
		       s->resident, s->swap, s->stat[0], s->stat[1], s->stat[2]);
		for (unsigned k = 3; k < 7; k++)
			printf(" %s=%lu", scope_stat_keys[k], s->stat[k]);
		printf("\nMIX_SCOPE_CG point=%u side=%u", point, i);
		for (unsigned k = 0; k < SCOPE_N(scope_event_keys); k++)
			printf(" %s=%lu", scope_event_keys[k], s->events[k]);
		for (unsigned k = 7; k < SCOPE_N(scope_stat_keys); k++)
			printf(" %s=%lu", scope_stat_keys[k], s->stat[k]);
		putchar('\n');
	}
}

/* Keep PFNs and swap entries in the guest. Report only transition counts.
 * For file pages mincore distinguishes residency, not frame identity.
 */
static void scope_changes(const struct scope_point *a, const struct scope_point *b, int writer)
{
	for (unsigned i = 0; i < 2; i++) {
		const struct scope_side *x = &a->side[i], *y = &b->side[i];
		unsigned swapped = 0, absent = 0;

		for (unsigned j = 0; j < PAGES; j++) {
			if (x->pte[j] != y->pte[j]) {
				check((writer < 0 || i == (unsigned)writer) && (x->pte[j] >> 62) == 2 &&
				      (y->pte[j] >> 62) == 1, "unexpected PTE change");
				swapped++;
			}
			if (x->file[j] != y->file[j]) {
				check((writer < 0 || i == (unsigned)writer) && !y->file[j], "unexpected residency change");
				absent++;
			}
		}
		if (writer < 0)
			printf("MIX_PAR_DELTA side=%u pages=%u swapped=%u absent=%u\n",
			       i, PAGES, swapped, absent);
		else
			printf("MIX_SCOPE_DELTA writer=%d side=%u pages=%u swapped=%u absent=%u\n",
			       writer, i, PAGES, swapped, absent);
	}
}

static void scope_unchanged(const struct scope_side *a, const struct scope_side *b)
{
	check(a->present == b->present && a->swapped == b->swapped &&
	      a->resident == b->resident && a->swap == b->swap &&
	      !memcmp(a->events, b->events, sizeof(a->events)) &&
	      !memcmp(a->stat, b->stat, sizeof(a->stat)) &&
	      (!split_nodes || !memcmp(a->lru, b->lru, sizeof(a->lru))), "non-target group changed");
}

static int scope_bind_at(int ctl, int cg, unsigned long cmd, int nid)
{
	struct up_node_bind request = { .cgfd = cg, .nid = nid };

	return ioctl(ctl, cmd, &request);
}

static int scope_bind(int ctl, int cg, unsigned long cmd)
{
	return scope_bind_at(ctl, cg, cmd, 0);
}

static void scope_guards(int ctl, const int cg[2])
{
	check(!mkdir(SCOPE_PARENT, 0755), "scope other parent");
	control(SCOPE_PARENT "/cgroup.subtree_control", "+memory");
	check(!mkdir(SCOPE_OTHER, 0755), "scope other child");
	int other = open(SCOPE_OTHER, O_DIRECTORY | O_RDONLY | O_CLOEXEC);

	check(other >= 0 && scope_bind(ctl, other, UP_PRE_BIND_SCOPE) == -1 &&
	      errno == EAGAIN, "empty non-sibling");
	int fd = scope_bind(ctl, cg[0], UP_PRE_BIND_NODE);

	check(fd >= 0 && scope_bind(ctl, cg[1], UP_PRE_BIND_SCOPE) == -1 &&
	      errno == EBUSY && !close(fd), "node excludes scope");
	fd = scope_bind(ctl, cg[0], UP_PRE_BIND_SCOPE);
	check(fd >= 0 && scope_bind(ctl, cg[0], UP_PRE_BIND_SCOPE) == -1 &&
	      errno == EBUSY, "scope duplicate");
	check(scope_bind(ctl, other, UP_PRE_BIND_SCOPE) == -1 &&
	      errno == EBUSY, "scope non-sibling");
	check(scope_bind(ctl, cg[1], UP_PRE_BIND_NODE) == -1 &&
	      errno == EBUSY && !close(fd), "scope excludes node");
	if (split_nodes) {
		check(scope_bind_at(ctl, cg[0], UP_PRE_BIND_DIRECT_POOL, 1) == -1 &&
		      errno == EAGAIN, "no pool on wrong node");
		fd = scope_bind(ctl, cg[0], UP_PRE_BIND_DIRECT_POOL);
		check(fd >= 0 &&
		      scope_bind_at(ctl, cg[0], UP_PRE_BIND_DIRECT_POOL, 1) == -1 && errno == EBUSY &&
		      scope_bind_at(ctl, other, UP_PRE_BIND_DIRECT_POOL, 1) == -1 && errno == EBUSY &&
		      scope_bind_at(ctl, cg[1], UP_PRE_BIND_DIRECT_ONCE, 1) == -1 && errno == EBUSY &&
		      scope_bind_at(ctl, cg[1], UP_PRE_BIND_SCOPE, 1) == -1 && errno == EBUSY &&
		      !close(fd), "cross-node pool exclusions");
		fd = scope_bind_at(ctl, cg[1], UP_PRE_BIND_DIRECT_ONCE, 1);
		check(fd >= 0 && scope_bind(ctl, cg[0], UP_PRE_BIND_DIRECT_POOL) == -1 &&
		      errno == EBUSY && !close(fd), "cross-node reverse exclusion");
	}
	check(!close(other) && !rmdir(SCOPE_OTHER) && !rmdir(SCOPE_PARENT), "scope cleanup");
}

static struct scope_write scope_send(unsigned side)
{
	static const char request[] = "2097152 swappiness=100";
	int fd = open(side ? SCOPE_B "memory.reclaim" : CG "memory.reclaim", O_WRONLY | O_CLOEXEC);

	check(fd >= 0 && sched_getcpu() == 0, "scope control");
	uint64_t start = stamp_ns();
	ssize_t n = write(fd, request, sizeof(request) - 1);
	int error = n < 0 ? errno : 0;
	uint64_t elapsed = stamp_ns() - start;

	check(!close(fd), "scope reclaim close");
	return (struct scope_write){elapsed, n, error};
}

#include "quota-concurrent.h"

enum scope_mode {
	SCOPE_ROLLING = -6, SCOPE_REBIND, SCOPE_REPLACE, SCOPE_RECREATE, SCOPE_SURVIVE, SCOPE_OFFLINE,
	SCOPE_SERIAL, SCOPE_PARALLEL, SCOPE_TIMED, SCOPE_LOCK, SCOPE_RETRY, SCOPE_DIRECT, SCOPE_DIRECT_SPLIT, SCOPE_DIRECT_PARALLEL, SCOPE_DIRECT_LOCK, SCOPE_DIRECT_AUDIT, SCOPE_DIRECT_TOUCH, SCOPE_DIRECT_STRIDE, SCOPE_DIRECT_BITMAP, SCOPE_DIRECT_CHARGE, SCOPE_DIRECT_LONG, SCOPE_DIRECT_RETRY
};

#include "quota-offline.h"
#include "quota-direct.h"

static int scope_wave(int disk, unsigned high, enum scope_mode concurrent)
{
	struct dual_worker w[2] = {};
	static struct scope_point p[3];
	struct scope_write writes[2] = {};
	struct concurrent_pair pair = {};
	unsigned long long size;
	int readonly, cg[2], ctl;
	unsigned long current[2];
	pid_t daemon[2];
	cpu_set_t cpus;

	setvbuf(stdout, NULL, _IOLBF, 0);
	char nodes[64];
	FILE *online = fopen("/sys/devices/system/node/has_memory", "r");

	check(online && fgets(nodes, sizeof(nodes), online) && !fclose(online) &&
	      !strcmp(nodes, split_nodes ? "0-1\n" : "0\n"), "scope memory nodes");
	check(disk >= 0 && !ioctl(disk, BLKGETSIZE64, &size) && size == (concurrent <= SCOPE_RECREATE ? 3ULL : 2ULL) * LEN &&
	      !ioctl(disk, BLKROGET, &readonly) && readonly, "scope readonly disk");
	check(!posix_fadvise(disk, 0, 2 * LEN, POSIX_FADV_RANDOM), "scope random");
	check(!mkdir(SCOPE_B, 0755), "scope sibling");
	control("/proc/sys/vm/swappiness", "100");
	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	check(!sched_setaffinity(0, sizeof(cpus), &cpus), "scope CPU");
	anon_pages = PAGES;
	ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	check(ctl >= 0, "scope controller");
	for (unsigned i = 0; i < 2; i++) {
		cg[i] = open(scope_group[i], O_DIRECTORY | O_RDONLY | O_CLOEXEC);
		check(cg[i] >= 0, "scope group");
		if (use_region) {
			region_fds[i] = ioctl(ctl, UP_PRE_REGION_CREATE);
			check(region_fds[i] >= 0, "create region");
		}
		dual_start_at(&w[i], i, i, disk, i ? SCOPE_B "cgroup.procs" : CG "cgroup.procs");
		/* The observer needs mincore, but later writers and daemons
		 * should not acquire this VMA and tear it down during reclaim.
		 */
		if (track_actions)
			check(!madvise(w[i].file, LEN, MADV_DONTFORK), "observer file only");
		scope_ready(i);
	}
	if (concurrent == SCOPE_OFFLINE)
		return scope_offline(ctl, cg, w, high);
	scope_guards(ctl, cg);
	if (concurrent >= SCOPE_DIRECT)
		return direct_wave(ctl, cg, w, high, p, concurrent);
	uint64_t start = stamp_ns();

	for (unsigned i = 0; i < 2; i++) {
		daemon[i] = launch_at(i == high ? "proactive-aa-75" : "proactive-half",
				      1, 0, pair_logs[i], scope_group[i], proactive_lane ? "--lane-scope" : concurrent >= SCOPE_TIMED ? "--timed-scope" : "--scope");
		while (!ticket_staged(i, 1)) {
			check(stamp_ns() - start < UINT64_C(500000000), "scope first bind");
			usleep(2000);
		}
	}
	while (ticket_staged(0, 1) != 2 || ticket_staged(1, 1) != 2) {
		check(stamp_ns() - start < UINT64_C(2200000000), "scope refresh");
		usleep(5000);
	}
	for (unsigned i = 0; i < 2; i++)
		check(scope_bind(ctl, cg[i], UP_PRE_BIND_SCOPE) == -1 && errno == EBUSY,
		      "scope pair busy");

	if (concurrent <= SCOPE_RECREATE)
		return scope_recreate(ctl, disk, cg, w, high, daemon, p, concurrent);
	if (concurrent == SCOPE_SURVIVE)
		return scope_survive(ctl, cg, w, high, daemon, p);
	/* Defer serial output until both writes, samples and stops. */
	if (concurrent) {
		concurrent_run(&pair, cg, p, w, start, concurrent >= SCOPE_LOCK ? ctl : -1, concurrent == SCOPE_RETRY);
	} else {
		scope_sample(&p[0], w);
		for (unsigned i = 0; i < 2; i++) {
			check(ticket_staged(i, 1) == 2 && stamp_ns() - start < UINT64_C(2500000000),
			      "scope second generation");
			writes[i] = scope_send(i);
			wait_idle();
			scope_sample(&p[i + 1], w);
		}
	}
	for (unsigned i = 0; i < 2; i++)
		check(!kill(daemon[i], SIGTERM), "scope stop");
	printf("MIX_SCOPE_GUARDS high=%u nid=0 same=1 unrelated=1 mixed=2 busy=2\n", high);
	if (concurrent) {
		scope_report(0, &p[0]);
		concurrent_report(&pair);
		scope_report(1, &p[1]);
		scope_changes(&p[0], &p[1], -1);
	}
	for (unsigned i = 0; !concurrent && i < 3; i++) {
		scope_report(i, &p[i]);
		if (i)
			scope_changes(&p[i - 1], &p[i], i - 1);
		if (i < 2)
			printf("MIX_SCOPE_WRITE side=%u bytes=2097152 swappiness=100 written=%zd "
			       "errno=%d elapsed_ns=%llu\n", i, writes[i].n, writes[i].error,
			       (unsigned long long)writes[i].ns);
	}
	current[0] = value(CG "memory.current");
	current[1] = value(SCOPE_B "memory.current");
	for (unsigned i = 0; i < 2; i++) {
		printf("MIX_SCOPE_LOG side=%u\n", i);
		report_quota(daemon[i], current[i], pair_logs[i]);
		check(!close(cg[i]), "close scope group");
	}
	for (unsigned i = 0; !concurrent && i < 2; i++) {
		check(writes[i].n == (ssize_t)strlen("2097152 swappiness=100") && !writes[i].error,
		      "scope reclaim write");
		scope_unchanged(&p[i].side[1 - i], &p[i + 1].side[1 - i]);
	}
	for (unsigned i = 0; i < 2; i++) {
		signal_fd(w[i].resume);
		check(join(w[i].pid), "scope data");
		printf("MIX_SCOPE_READ side=%u data_ok=1\n", i);
	}
	for (unsigned i = 0; i < 2; i++)
		check(!counter(i ? SCOPE_B "memory.events" : CG "memory.events", "oom") &&
		      !counter(i ? SCOPE_B "memory.events" : CG "memory.events", "oom_kill"),
		      "scope oom");
	check(!close(ctl) && !rmdir(SCOPE_B), "scope final cleanup");
	puts("MIX_READ data_ok=1 oom=0 killed=0");
	return 0;
}
#undef SCOPE_N
#undef SCOPE_OTHER
#undef SCOPE_PARENT
#undef SCOPE_B
