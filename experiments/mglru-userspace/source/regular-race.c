// SPDX-License-Identifier: GPL-2.0
/* Only linked into the disposable race and sprint daemons. Keep the old ARM
 * live while the independently paced owner reaches memory.max. */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <time.h>
#include <unistd.h>

#include "upager_ring.h"

static int delay_success(int rc)
{
	if (!rc) {
		struct timespec until;
		int saved = errno, err;

		if (clock_gettime(CLOCK_MONOTONIC, &until))
			_exit(125);
		until.tv_nsec += 450000000L;
		if (until.tv_nsec >= 1000000000L) {
			until.tv_sec++;
			until.tv_nsec -= 1000000000L;
		}
		do {
			err = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL);
		} while (err == EINTR);
		if (err)
			_exit(125);
		errno = saved;
	}
	return rc;
}

#ifdef REGULAR_SPRINT
int __real_up_ring_peek_run(struct up_ring_client *r, struct up_ring_run_peek *out);

int __wrap_up_ring_peek_run(struct up_ring_client *r, struct up_ring_run_peek *out)
{
	return delay_success(__real_up_ring_peek_run(r, out));
}
#else
int __real_up_ring_peek(struct up_ring_client *r, struct up_ring_peek *out);

int __wrap_up_ring_peek(struct up_ring_client *r, struct up_ring_peek *out)
{
	return delay_success(__real_up_ring_peek(r, out));
}
#endif
