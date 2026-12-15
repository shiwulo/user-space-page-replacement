// SPDX-License-Identifier: GPL-2.0
/* Single-node disposable guest. Call before daemon startup and before filling
 * the zone, after the sleeping four-class mix worker has reached baseline.
 */
#include <poll.h>

_Static_assert(_IOC_NR(UP_PRE_BIND_BG_DEEP) == 41, "deep command");
_Static_assert(sizeof(struct up_bg_deep_reply) == 17544, "deep reply size");

static int deep_masks(int ctl, int cg, unsigned long cmd, struct up_batch_reply *masks,
		      unsigned windows)
{
	struct up_batch_offer offers[UP_BG_SIX_WINDOWS];
	size_t bytes = windows * sizeof(*offers);
	int fd = ioctl(ctl, cmd, &cg);

	check(fd >= 0 && windows <= UP_BG_SIX_WINDOWS && read(fd, offers, bytes) == (ssize_t)bytes,
	      "deep offers");
	for (unsigned i = 0; i < windows; i++) {
		unsigned file = i >= windows / 4 && i < 3 * windows / 4;
		unsigned type = (file ? UP_BATCH_FILE : 0) | (i >= windows / 2 ? UP_BATCH_ACTIVE : 0);
		unsigned allowed = UP_BATCH_REFERENCED |
				   (file ? 0 : UP_BATCH_DIRTY | UP_BATCH_UNMAPPED_SWAP);

		check(offers[i].count == 512 && offers[i].limit == 448 &&
		      offers[0].seq && offers[i].seq == offers[0].seq + i, "deep shape");
		for (unsigned j = 0; j < 512; j++)
			check((offers[i].flags[j] & ~allowed) == type, "deep class flags");
		masks[i].seq = offers[i].seq;
		/* Exercise the last bit of the last word, not only the first 448. */
		for (unsigned j = 1; j < 8; j++)
			masks[i].mask[j] = UINT64_MAX;
	}
	return fd;
}

static int deep_open(int ctl, int cg, unsigned long cmd, struct up_bg_deep_reply *q)
{
	int fd;

	memset(q, 0, sizeof(*q));
	fd = deep_masks(ctl, cg, cmd, q->masks, UP_QUAD_WINDOWS);
	for (unsigned b = 1; b <= 2048; b++)
		q->age[b] = q->age_anon[b] = (b + 1) / 2;
	return fd;
}

static void deep_rejected(int fd, const void *q, size_t n,
			  int expected, const char *what)
{
	check(write(fd, q, n) == -1 && errno == expected, what);
}

static void unused_quota(int fd, unsigned capacity)
{
	struct up_tail_result a, b;
	struct up_bg_stop stop, empty = {};
	const struct up_pre_stats *stats[] = {
		&a.quad.tri.base.anon, &a.quad.tri.base.file,
		&a.quad.tri.active, &a.quad.active_anon
	};

	check(!ioctl(fd, UP_PRE_TAIL_RETIRE, &a) && !ioctl(fd, UP_PRE_TAIL_RETIRE, &b) &&
	      !memcmp(&a, &b, sizeof(a)), "repeat deep retirement");
	check(!ioctl(fd, UP_PRE_BG_STOP, &stop) && !memcmp(&stop, &empty, sizeof(stop)), "idle stop");
	check(!a.calls && !a.reserved && !a.quad.tri.base.count && !a.quad.tri.base.overflow,
	      "no deep consumption");
	for (unsigned i = 0; i < 4; i++) {
		const struct up_pre_stats *s = stats[i];

		check(s->selected == capacity && s->queued == capacity && !s->taken && !s->dropped &&
		      !s->isolated && !s->reclaimed && !s->direct && !s->kswapd && !s->fallback,
		      "deep unused class");
	}
	check(!close(fd), "deep close");
}

static void deep_guards(int ctl, int cg)
{
	struct up_bg_deep_reply q;
	struct up_tail_result result;
	struct up_bg_stop stop;
	int fd = deep_open(ctl, cg, UP_PRE_BIND_BG_DEEP, &q);
	struct pollfd ev = { .fd = fd, .events = POLLPRI };

	check(ioctl(ctl, UP_PRE_BIND_BG_DEEP, &cg) == -1 && errno == EBUSY, "duplicate bind");
	check(ioctl(fd, UP_PRE_TAIL_RETIRE, &result) == -1 && errno == EINVAL, "early retire");
	check(ioctl(fd, UP_PRE_BG_STOP, &stop) == -1 && errno == EAGAIN, "premature stop");
	check(ioctl(fd, UP_PRE_BG_NEXT) == -1 && errno == EOPNOTSUPP, "deep successor");
	check(ioctl(fd, UP_PRE_QUAD_RETIRE, &result.quad) == -1 && errno == EOPNOTSUPP,
	      "wrong deep retire");
	deep_rejected(fd, &q, sizeof(struct up_bg_wide_reply), EMSGSIZE, "wide reply");
	deep_rejected(fd, &q, sizeof(q) - 1, EMSGSIZE, "truncated reply");
	q.masks[15].seq--;
	deep_rejected(fd, &q, sizeof(q), ESTALE, "last sequence");
	q.masks[15].seq++;
	q.masks[15].mask[7] ^= 1ULL << 63;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "last window 447");
	q.masks[14].mask[0] = 1;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "447 plus 449");
	q.masks[15].mask[7] ^= 1ULL << 63;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "one extra selection");
	q.masks[14].mask[0] = 0;
	q.anon[0] = 1;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "zero index");
	q.anon[0] = 0;
	q.anon[2048] = 1793;
	q.file[2048] = 255;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "excess anon");
	q.anon[2048] = 255;
	q.file[2048] = 1793;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "excess file");
	q.anon[2048] = 1792;
	q.file[2048] = 257;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "sum too large");
	q.file[2048] = 255;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "sum too small");
	q.file[2048] = 256;
	q.age[2047] = 1023;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "odd age floor");
	q.age[2047] = 1024;
	q.age_anon[2048] = 2049;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "age anon past input");
	q.age[2048] = q.age_anon[2048] = 1792;
	q.age[2048] = 1793;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "active file capacity");
	q.age[2048] = 1792;
	q.age_anon[2048] = 1793;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "active anon capacity");
	q.age_anon[2048] = 1792;
	check(write(fd, &q, sizeof(q)) == sizeof(q), "deep last index accepted");
	check(!poll(&ev, 1, 0), "last index keeps ticket live");
	deep_rejected(fd, &q, sizeof(q), ESTALE, "second commit");
	unused_quota(fd, 1792);

	fd = deep_open(ctl, cg, UP_PRE_BIND_BG_DEEP, &q);
	ev.fd = fd;
	check(write(fd, &q, sizeof(q)) == sizeof(q) && poll(&ev, 1, 0) == 1 &&
	      ev.revents == POLLPRI, "empty deep reply releases immediately");
	unused_quota(fd, 1792);
	puts("MIX_DEEP windows=16 limit=448 budget=2048 capacity=1792 unused=7168");
}

_Static_assert(_IOC_NR(UP_PRE_BIND_BG_ALT) == 44, "alt command");
_Static_assert(sizeof(struct up_bg_alt_reply) == 21648, "alt reply size");

static void alt_guards(int ctl, int cg)
{
	struct up_bg_alt_reply alt = {};
	struct up_bg_deep_reply *q = &alt.primary;
	int fd = deep_open(ctl, cg, UP_PRE_BIND_BG_ALT, q);
	struct pollfd ev = { .fd = fd, .events = POLLPRI };
	struct up_bg_stop stop;

	check(ioctl(fd, UP_PRE_BG_STOP, &stop) == -1 && errno == EAGAIN, "early alt stop");
	check(ioctl(ctl, UP_PRE_BIND_BG_DEEP, &cg) == -1 && errno == EBUSY, "alt excludes deep");
	alt.reserved[2] = 1;
	q->masks[15].seq--;
	deep_rejected(fd, &alt, sizeof(*q), EMSGSIZE, "alt requires full table");
	deep_rejected(fd, &alt, sizeof(alt) - 1, EMSGSIZE, "truncated alt");
	deep_rejected(fd, &alt, sizeof(alt), ESTALE, "stale before reserved");
	q->masks[15].seq++;
	deep_rejected(fd, &alt, sizeof(alt), EINVAL, "alt reserved");
	alt.reserved[2] = 0;
	alt.alt_file[0] = 1;
	deep_rejected(fd, &alt, sizeof(alt), EINVAL, "alt zero index");
	alt.alt_file[0] = 0;
	alt.alt_file[1025] = 1;
	deep_rejected(fd, &alt, sizeof(alt), EINVAL, "alt without primary");
	alt.alt_file[1025] = 0;
	q->anon[2048] = 1472;
	q->file[2048] = 576;
	alt.alt_file[2048] = 576;
	deep_rejected(fd, &alt, sizeof(alt), EINVAL, "alt equal to primary");
	alt.alt_file[2048] = 577;
	deep_rejected(fd, &alt, sizeof(alt), EINVAL, "alt exceeds primary");
	alt.alt_file[2048] = UINT16_MAX;
	deep_rejected(fd, &alt, sizeof(alt), EINVAL, "alt larger than budget");
	alt.alt_file[2048] = 255;
	deep_rejected(fd, &alt, sizeof(alt), EINVAL, "alt needs 1793 anon");
	alt.alt_file[2048] = 256;
	q->anon[2048]--;
	deep_rejected(fd, &alt, sizeof(alt), EINVAL, "valid alt cannot fix primary sum");
	q->anon[2048]++;
	q->age_anon[2048] = 1793;
	deep_rejected(fd, &alt, sizeof(alt), EINVAL, "alt still checks active capacity");
	q->age_anon[2048] = 1024;
	check(write(fd, &alt, sizeof(alt)) == sizeof(alt) && !poll(&ev, 1, 0),
	      "alt 1792 anon accepted");
	deep_rejected(fd, &alt, sizeof(alt), ESTALE, "second alt commit");
	unused_quota(fd, 1792);

	fd = deep_open(ctl, cg, UP_PRE_BIND_BG_DEEP, q);
	deep_rejected(fd, &alt, sizeof(alt), EMSGSIZE, "deep excludes alt extension");
	check(!close(fd), "close uncommitted deep");
	memset(&alt, 0, sizeof(alt));
	fd = deep_open(ctl, cg, UP_PRE_BIND_BG_ALT, q);
	q->anon[2048] = 1792;
	q->file[2048] = 256;
	check(write(fd, &alt, sizeof(alt)) == sizeof(alt), "all alternatives disabled");
	unused_quota(fd, 1792);
	puts("MIX_ALT windows=16 limit=448 budget=2048 capacity=1792 alt_file=256");
}

static void trim_guards(int ctl, int cg)
{
	struct up_bg_compact_reply q = {};
	struct up_batch_offer offers[UP_COMPACT_WINDOWS];
	struct up_bg_stop stop;
	int fd = ioctl(ctl, UP_PRE_BIND_BG_TRIM, &cg);

	check(fd >= 0 && read(fd, offers, sizeof(offers)) == sizeof(offers), "trim offers");
	for (unsigned i = 0; i < UP_COMPACT_WINDOWS; i++) {
		check(offers[i].count == 512 && offers[i].limit == 384 &&
		      offers[i].seq == offers[0].seq + i, "trim shape");
		q.masks[i].seq = offers[i].seq;
		for (unsigned j = 2; j < 8; j++)
			q.masks[i].mask[j] = UINT64_MAX;
	}
	for (unsigned b = 1; b <= 512; b++) {
		q.file[b] = b;
		q.age[b] = q.age_anon[b] = (b + 1) / 2;
	}
	deep_rejected(fd, &q, sizeof(q) - 1, EMSGSIZE, "short trim");
	q.anon[512] = 1;
	q.file[512] = 511;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "trim mixed last row");
	q.anon[512] = 0;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "trim partial last row");
	q.file[512] = 512;
	check(write(fd, &q, sizeof(q)) == sizeof(q), "trim full table");
	check(ioctl(fd, UP_PRE_BG_STOP, &stop) == -1 && errno == EAGAIN, "live trim");
	deep_rejected(fd, &q, sizeof(q), ESTALE, "second trim commit");
	unused_quota(fd, 768);
	puts("MIX_TRIM mixed=0 partial=0 repeat=0 budget=512");
}

_Static_assert(sizeof(struct up_bg_file_reply) == 4464, "file reply size");
_Static_assert(_IOC_NR(UP_PRE_BIND_BG_FILE) == 47, "file command");

static void file_guards(int ctl, int cg)
{
	struct up_bg_file_reply q = {};
	struct up_batch_offer offers[UP_FILE_WINDOWS];
	struct up_tail_result a, b;
	struct up_bg_stop stop, empty = {};
	struct up_pre_stats zero = {}, file = { .selected = 2240, .queued = 2240 };
	int fd = ioctl(ctl, UP_PRE_BIND_BG_FILE, &cg);

	check(fd >= 0 && read(fd, offers, sizeof(offers)) == sizeof(offers), "file offers");
	check(ioctl(ctl, UP_PRE_BIND_BG_TRIM, &cg) == -1 && errno == EBUSY, "file excludes trim");
	for (unsigned i = 0; i < UP_FILE_WINDOWS; i++) {
		check(offers[i].count == 512 && offers[i].limit == 448 &&
		      offers[0].seq && offers[i].seq == offers[0].seq + i, "file shape");
		for (unsigned j = 0; j < 512; j++)
			check((offers[i].flags[j] & ~UP_BATCH_REFERENCED) == UP_BATCH_FILE,
			      "inactive file only");
		q.masks[i].seq = offers[i].seq;
		for (unsigned j = 1; j < 8; j++)
			q.masks[i].mask[j] = UINT64_MAX;
	}
	deep_rejected(fd, &q, sizeof(q) - 1, EMSGSIZE, "short file table");
	q.reserved[2] = 1;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "file padding");
	q.reserved[2] = 0;
	q.masks[4].seq--;
	deep_rejected(fd, &q, sizeof(q), ESTALE, "file sequence");
	q.masks[4].seq++;
	q.file[2048] = 2047;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "short file budget");
	q.file[2048] = 2049;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "excess file budget");
	q.file[2048] = 2048;
	q.masks[4].mask[7]--;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "short final file mask");
	q.masks[4].mask[7]++;
	check(write(fd, &q, sizeof(q)) == sizeof(q), "file commit");
	deep_rejected(fd, &q, sizeof(q), ESTALE, "duplicate file commit");
	check(ioctl(fd, UP_PRE_BG_STOP, &stop) == -1 && errno == EAGAIN, "live file");
	check(!ioctl(fd, UP_PRE_TAIL_RETIRE, &a) && !ioctl(fd, UP_PRE_TAIL_RETIRE, &b) &&
	      !memcmp(&a, &b, sizeof(a)) && !ioctl(fd, UP_PRE_BG_STOP, &stop) &&
	      !memcmp(&stop, &empty, sizeof(stop)), "idle file retirement");
	check(!a.calls && !a.quad.tri.base.count && !a.quad.tri.base.overflow &&
	      !memcmp(&a.quad.tri.base.file, &file, sizeof(file)) &&
	      !memcmp(&a.quad.tri.base.anon, &zero, sizeof(zero)) &&
	      !memcmp(&a.quad.tri.active, &zero, sizeof(zero)) &&
	      !memcmp(&a.quad.active_anon, &zero, sizeof(zero)), "only file queue");
	check(!close(fd), "file close");
	puts("MIX_FILE_ONLY windows=5 limit=448 capacity=2240 budget=2048");
}

_Static_assert(sizeof(struct up_bg_span_reply) == 4536, "span layout");
_Static_assert(_IOC_NR(UP_PRE_BIND_BG_SPAN) == 48, "span command");

static void span_guards(int ctl, int cg, unsigned expected, int disk)
{
	struct up_batch_offer offers[UP_SPAN_WINDOWS];
	struct up_bg_span_reply q = {};
	struct up_tail_result a, b;
	struct up_bg_stop stop, empty = {};
	struct up_pre_stats zero = {}, file = { .selected = 1, .queued = 1 };
	int fd = ioctl(ctl, UP_PRE_BIND_BG_SPAN, &cg);

	check(fd >= 0 && read(fd, offers, sizeof(offers)) == sizeof(offers), "span offers");
	check(expected > 2560 && expected < 3072, "short span fixture");
	for (unsigned i = 0; i < UP_SPAN_WINDOWS; i++) {
		unsigned n = i == 5 ? expected - 2560 : 512;

		check(offers[i].count == n && offers[i].limit == n &&
		      offers[0].seq && offers[i].seq == offers[0].seq + i, "span shape");
		q.masks[i].seq = offers[i].seq;
	}
	unsigned n = offers[5].count;
	uint64_t last = UINT64_C(1) << ((n - 1) % 64);

	struct up_pre_indices ix = { .fd = disk, .window = 5, .seq = offers[5].seq, .start = n };

	if (disk >= 0) {
		int other = open("/bin/busybox", O_RDONLY | O_CLOEXEC);
		check(other >= 0, "alternate mapping");
		check(ioctl(fd, UP_PRE_INDICES, &ix) == -1 && errno == EINVAL, "past index");
		ix.start--;
		ix.seq--;
		check(ioctl(fd, UP_PRE_INDICES, &ix) == -1 && errno == ESTALE, "wrong sequence");
		ix.seq++;
		ix.fd = UINT32_MAX;
		check(ioctl(fd, UP_PRE_INDICES, &ix) == -1 && errno == EBADF, "bad mapping fd");
		ix.fd = other;
		check(ioctl(fd, UP_PRE_INDICES, &ix) == -1 && errno == EXDEV, "unrelated mapping");
		check(!close(other), "close other");
		ix.fd = disk;
		check(!ioctl(fd, UP_PRE_INDICES, &ix) && ix.count == 1 && ix.index[0] < PAGES,
		      "last mapping index");
		for (unsigned i = 1; i < 64; i++)
			check(!ix.index[i], "index padding");
	}
	q.file[1] = 1;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "empty span");
	q.masks[5].mask[n / 64] = UINT64_C(1) << (n % 64);
	deep_rejected(fd, &q, sizeof(q), EINVAL, "past span");
	q.masks[5].mask[n / 64] = 0;
	q.masks[5].mask[(n - 1) / 64] = last;
	q.reserved[2] = 1;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "span padding");
	q.reserved[2] = 0;
	q.file[2048] = 2047;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "span sum");
	q.file[2048] = 0;
	check(write(fd, &q, sizeof(q)) == sizeof(q), "last available bit");
	if (disk >= 0) {
		check(ioctl(fd, UP_PRE_INDICES, &ix) == -1 && errno == ESTALE, "committed index");
		puts("MIX_INDEX last=1 bad_fd=1 wrong_mapping=1 stale=2 past=1");
	}
	deep_rejected(fd, &q, sizeof(q), ESTALE, "repeat span");
	check(!ioctl(fd, UP_PRE_TAIL_RETIRE, &a) && !ioctl(fd, UP_PRE_TAIL_RETIRE, &b) &&
	      !memcmp(&a, &b, sizeof(a)) && !ioctl(fd, UP_PRE_BG_STOP, &stop) &&
	      !memcmp(&stop, &empty, sizeof(stop)), "retire short span");
	check(!a.calls && !a.quad.tri.base.count && !a.quad.tri.base.overflow &&
	      !memcmp(&a.quad.tri.base.file, &file, sizeof(file)) &&
	      !memcmp(&a.quad.tri.base.anon, &zero, sizeof(zero)) &&
	      !memcmp(&a.quad.tri.active, &zero, sizeof(zero)) &&
	      !memcmp(&a.quad.active_anon, &zero, sizeof(zero)), "one file reference");
	check(!close(fd), "span close");
	printf("MIX_SPAN final=%u index=%u queued=1\n", n, n-1);
}

_Static_assert(_IOC_NR(UP_PRE_BIND_BG_PAIR) == 49, "pair command");

static void pair_guards(int ctl, int cg, unsigned expected)
{
	struct up_batch_offer offers[UP_PAIR_WINDOWS];
	struct up_bg_pair_reply q = {};
	struct up_tail_result a, b;
	struct up_bg_stop stop, empty = {};
	struct up_pre_stats anon = { .selected = 2, .queued = 2 };
	struct up_pre_stats file = { .selected = 1, .queued = 1 };
	int fd = ioctl(ctl, UP_PRE_BIND_BG_PAIR, &cg);

	check(fd >= 0 && read(fd, offers, sizeof(offers)) == sizeof(offers), "paired offers");
	check(expected > 2560 && expected < 3072, "paired short window");
	for (unsigned i = 0; i < UP_PAIR_WINDOWS; i++) {
		unsigned n = i + 1 == UP_PAIR_WINDOWS ? expected - 2560 : 512;

		check(offers[i].count == n && offers[i].limit == n &&
		      offers[0].seq && offers[i].seq == offers[0].seq + i, "paired shape");
		for (unsigned j = 0; j < n; j++)
			check(!!(offers[i].flags[j] & UP_BATCH_FILE) == (i >= UP_PAIR_ANON_WINDOWS)
			      && !(offers[i].flags[j] & UP_BATCH_ACTIVE), "paired classes");
		q.masks[i].seq = offers[i].seq;
	}
	unsigned n = expected - 2560;
	struct up_batch_reply *last = &q.masks[UP_PAIR_WINDOWS - 1];

	q.anon[2048] = q.file[2048] = 2048;
	q.masks[4].mask[7] = 3;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "missing file");
	last->mask[n / 64] = UINT64_C(1) << (n % 64);
	deep_rejected(fd, &q, sizeof(q), EINVAL, "past paired file");
	last->mask[n / 64] = 0;
	last->mask[(n-1) / 64] = UINT64_C(1) << ((n-1) % 64);
	q.masks[4].mask[7] = 0;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "missing anon");
	q.masks[4].mask[7] = 3;
	q.anon[2048]--;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "partial anon");
	q.anon[2048]++;
	q.file[0] = 1;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "zero file budget");
	q.file[0] = 0;
	q.reserved[1] = 1;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "paired padding");
	q.reserved[1] = 0;
	check(write(fd, &q, sizeof(q)) == sizeof(q), "paired commit");
	deep_rejected(fd, &q, sizeof(q), ESTALE, "paired repeat");
	check(!ioctl(fd, UP_PRE_TAIL_RETIRE, &a) && !ioctl(fd, UP_PRE_TAIL_RETIRE, &b) &&
	      !memcmp(&a, &b, sizeof(a)) && !ioctl(fd, UP_PRE_BG_STOP, &stop) &&
	      !memcmp(&stop, &empty, sizeof(stop)), "paired retire");
	check(!a.calls && !a.quad.tri.base.count && !a.quad.tri.base.overflow &&
	      !memcmp(&a.quad.tri.base.file, &file, sizeof(file)) &&
	      !memcmp(&a.quad.tri.base.anon, &anon, sizeof(anon)), "paired counts");
	check(!close(fd), "paired close");
	printf("MIX_PAIR final=%u rejected=7 anon=2 file=1\n", n);
}

static void reuse_guards(int ctl, int cg)
{
	struct up_batch_offer offers[UP_LONG_WINDOWS];
	struct up_bg_reuse_reply q = {};
	struct up_bg_log_result result;
	struct up_reuse_info info, empty = {};
	int fd = ioctl(ctl, UP_PRE_BIND_BG_REUSE, &cg);

	check(fd >= 0 && read(fd, offers, sizeof(offers)) == sizeof(offers), "reuse offers");
	for (unsigned i = 0; i < UP_LONG_WINDOWS; i++) {
		q.base.masks[i].seq = offers[i].seq;
		if (i < UP_LONG_ANON_WINDOWS)
			memset(q.base.masks[i].mask, 0xff, sizeof(q.base.masks[i].mask));
	}
	q.base.masks[UP_LONG_ANON_WINDOWS].mask[0] = 1;
	q.base.anon[2048] = q.base.file[2048] = 2048;
	for (unsigned i = 0; i < 4; i++)
		for (unsigned j = 0; j < UP_BATCH_WORDS; j++)
			q.allow[i][j] = UINT64_C(0xaaaaaaaaaaaaaaaa);
	deep_rejected(fd, &q, sizeof(q.base), EMSGSIZE, "short reuse reply");
	q.allow[6][7] = 1;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "1025 reuse slots");
	q.allow[6][7] = 0;
	q.base.masks[0].mask[0] &= ~UINT64_C(2);
	deep_rejected(fd, &q, sizeof(q), EINVAL, "unselected reuse slot");
	q.base.masks[0].mask[0] |= 2;
	check(write(fd, &q, sizeof(q)) == sizeof(q), "1024 alternating slots");
	check(ioctl(fd, UP_PRE_REUSE_INFO, &info) == -1 && errno == EAGAIN, "early reuse");
	deep_rejected(fd, &q, sizeof(q), ESTALE, "reuse repeat");
	check(!ioctl(fd, UP_PRE_LOG_RETIRE, &result) && !result.base.quad.tri.base.count &&
	      result.base.quad.tri.base.anon.queued == 3584 &&
	      result.base.quad.tri.base.file.queued == 1 &&
	      !ioctl(fd, UP_PRE_REUSE_INFO, &info) && !memcmp(&info, &empty, sizeof(info)),
	      "unused reuse ticket");
	check(!close(fd), "reuse close");
	puts("MIX_REUSE rejected=5 alternating=1024 saved=0");
}

static void order_guards(int ctl, int cg, int mapped)
{
	struct up_batch_offer offers[UP_LONG_WINDOWS];
	struct up_bg_order_reply q = {};
	struct up_bg_log_result result;
	struct up_reuse_info info, empty = {};
	int fd = ioctl(ctl, mapped ? UP_PRE_BIND_BG_MAP : UP_PRE_BIND_BG_ORDER, &cg);

	check(fd >= 0 && read(fd, offers, sizeof(offers)) == sizeof(offers), "order offers");
	struct up_pre_indices ix = { .fd = -1, .window = UP_LONG_ANON_WINDOWS - 1,
				     .seq = offers[UP_LONG_ANON_WINDOWS - 1].seq };

	check(ioctl(fd, UP_PRE_INDICES, &ix) == -1 && errno == EOPNOTSUPP, "anonymous index");
	ix.window++;
	ix.seq++;
	check(ioctl(fd, UP_PRE_INDICES, &ix) == -1 && errno == EBADF, "first file index");
	for (unsigned i = 0; i < UP_LONG_WINDOWS; i++) {
		struct up_batch_reply *m = &q.base.base.masks[i];

		m->seq = offers[i].seq;
		if (i < UP_LONG_ANON_WINDOWS)
			memset(m->mask, 0xff, sizeof(m->mask));
	}
	q.base.base.masks[UP_LONG_ANON_WINDOWS].mask[0] = 1;
	q.base.base.anon[2048] = q.base.base.file[2048] = 2048;
	for (unsigned i = 0; i < UP_ORDER_SLOTS; i++)
		q.order[i] = UP_ORDER_SLOTS - 1 - i;
	if (mapped) {
		struct up_bg_map_reply m = { .base = q };
		struct up_retry_pairs pairs, zero = {};

		deep_rejected(fd, &q, sizeof(q), EMSGSIZE, "missing map");
		for (unsigned i = 0; i < 512; i++)
			m.partner[i] = 1023 - i;
		m.partner[0] = 511;
		deep_rejected(fd, &m, sizeof(m), EINVAL, "front half");
		m.partner[0] = 1024;
		deep_rejected(fd, &m, sizeof(m), EINVAL, "past rear");
		m.partner[0] = 512;
		deep_rejected(fd, &m, sizeof(m), EINVAL, "duplicate partner");
		m.partner[0] = 1023;
		check(write(fd, &m, sizeof(m)) == sizeof(m), "mirror commit");
		deep_rejected(fd, &m, sizeof(m), ESTALE, "mirror repeat");
		check(!ioctl(fd, UP_PRE_LOG_RETIRE, &result) && !result.base.quad.tri.base.count &&
		      !ioctl(fd, UP_PRE_RETRY_PAIRS, &pairs) && !memcmp(&pairs, &zero, sizeof(zero)),
		      "idle mirror");
		check(!close(fd), "mirror close");
		puts("MIX_MAP rejected=5 mirror=512");
		return;
	}
	deep_rejected(fd, &q, sizeof(q.base), EMSGSIZE, "missing order");
	q.order[0] = UP_ORDER_SLOTS;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "ordinal past end");
	q.order[0] = 0;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "duplicate across windows");
	q.order[0] = UP_ORDER_SLOTS - 1;
	q.order[511] = q.order[512];
	deep_rejected(fd, &q, sizeof(q), EINVAL, "window boundary duplicate");
	q.order[511] = UP_ORDER_SLOTS - 512;
	check(write(fd, &q, sizeof(q)) == sizeof(q), "reverse commit");
	deep_rejected(fd, &q, sizeof(q), ESTALE, "reverse repeat");
	check(!ioctl(fd, UP_PRE_LOG_RETIRE, &result) && !result.base.quad.tri.base.count &&
	      result.base.quad.tri.base.anon.queued == UP_ORDER_SLOTS &&
	      result.base.quad.tri.base.file.queued == 1 &&
	      !ioctl(fd, UP_PRE_REUSE_INFO, &info) && !memcmp(&info, &empty, sizeof(info)),
	      "unused reversed ticket");
	check(!close(fd), "reverse close");
	puts("MIX_ORDER rejected=5 reverse=3584");
}

_Static_assert(_IOC_NR(UP_PRE_BIND_BG_SIX) == 104, "six command");
_Static_assert(sizeof(struct up_bg_six_reply) == 22224, "six reply size");

static void six_guards(int ctl, int cg)
{
	struct up_bg_six_reply q = {};
	int fd = deep_masks(ctl, cg, UP_PRE_BIND_BG_SIX, q.masks, UP_BG_SIX_WINDOWS);

	for (unsigned b = 1; b <= 2048; b++)
		q.age[b] = q.age_anon[b] = (b + 1) / 2;
	q.anon[2048] = 1792;
	q.file[2048] = 256;
	q.alt_file[2048] = 255;
	deep_rejected(fd, &q, sizeof(struct up_bg_alt_reply), EMSGSIZE, "six rejects alt length");
	q.masks[23].seq--;
	deep_rejected(fd, &q, sizeof(q), ESTALE, "six stale last offer");
	q.masks[23].seq++;
	q.masks[23].mask[7]--;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "six short last class");
	q.masks[23].mask[7]++;
	q.reserved[2] = 1;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "six reserved");
	q.reserved[2] = 0;
	q.alt_file[2048] = 256;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "six identical alternate");
	q.alt_file[2048] = 255;
	check(write(fd, &q, sizeof(q)) == sizeof(q), "six permits 1793 anon");
	deep_rejected(fd, &q, sizeof(q), ESTALE, "six double commit");
	unused_quota(fd, 2688);
	fd = deep_masks(ctl, cg, UP_PRE_BIND_BG_ALT, q.masks, UP_QUAD_WINDOWS);
	deep_rejected(fd, &q, sizeof(q), EMSGSIZE, "alt rejects six length");
	check(!close(fd), "close alt after six");
	puts("MIX_SIX windows=24 limit=448 capacity=2688 rejects=7");
}

_Static_assert(sizeof(struct up_bg_follow_reply) == 22568, "follow reply size");
_Static_assert(sizeof(struct up_follow_info) == 360, "follow result size");

static void follow_guards(int ctl, int cg)
{
	struct up_bg_follow_reply q = {};
	struct up_follow_info info, zero = {};
	struct up_tail_result result;
	struct pollfd ev = { .events = POLLPRI };
	int fd = deep_masks(ctl, cg, UP_PRE_BIND_BG_SIX, q.base.masks, UP_BG_SIX_WINDOWS);

	deep_rejected(fd, &q, sizeof(q), EMSGSIZE, "six rejects follow extension");
	check(ioctl(fd, UP_PRE_FOLLOW_INFO, &info) == -1 && errno == EOPNOTSUPP, "no follow info on six");
	check(!close(fd), "close six");
	fd = deep_masks(ctl, cg, UP_PRE_BIND_BG_FOLLOW, q.base.masks, UP_BG_SIX_WINDOWS);
	for (unsigned b = 1; b <= 2048; b++)
		q.base.age[b] = q.base.age_anon[b] = (b + 1) / 2;
	q.base.anon[2048] = q.base.file[2048] = 1024;
	memset(q.allow, 0xff, sizeof(q.allow));
	deep_rejected(fd, &q, sizeof(q.base), EMSGSIZE, "follow requires permission bitmap");
	q.base.reserved[2] = 1;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "follow checks base");
	q.base.reserved[2] = 0;
	q.reserved = 1;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "follow reserved");
	q.reserved = 0;
	q.node_pages = 33;
	deep_rejected(fd, &q, sizeof(q), EINVAL, "follow excessive node age");
	q.node_pages = 32;
	check(write(fd, &q, sizeof(q)) == sizeof(q), "commit follow");
	check(ioctl(fd, UP_PRE_FOLLOW_INFO, &info) == -1 && errno == EAGAIN, "no early follow info");
	ev.fd = fd;
	check(poll(&ev, 1, 4000) == 1 && (ev.revents & POLLPRI), "idle follow expiry");
	check(!ioctl(fd, UP_PRE_TAIL_RETIRE, &result), "expired follow retirement");
	const struct up_pre_stats *stats[] = {
		&result.quad.tri.base.anon, &result.quad.tri.base.file,
		&result.quad.tri.active, &result.quad.active_anon
	};

	for (unsigned i = 0; i < 4; i++)
		check(stats[i]->selected == 2688 && stats[i]->dropped == 2688 &&
		      !stats[i]->taken && !stats[i]->queued, "expired follow balance");
	check(!ioctl(fd, UP_PRE_FOLLOW_INFO, &info) && !memcmp(&info, &zero, sizeof(info)), "idle follow saved");
	check(!close(fd), "close expired follow");
	puts("MIX_FOLLOW capacity=2688 saved=0 expired=10752 rejects=7");
}

_Static_assert(_IOC_NR(UP_PRE_BIND_BG_FLEX) == 107, "flex command");
_Static_assert(_IOC_NR(UP_PRE_BIND_BG_VOLUME) == 108, "volume command");
_Static_assert(sizeof(struct up_bg_flex_reply) == 23768, "flex reply size");

static int flex_open(int ctl, int cg, unsigned long cmd, struct up_bg_flex_reply *q)
{
	struct up_batch_offer offers[UP_FLEX_WINDOWS];
	int fd = ioctl(ctl, cmd, &cg);

	check(fd >= 0 && read(fd, offers, sizeof(offers)) == sizeof(offers), "flex offers");
	/* The baseline has 3072 inactive pages of each type. Only inactive
	 * anon has room for more than six windows. Its unused tail still
	 * participates in the sequence check.
	 */
	for (unsigned i = 0; i < UP_FLEX_WINDOWS; i++) {
		unsigned file = i >= 12 && i < 24;
		unsigned type = (file ? UP_BATCH_FILE : 0) | (i >= 18 ? UP_BATCH_ACTIVE : 0);
		unsigned allowed = UP_BATCH_REFERENCED |
				   (file ? 0 : UP_BATCH_DIRTY | UP_BATCH_UNMAPPED_SWAP);
		unsigned count = i >= COLD / UP_BATCH_MAX && i < UP_FLEX_ANON_WINDOWS ? 0 : UP_BATCH_MAX;
		unsigned limit = i >= 18 && i < 24 ? 448 : count;

		check(offers[0].seq && offers[i].seq == offers[0].seq + i &&
		      offers[i].count == count && offers[i].limit == limit, "flex layout");
		for (unsigned j = 0; j < count; j++)
			check((offers[i].flags[j] & ~allowed) == type, "flex class flags");
		q->masks[i].seq = offers[i].seq;
	}
	return fd;
}

static void flex_retire(int fd)
{
	struct up_tail_result a, b;
	struct up_follow_info info, zero = {};
	const struct up_pre_stats *stats[] = {
		&a.quad.tri.base.anon, &a.quad.tri.base.file,
		&a.quad.tri.active, &a.quad.active_anon
	};
	const unsigned selected[] = {2, 1, 3, 4};

	check(ioctl(fd, UP_PRE_FOLLOW_INFO, &info) == -1 && errno == EAGAIN, "early flex info");
	check(!ioctl(fd, UP_PRE_TAIL_RETIRE, &a) && !ioctl(fd, UP_PRE_TAIL_RETIRE, &b) &&
	      !memcmp(&a, &b, sizeof(a)) && !a.calls && !a.reserved &&
	      !a.quad.tri.base.count && !a.quad.tri.base.overflow, "idle flex retirement");
	for (unsigned i = 0; i < 4; i++) {
		struct up_pre_stats want = { .selected = selected[i], .queued = selected[i] };

		check(!memcmp(stats[i], &want, sizeof(want)), "flex class balance");
	}
	check(!ioctl(fd, UP_PRE_FOLLOW_INFO, &info) && !memcmp(&info, &zero, sizeof(info)),
	      "idle flex saved");
	check(!close(fd), "close flex");
}

static void volume_rows(struct up_bg_flex_reply *q, int full)
{
	for (unsigned b = 1; b <= 2048; b++) {
		unsigned n = full ? b : (b + 1) / 2;

		q->anon[b] = (n + 1) / 2;
		q->file[b] = n / 2;
	}
}

static void flex_guards(int ctl, int cg, int volume)
{
	struct up_bg_flex_reply q = {}, bad;
	const unsigned slot[] = {0, 12, 18, 29};
	unsigned long cmd = volume ? UP_PRE_BIND_BG_VOLUME : UP_PRE_BIND_BG_FLEX;
	int fd = flex_open(ctl, cg, cmd, &q);

	for (unsigned b = 1; b <= 2048; b++)
		q.age[b] = q.age_anon[b] = (b + 1) / 2;
	if (volume)
		volume_rows(&q, 0);
	else
		q.anon[2] = q.file[2] = 1;
	q.node_pages = 32;
	q.masks[0].mask[0] = 3;
	q.first[0][0] = 2;
	q.masks[12].mask[0] = 1;
	q.masks[18].mask[0] = 0x92;
	q.allow[0] = 5; /* Compacted AF positions 0 and 2, raw slots 1 and 7. */
	q.masks[29].mask[0] = 15;

	deep_rejected(fd, &q, sizeof(q) - 1, EMSGSIZE, "flex truncated reply");
	bad = q;
	bad.masks[29].seq--;
	deep_rejected(fd, &bad, sizeof(bad), ESTALE, "flex stale last sequence");
	bad = q;
	bad.masks[11].mask[0] = 1;
	deep_rejected(fd, &bad, sizeof(bad), EINVAL, "flex empty window");
	bad = q;
	for (unsigned i = 0; i < 7; i++)
		bad.masks[18].mask[i] = UINT64_MAX;
	bad.masks[18].mask[7] = 1;
	deep_rejected(fd, &bad, sizeof(bad), EINVAL, "flex 449 active file");
	bad = q;
	bad.anon[2] = 2;
	bad.file[2] = 1;
	deep_rejected(fd, &bad, sizeof(bad), EINVAL, "flex invalid budget");
	if (volume) {
		bad = q;
		bad.file[0] = 1;
		deep_rejected(fd, &bad, sizeof(bad), EINVAL, "volume nonempty zero budget");
		bad = q;
		bad.anon[1] = 0;
		deep_rejected(fd, &bad, sizeof(bad), EINVAL, "volume missing first row");
		bad = q;
		bad.anon[2048] = bad.file[2048] = 0;
		deep_rejected(fd, &bad, sizeof(bad), EINVAL, "volume missing last row");
		for (unsigned b = 2047; b <= 2048; b++) {
			bad = q;
			bad.file[b]--;
			deep_rejected(fd, &bad, sizeof(bad), EINVAL, "volume below rounded half");
		}
	}
	bad = q;
	bad.reserved[2] = 1;
	deep_rejected(fd, &bad, sizeof(bad), EINVAL, "flex reserved");
	bad = q;
	bad.alt_file[2] = 1;
	deep_rejected(fd, &bad, sizeof(bad), EINVAL, "flex alternate");
	bad = q;
	bad.reserved_node = 1;
	deep_rejected(fd, &bad, sizeof(bad), EINVAL, "flex reserved node");
	bad = q;
	bad.node_pages++;
	deep_rejected(fd, &bad, sizeof(bad), EINVAL, "flex excessive node age");
	for (unsigned i = 0; i < 4; i++) {
		bad = q;
		bad.masks[slot[i]].mask[0] = 0;
		if (i == 0)
			bad.first[0][0] = 0;
		if (i == 2)
			bad.allow[0] = 0;
		deep_rejected(fd, &bad, sizeof(bad), EINVAL, "flex missing class");
	}
	bad = q;
	bad.first[0][0] |= 4;
	deep_rejected(fd, &bad, sizeof(bad), EINVAL, "flex priority outside selection");
	bad = q;
	bad.allow[0] |= 8;
	deep_rejected(fd, &bad, sizeof(bad), EINVAL, "flex padded follow permission");
	check(write(fd, &q, sizeof(q)) == sizeof(q), "commit flex");
	deep_rejected(fd, &q, sizeof(q), ESTALE, "flex double commit");
	flex_retire(fd);

	if (volume) {
		/* Rebind the same half table with fresh sequence numbers.
		 * The old FLEX contract still requires full nonempty rows.
		 */
		bad = q;
		fd = flex_open(ctl, cg, UP_PRE_BIND_BG_FLEX, &bad);
		deep_rejected(fd, &bad, sizeof(bad), EINVAL, "legacy flex rejects half");
		check(!close(fd), "close legacy flex");
	}
	bad = q;
	fd = flex_open(ctl, cg, cmd, &q);
	check(q.masks[0].seq > bad.masks[29].seq, "fresh flex sequences");
	deep_rejected(fd, &bad, sizeof(bad), ESTALE, "flex old binding");
	if (volume)
		volume_rows(&q, 1);
	check(write(fd, &q, sizeof(q)) == sizeof(q), "recommit flex");
	flex_retire(fd);
	if (volume)
		puts("MIX_VOLUME windows=30 empty=6 selected=2,1,3,4 rejects=23 half=1 full=1 rebind=1");
	else
		puts("MIX_FLEX windows=30 empty=6 selected=2,1,3,4 rejects=17 rebind=1");
}
