// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/upager_batch.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include "upager_select_batch.h"

enum policy { ANON, FILE_FIRST, BALANCED, PLAN_ANON, PLAN_FILE, PLAN_BALANCED, PLAN_ONLY };
static const char *const policies[] = {
	"anon", "file", "balanced", "plan-anon", "plan-file", "plan-balanced", "plan-only"
};
static const char *const names[] = {"anon", "file"};

static int64_t now_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		return -1;
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int prepare(const struct up_batch_offer q[2], struct up_quota_reply *r,
		   enum policy policy, uint64_t last)
{
	memset(r, 0, sizeof(*r));
	if (q[0].seq <= last || !q[1].seq || q[1].seq != q[0].seq + 1)
		return EPROTO;
	for (unsigned k = 0; k < 2; k++) {
		uint64_t mask[8];

		if (q[k].count != 512 || q[k].limit != 384)
			return EPROTO;
		for (unsigned i = 0; i < 512; i++) {
			unsigned f = q[k].flags[i];
			unsigned allowed = UP_BATCH_REFERENCED |
				(k ? UP_BATCH_FILE : UP_BATCH_DIRTY | UP_BATCH_UNMAPPED_SWAP);

			if (!!(f & UP_BATCH_FILE) != k || (f & ~allowed))
				return EPROTO;
		}
		if (up_select_batch(q[k].flags, 512, 384, UP_POLICY_COLD_FIRST,
				    UINT64_C(927351) + q[k].seq, mask))
			return EPROTO;
		r->masks[k].seq = q[k].seq;
		memcpy(r->masks[k].mask, mask, sizeof(mask));
	}
	if (policy == PLAN_ONLY) {
		for (unsigned b = 1; b <= 384; b++)
			r->file[b] = b;
		return 0;
	}
	if (policy >= PLAN_ANON) {
		policy -= PLAN_ANON;
		r->anon[1] = policy != FILE_FIRST;
		r->file[1] = policy == FILE_FIRST;
	}
	for (unsigned b = 2; b <= 512; b++) {
		unsigned h = (3 * b + 2) / 4;

		if (h >= b)
			h = b - 1;
		r->anon[b] = policy == BALANCED ? (b + 1) / 2 : policy == ANON ? h : b - h;
		r->file[b] = b - r->anon[b];
	}
	return 0;
}

static void staged(uint64_t gen, const struct up_batch_offer q[2],
		   const struct up_quota_reply *r, enum policy p)
{
	uint64_t hash = UINT64_C(14695981039346656037);

	for (unsigned i = 0; i <= 512; i++) {
		uint32_t pair = r->anon[i] | ((uint32_t)r->file[i] << 16);

		for (unsigned j = 0; j < 32; j += 8)
			hash = (hash ^ ((pair >> j) & 255)) * UINT64_C(1099511628211);
	}
	for (unsigned k = 0; k < 2; k++) {
		printf("QD_PICK gen=%" PRIu64 " name=%s seq=%llu flags=", gen, names[k], q[k].seq);
		for (unsigned i = 0; i < 512; i++)
			putchar("0123456789abcdef"[q[k].flags[i] & 15]);
		printf(" mask=");
		for (unsigned i = 0; i < 8; i++)
			printf("%016llx", r->masks[k].mask[i]);
		putchar('\n');
	}
	printf("QD_STAGED gen=%" PRIu64 " policy=%s seq_anon=%llu seq_file=%llu hash=%016" PRIx64
	       " anon=384 file=384\n", gen, policies[p], q[0].seq, q[1].seq, hash);
}

static int report(uint64_t gen, const char *reason, unsigned waits, const struct up_quota_result *q)
{
	unsigned out = 0;

	printf("QD_RETIRE gen=%" PRIu64 " reason=%s waits=%u count=%u overflow=%u\n",
	       gen, reason, waits, q->count, q->overflow);
	for (unsigned i = 0; i < q->count && i < 64; i++) {
		const struct up_quota_round *r = &q->rows[i];

		printf("QD_ROW gen=%" PRIu64 " idx=%u before_anon=%u before_file=%u cap_anon=%u "
		       "cap_file=%u priority=%u assigned_anon=%u assigned_file=%u taken_anon=%u "
		       "taken_file=%u isolated_anon=%u isolated_file=%u reclaimed_anon=%u "
		       "reclaimed_file=%u pageout=%u\n", gen, i, r->before_anon, r->before_file,
		       r->cap_anon, r->cap_file, r->priority, r->assigned_anon, r->assigned_file,
		       r->taken_anon, r->taken_file, r->isolated_anon, r->isolated_file,
		       r->reclaimed_anon, r->reclaimed_file, r->pageout);
		out += r->pageout;
	}
	for (unsigned k = 0; k < 2; k++) {
		const struct up_pre_stats *s = k ? &q->file : &q->anon;

		printf("QD_CLASS gen=%" PRIu64 " name=%s selected=%u taken=%u queued=%u dropped=%u "
		       "isolated=%u reclaimed=%u direct=%u kswapd=%u fallback=%llu\n",
		       gen, names[k], s->selected, s->taken, s->queued, s->dropped,
		       s->isolated, s->reclaimed, s->direct, s->kswapd, s->fallback);
	}
	printf("QD_DONE gen=%" PRIu64 " pageout=%u\n", gen, out);
	if (ferror(stdout))
		return EIO;
	return q->overflow || q->count > 64 ? EOVERFLOW : 0;
}

static int watch(int ep, int fd, unsigned mask)
{
	struct epoll_event e = { .events = mask, .data.fd = fd };

	return epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e) ? errno : 0;
}

/* Keep the pipe readable until process exit, even across retire retries. */
static volatile sig_atomic_t stop_fd;

static void request_stop(int signo)
{
	int saved = errno;

	(void)signo;
	while (write(stop_fd, "!", 1) < 0 && errno == EINTR)
		;
	errno = saved;
}

static int stop_pipe(void)
{
	struct sigaction action = { .sa_handler = request_stop, .sa_flags = SA_RESTART };
	int fds[2];

	if (pipe2(fds, O_CLOEXEC | O_NONBLOCK))
		return -1;
	stop_fd = fds[1];
	sigemptyset(&action.sa_mask);
	sigaddset(&action.sa_mask, SIGINT);
	sigaddset(&action.sa_mask, SIGTERM);
	if (sigaction(SIGINT, &action, NULL) || sigaction(SIGTERM, &action, NULL) ||
	    sigprocmask(SIG_UNBLOCK, &action.sa_mask, NULL))
		return -1;
	return fds[0];
}

enum event { TIMER, STOP, PRI };

static int wait_event(int ep, int sig, int64_t until, enum event *why)
{
	for (;;) {
		struct epoll_event e[2];
		int64_t now = now_ms();

		if (now < 0)
			return errno;
		int n = epoll_wait(ep, e, 2, until > now ? (int)(until - now) : 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return errno;
		}
		*why = TIMER;
		for (int i = 0; i < n; i++) {
			if (e[i].events & (EPOLLERR | EPOLLHUP))
				return EIO;
			if (e[i].data.fd == sig)
				*why = STOP;
			else if (*why != STOP)
				*why = PRI;
		}
		return 0;
	}
}

static int retire(int fd, struct up_quota_result *q, unsigned *waits)
{
	int64_t start = now_ms();

	if (start < 0)
		return errno;
	while (ioctl(fd, UP_PRE_QUOTA_RETIRE, q)) {
		if (errno != EAGAIN && errno != EINTR)
			return errno;
		int64_t now = now_ms();
		if (now < 0)
			return errno;
		if (now - start >= 2000 || *waits >= 2000)
			return ETIMEDOUT;
		(*waits)++;
		usleep(1000);
	}
	return 0;
}

static int serve(int ctl, int cg, int ep, int sig, enum policy p)
{
	static const char *const reasons[] = {"timer", "stop", "pri"};
	uint64_t gen = 0, last = 0, retries = 0;
	int64_t next = 0;
	enum event why;

	for (;;) {
		struct up_batch_offer q[2];
		struct up_quota_reply r;
		struct up_quota_result result = {};
		unsigned waits = 0;
		int rc = wait_event(ep, sig, next, &why);

		if (rc)
			return rc;
		if (why == STOP)
			break;
		int64_t start = now_ms();
		if (start < 0)
			return errno;
		int fd = ioctl(ctl, p >= PLAN_ANON ? UP_PRE_BIND_PLAN : UP_PRE_BIND_QUOTA, &cg);
		if (fd < 0) {
			if (errno != EAGAIN && errno != EBUSY && errno != EINTR)
				return errno;
			retries++;
			next = start + 50;
			continue;
		}
		ssize_t n = read(fd, q, sizeof(q));
		if (n != sizeof(q))
			rc = n < 0 ? errno : EPROTO;
		if (!rc)
			rc = prepare(q, &r, p, last);
		if (!rc)
			rc = watch(ep, fd, EPOLLPRI);
		if (!rc)
			rc = wait_event(ep, sig, 0, &why);
		if (!rc && why != STOP) {
			n = write(fd, &r, sizeof(r));
			if (n != sizeof(r))
				rc = n < 0 ? errno : EPROTO;
		}
		if (rc || why == STOP) {
			if (close(fd) && !rc)
				return errno;
			if (rc)
				return rc;
			break;
		}
		last = q[1].seq;
		staged(++gen, q, &r, p);
		rc = wait_event(ep, sig, start + 1400, &why);
		int err = retire(fd, &result, &waits);
		if (close(fd) && !rc)
			rc = errno;
		if (err)
			return err;
		if (rc)
			return rc;
		rc = report(gen, reasons[why], waits, &result);
		if (rc)
			return rc;
		if (why == STOP)
			break;
		next = 0;
		/* Give the native pass that ended this plan a head start.
		 * This is a cooldown, not a completion notification.
		 */
		if (p >= PLAN_ANON && why == PRI) {
			next = now_ms();
			if (next < 0)
				return errno;
			next += 50;
		}
	}
	printf("QD_STOP staged=%" PRIu64 " retired=%" PRIu64 " retries=%" PRIu64 "\n",
	       gen, gen, retries);
	return ferror(stdout) ? EIO : 0;
}

int main(int argc, char **argv)
{
	const char *path = NULL, *name = NULL;
	enum policy p;

	for (int i = 1; i + 1 < argc; i += 2) {
		if (!strcmp(argv[i], "--cgroup") && !path)
			path = argv[i + 1];
		else if (!strcmp(argv[i], "--policy") && !name)
			name = argv[i + 1];
		else
			break;
	}
	for (p = ANON; p <= PLAN_ONLY && name && strcmp(name, policies[p]); p++)
		;
	if (argc != 5 || !path || !name || p > PLAN_ONLY) {
		fprintf(stderr, "usage: upager-quota --cgroup PATH --policy "
			"file|anon|balanced|plan-file|plan-anon|plan-balanced|plan-only\n");
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	int sig = stop_pipe();
	if (sig < 0)
		goto fail;
	int ep = epoll_create1(EPOLL_CLOEXEC);
	if (ep < 0)
		goto fail;
	int cg = open(path, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
	if (cg < 0)
		goto fail;
	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	if (ctl < 0)
		goto fail;
	int rc = watch(ep, sig, EPOLLIN);
	if (!rc)
		rc = serve(ctl, cg, ep, sig, p);
	close(ctl);
	close(cg);
	close(ep);
	if (!rc)
		return 0;
	errno = rc;
fail:
	perror("upager-quota");
	return 1;
}
