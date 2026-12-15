// SPDX-License-Identifier: GPL-2.0
/* Disposable guest only. One fresh pagerlab cgroup and dual-disk.c's /dev/vdb. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CG "/sys/fs/cgroup/pagerlab/"
#ifndef NATIVE_PAGES
#define NATIVE_PAGES 8192
#endif
#ifndef FIRST_REQUEST
#define FIRST_REQUEST 128
#endif
#ifndef UPAGER_FLOW
#define UPAGER_FLOW 0
#elif UPAGER_FLOW != 1 && UPAGER_FLOW != 2
#error UPAGER_FLOW must be 1 or 2 when specified
#endif
enum { PAGE = 4096, PAGES = NATIVE_PAGES, BYTES = PAGE * PAGES, WAVES = 4, REQUEST = 128 };

static void check(int ok, const char *why)
{
	if (!ok) {
		perror(why);
		exit(2);
	}
}

static void require(int ok, const char *why)
{
	if (!ok) {
		fprintf(stderr, "native-scan-load FAIL: %s\n", why);
		exit(1);
	}
}

static void control(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	ssize_t n = strlen(value);

	check(fd >= 0 && write(fd, value, n) == n, path);
	close(fd);
}

enum { SCAN, STEAL, SCAN_PRO, STEAL_PRO, SCAN_DIR, STEAL_DIR, SCAN_BG, STEAL_BG,
       OOM, KILL, COUNTERS };
static const char *const names[COUNTERS] = {
	"pgscan", "pgsteal", "pgscan_proactive", "pgsteal_proactive",
	"pgscan_direct", "pgsteal_direct", "pgscan_kswapd", "pgsteal_kswapd",
	"oom", "oom_kill",
};

static void counters(unsigned long *out, const char *path, int first, int end)
{
	FILE *f = fopen(path, "r");
	char key[128];
	unsigned long value;
	unsigned seen = 0;

	check(f != NULL, path);
	while (fscanf(f, "%127s %lu", key, &value) == 2) {
		for (int i = first; i < end; i++) {
			if (!strcmp(key, names[i])) {
				out[i] = value;
				seen |= 1U << i;
			}
		}
	}
	check(!ferror(f), path);
	fclose(f);
	require(seen == (1U << end) - (1U << first), "missing cgroup counters");
}

static void snapshot(unsigned long *out)
{
	counters(out, CG "memory.stat", SCAN, OOM);
	counters(out, CG "memory.events", OOM, COUNTERS);
}

static unsigned resident(unsigned char *area)
{
	unsigned char vec[PAGES];
	unsigned count = 0;

	check(!mincore(area, BYTES, vec), "mincore");
	for (unsigned i = 0; i < PAGES; i++)
		count += vec[i] & 1;
	return count;
}

#if UPAGER_FLOW
#define ENABLED "/sys/kernel/mm/lru_gen/enabled"

/* Verify the exact partition and file offsets both before and after fork.
 * DONTDUMP only changes a VMA flag. It leaves the read and fork paths intact.
 */
static unsigned flow_layout(unsigned char *area)
{
	uintptr_t first = (uintptr_t)area, next = first, last = first + BYTES;
	size_t length = UPAGER_FLOW == 2 ? PAGE : BYTES;
	unsigned count = 0;
	char *line = NULL;
	size_t cap = 0;
	FILE *maps;

	maps = fopen("/proc/self/maps", "r");
	check(maps != NULL, "maps");
	while (getline(&line, &cap, maps) >= 0) {
		uintptr_t lo, hi, offset;
		char perms[5];

		require(sscanf(line, "%" SCNxPTR "-%" SCNxPTR " %4s %" SCNxPTR,
			       &lo, &hi, perms, &offset) == 4, "maps record");
		if (hi <= first || lo >= last)
			continue;
		require(lo == next && hi - lo == length && offset == lo - first &&
			!strcmp(perms, "r--s"), "unexpected disk VMA");
		next = hi;
		count++;
	}
	check(feof(maps) && !ferror(maps), "read maps");
	fclose(maps);
	free(line);
	require(next == last && count == BYTES / length, "incomplete disk layout");
	return count;
}

static int flow_enabled(unsigned expected)
{
	unsigned mask;
	FILE *f = fopen(ENABLED, "r");

	if (!f)
		return 0;
	int ok = fscanf(f, "%x", &mask) == 1 && mask == expected;

	fclose(f);
	return ok;
}

/* The owner stays asleep. Restore the switch before reporting any failure
 * in the disabled state. Compare each residency bit, not only the totals.
 */
static void flow_toggle(unsigned char *area, unsigned left, unsigned enabled)
{
	unsigned char before[PAGES], off[PAGES], after[PAGES];
	unsigned count = 0;

	require(flow_enabled(enabled), "MGLRU changed during reclaim");
	check(!mincore(area, BYTES, before), "mincore before disable");
	for (unsigned i = 0; i < PAGES; i++)
		count += before[i] & 1;
	require(count == left, "residency changed before disable");
	control(ENABLED, "n");
	int disabled = flow_enabled(0);
	int measured = !mincore(area, BYTES, off);

	control(ENABLED, "y");
	require(disabled && flow_enabled(enabled), "MGLRU switch readback");
	require(measured, "mincore while disabled");
	check(!mincore(area, BYTES, after), "mincore after restore");
	for (unsigned i = 0; i < PAGES; i++)
		require(!(((before[i] ^ off[i]) | (before[i] ^ after[i])) & 1),
			"residency changed across MGLRU switch");
}
#endif

static unsigned char tag(unsigned i)
{
	return 1 + (i / PAGE * 13 + i / 251) % 251;
}

/* The owner is the only process to fault this mapping. It stays idle throughout
 * reclaim, so the parent can measure page-cache residency before any refault.
 */
static void owner(volatile unsigned char *area, int ready, int resume)
{
	char token;

	control(CG "cgroup.procs", "0");
	for (unsigned i = 0; i < BYTES; i += PAGE)
		require(area[i] == tag(i), "initial disk tag");
#if UPAGER_FLOW
	/* MADV_RANDOM controls readahead during warmup but also excludes this
	 * VMA from folio_referenced(). Restore recency for the measured scan.
	 */
	check(!madvise((void *)area, BYTES, MADV_NORMAL), "enable recency");
	flow_layout((unsigned char *)area);
#endif
	check(write(ready, "R", 1) == 1, "ready");
	require(read(resume, &token, 1) == 1 && token == 'G', "resume");
	for (unsigned i = 0; i < BYTES; i++) {
		if (area[i] != tag(i)) {
			fprintf(stderr, "native-scan-load FAIL: disk byte %u\n", i);
			_exit(1);
		}
	}
	_exit(0);
}

static uint64_t now_ns(void)
{
	struct timespec ts;

	check(!clock_gettime(CLOCK_MONOTONIC, &ts), "clock_gettime");
	return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void reclaim(unsigned wave)
{
	char request[64];
	unsigned pages = wave == 1 ? FIRST_REQUEST : REQUEST;
	int n = snprintf(request, sizeof(request), "%u swappiness=0", pages * PAGE);
	int fd = open(CG "memory.reclaim", O_WRONLY | O_CLOEXEC);

	check(fd >= 0, "memory.reclaim");
	uint64_t start = now_ns();
	ssize_t done = write(fd, request, n);
	int rc = done < 0 ? -errno : done == n ? 0 : -EIO;
	uint64_t elapsed = now_ns() - start;

	close(fd);
	printf("NATIVE_SCAN_WAVE wave=%u requested=%u latency_ns=%" PRIu64 " rc=%d\n",
	       wave, pages, elapsed, rc);
	require(!rc && elapsed, "timed memory.reclaim");
}

int main(void)
{
	unsigned long events[COUNTERS];
	struct stat cg;
	cpu_set_t cpus;
	unsigned enabled;
	int ready[2], resume[2], status;
	char token, membership[64];

	setvbuf(stdout, NULL, _IOLBF, 0);
	require(sysconf(_SC_PAGESIZE) == PAGE, "page size");
	FILE *f = fopen("/proc/self/cgroup", "r");
	check(f != NULL, "/proc/self/cgroup");
	require(fgets(membership, sizeof(membership), f) && !strcmp(membership, "0::/\n"),
		"supervisor must be in the root cgroup");
	fclose(f);
	f = fopen("/sys/kernel/mm/lru_gen/enabled", "r");
	check(f != NULL, "lru_gen/enabled");
	require(fscanf(f, "%x", &enabled) == 1 && (enabled & 1), "MGLRU disabled");
	fclose(f);
	check(!stat(CG, &cg), CG);
	/* Avoid upager-test's explicit interception. Native reclaim drains the
	 * local LRU batch, so run the owner and its supervisor on the same CPU.
	 */
	check(!prctl(PR_SET_NAME, "native-scan"), "comm");
	CPU_ZERO(&cpus);
	CPU_SET(0, &cpus);
	check(!sched_setaffinity(0, sizeof(cpus), &cpus), "affinity");
	control(CG "memory.swap.max", "0");
	int disk = open("/dev/vdb", O_RDONLY | O_CLOEXEC);
	check(disk >= 0, "/dev/vdb");
	/* Drop any cached blocks left by partition discovery before charging. */
	require(!posix_fadvise(disk, 0, BYTES, POSIX_FADV_DONTNEED), "reset cache");
	unsigned char *area = mmap(NULL, BYTES, PROT_READ, MAP_SHARED, disk, 0);
	check(area != MAP_FAILED && !madvise(area, BYTES, MADV_RANDOM), "disk mapping");
	close(disk);
#if UPAGER_FLOW == 2
	for (unsigned i = 0; i < PAGES; i += 2)
		check(!madvise(area + i * PAGE, PAGE, MADV_DONTDUMP), "split VMA");
#endif
#if UPAGER_FLOW
	unsigned vmas = flow_layout(area);
#endif
	require(!resident(area), "initial cache not empty");
	check(!pipe(ready) && !pipe(resume), "pipe");
	pid_t pid = fork();
	check(pid >= 0, "fork");
	if (!pid) {
		close(ready[0]);
		close(resume[1]);
		owner(area, ready[1], resume[0]);
	}
	close(ready[1]);
	close(resume[0]);
	require(read(ready[0], &token, 1) == 1 && token == 'R', "owner not ready");
	close(ready[0]);
	require(resident(area) == PAGES, "incomplete warmup");
	snapshot(events);
	for (int i = 0; i < COUNTERS; i++)
		require(!events[i], "expected a fresh cgroup without setup reclaim");
	printf("NATIVE_SCAN_SETUP cgid=%ju pages=%u waves=%u request_pages=%u swappiness=0\n",
	       (uintmax_t)cg.st_ino, PAGES, WAVES, FIRST_REQUEST);
	unsigned left = PAGES;
	for (unsigned i = 1; i <= WAVES; i++) {
		reclaim(i);
		unsigned n = resident(area);
		require(n < left, "no file cache eviction in wave");
		left = n;
	}
	unsigned missing = PAGES - left;
#if UPAGER_FLOW
	flow_toggle(area, left, enabled);
#endif
	check(write(resume[1], "G", 1) == 1, "resume");
	close(resume[1]);
	check(waitpid(pid, &status, 0) == pid, "waitpid");
	require(WIFEXITED(status) && !WEXITSTATUS(status), "owner readback");
	unsigned post = resident(area);
	/* A small final update can stay in per-CPU stats until the periodic
	 * flush. Bound the retry and exclude it from each write's latency.
	 */
	for (int i = 0; ; i++) {
		snapshot(events);
		if (events[STEAL] >= missing || i == 60)
			break;
		usleep(50000);
	}
	printf("NATIVE_SCAN_RESULT");
	for (int i = 0; i < COUNTERS; i++)
		printf(" %s=%lu", names[i], events[i]);
	printf(" missing=%u checked_bytes=%u data_ok=1 post=%u\n", missing, BYTES, post);
	require(events[SCAN] >= events[STEAL] && events[STEAL] == missing && post == PAGES,
		"scan/steal/residency mismatch");
	require(events[SCAN] == events[SCAN_PRO] && events[STEAL] == events[STEAL_PRO] &&
		!events[SCAN_DIR] && !events[STEAL_DIR] && !events[SCAN_BG] && !events[STEAL_BG],
		"unexpected reclaim source");
	require(!events[OOM] && !events[KILL], "oom");
#if UPAGER_FLOW
	printf("NATIVE_FLOW mode=%u vmas=%u resident=%u disabled=1 restored=1\n",
	       (unsigned)UPAGER_FLOW, vmas, left);
#endif
	return 0;
}
