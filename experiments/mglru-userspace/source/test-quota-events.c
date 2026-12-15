// SPDX-License-Identifier: GPL-2.0
/* Private socketpair and mock ioctl only. Never open a kernel selection. */
#define _GNU_SOURCE
#include <assert.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <linux/upager_batch.h>
#include <errno.h>
#include <unistd.h>

static int remaining, calls, sleeps;
static int fake_ioctl(int fd, unsigned long cmd, void *arg)
{
	assert(fd == 77 && cmd == UP_PRE_QUOTA_RETIRE && arg);
	calls++;
	if (remaining-- > 0) {
		errno = EAGAIN;
		return -1;
	}
	return 0;
}

static int fake_sleep(useconds_t us)
{
	assert(us == 1000);
	sleeps++;
	return 0;
}

#define ioctl fake_ioctl
#define usleep fake_sleep
#define main quota_main
#include "upager-quota.c"
#undef main
#undef ioctl
#undef usleep

int main(void)
{
	struct up_quota_result q = {};
	unsigned waits = 0;
	int s[2], ep, sig;
	enum event event;

	remaining = 4;
	assert(!retire(77, &q, &waits));
	assert(waits == 4 && calls == 5 && sleeps == 4);
	waits = calls = sleeps = 0;
	remaining = 2001;
	assert(retire(77, &q, &waits) == ETIMEDOUT);
	assert(waits == 2000 && calls == 2001 && sleeps == 2000);
	sig = stop_pipe();
	ep = epoll_create1(EPOLL_CLOEXEC);
	assert(ep >= 0 && sig >= 0);
	assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, s));
	assert(!watch(ep, sig, EPOLLIN));
	assert(!watch(ep, s[0], EPOLLPRI));
	assert(!wait_event(ep, sig, now_ms() + 5, &event) && event == TIMER);
	assert(send(s[1], "!", 1, MSG_OOB) == 1);
	assert(!wait_event(ep, sig, now_ms() + 100, &event) && event == PRI);
	assert(!kill(getpid(), SIGTERM));
	assert(!wait_event(ep, sig, now_ms() + 100, &event) && event == STOP);
	close(s[0]);
	close(s[1]);
	close(ep);
	return 0;
}
