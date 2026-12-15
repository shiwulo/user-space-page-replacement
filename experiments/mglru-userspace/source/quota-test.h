// SPDX-License-Identifier: GPL-2.0
#include <poll.h>
/* Included only in mix-fixture.c. */
enum quota_mode { Q_NONE, Q_ANON, Q_FILE, Q_OFF };

static enum quota_mode parse_quota(const char *mode)
{
	if (!strcmp(mode, "quota-anon"))
		return Q_ANON;
	if (!strcmp(mode, "quota-file"))
		return Q_FILE;
	if (!strcmp(mode, "quota-off"))
		return Q_OFF;
	return Q_NONE;
}

static unsigned heavy_share(unsigned budget)
{
	unsigned n = (3 * budget + 2) / 4;

	return n < budget ? n : budget - 1;
}

/* FNV-1a over interleaved little-endian u16 pairs, including rows 0 and 1. */
static uint64_t fingerprint(const struct up_quota_reply *r)
{
	uint64_t hash = UINT64_C(14695981039346656037);

	for (unsigned i = 0; i <= 512; i++) {
		uint32_t pair = r->anon[i] | ((uint32_t)r->file[i] << 16);

		for (unsigned j = 0; j < 32; j += 8)
			hash = (hash ^ ((pair >> j) & 255)) * UINT64_C(1099511628211);
	}
	return hash;
}

static int nominate_quota(int ctl, int cg, enum quota_mode mode, int emit)
{
	struct up_batch_offer q[2];
	struct up_quota_reply r = {}, bad;
	struct up_quota_result result;
	int fd = ioctl(ctl, UP_PRE_BIND_QUOTA, &cg);

	check(fd >= 0 && read(fd, q, sizeof(q)) == sizeof(q), "quota offer");
	for (unsigned k = 0; k < 2; k++) {
		check(q[k].seq && q[k].count == 512 && q[k].limit == 384, "quota shape");
		r.masks[k].seq = q[k].seq;
		for (unsigned i = 0; i < 512; i++) {
			unsigned flags = q[k].flags[i];

			check(!!(flags & UP_BATCH_FILE) == k && !(flags & UP_BATCH_ACTIVE) &&
			      !(k && (flags & UP_BATCH_DIRTY)), "quota candidate");
		}
		for (unsigned i = 0; i < 384; i++) {
			unsigned slot = (13 * i + 7) % 512;

			r.masks[k].mask[slot / 64] |= UINT64_C(1) << (slot % 64);
		}
	}
	check(q[1].seq == q[0].seq + 1, "quota sequences");
	if (mode != Q_OFF)
		for (unsigned b = 2; b <= 512; b++) {
			unsigned h = heavy_share(b);

			r.anon[b] = mode == Q_ANON ? h : b - h;
			r.file[b] = b - r.anon[b];
		}
	check(ioctl(fd, UP_PRE_QUOTA_RETIRE, &result) < 0 && errno == EINVAL, "early retire");
	check(write(fd, &r, sizeof(r) - 1) < 0 && errno == EMSGSIZE, "short reply");
	for (unsigned k = 0; k < 2; k++) {
		bad = r;
		bad.masks[k].seq++;
		check(write(fd, &bad, sizeof(bad)) < 0 && errno == ESTALE, "wrong sequence");
		bad = r;
		bad.masks[k].mask[0] = UINT64_MAX;
		check(write(fd, &bad, sizeof(bad)) < 0 && errno == EINVAL, "excess slots");
	}
	bad = r;
	bad.anon[6] = 6;
	bad.file[6] = 0;
	check(write(fd, &bad, sizeof(bad)) < 0 && errno == EINVAL, "missing class");
	bad.anon[6] = 3;
	bad.file[6] = 2;
	check(write(fd, &bad, sizeof(bad)) < 0 && errno == EINVAL, "budget sum");
	bad = r;
	bad.file[512] = 385;
	bad.anon[512] = 127;
	check(write(fd, &bad, sizeof(bad)) < 0 && errno == EINVAL, "excess quota");
	check(write(fd, &r, sizeof(r)) == sizeof(r), "quota commit");
	check(write(fd, &r, sizeof(r)) < 0 && errno == ESTALE, "quota duplicate");
	check(ioctl(fd, UP_PRE_NEXT) < 0 && errno == EOPNOTSUPP, "quota successor");
	if (!emit)
		return fd;
	printf("MIX_QUOTA seq_anon=%llu seq_file=%llu hash=%016llx", q[0].seq, q[1].seq,
	       (unsigned long long)fingerprint(&r));
	for (unsigned k = 0; k < 2; k++) {
		printf(" %s=", k ? "file" : "anon");
		for (unsigned i = 0; i < UP_BATCH_WORDS; i++)
			printf("%016llx", r.masks[k].mask[i]);
	}
	putchar('\n');
	return fd;
}

static void retire_quota(int fd, struct up_quota_result *q, struct up_pre_mix *m,
			 unsigned long current)
{
	struct up_quota_result again = {};

	for (unsigned i = 0; ioctl(fd, UP_PRE_QUOTA_RETIRE, q); i++) {
		check((errno == EAGAIN || errno == EINTR) && i < 2000, "quota retire");
		usleep(1000);
	}
	check(!ioctl(fd, UP_PRE_QUOTA_RETIRE, &again) && !memcmp(&again, q, sizeof(again)),
	      "quota replay");
	m->anon = q->anon;
	m->file = q->file;
	printf("MIX_LEDGER count=%u overflow=%u current=%lu\n", q->count, q->overflow, current);
	for (unsigned i = 0; i < q->count && i < 64; i++) {
		const struct up_quota_round *r = &q->rows[i];

		printf("MIX_ROW idx=%u before_anon=%u before_file=%u cap_anon=%u cap_file=%u "
		       "priority=%u assigned_anon=%u assigned_file=%u taken_anon=%u taken_file=%u "
		       "isolated_anon=%u isolated_file=%u reclaimed_anon=%u reclaimed_file=%u pageout=%u\n",
		       i, r->before_anon, r->before_file, r->cap_anon, r->cap_file, r->priority,
		       r->assigned_anon, r->assigned_file, r->taken_anon, r->taken_file,
		       r->isolated_anon, r->isolated_file, r->reclaimed_anon, r->reclaimed_file,
		       r->pageout);
		m->pageout += r->pageout;
	}
}

static void audit_quota(const struct up_quota_result *q, enum quota_mode mode)
{
	unsigned a = 0, f = 0, reclaimed = 0, used = 0;

	check(!q->overflow && q->count <= 64 && (mode != Q_OFF || !q->count), "quota ledger");
	for (unsigned i = 0; i < q->count; i++) {
		const struct up_quota_round *r = &q->rows[i];
		uint64_t b = (uint64_t)r->before_anon + r->before_file;

		check(r->before_anon && r->before_file && b <= 512 &&
		      r->before_anon <= r->cap_anon && r->before_file <= r->cap_file &&
		      r->priority && r->priority <= 12, "quota input");
		unsigned h = heavy_share(b), x = mode == Q_ANON ? h : b - h;

		check(r->assigned_anon == x && r->assigned_file == b - x &&
		      x <= r->cap_anon && b - x <= r->cap_file &&
		      x <= 384 - a && b - x <= 384 - f, "quota assignment");
		check(r->taken_anon <= x && r->taken_file <= b - x &&
		      r->isolated_anon == r->taken_anon && r->isolated_file == r->taken_file &&
		      r->reclaimed_anon <= r->isolated_anon && r->reclaimed_file == r->taken_file &&
		      r->pageout == r->taken_anon, "quota outcome");
		a += r->taken_anon;
		f += r->taken_file;
		reclaimed += r->reclaimed_anon;
		used += !!(r->taken_anon || r->taken_file);
	}
	check(a == q->anon.taken && f == q->file.taken && a == q->anon.isolated &&
	      f == q->file.isolated && reclaimed == q->anon.reclaimed && f == q->file.reclaimed &&
	      !q->anon.fallback && !q->file.fallback, "quota accounting");
	check(mode == Q_OFF || (used >= 2 && a && f), "quota coverage");
}

/* No pressure until all the following tickets have been closed. */
static void quota_guards(int ctl, int cg)
{
	struct up_quota_result r, again;
	int fd;

	control(CG "memory.swap.max", "0");
	check(ioctl(ctl, UP_PRE_BIND_QUOTA, &cg) < 0 && errno == ENOSPC, "quota swap disabled");
	control(CG "memory.swap.max", "max");
	fd = ioctl(ctl, UP_PRE_BIND_QUOTA, &cg);
	check(fd >= 0 && !close(fd), "close before commit");
	fd = nominate_quota(ctl, cg, Q_FILE, 0);
	check(!close(fd), "close after commit");
	for (int off = 0; off <= 1; off++) {
		fd = nominate_quota(ctl, cg, off ? Q_OFF : Q_ANON, 0);
		struct pollfd f = { .fd = fd, .events = POLLPRI };

		check(poll(&f, 1, 0) == off, "initial quota completion");
		usleep(2200000);
		check(poll(&f, 1, 100) == 1 && f.revents == POLLPRI, "expired readiness");
		check(!ioctl(fd, UP_PRE_QUOTA_RETIRE, &r) && !r.count && !r.overflow,
		      "unused retire");
		for (int file = 0; file <= 1; file++) {
			struct up_pre_stats *b = file ? &r.file : &r.anon;

			check(b->selected == 384 && !b->taken && !b->direct && !b->kswapd &&
			      b->queued == (off ? 384U : 0) && b->dropped == (off ? 0 : 384U),
			      "termination reason");
		}
		check(!ioctl(fd, UP_PRE_QUOTA_RETIRE, &again) && !memcmp(&r, &again, sizeof(r)) &&
		      !close(fd), "unused replay");
		printf("MIX_GUARD zero=%d unused=%u dropped=%u\n", off,
		       r.anon.queued + r.file.queued, r.anon.dropped + r.file.dropped);
	}
}

static void wide_guards(int ctl, int cg)
{
	struct up_batch_offer offers[UP_WIDE_WINDOWS];
	struct up_wide_reply r = {};
	struct up_quota_result result;
	int fd = ioctl(ctl, UP_PRE_BIND_WIDE, &cg);
	struct pollfd p = { .fd = fd, .events = POLLPRI };

	check(fd >= 0 && read(fd, offers, sizeof(offers)) == sizeof(offers), "wide offers");
	for (unsigned i = 0; i < UP_WIDE_WINDOWS; i++) {
		check(offers[i].count == 512 && offers[i].limit == 384, "wide size");
		r.masks[i].seq = offers[i].seq;
		for (unsigned j = 0; j < 6; j++)
			r.masks[i].mask[j] = UINT64_MAX;
	}
	check(write(fd, &r, sizeof(struct up_quota_reply)) < 0 && errno == EMSGSIZE, "short wide");
	for (unsigned i = 0; i < UP_WIDE_WINDOWS; i++) {
		r.masks[i].seq++;
		check(write(fd, &r, sizeof(r)) < 0 && errno == ESTALE, "wide sequence");
		r.masks[i].seq--;
		r.masks[i].mask[0]--;
		check(write(fd, &r, sizeof(r)) < 0 && errno == EINVAL, "wide missing");
		r.masks[i].mask[0]++;
		r.masks[i].mask[6] = 1;
		check(write(fd, &r, sizeof(r)) < 0 && errno == EINVAL, "wide excess");
		r.masks[i].mask[6] = 0;
	}
	r.file[512] = 511;
	check(write(fd, &r, sizeof(r)) < 0 && errno == EINVAL, "wide sum");
	r.file[512] = 0;
	check(write(fd, &r, sizeof(r)) == sizeof(r) && poll(&p, 1, 0) == 1 &&
	      p.revents == POLLPRI, "empty wide");
	check(!ioctl(fd, UP_PRE_QUOTA_RETIRE, &result) && !result.count && !result.overflow &&
	      result.anon.queued == 1536 && result.file.queued == 1536 && !close(fd),
	      "wide retire");
	printf("MIX_WIDE guards=26 unused=3072\n");
}

static void tri_guards(int ctl, int cg, int early, int budget)
{
	struct up_batch_offer offers[UP_TRI_WINDOWS];
	struct up_tri_reply r = {};
	struct up_tri_result result, again;
	int fd = ioctl(ctl, budget ? UP_PRE_BIND_BUDGET : early ? UP_PRE_BIND_EARLY : UP_PRE_BIND_TRI, &cg);

	check(fd >= 0 && read(fd, offers, sizeof(offers)) == sizeof(offers), "tri offers");
	for (unsigned i = 0; i < UP_TRI_WINDOWS; i++) {
		r.masks[i].seq = offers[i].seq;
		for (unsigned j = 0; j < 6; j++)
			r.masks[i].mask[j] = UINT64_MAX;
	}
	for (unsigned b = 1; b <= 512; b++)
		r.age[b] = (b + 1) / 2;
	r.file[1] = 1;
	check(write(fd, &r, sizeof(struct up_wide_reply)) < 0 && errno == EMSGSIZE, "short tri");
	r.masks[11].seq++;
	check(write(fd, &r, sizeof(r)) < 0 && errno == ESTALE, "last sequence");
	r.masks[11].seq--;
	r.masks[11].mask[0]--;
	check(write(fd, &r, sizeof(r)) < 0 && errno == EINVAL, "last mask");
	r.masks[11].mask[0]++;
	r.age[0] = 1;
	check(write(fd, &r, sizeof(r)) < 0 && errno == EINVAL, "age zero");
	r.age[0] = 0;
	r.age[33] = 16;
	check(write(fd, &r, sizeof(r)) < 0 && errno == EINVAL, "age floor");
	r.age[33] = 17;
	r.age[512] = 513;
	check(write(fd, &r, sizeof(r)) < 0 && errno == EINVAL, "age ceiling");
	r.age[512] = 512;
	if (budget) {
		r.anon[0] = 1;
		check(write(fd, &r, sizeof(r)) < 0 && errno == EINVAL, "zero total");
		r.anon[0] = 0;
		r.file[33] = 16;
		check(write(fd, &r, sizeof(r)) < 0 && errno == EINVAL, "inactive minimum");
		r.file[33] = 17;
		r.anon[512] = 513;
		check(write(fd, &r, sizeof(r)) < 0 && errno == EINVAL, "inactive maximum");
		r.anon[512] = 256;
	}
	check(write(fd, &r, sizeof(r)) == sizeof(r), "tri commit");
	check(ioctl(fd, UP_PRE_QUOTA_RETIRE, &result.base) < 0 && errno == EOPNOTSUPP,
	      "wrong retire");
	check(!ioctl(fd, UP_PRE_TRI_RETIRE, &result) && !result.base.count &&
	      result.base.anon.queued == 1536 && result.base.file.queued == 1536 &&
	      result.active.queued == 1536 && !result.active.taken &&
	      !ioctl(fd, UP_PRE_TRI_RETIRE, &again) && !memcmp(&result, &again, sizeof(result)) &&
	      !close(fd), "tri replay");
	printf("MIX_TRI guards=%d unused=4608\n", budget ? 10 : 7);
}

static void quad_guards(int ctl, int cg, int tail)
{
	struct up_batch_offer offers[UP_QUAD_WINDOWS];
	struct up_quad_reply r = {};
	struct up_tail_result result = {}, again = {};
	unsigned long retire = tail ? UP_PRE_TAIL_RETIRE : UP_PRE_QUAD_RETIRE;
	int fd = ioctl(ctl, tail ? UP_PRE_BIND_TAIL : UP_PRE_BIND_QUAD, &cg);

	check(fd >= 0 && read(fd, offers, sizeof(offers)) == sizeof(offers), "quad offers");
	for (unsigned i = 0; i < UP_QUAD_WINDOWS; i++) {
		r.masks[i].seq = offers[i].seq;
		for (unsigned j = 0; j < 6; j++)
			r.masks[i].mask[j] = UINT64_MAX;
	}
	for (unsigned b = 1; b <= 512; b++)
		r.age[b] = r.age_anon[b] = (b + 1) / 2;
	r.file[1] = 1;
	check(write(fd, &r, sizeof(struct up_tri_reply)) < 0 && errno == EMSGSIZE, "short quad");
	r.masks[15].seq++;
	check(write(fd, &r, sizeof(r)) < 0 && errno == ESTALE, "quad last sequence");
	r.masks[15].seq--;
	r.masks[15].mask[0]--;
	check(write(fd, &r, sizeof(r)) < 0 && errno == EINVAL, "quad last mask");
	r.masks[15].mask[0]++;
	r.age_anon[33] = 16;
	check(write(fd, &r, sizeof(r)) < 0 && errno == EINVAL, "anon floor");
	r.age_anon[33] = 34;
	check(write(fd, &r, sizeof(r)) < 0 && errno == EINVAL, "anon ceiling");
	r.age_anon[33] = 17;
	check(write(fd, &r, sizeof(r)) == sizeof(r), "quad commit");
	check(ioctl(fd, UP_PRE_TRI_RETIRE, &result.quad.tri) < 0 && errno == EOPNOTSUPP, "old retire");
	if (tail)
		check(ioctl(fd, UP_PRE_QUAD_RETIRE, &result.quad) < 0 && errno == EOPNOTSUPP,
		      "quad retire on tail");
	usleep(2200000);
	check(!ioctl(fd, retire, &result) && !result.calls && !result.reserved &&
	      !memcmp(&result.tail, &again.tail, sizeof(result.tail)) && !result.quad.tri.base.count &&
	      result.quad.tri.base.anon.dropped == 1536 && result.quad.tri.base.file.dropped == 1536 &&
	      result.quad.tri.active.dropped == 1536 && result.quad.active_anon.dropped == 1536 &&
	      !ioctl(fd, retire, &again) && !memcmp(&result, &again, sizeof(result)) &&
	      !close(fd), "quad expiry replay");
	printf("MIX_QUAD guards=%d dropped=6144\n", tail ? 7 : 6);
}

static void bg_guards(int ctl, int cg)
{
	struct up_batch_offer offers[UP_QUAD_WINDOWS];
	struct up_bg_wide_reply q = {};
	struct up_tail_result result;
	int fd = ioctl(ctl, UP_PRE_BIND_BG_WIDE, &cg);

	check(fd >= 0 && read(fd, offers, sizeof(offers)) == sizeof(offers), "background offers");
	for (unsigned i = 0; i < UP_QUAD_WINDOWS; i++) {
		q.masks[i].seq = offers[i].seq;
		for (unsigned j = 0; j < 6; j++)
			q.masks[i].mask[j] = UINT64_MAX;
	}
	for (unsigned b = 1; b <= 1024; b++)
		q.age[b] = q.age_anon[b] = (b + 1) / 2;
	check(write(fd, &q, sizeof(struct up_quad_reply)) < 0 && errno == EMSGSIZE, "short table");
	q.file[1024] = 1025;
	check(write(fd, &q, sizeof(q)) < 0 && errno == EINVAL, "excess file budget");
	q.file[1024] = 1024;
	q.age[513] = 256;
	check(write(fd, &q, sizeof(q)) < 0 && errno == EINVAL, "short age");
	q.age[513] = 257;
	q.age_anon[1024] = 1025;
	check(write(fd, &q, sizeof(q)) < 0 && errno == EINVAL, "long age");
	q.age_anon[1024] = 512;
	check(write(fd, &q, sizeof(q)) == sizeof(q), "last element only");
	check(!ioctl(fd, UP_PRE_TAIL_RETIRE, &result) && !result.calls &&
	      !result.quad.tri.base.count && result.quad.tri.base.file.queued == 1536 &&
	      !close(fd), "unused background");
	printf("MIX_BG guards=4 limit=1024\n");
}
