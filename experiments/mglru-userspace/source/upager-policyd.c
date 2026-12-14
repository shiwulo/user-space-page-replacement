// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/upager_batch.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include "upager_select_batch.h"

static volatile sig_atomic_t stopping;

static void stop(int sig)
{
	(void)sig;
	stopping = 1;
}

static int64_t now_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		return -1;
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int stage(int fd, enum up_select_policy policy, uint64_t *seq, unsigned *count)
{
	struct up_batch_offer q[UP_PRE_WINDOWS];
	struct up_batch_reply r[UP_PRE_WINDOWS] = {};
	uint64_t last = *seq;
	unsigned total = 0;
	ssize_t n = read(fd, q, sizeof(q));

	if (n != sizeof(q))
		return n < 0 ? errno : EPROTO;
	for (unsigned w = 0; w < UP_PRE_WINDOWS; w++) {
		uint64_t masks[UP_BATCH_WORDS];

		if (!q[w].seq || q[w].seq <= last || q[w].count > UP_BATCH_MAX ||
		    q[w].limit > q[w].count || q[w].limit > 256)
			return EPROTO;
		for (unsigned i = 0; i < q[w].count; i++)
			if ((q[w].flags[i] & (UP_BATCH_FILE | UP_BATCH_DIRTY | UP_BATCH_ACTIVE)) != UP_BATCH_FILE)
				return EPROTO;
		if (up_select_batch(q[w].flags, q[w].count, q[w].limit, policy,
				    UINT64_C(927351) + q[w].seq, masks))
			return EPROTO;
		last = r[w].seq = q[w].seq;
		memcpy(r[w].mask, masks, sizeof(masks));
		total += q[w].limit;
	}
	if (!total)
		return EAGAIN;
	if (stopping)
		return EINTR;
	n = write(fd, r, sizeof(r));
	if (n != sizeof(r))
		return n < 0 ? errno : EPROTO;
	*seq = last;
	*count = total;
	return 0;
}

static int monitor(int fd)
{
	int64_t start = now_ms(), changed = start;
	uint32_t prior = 0;

	if (start < 0)
		return errno;
	while (!stopping) {
		struct up_pre_stats b;
		int64_t now = now_ms();

		if (now < 0)
			return errno;
		if (ioctl(fd, UP_PRE_STATS, &b)) {
			if (errno == EINTR)
				continue;
			return errno;
		}
		if (b.taken != prior) {
			changed = now;
			prior = b.taken;
		}
		if (now - start >= 1400 || b.dropped || !b.queued ||
		    (b.taken && b.queued < 384 && now - changed >= 50))
			break;
		usleep(25000);
	}
	return 0;
}

static int retire(int fd, struct up_pre_stats *b)
{
	for (unsigned i = 0; i < 5000; i++) {
		if (!ioctl(fd, UP_PRE_RETIRE, b))
			return 0;
		if (errno != EAGAIN && errno != EINTR)
			return errno;
		usleep(1000);
	}
	return ETIMEDOUT;
}

static int run(int ctl, int cg, enum up_select_policy policy)
{
	uint64_t seq = 0, rounds = 0, consumed = 0, reclaimed = 0;
	int err = 0;

	while (!stopping) {
		struct up_pre_stats b;
		unsigned count = 0;
		int fd = ioctl(ctl, UP_PRE_BIND, &cg);

		if (fd < 0) {
			if (errno != EAGAIN && errno != EBUSY && errno != EINTR) {
				err = errno;
				break;
			}
			if (!stopping)
				usleep(100000);
			continue;
		}
		int rc = stopping ? EINTR : stage(fd, policy, &seq, &count);
		if (rc) {
			close(fd);
			if (rc != ESTALE && rc != EAGAIN && rc != EINTR) {
				err = rc;
				break;
			}
			if (!stopping)
				usleep(100000);
			continue;
		}
		rounds++;
		printf("STAGED generation=%" PRIu64 " seq=%" PRIu64 " selected=%u\n", rounds, seq, count);
		err = monitor(fd);
		rc = retire(fd, &b);
		if (close(fd) && !err)
			err = errno;
		if (rc) {
			err = rc;
			break;
		}
		if (count != b.selected || b.selected != b.taken + b.queued + b.dropped ||
		    b.taken != b.direct || b.kswapd || b.reclaimed > b.isolated || b.isolated > b.taken) {
			err = EPROTO;
			break;
		}
		consumed += b.taken;
		reclaimed += b.reclaimed;
		printf("RETIRED generation=%" PRIu64 " taken=%u isolated=%u reclaimed=%u "
		       "unused=%u expired=%u fallback=%llu\n", rounds, b.taken, b.isolated,
		       b.reclaimed, b.queued, b.dropped, b.fallback);
		if (err || ferror(stdout)) {
			if (!err)
				err = EIO;
			break;
		}
	}
	printf("STOP generations=%" PRIu64 " taken=%" PRIu64 " reclaimed=%" PRIu64 " error=%d\n",
	       rounds, consumed, reclaimed, err);
	return err ? err : (ferror(stdout) ? EIO : 0);
}

int main(int argc, char **argv)
{
	struct sigaction sa = { .sa_handler = stop };

	if (argc != 5 || strcmp(argv[1], "--cgroup") || strcmp(argv[3], "--policy") ||
	    (strcmp(argv[4], "cold") && strcmp(argv[4], "random"))) {
		fprintf(stderr, "usage: upager-policyd --cgroup PATH --policy cold|random\n");
		return 2;
	}
	sigemptyset(&sa.sa_mask);
	if (sigaction(SIGINT, &sa, NULL) || sigaction(SIGTERM, &sa, NULL))
		return 2;
	setvbuf(stdout, NULL, _IOLBF, 0);
	int cg = open(argv[2], O_DIRECTORY | O_RDONLY | O_CLOEXEC);
	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	if (cg < 0 || ctl < 0) {
		perror("upager-policyd open");
		return 2;
	}
	int err = run(ctl, cg, !strcmp(argv[4], "cold") ? UP_POLICY_COLD_FIRST : UP_POLICY_RANDOM);
	close(ctl);
	close(cg);
	if (err)
		fprintf(stderr, "upager-policyd: %s\n", strerror(err));
	return !!err;
}
