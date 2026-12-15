// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/upager_batch.h>
#include "upager_select_batch.h"

_Static_assert(sizeof(struct up_batch_offer) == 528, "offer layout");
_Static_assert(sizeof(struct up_batch_reply) == 72, "reply layout");
_Static_assert(UP_BATCH_MAX_CANDIDATES == UP_BATCH_MAX, "batch size");

static int send_reply(int fd, const struct up_batch_reply *r)
{
	ssize_t n = write(fd, r, sizeof(*r));
	return n == sizeof(*r) ? 0 : (n < 0 ? errno : EIO);
}

/* Optional ready and stop pipes are used by the guest fixture. */
int main(int argc, char **argv)
{
	if (argc != 2 && argc != 4)
		return 2;
	const char *mode = argv[1];
	int silent = !strcmp(mode, "silent"), bad = !strcmp(mode, "bad");
	int disconnect = !strcmp(mode, "disconnect");
	int duplicate = !strcmp(mode, "duplicate"), zero = !strcmp(mode, "zero");
	int random = !strcmp(mode, "random");
	int mixed = !strcmp(mode, "mix32") || !strcmp(mode, "mix96");
	unsigned quota = !strcmp(mode, "mix32") ? 32 : 96;
	int decline = !strcmp(mode, "follow-zero");
	int half = !strcmp(mode, "follow-half");
	int follow = half || decline || !strcmp(mode, "follow");
	int age_file = follow || !strcmp(mode, "age") || !strcmp(mode, "age-zero");
	int age = age_file || !strcmp(mode, "age-anon") || !strcmp(mode, "age-anon-zero");
	int file = age_file || !strcmp(mode, "file") || !strcmp(mode, "file-zero");
	zero |= !strcmp(mode, "age-anon-zero") || !strcmp(mode, "file-zero") || !strcmp(mode, "age-zero");
	int drain = !strcmp(mode, "drain") || (age && !file);
	if (!mixed && !disconnect && !silent && !bad && !duplicate && !zero && !random && !age && !file && !drain && strcmp(mode, "cold"))
		return 2;
	int fd = open("/sys/kernel/debug/upager_batch", O_RDWR | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0) {
		perror("batch endpoint");
		return 2;
	}
	if (!age && (ioctl(fd, UP_BATCH_AGE_FIRST) || ioctl(fd, UP_BATCH_INACTIVE)))
		return 2;
	if (age && ioctl(fd, follow ? UP_BATCH_AGE_FOLLOW : UP_BATCH_AGE_FIRST))
		return 2;
	struct pollfd p[] = {{fd, POLLIN, 0}, {argc == 4 ? atoi(argv[3]) : -1, POLLIN, 0}};
	if (argc == 4 && write(atoi(argv[2]), "R", 1) != 1)
		return 2;
	uint64_t requests = 0, picks = 0, rejects = 0, digest = 0;
	struct up_batch_reply previous = {0};
	unsigned last_limit = 0, repeats = 0;
	for (;;) {
		if (poll(p, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			return 3;
		}
		if (p[1].revents)
			break;
		if (p[0].revents != POLLIN)
			return 3;
		struct up_batch_offer q;
		ssize_t bytes = read(fd, &q, sizeof(q));
		if (bytes < 0 && errno == EAGAIN)
			continue;
		if (bytes != sizeof(q) || !q.count || q.count > UP_BATCH_MAX ||
		    !q.limit || q.limit > q.count)
			return 4;
		for (unsigned i = 0; i < q.count; i++)
			if ((!mixed && !!(q.flags[i] & UP_BATCH_FILE) != file) ||
			    ((q.flags[i] & UP_BATCH_ACTIVE) && !age))
				return 4;
		if (follow) {
			if (requests > 1)
				return 8;
			for (unsigned i = 0; i < q.count; i++)
				if (!!(q.flags[i] & UP_BATCH_FOLLOWED) != !!requests ||
				    !!(q.flags[i] & UP_BATCH_ACTIVE) != !requests)
					return 8;
			if (requests) {
				if (q.seq != previous.seq + 1 || q.count != picks ||
				    send_reply(fd, &previous) != ESTALE)
					return 8;
				rejects++;
				zero = decline;
				if (half)
					q.limit /= 2;
			}
		}
		requests++;
		if (disconnect) {
			if (ioctl(fd, UP_BATCH_AGE_FIRST) != -1 || errno != EBUSY)
				return 7;
			break;
		}
		if (silent) {
			p[0].fd = -1;
			continue;
		}
		struct up_batch_reply r = { .seq = q.seq };
		uint64_t masks[UP_BATCH_WORDS] = {0};
		unsigned selected = 0;
		if (mixed || drain) {
			repeats = q.limit == last_limit ? repeats + 1 : 0;
			last_limit = q.limit;
		}
		if (mixed) {
			unsigned want_file = requests == 1 ? quota : 0;
			if (want_file > q.limit)
				return 9;
			for (unsigned i = 0; i < q.count && want_file; i++) {
				if (q.flags[i] & UP_BATCH_FILE) {
					up_mask_set(masks, (uint16_t)i);
					want_file--;
					selected++;
				}
			}
			if (want_file)
				return 9;
			/* After the first submission, avoid filling a short batch
			 * with new mappings while swap I/O completes.
			 */
			unsigned cap = q.limit;
			/* A perpetually short unmapped set can monopolize the
			 * reply. Periodically add fresh anon candidates so
			 * writeback can overlap a later retry.
			 */
			int refill = repeats && !(repeats % 4);
			for (unsigned pass = 0; pass < 2; pass++) {
				if (pass && requests > 1 && !refill) {
					if (selected)
						break;
					if (requests <= 3)
						usleep(250);
					cap = 1;
				}
				for (unsigned i = 0; i < q.count && selected < cap; i++) {
					if ((q.flags[i] & UP_BATCH_FILE) ||
					    !!(q.flags[i] & UP_BATCH_UNMAPPED_SWAP) != !pass)
						continue;
					up_mask_set(masks, (uint16_t)i);
					selected++;
				}
			}
			if (!selected)
				return 9;
		}
		if (drain) {
			for (unsigned i = 0; i < q.count && selected < q.limit; i++) {
				if (q.flags[i] & UP_BATCH_UNMAPPED_SWAP) {
					up_mask_set(masks, (uint16_t)i);
					selected++;
				}
			}
		}
		/* Keep full windows productive while writeback is still in flight. */
		if (drain && ((selected < 128 && q.limit == 256) ||
		    (q.limit < 256 && repeats >= 4 && repeats % 4 == 0)))
			selected = 0;
		/* Give writes time to complete when the inactive pool is tiny. */
		if (age && !file && requests > 2 && requests <= 5 && !selected && q.count < 128)
			usleep(250);
		if (!selected && !zero && up_select_batch(q.flags, q.count, q.limit,
					    random ? UP_POLICY_RANDOM : UP_POLICY_COLD_FIRST,
					    UINT64_C(927351) + requests, masks))
			return 4;
		memcpy(r.mask, masks, sizeof(masks));
		if (bad)
			memset(r.mask, 0xff, sizeof(r.mask));
		previous = r;
		int err = send_reply(fd, &r);
		if (bad && err == EINVAL) {
			rejects++;
			p[0].fd = -1;
			continue;
		}
		if (err) {
			fprintf(stderr, "batch seq=%llu errno=%d\n", q.seq, err);
			return 5;
		}
		for (size_t i = 0; i < UP_BATCH_WORDS; i++) {
			picks += __builtin_popcountll(r.mask[i]);
			digest = (digest * UINT64_C(1099511628211)) ^ r.mask[i];
		}
		if (duplicate) {
			if (send_reply(fd, &r) != ESTALE)
				return 6;
			rejects++;
		}
	}
	printf("DAEMON mode=%s requests=%" PRIu64 " picks=%" PRIu64
	       " rejected=%" PRIu64 " mask_digest=%016" PRIx64 "\n",
	       mode, requests, picks, rejects, digest);
	return close(fd) != 0;
}
