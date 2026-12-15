// SPDX-License-Identifier: GPL-2.0
/* Include after pressure-zone.h. Only for the isolated 8192-page vdb guest. */
_Static_assert(UP_PRE_BG_NEXT == _IO(0xb7, 23), "unexpected background successor ABI");
_Static_assert(UP_BG_WINDOWS == 16 && UP_BATCH_MAX == 512, "handoff geometry");

enum { BG_PAGES = 8192, BG_CAP = 4096 };

struct bg_selection {
	unsigned offered, selected;
	unsigned short index[BG_CAP];
	struct up_pre_stats at_end, final;
};

static void bg_submit(int fd, int disk, unsigned slot, struct bg_selection *t,
		      unsigned char *chosen)
{
	struct up_batch_offer q[UP_BG_WINDOWS];
	struct up_batch_reply reply[UP_BG_WINDOWS] = {};
	unsigned char seen[BG_PAGES] = {};

	check(read(fd, q, sizeof(q)) == sizeof(q), "handoff offer");
	for (unsigned w = 0; w < UP_BG_WINDOWS; w++) {
		unsigned n = q[w].count;
		unsigned want = slot ? q[w].limit : 32;
		uint64_t masks[UP_BATCH_WORDS];

		check(q[w].seq == slot * UP_BG_WINDOWS + w + 1 && n <= 512 &&
		      q[w].limit == (n < 256 ? n : 256) && want <= q[w].limit &&
		      (slot || n == 512) && (!n || t->offered == w * 512), "handoff window");
		for (unsigned j = 0; j < n; j++)
			check((q[w].flags[j] & (UP_BATCH_FILE | UP_BATCH_ACTIVE | UP_BATCH_DIRTY)) ==
			      UP_BATCH_FILE, "handoff class");
		check(!up_select_batch(q[w].flags, n, want, UP_POLICY_RANDOM,
				       927351 + q[w].seq, masks), "handoff rank");
		reply[w].seq = q[w].seq;
		memcpy(reply[w].mask, masks, sizeof(masks));
		t->offered += n;
		for (unsigned j = 0; j < n; j += 64) {
			struct up_pre_indices ix = { .fd = disk, .window = w,
				.seq = q[w].seq, .start = j };

			check(!ioctl(fd, UP_PRE_INDICES, &ix) &&
			      ix.count == (n - j < 64 ? n - j : 64), "handoff indices");
			for (unsigned k = 0; k < ix.count; k++) {
				uint64_t page = ix.index[k];

				/* Even rejected B candidates must not reference A's picks. */
				check(page < BG_PAGES && !seen[page] && !chosen[page], "handoff overlap");
				seen[page] = 1;
				if (masks[j / 64] & (UINT64_C(1) << k)) {
					check(t->selected < BG_CAP, "handoff capacity");
					t->index[t->selected++] = page;
					chosen[page] = 1;
				}
			}
		}
	}
	check(slot ? t->selected >= 512 : t->selected == 512, "handoff supply");
	check(write(fd, reply, sizeof(reply)) == sizeof(reply), "handoff submit");
}

static void bg_details(unsigned slot, const struct bg_selection *t)
{
	const struct up_pre_stats *b = &t->final;

	printf("BG_TICKET slot=%u offered=%u selected=%u before_retire=%u taken=%u "
	       "isolated=%u reclaimed=%u direct=%u kswapd=%u unused=%u expired=%u fallback=%llu\n",
	       slot, t->offered, t->selected, t->at_end.taken, b->taken, b->isolated,
	       b->reclaimed, b->direct, b->kswapd, b->queued, b->dropped, b->fallback);
	for (unsigned i = 0; i < t->selected; i += 64) {
		printf("BG_FIFO slot=%u start=%u offsets=", slot, i);
		for (unsigned j = i; j < i + 64 && j < t->selected; j++)
			printf("%04x", (unsigned)t->index[j]);
		putchar('\n');
	}
}

static int bg_handoff(int ready, int resume)
{
	const size_t len = BG_PAGES * PAGE;
	struct bg_selection tickets[2] = {};
	unsigned char chosen[BG_PAGES] = {}, vec[BG_PAGES], expected[BG_PAGES] = {};
	int disk = open("/dev/vdb", O_RDONLY | O_CLOEXEC);
	int ctl = open("/sys/kernel/debug/upager_policy", O_RDWR | O_CLOEXEC);
	int cg = open(CG, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
	int fd[2];
	unsigned long bg = counter("/proc/vmstat", "pgscan_kswapd");
	unsigned long direct = counter("/proc/vmstat", "pgscan_direct");
	unsigned long dsteal = counter("/proc/vmstat", "pgsteal_direct");
	unsigned char *p = mmap(NULL, len, PROT_READ, MAP_SHARED, disk, 0);

	check(p != MAP_FAILED && ctl >= 0 && cg >= 0 && resident(p, BG_PAGES) == BG_PAGES &&
	      counter(CG "memory.stat", "file") == len && !counter(CG "memory.stat", "pgscan") &&
	      !counter(CG "memory.stat", "pgsteal"), "handoff baseline");
	fd[0] = ioctl(ctl, UP_PRE_BIND_BACKGROUND, &cg);
	check(fd[0] >= 0, "handoff bind");
	bg_submit(fd[0], disk, 0, &tickets[0], chosen);
	check(ioctl(fd[0], UP_PRE_NEXT) < 0 && errno == EOPNOTSUPP, "wrong successor");
	check(ioctl(fd[0], UP_PRE_CACHE_NEXT) < 0 && errno == EOPNOTSUPP, "wrong cache route");
	fd[1] = ioctl(fd[0], UP_PRE_BG_NEXT);
	check(fd[1] >= 0, "handoff next");
	bg_submit(fd[1], disk, 1, &tickets[1], chosen);
	check(ioctl(fd[0], UP_PRE_BG_NEXT) == -1 && errno == EBUSY, "handoff third");
	for (unsigned i = 0; i < 2; i++) {
		struct up_pre_stats b;

		check(!ioctl(fd[i], UP_PRE_STATS, &b) && b.selected == tickets[i].selected &&
		      b.queued == b.selected && !b.taken && !b.dropped, "handoff ready");
	}

	run_background(ready, resume, 145);
	/* Observe BOTH counters before either RETIRE can promote the successor. */
	for (unsigned i = 0; i < 2; i++)
		check(!ioctl(fd[i], UP_PRE_STATS, &tickets[i].at_end), "handoff end");
	check(!mincore(p, len, vec), "handoff resident");
	for (unsigned i = 0; i < 2; i++) {
		struct bg_selection *t = &tickets[i];
		struct up_pre_stats *b = &t->final;

		check(!ioctl(fd[i], UP_PRE_RETIRE, b) && b->taken <= t->selected &&
		      b->selected == t->selected, "handoff retire");
		for (unsigned j = 0; j < b->taken; j++)
			expected[t->index[j]] = 1;
		check(!close(fd[i]), "handoff close");
	}
	unsigned long scan = counter("/proc/vmstat", "pgscan_kswapd") - bg;
	direct = counter("/proc/vmstat", "pgscan_direct") - direct;
	dsteal = counter("/proc/vmstat", "pgsteal_direct") - dsteal;
	unsigned mismatch = 0, absent = 0;

	for (unsigned i = 0; i < 2; i++)
		bg_details(i, &tickets[i]);
	for (unsigned i = 0; i < BG_PAGES; i += 256) {
		printf("BG_MISSING start=%u bits=", i);
		for (unsigned j = i; j < i + 256; j += 4) {
			unsigned nibble = 0;

			for (unsigned k = 0; k < 4; k++) {
				unsigned missing = !(vec[j + k] & 1);

				nibble |= missing << k;
				absent += missing;
				mismatch += missing != expected[j + k];
			}
			printf("%x", nibble);
		}
		putchar('\n');
	}
	printf("BG_HANDOFF absent=%u mismatch=%u global_scan=%lu direct=%lu direct_steal=%lu\n",
	       absent, mismatch, scan, direct, dsteal);
	fflush(stdout);
	check(!munmap(p, len) && !close(ctl) && !close(cg) && !close(disk), "handoff cleanup");
	/* Keep workload readback and counters even on an attribution failure. */
	for (unsigned i = 0; i < 2; i++) {
		const struct up_pre_stats *b = &tickets[i].final;

		if (tickets[i].at_end.taken != b->taken || b->taken != b->kswapd ||
		    b->taken != b->isolated || b->taken != b->reclaimed || b->direct ||
		    b->dropped || b->fallback || b->selected != b->taken + b->queued)
			return 1;
	}
	return mismatch || direct || dsteal || tickets[0].at_end.taken != 512 ||
	       tickets[1].at_end.taken == 0 || absent < 1024 || scan < absent;
}
