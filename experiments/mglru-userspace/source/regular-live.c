// SPDX-License-Identifier: GPL-2.0
/* Disposable guest. The worker follows its own clock, never ringd output. */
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

#include "upager_file.h"

#define ROOT "/sys/fs/cgroup/"
#define CG ROOT "pagerlab/"
#define MS UINT64_C(1000000)
enum { PAGE = 4096, MAX_PAGES = 512, HEADROOM = 16,
       STEP_MS = 10, EXTRA_MS = 900, DELAY_MS = 1200 };

/* Set once before forking. The long series uses twice as many pages. */
static unsigned pages, capacity;

#define CHECK(x) do { \
	if (!(x)) { \
		fprintf(stderr, "REGULAR_LIVE_FAIL line=%d errno=%d check=%s\n", \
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

static unsigned resident(unsigned char *file, uint64_t missing[MAX_PAGES / 64])
{
	unsigned char vec[MAX_PAGES];
	unsigned count = 0;

	CHECK(!mincore(file, (pages * PAGE), vec));
	memset(missing, 0, (pages / 64) * sizeof(*missing));
	for (unsigned i = 0; i < pages; i++) {
		if (vec[i] & 1)
			count++;
		else
			missing[i / 64] |= UINT64_C(1) << (i % 64);
	}
	return count;
}

static int verify(const volatile unsigned char *file)
{
	for (unsigned i = 0; i < (pages * PAGE); i++) {
		unsigned off = PAGE + i;

		if (file[i] != 1 + (off / PAGE * 13 + off / 251) % 251)
			return 0;
	}
	return 1;
}

static int shortage(const char *mode)
{
	return !strcmp(mode, "short") || !strcmp(mode, "trim");
}

static int spare_last(const char *mode)
{
	return !strcmp(mode, "spare") || !strcmp(mode, "partial") || !strcmp(mode, "double");
}

static int cooling(const char *mode)
{
	return !strcmp(mode, "rest") || !strcmp(mode, "steady") ||
	       !strcmp(mode, "cool") || !strcmp(mode, "reheat") ||
	       !strcmp(mode, "single") || spare_last(mode);
}

static int twice(const char *mode)
{
	return !strcmp(mode, "follow") || shortage(mode) || cooling(mode);
}

static pid_t launch(int ring, const char *seed, int renew, int replace, const char *mode)
{
	pid_t owner = getpid(), pid = fork();

	CHECK(pid >= 0);
	if (pid) {
		close(ring);
		return pid;
	}
	CHECK(!prctl(PR_SET_PDEATHSIG, SIGKILL) && getppid() == owner);
	CHECK(!control(ROOT "cgroup.procs", "0"));
	CHECK(dup2(ring, 3) == 3 && !fcntl(3, F_SETFD, 0));
	CHECK(freopen("/dev/null", "r", stdin));
	CHECK(freopen("/daemon.out", "w", stdout));
	CHECK(freopen("/daemon.err", "w", stderr));
	if (pages == MAX_PAGES) {
		const char *option = !strcmp(mode, "plain") ? NULL : "--replace-ms";
		const char *repeat = twice(mode) ? "--replace-rounds" : NULL;
		const char *trim = !strcmp(mode, "trim") || cooling(mode) ? "--trim-last" : NULL;
		const char *cool = cooling(mode) && strcmp(mode, "rest") ?
				   "--cool-ms" : NULL;
		const char *spare = spare_last(mode) ? "--spare-last" : NULL;

		execl("/bin/upager-ringd", "upager-ringd", "--ring-fd", "3",
		      "--interval-ms", "250", "--hold-ms", "3000", "--swappiness", "0",
		      "--batch", "32", "--max-dones", "4", "--tie-seed", seed,
		      "--file-batches", "4", option, "500", repeat, "2", trim, "1",
		      cool, "500", spare, "1", (char *)NULL);
		_exit(127);
	}
	if (renew) {
		execl("/bin/upager-ringd", "upager-ringd", "--ring-fd", "3",
		      "--interval-ms", "250", "--hold-ms", "500", "--swappiness", "0",
		      "--batch", "32", "--max-samples", "4", "--renew-on-timeout", "1",
		      "--tie-seed", seed, (char *)NULL);
		_exit(127);
	}
	if (replace) {
		execl("/bin/upager-ringd", "upager-ringd", "--ring-fd", "3",
		      "--interval-ms", "250", "--hold-ms", "3000", "--swappiness", "0",
		      "--batch", "32", "--max-dones", "1", "--tie-seed", seed,
		      "--replace-ms", "500", (char *)NULL);
		_exit(127);
	}
	execl("/bin/upager-ringd", "upager-ringd", "--ring-fd", "3",
	      "--interval-ms", "250", "--hold-ms", "3000", "--swappiness", "0",
	      "--batch", "32", "--max-dones", "1", "--tie-seed", seed, (char *)NULL);
	_exit(127);
}

struct series_step {
	uint64_t begin, elapsed, mask[MAX_PAGES / 64];
	unsigned written, missing;
};

/* One charge limit across four faults. Advance on a residency change,
 * never on a daemon acknowledgement. Keep output out of the measured path.
 */
static int series(int rx, int tx, const char *mode, int cold, const char *seed,
		  int ring, unsigned char *file, unsigned char *pressure,
		  const char *first, uint64_t cgid)
{
	const char *names[] = { "late", "second", "burst", "again", "rest", "resume" };
	char marker[6][96];
	struct series_step steps[4] = { 0 };
	uint64_t scratch[MAX_PAGES / 64], late = 0, again = 0;
	unsigned before = resident(file, scratch), after = before;
	unsigned written = 0, touches = 0, extra = 0, passes = 0, n = 0;
	unsigned cold_start = cold ? pages / 2 : 0;
	unsigned hot_start = cold ? 0 : pages / 2;
	unsigned follow = twice(mode);
	unsigned heat = !strcmp(mode, "series") || follow;
	unsigned more = 0, more_passes = 0;
	unsigned rested = 0, rest_passes = 0;
	unsigned pause = cooling(mode) && strcmp(mode, "steady");
	/* Fixed read ranges, never derived from either nominated slot. */
	unsigned reheat = !strcmp(mode, "single") || !strcmp(mode, "partial") ? 8 :
			  !strcmp(mode, "reheat") || !strcmp(mode, "double") ? 16 : 0;
	unsigned resumed = 0, resume_passes = 0;
	unsigned reads[16] = { 0 }, rereads[16] = { 0 };
	uint64_t rest = 0, resume = 0;

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		int len = snprintf(marker[i], sizeof(marker[i]),
				   "<6>UP_SERIES mode=%s cold=%d step=%s tid=%ld\n",
				   mode, cold, names[i], (long)getpid());

		CHECK(len > 0 && (size_t)len < sizeof(marker[i]));
	}
	uint64_t start = now();
	pid_t daemon = launch(ring, seed, 0, 0, mode);

	for (unsigned ms = 0; ms <= 1650; ms += STEP_MS) {
		until(start + ms * MS);
		if (ms == EXTRA_MS) {
			CHECK(!control("/dev/kmsg", marker[0]));
			late = now() - start;
		}
		if (ms == 950 && cooling(mode)) {
			CHECK(!control("/dev/kmsg", marker[4]));
			rest = now() - start;
		}
		if (ms == 1580 && reheat) {
			CHECK(!control("/dev/kmsg", marker[5]));
			resume = now() - start;
		}
		if (ms == 1300 && follow) {
			CHECK(!control("/dev/kmsg", marker[3]));
			again = now() - start;
		}
		if (ms < 1650) {
			for (unsigned i = hot_start; i < hot_start + pages / 2; i++)
				(void)((volatile unsigned char *)file)[i * PAGE];
			touches++;
			if (heat && ms >= EXTRA_MS) {
				/* Never refault a page lost in the first charge. */
				for (unsigned i = cold_start; i < cold_start + pages / 4; i++) {
					if (steps[0].mask[i / 64] & (UINT64_C(1) << (i % 64)))
						continue;
					/* Retire the first 16 offsets after five reads. Never
					 * consult the daemon's nominations or observation mask.
					 */
					if (pause && ms >= 950 && i < cold_start + 16) {
						if (ms == 950)
							rested++;
						continue;
					}
					(void)((volatile unsigned char *)file)[i * PAGE];
					if (cooling(mode) && i < cold_start + 16)
						reads[i - cold_start]++;
					if (!passes)
						extra++;
				}
				if (cooling(mode) && (!pause || ms < 950))
					rest_passes++;
				passes++;
			}
			if (reheat && ms >= 1580) {
				for (unsigned j = 0; j < reheat; j++) {
					unsigned i = cold_start + j;

					if (steps[1].mask[i / 64] & (UINT64_C(1) << (i % 64)))
						continue;
					(void)((volatile unsigned char *)file)[i * PAGE];
					rereads[j]++;
					if (!resume_passes)
						resumed++;
				}
				resume_passes++;
			}
			if (follow && ms >= 1300) {
				unsigned start_page = cold_start + pages / 4;

				for (unsigned i = start_page; i < start_page + 16; i++) {
					if (steps[1].mask[i / 64] & (UINT64_C(1) << (i % 64)))
						continue;
					(void)((volatile unsigned char *)file)[i * PAGE];
					if (!more_passes)
						more++;
				}
				more_passes++;
			}
		}
		if (ms == 750) {
			CHECK(!control("/dev/kmsg", first));
			tell(tx, 'R');
			expect(rx, 'G');
		} else if (ms == 1200 || ms == 1650) {
			CHECK(!control("/dev/kmsg", marker[ms == 1200 ? 1 : 2]));
		} else {
			continue;
		}
		for (unsigned j = 0; j < (ms == 1650 ? 2U : 1U); j++) {
			struct series_step *step = &steps[n++];
			unsigned prior = after;

			step->begin = now() - start;
			while (after == prior && written < capacity) {
				((volatile unsigned char *)pressure)[written * PAGE] = written + 1;
				written++;
				after = resident(file, step->mask);
			}
			step->elapsed = now() - start - step->begin;
			step->written = written;
			step->missing = pages - after;
			CHECK(after < prior);
		}
	}
	unsigned missing = pages - after;
	tell(tx, 'D');
	CHECK(write(tx, &missing, sizeof(missing)) == sizeof(missing));
	expect(rx, 'U');

	int data_ok = verify(file), pressure_ok = 1;
	for (unsigned i = 0; i < written; i++)
		pressure_ok &= ((volatile unsigned char *)pressure)[i * PAGE] == (unsigned char)(i + 1);
	unsigned post = resident(file, scratch);
	int rc = wait_child(daemon);
	if (cooling(mode)) {
		for (unsigned j = 0; j < 16; j++) {
			unsigned i = cold_start + j;
			uint64_t lost = steps[0].mask[i / 64] & (UINT64_C(1) << (i % 64));

			CHECK(reads[j] == (lost ? 0 : rest_passes));
			CHECK(rereads[j] == (lost || j >= reheat ? 0 : resume_passes));
		}
	}
	for (unsigned i = 0; i < n; i++) {
		struct series_step *step = &steps[i];

		printf("REGULAR_SERIES_STEP index=%u begin_ns=%" PRIu64 " pressure_ns=%" PRIu64
		       " written=%u missing=%u mask=", i, step->begin, step->elapsed,
		       step->written, step->missing);
		for (unsigned w = pages / 64; w; w--)
			printf("%016" PRIx64, step->mask[w - 1]);
		putchar('\n');
	}
	printf("REGULAR_SERIES_RESULT mode=%s cold=%d touches=%u late_ns=%" PRIu64
	       " extra=%u extra_touches=%u cgid=%" PRIu64
	       " before=%u after=%u data_ok=%d pressure_ok=%d post=%u daemon_rc=%d",
	       mode, cold, touches, late, extra, passes, cgid, before, after, data_ok,
	       pressure_ok, post, rc);
	if (follow)
		printf(" again_ns=%" PRIu64 " more=%u more_touches=%u", again, more, more_passes);
	if (cooling(mode))
		printf(" rest_ns=%" PRIu64 " rested=%u rest_passes=%u", rest, rested, rest_passes);
	if (reheat)
		printf(" resume_ns=%" PRIu64 " resumed=%u resume_passes=%u", resume, resumed,
		       resume_passes);
	putchar('\n');
	/* Only the shortage control expects additional native losses. The
	 * verifier checks every claim and the exact direct reclaim ledger.
	 */
	return n != 4 || before != pages || (shortage(mode) ? missing <= 127 : missing != 128) ||
	       !data_ok || !pressure_ok ||
	       post != pages || rc;
}

static int worker(int rx, int tx, const char *mode, int cold, const char *seed)
{
	int live = strcmp(mode, "off") != 0;
	unsigned offset = cold ? pages / 2 : 0;
	int renew = !strcmp(mode, "renew") || !strcmp(mode, "empty");
	int replace = !strcmp(mode, "replace") || !strcmp(mode, "race") || !strcmp(mode, "hot");
	int all_hot = !strcmp(mode, "flip") || !strcmp(mode, "empty") || !strcmp(mode, "hot");
	unsigned extra = all_hot ? pages / 2 :
			 (!strcmp(mode, "late") || renew || replace) ? pages / 4 : 0;
	unsigned extra_touches = 0;
	uint64_t cgid = 0, extra_start = 0;
	char marker[96];
	cpu_set_t cpus;
	struct stat st;
	uint64_t mask[MAX_PAGES / 64], scratch[MAX_PAGES / 64];

	alarm(15);
	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	CHECK(!sched_setaffinity(0, sizeof(cpus), &cpus));
	CHECK(!control(CG "cgroup.procs", "0"));
	int fd = open("/mnt/pages.bin", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	CHECK(fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size == (pages * PAGE) + 2 * PAGE);
	unsigned char *file = mmap(NULL, (pages * PAGE), PROT_READ, MAP_SHARED, fd, PAGE);
	CHECK(file != MAP_FAILED && !madvise(file, (pages * PAGE), MADV_RANDOM));
	CHECK(!madvise(file, (pages * PAGE), MADV_DONTFORK));
	close(fd);
	unsigned char *base = mmap(NULL, (capacity + 2) * PAGE, PROT_NONE,
				   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(base != MAP_FAILED);
	unsigned char *pressure = base + PAGE;
	CHECK(!mprotect(pressure, capacity * PAGE, PROT_READ | PROT_WRITE));
	/* The minimal guest builds without THP and returns EINVAL for this
	 * advice. The guest command line also requests transparent_hugepage=never.
	 */
	CHECK(!madvise(pressure, capacity * PAGE, MADV_NOHUGEPAGE) || errno == EINVAL);
	CHECK(resident(file, scratch) == 0 && verify(file));
	CHECK(resident(file, scratch) == pages && !madvise(pressure, PAGE, MADV_COLD));
	int ring = upager_file_ring(file, pages, 0);
	CHECK(ring >= 0);
	if (extra || pages == MAX_PAGES) {
		CHECK(!stat(CG, &st) && st.st_ino);
		cgid = st.st_ino;
		int n = snprintf(marker, sizeof(marker),
				 "<6>UP_DECISION mode=%s cold=%d cgid=%" PRIu64 " tid=%ld\n",
				 mode, cold, cgid, (long)getpid());

		CHECK(n > 0 && (size_t)n < sizeof(marker));
	}

	if (pages == MAX_PAGES)
		return series(rx, tx, mode, cold, seed, ring, file, pressure, marker, cgid);

	/* No readiness handshake. The first touch is at t=0. */
	uint64_t start = now();
	pid_t daemon = live ? launch(ring, seed, renew, replace, mode) : -1;
	unsigned touches = 0;
	for (unsigned ms = 0; ms < DELAY_MS; ms += STEP_MS) {
		until(start + ms * MS);
		for (unsigned i = 0; i < pages / 2; i++) {
			unsigned p = (cold ? 0 : pages / 2) + i;

			(void)((volatile unsigned char *)file)[p * PAGE];
		}
		touches++;
		/* Keep reading the original hot half. Mark the first extra
		 * pass for a later comparison with ARM in the kernel log.
		 */
		if (extra && ms >= EXTRA_MS) {
			if (!extra_touches) {
				CHECK(!control("/dev/kmsg", marker));
				extra_start = now() - start;
			}
			for (unsigned i = offset; i < offset + extra; i++)
				(void)((volatile unsigned char *)file)[i * PAGE];
			extra_touches++;
		}
	}
	until(start + DELAY_MS * MS);
	uint64_t delay = now() - start;
	tell(tx, 'R');
	expect(rx, 'G');

	unsigned before = resident(file, mask), after = before, written = 0;
	uint64_t t = now();
	while (after == pages && written < capacity) {
		((volatile unsigned char *)pressure)[written * PAGE] = written + 1;
		written++;
		after = resident(file, mask);
	}
	uint64_t elapsed = now() - t;
	unsigned missing = pages - after;
	tell(tx, 'D');
	CHECK(write(tx, &missing, sizeof(missing)) == sizeof(missing));
	expect(rx, 'U');

	int data_ok = verify(file), pressure_ok = 1;
	for (unsigned i = 0; i < written; i++)
		pressure_ok &= ((volatile unsigned char *)pressure)[i * PAGE] == i + 1;
	unsigned post = resident(file, scratch);
	int rc = live ? wait_child(daemon) : -1;
	if (!live)
		close(ring);
	printf("REGULAR_LIVE_RESULT mode=%s cold=%d touches=%u delay_ns=%" PRIu64
	       " begin_ns=%" PRIu64 " pressure_ns=%" PRIu64 " pages_written=%u before=%u missing=%u"
	       " mask=%016" PRIx64 "%016" PRIx64 "%016" PRIx64 "%016" PRIx64
	       " after=%u data_ok=%d pressure_ok=%d post=%u daemon_rc=%d\n",
	       mode, cold, touches, delay, t - start, elapsed, written, before, pages - after,
	       mask[3], mask[2], mask[1], mask[0], after, data_ok, pressure_ok, post, rc);
	if (extra)
		printf("REGULAR_LIVE_TOUCH mode=%s cold=%d offset=%u pages=%u touches=%u"
		       " start_ns=%" PRIu64 " cgid=%" PRIu64 "\n",
		       mode, cold, offset, extra, extra_touches, extra_start, cgid);
	return !(before == pages && written && after < before && data_ok && pressure_ok &&
		 post == pages && (!live || !rc));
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

	for (unsigned i = 0; i < SCAN; i++)
		values[i] = metric(CG "memory.events", keys[i]);
	/* Read all reclaim counters from the same memory.stat rendering. */
	FILE *f = fopen(CG "memory.stat", "r");
	char line[256], name[80];
	unsigned long value;
	unsigned seen = 0;

	CHECK(f);
	while (fgets(line, sizeof(line), f)) {
		CHECK(sscanf(line, "%79s %lu", name, &value) == 2);
		for (unsigned i = SCAN; i < NCOUNTERS; i++) {
			if (!strcmp(name, keys[i])) {
				CHECK(!(seen & (1U << i)));
				seen |= 1U << i;
				values[i] = value;
			}
		}
	}
	CHECK(!ferror(f) && seen == (1U << NCOUNTERS) - (1U << SCAN));
	fclose(f);
}

static int limited;

static void cleanup(void)
{
	if (limited) {
		control(CG "memory.max", "max");
		control(CG "memory.swap.max", "max");
	}
}

static int supervise(int rx, int tx, pid_t owner)
{
	unsigned long first[NCOUNTERS], setup[NCOUNTERS], delta[NCOUNTERS];
	char buf[40];

	CHECK(!atexit(cleanup));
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
	unsigned missing;
	CHECK(read(rx, &missing, sizeof(missing)) == sizeof(missing) && missing <= pages);
	CHECK(!control(CG "memory.max", "max") && !control(CG "memory.swap.max", "max"));
	limited = 0;
	snapshot(delta);
	/* A partial charge may leave the native tail below the memcg rstat
	 * flush threshold. Wait only after timing has stopped and before
	 * touching the mapping again. Preserve the original observation.
	 */
	CHECK(delta[DIRECT_STEAL] >= first[DIRECT_STEAL]);
	unsigned long first_direct = delta[DIRECT_STEAL] - first[DIRECT_STEAL];
	unsigned reads = 1;
	uint64_t start = now();
	while (delta[DIRECT_STEAL] - first[DIRECT_STEAL] < missing && reads < 301 &&
	       now() < start + 3000 * MS) {
		until(start + reads * 10 * MS);
		snapshot(delta);
		CHECK(delta[DIRECT_STEAL] >= first[DIRECT_STEAL]);
		reads++;
	}
	tell(tx, 'U');

	int rc = wait_child(owner);
	for (unsigned i = 0; i < NCOUNTERS; i++) {
		CHECK(first[i] <= setup[i] && setup[i] <= delta[i]);
		delta[i] -= first[i];
		setup[i] -= first[i];
	}
	printf("REGULAR_LIVE_MEMCG current=%lu limit=%lu setup_max=%lu setup_steal=%lu"
	       " max=%lu oom=%lu oom_kill=%lu pgscan=%lu pgsteal=%lu"
	       " pgscan_direct=%lu pgsteal_direct=%lu first_direct=%lu reads=%u\n",
	       cur, limit, setup[MAX], setup[STEAL], delta[MAX], delta[OOM], delta[KILL],
	       delta[SCAN], delta[STEAL], delta[DIRECT_SCAN], delta[DIRECT_STEAL],
	       first_direct, reads);
	return rc || setup[MAX] || setup[STEAL] || !delta[MAX] || delta[OOM] ||
	       delta[KILL] || !delta[DIRECT_STEAL] || delta[DIRECT_STEAL] < missing;
}

int main(int argc, char **argv)
{
	int request[2], reply[2];
	char *end;

	if (argc != 4 || (strcmp(argv[1], "live") && strcmp(argv[1], "off") &&
			  strcmp(argv[1], "late") && strcmp(argv[1], "flip") &&
			  strcmp(argv[1], "renew") && strcmp(argv[1], "empty") &&
			  strcmp(argv[1], "replace") && strcmp(argv[1], "race") &&
			  strcmp(argv[1], "hot") && strcmp(argv[1], "series") &&
			  strcmp(argv[1], "sprint") && strcmp(argv[1], "plain") &&
			  !twice(argv[1])) ||
	    ((shortage(argv[1]) || cooling(argv[1])) && strcmp(argv[3], "15")) ||
	    (strcmp(argv[2], "0") && strcmp(argv[2], "1")) ||
	    argv[3][0] < '0' || argv[3][0] > '9' ||
	    strtoull(argv[3], &end, 10) > UINT32_MAX || *end) {
		fprintf(stderr, "usage: regular-live live|off|late|flip|renew|empty|replace|"
			"race|hot|series|sprint|plain|follow|short|trim|rest|steady|cool|reheat|"
			"single|spare|partial|double 0|1 SEED\n");
		return 2;
	}
	CHECK(!control(ROOT "cgroup.procs", "0"));
	CHECK(signal(SIGPIPE, SIG_IGN) != SIG_ERR);
	CHECK(!pipe2(request, O_CLOEXEC) && !pipe2(reply, O_CLOEXEC));
	pages = !strcmp(argv[1], "series") || !strcmp(argv[1], "sprint") ||
		!strcmp(argv[1], "plain") || twice(argv[1]) ? MAX_PAGES : 256;
	capacity = pages / 2;
	if (pages == MAX_PAGES)
		printf("REGULAR_SERIES_SETUP mode=%s cold=%s seed=%s pages=%u offset=%u"
		       " interval_ms=%u headroom=%u capacity=%u\n",
		       argv[1], argv[2], argv[3], pages, PAGE, STEP_MS, HEADROOM, capacity);
	else
		printf("REGULAR_LIVE_SETUP mode=%s cold=%s seed=%s pages=%u offset=%u"
		       " interval_ms=%u delay_ms=%u headroom=%u capacity=%u\n",
		       argv[1], argv[2], argv[3], pages, PAGE, STEP_MS, DELAY_MS, HEADROOM, capacity);
	fflush(stdout);
	pid_t owner = fork();
	CHECK(owner >= 0);
	if (!owner) {
		close(request[0]);
		close(reply[1]);
		return worker(reply[0], request[1], argv[1], argv[2][0] - '0', argv[3]);
	}
	close(request[1]);
	close(reply[0]);
	return supervise(request[0], reply[1], owner);
}
