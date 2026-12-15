// SPDX-License-Identifier: GPL-2.0
/* The controller observes the daemon's standard output only. */
#include <signal.h>

static char quota_history[256];
static int automatic_warm, sample_retries, pair_retries, mirror_retries;
static int feed[2] = {-1, -1};

static unsigned wait_records(const char *prefix, unsigned minimum)
{
	char line[1024];
	unsigned staged = 0;

	for (unsigned i = 0; i < 500 && staged < minimum; i++) {
		FILE *f = fopen("/quota.log", "r");

		check(f != NULL, "read daemon log");
		staged = 0;
		while (fgets(line, sizeof(line), f))
			if (!strncmp(line, prefix, strlen(prefix)) && strchr(line, '\n'))
				staged++;
		check(!ferror(f) && !fclose(f), "read staged");
		if (staged < minimum)
			usleep(10000);
	}
	check(staged >= minimum, prefix);
	return staged;
}

static unsigned wait_staged(unsigned minimum)
{
	return wait_records("QD_STAGED ", minimum);
}

static pid_t launch_at(const char *policy, int single, int nid, const char *path,
		       const char *group, const char *selector)
{
	int log = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);

	check(log >= 0, "create daemon log");
	pid_t daemon = fork();

	check(daemon >= 0, "start daemon");
	if (!daemon) {
		check(dup2(log, STDOUT_FILENO) == STDOUT_FILENO, "daemon output");
		if (!strncmp(policy, "bg-service", strlen("bg-service"))) {
			execl("/bin/upager-quota", "upager-quota", "--cgroup", group, "--policy", "bg-service",
			      "--scan-percent", policy + strlen("bg-service"), NULL);
			_exit(127);
		}
		if (!strcmp(policy, "bg-follow-native") || !strcmp(policy, "bg-follow-half")) {
			execl("/bin/upager-quota", "upager-quota", "--cgroup", group, "--policy", "bg-follow",
			      "--node-pages", !strcmp(policy, "bg-follow-half") ? "16" : "0", NULL);
			_exit(127);
		}
		if (feed[0] >= 0) {
			char arg[24];

			close(feed[1]);
			check(!fcntl(feed[0], F_SETFD, 0), "inherit events");
			snprintf(arg, sizeof(arg), "%d", feed[0]);
			execl("/bin/upager-quota", "upager-quota", "--cgroup", group, "--policy", policy,
			      "--mapping", "/dev/vdb", "--history", quota_history,
			      "--history-fd", arg, "--single-wave", NULL);
			_exit(127);
		}
		if (!strcmp(policy, "bg-lfu") || !strcmp(policy, "bg-lru") ||
		    !strcmp(policy, "bg-lfu-two") || !strcmp(policy, "bg-lru-two")) {
			execl("/bin/upager-quota", "upager-quota", "--cgroup", group, "--policy", policy,
			      "--mapping", "/dev/vdb", "--history", quota_history,
			      automatic_warm ? "--warm-best" : "--single-wave",
			      mirror_retries ? "--retry-mirror" : pair_retries ? "--retry-pair" : sample_retries ? "--retry-clock" : NULL, NULL);
			_exit(127);
		}
		if (!strcmp(policy, "bg-span-first") || !strcmp(policy, "bg-span-last") ||
		    !strcmp(policy, "bg-keep-low") || !strcmp(policy, "bg-keep-high")) {
			execl("/bin/upager-quota", "upager-quota", "--cgroup", group, "--policy", policy,
			      "--mapping", "/dev/vdb", "--single-wave", NULL);
			_exit(127);
		}
		if (nid >= 0 && use_region && (!strcmp(selector, "--volume-auto") ||
					       !strcmp(selector, "--volume-start"))) {
			char arg[24];

			check(!fcntl(region_launch, F_SETFD, 0), "inherit region");
			snprintf(arg, sizeof(arg), "%d", region_launch);
			if (sample_file) {
				char epoch[24], heat[24];
				int load = !strcmp(selector, "--volume-start");
				int pass = inherit_heat && nid != touch_side;

				if (pass) {
					int fd = heat_pipe[!load];

					check(!fcntl(fd, F_SETFD, 0), "inherit heat pipe");
					snprintf(heat, sizeof(heat), "%d", fd);
				}

				if (renew && !rearm) {
					check(!fcntl(epoch_fd, F_SETFD, 0), "inherit worker epoch");
					snprintf(epoch, sizeof(epoch), "%d", epoch_fd);
				}
				execl("/bin/upager-quota", "upager-quota", "--cgroup", group, "--policy", policy,
				      "--direct-long", nid ? "1" : "0", "--sample-file", delta_file ? "delta" : "1", "--sample-young", "1",
				      "--anon-percent", "auto", "--scan-percent", "auto", "--age", "mapped",
				      "--region-fd", arg, no_extra ? NULL : "--lock-tries", single_try ? "0" : "4", "--try-report", show_lane ? "lane" : meter_try ? "both" : "1",
				      rearm ? "--range-epoch" : renew ? "--epoch-fd" : NULL, normal_policy ? "2" : choice_mode ? "choice" : cap_control ? "cap" : watch_pool ? "watch" : dense ? "all" : pool_mode ? "pool" : keep_window ? "2" : rearm ? "1" : renew ? epoch : NULL, normal_policy ? "--pool-policy" : flush_epoch ? "--flush-epoch" : NULL,
				      !strcmp(selector, "--volume-start") ? "feedback-start" :
				      extend_history ? "feedback-history" : second_wave ? "feedback" : use_adaptive ? "adaptive" : normal_policy ? "file-first" : "1",
				      late_ref ? "--file-refs" : NULL, rise_file ?
				      (track_actions ? "promote" : "promote-test") : "1",
				      track_actions ? "--file-actions" : NULL, "1",
				      pass ? (load ? "--load-heat" : file_epoch_map ? "--save-file-map" : "--save-heat") : NULL, heat,
				      load && tune_start ? "--start-percent" : NULL, restart_percent, NULL);
				_exit(127);
			}
			execl("/bin/upager-quota", "upager-quota", "--cgroup", group, "--policy", policy,
			      "--direct-long", "0", "--mapping", "/dev/vdb", "--avoid-bitmap", "/exclusions",
			      "--anon-percent", "auto", "--scan-percent", "auto", "--age", "mapped",
			      "--region-fd", arg, sample_anon ? "--sample-young" : retain_anon ? "--retain-bank" :
			      observe_anon ? "--observe-bank" : recent_anon ? "--recent-bank" : protect_anon ? "--anon-bank" : NULL,
			      sample_anon ? "1" : region_launch == region_fds[0] ? "0" : "1",
			      reserve_try ? "--lock-tries" : NULL, "4", trace_try ? "--try-report" : NULL, "1", NULL);
			_exit(127);
		}
		if (nid >= 0 && !strcmp(selector, "--volume-auto")) {
			execl("/bin/upager-quota", "upager-quota", "--cgroup", group, "--policy", policy,
			      "--direct-long", "0", "--mapping", "/dev/vdb", "--avoid-bitmap", "/exclusions",
			      "--anon-percent", "auto", "--scan-percent", "auto",
			      auto_age ? "--age" : NULL, active_map ? "mapped" : "auto", NULL);
			_exit(127);
		}
		if (nid >= 0 && (!strcmp(selector, "--volume-full") || !strcmp(selector, "--volume-trim"))) {
			execl("/bin/upager-quota", "upager-quota", "--cgroup", group, "--policy", policy,
			      "--direct-long", "0", "--mapping", "/dev/vdb", "--avoid-bitmap", "/exclusions",
			      "--anon-percent", "25", "--scan-percent", !strcmp(selector, "--volume-full") ? "100" : "75",
			      "--single-wave", NULL);
			_exit(127);
		}
		if (nid >= 0 && (!strcmp(selector, "--ratio-auto") || !strcmp(selector, "--ratio-high") || !strcmp(selector, "--ratio-low"))) {
			execl("/bin/upager-quota", "upager-quota", "--cgroup", group, "--policy", policy,
			      "--direct-long", "0", "--mapping", "/dev/vdb", "--avoid-bitmap", "/exclusions",
			      "--anon-percent", !strcmp(selector, "--ratio-auto") ? "auto" :
			      !strcmp(selector, "--ratio-high") ? "25" : "12",
			      shift_heat ? NULL : "--single-wave", NULL);
			_exit(127);
		}
		if (nid >= 0 && (!strcmp(selector, "--direct-bitmap") || !strcmp(selector, "--direct-long"))) {
			execl("/bin/upager-quota", "upager-quota", "--cgroup", group, "--policy", policy,
			      (!strcmp(selector, "--direct-long") ? selector : "--direct-audit"),
			      "0", "--mapping", "/dev/vdb", "--avoid-bitmap", "/exclusions",
			      "--single-wave", NULL);
			_exit(127);
		}
		if (nid >= 0 && !strcmp(selector, "--direct-stride")) {
			execl("/bin/upager-quota", "upager-quota", "--cgroup", group, "--policy", policy,
			      "--direct-audit", "0", "--mapping", "/dev/vdb", "--avoid-every", "16",
			      "--single-wave", NULL);
			_exit(127);
		}
		if (nid >= 0) {
			execl("/bin/upager-quota", "upager-quota", "--cgroup", group,
			      "--policy", policy, selector, nid ? "1" : "0", "--single-wave", NULL);
			_exit(127);
		}
		execl("/bin/upager-quota", "upager-quota", "--cgroup", group,
		      "--policy", policy, single ? "--single-wave" : NULL, NULL);
		_exit(127);
	}
	close(log);
	return daemon;
}

static pid_t launch_quota(const char *policy, int single, int nid, const char *path)
{
	return launch_at(policy, single, nid, path, CG, "--node");
}

static pid_t start_quota(const char *policy, int single)
{
	pid_t daemon = launch_quota(policy, single, target_node, "/quota.log");

	check(wait_staged(2) == 2, "daemon idle refresh");
	return daemon;
}

static void report_quota(pid_t pid, unsigned long current, const char *path)
{
	char line[1024];

	int success = join(pid);
	FILE *f = fopen(path, "r");

	check(f != NULL, "daemon report");
	while (fgets(line, sizeof(line), f))
		fputs(line, stdout);
	check(!ferror(f) && !fclose(f) && success, "daemon exit");
	printf("MIX_EXIT current=%lu\n", current);
}

static void stop_quota(pid_t pid, unsigned long current, int stopping)
{
	check(stopping || !kill(pid, SIGTERM), "stop daemon");
	report_quota(pid, current, "/quota.log");
}

/* The workload stays asleep across all three limits. The daemon gets no
 * start/end command for individual windows. Wait for a new generation
 * after each limit so a single ledger never spans two windows.
 */
static unsigned long quota_series(int pm, unsigned char *anon, unsigned char *file,
				  unsigned long bytes)
{
	unsigned first = 2;
	unsigned long current = 0;

	for (unsigned i = 0; i < 3; i++) {
		unsigned long target = (bytes - DROP) / PAGE * PAGE;
		char limit[32];

		check(bytes > DROP, "window headroom");
		snprintf(limit, sizeof(limit), "%lu", target);
		control(CG "memory.max", limit);
		current = value(CG "memory.current");
		control(CG "memory.max", "max");
		check(current && current <= target, "window limit");
		wait_idle();
		unsigned last = wait_staged(first);

		printf("MIX_WAVE idx=%u first=%u last=%u bytes=%lu current=%lu\n",
		       i, first, last, target, current);
		bytes = snapshot("wave", pm, anon, file).bytes;
		if (i < 2)
			first = wait_staged(last + 1);
	}
	return current;
}

#include <time.h>

static uint64_t stamp_ns(void)
{
	struct timespec ts;

	check(!clock_gettime(CLOCK_MONOTONIC, &ts), "monotonic");
	return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* Keep memory.max set across all writes. In long mode use fixed
 * monotonic deadlines. Neither mode consults the daemon between writes.
 */
static unsigned long quota_burst(unsigned long bytes, int paced)
{
	struct {
		unsigned long target, current;
		uint64_t start, end;
	} steps[24];
	const unsigned count = paced ? 24 : 4;
	const unsigned drop = paced ? 32 * PAGE : DROP;
	uint64_t origin = 0;
	char limit[32];

	for (unsigned i = 0; i < count; i++) {
		check(bytes > drop, "burst headroom");
		steps[i].target = (bytes - drop) / PAGE * PAGE;
		snprintf(limit, sizeof(limit), "%lu", steps[i].target);
		if (paced && i) {
			uint64_t ns = origin + UINT64_C(220000000) * i;
			struct timespec when = { ns / 1000000000, ns % 1000000000 };
			int rc;

			do {
				rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &when, NULL);
			} while (rc == EINTR);
			check(!rc, "fixed pressure schedule");
		}
		steps[i].start = stamp_ns();
		if (!i)
			origin = steps[i].start;
		control(CG "memory.max", limit);
		steps[i].end = stamp_ns();
		bytes = steps[i].current = value(CG "memory.current");
		check(bytes && bytes <= steps[i].target, "burst limit");
	}
	control(CG "memory.max", "max");
	for (unsigned i = 0; i < count; i++)
		printf("MIX_STEP idx=%u bytes=%lu current=%lu start=%llu end=%llu\n",
		       i, steps[i].target, steps[i].current,
		       (unsigned long long)steps[i].start, (unsigned long long)steps[i].end);
	return bytes;
}

/* Only the child holds the old selection fd. Share reply bytes, never
 * the fd, so killing it exercises final close before the new bind.
 */
#include <sys/wait.h>
static void restart_quota(int ctl, int cg)
{
	struct up_batch_offer offers[UP_QUAD_WINDOWS];
	struct up_quad_reply *old = mmap(NULL, sizeof(*old), PROT_READ | PROT_WRITE,
					 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	struct up_tail_result result = {};
	int status, fd;

	check(old != MAP_FAILED, "reply buffer");
	pid_t owner = fork();

	check(owner >= 0, "writer");
	if (!owner) {
		fd = ioctl(ctl, UP_PRE_BIND_TAIL, &cg);
		check(fd >= 0 && read(fd, offers, sizeof(offers)) == sizeof(offers), "old offer");
		for (unsigned i = 0; i < UP_QUAD_WINDOWS; i++) {
			old->masks[i].seq = offers[i].seq;
			for (unsigned j = 0; j < 6; j++)
				old->masks[i].mask[j] = UINT64_MAX;
		}
		for (unsigned b = 1; b <= 512; b++)
			old->age[b] = old->age_anon[b] = (b + 1) / 2;
		old->file[1] = 1;
		check(write(fd, old, sizeof(*old)) == sizeof(*old), "old commit");
		raise(SIGSTOP);
		_exit(1);
	}
	check(waitpid(owner, &status, WUNTRACED) == owner && WIFSTOPPED(status) &&
	      WSTOPSIG(status) == SIGSTOP, "writer stopped");
	check(ioctl(ctl, UP_PRE_BIND_TAIL, &cg) < 0 && errno == EBUSY, "exclusive writer");
	check(!kill(owner, SIGKILL) && waitpid(owner, &status, 0) == owner &&
	      WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "writer exit");
	fd = ioctl(ctl, UP_PRE_BIND_TAIL, &cg);
	check(fd >= 0 && read(fd, offers, sizeof(offers)) == sizeof(offers), "new offer");
	unsigned long long first = old->masks[0].seq, next = offers[0].seq;
	check(next >= first + UP_QUAD_WINDOWS, "new sequence range");
	check(write(fd, old, sizeof(*old)) < 0 && errno == ESTALE, "old reply");
	for (unsigned i = 0; i < UP_QUAD_WINDOWS; i++) {
		check(old->masks[i].seq == first + i && offers[i].seq == next + i, "window order");
		old->masks[i].seq = offers[i].seq;
	}
	check(write(fd, old, sizeof(*old)) == sizeof(*old), "new commit");
	check(!ioctl(fd, UP_PRE_TAIL_RETIRE, &result) && !result.calls &&
	      !result.quad.tri.base.count && result.quad.tri.base.anon.queued == 1536 &&
	      result.quad.tri.base.file.queued == 1536 && result.quad.tri.active.queued == 1536 &&
	      result.quad.active_anon.queued == 1536, "unused ticket");
	check(!close(fd) && !munmap(old, sizeof(*old)), "writer cleanup");
	printf("MIX_RESTART old=%llu new=%llu busy=1 killed=1 stale=1 unused=6144\n", first, next);
}
