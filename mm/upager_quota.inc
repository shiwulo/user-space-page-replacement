// SPDX-License-Identifier: GPL-2.0
/* A quota ticket has a single owner per shrink_lruvec invocation. The
 * owner pins both queues, including unused tails, until the block plug
 * finishes. Ownership transitions take the ticket's lane lock.
 */
/* Freeze the reason when termination is requested, but report completion
 * only after the final reference has been put. Exactly one thread owns
 * release. A running scan performs it at the end of its block plug.
 */
static bool ub_quota_detach(struct ub_ticket *t)
{
	struct ub_quota *q = t->quota;

	lockdep_assert_held(ub_lane(t));
	if (!q->closing) {
		ub_try_hint(t, false);
		q->closing = true;
		q->late = t->expired || time_after_eq(jiffies, t->deadline);
	}
	if (q->running || q->releasing || q->released)
		return false;
	q->releasing = true;
	return true;
}

static void ub_quota_drop(struct up_pre_stats *s)
{
	s->dropped += s->queued;
	s->queued = 0;
}

static unsigned int ub_retry_left(const struct ub_quota *q)
{
	return q->reuse ? q->reuse->info.retry.queued : 0;
}

static void ub_reuse_mark(u64 map[][UP_BATCH_WORDS], unsigned int slot)
{
	map[slot / UP_BATCH_MAX][slot % UP_BATCH_MAX / 64] |= BIT_ULL(slot % 64);
}

/* Only the final owner can examine the unused FIFO. Do not hold
 * either registry lock while examining a folio or dropping its reference.
 */
static void ub_audit_hold(struct ub_reuse *u, unsigned int i)
{
	struct up_reuse_audit *a = u->audit;
	struct folio *f = u->held[i];
	unsigned int slot = u->origin[i];

	if (!folio_trylock(f)) {
		ub_reuse_mark(a->busy, slot);
		return;
	}
	if (folio_mapped(f))
		ub_reuse_mark(a->mapped, slot);
	else if (ub_clean_retry(f, u->entries[i]))
		ub_reuse_mark(a->ready, slot);
	else
		ub_reuse_mark(a->other, slot);
	folio_unlock(f);
}

static void ub_quota_release(struct ub_ticket *t)
{
	struct ub_quota *q = t->quota;
	unsigned int i;

	for (i = 0; i < t->stats.selected; i++)
		if (t->pages[i])
			folio_put(t->pages[i]);
	if (q->reuse) {
		for (i = q->reuse->info.retry.taken; i < q->reuse->info.retry.selected; i++) {
			if (q->late && q->reuse->audit)
				ub_audit_hold(q->reuse, i);
			folio_put(q->reuse->held[i]);
		}
	}
	ub_registry_lock();
	if (q->late) {
		if (q->reuse)
			ub_quota_drop(&q->reuse->info.retry);
		ub_quota_drop(&q->result.quad.tri.base.anon);
		ub_quota_drop(&q->result.quad.tri.base.file);
		ub_quota_drop(&q->result.quad.tri.active);
		ub_quota_drop(&q->result.quad.active_anon);
	}
	q->releasing = false;
	q->released = true;
	ub_registry_unlock();
	wake_up_interruptible_poll(&t->notifications, EPOLLPRI);
}

/* Only the owner of the first idle detach can reach this point.
 * No successful reservation has changed nr on this failure path.
 */
static void ub_bg_record_stop(struct ub_ticket *t, enum up_bg_stop_reason reason,
			      const struct scan_control *sc, const unsigned long *nr,
			      const unsigned long *caps)
{
	struct ub_quota *q = t->quota;
	const struct up_quad_result *r = &q->result.quad;
	struct up_bg_stop *s = &q->stop;

	lockdep_assert_held(ub_lane(t));
	s->reason = reason;
	s->accepted = r->tri.base.count;
	s->priority = sc->priority;
	s->age_mask = (sc->may_deactivate & DEACTIVATE_FILE ? 1U : 0U) |
		      (sc->may_deactivate & DEACTIVATE_ANON ? 2U : 0U);
	s->before[0] = nr[LRU_INACTIVE_ANON];
	s->before[1] = nr[LRU_INACTIVE_FILE];
	s->before[2] = nr[LRU_ACTIVE_FILE];
	s->before[3] = nr[LRU_ACTIVE_ANON];
	s->cap[0] = caps[0];
	s->cap[1] = caps[1];
	s->left[0] = r->tri.base.anon.queued + ub_retry_left(q);
	s->left[1] = r->tri.base.file.queued;
	s->left[2] = r->tri.active.queued;
	s->left[3] = r->active_anon.queued;
}

static long ub_bg_read_stop(struct ub_ticket *t, unsigned long arg)
{
	struct ub_quota *q = t->quota;
	struct up_bg_stop s;
	unsigned int limit;

	if (!q || (!t->pooled && !q->paired && !q->file_only && !q->deep && !(t->background && q->quad && t->windows == UP_COMPACT_WINDOWS)))
		return -EOPNOTSUPP;
	ub_registry_lock();
	if (!t->retired || !q->released) {
		ub_registry_unlock();
		return -EAGAIN;
	}
	s = q->stop;
	ub_registry_unlock();

	/* The immutable reply lives until the last file/ticket reference.
	 * Resolve requested amounts here, not in the reclaim path.
	 */
	limit = q->paired || q->deep || q->file_only ? 2048 : 512;
	if (s.reason) {
		if (s.before[0] <= limit && s.before[1] <= limit - s.before[0]) {
			unsigned int b = s.before[0] + s.before[1];

			if (!q->file_only && (!q->paired || !s.before[1]))
				s.want[0] = q->anon[b];
			if (!q->paired || !s.before[0])
				s.want[1] = q->file[b];
		}
		if (q->age && (s.age_mask & 1) && s.before[2] <= limit)
			s.want[2] = q->age[s.before[2]];
		if (q->age_anon && (s.age_mask & 2) && s.before[3] <= limit)
			s.want[3] = q->age_anon[s.before[3]];
	}
	return copy_to_user((void __user *)arg, &s, sizeof(s)) ? -EFAULT : 0;
}

static long ub_quota_retire(struct ub_ticket *t, unsigned int cmd, unsigned long arg)
{
	struct ub_quota *q = t->quota;
	bool release, ready;

	if (cmd != (q->extra ? UP_PRE_DIRECT_RETIRE :
		    q->more ? UP_PRE_LOG_RETIRE : q->proactive ? UP_PRE_PROACTIVE_RETIRE :
		    q->tail ? UP_PRE_TAIL_RETIRE : q->quad ? UP_PRE_QUAD_RETIRE :
		    t->windows == UP_TRI_WINDOWS ? UP_PRE_TRI_RETIRE : UP_PRE_QUOTA_RETIRE))
		return -EOPNOTSUPP;
	ub_registry_lock();
	if (!t->committed) {
		ub_registry_unlock();
		return -EINVAL;
	}
	if (!t->retired) {
		t->retired = true;
		ub_advance(t);
	}
	release = ub_quota_detach(t);
	ready = q->released;
	ub_registry_unlock();
	if (release)
		ub_quota_release(t);
	else if (!ready)
		return -EAGAIN;
	if (q->extra) {
		struct up_direct_result __user *out = (void __user *)arg;

		if (copy_to_user(&out->base, &q->result, sizeof(out->base)) ||
		    copy_to_user(&out->extra, q->extra, sizeof(out->extra)))
			return -EFAULT;
		return 0;
	}
	if (q->more) {
		struct up_bg_log_result __user *out = (void __user *)arg;

		if (copy_to_user(&out->base, &q->result, sizeof(out->base)) ||
		    copy_to_user(out->more, q->more, sizeof(out->more)))
			return -EFAULT;
		return 0;
	}
	if (q->proactive)
		return copy_to_user((void __user *)arg, &q->pro, sizeof(q->pro)) ? -EFAULT : 0;
	return copy_to_user((void __user *)arg, &q->result,
			    q->tail ? sizeof(q->result) :
			    q->quad ? sizeof(q->result.quad) :
			    q->age ? sizeof(q->result.quad.tri) : sizeof(q->result.quad.tri.base)) ? -EFAULT : 0;
}

static bool ub_quota_valid(const u16 *anon, const u16 *file,
			   const struct ub_quota *q, unsigned int limit)
{
	unsigned int b;

	for (b = 0; b <= (q->paired || q->deep || q->file_only ? 2048 : q->extended ? 1024 : 512); b++) {
		unsigned int a = q->file_only ? 0 : anon[b], f = file[b];

		if (q->paired) {
			if ((a && a != b) || (f && f != b))
				return false;
			continue;
		}
		/* The direct volume contract applies even to a zero row. */
		if (!a && !f && !(q->extra && q->flexible))
			continue;
		if ((!q->plan && (!a || !f)) || a > limit || f > limit ||
		    a + f > b || a + f < (q->flexible ? DIV_ROUND_UP(b, 2) : b))
			return false;
	}
	return true;
}

/* Global direct reclaim cannot consume a background nomination. */
static bool ub_mix_route(struct lruvec *lv, struct scan_control *sc,
			 struct mem_cgroup *memcg)
{
	if (lru_gen_enabled() || !memcg || mem_cgroup_is_root(memcg))
		return false;
	/* The legacy RPC can return early before quota_finish. */
	if (sc->proactive)
		return !current_is_kswapd() && sc->target_mem_cgroup == memcg &&
		       !up_classic_scope(lv, sc);
	if (current_is_kswapd())
		return !sc->target_mem_cgroup && !cgroup_reclaim(sc);
	return sc->target_mem_cgroup == memcg;
}

/* Only long direct tickets have aging rows beyond the base ledger. */
static struct up_age_row *ub_aging_row(struct ub_quota *q, unsigned int i, bool file)
{
	unsigned int base = ARRAY_SIZE(q->result.quad.aging_anon);

	if (i < base)
		return file ? &q->result.quad.tri.aging[i] : &q->result.quad.aging_anon[i];
	return file ? &q->extra->active[i - base] : &q->extra->active_anon[i - base];
}

/* Called with the ticket lock held after checking the reclaim route. */
static enum up_bg_stop_reason ub_quota_take(struct ub_ticket *t, struct scan_control *sc,
					    unsigned long *nr, const unsigned long *caps)
{
	struct ub_quota *q = t->quota;
	struct up_quota_result *r = &q->result.quad.tri.base;
	unsigned int b = nr[LRU_INACTIVE_ANON] + nr[LRU_INACTIVE_FILE];
	unsigned int max_budget = q->paired || q->deep || q->file_only ? 2048 : q->extended ? 1024 : 512;
	unsigned int a, f;

	lockdep_assert_held(ub_lane(t));
	if (b > max_budget)
		return UP_BG_STOP_BUDGET;
	a = q->file_only || (q->paired && !nr[LRU_INACTIVE_ANON]) ? 0 : q->anon[b];
	f = q->paired && !nr[LRU_INACTIVE_FILE] ? 0 : q->file[b];
	if (!b && (!q->early || !q->age || !nr[LRU_ACTIVE_FILE] ||
		   !(sc->may_deactivate & DEACTIVATE_FILE)))
		return UP_BG_STOP_EMPTY;
	if (q->running || (b && !a && !f))
		return UP_BG_STOP_EMPTY;
	if (q->choice) {
		unsigned int pa = q->choice->prefer_anon[b];
		unsigned int pf = q->choice->prefer_file[b];

		if (pa <= caps[0] && pf <= caps[1] &&
		    pa <= r->anon.queued && pf <= r->file.queued) {
			a = pa;
			f = pf;
		}
	}
	if (a > caps[0])
		return UP_BG_STOP_CAP_ANON;
	if (f > caps[1])
		return UP_BG_STOP_CAP_FILE;
	if (a > r->anon.queued + ub_retry_left(q))
		return UP_BG_STOP_LEFT_ANON;
	if (f > r->file.queued) {
		unsigned int other = q->alt_file ? q->alt_file[b] : 0;

		/* Retain the primary refusal if neither allocation fits. */
		if (!other || other > r->file.queued ||
		    b - other > min_t(unsigned long, caps[0], r->anon.queued))
			return UP_BG_STOP_LEFT_FILE;
		f = other;
		a = b - f;
	}
	if (r->count >= ARRAY_SIZE(r->rows) +
	    (q->extra ? ARRAY_SIZE(q->extra->rows) : q->more ? UP_LOG_EXTRA : 0)) {
		if (!q->paired)
			r->overflow = 1;
		return UP_BG_STOP_ROWS;
	}
	if (q->age_anon && (sc->may_deactivate & DEACTIVATE_ANON)) {
		unsigned long before = nr[LRU_ACTIVE_ANON];

		if (before > max_budget)
			return UP_BG_STOP_AA_RANGE;
		if (q->age_anon[before] > q->result.quad.active_anon.queued)
			return UP_BG_STOP_AA_LEFT;
	}
	if (q->age && (sc->may_deactivate & DEACTIVATE_FILE)) {
		unsigned long before = nr[LRU_ACTIVE_FILE];
		struct up_age_row *row = ub_aging_row(q, r->count, true);

		if (before > max_budget)
			return UP_BG_STOP_AF_RANGE;
		if (q->age[before] > q->result.quad.tri.active.queued)
			return UP_BG_STOP_AF_LEFT;
		row->before = before;
		row->assigned = q->age[before];
		nr[LRU_ACTIVE_FILE] = row->assigned;
	}
	if (q->age_anon && (sc->may_deactivate & DEACTIVATE_ANON)) {
		struct up_age_row *row = ub_aging_row(q, r->count, false);

		row->before = nr[LRU_ACTIVE_ANON];
		row->assigned = q->age_anon[row->before];
		nr[LRU_ACTIVE_ANON] = row->assigned;
	}
	kref_get(&t->refs);
	q->running = true;
	q->row = (struct up_quota_round) {
		.before_anon = nr[LRU_INACTIVE_ANON],
		.before_file = nr[LRU_INACTIVE_FILE],
		.cap_anon = min_t(unsigned long, U32_MAX, caps[0]),
		.cap_file = min_t(unsigned long, U32_MAX, caps[1]),
		.priority = sc->priority,
		.assigned_anon = a, .assigned_file = f,
	};
	nr[LRU_INACTIVE_ANON] = a;
	nr[LRU_INACTIVE_FILE] = f;
	return UP_BG_STOP_NONE;
}

/* Append in daemon order even though isolation reverses each cluster. */
static void ub_reuse_record(struct ub_reuse *u, unsigned int offset, struct folio **pages)
{
	struct up_reuse_info *info = &u->info;
	struct ub_capture *c = &u->cap;
	u64 end = u->stamps && !c->retry && c->allow ? ktime_get_ns() : 0;
	unsigned int i;

	for (i = 0; i < c->count; i++) {
		unsigned int slot = offset + i;

		if (c->retry) {
			slot = u->origin[slot];
			ub_reuse_mark(info->consumed, slot);
			if (!pages[i])
				ub_reuse_mark(info->isolated, slot);
			else if (u->misses) {
				struct up_order_misses *m = u->misses;

				ub_reuse_mark(c->busy & BIT(i) ? m->busy :
					      c->mapped & BIT(i) ? m->mapped :
					      c->writeback & BIT(i) ? m->writeback :
					      c->dirty & BIT(i) ? m->dirty :
					      c->stale & BIT(i) ? m->stale : m->other, slot);
			}
			if (c->reclaimed & BIT(i))
				ub_reuse_mark(info->reclaimed, slot);
			continue;
		}
		if (u->order)
			slot = u->order[slot];
		if (c->sent & BIT(i))
			ub_reuse_mark(info->sent, slot);
		if (c->saved[i]) {
			unsigned int j = info->retry.selected++;

			ub_reuse_mark(info->saved, slot);
			info->retry.queued++;
			u->held[j] = c->saved[i];
			u->entries[j] = c->entry[i];
			u->origin[j] = slot;
			if (u->stamps)
				u->stamps[0].ns[j] = end;
		}
	}
}

/* The sole running owner holds both unused references. The first pass
 * is complete before any retry. Pairing is disjoint and never touches
 * a consumed slot. Keep timestamps in original save and actual try order.
 * Writeback is a hint only. Isolation still performs all locked checks.
 */
static void ub_pair_retry(struct ub_reuse *u, unsigned int start, unsigned int n)
{
	struct up_retry_pairs *p = u->pairs;
	unsigned int i;

	for (i = start; i < start + n && i < UP_REUSE_MAX / 2; i++) {
		unsigned int j = u->partner ? u->partner[i] : i + UP_REUSE_MAX / 2;
		u64 bit = BIT_ULL(i % 64);

		if (j >= u->info.retry.selected)
			continue;
		p->checked[i / 64] |= bit;
		if (!folio_test_writeback(u->held[i]))
			continue;
		p->blocked[i / 64] |= bit;
		if (folio_test_writeback(u->held[j])) {
			p->both[i / 64] |= bit;
			continue;
		}
		swap(u->held[i], u->held[j]);
		swap(u->entries[i], u->entries[j]);
		swap(u->origin[i], u->origin[j]);
		p->switched[i / 64] |= bit;
	}
}

static noinline unsigned long ub_quota_cluster(struct ub_ticket *t, struct lruvec *lv,
					   struct scan_control *sc, enum lru_list lru,
					   unsigned long n, bool retry)
{
	struct up_quota_round *row = &t->quota->row;
	struct up_quota_result *r = &t->quota->result.quad.tri.base;
	bool file = is_file_lru(lru);
	struct up_pre_stats *s = file ? &r->file : &r->anon;
	unsigned int offset = (file ? r->anon.selected : 0) + s->taken;
	unsigned int i, isolated = 0, pageout = 0;
	struct folio **pages = t->pages + offset;
	struct up_cluster_time *sample = NULL;
	struct ub_reuse *u = file ? NULL : t->quota->reuse;
	struct ub_capture *cap = file ? t->quota->file_cap : NULL;
	unsigned long got;

	if (retry) {
		s = &u->info.retry;
		offset = s->taken;
		pages = u->held + offset;
	}
	if (WARN_ON_ONCE(!n || n > s->queued || n > SWAP_CLUSTER_MAX))
		return 0;
	if (retry && u->pairs)
		ub_pair_retry(u, offset, n);
	/* Only the running owner writes, prior to publication at finish. */
	if (t->quota->times && !row->taken_anon && !row->taken_file) {
		sample = &t->quota->times->first[r->count];
		sample->pid = task_pid_vnr(current);
		sample->cpu = raw_smp_processor_id();
		sample->file = file;
		sample->pages = n;
		sample->start_ns = ktime_get_ns();
	}
	if (u) {
		const struct up_bg_reuse_reply *req = (const void *)t->quota->table;

		cap = &u->cap;
		memset(cap, 0, sizeof(*cap));
		cap->count = n;
		cap->retry = retry;
		for (i = 0; i < n; i++) {
			unsigned int slot = offset + i;

			if (!retry && u->order)
				slot = u->order[slot];
			cap->original[i] = pages[i];
			if (retry)
				cap->entry[i] = u->entries[slot];
			else if (req->allow[slot / UP_BATCH_MAX][slot % UP_BATCH_MAX / 64] &
				 BIT_ULL(slot % 64))
				cap->allow |= BIT(i);
		}
	}
	if (retry && u->stamps) {
		u64 start = ktime_get_ns();

		for (i = 0; i < n; i++)
			u->stamps[1].ns[offset + i] = start;
	}
	got = __shrink_inactive_list(n, lv, sc, lru, pages, &pageout, cap);
	if (u)
		ub_reuse_record(u, offset, pages);
	if (sample)
		sample->end_ns = ktime_get_ns();
	for (i = 0; i < n; i++) {
		if (pages[i]) {
			folio_put(pages[i]);
			pages[i] = NULL;
		} else {
			isolated++;
		}
	}
	if (!isolated)
		got = 0;
	s->taken += n;
	if (t->quota->proactive)
		t->quota->pro.proactive[file ? 1 : 0] += n;
	else if (t->background)
		s->kswapd += n;
	else
		s->direct += n;
	s->queued -= n;
	s->isolated += isolated;
	s->reclaimed += got;
	row->pageout += pageout;
	if (file) {
		row->taken_file += n;
		row->isolated_file += isolated;
		row->reclaimed_file += got;
	} else {
		row->taken_anon += n;
		row->isolated_anon += isolated;
		row->reclaimed_anon += got;
	}
	return got;
}

static unsigned long ub_quota_run(struct ub_ticket *t, struct lruvec *lv,
				  struct scan_control *sc, enum lru_list lru, unsigned long n)
{
	unsigned long first = n, got = 0;

	if (t->quota->reuse && lru == LRU_INACTIVE_ANON)
		first = min_t(unsigned long, n, t->quota->result.quad.tri.base.anon.queued);
	if (first)
		got = ub_quota_cluster(t, lv, sc, lru, first, false);
	if (first < n)
		got += ub_quota_cluster(t, lv, sc, lru, n - first, true);
	return got;
}

/* The reserved ticket holds the pages through the block plug. */
static noinline void ub_quota_age(struct ub_ticket *t, struct lruvec *lv,
				  struct scan_control *sc, enum lru_list lru,
				  unsigned long n, struct up_age_row *row)
{
	struct up_quad_result *q = &t->quota->result.quad;
	struct up_tri_result *r = &q->tri;
	bool file = is_file_lru(lru);
	struct up_pre_stats *active = file ? &r->active : &q->active_anon;
	/* Follow tickets append to the file FIFO, reusing only vacated
	 * active-file slots. Both initial file queues have equal length.
	 */
	unsigned int initial_file = t->quota->follow ? r->active.selected : r->base.file.selected;
	unsigned int offset = r->base.anon.selected + initial_file +
			      (file ? 0 : r->active.selected) + active->taken;
	struct folio **pages = t->pages + offset;
	unsigned int i, isolated = 0, aged = 0;
	struct folio *hold[SWAP_CLUSTER_MAX];
	unsigned int held = 0;
	struct up_follow_info *follow = file ? t->quota->follow : NULL;

	if (!row)
		row = ub_aging_row(t->quota, r->base.count, file);
	if (WARN_ON_ONCE(!n || n > active->queued || n > SWAP_CLUSTER_MAX ||
			 row->taken + n > row->assigned))
		return;
	if (follow) {
		const struct up_bg_follow_reply *req = (const void *)t->quota->table;

		BUILD_BUG_ON(UP_FOLLOW_WORDS * 64 != UP_BG_SIX_WINDOWS / 4 * 448);
		for (i = 0; i < n; i++) {
			unsigned int slot = active->taken + i;

			if (req->allow[slot / 64] & BIT_ULL(slot % 64)) {
				folio_get(pages[i]);
				hold[held++] = pages[i];
			}
		}
	}
	shrink_active_list(n, lv, sc, lru, pages, &aged);
	for (i = 0; i < n; i++) {
		if (pages[i]) {
			folio_put(pages[i]);
			pages[i] = NULL;
		} else {
			isolated++;
		}
	}
	if (held) {
		struct up_pre_stats *inactive = &r->base.file;
		unsigned int end = r->base.anon.selected + inactive->selected;
		const struct up_bg_follow_reply *req = (const void *)t->quota->table;

		/* The running owner has exclusive access until finish. A
		 * partial cluster cannot identify which pages were rotated.
		 * Reservation for a later row still checks the same deadline
		 * and the inactive scan revalidates each folio under lru_lock.
		 */
		if (aged == n && isolated == n &&
		    !WARN_ON_ONCE(end + held > offset + n)) {
			memcpy(t->pages + end, hold, held * sizeof(*hold));
			for (i = 0; i < n; i++) {
				unsigned int slot = active->taken + i;

				follow->saved[slot / 64] |= req->allow[slot / 64] & BIT_ULL(slot % 64);
			}
			inactive->selected += held;
			inactive->queued += held;
		} else {
			for (i = 0; i < held; i++)
				folio_put(hold[i]);
		}
	}
	active->taken += n;
	if (t->quota->proactive)
		t->quota->pro.proactive[file ? 2 : 3] += n;
	else if (t->background)
		active->kswapd += n;
	else
		active->direct += n;
	active->queued -= n;
	active->isolated += isolated;
	row->taken += n;
	row->isolated += isolated;
	row->aged += aged;
}

static void ub_quota_finish(struct ub_ticket *t, bool tail)
{
	struct ub_quota *q = t->quota;
	struct up_quota_result *r = &q->result.quad.tri.base;
	bool release;
	unsigned int left;
	spinlock_t *lock = ub_lane(t);

	/* The scan owner still holds the ticket reference and exclusive
	 * access to the result until running clears. A concurrent detach
	 * can mark closing but cannot release the queues before then.
	 */
	if (!tail) {
		if (r->count < ARRAY_SIZE(r->rows))
			r->rows[r->count] = q->row;
		else if (q->extra)
			q->extra->rows[r->count - ARRAY_SIZE(r->rows)] = q->row;
		else
			q->more[r->count - ARRAY_SIZE(r->rows)] = q->row;
		r->count++;
	}
	left = r->anon.queued + ub_retry_left(q) + r->file.queued +
	       q->result.quad.tri.active.queued + q->result.quad.active_anon.queued;
	spin_lock(lock);
	q->running = false;
	t->stats.queued = left;
	release = (q->closing || !t->stats.queued ||
		   (!q->paired && ((!q->file_only && !r->anon.queued) || !r->file.queued)) ||
		   (q->age && !q->result.quad.tri.active.queued) ||
		   (q->age_anon && !q->result.quad.active_anon.queued)) && ub_quota_detach(t);
	spin_unlock(lock);
	if (release)
		ub_quota_release(t);
	kref_put(&t->refs, ub_ticket_put);
}

/* No borrowed pointer survives the block plug. Acquire a fresh reference
 * for the native rebalance opportunity, even on passes with no scan row.
 */
static noinline bool ub_quota_rebalance(struct lruvec *lv, struct scan_control *sc,
					bool node)
{
	struct mem_cgroup *memcg = lruvec_memcg(lv);
	struct ub_ticket *t;
	struct ub_quota *q;
	struct up_age_row *row;
	unsigned int n;
	spinlock_t *lock = ub_route_lock(lv);

	BUILD_BUG_ON(SWAP_CLUSTER_MAX > 512);
	if (!ub_mix_route(lv, sc, memcg) || !sc->may_swap ||
	    !sc->may_unmap || !sc->may_writepage || !(sc->gfp_mask & __GFP_IO) ||
	    mem_cgroup_get_nr_swap_pages(memcg) <= 0)
		return false;
	if (!spin_trylock(lock) && !ub_retry_reservation(lock, lv, sc, NULL))
		return false;
	t = ub_for_node(lv, lock);
	if (!t || t->background != !!current_is_kswapd() ||
	    !t->committed || !t->quota || !t->quota->tail || t->quota->trim ||
	    t->quota->proactive != !!sc->proactive ||
	    t->memcg != memcg || t->nid != lruvec_pgdat(lv)->node_id ||
	    css_is_dying(&memcg->css) || t->retired ||
	    t->expired || time_after_eq(jiffies, t->deadline))
		goto skip;
	q = t->quota;
	if (q->running || q->closing)
		goto skip;
	if (node) {
		const struct up_bg_follow_reply *req = (const void *)q->table;

		if (!q->follow)
			goto skip;
		n = req->node_pages;
	} else if (q->extra) {
		const struct up_direct_reply *d = (const void *)q->table;

		n = d->tail_pages;
	} else {
		n = q->age_anon[SWAP_CLUSTER_MAX];
	}
	if (!n || n > q->result.quad.active_anon.queued)
		goto skip;
	kref_get(&t->refs);
	q->running = true;
	if (node) {
		q->follow->calls++;
		row = &q->follow->node;
	} else {
		q->result.calls++;
		row = &q->result.tail;
	}
	row->before += SWAP_CLUSTER_MAX;
	row->assigned += n;
	spin_unlock(lock);

	ub_quota_age(t, lv, sc, LRU_ACTIVE_ANON, n, row);
	ub_quota_finish(t, true);
	return true;
skip:
	spin_unlock(lock);
	return false;
}
