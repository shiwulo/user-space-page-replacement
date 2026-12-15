// SPDX-License-Identifier: GPL-2.0
/* Included by quota-scope.h after the common sampling helpers. */
/* Disposable guest only. Compare the worker's existing PTEs in place.
 * Keep frame numbers private to the observer. Emit mapping-relative bits.
 */
#include <linux/kernel-page-flags.h>

static uint64_t file_frames[2][PAGES-COLD], demoted[2][(PAGES-COLD)/64];

static uint64_t anon_changes[2][PAGES/64];

static void sample_anon_flags(const struct scope_point *point, int final)
{
	int fd = open("/proc/kpageflags", O_RDONLY | O_CLOEXEC);

	check(fd >= 0, "open anon flags");
	for (unsigned i = 0; i < 2; i++) {
		for (unsigned j = 0; j < PAGES; j++) {
			uint64_t entry = point->side[i].pte[j], flags;
			uint64_t frame = entry & ((UINT64_C(1) << 55) - 1);
			int hot = j >= COLD;

			if (entry >> 62 == 1) {
				check(final && !hot, "unexpected swapped anon");
				anon_changes[i][j/64] |= UINT64_C(1) << (j%64);
				continue;
			}
			check(frame && pread(fd, &flags, sizeof(flags), frame * sizeof(flags)) == sizeof(flags) &&
			      (flags & (UINT64_C(1) << KPF_LRU)) && (flags & (UINT64_C(1) << KPF_ANON)) &&
			      !(flags & (UINT64_C(1) << KPF_UNEVICTABLE)), "anonymous LRU flags");
			if (!!(flags & (UINT64_C(1) << KPF_ACTIVE)) != hot) {
				check(final && hot, "unexpected anonymous activity");
				anon_changes[i][j/64] |= UINT64_C(1) << (j%64);
			}
		}
	}
	check(!close(fd), "close anonymous flags");
}

static void sample_active_files(struct dual_worker w[2], int final)
{
	int fd = open("/proc/kpageflags", O_RDONLY | O_CLOEXEC);

	check(fd >= 0, "open page flags");
	for (unsigned i = 0; i < 2; i++) {
		uint64_t entries[PAGES-COLD];
		off_t off = (off_t)((uintptr_t)w[i].file / PAGE + COLD) * sizeof(uint64_t);

		check(pread(w[i].pm, entries, sizeof(entries), off) == sizeof(entries),
		      "active file PTEs");
		for (unsigned j = 0; j < PAGES-COLD; j++) {
			uint64_t frame = entries[j] & ((UINT64_C(1) << 55) - 1), flags;
			int active;

			check(entries[j] >> 61 == 5 && frame, "present file PTE");
			if (final)
				check(frame == file_frames[i][j], "active file frame changed");
			else
				file_frames[i][j] = frame;
			check(pread(fd, &flags, sizeof(flags), frame * sizeof(flags)) == sizeof(flags) &&
			      (flags & (UINT64_C(1) << KPF_LRU)) &&
			      !(flags & ((UINT64_C(1) << KPF_ANON) | (UINT64_C(1) << KPF_UNEVICTABLE))),
			      "file LRU flags");
			active = !!(flags & (UINT64_C(1) << KPF_ACTIVE));
			check(final || active, "expected active file baseline");
			if (final && !active)
				demoted[i][j/64] |= UINT64_C(1) << (j%64);
		}
	}
	check(!close(fd), "close page flags");
}

static void report_demotions(unsigned side)
{
	if (anon_map) {
		for (unsigned j = 0; j < PAGES; j += 512) {
			printf("MIX_ANON side=%u start=%u mask=", side, j);
			for (unsigned k = 0; k < 8; k++)
				printf("%016llx", (unsigned long long)anon_changes[side][j/64+k]);
			putchar('\n');
		}
	}
	for (unsigned j = 0; j < PAGES-COLD; j += 512) {
		printf("MIX_DEMOTED side=%u start=%u mask=", side, COLD+j);
		for (unsigned k = 0; k < 8; k++)
			printf("%016llx", (unsigned long long)demoted[side][j/64+k]);
		putchar('\n');
	}
}

static unsigned allocation_pages = 352;
static int fixed_limit;

struct concurrent_write {
	struct up_writer_burst record;
	int retry;
	unsigned long before, limit, after, anon, cached;
	uint64_t ready, start, end;
	ssize_t n;
	int error;
};

struct concurrent_pair {
	pid_t pid[2];
	unsigned long long inode[2];
	uint64_t release;
	struct concurrent_write *result;
	int direct, charge, follow;
	pid_t primary, replacement;
	int saved_region;
	int controller;
	unsigned lane;
	unsigned long long stale, fresh;
	uint64_t committed, retired;
	uint64_t exit_ns, resume_ns;
	struct scope_point *mid;
};

/* An idle replacement must not receive any of the other group's work. */
static int replace_pool(struct concurrent_pair *pair, int cg, unsigned side)
{
	struct up_batch_offer q[UP_QUAD_WINDOWS];
	struct up_direct_reply d = { .tail_pages = 4 };
	FILE *f = fopen(pair_logs[side], "r");
	char line[1024];

	check(f != NULL, "closed daemon log");
	while (fgets(line, sizeof(line), f))
		if (!strncmp(line, "QD_STAGED gen=5 ", sizeof("QD_STAGED gen=5 ")-1))
			check(sscanf(line, "QD_STAGED gen=5 policy=tail-half seq_anon=%llu",
				     &pair->stale) == 1, "previous sequence");
	check(feof(f) && !ferror(f) && !fclose(f) && pair->stale, "previous offer");
	int fd = scope_bind_at(pair->controller, cg, UP_PRE_BIND_DIRECT_POOL, side);
	check(fd >= 0 && read(fd, q, sizeof(q)) == sizeof(q), "new pool");
	pair->fresh = q[0].seq;
	for (unsigned i = 0; i < UP_QUAD_WINDOWS; i++) {
		check(q[i].seq == pair->fresh+i && q[i].count == 512 && q[i].limit == 512,
		      "new offer");
		d.base.masks[i].seq = q[i].seq;
		memset(d.base.masks[i].mask, 255, 384/8);
	}
	for (unsigned b = 1; b <= 512; b++) {
		d.base.file[b] = b;
		d.base.age[b] = d.base.age_anon[b] = (b+1)/2;
	}
	d.base.masks[0].seq = pair->stale;
	check(write(fd, &d, sizeof(d)) == -1 && errno == ESTALE, "closed sequence accepted");
	d.base.masks[0].seq = pair->fresh;
	check(write(fd, &d, sizeof(d)) == sizeof(d) &&
	      !ioctl(fd, UP_PRE_DIRECT_LANE, &pair->lane) && pair->lane <= 1,
	      "replacement commit");
	pair->committed = stamp_ns();
	return fd;
}

static void retire_replacement(struct concurrent_pair *pair, int fd)
{
	struct up_direct_result r;
	const struct up_quad_result *q = &r.base.quad;
	const struct up_pre_stats *queues[] = {
		&q->tri.base.anon, &q->tri.base.file, &q->tri.active, &q->active_anon
	};
	unsigned lane;

	check(!ioctl(fd, UP_PRE_DIRECT_RETIRE, &r) && !q->tri.base.count &&
	      !q->tri.base.overflow && !r.base.calls &&
	      !ioctl(fd, UP_PRE_DIRECT_LANE, &lane) && lane == pair->lane, "replacement retire");
	for (unsigned i = 0; i < 4; i++) {
		const struct up_pre_stats *s = queues[i];

		check(s->selected == 1536 && s->queued == 1536 && !s->taken &&
		      !s->isolated && !s->dropped && !s->direct && !s->kswapd &&
		      !s->reclaimed && !s->fallback, "replacement not idle");
	}
	check(!close(fd), "replacement close");
	pair->retired = stamp_ns();
}

#define RESTART_LOG "/quota-restart.log"

static void restart_pool_daemon(struct concurrent_pair *pair, unsigned side)
{
	uint64_t deadline = stamp_ns() + UINT64_C(500000000);

	region_launch = pair->saved_region;
	pair->replacement = launch_at("tail-half", 1, side, RESTART_LOG,
				      scope_group[side], trim_initial ? "--volume-start" : "--volume-auto");
	if (inherit_heat)
		check(!close(heat_pipe[0]), "close heat reader");
	check(!close(pair->saved_region), "close saved region");
	region_launch = -1;
	while (!staged_in(RESTART_LOG, side, 1)) {
		check(stamp_ns() < deadline, "replacement daemon stage");
		usleep(2000);
	}
	pair->committed = stamp_ns();
}

static void concurrent_run(struct concurrent_pair *pair, const int cg[2],
			   struct scope_point points[3], struct dual_worker w[2], uint64_t start, int ctl, int retry)
{
	const unsigned allocation = allocation_pages * PAGE;
	static const char request[] = "2097152 swappiness=100";
	static struct scope_point intermediate;
	int ready[2], go[2], next[2] = {-1, -1};

	if (pair->primary)
		check(!pipe2(next, O_CLOEXEC), "peer barrier");

	pair->result = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
			    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	check(pair->result != MAP_FAILED && !pipe2(ready, O_CLOEXEC) && !pipe2(go, O_CLOEXEC),
	      "concurrent barrier");
	for (unsigned i = 0; i < 2; i++) {
		struct stat st;

		check(!fstat(cg[i], &st) && st.st_ino, "concurrent cgroup");
		pair->inode[i] = st.st_ino;
		pair->pid[i] = fork();
		check(pair->pid[i] >= 0, "fork writer");
		if (!pair->pid[i]) {
			struct concurrent_write *r = &pair->result[i];
			cpu_set_t cpus;

			if (track_actions) {
				unsigned char vec;

				for (unsigned j = 0; j < 2; j++)
					check(mincore(w[j].file, PAGE, &vec) == -1 && errno == ENOMEM,
					      "writer inherited file mapping");
			}
			close(ready[0]);
			close(go[1]);
			CPU_ZERO(&cpus);
			CPU_SET(i, &cpus);
			check(!sched_setaffinity(0, sizeof(cpus), &cpus), "writer pin");
			const char *usage = i ? SCOPE_B "memory.current" : CG "memory.current";
			char text[32];
			volatile unsigned char *extra = NULL;
			const char *payload = request;
			if (pair->direct) {
				r->before = value(usage);
				check(r->before > 512 * PAGE, "concurrent baseline");
				r->limit = pair->charge ? r->before + 256 * PAGE : r->before - 512 * PAGE;
				if (fixed_limit && !pair->follow) {
					/* The two original arrays each occupy PAGES pages. */
					r->limit = (2 * PAGES + 256) * PAGE;
					check(r->before >= 2 * PAGES * PAGE && r->before < r->limit,
					      "fixed baseline");
				}
				snprintf(text, sizeof(text), "%lu", r->limit);
				payload = text;
			}
			int fd = openat(cg[i], pair->direct ? "memory.max" : "memory.reclaim",
					O_WRONLY | O_CLOEXEC);

			check(fd >= 0 && sched_getcpu() == (int)i, "writer ready");
			if (pair->charge) {
				extra = mmap(NULL, allocation, PROT_READ | PROT_WRITE,
					     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
				check(extra != MAP_FAILED && write(fd, payload, strlen(payload)) ==
				      (ssize_t)strlen(payload), "arm charge");
				prepare_stack();
				control(i ? SCOPE_B "cgroup.procs" : CG "cgroup.procs", "0");
			}
			if (ctl >= 0)
				check(!ioctl(ctl, direct_burst && !miss_probe ? UP_PRE_DIRECT_BURST_BEGIN :
					     pair->direct && retry ? UP_PRE_DIRECT_RETRY_BEGIN :
					     pair->direct ? UP_PRE_DIRECT_BUSY_BEGIN :
					     retry ? UP_PRE_RETRY_BEGIN : UP_PRE_BUSY_BEGIN), "begin writer probe");
			r->ready = stamp_ns();
			signal_fd(ready[1]);
			close(ready[1]);
			if (pair->primary && i == (unsigned)touch_side)
				await_fd(next[0]);
			else
				await_fd(go[0]);
			uint64_t begin = stamp_ns();
			if (during && !pair->follow)
				__atomic_store_n(&readers[i].state, 1, __ATOMIC_RELEASE);
			ssize_t n;
			if (pair->charge) {
				for (unsigned j = 0; j < allocation; j += PAGE)
					extra[j] = tag(j + i);
				n = allocation;
			} else {
				n = write(fd, payload, strlen(payload));
			}
			int error = n < 0 ? errno : 0;
			if (during && !pair->follow)
				__atomic_store_n(&readers[i].state, 2, __ATOMIC_RELEASE);
			uint64_t end = stamp_ns();

			if (ctl >= 0) {
				struct up_writer_burst empty;
				unsigned long cmd = direct_burst && !miss_probe ? UP_PRE_DIRECT_BURST_END :
						    pair->direct && retry ? UP_PRE_DIRECT_RETRY_END :
						    pair->direct ? UP_PRE_DIRECT_BUSY_END :
						    retry ? UP_PRE_RETRY_END : UP_PRE_BUSY_END;
				unsigned long wrong = pair->direct || retry ? UP_PRE_BUSY_END : UP_PRE_RETRY_END;
				r->retry = retry;
				if (direct_burst && !miss_probe)
					check(ioctl(ctl, UP_PRE_DIRECT_RETRY_END, &empty) == -1 &&
					      errno == ESTALE, "direct_burst identity");
				if (pair->direct && retry)
					check(ioctl(ctl, UP_PRE_DIRECT_BUSY_END, &empty) == -1 &&
					      errno == ESTALE && ioctl(ctl, UP_PRE_RETRY_END, &empty) == -1 &&
					      errno == ESTALE, "direct retry identity");

				check(ioctl(ctl, wrong, &empty) == -1 && errno == ESTALE &&
				      !ioctl(ctl, cmd, &r->record) &&
				      r->record.base.busy.pid == (unsigned)getpid() && r->record.base.busy.cpu == i &&
				      ioctl(ctl, cmd, &empty) == -1 && errno == ESTALE,
				      "end writer probe");
			}
			if (pair->charge) {
				control("/sys/fs/cgroup/cgroup.procs", "0");
				for (unsigned j = 0; j < allocation; j += PAGE)
					check(extra[j] == tag(j + i), "charge content");
				const char *stat = i ? SCOPE_B "memory.stat" : CG "memory.stat";

				r->anon = counter(stat, "anon");
				r->cached = counter(stat, "swapcached");
			}
			if (pair->direct)
				r->after = value(usage);
			r->start = begin;
			r->end = end;
			r->n = n;
			r->error = error;
			check(!close(fd) && sched_getcpu() == (int)i, "writer close");
			_exit(0);
		}
	}
	close(ready[1]);
	close(go[0]);
	await_fd(ready[0]);
	await_fd(ready[0]);
	close(ready[0]);
	check(pair->inode[0] != pair->inode[1], "distinct scope");
	scope_sample(&points[0], w);
	if (pair->follow) {
		memset(demoted, 0, sizeof(demoted));
		memset(anon_changes, 0, sizeof(anon_changes));
	} else if (page_flags)
		sample_active_files(w, 0);
	if (anon_map && !pair->follow)
		sample_anon_flags(&points[0], 0);
	for (unsigned i = 0; i < 2; i++)
		check(ticket_staged(i, 1) == 2U + shift_heat + pair->follow - (roll_pair && i == (unsigned)roll_side) &&
		      stamp_ns() - start < UINT64_C(2500000000) + (shift_heat + pair->follow) * UINT64_C(1400000000),
		      "concurrent live generation");
	if (during && !pair->follow)
		for (unsigned i = 0; i < 2; i++) {
			signal_fd(w[i].resume);
			await_fd(w[i].touched);
		}
	pair->release = stamp_ns();
	if (pair->primary) {
		unsigned peer = touch_side;
		siginfo_t info = {};

		check(!close(next[0]), "close peer gate");
		signal_fd(go[1]);
		check(!close(go[1]) && join(pair->pid[1-peer]), "first writer exit");
		check(!kill(pair->primary, SIGTERM) &&
		      !waitid(P_PID, pair->primary, &info, WEXITED | WNOWAIT) &&
		      info.si_code == CLD_EXITED && !info.si_status, "first daemon exit");
		pair->exit_ns = stamp_ns();
		wait_idle();
		pair->mid = &intermediate;
		scope_sample(pair->mid, w);
		scope_unchanged(&points[0].side[peer], &pair->mid->side[peer]);
		check(ticket_staged(peer, 1) == 5, "peer still live");
		int fresh = rebind_pool ? replace_pool(pair, cg[1-peer], 1-peer) : -1;

		if (restart_pool)
			restart_pool_daemon(pair, 1-peer);
		pair->resume_ns = stamp_ns();
		signal_fd(next[1]);
		check(!close(next[1]) && join(pair->pid[peer]), "peer writer exit");
		if (rebind_pool)
			retire_replacement(pair, fresh);
		if (restart_pool && !resume_pool) {
			check(!kill(pair->replacement, SIGTERM) &&
			      !waitid(P_PID, pair->replacement, &info, WEXITED | WNOWAIT) &&
			      info.si_code == CLD_EXITED && !info.si_status, "replacement exit");
			pair->retired = stamp_ns();
		}
	} else {
		check(write(go[1], "RR", 2) == 2 && !close(go[1]), "release writers");
		for (unsigned i = 0; i < 2; i++)
			check(join(pair->pid[i]), "join writer");
	}
	if (during && !pair->follow)
		for (unsigned i = 0; i < 2; i++)
			await_fd(w[i].touched);
	if (pair->direct) {
		control(CG "memory.max", "max");
		control(SCOPE_B "memory.max", "max");
	}
	wait_idle();
	scope_sample(&points[1], w);
	if (pair->mid)
		scope_unchanged(&pair->mid->side[1-touch_side], &points[1].side[1-touch_side]);
	if (page_flags)
		sample_active_files(w, 1);
	if (anon_map)
		sample_anon_flags(&points[1], 1);
}

static void concurrent_report(const struct concurrent_pair *pair)
{
	const struct concurrent_write *r = pair->result;

	if (tight_history && !pair->follow)
		puts("MIX_PRIME sides=2 start=1024 pages=256");
	if (four_cpus && !pair->follow)
		printf("MIX_CPUS online=4 reader0=%u reader1=%u\n", readers[0].cpu, readers[1].cpu);
	if (during && !pair->follow)
		for (unsigned i = 0; i < 2; i++)
			printf("MIX_DURING side=%u passes=%u anon=192 file=192 first_ns=%llu last_ns=%llu\n",
			       i, readers[i].passes, (unsigned long long)readers[i].first,
			       (unsigned long long)readers[i].last);
	if (pair->primary) {
		printf("MIX_HANDOFF first=%d peer=%d exit_ns=%llu resume_ns=%llu\n",
		       1-touch_side, touch_side, (unsigned long long)pair->exit_ns,
		       (unsigned long long)pair->resume_ns);
		if (rebind_pool)
			printf("MIX_REBIND stale=%llu fresh=%llu slot=%u commit_ns=%llu close_ns=%llu "
			       "queued=6144 taken=0 rejected=1\n", pair->stale, pair->fresh, pair->lane,
			       (unsigned long long)pair->committed, (unsigned long long)pair->retired);
		if (restart_pool)
			printf("MIX_RESTART side=%d old=%d new=%d staged_ns=%llu exit_ns=%llu\n",
			       1-touch_side, pair->primary, pair->replacement,
			       (unsigned long long)pair->committed, (unsigned long long)pair->retired);
		scope_report(3, pair->mid);
	}
	printf("MIX_PAR_GATE ready=2 release_ns=%llu\n", (unsigned long long)pair->release);
	for (unsigned i = 0; i < 2; i++) {
		if (pair->charge)
			printf("MIX_ALLOC side=%u anon=%lu cached=%lu bytes=%zd verified=1\n",
			       i, r[i].anon, r[i].cached, r[i].n);
		if (pair->direct) {
			printf("MIX_PAR_%s side=%u pid=%d cpu=%u cgroup=%llu ready_ns=%llu "
			       "start_ns=%llu end_ns=%llu before=%lu limit=%lu after=%lu written=%zd errno=%d\n",
			       pair->charge ? "CHARGE" : "MAX", i, pair->pid[i], i, pair->inode[i],
			       (unsigned long long)r[i].ready,
			       (unsigned long long)r[i].start, (unsigned long long)r[i].end,
			       r[i].before, r[i].limit, r[i].after, r[i].n, r[i].error);
			continue;
		}
		printf("MIX_PAR_WRITE side=%u pid=%d cpu=%u cgroup=%llu ready_ns=%llu "
		       "start_ns=%llu end_ns=%llu bytes=2097152 swappiness=100 written=%zd errno=%d\n",
		       i, pair->pid[i], i, pair->inode[i], (unsigned long long)r[i].ready,
		       (unsigned long long)r[i].start, (unsigned long long)r[i].end, r[i].n, r[i].error);
	}
	for (unsigned i = 0; i < 2; i++)
		check(r[i].ready <= pair->release && pair->release <= r[i].start &&
		      r[i].start < r[i].end && (pair->direct ? r[i].n > 0 : r[i].n == (ssize_t)strlen("2097152 swappiness=100")) &&
		      !r[i].error, "concurrent write");
	for (unsigned i = 0; i < 2; i++) {
		const struct up_writer_retry *t = &r[i].record.base;
		const struct up_writer_busy *b = &t->busy;

		if (direct_burst && !plain_writer) {
			const __u32 *a = r[i].record.acquired;

			printf("MIX_BURST side=%u first=%u second=%u third=%u fourth=%u\n",
			       i, a[0], a[1], a[2], a[3]);
		}
		if (r[i].retry)
			printf("MIX_RETRY side=%u passes=%u tails=%u first_ns=%llu last_ns=%llu\n",
			       i, t->passes, t->tails, t->first_ns, t->last_ns);

		if (b->pid)
			printf("MIX_BUSY side=%u pid=%u cpu=%u passes=%u tails=%u anon=%llu file=%llu "
			       "active=%llu active_anon=%llu start_ns=%llu end_ns=%llu\n",
			       i, b->pid, b->cpu, b->passes, b->tails, b->anon, b->file, b->active,
			       b->active_anon, b->start_ns, b->end_ns);
	}
	if (pair->primary)
		check(r[1-touch_side].end < pair->exit_ns && pair->exit_ns < pair->resume_ns &&
		      pair->resume_ns <= r[touch_side].start, "post-exit writer order");
	else
		check(r[0].start < r[1].end && r[1].start < r[0].end, "no write overlap");
	check(!munmap(pair->result, PAGE), "writer results");
}
