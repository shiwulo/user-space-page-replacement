// SPDX-License-Identifier: GPL-2.0
/* Run the actual daemon loop against scripted system calls, without a guest. */
#define _GNU_SOURCE
#include <assert.h>
#include <poll.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int fake_ioctl(int, unsigned long, ...);
static int fake_sleep(useconds_t);
static int fake_close(int);
static ssize_t fake_read(int, void *, size_t);
static ssize_t fake_write(int, const void *, size_t);

static int fake_poll(struct pollfd *, nfds_t, int);
#define poll fake_poll
#define ioctl fake_ioctl
#define usleep fake_sleep
#define close fake_close
#define read fake_read
#define write fake_write
#define main policy_main
#include "upager-policyd.c"
#undef main

enum scenario { RETRY, TIMEOUT, GONE, CANCEL, STALE, EMPTY, BAD_STATS, BUSY };
static enum scenario scenario;
static int next_attempts, retires, polls, writes, closes, sleeps;

static short readiness;
static int fake_poll(struct pollfd *pfd, nfds_t n, int timeout)
{
	if (pipeline) {
		assert(timeout == 25 && pfd->fd == 3 && n == 1);
		assert(pfd->events == (polls == 1 ? POLLIN | POLLPRI : POLLPRI));
		pfd->revents = polls == 1 ? POLLIN : POLLPRI;
		if (polls == 2)
			stop(SIGTERM);
		return 1;
	}
	if (chain) {
		assert(!timeout && n == 1 && pfd->fd == 3 && pfd->events == POLLPRI);
		if (polls == 1)
			return 0;
		pfd->revents = readiness;
		return 1;
	}
	assert(recycle && n == 1 && pfd->fd == 3 && pfd->events == POLLPRI);
	assert(timeout > 0 && timeout <= 5000);
	pfd->revents = readiness;
	return 1;
}

static int fake_ioctl(int fd, unsigned long cmd, ...)
{
	if (pipeline) {
		if (cmd == UP_PRE_BIND_CHAIN_ANON)
			return 3;
		if (cmd == UP_PRE_CACHE_NEXT) {
			assert(fd == 3 && !retires);
			if (!next_attempts++) {
				errno = EBUSY;
				return -1;
			}
			return 4;
		}
		va_list ap;
		va_start(ap, cmd);
		struct up_pre_stats stat = {
			.selected = 1, .taken = 1, .isolated = 1, .direct = 1, .reclaimed = fd == 4
		};
		if (cmd == UP_PRE_STATS || cmd == UP_PRE_RETIRE) {
			*va_arg(ap, struct up_pre_stats *) = stat;
			if (cmd == UP_PRE_STATS)
				polls++;
			else
				retires++;
		} else if (cmd == UP_PRE_CHAIN) {
			assert(fd == 3);
			*va_arg(ap, struct up_pre_chain *) = (struct up_pre_chain){ .second = stat, .authorized = 1 };
		} else if (cmd == UP_PRE_TRANSFER) {
			assert(fd == 4);
			*va_arg(ap, struct up_pre_transfer *) = (struct up_pre_transfer){ 1, 1 };
		} else {
			assert(cmd == UP_PRE_PAGEOUT || (fd == 3 && cmd == UP_PRE_AGED));
			*va_arg(ap, unsigned *) = fd == 3;
		}
		va_end(ap);
		return 0;
	}
	if (background) {
		if (cmd == UP_PRE_BIND_BACKGROUND) {
			assert(fd == 1 && !writes);
			return 3;
		}
		if (cmd == UP_PRE_BG_NEXT) {
			assert(fd == 3 + next_attempts && retires == next_attempts);
			return 4 + next_attempts++;
		}
		va_list ap;
		va_start(ap, cmd);
		if (cmd == UP_PRE_REMAINING) {
			assert(fd == 3 && writes == 2 && !polls++);
			*va_arg(ap, __u32 *) = 0;
		} else {
			assert(cmd == UP_PRE_RETIRE && fd == 3 + retires++);
			*va_arg(ap, struct up_pre_stats *) = (struct up_pre_stats){
				.selected = 1, .taken = 1, .isolated = 1, .reclaimed = 1,
				.kswapd = 1, .direct = scenario == BAD_STATS && fd == 4
			};
		}
		va_end(ap);
		return 0;
	}
	if (cmd == UP_PRE_NEXT) {
		assert(scenario == BUSY && fd == 3);
		next_attempts++;
		errno = EBUSY;
		return -1;
	}
	va_list args;
	va_start(args, cmd);
	if (cmd == UP_PRE_BIND) {
		va_end(args);
		assert(fd == 1);
		if (scenario == CANCEL)
			stop(SIGTERM);
		if (scenario == GONE && closes) {
			errno = ENODEV;
			return -1;
		}
		return 3;
	}
	if (cmd == UP_PRE_REMAINING) {
		__u32 *queued = va_arg(args, __u32 *);

		va_end(args);
		assert(fd == 3 && !polls++);
		if (scenario == BAD_STATS) {
			errno = EIO;
			return -1;
		}
		*queued = 0;
		return 0;
	}
	struct up_pre_stats *b = va_arg(args, struct up_pre_stats *);
	va_end(args);
	assert(fd == 3);
	*b = (struct up_pre_stats){ .selected = 1, .taken = 1 };
	if (cmd == UP_PRE_STATS) {
		assert(!retires && (chain || !polls));
		polls++;
		if (scenario == BAD_STATS) {
			errno = EIO;
			return -1;
		}
		return 0;
	}
	assert(cmd == UP_PRE_RETIRE);
	retires++;
	if (scenario == TIMEOUT || (scenario == RETRY && retires <= 4)) {
		errno = retires == 1 ? EINTR : EAGAIN;
		return -1;
	}
	b->direct = b->isolated = b->reclaimed = 1;
	if (scenario == RETRY || scenario == BUSY)
		stop(SIGTERM);
	return 0;
}

static int fake_sleep(useconds_t us)
{
	sleeps++;
	if (chain) {
		assert(us == 25000 && sleeps == 1);
	} else if (scenario == STALE || scenario == EMPTY) {
		assert(us == 100000);
		stop(SIGINT);
	} else {
		assert(us == 1000 && (retires || scenario == BUSY));
	}
	return 0;
}

static int fake_close(int fd)
{
	assert(fd == 3 + closes++ && (pipeline || background || fd == 3));
	return 0;
}

static ssize_t fake_read(int fd, void *buf, size_t len)
{
	struct up_batch_offer *q = buf;
	if (pipeline || background) {
		unsigned windows = fd == 3 || background ? UP_BG_WINDOWS : UP_PRE_WINDOWS;
		assert(len == windows * sizeof(*q));
		memset(buf, 0, len);
		for (unsigned i = 0; i < windows; i++)
			q[i].seq = (fd - 3) * UP_BG_WINDOWS + i + 1;
		q->count = q->limit = 1;
		q->flags[0] = background ? UP_BATCH_FILE : fd == 3 ? UP_BATCH_ACTIVE : UP_BATCH_UNMAPPED_SWAP;
		return len;
	}
	assert(fd == 3 && len == UP_PRE_WINDOWS * sizeof(*q) && !stopping);
	memset(buf, 0, len);
	for (unsigned i = 0; i < UP_PRE_WINDOWS; i++)
		q[i].seq = i + 1;
	if (scenario != EMPTY)
		q->count = q->limit = 1;
	q->flags[0] = UP_BATCH_FILE;
	return len;
}

static ssize_t fake_write(int fd, const void *buf, size_t len)
{
	const struct up_batch_reply *r = buf;
	if (background) {
		assert(len == UP_BG_WINDOWS * sizeof(*r) && fd == 3 + writes++ && r->mask[0] == 1);
		if (fd == 5)
			stop(SIGTERM);
		return len;
	}
	if (pipeline) {
		assert(fd == 3 + writes++ && r->mask[0] == 1 && !retires);
		assert(len == (fd == 3 ? 2 * UP_BG_WINDOWS : UP_PRE_WINDOWS) * sizeof(*r));
		assert(fd == 4 || r[UP_BG_WINDOWS].mask[0] == 1);
		return len;
	}
	assert(fd == 3 && !writes++ && r->mask[0] == 1 && !stopping);
	if (scenario == STALE) {
		errno = ESTALE;
		return -1;
	}
	return len;
}

int main(void)
{
	const int errors[] = { 0, ETIMEDOUT, ENODEV, 0, 0, 0, EIO, 0 };
	const int attempts[] = { 5, 5000, 1, 0, 0, 0, 1, 1 };
	const int waits[] = { 4, 5000, 0, 0, 1, 1, 0, 5 };

	for (scenario = RETRY; scenario <= BUSY; scenario++) {
		stopping = retires = polls = writes = closes = sleeps = 0;
		assert(run(1, 2, UP_POLICY_RANDOM, scenario == BUSY ? 2 : 1) == errors[scenario]);
		assert(retires == attempts[scenario] && sleeps == waits[scenario]);
		assert(closes == 1 && writes == (scenario != CANCEL && scenario != EMPTY));
	}
	assert(next_attempts == 6);
	struct up_pre_stats final;
	scenario = RETRY;
	recycle = 1;
	retires = sleeps = 0;
	readiness = POLLPRI;
	assert(!retire(3, &final) && retire_waits == 3 && retires == 5 && !sleeps);
	retires = 0;
	readiness = POLLHUP;
	assert(retire(3, &final) == EIO && retires == 2 && !sleeps);
	chain = 2;
	aging = 1;
	recycle = stopping = retires = 0;
	for (int fail = 0; fail <= 1; fail++) {
		polls = sleeps = 0;
		readiness = fail ? POLLHUP : POLLPRI;
		assert(monitor(3, 1400, now_ms(), 1, 0) == (fail ? EIO : 0));
		assert(polls == 2 && sleeps == 1);
	}
	pipeline = cascade = anonymous = aging = 1;
	chain = 2;
	stopping = closes = polls = writes = next_attempts = retires = busy_retries = 0;
	assert(!run(1, 2, UP_POLICY_RANDOM, 1));
	assert(next_attempts == 2 && busy_retries == 1 && polls == 2);
	assert(writes == 2 && retires == 2 && closes == 2);
	pipeline = cascade = drain = anonymous = aging = chain = 0;
	background = 1;
	for (int fail = 0; fail <= 1; fail++) {
		scenario = fail ? BAD_STATS : RETRY;
		stopping = closes = polls = writes = next_attempts = retires = busy_retries = 0;
		assert(run(1, 2, UP_POLICY_RANDOM, 2) == (fail ? EPROTO : 0));
		assert(next_attempts == 2 && writes == 3 && retires == 3 && closes == 3);
	}
	puts("15 daemon scenarios passed");
	return 0;
}
