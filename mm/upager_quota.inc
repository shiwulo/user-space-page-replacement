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
		ub_quota_drop(&q->result.anon);
		ub_quota_drop(&q->result.file);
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

	if (cmd != UP_PRE_QUOTA_RETIRE)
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
	return copy_to_user((void __user *)arg, &q->result, sizeof(q->result)) ? -EFAULT : 0;
}

static bool ub_quota_valid(const u16 *anon, const u16 *file, bool plan, unsigned int limit)
{
	unsigned int b;

	for (b = 0; b <= 512; b++) {
		unsigned int a = anon[b], f = file[b];

		if (!a && !f)
			continue;
		if ((!plan && (!a || !f)) || a + f != b || a > limit || f > limit)
			return false;
	}
	return true;
}

/* Called with the ticket lock held after checking the direct route. */
static bool ub_quota_take(struct ub_ticket *t, struct scan_control *sc,
			  unsigned long *nr, const unsigned long *caps)
{
	struct ub_quota *q = t->quota;
	struct up_quota_result *r = &q->result;
	unsigned int b = nr[LRU_INACTIVE_ANON] + nr[LRU_INACTIVE_FILE];
	unsigned int a = q->anon[b], f = q->file[b];

	lockdep_assert_held(&ub_ticket_lock);
	if (q->running || (!a && !f) || a > caps[0] || f > caps[1] ||
	    a > r->anon.queued || f > r->file.queued)
		return false;
	if (r->count == ARRAY_SIZE(r->rows)) {
		r->overflow = 1;
		return false;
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
	struct up_quota_result *r = &t->quota->result;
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

static void ub_quota_finish(struct ub_ticket *t)
{
	struct ub_quota *q = t->quota;
	struct up_quota_result *r = &q->result;
	bool release;

	spin_lock(&ub_ticket_lock);
	r->rows[r->count++] = q->row;
	q->running = false;
	t->stats.queued = r->anon.queued + r->file.queued;
	release = (q->closing || !r->anon.queued || !r->file.queued) && ub_quota_detach(t);
	spin_unlock(&ub_ticket_lock);
	if (release)
		ub_quota_release(t);
	kref_put(&t->refs, ub_ticket_put);
}
