// SPDX-License-Identifier: GPL-2.0
/* Independent direct-pressure tickets for siblings on node zero. */
static void region_guards(int ctl, int ticket, const struct up_batch_offer *q)
{
	struct up_pre_indices ix = { .window = 0, .seq = q[0].seq };
	unsigned long region_cmd = sample_anon ? UP_PRE_REGION_YOUNG : UP_PRE_REGION_INDICES;
	int holder = ioctl(ctl, UP_PRE_REGION_CREATE);
	pid_t child;

	check(holder >= 0, "empty region");
	ix.fd = holder;
	check(ioctl(ticket, region_cmd, &ix) == -1 && errno == ESTALE, "empty binding");
	child = fork();
	check(child >= 0, "fork temporary region");
	if (!child) {
		void *page = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
		struct up_anon_region in = { .start = (uintptr_t)page, .pages = 1 };

		_exit(page == MAP_FAILED || ioctl(holder, UP_PRE_REGION_SET, &in));
	}
	check(join(child) && ioctl(ticket, region_cmd, &ix) == -1 &&
	      errno == ESTALE && !close(holder), "exited region");
	ix.fd = ctl;
	check(ioctl(ticket, region_cmd, &ix) == -1 && errno == EACCES, "wrong region type");
	ix.fd = region_fds[1];
	check(ioctl(ticket, region_cmd, &ix) == -1 && errno == EXDEV, "peer region");
	ix.fd = region_fds[0];
	if (sample_file) {
		check(ioctl(ticket, UP_PRE_FILE_YOUNG, &ix) == -1 && errno == EOPNOTSUPP, "anon window");
		ix.window = 4;
		ix.seq = q[4].seq;
		ix.fd = ctl;
		check(ioctl(ticket, UP_PRE_FILE_YOUNG, &ix) == -1 && errno == EACCES, "wrong file region");
		ix.fd = region_fds[1];
		check(ioctl(ticket, UP_PRE_FILE_YOUNG, &ix) == -1 && errno == EXDEV, "other mapping");
		ix.fd = region_fds[0];
		check(!ioctl(ticket, UP_PRE_FILE_YOUNG, &ix) && ix.count == 64, "file sample");
		ix.window = 0;
		ix.seq = q[0].seq;
	}
	ix.seq++;
	check(ioctl(ticket, region_cmd, &ix) == -1 && errno == ESTALE, "stale anon seq");
	ix.seq = q[4].seq;
	ix.window = 4;
	check(ioctl(ticket, region_cmd, &ix) == -1 && errno == EOPNOTSUPP, "file window");
	ix.seq = q[8].seq;
	ix.window = 8;
	check(ioctl(ticket, region_cmd, &ix) == -1 && errno == EOPNOTSUPP,
	      "active file window");
	ix.seq = q[12].seq;
	ix.window = 12;
	check(!ioctl(ticket, region_cmd, &ix) && ix.count == 64, "active region");
}

/* Every negative uses the same offer and a single change from a valid reply. */
static void volume_guards(int ctl, int cg)
{
	struct up_batch_offer q[UP_QUAD_WINDOWS];
	struct up_direct_reply d = { .tail_pages = 32 };
	int fd = scope_bind(ctl, cg, UP_PRE_BIND_DIRECT_VOLUME);

	check(fd >= 0 && read(fd, q, sizeof(q)) == sizeof(q), "volume offer");
	if (meter_try) {
		struct up_direct_misses misses;
		unsigned lane;

		if (show_lane)
			check(ioctl(fd, UP_PRE_DIRECT_LANE, &lane) == -1 && errno == EOPNOTSUPP,
			      "ordinary ticket lane");

		check(ioctl(fd, UP_PRE_DIRECT_MISSES, &misses) == -1 && errno == EOPNOTSUPP,
		      "no meter on ordinary ticket");
	}
	for (unsigned w = 0; w < UP_QUAD_WINDOWS; w++) {
		check(q[w].count == 512 && q[w].limit == 384, "volume size");
		d.base.masks[w].seq = q[w].seq;
		memset(d.base.masks[w].mask, 255, 384 / 8);
	}
	for (unsigned b = 1; b <= 512; b++) {
		d.base.file[b] = (b + 1) / 2;
		d.base.age[b] = d.base.age_anon[b] = b;
	}
	if (use_region)
		region_guards(ctl, fd, q);
	if (active_map) {
		struct up_pre_indices ix = { .window = 4, .seq = q[4].seq };

		check(ioctl(fd, UP_PRE_ACTIVE_INDICES, &ix) < 0 && errno == EOPNOTSUPP,
		      "active query on inactive");
		ix.window = 8;
		ix.seq = q[8].seq;
		check(ioctl(fd, UP_PRE_INDICES, &ix) < 0 && errno == EOPNOTSUPP,
		      "inactive query on active");
		ix.seq++;
		check(ioctl(fd, UP_PRE_ACTIVE_INDICES, &ix) < 0 && errno == ESTALE,
		      "stale active offer");
	}
	check(write(fd, &d, sizeof(d.base)) == -1 && errno == EMSGSIZE, "short volume");
	for (unsigned i = 0; i < 3; i++) {
		d.base.file[511] = (unsigned[]){ 0, 255, 512 }[i];
		check(write(fd, &d, sizeof(d)) == -1 && errno == EINVAL, "invalid volume");
	}
	d.base.file[511] = 256;
	for (unsigned i = 0; i < 2; i++) {
		d.tail_pages = i ? 33 : 0;
		check(write(fd, &d, sizeof(d)) == -1 && errno == EINVAL, "tail range");
	}
	d.tail_pages = 32;
	d.reserved[2] = 1;
	check(write(fd, &d, sizeof(d)) == -1 && errno == EINVAL, "reserved volume");
	d.reserved[2] = 0;
	check(write(fd, &d, sizeof(d)) == sizeof(d), "half volume");
	if (use_region) {
		struct up_pre_indices ix = { .window = 0, .seq = q[0].seq, .fd = region_fds[0] };

		check(ioctl(fd, sample_anon ? UP_PRE_REGION_YOUNG : UP_PRE_REGION_INDICES, &ix) == -1 && errno == ESTALE,
		      "region after commit");
		if (sample_file) {
			ix.window = 8;
			ix.seq = q[8].seq;
			check(ioctl(fd, UP_PRE_FILE_YOUNG, &ix) == -1 && errno == ESTALE,
			      "file sample after commit");
		}
	}
	check(!close(fd), "close volume");
}

static void direct_guards(int ctl, const int cg[2])
{
	int fd = scope_bind(ctl, cg[0], UP_PRE_BIND_DIRECT_SCOPE);

	check(fd >= 0 && scope_bind(ctl, cg[0], UP_PRE_BIND_DIRECT_SCOPE) < 0 &&
	      errno == EBUSY, "direct duplicate");
	check(scope_bind(ctl, cg[1], UP_PRE_BIND_SCOPE) < 0 && errno == EBUSY &&
	      scope_bind(ctl, cg[1], UP_PRE_BIND_NODE) < 0 && errno == EBUSY &&
	      !close(fd), "direct excludes proactive");
	fd = scope_bind_at(ctl, cg[1], UP_PRE_BIND_SCOPE, split_nodes);
	check(fd >= 0 && scope_bind(ctl, cg[0], UP_PRE_BIND_DIRECT_SCOPE) < 0 &&
	      errno == EBUSY && !close(fd), "proactive excludes direct");
}

static void publish_exclusions(void)
{
	int len = protect_anon && !sample_anon ? 4096 : 2048;
	int fd = open("/exclusions.tmp", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);

	check(fd >= 0 && write(fd, application_bits, len) == len && !close(fd) &&
	      !rename("/exclusions.tmp", "/exclusions"), "publish exclusions");
}

static void direct_presence(const struct scope_point *point, unsigned side, enum scope_mode mode)
{
	if (mode >= SCOPE_DIRECT_TOUCH) {
		unsigned reads = 0, lost = 0;
		for (unsigned i = 0; i < COLD; i++) {
			unsigned page = side * PAGES + i;

			if (application_bits ? !(application_bits[page / 8] & (1U << (page % 8))) : i % 16)
				continue;
			reads++;
			lost += !point->side[side].file[i];
		}
		if (reset_refs && !renew)
			printf("MIX_EPOCH side=%u resets=%d\n", side, shift_heat+1);
		if (cool_anon && !sample_anon)
			printf("MIX_COLD side=%u phase=2 first=%u stride=32 pages=%u\n",
			       side, 3 + 5 * side, COLD / 32);
		printf("MIX_TOUCH side=%u stride=%u reads=%u lost=%u\n", side,
		       application_bits ? 0U : 16U, reads, lost);
	}
	if (page_flags)
		report_demotions(side);
	if (mode >= SCOPE_DIRECT_STRIDE) {
		for (unsigned j = 0; j < PAGES; j += 512) {
			printf("MIX_ABSENT side=%u start=%u mask=", side, j);
			for (unsigned k = 0; k < 512; k += 64) {
				uint64_t mask = 0;
				for (unsigned b = 0; b < 64; b++)
					if (!point->side[side].file[j+k+b])
						mask |= UINT64_C(1) << b;
				printf("%016llx", (unsigned long long)mask);
			}
			putchar('\n');
		}
	}
}

/* The fixture owns a single-threaded child sleeping on the resume pipe.
 * Parse /proc/PID/stat after the final ')' to skip the comm field.
 */
static void direct_faults(pid_t pid, unsigned phase, unsigned side)
{
	char path[64], line[1024], *end;
	unsigned long minor, major;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%d/stat", pid);
	f = fopen(path, "r");
	check(f && fgets(line, sizeof(line), f) && !fclose(f), "worker stat");
	end = strrchr(line, ')');
	check(end && sscanf(end+1, " %*c %*s %*s %*s %*s %*s %*s %lu %*s %lu",
			    &minor, &major) == 2, "worker faults");
	printf("MIX_TASK phase=%u side=%u minor=%lu major=%lu\n", phase, side, minor, major);
}

/* Both workers pause after each byte-checked mapping. */
static void direct_restore(struct dual_worker w[2], struct scope_point p[3])
{
	static const char *const keys[] = {
		"pgfault", "pgmajfault", "workingset_refault_anon",
		"workingset_refault_file", "pswpin", "pgscan_direct",
	};

	unsigned last = 2 + revisit;

	for (unsigned phase = 0; phase <= last; phase++) {
		for (unsigned i = 0; phase && i < 2; i++) {
			signal_fd(w[i].resume);
			await_fd(w[i].touched);
			if (phase == last)
				close(w[i].touched);
		}
		wait_idle();
		/* Small deltas can stay per-CPU until periodic memcg flush. */
		if ((revisit && phase == 1) || ((normal_policy || choice_mode) && phase == 2))
			usleep(2500000);
		memset(&p[2], 0, sizeof(p[2]));
		scope_sample(&p[2], w);
		for (unsigned i = 0; i < 2; i++) {
			const struct scope_side *before = &p[1].side[i], *now = &p[2].side[i];
			unsigned long stats[SCOPE_N(keys)];

			for (unsigned j = 0; j < PAGES; j++) {
				unsigned reads = i == (unsigned)touch_side ? 48 : COLD / 16;
				int repeat = revisit && phase >= 1;
				int anon_read = phase >= last-1 || (repeat && j % 32 == 19 + 5*i);
				int file_read = phase == last ||
					(repeat && j/16 < reads && j == prior_index(i, j/16));

				check(anon_read ? now->pte[j] >> 62 == 2 : now->pte[j] == before->pte[j],
				      "readback anonymous position");
				check(now->file[j] == (file_read ? 1 : before->file[j]),
				      "readback file position");
			}
			if (revisit)
				direct_faults(w[i].pid, phase, i);
			zone_keys(i ? SCOPE_B "memory.stat" : CG "memory.stat", keys, SCOPE_N(keys), stats);
			printf("MIX_RESTORE phase=%u side=%u present=%u resident=%u",
			       phase, i, now->present, now->resident);
			for (unsigned k = 0; k < SCOPE_N(keys); k++)
				printf(" %s=%lu", keys[k], stats[k]);
			putchar('\n');
		}
	}
}

/* Keep frame identity local to the disposable guest. */
static uint64_t file_target(struct dual_worker *w, int active)
{
	uint64_t pte, flags, frame;
	off_t off = ((uintptr_t)w->file / PAGE + 1024) * sizeof(pte);
	int fd = open("/proc/kpageflags", O_RDONLY | O_CLOEXEC);

	check(fd >= 0 && pread(w->pm, &pte, sizeof(pte), off) == sizeof(pte) &&
	      pte >> 61 == 5, "target present file PTE");
	frame = pte & ((UINT64_C(1) << 55) - 1);
	check(frame && pread(fd, &flags, sizeof(flags), frame * sizeof(flags)) == sizeof(flags) &&
	      (flags & (UINT64_C(1) << KPF_LRU)) &&
	      !(flags & ((UINT64_C(1) << KPF_ANON) | (UINT64_C(1) << KPF_UNEVICTABLE))) &&
	      !!(flags & (UINT64_C(1) << KPF_ACTIVE)) == active && !close(fd),
	      "target file activity");
	return frame;
}

static int direct_wave(int ctl, int cg[2], struct dual_worker w[2], unsigned first,
		       struct scope_point p[3], enum scope_mode mode)
{
	pid_t daemon[2];
	unsigned full = first;
	int split = mode != SCOPE_DIRECT;
	static struct scope_point later[3], third[3];
	uint64_t begin = 0, finish = 0;
	static uint64_t first_anon[2][PAGES/64], first_file[2][(PAGES-COLD)/64];
	struct concurrent_pair follow = { .direct = 1, .follow = 1 };
	struct concurrent_pair pair = { .direct = 1, .charge = mode >= SCOPE_DIRECT_CHARGE };
	unsigned long before[2], after[2], limit[2];
	uint64_t start, target = 0;

	if (split)
		first = 0;
	direct_guards(ctl, cg);
	if (volume_test || auto_scan)
		volume_guards(ctl, cg[0]);
	if (application_bits && !sample_file)
		publish_exclusions();
	start = stamp_ns();
	for (unsigned n = 0; n < 2; n++) {
		unsigned i = survive ? (full ^ 1U ^ n) : n;

		if (survive && n)
			usleep(150000);
		region_launch = region_fds[i];
		if (restart_pool && i != full) {
			if (inherit_heat)
				check(!pipe2(heat_pipe, O_CLOEXEC | O_NONBLOCK), "heat pipe");
			follow.saved_region = fcntl(region_launch, F_DUPFD_CLOEXEC, 3);
			check(follow.saved_region >= 0, "preserve authorized region");
		}
		if (file_epoch_map)
			check(ioctl(region_launch, UP_PRE_REGION_ALLOW_FILE_MAP) == -1 &&
			      errno == EXDEV, "foreign file map owner");
		if (rearm)
			check(ioctl(region_launch, UP_PRE_REGION_ALLOW_EPOCH) == -1 && errno == EXDEV,
			      "foreign epoch owner");
		if (renew && !rearm) {
			char path[64];

			snprintf(path, sizeof(path), "/proc/%d/clear_refs", w[i].pid);
			epoch_fd = open(path, O_WRONLY | O_CLOEXEC);
			check(epoch_fd >= 0, "open worker epoch");
		}
		daemon[i] = launch_at(!ratio_test && split && i == full ? "tail-full" : "tail-half", 1, split_nodes ? i : 0,
				      pair_logs[i], scope_group[i],
				      auto_scan ? "--volume-auto" :
				      volume_test ? (i == full ? "--volume-full" : "--volume-trim") :
				      adaptive ? "--ratio-auto" :
				      ratio_test ? (i == full ? "--ratio-high" : "--ratio-low") :
				      mode >= SCOPE_DIRECT_LONG ? "--direct-long" :
				      mode >= SCOPE_DIRECT_BITMAP && (both_readers || i == full) ? "--direct-bitmap" :
				      mode == SCOPE_DIRECT_STRIDE && i == full ? "--direct-stride" :
				      mode >= SCOPE_DIRECT_AUDIT ? "--direct-audit" : "--direct-scope");
		if (inherit_heat && i != full)
			check(!close(heat_pipe[1]), "close heat writer");
		if (renew && !rearm)
			check(!close(epoch_fd), "parent close epoch");
		if (use_region)
			check(!close(region_fds[i]), "parent close region");
		while (!ticket_staged(i, 1)) {
			check(stamp_ns() - start < UINT64_C(500000000), "direct bind");
			usleep(2000);
		}
	}
	for (unsigned phase = 0; application_bits && phase <= (unsigned)shift_heat; phase++) {
		memset(application_bits, 0, protect_anon && !sample_anon ? 4096 : 2048);
		for (unsigned i = 0; i < 2; i++) {
			if (!both_readers && i != full)
				continue;
			signal_fd(w[i].resume);
			await_fd(w[i].touched);
			if (!verify_restore && phase == (unsigned)shift_heat)
				close(w[i].touched);
		}
		if (!sample_file)
			publish_exclusions();
		check(ticket_staged(0, 1) == phase + 1 && ticket_staged(1, 1) == phase + 1,
		      "publish during idle ticket");
		while (ticket_staged(0, 1) != phase + 2 || ticket_staged(1, 1) != phase + 2) {
			check(stamp_ns() - start < UINT64_C(2200000000) + phase * UINT64_C(1400000000),
			      "bitmap refresh");
			usleep(5000);
		}
	}
	while (!application_bits && (ticket_staged(0, 1) != 2 || ticket_staged(1, 1) != 2)) {
		check(stamp_ns() - start < UINT64_C(2200000000), "direct refresh");
		usleep(5000);
	}
	check(scope_bind(ctl, cg[first], UP_PRE_BIND_DIRECT_SCOPE) < 0 &&
	      errno == EBUSY, "direct both occupied");
	if (split_nodes)
		check(scope_bind_at(ctl, cg[1], UP_PRE_BIND_DIRECT_POOL, 1) == -1 &&
		      errno == EBUSY, "third pool refused");
	if (mode >= SCOPE_DIRECT_TOUCH && !application_bits) {
		signal_fd(w[full].resume);
		await_fd(w[full].touched);
		close(w[full].touched);
	}
	if (mode >= SCOPE_DIRECT_PARALLEL) {
		concurrent_run(&pair, cg, p, w, start, (!plain_writer || miss_probe) && mode >= SCOPE_DIRECT_LOCK ? ctl : -1,
			       !miss_probe && mode == SCOPE_DIRECT_RETRY);
	} else {
		scope_sample(&p[0], w);
		for (unsigned i = 0; i < 2; i++) {
			unsigned side = first ^ i;
			const char *max = side ? SCOPE_B "memory.max" : CG "memory.max";
			const char *current = side ? SCOPE_B "memory.current" : CG "memory.current";
			char text[32];

			check(ticket_staged(side, 1) == 2, "direct staged");
			before[i] = value(current);
			check(before[i] > 2 * LEN / 3, "direct baseline");
			limit[i] = before[i] - 512 * PAGE;
			snprintf(text, sizeof(text), "%lu", limit[i]);
			control(max, text);
			after[i] = value(current);
			control(max, "max");
			wait_idle();
			scope_sample(&p[i+1], w);
			scope_unchanged(&p[i].side[1-side], &p[i+1].side[1-side]);
		}
	}
	if (renewal) {
		uint64_t deadline = stamp_ns() + UINT64_C(2200000000);

		while (ticket_staged(0, 1) != 5 || ticket_staged(1, 1) != 5) {
			check(stamp_ns() < deadline, "post-pressure ticket");
			usleep(10000);
		}
	}
	if (track_file)
		target = file_target(&w[touch_side], 0);
	if (late_ref)
		for (unsigned i = 0; i < 2; i++) {
			check(p[1].side[i].file[1024], "late read resident");
			signal_fd(w[i].resume);
			await_fd(w[i].touched);
		}
	if (second_wave) {
		memcpy(first_anon, anon_changes, sizeof(first_anon));
		memcpy(first_file, demoted, sizeof(first_file));
		if (survive)
			follow.primary = daemon[1-full];
		if (rebind_pool)
			follow.controller = ctl;
		concurrent_run(&follow, cg, later, w, start, -1, 0);
		if (resume_pool) {
			const char *max = full ? CG "memory.max" : SCOPE_B "memory.max";
			const char *current = full ? CG "memory.current" : SCOPE_B "memory.current";
			siginfo_t info;
			char text[32];

			before[0] = value(current);
			check(before[0] > LEN, "resume baseline");
			limit[0] = before[0] - (restart_pages ? restart_pages : trim_initial ? 256 : 48) * PAGE;
			snprintf(text, sizeof(text), "%lu", limit[0]);
			begin = stamp_ns();
			control(max, text);
			after[0] = value(current);
			finish = stamp_ns();
			control(max, "max");
			check(!kill(follow.replacement, SIGTERM) &&
			      !waitid(P_PID, follow.replacement, &info, WEXITED | WNOWAIT) &&
			      info.si_code == CLD_EXITED && !info.si_status, "resume exit");
			follow.retired = stamp_ns();
			wait_idle();
			scope_sample(&third[1], w);
			scope_unchanged(&later[1].side[full], &third[1].side[full]);
		}
		if (track_file)
			check(target == file_target(&w[touch_side], rise_file), "target file identity");
		for (unsigned i = 0; i < 2; i++)
			scope_unchanged(&p[1].side[i], &later[0].side[i]);
	}
	for (unsigned i = 0; i < 2; i++)
		if (!survive || i == full)
			check(!kill(daemon[i], SIGTERM), "direct stop");
	if (mode >= SCOPE_DIRECT_PARALLEL) {
		uint64_t last_anon[2][PAGES/64], last_file[2][(PAGES-COLD)/64];

		if (second_wave) {
			memcpy(last_anon, anon_changes, sizeof(last_anon));
			memcpy(last_file, demoted, sizeof(last_file));
			memcpy(anon_changes, first_anon, sizeof(first_anon));
			memcpy(demoted, first_file, sizeof(first_file));
		}
		if (split_nodes)
			printf("MIX_DIRECT_PAR full=%u rejected=5 nodes=2 guards=7\n", full);
		else
			printf("MIX_DIRECT_PAR full=%u rejected=5 nid=0\n", full);
		for (unsigned side = 0; side < 2; side++)
			if (both_readers || side == full)
				direct_presence(&p[1], side, mode);
		scope_report(0, &p[0]);
		concurrent_report(&pair);
		scope_report(1, &p[1]);
		scope_changes(&p[0], &p[1], -1);
		if (second_wave) {
			memcpy(anon_changes, last_anon, sizeof(last_anon));
			memcpy(demoted, last_file, sizeof(last_file));
			puts("MIX_SECOND gen=5");
			if (late_ref)
				printf("MIX_LATE reads_per_side=1 normal=%d offset=1024\n", touch_side);
			if (track_file)
				printf("MIX_TARGET side=%d offset=1024 before=0 after=%d same=1\n",
				       touch_side, rise_file);
			for (unsigned i = 0; i < 2; i++)
				direct_presence(&later[1], i, mode);
			concurrent_report(&follow);
			scope_report(2, &later[1]);
			scope_changes(&later[0], &later[1], -1);
			if (resume_pool) {
				printf("MIX_THIRD side=%u before=%lu limit=%lu after=%lu start_ns=%llu end_ns=%llu\n",
				       1-full, before[0], limit[0], after[0],
				       (unsigned long long)begin, (unsigned long long)finish);
				memset(anon_changes, 0, sizeof(anon_changes));
				memset(demoted, 0, sizeof(demoted));
				sample_active_files(w, 1);
				sample_anon_flags(&third[1], 1);
				direct_presence(&third[1], 1-full, mode);
				scope_report(4, &third[1]);
			}
		}
	} else {
		printf("MIX_DIRECT first=%u rejected=5 nid=0\n", first);
		scope_report(0, &p[0]);
		for (unsigned i = 0; i < 2; i++) {
			printf("MIX_DIRECT_MAX side=%u before=%lu limit=%lu after=%lu\n",
			       first ^ i, before[i], limit[i], after[i]);
			scope_report(i+1, &p[i+1]);
			scope_changes(&p[i], &p[i+1], first ^ i);
		}
	}
	for (unsigned i = 0; i < 2; i++) {
		printf("MIX_SCOPE_LOG side=%u\n", i);
		report_quota(daemon[i], value(i ? SCOPE_B "memory.current" : CG "memory.current"), pair_logs[i]);
		check(!close(cg[i]), "direct close cgroup");
	}
	if (restart_pool) {
		printf("MIX_RESTART_LOG side=%u\n", 1-full);
		report_quota(follow.replacement, value(full ? CG "memory.current" :
			     SCOPE_B "memory.current"), RESTART_LOG);
	}
	if (verify_restore)
		direct_restore(w, resume_pool ? third : second_wave ? later : p);
	for (unsigned i = 0; i < 2; i++) {
		signal_fd(w[i].resume);
		check(join(w[i].pid), "direct data");
		printf("MIX_SCOPE_READ side=%u data_ok=1\n", i);
	}
	check(!close(ctl) && !rmdir(SCOPE_B), "direct cleanup");
	return 0;
}
