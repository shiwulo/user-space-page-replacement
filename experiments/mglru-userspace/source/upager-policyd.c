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
#include <sys/eventfd.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "upager_select_batch.h"

/* One 8192-page mapping. Bit i marks a recently read page to skip. */
static int mapping = -1;
static unsigned char hot[1024];
static uint64_t chosen[UP_PRE_WINDOWS * 256];
static const char *live_bitmap;
static int watch_bitmap;
static int wake_fd = -1;
static uint64_t pulses, wakes;

/* The producer publishes a complete regular file by rename. Open once
 * per offer, before binding. An existing ticket keeps its own selection.
 */
static int load_bitmap(const char *path)
{
	unsigned char image[sizeof(hot)];
	struct stat st;
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	int rc = 0;

	if (fd < 0)
		return errno;
	if (fstat(fd, &st))
		rc = errno;
	else if (!S_ISREG(st.st_mode) || st.st_size != sizeof(image) ||
		 read(fd, image, sizeof(image)) != sizeof(image))
		rc = EINVAL;
	close(fd);
	if (!rc)
		memcpy(hot, image, sizeof(hot));
	return rc;
}

static int skip_hot(int fd, unsigned w, const struct up_batch_offer *q,
		    uint64_t *masks, unsigned total, unsigned *selected)
{
	for (unsigned start = 0; start < q->count && *selected < q->limit; start += 64) {
		struct up_pre_indices ids = {
			.fd = mapping, .seq = q->seq, .window = w, .start = start,
		};
		unsigned left = q->count - start;

		if (ioctl(fd, UP_PRE_INDICES, &ids))
			return errno;
		if (ids.count != (left < 64 ? left : 64))
			return EPROTO;
		for (unsigned i = 0; i < ids.count && *selected < q->limit; i++) {
			uint64_t index = ids.index[i];

			if (index >= sizeof(hot) * 8)
				return ERANGE;
			if (hot[index / 8] & (1u << (index % 8)))
				continue;
			up_mask_set(masks, start + i);
			chosen[total + (*selected)++] = index;
		}
	}
	return 0;
}

static volatile sig_atomic_t stopping;
static int anonymous, drain, recycle, aging, chain, cascade, pipeline, background;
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

static int stage(int fd, enum up_select_policy policy, uint64_t *seq, unsigned *count, unsigned *clean,
		 int active, int follow, int cache)
{
	unsigned windows = (active || background) ? UP_BG_WINDOWS : UP_PRE_WINDOWS;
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
			if (!!(q[w].flags[i] & UP_BATCH_ACTIVE) != active ||
			    (anonymous ? (q[w].flags[i] & UP_BATCH_FILE) :
			     (q[w].flags[i] & (UP_BATCH_FILE | UP_BATCH_DIRTY)) != UP_BATCH_FILE))
				return EPROTO;
		if (mapping >= 0) {
			int rc = skip_hot(fd, w, &q[w], masks, total, &selected);

			if (rc)
				return rc;
		} else if (cache) {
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
		if (follow) {
			struct up_batch_reply *second = &r[windows + w];
			unsigned ordinal = total;

			second->seq = last;
			for (unsigned i = 0; i < q[w].count; i++) {
				uint64_t bit = UINT64_C(1) << (i % 64);

				if (!(masks[i / 64] & bit))
					continue;
				if (follow == 2 || !(ordinal & 1))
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
	if (follow)
		windows *= 2;
	n = write(fd, r, windows * sizeof(*r));
	if (n < 0 || (size_t)n != windows * sizeof(*r))
		return n < 0 ? errno : EPROTO;
	if (live_bitmap) {
		printf("COLD seq=%" PRIu64 " bitmap=", last);
		for (unsigned i = 0; i < sizeof(hot); i++)
			printf("%02x", hot[i]);
		putchar('\n');
	}
	if (mapping >= 0)
		for (unsigned i = 0; i < total; i += 32) {
			printf("COLD seq=%" PRIu64 " start=%u ids=", last, i);
			for (unsigned j = i; j < total && j < i + 32; j++)
				printf("%s%" PRIu64, j == i ? "" : ",", chosen[j]);
			putchar('\n');
		}
	*seq = last;
	*count = total;
	return 0;
}

static int monitor(int fd, int interval, int64_t created, unsigned selected, int watch, const unsigned char *snapshot)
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
		if (watch_bitmap) {
			int rc = load_bitmap(live_bitmap);

			if (rc)
				return rc;
			if (memcmp(snapshot, hot, sizeof(hot)))
				break;
		}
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
			if (watch)
				pfd.events |= POLLIN;
			int rc = poll(&pfd, 1, 25);

			if (rc > 0 && watch && pfd.revents == POLLIN)
				return -EINPROGRESS;

			if (rc < 0 && errno != EINTR)
				return errno;
			if (rc > 0 && pfd.revents != POLLPRI)
				return EIO;
			if (rc > 0) {
				notifications++;
				break;
			}
		} else if (wake_fd >= 0) {
			struct pollfd pfd = { .fd = wake_fd, .events = POLLIN };
			int rc = poll(&pfd, 1, 25);

			if (rc < 0 && errno != EINTR)
				return errno;
			if (rc > 0) {
				eventfd_t n;

				if (pfd.revents != POLLIN)
					return EIO;
				if (eventfd_read(wake_fd, &n)) {
					if (errno == EINTR || errno == EAGAIN)
						continue;
					return errno;
				}
				if (!n || n > UINT64_MAX - pulses)
					return EOVERFLOW;
				pulses += n;
				wakes++;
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
	unsigned char snapshot[sizeof(hot)];
	int fd, active, follow, from_chain;
	unsigned count;
	uint64_t gen;
	int64_t created;
};

static int fill(struct selection *slot, int ctl, int cg, int parent,
		enum up_select_policy policy, uint64_t *seq, uint64_t *rounds)
{
	if (live_bitmap) {
		int rc = load_bitmap(live_bitmap);

		if (rc)
			return rc;
	}
	if (watch_bitmap)
		memcpy(slot->snapshot, hot, sizeof(hot));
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
	int next_cache = pipeline && chain && parent >= 0;
	int fd = parent < 0 ? ioctl(ctl, cmd, &cg) :
		ioctl(parent, background ? UP_PRE_BG_NEXT :
			      next_cache ? UP_PRE_CACHE_NEXT : UP_PRE_NEXT);
	int rc;

	if (fd < 0)
		return errno;
	unsigned clean = 0;
	rc = stopping ? EINTR : stage(fd, policy, seq, &slot->count, &clean,
					next_cache ? 0 : aging, next_cache ? 0 : chain,
					next_cache || drain);
	if (rc) {
		close(fd);
		return rc;
	}
	slot->fd = fd;
	slot->from_chain = next_cache;
	slot->active = next_cache ? 0 : aging;
	slot->follow = next_cache ? 0 : chain;
	slot->gen = ++*rounds;
	if (recycle || cascade)
		printf("RESELECT generation=%" PRIu64 " drain=%d selected=%u clean=%u events=%u\n",
		       slot->gen, next_cache || drain, slot->count, clean, notifications);
	printf("STAGED generation=%" PRIu64 " seq=%" PRIu64 " selected=%u\n",
	       slot->gen, *seq, slot->count);
	return 0;
}

static int finish(struct selection slot, uint64_t *consumed, uint64_t *reclaimed)
{
	struct up_pre_stats b;
	int rc = retire(slot.fd, &b);
	unsigned extra = 0, pageout = 0;

	if ((anonymous || slot.active) && !rc) {
		while (ioctl(slot.fd, slot.active ? UP_PRE_AGED : UP_PRE_PAGEOUT, &extra)) {
			if (errno == EINTR)
				continue;
			rc = errno;
			break;
		}
	}
	if (anonymous && slot.active && !rc) {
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

	if (slot.follow && !rc)
		while (ioctl(slot.fd, UP_PRE_CHAIN, &result)) {
			if (errno != EINTR) {
				rc = errno;
				break;
			}
		}
	struct up_pre_transfer transfer = {};

	if (slot.from_chain && !rc)
		while (ioctl(slot.fd, UP_PRE_TRANSFER, &transfer)) {
			if (errno != EINTR) {
				rc = errno;
				break;
			}
		}
	int err = close(slot.fd) ? errno : 0;

	if (rc)
		return rc;
	if ((slot.active && b.reclaimed) || extra > b.isolated || slot.count != b.selected || b.selected != b.taken + b.queued + b.dropped ||
	    (background ? (b.taken != b.kswapd || b.direct) : (b.taken != b.direct || b.kswapd)) ||
	    b.reclaimed > b.isolated || b.isolated > b.taken)
		return EPROTO;
	if (background)
		printf("BG_ROUTE generation=%" PRIu64 " direct=%u kswapd=%u\n",
		       slot.gen, b.direct, b.kswapd);
	if (recycle && extra)
		drain = 1;
	if (slot.from_chain)
		printf("TRANSFER generation=%" PRIu64 " queued=%u automatic=%u\n",
		       slot.gen, transfer.parent_queued, transfer.automatic);
	if (anonymous)
		printf("PAGEOUT generation=%" PRIu64 " submitted=%u\n", slot.gen, pageout);
	if (slot.active)
		printf("DEACTIVATE generation=%" PRIu64 " aged=%u\n", slot.gen, extra);
	if (slot.follow) {
		struct up_pre_stats *q = &result.second;

		if (result.authorized != (slot.follow == 2 ? b.selected : (b.selected + 1) / 2) ||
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
	if (cascade && slot.follow && pageout && !err) {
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

		while (!stopping && !err && n < (pipeline && drain ? 2 : depth)) {
			int rc = fill(&slots[n], ctl, cg, n ? slots[0].fd : -1,
				      policy, &seq, &rounds);

			if (!rc) {
				n++;
				continue;
			}
			if (cascade && drain && !n && !stopping &&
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
				if (!(recycle || pipeline) || retries > 3)
					usleep(recycle || pipeline ? 50 : 1000);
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
			err = monitor(slots[0].fd, 1400 / depth, slots[0].created, slots[0].count,
				      pipeline && chain && n == 1, slots[0].snapshot);
		/* POLLIN allows a clean standby. Keep the parent live until
		 * POLLPRI or the original administrative deadline. */
		if (err == -EINPROGRESS) {
			notifications++;
			err = EINTR;
			for (unsigned tries = 0; tries < 4 && !stopping; tries++) {
				int64_t now = now_ms();

				if (now < 0 || now - slots[0].created >= 1400) {
					err = now < 0 ? errno : EAGAIN;
					break;
				}
				err = fill(&slots[1], ctl, cg, slots[0].fd, policy, &seq, &rounds);
				if (err != EBUSY && err != EAGAIN && err != ESTALE)
					break;
				busy_retries++;
			}
			if (!err)
				n++;
			else if (err == EBUSY || err == EAGAIN || err == ESTALE || err == EINTR || err == ENOSPC)
				err = 0;
			if (!err && !stopping)
				err = monitor(slots[0].fd, 1400, slots[0].created, slots[0].count, 0, slots[0].snapshot);
		}
		int rc = finish(slots[0], &consumed, &reclaimed);
		if (rc)
			err = rc;
		if (--n)
			slots[0] = slots[1];
	}
	if (recycle || cascade)
		printf("WAITS retire=%u busy=%u\n", retire_waits, busy_retries);
	if (wake_fd >= 0)
		printf("COLD pulses=%" PRIu64 " wakes=%" PRIu64 "\n", pulses, wakes);
	printf("STOP generations=%" PRIu64 " taken=%" PRIu64 " reclaimed=%" PRIu64 " error=%d\n",
	       rounds, consumed, reclaimed, err);
	return err ? err : (ferror(stdout) ? EIO : 0);
}

int main(int argc, char **argv)
{
	struct sigaction sa = { .sa_handler = stop };

	int depth = 1;

	if (argc == 12 && !strcmp(argv[4], "skip-hot") &&
	    !strcmp(argv[7], "--watch-bitmap") && !strcmp(argv[9], "--prefetch") &&
	    !strcmp(argv[10], "--eventfd")) {
		char *end;
		long fd = strtol(argv[11], &end, 10);

		if (*end || fd <= 2 || fd > INT_MAX)
			return 2;
		int flags = fcntl(fd, F_GETFL);

		if (flags < 0 || !(flags & O_NONBLOCK) || (flags & O_ACCMODE) != O_RDWR)
			return 2;
		wake_fd = fd;
		argc -= 2;
	}
	if ((argc == 9 || (argc == 10 && !strcmp(argv[9], "--prefetch"))) &&
	    !strcmp(argv[4], "skip-hot") &&
	    !strcmp(argv[5], "--mapping") &&
	    (!strcmp(argv[7], "--bitmap") || !strcmp(argv[7], "--live-bitmap") ||
	     !strcmp(argv[7], "--watch-bitmap"))) {
		watch_bitmap = !strcmp(argv[7], "--watch-bitmap");
		if (watch_bitmap || !strcmp(argv[7], "--live-bitmap"))
			live_bitmap = argv[8];
		if (load_bitmap(argv[8]))
			return 2;
		mapping = open(argv[6], O_RDONLY | O_CLOEXEC);
		if (mapping < 0)
			return 2;
		depth = argc == 10 ? 2 : 1;
		argc = 5;
	}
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
	pipeline = argc == 5 && !strcmp(argv[4], "pipeline");
	cascade = pipeline || (argc == 5 && !strcmp(argv[4], "cascade"));
	if (argc != 5 || (background && (anonymous || aging || chain)) ||
	    (cascade && (!anonymous || chain != 2)) || (chain && (!aging || depth != 1)) || (aging && anonymous && !chain) ||
	    strcmp(argv[1], "--cgroup") || strcmp(argv[3], "--policy") ||
	    (mapping < 0 && !cascade && strcmp(argv[4], "cold") && strcmp(argv[4], "random") &&
	     (!anonymous || aging || (strcmp(argv[4], "drain") &&
			     (depth != 2 || strcmp(argv[4], "recycle")))))) {
		fprintf(stderr, "usage: upager-policyd --cgroup PATH --policy skip-hot --mapping PATH (--bitmap PATH | --live-bitmap PATH | --watch-bitmap PATH) [--prefetch [--eventfd FD (watch only)]] | cold|random|drain|recycle|cascade|pipeline [--background] [--prefetch] [--anon|--age-anon|--age-file [--follow-half|--follow-all]]\n");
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
	if (mapping >= 0)
		close(mapping);
	if (err)
		fprintf(stderr, "upager-policyd: %s\n", strerror(err));
	return !!err;
}
