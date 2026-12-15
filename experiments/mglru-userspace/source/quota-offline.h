// SPDX-License-Identifier: GPL-2.0
/* Run only inside a fresh guest. Preserve the old directory descriptor and
 * both offers across removal so a name match cannot stand in for identity.
 */
static int scope_offline(int ctl, int cg[2], struct dual_worker w[2], unsigned gone)
{
	struct up_quad_reply q[2] = {};
	struct up_proactive_result r;
	struct up_batch_offer offer[UP_QUAD_WINDOWS];
	struct stat old, fresh;
	int fd[2];
	unsigned live = 1 - gone;
	char pid[32];

	for (unsigned i = 0; i < 2; i++) {
		fd[i] = scope_bind(ctl, cg[i], UP_PRE_BIND_SCOPE);
		check(fd[i] >= 0 && read(fd[i], offer, sizeof(offer)) == sizeof(offer),
		      "sibling offer");
		for (unsigned j = 0; j < UP_QUAD_WINDOWS; j++) {
			check(offer[j].limit >= 384 && offer[j].count >= 384, "scope capacity");
			q[i].masks[j].seq = offer[j].seq;
			memset(q[i].masks[j].mask, 0xff, 6 * sizeof(__u64));
		}
		for (unsigned b = 1; b <= 512; b++) {
			q[i].age[b] = q[i].age_anon[b] = (b + 1) / 2;
			if (b >= 2) {
				q[i].anon[b] = b / 2;
				q[i].file[b] = b - b / 2;
			}
		}
	}
	check(!fstat(cg[gone], &old), "old identity");
	snprintf(pid, sizeof(pid), "%d", w[gone].pid);
	control("/sys/fs/cgroup/cgroup.procs", pid);
	check(!rmdir(scope_group[gone]) && !mkdir(scope_group[gone], 0755) &&
	      !stat(scope_group[gone], &fresh) && old.st_ino != fresh.st_ino, "recreate group");
	check(write(fd[gone], &q[gone], sizeof(q[0])) < 0 && errno == ESTALE,
	      "offline old offer");
	check(ioctl(fd[gone], UP_PRE_PROACTIVE_RETIRE, &r) < 0 && errno == EINVAL &&
	      !close(fd[gone]), "uncommitted old offer");
	check(write(fd[live], &q[gone], sizeof(q[0])) < 0 && errno == ESTALE,
	      "wrong sibling sequence");
	check(write(fd[live], &q[live], sizeof(q[0])) == sizeof(q[0]), "surviving offer");
	int replacement = open(scope_group[gone], O_DIRECTORY | O_RDONLY | O_CLOEXEC);

	check(replacement >= 0 && scope_bind(ctl, replacement, UP_PRE_BIND_SCOPE) < 0 &&
	      errno == EAGAIN && !close(replacement), "empty replacement");
	check(!ioctl(fd[live], UP_PRE_PROACTIVE_RETIRE, &r) && !r.base.quad.tri.base.count &&
	      !r.base.calls && !close(fd[live]), "survivor retire");
	const struct up_pre_stats *stats[] = { &r.base.quad.tri.base.anon, &r.base.quad.tri.base.file,
					       &r.base.quad.tri.active, &r.base.quad.active_anon };
	for (unsigned i = 0; i < 4; i++)
		check(stats[i]->selected == 1536 && stats[i]->queued == 1536 &&
		      !stats[i]->taken && !r.proactive[i], "survivor balance");
	printf("MIX_OFFLINE removed=%u old=%llu fresh=%llu stale=2 empty=11 survivor=%u seq0=%llu seq1=%llu queued=6144\n",
	       gone, (unsigned long long)old.st_ino, (unsigned long long)fresh.st_ino,
	       live, (unsigned long long)q[0].masks[0].seq, (unsigned long long)q[1].masks[0].seq);
	for (unsigned i = 0; i < 2; i++) {
		signal_fd(w[i].resume);
		check(join(w[i].pid) && !close(cg[i]), "offline content");
		printf("MIX_SCOPE_READ side=%u data_ok=1\n", i);
	}
	check(!close(ctl) && !rmdir(SCOPE_B), "offline cleanup");
	return 0;
}

/* Both daemons have already submitted generation two. Sample only after
 * recreation, so the empty directory counters and old worker residency
 * describe different objects throughout both samples.
 */
static int scope_survive(int ctl, int cg[2], struct dual_worker w[2], unsigned gone,
			 pid_t daemon[2], struct scope_point p[3])
{
	unsigned live = 1 - gone;
	struct stat old, fresh;
	char pid[32];

	check(!fstat(cg[gone], &old), "committed old identity");
	snprintf(pid, sizeof(pid), "%d", w[gone].pid);
	control("/sys/fs/cgroup/cgroup.procs", pid);
	check(!rmdir(scope_group[gone]) && !mkdir(scope_group[gone], 0755) &&
	      !stat(scope_group[gone], &fresh) && old.st_ino != fresh.st_ino, "committed recreate");
	scope_sample(&p[0], w);
	check(ticket_staged(0, 1) == 2 && ticket_staged(1, 1) == 2, "both committed");
	struct scope_write result = scope_send(live);

	wait_idle();
	scope_sample(&p[1], w);
	for (unsigned i = 0; i < 2; i++)
		check(!kill(daemon[i], SIGTERM), "survivor stop");
	printf("MIX_SURVIVE removed=%u old=%llu fresh=%llu writer=%u written=%zd errno=%d elapsed_ns=%llu\n",
	       gone, (unsigned long long)old.st_ino, (unsigned long long)fresh.st_ino,
	       live, result.n, result.error, (unsigned long long)result.ns);
	scope_report(0, &p[0]);
	scope_report(1, &p[1]);
	scope_changes(&p[0], &p[1], live);
	scope_unchanged(&p[0].side[gone], &p[1].side[gone]);
	for (unsigned i = 0; i < 2; i++) {
		printf("MIX_SCOPE_LOG side=%u\n", i);
		report_quota(daemon[i], value(i ? SCOPE_B "memory.current" : CG "memory.current"), pair_logs[i]);
		check(!close(cg[i]), "close old group");
	}
	for (unsigned i = 0; i < 2; i++) {
		signal_fd(w[i].resume);
		check(join(w[i].pid), "survivor data");
		printf("MIX_SCOPE_READ side=%u data_ok=1\n", i);
	}
	check(!close(ctl) && !rmdir(SCOPE_B), "survivor cleanup");
	return 0;
}

/* Replace just one daemon. The sibling keeps its second ticket while the
 * new daemon serves its first. Both must be live at the first write.
 */
static int scope_rolling(int ctl, int cg[2], struct dual_worker w[2], unsigned gone,
			 pid_t daemon[2], struct scope_point p[3], struct dual_worker old_worker,
			 unsigned long long old, unsigned long long fresh)
{
	unsigned live = 1 - gone;
	struct scope_write results[2];
	struct concurrent_pair pair = {};
	uint64_t start = stamp_ns();
	int replacement = open(scope_group[gone], O_DIRECTORY | O_RDONLY | O_CLOEXEC);

	check(replacement >= 0 && scope_bind(ctl, replacement, UP_PRE_BIND_SCOPE) == -1 &&
	      errno == EBUSY, "both slots occupied");
	check(!kill(daemon[gone], SIGTERM), "old stop only");
	printf("MIX_ROLL removed=%u old=%llu fresh=%llu busy=1\n", gone, old, fresh);
	report_quota(daemon[gone], value(gone ? SCOPE_B "memory.current" : CG "memory.current"),
		     pair_logs[gone]);
	check(!unlink(pair_logs[gone]), "rotate old log");
	daemon[gone] = launch_at("proactive-aa-75", 1, 0, pair_logs[gone], scope_group[gone], roll_pair ? "--lane-scope" : "--scope");
	while (!ticket_staged(gone, 1)) {
		check(stamp_ns() - start < UINT64_C(500000000), "first replacement generation");
		usleep(2000);
	}
	check(scope_bind(ctl, replacement, UP_PRE_BIND_SCOPE) == -1 && errno == EBUSY,
	      "replacement and survivor staged");
	check(!close(cg[gone]), "close removed group");
	cg[gone] = replacement;
	if (roll_pair)
		concurrent_run(&pair, cg, p, w, start, ctl, 0);
	else
		scope_sample(&p[0], w);
	for (unsigned i = 0; !roll_pair && i < 2; i++) {
		unsigned side = i ? live : gone;

		check(ticket_staged(side, 1) == (i ? 2U : 1U), "writer generation");
		results[i] = scope_send(side);
		wait_idle();
		scope_sample(&p[i+1], w);
		scope_unchanged(&p[i].side[1-side], &p[i+1].side[1-side]);
	}
	for (unsigned i = 0; i < 2; i++)
		check(!kill(daemon[i], SIGTERM), "rolling stop");
	scope_report(0, &p[0]);
	if (roll_pair) {
		concurrent_report(&pair);
		scope_report(1, &p[1]);
		scope_changes(&p[0], &p[1], -1);
	}
	for (unsigned i = 0; !roll_pair && i < 2; i++) {
		unsigned side = i ? live : gone;

		printf("MIX_SCOPE_WRITE side=%u bytes=2097152 swappiness=100 written=%zd "
		       "errno=%d elapsed_ns=%llu\n", side, results[i].n, results[i].error,
		       (unsigned long long)results[i].ns);
		scope_report(i+1, &p[i+1]);
		scope_changes(&p[i], &p[i+1], side);
	}
	for (unsigned i = 0; i < 2; i++) {
		printf("MIX_SCOPE_LOG side=%u\n", i);
		report_quota(daemon[i], value(i ? SCOPE_B "memory.current" : CG "memory.current"), pair_logs[i]);
		check(!close(cg[i]), "rolling fd close");
	}
	signal_fd(old_worker.resume);
	check(join(old_worker.pid), "rolling original");
	puts("MIX_ORIGINAL data_ok=1");
	for (unsigned i = 0; i < 2; i++) {
		signal_fd(w[i].resume);
		check(join(w[i].pid), "rolling read");
		printf("MIX_SCOPE_READ side=%u data_ok=1\n", i);
	}
	check(!close(ctl) && !rmdir(SCOPE_B), "rolling cleanup");
	return 0;
}

/* A third disk range isolates the new workload. RECREATE and REPLACE retain
 * old tickets during native reclaim. REBIND explicitly binds a new daemon.
 */
static int scope_recreate(int ctl, int disk, int cg[2], struct dual_worker w[2],
			  unsigned gone, pid_t daemon[2], struct scope_point p[3], enum scope_mode mode)
{
	const char *request = mode != SCOPE_RECREATE ? "2097152 swappiness=100" : "2097152 swappiness=0";
	pid_t rebound = -1;
	struct dual_worker old_worker = w[gone];
	struct stat old, fresh;
	char pid[32];
	int fd;

	check(!fstat(cg[gone], &old), "original identity");
	snprintf(pid, sizeof(pid), "%d", old_worker.pid);
	control("/sys/fs/cgroup/cgroup.procs", pid);
	check(!rmdir(scope_group[gone]) && !mkdir(scope_group[gone], 0755) &&
	      !stat(scope_group[gone], &fresh) && old.st_ino != fresh.st_ino, "replacement identity");
	dual_start_at(&w[gone], gone, 2, disk, gone ? SCOPE_B "cgroup.procs" : CG "cgroup.procs");
	scope_ready(gone);
	if (mode == SCOPE_ROLLING)
		return scope_rolling(ctl, cg, w, gone, daemon, p, old_worker, old.st_ino, fresh.st_ino);
	if (mode == SCOPE_REBIND) {
		for (unsigned i = 0; i < 2; i++)
			check(!kill(daemon[i], SIGTERM), "old stop before rebind");
		for (unsigned i = 0; i < 2; i++) {
			printf("MIX_SCOPE_LOG side=%u\n", i);
			report_quota(daemon[i], value(i ? SCOPE_B "memory.current" : CG "memory.current"), pair_logs[i]);
			check(!unlink(pair_logs[i]), "remove old log");
		}
		uint64_t start = stamp_ns();
		rebound = launch_at("proactive-aa-75", 1, 0, pair_logs[gone], scope_group[gone], "--scope");
		while (ticket_staged(gone, 1) != 2) {
			check(stamp_ns() - start < UINT64_C(2200000000), "rebind generation");
			usleep(5000);
		}
	}
	fd = open(gone ? SCOPE_B "memory.reclaim" : CG "memory.reclaim", O_WRONLY | O_CLOEXEC);
	check(fd >= 0, "replacement reclaim");
	scope_sample(&p[0], w);
	check(ticket_staged(gone, 1) == 2 && (mode == SCOPE_REBIND || ticket_staged(1-gone, 1) == 2),
	      "target tickets staged");
	ssize_t n = write(fd, request, strlen(request));

	check(n == (ssize_t)strlen(request) && !close(fd), "replacement write");
	wait_idle();
	scope_sample(&p[1], w);
	if (mode == SCOPE_REBIND)
		check(!kill(rebound, SIGTERM), "rebound stop");
	else
		for (unsigned i = 0; i < 2; i++)
			check(!kill(daemon[i], SIGTERM), "old ticket stop");
	printf("MIX_RECREATE removed=%u old=%llu fresh=%llu bytes=2097152 swappiness=%u written=%zd\n",
	       gone, (unsigned long long)old.st_ino, (unsigned long long)fresh.st_ino, mode != SCOPE_RECREATE ? 100U : 0U, n);
	scope_report(0, &p[0]);
	scope_report(1, &p[1]);
	scope_changes(&p[0], &p[1], gone);
	scope_unchanged(&p[0].side[1-gone], &p[1].side[1-gone]);
	for (unsigned i = 0; i < 2; i++) {
		if (mode != SCOPE_REBIND || i == gone) {
			printf("MIX_SCOPE_LOG side=%u\n", i);
			report_quota(mode == SCOPE_REBIND ? rebound : daemon[i],
				     value(i ? SCOPE_B "memory.current" : CG "memory.current"), pair_logs[i]);
		}
		check(!close(cg[i]), "old fd close");
	}
	signal_fd(old_worker.resume);
	check(join(old_worker.pid), "old data");
	puts("MIX_ORIGINAL data_ok=1");
	for (unsigned i = 0; i < 2; i++) {
		signal_fd(w[i].resume);
		check(join(w[i].pid), "replacement data");
		printf("MIX_SCOPE_READ side=%u data_ok=1\n", i);
	}
	check(!close(ctl) && !rmdir(SCOPE_B), "replacement cleanup");
	return 0;
}
