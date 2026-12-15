// SPDX-License-Identifier: GPL-2.0
/* Synthetic memory.stat reads. No cgroup, perf, VM or real sleep. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static unsigned int step, flush_at, direct_lag, baseline, delta;
static bool fail_open, interrupted;

static FILE *snapshot(const char *path, const char *mode)
{
	static char row[128];
	unsigned int total = step >= flush_at ? baseline + delta : baseline;
	unsigned int direct = step >= flush_at + direct_lag ? total : baseline;
	int n;

	assert(!strcmp(path, "/sys/fs/cgroup/pagerlab/memory.stat"));
	assert(!strcmp(mode, "r"));
	if (fail_open)
		return NULL;
	n = snprintf(row, sizeof(row), "pgsteal %u\npgsteal_direct %u\n", total, direct);
	assert(n > 0 && (size_t)n < sizeof(row));
	return fmemopen(row, n, "r");
}

static int fake_sleep(useconds_t us)
{
	assert(us == 25000);
	step++;
	return interrupted ? -1 : 0;
}

#define fopen snapshot
#define usleep fake_sleep
#define main fixture_main
#include "mglru-ringd-fixture.c"
#undef main
#undef fopen
#undef usleep

int main(void)
{
	delta = 32;
	flush_at = 3;
	assert(!rotate_stats(0) && step == 3 && rotate_count == 1);
	assert(!strcmp(rotate_report[0], "ROTATE_STATS before=0 first=0 retries=3 after=32\n"));

	/* Direct accounting catches up two polls after the aggregate. */
	baseline = 32;
	step = 0;
	flush_at = 0;
	direct_lag = 2;
	assert(!rotate_stats(32) && step == 2 && rotate_count == 2);
	assert(!strcmp(rotate_report[1], "ROTATE_STATS before=32 first=64 retries=2 after=64\n"));
	assert(rotate_stats(32) == -1 && rotate_count == 2);

	/* Only the first 96 sleeps are allowed. */
	rotate_count = 0;
	step = 0;
	direct_lag = 0;
	flush_at = 97;
	assert(rotate_stats(32) == -1 && step == 96 && !rotate_count);
	step = 0;
	flush_at = 96;
	assert(!rotate_stats(32) && step == 96 && rotate_count == 1);

	delta = 33;
	assert(rotate_stats(32) == -1);
	baseline = 0;
	delta = 0;
	assert(rotate_stats(32) == -1);
	fail_open = true;
	assert(rotate_stats(0) == -1);
	fail_open = false;
	interrupted = true;
	step = 0;
	assert(rotate_stats(0) == -1 && step == 1 && rotate_count == 1);
	puts("simulated memory.stat: 9 cases passed");
	return 0;
}
