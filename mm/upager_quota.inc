// SPDX-License-Identifier: GPL-2.0
/* A quota ticket has a single owner per shrink_lruvec invocation. The
 * owner pins both queues, including unused tails, until the block plug
 * finishes. All ownership transitions occur under ub_ticket_lock.
 */
/* Freeze the reason when termination is requested, but report completion
 * only after the final reference has been put. Exactly one thread owns
 * release. A running scan performs it at the end of its block plug.
 */
static bool ub_quota_detach(struct ub_ticket *t)
{
	struct ub_quota *q = t->quota;

	lockdep_assert_held(&ub_ticket_lock);
	if (!q->closing) {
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

static void ub_quota_release(struct ub_ticket *t)
{
	struct ub_quota *q = t->quota;
	unsigned int i;

	for (i = 0; i < t->stats.selected; i++)
		if (t->pages[i])
			folio_put(t->pages[i]);
	spin_lock(&ub_ticket_lock);
	if (q->late) {
		ub_quota_drop(&q->ledger.tri.base.anon);
		ub_quota_drop(&q->ledger.tri.base.file);
		ub_quota_drop(&q->ledger.tri.active);
		ub_quota_drop(&q->ledger.active_anon);
	}
	q->releasing = false;
	q->released = true;
	spin_unlock(&ub_ticket_lock);
	wake_up_interruptible_poll(&t->notifications, EPOLLPRI);
}

static long ub_quota_retire(struct ub_ticket *t, unsigned int cmd, unsigned long arg)
{
	struct ub_quota *q = t->quota;
	bool release, ready;

	if (cmd != (q->quad ? UP_PRE_QUAD_RETIRE :
		    t->windows == UP_TRI_WINDOWS ? UP_PRE_TRI_RETIRE : UP_PRE_QUOTA_RETIRE))
		return -EOPNOTSUPP;
	spin_lock(&ub_ticket_lock);
	if (!t->committed) {
		spin_unlock(&ub_ticket_lock);
		return -EINVAL;
	}
	if (!t->retired) {
		t->retired = true;
		ub_advance(t);
	}
	release = ub_quota_detach(t);
	ready = q->released;
	spin_unlock(&ub_ticket_lock);
	if (release)
		ub_quota_release(t);
	else if (!ready)
		return -EAGAIN;
	return copy_to_user((void __user *)arg, &q->ledger,
			    q->quad ? sizeof(q->ledger) :
			    q->age ? sizeof(q->ledger.tri) : sizeof(q->ledger.tri.base)) ? -EFAULT : 0;
}

static bool ub_quota_valid(const u16 *anon, const u16 *file,
			   const struct ub_quota *q, unsigned int limit)
{
	unsigned int b;

	for (b = 0; b <= 512; b++) {
		unsigned int a = anon[b], f = file[b];

		if (!a && !f)
			continue;
		if ((!q->plan && (!a || !f)) || a > limit || f > limit ||
		    a + f > b || a + f < (q->flexible ? DIV_ROUND_UP(b, 2) : b))
			return false;
	}
	return true;
}

/* Called with the ticket lock held after checking the direct route. */
static bool ub_quota_take(struct ub_ticket *t, struct scan_control *sc,
			  unsigned long *nr, const unsigned long *caps)
{
	struct ub_quota *q = t->quota;
	struct up_quota_result *r = &q->ledger.tri.base;
	unsigned int b = nr[LRU_INACTIVE_ANON] + nr[LRU_INACTIVE_FILE];
	unsigned int a = q->anon[b], f = q->file[b];

	lockdep_assert_held(&ub_ticket_lock);
	if (!b && (!q->early || !q->age || !nr[LRU_ACTIVE_FILE] ||
		   !(sc->may_deactivate & DEACTIVATE_FILE)))
		return false;
	if (q->running || (b && !a && !f) || a > caps[0] || f > caps[1] ||
	    a > r->anon.queued || f > r->file.queued)
		return false;
	if (r->count == ARRAY_SIZE(r->rows)) {
		r->overflow = 1;
		return false;
	}
	if (q->age_anon && (sc->may_deactivate & DEACTIVATE_ANON)) {
		unsigned long before = nr[LRU_ACTIVE_ANON];

		if (before > 512 || q->age_anon[before] > q->ledger.active_anon.queued)
			return false;
	}
	if (q->age && (sc->may_deactivate & DEACTIVATE_FILE)) {
		unsigned long before = nr[LRU_ACTIVE_FILE];
		struct up_age_row *row = &q->ledger.tri.aging[r->count];

		if (before > 512 || q->age[before] > q->ledger.tri.active.queued)
			return false;
		row->before = before;
		row->assigned = q->age[before];
		nr[LRU_ACTIVE_FILE] = row->assigned;
	}
	if (q->age_anon && (sc->may_deactivate & DEACTIVATE_ANON)) {
		struct up_age_row *row = &q->ledger.aging_anon[r->count];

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
	return true;
}

static noinline unsigned long ub_quota_run(struct ub_ticket *t, struct lruvec *lv,
					   struct scan_control *sc, enum lru_list lru,
					   unsigned long n)
{
	struct up_quota_round *row = &t->quota->row;
	struct up_quota_result *r = &t->quota->ledger.tri.base;
	bool file = is_file_lru(lru);
	struct up_pre_stats *s = file ? &r->file : &r->anon;
	unsigned int offset = (file ? r->anon.selected : 0) + s->taken;
	unsigned int i, isolated = 0, pageout = 0;
	struct folio **pages = t->pages + offset;
	unsigned long got;

	if (WARN_ON_ONCE(!n || n > s->queued || n > SWAP_CLUSTER_MAX))
		return 0;
	got = shrink_inactive_list(n, lv, sc, lru, pages, &pageout);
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

/* The reserved ticket holds the pages through the block plug. */
static noinline void ub_quota_age(struct ub_ticket *t, struct lruvec *lv,
				  struct scan_control *sc, enum lru_list lru,
				  unsigned long n)
{
	struct up_quad_result *q = &t->quota->ledger;
	struct up_tri_result *r = &q->tri;
	bool file = is_file_lru(lru);
	struct up_age_row *row = file ? &r->aging[r->base.count] :
				       &q->aging_anon[r->base.count];
	struct up_pre_stats *active = file ? &r->active : &q->active_anon;
	unsigned int offset = r->base.anon.selected + r->base.file.selected +
			      (file ? 0 : r->active.selected) + active->taken;
	struct folio **pages = t->pages + offset;
	unsigned int i, isolated = 0, aged = 0;

	if (WARN_ON_ONCE(!n || n > active->queued || n > SWAP_CLUSTER_MAX ||
			 row->taken + n > row->assigned))
		return;
	shrink_active_list(n, lv, sc, lru, pages, &aged);
	for (i = 0; i < n; i++) {
		if (pages[i]) {
			folio_put(pages[i]);
			pages[i] = NULL;
		} else {
			isolated++;
		}
	}
	active->taken += n;
	active->direct += n;
	active->queued -= n;
	active->isolated += isolated;
	row->taken += n;
	row->isolated += isolated;
	row->aged += aged;
}

static void ub_quota_finish(struct ub_ticket *t)
{
	struct ub_quota *q = t->quota;
	struct up_quota_result *r = &q->ledger.tri.base;
	bool release;

	spin_lock(&ub_ticket_lock);
	r->rows[r->count++] = q->row;
	q->running = false;
	t->stats.queued = r->anon.queued + r->file.queued +
			  q->ledger.tri.active.queued + q->ledger.active_anon.queued;
	release = (q->closing || !r->anon.queued || !r->file.queued ||
		   (q->age && !q->ledger.tri.active.queued) ||
		   (q->age_anon && !q->ledger.active_anon.queued)) && ub_quota_detach(t);
	spin_unlock(&ub_ticket_lock);
	if (release)
		ub_quota_release(t);
	kref_put(&t->refs, ub_ticket_put);
}
