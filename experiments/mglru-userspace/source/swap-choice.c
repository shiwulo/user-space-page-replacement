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

#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/upager_batch.h>

#define ROOT "/sys/fs/cgroup/"
#define CG ROOT "pagerlab/"
#define MS UINT64_C(1000000)
enum { PAGE = 4096, PAGES = 256, LEN = PAGES * PAGE, CAP = 512, HEADROOM = 16 };

#define CHECK(x) do { \
	if (!(x)) { \
		fprintf(stderr, "SWAP_CHOICE_FAIL line=%d errno=%d check=%s\n", \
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

static int file_spare(const char *mode)
{
	return !strcmp(mode, "idlefile") || !strcmp(mode, "rescue") || !strcmp(mode, "dual");
}

static unsigned int wave_count(const char *mode)
{
	if (!strcmp(mode, "empty") || !strcmp(mode, "cool"))
		return 5;
	if (!strcmp(mode, "four") || !strcmp(mode, "steady"))
		return 4;
	if (!strcmp(mode, "burst") || !strcmp(mode, "paced") || !strcmp(mode, "early"))
		return 2;
	return 1;
}

static int file_pool(const char *mode)
{
	return !strcmp(mode, "base") || !strcmp(mode, "half") ||
	       !strcmp(mode, "full") || !strcmp(mode, "touch") || file_spare(mode) ||
	       wave_count(mode) > 1;
}

static pid_t launch(int ring, const char *mode)
{
	pid_t owner = getpid(), pid = fork();
	int spare = strcmp(mode, "single");
	int pair = file_pool(mode) && strcmp(mode, "base");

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
	if (wave_count(mode) > 1) {
		unsigned int waves = wave_count(mode);
		int early = !strcmp(mode, "early") || !strcmp(mode, "four") || waves == 5;

		execl("/bin/upager-ringd", "upager-ringd", "--ring-fd", "3", "--mode", "anon",
		      "--drain-ms", early ? "25" : "300",
		      "--batch", "32", "--swappiness", "201", "--interval-ms", "250",
		      "--hold-ms", "3000", "--tie-seed", "159",
		      "--max-dones", waves == 5 ? "10" : waves == 4 ? "8" : "4",
		      "--max-samples", waves == 5 ? "10" : "8", "--swap-file", "32", (char *)NULL);
		_exit(127);
	}
	execl("/bin/upager-ringd", "upager-ringd", "--ring-fd", "3", "--mode", "anon",
	      "--drain-ms", "300", "--batch", "32", "--swappiness", "201",
	      "--interval-ms", "250", "--hold-ms", "3000", "--tie-seed", "159",
	      "--max-dones", pair ? "2" : "1", spare ? "--swap-spare" : NULL, "1",
	      pair ? "--swap-file" : NULL, !strcmp(mode, "half") ? "16" : "32",
	      file_spare(mode) ? "--swap-file-spare" : NULL, "1", (char *)NULL);
	_exit(127);
}

static unsigned char *guarded(size_t len)
{
	unsigned char *p = mmap(NULL, len + 2 * PAGE, PROT_NONE,
				MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);

	CHECK(p != MAP_FAILED);
	p += PAGE;
	CHECK(!mprotect(p, len, PROT_READ | PROT_WRITE));
	CHECK(!madvise(p, len, MADV_NOHUGEPAGE) || errno == EINVAL);
	/* Preserve exclusive swap PTEs when launching the daemon. */
	CHECK(!madvise(p, len, MADV_DONTFORK));
	return p;
}

static unsigned char tag(unsigned off, int file)
{
	return 1 + (off / PAGE * (file ? 13 : 17) + off / 251) % 251;
}

static int prepare(unsigned char *anon, unsigned char *file, unsigned char *scratch, int mixed)
{
	int fd = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	struct up_anon_region reg = { .start = (uintptr_t)anon, .pages = PAGES };
	uint32_t nid = 0;

	CHECK(fd >= 0 && ctl >= 0);
	for (unsigned i = 0; i < LEN; i++) {
		anon[i] = tag(i, 0);
		CHECK(file[i] == tag(i, 1));
	}
	/* The anonymous-only control heats the entire file. For the paired
	 * trials and their baseline, let the clocked reads determine heat. */
	for (int pass = 0; !mixed && pass < 3; pass++)
		for (unsigned i = 0; i < LEN; i += PAGE) {
			unsigned char byte;

			CHECK(pread(fd, &byte, 1, (uintptr_t)(file + i)) == 1 && byte == tag(i, 1));
		}
	close(fd);
	CHECK(!madvise(scratch, PAGE, MADV_COLD));
	int rfd = ioctl(ctl, UP_PRE_REGION_CREATE, 0);
	CHECK(rfd >= 0 && !ioctl(rfd, UP_PRE_REGION_SET, &reg));
	reg.start = (uintptr_t)file;
	CHECK(!ioctl(rfd, UP_PRE_REGION_FILE_SET, &reg));
	CHECK(!ioctl(rfd, UP_PRE_MGLRU_ENABLE, &nid));
	int ring = ioctl(rfd, UP_PRE_MGLRU_RING, 0);
	CHECK(ring >= 0);
	close(rfd);
	close(ctl);
	return ring;
}

struct stage {
	uint64_t bits[5][4];
};

static void capture(struct stage *s, int fd, unsigned char *anon, unsigned char *file)
{
	uint64_t pte[PAGES];
	unsigned char vec[PAGES];

	memset(s, 0, sizeof(*s));
	for (int t = 0; t < 2; t++) {
		unsigned char *start = t ? file : anon;
		off_t offset = (uintptr_t)start / PAGE * sizeof(*pte);

		CHECK(pread(fd, pte, sizeof(pte), offset) == sizeof(pte));
		CHECK(!mincore(start, LEN, vec));
		for (unsigned i = 0; i < PAGES; i++) {
			uint64_t bit = UINT64_C(1) << (i % 64);

			if (pte[i] >> 63)
				s->bits[t ? 3 : 0][i / 64] |= bit;
			if (!t && (pte[i] & (UINT64_C(1) << 62)))
				s->bits[1][i / 64] |= bit;
			if (vec[i] & 1)
				s->bits[t ? 4 : 2][i / 64] |= bit;
		}
	}
}

static void report(const struct stage *s, const char *name)
{
	static const char *const keys[] = {
		"present", "swapped", "cached", "file_present", "file_cached",
	};

	printf("SWAP_STAGE stage=%s", name);
	for (int i = 0; i < 5; i++) {
		printf(" %s=", keys[i]);
		for (int w = 3; w >= 0; w--)
			printf("%016" PRIx64, s->bits[i][w]);
	}
	putchar('\n');
}

static unsigned long max_events(int events)
{
	char buf[512];
	ssize_t n = pread(events, buf, sizeof(buf) - 1, 0);

	CHECK(n > 0);
	buf[n] = 0;
	char *p = strstr(buf, "\nmax ");
	CHECK(p);
	return strtoul(p + 5, NULL, 10);
}

static void warm_pair(unsigned char *anon, unsigned char *file, unsigned int base)
{
	for (unsigned int i = 128 - base; i < 256 - base; i++) {
		(void)((volatile unsigned char *)anon)[i * PAGE];
		(void)((volatile unsigned char *)file)[i * PAGE];
	}
}

static void pressure_wave(int events, unsigned long before, unsigned char *pressure,
			  unsigned int *written)
{
	CHECK(max_events(events) == before);
	do {
		CHECK(*written < CAP);
		((volatile unsigned char *)pressure)[*written * PAGE] = 1 + *written % 251;
		(*written)++;
	} while (max_events(events) == before);
	CHECK(max_events(events) == before + 1);
}

/* Each charge has a before/after pair. Keep the last two positions for
 * the final DRAIN and readback regardless of the number of charges.
 */
enum { MAX_WAVES = 5, MAX_STAGES = 2 * MAX_WAVES + 2 };
static const char *const labels[] = {
	"before", "charge", "next", "second", "next3", "third", "next4", "fourth",
	"next5", "fifth",
};

struct wave {
	uint64_t gap, duration;
	unsigned int written;
};

static int worker(int rx, int tx, const char *mode, unsigned cold)
{
	struct stage stages[MAX_STAGES];
	struct wave times[MAX_WAVES] = { 0 };
	struct stat st;
	char marker[128];
	cpu_set_t cpus;
	unsigned base = cold * 128;
	int dual = !strcmp(mode, "dual");
	unsigned int waves = wave_count(mode);
	unsigned int gap = (!strcmp(mode, "paced") || !strcmp(mode, "steady")) ? 800 : 100;
	int touch = !strcmp(mode, "touch") || !strcmp(mode, "rescue") || dual;
	unsigned resumed = !!strcmp(mode, "idle") + !strcmp(mode, "both") + touch + dual;
	unsigned char *scratch = guarded(PAGE);

	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	CHECK(!sched_setaffinity(0, sizeof(cpus), &cpus));
	scratch[0] = 1;
	CHECK(!control(CG "cgroup.procs", "0") && !stat(CG, &st));
	int disk = open("/dev/vdb", O_RDONLY | O_CLOEXEC);
	int pm = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
	int events = open(CG "memory.events", O_RDONLY | O_CLOEXEC);
	CHECK(disk >= 0 && pm >= 0 && events >= 0);
	unsigned char *anon = guarded(LEN), *pressure = guarded(CAP * PAGE);
	unsigned char *file = mmap(NULL, LEN, PROT_READ, MAP_SHARED, disk, 0);
	CHECK(file != MAP_FAILED && !madvise(file, LEN, MADV_RANDOM));
	int mixed = file_pool(mode);
	int ring = prepare(anon, file, scratch, mixed);
	printf("SWAP_SETUP mode=%s cold=%u seed=159 cgid=%lu pages=256\n", mode, cold, st.st_ino);
	fflush(stdout);
	snprintf(marker, sizeof(marker), "<6>UP_CHOICE mode=%s cold=%u cgid=%lu tid=%ld\n",
		 mode, cold, st.st_ino, (long)getpid());

	uint64_t start = now(), late = 0;
	pid_t daemon = launch(ring, mode);
	for (unsigned ms = 0; ms < 1200; ms += 10) {
		until(start + ms * MS);
		for (unsigned i = 0; i < 128; i++)
			(void)((volatile unsigned char *)anon)[(128 - base + i) * PAGE];
		for (unsigned i = 0; i < PAGES; i++)
			if (!mixed || i < base || i >= base + 128)
				(void)((volatile unsigned char *)file)[i * PAGE];
		if (ms == 1100) {
			CHECK(!control("/dev/kmsg", marker));
			late = now() - start;
		}
		/* Fixed offsets are independent of both ring memory and stdout. */
		if (waves == 1 && ms >= 1100 && ms < 1170) {
			if (resumed)
				(void)((volatile unsigned char *)anon)[(base + 101) * PAGE];
			if (touch) {
				(void)((volatile unsigned char *)file)[(base + 112) * PAGE];
				if (dual)
					(void)((volatile unsigned char *)file)[(base + 1) * PAGE];
			} else if (resumed == 2) {
				(void)((volatile unsigned char *)anon)[base * PAGE];
			}
		}
	}
	until(start + 1200 * MS);
	memset(stages, 0, sizeof(stages));
	capture(&stages[0], pm, anon, file);
	CHECK(!max_events(events));
	tell(tx, 'B');
	expect(rx, 'G');
	uint64_t finish = start;
	unsigned int written = 0;

	for (unsigned int i = 0; i < waves; i++) {
		unsigned int prior = written;
		uint64_t begin;

		if (i) {
			if (i == 4)
				gap = 450;
			if (i != 4 || strcmp(mode, "cool")) {
				for (unsigned int ms = 10; ms < gap; ms += 10) {
					until(finish + ms * MS);
					warm_pair(anon, file, base);
				}
			}
			until(finish + gap * MS);
			capture(&stages[2 * i], pm, anon, file);
			tell(tx, 'N');
			expect(rx, 'G');
			if (i == 4)
				CHECK(waitpid(daemon, NULL, WNOHANG) == 0);
			snprintf(marker, sizeof(marker), "<6>UP_CHOICE wave=%u", i + 1);
			CHECK(!control("/dev/kmsg", marker));
		}
		begin = now();
		times[i].gap = begin - finish;
		pressure_wave(events, i, pressure, &written);
		finish = now();
		times[i].duration = finish - begin;
		times[i].written = written - prior;
		capture(&stages[2 * i + 1], pm, anon, file);
		tell(tx, 'C');
		expect(rx, 'G');
	}
	int rc = wait_child(daemon);
	capture(&stages[2 * waves], pm, anon, file);
	tell(tx, 'D');
	expect(rx, 'G');

	int data_ok = 1, pressure_ok = 1;
	for (unsigned i = 0; i < LEN; i++) {
		data_ok &= ((volatile unsigned char *)anon)[i] == tag(i, 0);
		data_ok &= ((volatile unsigned char *)file)[i] == tag(i, 1);
	}
	for (unsigned i = 0; i < written; i++)
		pressure_ok &= ((volatile unsigned char *)pressure)[i * PAGE] == 1 + i % 251;
	capture(&stages[2 * waves + 1], pm, anon, file);
	report(&stages[0], "before");
	printf("SWAP_PRESSURE late_ns=%" PRIu64 " resumed=%u begin_ns=%" PRIu64
	       " pressure_ns=%" PRIu64 " written=%u\n", late, waves > 1 ? 0 : resumed,
	       times[0].gap, times[0].duration, times[0].written);
	report(&stages[1], "charge");
	for (unsigned int i = 1; i < waves; i++) {
		static const char *const names[] = { NULL, "SECOND", "THIRD", "FOURTH", "FIFTH" };

		report(&stages[2 * i], labels[2 * i]);
		printf("SWAP_%s gap_ns=%" PRIu64 " pressure_ns=%" PRIu64 " written=%u\n",
		       names[i], times[i].gap, times[i].duration, times[i].written);
		report(&stages[2 * i + 1], labels[2 * i + 1]);
	}
	report(&stages[2 * waves], "drain");
	report(&stages[2 * waves + 1], "readback");
	printf("SWAP_READBACK data_ok=%d pressure_ok=%d daemon_rc=%d\n", data_ok, pressure_ok, rc);
	fflush(stdout);
	tell(tx, 'R');
	expect(rx, 'G');
	return rc || !data_ok || !pressure_ok;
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

static int supervise(int rx, int tx, pid_t owner, unsigned int waves)
{
	static const char *const keys[] = { "current", "swap", "swapcached", "pswpout",
					   "pswpin", "pgscan_direct", "pgsteal_direct",
					   "max", "oom", "oom_kill" };
	unsigned long values[MAX_STAGES][10];
	unsigned int drain = 2 * waves;

	for (unsigned int i = 0; i < drain + 2; i++) {
		/* The first baseline precedes the limit. Later ones sample the
		 * same cgroup and limit just before the next fault sequence.
		 */
		if (i >= drain)
			expect(rx, "DR"[i - drain]);
		else
			expect(rx, !i ? 'B' : "NC"[i % 2]);
		if (i > drain)
			until(now() + 500 * MS);
		values[i][0] = metric(CG "memory.current", NULL);
		values[i][1] = metric(CG "memory.swap.current", NULL);
		for (int n = 2; n < 10; n++)
			values[i][n] = metric(n < 7 ? CG "memory.stat" : CG "memory.events", keys[n]);
		if (!i) {
			char limit[40];

			snprintf(limit, sizeof(limit), "%lu", values[i][0] + HEADROOM * PAGE);
			CHECK(!control(CG "memory.swap.max", "max"));
			CHECK(!control(CG "memory.max", limit));
		} else if (i == drain) {
			CHECK(!control(CG "memory.max", "max"));
		}
		tell(tx, 'G');
	}
	int rc = wait_child(owner);
	for (unsigned int i = 0; i < drain + 2; i++) {
		const char *name = i < drain ? labels[i] : i == drain ? "drain" : "settled";

		printf("SWAP_MEM stage=%s", name);
		for (int n = 0; n < 10; n++)
			printf(" %s=%lu", keys[n], values[i][n]);
		putchar('\n');
	}
	return rc;
}

int main(int argc, char **argv)
{
	int request[2], reply[2];

	if (argc != 4 || (strcmp(argv[1], "single") && strcmp(argv[1], "idle") &&
			  strcmp(argv[1], "late") && strcmp(argv[1], "both") && !file_pool(argv[1])) ||
	    (strcmp(argv[2], "0") && strcmp(argv[2], "1")) || strcmp(argv[3], "159"))
		return 2;
	CHECK(!pipe2(request, O_CLOEXEC) && !pipe2(reply, O_CLOEXEC));
	pid_t owner = fork();
	CHECK(owner >= 0);
	if (!owner) {
		close(request[0]);
		close(reply[1]);
		return worker(reply[0], request[1], argv[1], argv[2][0] - '0');
	}
	close(request[1]);
	close(reply[0]);
	return supervise(request[0], reply[1], owner, wave_count(argv[1]));
}
