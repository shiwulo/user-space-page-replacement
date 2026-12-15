// SPDX-License-Identifier: GPL-2.0
/* Guest only. One mm, 16 resident pages. Never print addresses. */
#define _GNU_SOURCE
#include "host-perf-client.h"
#include <sched.h>
#include <sys/mman.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "MINUTE_FAIL line=%d\n", __LINE__); exit(2); } } while (0)
#define SECOND UINT64_C(1000000000)
enum { N = 16, PAGE = 4096 };
static volatile uint8_t *data;
static uint64_t frames[N];
static int pagemap, channel;

static void wait_until(uint64_t target)
{
	struct timespec ts = { .tv_sec = target / SECOND, .tv_nsec = target % SECOND };
	int rc;

	do {
		rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
	} while (rc == EINTR);
	CHECK(!rc);
}

static void verify_frames(int init)
{
	uint64_t v[N];
	off_t off = ((uintptr_t)data / PAGE) * sizeof(v[0]);

	CHECK(pread(pagemap, v, sizeof(v), off) == sizeof(v));
	for (unsigned i = 0; i < N; i++) {
		uint64_t pfn = v[i] & ((UINT64_C(1) << 55) - 1);

		CHECK((v[i] >> 62) == 2 && pfn >= 256 && pfn < 524288);
		if (init)
			frames[i] = pfn;
		CHECK(frames[i] == pfn);
		for (unsigned j = 0; j < i; j++)
			CHECK(frames[j] != pfn);
	}
}

static void heat(unsigned group, unsigned epoch, unsigned repeats)
{
	unsigned first = group * (N / 2);

	for (unsigned r = 0; r < repeats; r++)
		for (unsigned i = first; i < first + N / 2; i++) {
			unsigned off = 19 + 197 * i + 17 * epoch;

			(void)data[(size_t)i * PAGE + off];
		}
}

static void exchange(const char *request, const char *expected)
{
	char reply[AP_HOST_CAP];

	CHECK(!ap_host_exchange(channel, request, reply, 5000) && !strcmp(reply, expected));
}

static void observe(unsigned window, unsigned group, unsigned epoch, uint64_t elapsed)
{
	char cmd[64], reply[64];

	verify_frames(0);
	snprintf(cmd, sizeof(cmd), "START %u\n", window);
	snprintf(reply, sizeof(reply), "STARTED %u", window);
	exchange(cmd, reply);
	heat(group, epoch, 24576);
	snprintf(cmd, sizeof(cmd), "STOP %u\n", window);
	exchange(cmd, "RECORDED");
	verify_frames(0);
	printf("MINUTE_WINDOW window=%u group=%c elapsed_ns=%" PRIu64 " stable=1 loads=196608\n",
	       window, 'A' + group, elapsed);
}

int main(int argc, char **argv)
{
	unsigned seconds = argc == 2 && !strcmp(argv[1], "quick") ? 3 : 60;
	cpu_set_t set;
	char registration[256] = "MAP";
	uint64_t start;

	setvbuf(stdout, NULL, _IOLBF, 0);
	CHECK(argc == 1 || seconds == 3);
	CPU_ZERO(&set);
	CPU_SET(0, &set);
	CHECK(!sched_setaffinity(0, sizeof(set), &set));
	CHECK(sysconf(_SC_PAGESIZE) == PAGE);
	data = mmap(NULL, N * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(data != MAP_FAILED);
	memset((void *)data, 0x3d, N * PAGE);
	CHECK(!mlock((void *)data, N * PAGE));
	pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
	CHECK(pagemap >= 0);
	verify_frames(1);
	channel = ap_host_open();
	CHECK(channel >= 0);
	for (unsigned i = 0; i < N; i++)
		snprintf(registration + strlen(registration), 8, " %05x", (unsigned)frames[i]);
	strcat(registration, "\n");
	exchange(registration, "MAPPED");
	start = ap_host_ns();
	CHECK(start);
	for (unsigned epoch = 0; epoch < 3; epoch++) {
		unsigned group = epoch % 2, period = seconds * 10;
		uint64_t base = start + seconds * SECOND * epoch;

		wait_until(base);
		uint64_t elapsed = ap_host_ns() - start;

		heat(group, epoch, 512);
		printf("MINUTE_SWITCH epoch=%u group=%c elapsed_ns=%" PRIu64 " seconds=%u\n",
		       epoch, 'A' + group, elapsed, seconds);
		for (unsigned tick = 0; tick < period; tick++) {
			wait_until(base + tick * (SECOND / 10));
			heat(group, epoch, 512);
			for (unsigned j = 0; j < 3; j++)
				if (tick == period * (2 * j + 1) / 6)
					observe(epoch * 3 + j + 1, group, epoch, ap_host_ns() - start);
		}
	}
	wait_until(start + 3 * seconds * SECOND);
	verify_frames(0);
	exchange("DONE\n", "FINISHED");
	printf("MINUTE_DONE elapsed_ns=%" PRIu64 " stable=1\n", ap_host_ns() - start);
	close(channel);
	close(pagemap);
	return 0;
}
