// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/upager_batch.h>
#include <signal.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include "upager_select_batch.h"

static volatile sig_atomic_t stopping;
static int anonymous, drain, recycle, aging, chain, cascade, background;
static unsigned notifications, retire_waits, busy_retries;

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

static int stage(int fd, enum up_select_policy policy, uint64_t *seq, unsigned *count, unsigned *clean)
{
	unsigned windows = (aging || background) ? UP_BG_WINDOWS : UP_PRE_WINDOWS;
	struct up_batch_offer q[UP_BG_WINDOWS];
	struct up_batch_reply r[2 * UP_BG_WINDOWS] = {};
	uint64_t last = *seq;
	unsigned total = 0;
	ssize_t n = read(fd, q, windows * sizeof(*q));

	if (n < 0 || (size_t)n != windows * sizeof(*q))
		return n < 0 ? errno : EPROTO;
	for (unsigned w = 0; w < windows; w++) {
		uint64_t masks[UP_BATCH_WORDS] = {};
		unsigned selected = 0;

		if (!q[w].seq || q[w].seq <= last || q[w].count > UP_BATCH_MAX ||
		    q[w].limit > q[w].count || q[w].limit > 256)
			return EPROTO;
		for (unsigned i = 0; i < q[w].count; i++)
			if (!!(q[w].flags[i] & UP_BATCH_ACTIVE) != aging ||
			    (anonymous ? (q[w].flags[i] & UP_BATCH_FILE) :
			     (q[w].flags[i] & (UP_BATCH_FILE | UP_BATCH_DIRTY)) != UP_BATCH_FILE))
				return EPROTO;
		if (drain) {
			for (unsigned i = 0; i < q[w].count && selected < q[w].limit; i++)
				if ((q[w].flags[i] & (UP_BATCH_UNMAPPED_SWAP | UP_BATCH_DIRTY)) ==
				    UP_BATCH_UNMAPPED_SWAP) {
					up_mask_set(masks, i);
					selected++;
				}
		} else {
			selected = q[w].limit;
			if (cascade)
				selected = (selected + 3) / 4;
			if (up_select_batch(q[w].flags, q[w].count, selected, policy,
					    UINT64_C(927351) + q[w].seq, masks))
				return EPROTO;
		}
		for (unsigned i = 0; i < q[w].count; i++)
			if ((masks[i / 64] & (UINT64_C(1) << (i % 64))) &&
			    (q[w].flags[i] & (UP_BATCH_UNMAPPED_SWAP | UP_BATCH_DIRTY)) ==
			    UP_BATCH_UNMAPPED_SWAP)
				(*clean)++;
		last = r[w].seq = q[w].seq;
		memcpy(r[w].mask, masks, sizeof(masks));
		if (chain) {
			struct up_batch_reply *second = &r[windows + w];
			unsigned ordinal = total;

			second->seq = last;
			for (unsigned i = 0; i < q[w].count; i++) {
				uint64_t bit = UINT64_C(1) << (i % 64);

				if (!(masks[i / 64] & bit))
					continue;
				if (chain == 2 || !(ordinal & 1))
					second->mask[i / 64] |= bit;
				ordinal++;
			}
		}
		total += selected;
	}
	if (!total)
		return EAGAIN;
	if (stopping)
		return EINTR;
	if (chain)
		windows *= 2;
	n = write(fd, r, windows * sizeof(*r));
	if (n < 0 || (size_t)n != windows * sizeof(*r))
		return n < 0 ? errno : EPROTO;
	*seq = last;
	*count = total;
	return 0;
}

static int monitor(int fd, int interval, int64_t created, unsigned selected)
{
	int64_t start = now_ms(), changed = start;
	uint32_t prior = 0;

	if (start < 0)
		return errno;
	while (!stopping) {
		struct up_pre_stats b = {};
		int64_t now = now_ms();

		if (now < 0)
			return errno;
		int hint = !anonymous && !aging;
		if (hint ? ioctl(fd, UP_PRE_REMAINING, &b.queued) : ioctl(fd, UP_PRE_STATS, &b)) {
			if (errno == EINTR)
				continue;
			return errno;
		}
		if (hint) {
			if (b.queued > selected)
				return EPROTO;
			b.taken = selected - b.queued;
		}
		if (b.taken != prior) {
			changed = now;
			prior = b.taken;
		}
		if (now - created >= 1400 || now - start >= interval || b.dropped)
			break;
		/* STATS only covers the first queue. POLLPRI covers both. */
		if (chain && !cascade && !b.queued) {
			struct pollfd pfd = { .fd = fd, .events = POLLPRI };
			int rc = poll(&pfd, 1, 0);

			if (rc < 0 && errno != EINTR)
				return errno;
			if (rc > 0 && pfd.revents != POLLPRI)
				return EIO;
			if (rc > 0)
				break;
		} else if (!chain && (!b.queued ||
			   (b.taken && b.queued < 384 && now - changed >= 50))) {
			break;
		}
		if (recycle || cascade) {
			struct pollfd pfd = { .fd = fd, .events = POLLPRI };
			int rc = poll(&pfd, 1, 25);

			if (rc < 0 && errno != EINTR)
				return errno;
			if (rc > 0 && pfd.revents != POLLPRI)
				return EIO;
			if (rc > 0) {
				notifications++;
				break;
			}
		} else {
			usleep(25000);
		}
	}
	return 0;
}

static int retire(int fd, struct up_pre_stats *b)
{
	int64_t start = now_ms();

	if (start < 0)
		return errno;
	for (unsigned i = 0; i < 5000; i++) {
		if (!ioctl(fd, UP_PRE_RETIRE, b))
			return 0;
		if ((recycle || cascade) && errno == EINTR)
			continue;
		if (errno != EAGAIN && errno != EINTR)
			return errno;
		if (recycle || cascade) {
			struct pollfd pfd = { .fd = fd, .events = POLLPRI };
			int64_t now = now_ms();

			if (now < 0)
				return errno;
			if (now - start >= 5000)
				return ETIMEDOUT;
			retire_waits++;
			int rc = poll(&pfd, 1, 5000 - (int)(now - start));
			if (rc < 0 && errno != EINTR)
				return errno;
			if (rc > 0 && pfd.revents != POLLPRI)
				return EIO;
		} else {
			usleep(1000);
		}
	}
	return ETIMEDOUT;
}

struct selection {
	int fd;
	unsigned count;
	uint64_t gen;
	int64_t created;
};

static int fill(struct selection *slot, int ctl, int cg, int parent,
		enum up_select_policy policy, uint64_t *seq, uint64_t *rounds)
{
	slot->created = now_ms();
	if (slot->created < 0)
		return errno;
	unsigned long cmd;

	if (background)
		cmd = UP_PRE_BIND_BACKGROUND;
	else if (chain)
		cmd = anonymous ? UP_PRE_BIND_CHAIN_ANON : UP_PRE_BIND_CHAIN;
	else if (aging)
		cmd = UP_PRE_BIND_AGE_FILE;
	else
		cmd = anonymous ? UP_PRE_BIND_ANON : UP_PRE_BIND;
	int fd = parent < 0 ? ioctl(ctl, cmd, &cg) : ioctl(parent, UP_PRE_NEXT);
	int rc;

	if (fd < 0)
		return errno;
	unsigned clean = 0;
	rc = stopping ? EINTR : stage(fd, policy, seq, &slot->count, &clean);
	if (rc) {
		close(fd);
		return rc;
	}
	slot->fd = fd;
	slot->gen = ++*rounds;
	if (recycle || cascade)
		printf("RESELECT generation=%" PRIu64 " drain=%d selected=%u clean=%u events=%u\n",
		       slot->gen, drain, slot->count, clean, notifications);
	printf("STAGED generation=%" PRIu64 " seq=%" PRIu64 " selected=%u\n",
	       slot->gen, *seq, slot->count);
	return 0;
}

static int finish(struct selection slot, uint64_t *consumed, uint64_t *reclaimed)
{
	struct up_pre_stats b;
	int rc = retire(slot.fd, &b);
	unsigned extra = 0, pageout = 0;

	if ((anonymous || aging) && !rc) {
		while (ioctl(slot.fd, aging ? UP_PRE_AGED : UP_PRE_PAGEOUT, &extra)) {
			if (errno == EINTR)
				continue;
			rc = errno;
			break;
		}
	}
	if (anonymous && aging && !rc) {
		while (ioctl(slot.fd, UP_PRE_PAGEOUT, &pageout)) {
			if (errno != EINTR) {
				rc = errno;
				break;
			}
		}
	} else if (anonymous) {
		pageout = extra;
	}
	struct up_pre_chain result = {};

	if (chain && !rc)
		while (ioctl(slot.fd, UP_PRE_CHAIN, &result)) {
			if (errno != EINTR) {
				rc = errno;
				break;
			}
		}
	int err = close(slot.fd) ? errno : 0;

	if (rc)
		return rc;
	if ((aging && b.reclaimed) || extra > b.isolated || slot.count != b.selected || b.selected != b.taken + b.queued + b.dropped ||
	    (background ? (b.taken != b.kswapd || b.direct) : (b.taken != b.direct || b.kswapd)) ||
	    b.reclaimed > b.isolated || b.isolated > b.taken)
		return EPROTO;
	if (background)
		printf("BG_ROUTE generation=%" PRIu64 " direct=%u kswapd=%u\n",
		       slot.gen, b.direct, b.kswapd);
	if (recycle && extra)
		drain = 1;
	if (anonymous)
		printf("PAGEOUT generation=%" PRIu64 " submitted=%u\n", slot.gen, pageout);
	if (aging)
		printf("DEACTIVATE generation=%" PRIu64 " aged=%u\n", slot.gen, extra);
	if (chain) {
		struct up_pre_stats *q = &result.second;

		if (result.authorized != (chain == 2 ? b.selected : (b.selected + 1) / 2) ||
		    result.authorized != result.cancelled + q->selected || q->selected > extra ||
		    q->selected != q->taken + q->queued + q->dropped || q->taken != q->direct ||
		    q->kswapd || pageout > q->isolated || q->reclaimed > q->isolated || q->isolated > q->taken)
			return EPROTO;
		printf("FOLLOW generation=%" PRIu64 " approved=%u cancelled=%u forwarded=%u "
		       "taken=%u queued=%u expired=%u isolated=%u reclaimed=%u fallback=%llu\n",
		       slot.gen, result.authorized, result.cancelled, q->selected, q->taken,
		       q->queued, q->dropped, q->isolated, q->reclaimed, q->fallback);
		*consumed += q->taken;
		*reclaimed += q->reclaimed;
	}
	/* Cascade is single-slot. Switch only after the retired ticket
	 * and both sets of counters have been validated and closed. */
	if (cascade && chain && pageout && !err) {
		drain = 1;
		aging = chain = 0;
	}
	*consumed += b.taken;
	*reclaimed += b.reclaimed;
	printf("RETIRED generation=%" PRIu64 " taken=%u isolated=%u reclaimed=%u "
	       "unused=%u expired=%u fallback=%llu\n", slot.gen, b.taken, b.isolated,
	       b.reclaimed, b.queued, b.dropped, b.fallback);
	return err ? err : (ferror(stdout) ? EIO : 0);
}

static int run(int ctl, int cg, enum up_select_policy policy, int depth)
{
	uint64_t seq = 0, rounds = 0, consumed = 0, reclaimed = 0;
	struct selection slots[2] = {};
	int n = 0, err = 0;

	while ((!stopping && !err) || n) {
		unsigned retries = 0;

		while (!stopping && !err && n < depth) {
			int rc = fill(&slots[n], ctl, cg, n ? slots[0].fd : -1,
				      policy, &seq, &rounds);

			if (!rc) {
				n++;
				continue;
			}
			if (cascade && drain && !stopping &&
			    (rc == EBUSY || rc == EAGAIN || rc == ESTALE)) {
				if (retries++ < 16) {
					busy_retries++;
					if (retries > 3)
						usleep(100);
					continue;
				}
				drain = 0;
				aging = 1;
				chain = 2;
			}
			if (recycle && drain && !n && rc == EAGAIN)
				drain = 0;
			if (n && rc == EBUSY && retries++ < 5 && !stopping) {
				busy_retries++;
				if (!recycle || retries > 3)
					usleep(recycle ? 50 : 1000);
				continue;
			}
			if (rc != EAGAIN && rc != EBUSY && rc != EINTR && rc != ESTALE &&
			    !(anonymous && rc == ENOSPC))
				err = rc;
			else if (!n && !stopping)
				usleep(100000);
			break;
		}
		if (!n)
			continue;
		if (!err && !stopping)
			err = monitor(slots[0].fd, 1400 / depth, slots[0].created, slots[0].count);
		int rc = finish(slots[0], &consumed, &reclaimed);
		if (rc)
			err = rc;
		if (--n)
			slots[0] = slots[1];
	}
	if (recycle || cascade)
		printf("WAITS retire=%u busy=%u\n", retire_waits, busy_retries);
	printf("STOP generations=%" PRIu64 " taken=%" PRIu64 " reclaimed=%" PRIu64 " error=%d\n",
	       rounds, consumed, reclaimed, err);
	return err ? err : (ferror(stdout) ? EIO : 0);
}

int main(int argc, char **argv)
{
	struct sigaction sa = { .sa_handler = stop };

	int depth = 1;

	while (argc > 5) {
		if (!background && !strcmp(argv[argc - 1], "--background"))
			background = 1;
		else if (!chain && !strcmp(argv[argc - 1], "--follow-all"))
			chain = 2;
		else if (!chain && !strcmp(argv[argc - 1], "--follow-half"))
			chain = 1;
		else if (!anonymous && !aging && !strcmp(argv[argc - 1], "--age-anon"))
			anonymous = aging = 1;
		else if (!anonymous && !aging && !strcmp(argv[argc - 1], "--age-file"))
			aging = 1;
		else if (!anonymous && !aging && !strcmp(argv[argc - 1], "--anon"))
			anonymous = 1;
		else if (depth == 1 && !strcmp(argv[argc - 1], "--prefetch"))
			depth = 2;
		else
			break;
		argc--;
	}
	cascade = argc == 5 && !strcmp(argv[4], "cascade");
	if (argc != 5 || (background && (anonymous || aging || chain || depth != 1)) ||
	    (cascade && (!anonymous || chain != 2)) || (chain && (!aging || depth != 1)) || (aging && anonymous && !chain) ||
	    strcmp(argv[1], "--cgroup") || strcmp(argv[3], "--policy") ||
	    (!cascade && strcmp(argv[4], "cold") && strcmp(argv[4], "random") &&
	     (!anonymous || aging || (strcmp(argv[4], "drain") &&
			     (depth != 2 || strcmp(argv[4], "recycle")))))) {
		fprintf(stderr, "usage: upager-policyd --cgroup PATH --policy cold|random|drain|recycle|cascade [--background] [--prefetch] [--anon|--age-anon|--age-file [--follow-half|--follow-all]]\n");
		return 2;
	}
	drain = !strcmp(argv[4], "drain");
	recycle = !strcmp(argv[4], "recycle");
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
	int err = run(ctl, cg, (recycle || !strcmp(argv[4], "cold")) ? UP_POLICY_COLD_FIRST : UP_POLICY_RANDOM,
		      depth);
	close(ctl);
	close(cg);
	if (err)
		fprintf(stderr, "upager-policyd: %s\n", strerror(err));
	return !!err;
}
