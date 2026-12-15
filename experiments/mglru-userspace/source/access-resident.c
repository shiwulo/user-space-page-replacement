// SPDX-License-Identifier: GPL-2.0
/* Disposable guest. One owner, one mapped working set and one ring across A/B/A. */
#define _GNU_SOURCE
#include <inttypes.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>

#include <errno.h>
#include <fcntl.h>
#include <linux/upager_batch.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define ROOT "/sys/fs/cgroup/"
#define CG ROOT "pagerlab/"
#define MS UINT64_C(1000000)
enum { PAGE = 4096, PAGES = 256, LEN = PAGES * PAGE, CAP = 128, HEADROOM = 16,
       STEP_MS = 50, DELAY_MS = 4100, PHASES = 3, BATCH = 32, HALF = PAGES / 2 };

#define CHECK(x) do { \
	if (!(x)) { \
		fprintf(stderr, "RESIDENT_FAIL line=%d errno=%d check=%s\n", \
			__LINE__, errno, #x); \
		exit(1); \
	} \
} while (0)

static uint64_t now(void)
{
	struct timespec t;

	CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
	return t.tv_sec * 1000 * MS + t.tv_nsec;
}

static void until(uint64_t ns)
{
	struct timespec t = { ns / (1000 * MS), ns % (1000 * MS) };
	int rc;

	do {
		rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
	} while (rc == EINTR);
	CHECK(!rc);
}

static int control(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	ssize_t n = strlen(value);

	if (fd < 0)
		return -1;
	ssize_t written = write(fd, value, n);
	close(fd);
	return written == n ? 0 : -1;
}

static void expect(int fd, char expected)
{
	char c;

	CHECK(read(fd, &c, 1) == 1 && c == expected);
}

static void tell(int fd, char c)
{
	CHECK(write(fd, &c, 1) == 1);
}

static int wait_child(pid_t pid)
{
	int status;

	CHECK(waitpid(pid, &status, 0) == pid);
	return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static unsigned resident(unsigned char *file, uint64_t missing[4])
{
	unsigned char vec[PAGES];
	unsigned count = 0;

	CHECK(!mincore(file, LEN, vec));
	memset(missing, 0, 4 * sizeof(*missing));
	for (unsigned i = 0; i < PAGES; i++) {
		if (vec[i] & 1)
			count++;
		else
			missing[i / 64] |= UINT64_C(1) << (i % 64);
	}
	return count;
}

struct workload {
	int disk, rx, tx;
	unsigned char *anon, *file, *pressure;
	unsigned cursor;
};

static unsigned char tag(unsigned off)
{
	return 1 + (off / PAGE * 13 + off / 251) % 251;
}

static void pin(unsigned cpu)
{
	cpu_set_t cpus;

	CPU_ZERO(&cpus);
	CPU_SET(cpu, &cpus);
	CHECK(!sched_setaffinity(0, sizeof(cpus), &cpus));
}

static unsigned char *guarded(size_t len)
{
	unsigned char *base = mmap(NULL, len + 2 * PAGE, PROT_NONE,
				   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	CHECK(base != MAP_FAILED);
	unsigned char *p = base + PAGE;

	CHECK(!mprotect(p, len, PROT_READ | PROT_WRITE));
	CHECK(!madvise(p, len, MADV_NOHUGEPAGE) || errno == EINVAL);
	CHECK(!madvise(p, len, MADV_DONTFORK));
	return p;
}

static unsigned char *map_file(int disk, unsigned first, size_t len)
{
	unsigned char *p = mmap(NULL, len, PROT_READ, MAP_SHARED, disk, first * PAGE);

	CHECK(p != MAP_FAILED && !madvise(p, len, MADV_RANDOM));
	CHECK(!madvise(p, len, MADV_DONTFORK));
	return p;
}

static void verify(const struct workload *w)
{
	const volatile unsigned char *file = w->file, *anon = w->anon, *pressure = w->pressure;

	for (unsigned i = 0; i < LEN; i++)
		CHECK(file[i] == tag(i) && anon[i] == tag(i));
	for (unsigned i = 0; i < w->cursor; i++)
		CHECK(pressure[i * PAGE] == tag(i * PAGE));
}

static int register_owner(struct workload *w)
{
	uint64_t mask[4];
	uint32_t nid = 0;

	w->disk = open("/dev/vdb", O_RDONLY | O_CLOEXEC);
	CHECK(w->disk >= 0);
	w->anon = guarded(LEN);
	w->file = map_file(w->disk, 0, LEN);
	w->pressure = guarded((PHASES * CAP + 1) * PAGE);
	for (unsigned i = 0; i < LEN; i++)
		w->anon[i] = tag(i);
	verify(w);
	CHECK(resident(w->file, mask) == PAGES && resident(w->anon, mask) == PAGES);
	CHECK(!madvise(w->pressure, PAGE, MADV_COLD));

	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	CHECK(ctl >= 0);
	int region = ioctl(ctl, UP_PRE_REGION_CREATE, 0);
	struct up_anon_region reg = { .start = (uintptr_t)w->anon, .pages = PAGES };

	CHECK(region >= 0 && !ioctl(region, UP_PRE_REGION_SET, &reg));
	reg.start = (uintptr_t)w->file;
	CHECK(!ioctl(region, UP_PRE_REGION_FILE_SET, &reg));
	CHECK(!ioctl(region, UP_PRE_MGLRU_ENABLE, &nid));
	int ring = ioctl(region, UP_PRE_MGLRU_RING, 0);
	CHECK(ring >= 0 && !close(region) && !close(ctl));
	return ring;
}

static pid_t launch(const struct workload *w, int ring, const char *feed,
		    const char *seed, const char *period, uint64_t *origin)
{
	uint64_t scope[] = { getpid(), (uintptr_t)w->anon, (uintptr_t)w->file };

	*origin = now() + 1000 * MS;
	pid_t pid = fork();

	CHECK(pid >= 0);
	if (pid) {
		CHECK(!close(ring));
		return pid;
	}
	CHECK(!prctl(PR_SET_PDEATHSIG, SIGKILL) && getppid() == (pid_t)scope[0]);
	CHECK(!control(ROOT "cgroup.procs", "0"));
	pin(1);
	CHECK(dup2(ring, 3) == 3 && !fcntl(3, F_SETFD, 0));
	int fd = memfd_create("access-scope", MFD_ALLOW_SEALING | MFD_CLOEXEC);
	int seals = F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;

	CHECK(fd >= 0 && write(fd, scope, sizeof(scope)) == sizeof(scope));
	CHECK(!fcntl(fd, F_ADD_SEALS, seals));
	CHECK(dup2(fd, 4) == 4 && !fcntl(4, F_SETFD, 0));
	CHECK(freopen("/dev/null", "r", stdin));
	CHECK(freopen("/daemon.out", "w", stdout));
	CHECK(freopen("/daemon.err", "w", stderr));
	char start[32];

	snprintf(start, sizeof(start), "%" PRIu64, *origin);
	execl("/bin/upager-ringd", "upager-ringd", "--ring-fd", "3",
	      "--interval-ms", "250", "--hold-ms", "3000", "--swappiness", "0",
	      "--batch", "32", "--tie-seed", seed, "--access-feed", feed,
	      "--offer-ms", period, "--start-ns", start, (char *)NULL);
	_exit(127);
}

/* An alias makes accesses invisible to the registered file PTEs. Compare
 * both pagemaps before the repeated accesses and never print their contents.
 */
static void touch_alias(const struct workload *w, unsigned phase, unsigned first,
			unsigned window)
{
	unsigned char *alias = map_file(w->disk, first, LEN / 2);
	uint64_t original[HALF], second[HALF], mask = (UINT64_C(1) << 55) - 1;
	int fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);

	CHECK(fd >= 0);
	for (unsigned i = 0; i < HALF; i++)
		CHECK(((volatile unsigned char *)alias)[i * PAGE] == tag((first + i) * PAGE));
	CHECK(pread(fd, original, sizeof(original),
		    ((uintptr_t)w->file / PAGE + first) * 8) == sizeof(original));
	CHECK(pread(fd, second, sizeof(second), (uintptr_t)alias / PAGE * 8) == sizeof(second));
	close(fd);
	for (unsigned i = 0; i < HALF; i++)
		CHECK(original[i] >> 62 == 2 && second[i] >> 62 == 2 &&
		      (original[i] & mask) && !((original[i] ^ second[i]) & mask));

	uint64_t begin = now();
	for (unsigned pass = 0; pass < 65536; pass++)
		for (unsigned i = 0; i < 8; i++) {
			unsigned off = 0xa00 + (window - 1) * 256 + first + i;

			(void)((volatile unsigned char *)alias)[i * PAGE + off];
		}
	CHECK(!munmap(alias, LEN / 2));
	printf("ACCESS_ALIAS phase=%u window=%u first=%u mapped=128 repeated=8 loads=524288 "
	       "begin_ns=%" PRIu64 " end_ns=%" PRIu64 "\n", phase, window, first, begin, now());
}

static void charge(struct workload *w, unsigned phase)
{
	uint64_t mask[4], scratch[4];
	uint64_t request = now();

	tell(w->tx, 'R');
	expect(w->rx, 'G');
	unsigned before = resident(w->file, mask), after = before, written = 0;
	uint64_t begin = now();

	while (after == PAGES && written < CAP) {
		unsigned off = w->cursor++ * PAGE;

		((volatile unsigned char *)w->pressure)[off] = tag(off);
		written++;
		after = resident(w->file, mask);
	}
	uint64_t end = now();
	tell(w->tx, 'D');
	expect(w->rx, 'U');

	unsigned anon = resident(w->anon, scratch);
	verify(w);
	/* Optional control only. MADV_COLD drains this CPU's pending LRU
	 * additions before walking a separate, never faulted pressure page.
	 * No advice covers the registered file or the anonymous test area.
	 */
	if (getenv("UPAGER_LOCAL_DRAIN")) {
		unsigned char *spare = w->pressure + PHASES * CAP * PAGE;
		unsigned char state;

		CHECK(!mincore(spare, PAGE, &state) && !(state & 1));
		CHECK(!madvise(spare, PAGE, MADV_COLD));
		CHECK(!mincore(spare, PAGE, &state) && !(state & 1));
	}
	unsigned post = resident(w->file, scratch);
	printf("RESIDENT_PRESSURE phase=%u request_ns=%" PRIu64 " begin_ns=%" PRIu64
	       " end_ns=%" PRIu64 " written=%u cumulative=%u before=%u after=%u"
	       " mask=%016" PRIx64 "%016" PRIx64 "%016" PRIx64 "%016" PRIx64
	       " post=%u anon=%u data_ok=1\n",
	       phase, request, begin, end, written, w->cursor, before, after,
	       mask[3], mask[2], mask[1], mask[0], post, anon);
	tell(w->tx, 'V');
	CHECK(before == PAGES && written && after == PAGES - BATCH &&
	      anon == PAGES && post == PAGES);
}

static int worker(int rx, int tx, unsigned period, const char *feed, const char *seed)
{
	struct workload w = { .rx = rx, .tx = tx };
	struct stat st;
	uint64_t origin;

	alarm(PHASES * period / 1000 + 15);
	pin(0);
	CHECK(!control(CG "cgroup.procs", "0") && !stat(CG, &st) && st.st_ino);
	int ring = register_owner(&w);
	pid_t daemon = launch(&w, ring, feed, seed, period == 8000 ? "8000" : "60000", &origin);

	printf("RESIDENT_START period_ms=%u seed=%s feed=%s origin_ns=%" PRIu64
	       " cgid=%" PRIu64 " owner_pid=%d daemon_pid=%d\n",
	       period, seed, feed, origin, (uint64_t)st.st_ino, getpid(), daemon);
	for (unsigned phase = 1; phase <= PHASES; phase++) {
		uint64_t base = origin + (phase - 1) * period * MS;
		unsigned first = phase == 2 ? HALF : 0, hot = HALF - first, ticks = 0;

		until(base);
		printf("RESIDENT_PHASE phase=%u first=%u start_ns=%" PRIu64 "\n",
		       phase, first, now());
		for (unsigned ms = 0; ms < period; ms += STEP_MS) {
			until(base + ms * MS);
			for (unsigned i = hot; i < hot + HALF; i++)
				CHECK(((volatile unsigned char *)w.file)[i * PAGE] == tag(i * PAGE));
			ticks++;
			if (ms == 3250 || ms == 3500)
				touch_alias(&w, phase, first, ms == 3250 ? 1 : 2);
			if (ms == DELAY_MS)
				charge(&w, phase);
		}
		/* The supervisor can retry delayed memory.stat updates while we
		 * keep touching the hot half. It never talks to the daemon.
		 */
		expect(rx, 'M');
		until(base + period * MS);
		printf("RESIDENT_DONE phase=%u ticks=%u end_ns=%" PRIu64 "\n", phase, ticks, now());
	}
	CHECK(!kill(daemon, SIGTERM));
	int rc = wait_child(daemon);

	printf("RESIDENT_END elapsed_ns=%" PRIu64 " daemon_rc=%d\n", now() - origin, rc);
	return rc != 0;
}

static unsigned long metric(const char *path, const char *key)
{
	FILE *f = fopen(path, "r");
	char name[80];
	unsigned long value;

	CHECK(f);
	if (!key) {
		CHECK(fscanf(f, "%lu", &value) == 1);
	} else {
		do {
			CHECK(fscanf(f, "%79s %lu", name, &value) == 2);
		} while (strcmp(name, key));
	}
	fclose(f);
	return value;
}

enum { MAX, OOM, KILL, SCAN, STEAL, DIRECT_SCAN, DIRECT_STEAL, NCOUNTERS };

static void snapshot(unsigned long *values)
{
	static const char *const keys[] = {
		"max", "oom", "oom_kill", "pgscan", "pgsteal", "pgscan_direct", "pgsteal_direct",
	};

	for (unsigned i = 0; i < NCOUNTERS; i++)
		values[i] = metric(i < SCAN ? CG "memory.events" : CG "memory.stat", keys[i]);
}

static int limited;

static void cleanup(void)
{
	if (limited) {
		control(CG "memory.max", "max");
		control(CG "memory.swap.max", "max");
	}
}

static void supervise(int rx, int tx, unsigned phase)
{
	unsigned long first[NCOUNTERS], setup[NCOUNTERS], delta[NCOUNTERS];
	char buf[40];

	expect(rx, 'R');
	snapshot(first);
	unsigned long cur = metric(CG "memory.current", NULL);
	unsigned long limit = cur + HEADROOM * PAGE;
	snprintf(buf, sizeof(buf), "%lu", limit);
	limited = 1;
	CHECK(!control(CG "memory.swap.max", "0") && !control(CG "memory.max", buf));
	snapshot(setup);
	tell(tx, 'G');
	expect(rx, 'D');
	CHECK(!control(CG "memory.max", "max") && !control(CG "memory.swap.max", "max"));
	limited = 0;
	tell(tx, 'U');

	uint64_t deadline = now() + 3000 * MS;
	for (;;) {
		int pending = 0;

		snapshot(delta);
		for (unsigned i = 0; i < NCOUNTERS; i++) {
			CHECK(first[i] <= setup[i] && setup[i] <= delta[i]);
			delta[i] -= first[i];
			if (i >= SCAN && delta[i] < BATCH)
				pending = 1;
		}
		if (!pending || now() >= deadline)
			break;
		until(now() + 25 * MS);
	}
	expect(rx, 'V');
	printf("RESIDENT_MEMCG phase=%u current=%lu limit=%lu setup_max=%lu setup_steal=%lu"
	       " max=%lu oom=%lu oom_kill=%lu pgscan=%lu pgsteal=%lu"
	       " pgscan_direct=%lu pgsteal_direct=%lu\n",
	       phase, cur, limit, setup[MAX] - first[MAX], setup[STEAL] - first[STEAL],
	       delta[MAX], delta[OOM], delta[KILL], delta[SCAN], delta[STEAL],
	       delta[DIRECT_SCAN], delta[DIRECT_STEAL]);
	for (unsigned i = 0; i < NCOUNTERS; i++)
		CHECK(setup[i] == first[i] && (i < SCAN || delta[i] == BATCH));
	CHECK(delta[MAX] && !delta[OOM] && !delta[KILL]);
	tell(tx, 'M');
}

int main(int argc, char **argv)
{
	const char *feed = getenv("UPAGER_ACCESS_FEED");
	int request[2], reply[2];
	char *end;

	if (argc != 3 || (strcmp(argv[1], "quick") && strcmp(argv[1], "minute")) ||
	    argv[2][0] < '0' || argv[2][0] > '9' ||
	    strtoull(argv[2], &end, 10) > UINT32_MAX || *end ||
	    !feed || (strcmp(feed, "host-shadow") && strcmp(feed, "host-protect") &&
		      strcmp(feed, "disabled"))) {
		fprintf(stderr, "usage: access-resident quick|minute SEED with UPAGER_ACCESS_FEED\n");
		return 2;
	}
	CHECK(!setvbuf(stdout, NULL, _IOLBF, 0));
	printf("RESIDENT_CONTROL local_drain=%d\n", !!getenv("UPAGER_LOCAL_DRAIN"));
	CHECK(!control(ROOT "cgroup.procs", "0"));
	CHECK(signal(SIGPIPE, SIG_IGN) != SIG_ERR);
	CHECK(!pipe2(request, O_CLOEXEC) && !pipe2(reply, O_CLOEXEC));
	pid_t owner = fork();
	CHECK(owner >= 0);
	if (!owner) {
		close(request[0]);
		close(reply[1]);
		return worker(reply[0], request[1], !strcmp(argv[1], "quick") ? 8000 : 60000,
			      feed, argv[2]);
	}
	close(request[1]);
	close(reply[0]);
	CHECK(!atexit(cleanup));
	for (unsigned phase = 1; phase <= PHASES; phase++)
		supervise(request[0], reply[1], phase);
	return wait_child(owner);
}
