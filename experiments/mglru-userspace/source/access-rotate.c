// SPDX-License-Identifier: GPL-2.0
/* Disposable guest. Three independent cgroups on one absolute time line. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CG "/sys/fs/cgroup/pagerlab"
#define SECOND UINT64_C(1000000000)
#define TICK (SECOND / 10)
#define CHECK(x) do { if (!(x)) { \
	fprintf(stderr, "access-rotate failed at line %d: %s\n", __LINE__, #x); \
	exit(2); \
} } while (0)
enum { PAGE = 4096, HALF = 128, LEN = 2 * HALF * PAGE };

static uint64_t now_ns(void)
{
	struct timespec ts;

	CHECK(!clock_gettime(CLOCK_MONOTONIC, &ts));
	return ts.tv_sec * SECOND + ts.tv_nsec;
}

static void wait_until(uint64_t when)
{
	struct timespec ts = { when / SECOND, when % SECOND };
	int rc;

	do {
		rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
	} while (rc == EINTR);
	CHECK(!rc);
}

static unsigned char *view(int fd, unsigned first, size_t len)
{
	unsigned char *v = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, first * PAGE);

	CHECK(v != MAP_FAILED && !madvise(v, len, MADV_RANDOM));
	return v;
}

/* DONTNEED is advisory. Require an empty cache even after the final phase. */
static void clear_cache(int fd)
{
	unsigned char vec[2 * HALF];
	unsigned char *v = view(fd, 0, LEN);

	for (unsigned attempt = 0; ; attempt++) {
		CHECK(!posix_fadvise(fd, 0, LEN, POSIX_FADV_DONTNEED));
		CHECK(!mincore(v, LEN, vec));
		unsigned i = 0;

		while (i < sizeof(vec) && !(vec[i] & 1))
			i++;
		if (i == sizeof(vec))
			break;
		CHECK(attempt < 9);
		wait_until(now_ns() + TICK / 20);
	}
	CHECK(!munmap(v, LEN));
}

static void replay(int fd)
{
	char buf[4096];
	ssize_t n;

	CHECK(lseek(fd, 0, SEEK_SET) == 0);
	while ((n = read(fd, buf, sizeof(buf))) > 0)
		CHECK(fwrite(buf, 1, n, stdout) == (size_t)n);
	CHECK(n == 0 && !close(fd));
}

static void fixture(unsigned phase, unsigned first, uint64_t cgid)
{
	int out = open("/rotate.out", O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	int err = open("/rotate.err", O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	unsigned cold = first / HALF;
	int status;

	CHECK(out >= 0 && err >= 0);
	/* Keep only open descriptors, including on early return from the child. */
	CHECK(!unlink("/rotate.out") && !unlink("/rotate.err"));
	printf("ROTATE_PHASE phase=%u first=%u cgid=%" PRIu64 " start_ns=%" PRIu64 "\n",
	       phase, first, cgid, now_ns());
	printf("START access-tie-cold%u\n", cold);
	CHECK(!fflush(stdout));
	pid_t child = fork();

	CHECK(child >= 0);
	if (!child) {
		if (dup2(out, STDOUT_FILENO) != STDOUT_FILENO ||
		    dup2(err, STDERR_FILENO) != STDERR_FILENO)
			_exit(126);
		execl("/bin/mglru-ringd-fixture", "mglru-ringd-fixture",
		      cold ? "mglru-ringd-cold1" : "mglru-ringd-cold0", (char *)NULL);
		_exit(127);
	}
	CHECK(waitpid(child, &status, 0) == child);
	replay(err);
	replay(out);
	if (!WIFEXITED(status) || WEXITSTATUS(status)) {
		fprintf(stderr, "access-rotate fixture failed phase=%u status=%d\n",
			phase, status);
		(void)rmdir(CG);
		exit(1);
	}
	printf("END access-tie-cold%u 0\n", cold);
	CHECK(!fflush(stdout) && !rmdir(CG));
}

static unsigned char tag(unsigned off)
{
	return 1 + (off / PAGE * 13 + off / 251) % 251;
}

static unsigned keep_hot(int disk, unsigned first, uint64_t base, uint64_t end)
{
	unsigned char *file = view(disk, 0, LEN);
	unsigned char *alias = view(disk, first, LEN / 2);
	unsigned hot = HALF - first, ticks = 0;

	/* Skip elapsed ticks, including time spent inside the fixture. */
	for (;;) {
		uint64_t next = base + ((now_ns() - base) / TICK + 1) * TICK;

		if (next >= end)
			break;
		wait_until(next);
		if (now_ns() >= end)
			break;
		for (unsigned i = hot; i < hot + HALF; i++)
			CHECK(((volatile unsigned char *)file)[i * PAGE] == tag(i * PAGE));
		for (unsigned i = 0; i < 8; i++) {
			unsigned off = i * PAGE + 0xa00 + (ticks & 1) * 256 + first + i;

			CHECK(((volatile unsigned char *)alias)[off] == tag(first * PAGE + off));
		}
		ticks++;
	}
	CHECK(!munmap(alias, LEN / 2) && !munmap(file, LEN));
	CHECK(ticks);
	return ticks;
}

int main(int argc, char **argv)
{
	CHECK(argc == 2 && (!strcmp(argv[1], "quick") || !strcmp(argv[1], "minute")));
	CHECK(getenv("UPAGER_ACCESS_FEED") && getenv("UPAGER_TIE_SEED"));
	CHECK(sysconf(_SC_PAGESIZE) == PAGE);
	unsigned seconds = !strcmp(argv[1], "quick") ? 5 : 60;
	int disk = open("/dev/vdb", O_RDONLY | O_CLOEXEC);
	uint64_t ids[3];

	CHECK(disk >= 0);
	uint64_t origin = now_ns();
	printf("ROTATE_START seconds=%u origin_ns=%" PRIu64 "\n", seconds, origin);
	for (unsigned i = 0; i < 3; i++) {
		uint64_t base = origin + i * seconds * SECOND, end = base + seconds * SECOND;
		unsigned first = (i & 1) * HALF;
		struct stat st;

		wait_until(base);
		clear_cache(disk);
		CHECK(!mkdir(CG, 0755) && !stat(CG, &st) && st.st_ino);
		ids[i] = st.st_ino;
		for (unsigned j = 0; j < i; j++)
			CHECK(ids[i] != ids[j]);
		fixture(i + 1, first, ids[i]);
		unsigned ticks = keep_hot(disk, first, base, end);

		clear_cache(disk);
		wait_until(end);
		printf("ROTATE_DONE phase=%u ticks=%u end_ns=%" PRIu64 "\n",
		       i + 1, ticks, now_ns());
		CHECK(!fflush(stdout));
	}
	CHECK(!close(disk));
	printf("ROTATE_END elapsed_ns=%" PRIu64 "\n", now_ns() - origin);
	return fflush(stdout) != 0;
}
