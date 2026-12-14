// SPDX-License-Identifier: GPL-2.0
/* Opt-in debugfs experiment. No waits on allocation or pressure paths. */
static DEFINE_SPINLOCK(ub_lock);
static DECLARE_WAIT_QUEUE_HEAD(ub_queue);
static struct task_struct *ub_writer;
static unsigned int ub_mode;
static bool ub_reclaiming, ub_online, ub_pending, ub_answered;
static struct up_batch_offer ub_offer;
static u64 ub_mask[UP_BATCH_WORDS];
static ktime_t ub_until;
static struct {
	u64 requested, rounds, picked, isolated, reclaimed, wait_ns, rejected;
	u64 received, consumed, zero_progress, age_picks, aged;
	int result;
} ub_stats;
static DEFINE_MUTEX(ub_control);

static int ub_open(struct inode *inode, struct file *file)
{
	int ret = 0;

	/* A replacement daemon cannot inherit an in-flight writer's rounds. */
	spin_lock(&ub_lock);
	if (ub_online || ub_reclaiming)
		ret = -EBUSY;
	else
		ub_online = true;
	spin_unlock(&ub_lock);
	return ret;
}

static int ub_close(struct inode *inode, struct file *file)
{
	spin_lock(&ub_lock);
	ub_online = false;
	ub_mode = 0;
	ub_pending = false;
	spin_unlock(&ub_lock);
	wake_up_all(&ub_queue);
	return 0;
}

static __poll_t ub_poll(struct file *file, poll_table *wait)
{
	poll_wait(file, &ub_queue, wait);
	return READ_ONCE(ub_pending) ? EPOLLIN | EPOLLRDNORM : 0;
}

static ssize_t ub_read(struct file *file, char __user *buf, size_t n, loff_t *off)
{
	struct up_batch_offer offer;

	if (n < sizeof(offer))
		return -EMSGSIZE;
	spin_lock(&ub_lock);
	if (!ub_pending) {
		spin_unlock(&ub_lock);
		return -EAGAIN;
	}
	offer = ub_offer;
	spin_unlock(&ub_lock);
	return copy_to_user(buf, &offer, sizeof(offer)) ? -EFAULT : sizeof(offer);
}

static bool ub_valid_mask(const struct up_batch_reply *reply,
			  const struct up_batch_offer *offer)
{
	unsigned int i, count = 0;

	for (i = 0; i < UP_BATCH_WORDS; i++) {
		unsigned int base = i * 64;
		u64 bits = reply->mask[i];

		if (!bits)
			continue;
		if (base >= offer->count || fls64(bits) > offer->count - base)
			return false;
		count += hweight64(bits);
	}
	return count <= offer->limit;
}

static ssize_t ub_write(struct file *file, const char __user *buf, size_t n, loff_t *off)
{
	struct up_batch_reply reply;
	int rc = 0;

	if (n != sizeof(reply))
		rc = -EMSGSIZE;
	else if (copy_from_user(&reply, buf, n))
		rc = -EFAULT;
	spin_lock(&ub_lock);
	ub_stats.received++;
	if (rc)
		goto reject;
	if (!ub_pending || reply.seq != ub_offer.seq ||
	    !ktime_before(ktime_get(), ub_until))
		rc = -ESTALE;
	else if (!ub_valid_mask(&reply, &ub_offer))
		rc = -EINVAL;
	else {
		ub_stats.consumed++;
		memcpy(ub_mask, reply.mask, sizeof(ub_mask));
		ub_answered = true;
		ub_pending = false;
	}
reject:
	if (rc)
		ub_stats.rejected++;
	spin_unlock(&ub_lock);
	if (rc)
		return rc;
	wake_up_all(&ub_queue);
	return n;
}

static long ub_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	int rc = 0;

	if (cmd != UP_BATCH_AGE_FIRST && cmd != UP_BATCH_AGE_FOLLOW &&
	    cmd != UP_BATCH_INACTIVE)
		return -ENOTTY;
	spin_lock(&ub_lock);
	if (ub_reclaiming)
		rc = -EBUSY;
	else
		ub_mode = cmd == UP_BATCH_INACTIVE ? 0 : cmd;
	spin_unlock(&ub_lock);
	return rc;
}

static const struct file_operations ub_daemon_ops = {
	.unlocked_ioctl = ub_ioctl,
	.open = ub_open, .release = ub_close, .read = ub_read,
	.write = ub_write, .poll = ub_poll,
};

static int ub_register(struct inode *inode, struct file *file)
{
	if (!mutex_trylock(&ub_control))
		return -EBUSY;
	if (ub_writer) {
		mutex_unlock(&ub_control);
		return -EBUSY;
	}
	get_task_struct(current);
	WRITE_ONCE(ub_writer, current);
	mutex_unlock(&ub_control);
	return 0;
}

static int ub_unregister(struct inode *inode, struct file *file)
{
	struct task_struct *owner;

	mutex_lock(&ub_control);
	owner = ub_writer;
	WRITE_ONCE(ub_writer, NULL);
	mutex_unlock(&ub_control);
	put_task_struct(owner);
	return 0;
}

static ssize_t ub_report(struct file *file, char __user *buf, size_t n, loff_t *off)
{
	char tmp[384];
	int len;

	mutex_lock(&ub_control);
	spin_lock(&ub_lock);
	len = scnprintf(tmp, sizeof(tmp),
		"target=%llu rounds=%llu picked=%llu isolated=%llu reclaimed=%llu wait_ns=%llu rejected=%llu rc=%d received=%llu consumed=%llu stalled=%llu age_picks=%llu aged=%llu\n",
		ub_stats.requested, ub_stats.rounds, ub_stats.picked, ub_stats.isolated,
		ub_stats.reclaimed, ub_stats.wait_ns, ub_stats.rejected, ub_stats.result,
		ub_stats.received, ub_stats.consumed, ub_stats.zero_progress,
		ub_stats.age_picks, ub_stats.aged);
	spin_unlock(&ub_lock);
	mutex_unlock(&ub_control);
	return simple_read_from_buffer(buf, n, off, tmp, len);
}

static const struct file_operations ub_writer_ops = {
	.open = ub_register, .release = ub_unregister, .read = ub_report,
	.llseek = default_llseek,
};

#ifdef CONFIG_MEMCG
#define UB_BUDGET_NS 25000000ULL
static int ub_ask(struct up_batch_offer *offer, u64 *mask)
{
	DEFINE_WAIT(wait);
	ktime_t start;
	int rc;

	spin_lock(&ub_lock);
	if (!ub_online || ub_stats.wait_ns >= UB_BUDGET_NS ||
	    fatal_signal_pending(current) || ub_offer.seq == U64_MAX) {
		spin_unlock(&ub_lock);
		return -EAGAIN;
	}
	offer->seq = ub_offer.seq + 1;
	ub_offer = *offer;
	ub_answered = false;
	ub_pending = true;
	ub_stats.rounds++;
	start = ktime_get();
	ub_until = ktime_add_ns(start, UB_BUDGET_NS - ub_stats.wait_ns);
	spin_unlock(&ub_lock);
	wake_up_all(&ub_queue);
	for (;;) {
		prepare_to_wait(&ub_queue, &wait, TASK_KILLABLE);
		spin_lock(&ub_lock);
		if (!ub_pending || fatal_signal_pending(current) ||
		    !ktime_before(ktime_get(), ub_until))
			break;
		spin_unlock(&ub_lock);
		schedule_hrtimeout_range(&ub_until, 0, HRTIMER_MODE_ABS);
	}
	ub_stats.wait_ns += ktime_to_ns(ktime_sub(ktime_get(), start));
	ub_pending = false;
	rc = ub_answered ? 0 : -EAGAIN;
	if (ub_answered)
		memcpy(mask, ub_mask, sizeof(ub_mask));
	spin_unlock(&ub_lock);
	finish_wait(&ub_queue, &wait);
	return rc;
}

static u8 ub_folio_flags(struct folio *f, enum lru_list lru)
{
	return (is_active_lru(lru) ? UP_BATCH_ACTIVE : 0) |
	       (is_file_lru(lru) ? UP_BATCH_FILE : 0) |
	       (folio_test_referenced(f) ? UP_BATCH_REFERENCED : 0) |
	       (folio_test_dirty(f) ? UP_BATCH_DIRTY : 0) |
	       (!is_file_lru(lru) && folio_test_swapcache(f) &&
	        !folio_mapped(f) ?
	        UP_BATCH_UNMAPPED_SWAP : 0);
}

static void ub_snapshot(struct lruvec *lv, struct scan_control *sc, enum lru_list lru,
			struct up_batch_offer *offer, struct folio **choices,
			unsigned int slots)
{
	bool active = is_active_lru(lru);
	struct list_head *head = &lv->lists[lru];
	struct list_head *front, *back, *pos;
	struct folio *f;
	unsigned int seen = 0, i;
	unsigned int stop = offer->count + slots;

	lockdep_assert_held(&lv->lru_lock);
	/* Alternate ends, stopping before either cursor revisits a slot. */
	front = head->next;
	back = head->prev;
	while (front != head && seen < 2 * slots && offer->count < stop) {
		pos = seen++ & 1 ? front : back;
		if (front == back)
			front = head;
		else if (pos == front)
			front = front->next;
		else
			back = back->prev;
		f = list_entry(pos, struct folio, lru);
		if (!up_classic_eligible(f, lv, sc, is_file_lru(lru), active) || !folio_try_get(f))
			continue;
		i = offer->count++;
		choices[i] = f;
		offer->flags[i] = ub_folio_flags(f, lru);
	}
}

/* In follow mode only, transfer the active snapshot references to one
 * immediately adjacent RPC. Never reconstruct identity from a freed address.
 */
static int ub_round(struct lruvec *lv, struct scan_control *sc, unsigned long left,
		    struct folio **choices, enum lru_list lru, bool follow)
{
	struct up_batch_offer offer = {};
	bool active = is_active_lru(lru);
	bool mixed = *sc->proactive_swappiness == 100;
	struct folio *f;
	unsigned int i, count = 0, isolated = 0, anon = 0;
	unsigned long got;
	u64 mask[UP_BATCH_WORDS] = {};
	int rc;

	lru_add_drain();
	spin_lock_irq(&lv->lru_lock);
	if (mixed) {
		/* A single lock prevents a folio from entering both snapshots. */
		ub_snapshot(lv, sc, LRU_INACTIVE_ANON, &offer, choices, UP_BATCH_MAX / 2);
		ub_snapshot(lv, sc, LRU_INACTIVE_FILE, &offer, choices, UP_BATCH_MAX / 2);
	} else {
		ub_snapshot(lv, sc, lru, &offer, choices, UP_BATCH_MAX);
	}
	spin_unlock_irq(&lv->lru_lock);
	if (!offer.count)
		return -EAGAIN;
ask:
	offer.limit = min_t(unsigned long, left, min(offer.count, 256U));
	rc = ub_ask(&offer, mask);
	for (i = 0; i < offer.count; i++) {
		if (mask[i / 64] & BIT_ULL(i % 64)) {
			if (!(offer.flags[i] & UP_BATCH_FILE))
				anon++;
			choices[count++] = choices[i];
		} else
			folio_put(choices[i]);
	}
	if (!count)
		return rc ? rc : -EAGAIN;

	if (active) {
		unsigned int aged = 0;

		/* Mirror lru_deactivate() under the original lruvec lock.
		 * A demotion is never a reclaimed page or an isolation.
		 */
		ub_stats.age_picks += count;
		for (i = 0; i < count; i++) {
			if (!(i % 64)) {
				cond_resched();
				if (fatal_signal_pending(current)) {
					if (follow)
						i = 0;
					for (; i < count; i++)
						folio_put(choices[i]);
					ub_stats.aged += aged;
					return -EINTR;
				}
			}
			f = choices[i];
			spin_lock_irq(&lv->lru_lock);
			if (folio_ref_count(f) > 1 &&
			    up_classic_eligible(f, lv, sc, is_file_lru(lru), true) &&
			    folio_lru_gen(f) < 0 && folio_test_clear_lru(f)) {
				lruvec_del_folio(lv, f);
				folio_clear_active(f);
				folio_clear_referenced(f);
				lruvec_add_folio(lv, f);
				folio_set_lru(f);
				__count_vm_event(PGDEACTIVATE);
				count_memcg_events(lruvec_memcg(lv), PGDEACTIVATE, 1);
				aged++;
			}
			spin_unlock_irq(&lv->lru_lock);
			if (!follow)
				folio_put(f);
		}
		ub_stats.aged += aged;
		if (!follow)
			return aged ? 0 : -EAGAIN;

		/* Preserve ordinal identity or abandon the whole handoff. */
		lru = is_file_lru(lru) ? LRU_INACTIVE_FILE : LRU_INACTIVE_ANON;
		memset(&offer, 0, sizeof(offer));
		spin_lock_irq(&lv->lru_lock);
		for (i = 0; i < count && aged == count; i++) {
			f = choices[i];
			if (folio_ref_count(f) <= 1 ||
			    !up_classic_eligible(f, lv, sc, is_file_lru(lru), false))
				break;
			offer.flags[i] = UP_BATCH_FOLLOWED | ub_folio_flags(f, lru);
		}
		spin_unlock_irq(&lv->lru_lock);
		if (i != count) {
			for (i = 0; i < count; i++)
				folio_put(choices[i]);
			return -EAGAIN;
		}
		offer.count = count;
		count = 0;
		active = false;
		memset(mask, 0, sizeof(mask));
		goto ask;
	}

	ub_stats.picked += count;
	/* The daemon ranks the full window. Only the isolation bookkeeping
	 * is chunked, keeping the local bitmap and IRQ-off work bounded.
	 */
	for (i = 0; i < count; ) {
		unsigned int end = i + min(count - i, 64U);

		if (mixed) {
			lru = i < anon ? LRU_INACTIVE_ANON : LRU_INACTIVE_FILE;
			if (i < anon)
				end = min(end, anon);
			sc->may_writepage = i < anon;
			sc->may_swap = i < anon;
		}
		isolated = 0;
		got = shrink_inactive_list(end - i, lv, sc, lru,
					   &choices[i], NULL);
		for (; i < end; i++) {
			if (choices[i])
				folio_put(choices[i]);
			else
				isolated++;
		}
		ub_stats.isolated += isolated;
		if (isolated)
			ub_stats.reclaimed += got;
		if (fatal_signal_pending(current)) {
			for (; i < count; i++)
				folio_put(choices[i]);
			return -EINTR;
		}
		cond_resched();
	}
	return 0;
}

static int ub_reclaim(struct mem_cgroup *memcg, unsigned long target, int swappiness)
{
	struct scan_control sc = {
		.nr_to_reclaim = target, .target_mem_cgroup = memcg,
		.gfp_mask = GFP_HIGHUSER_MOVABLE, .priority = DEF_PRIORITY,
		.reclaim_idx = MAX_NR_ZONES - 1, .proactive_swappiness = &swappiness,
		.proactive = 1, .may_swap = !!swappiness, .may_unmap = 1,
		.may_writepage = !!swappiness, .no_demotion = 1,
	};
	struct lruvec *lv;
	struct folio **choices;
	unsigned int flags, mode, stalled = 0;
	int rc = -EAGAIN;

	mutex_lock(&ub_control);
	if (ub_writer != current || mem_cgroup_is_root(memcg) ||
	    lru_gen_enabled() ||
	    (swappiness && swappiness != 100 && swappiness != SWAPPINESS_ANON_ONLY) ||
	    num_node_state(N_MEMORY) != 1 || current->reclaim_state
#ifdef CONFIG_BLOCK
	    || current->plug
#endif
	    ) {
		mutex_unlock(&ub_control);
		return -EOPNOTSUPP;
	}
	choices = kcalloc(UP_BATCH_MAX, sizeof(*choices), GFP_NOWAIT);
	if (!choices) {
		mutex_unlock(&ub_control);
		return -ENOMEM;
	}
	spin_lock(&ub_lock);
	mode = ub_mode;
	if (swappiness == 100 && mode) {
		spin_unlock(&ub_lock);
		kfree(choices);
		mutex_unlock(&ub_control);
		return -EOPNOTSUPP;
	}
	ub_reclaiming = true;
	memset(&ub_stats, 0, sizeof(ub_stats));
	ub_stats.requested = target;
	spin_unlock(&ub_lock);

	lv = mem_cgroup_lruvec(memcg, NODE_DATA(first_node(node_states[N_MEMORY])));
	set_task_reclaim_state(current, &sc.reclaim_state);
	flags = memalloc_noreclaim_save();
	trace_mm_vmscan_memcg_reclaim_begin(0, sc.gfp_mask);
	if (mode) {
		rc = ub_round(lv, &sc, target, choices,
			      swappiness ? LRU_ACTIVE_ANON : LRU_ACTIVE_FILE,
			      mode == UP_BATCH_AGE_FOLLOW);
		if (mode == UP_BATCH_AGE_FOLLOW) {
			if (!rc && ub_stats.reclaimed < target)
				rc = -EAGAIN;
			goto finish;
		}
		if (rc)
			goto finish;
	}
	while (ub_stats.reclaimed < target && ub_stats.rounds < 1024) {
		u64 before = ub_stats.reclaimed;

		rc = ub_round(lv, &sc, target - before, choices,
			      swappiness ? LRU_INACTIVE_ANON : LRU_INACTIVE_FILE, false);
		if (rc)
			break;
		if (ub_stats.reclaimed == before) {
			ub_stats.zero_progress++;
			if (++stalled >= 32)
				break;
		} else {
			stalled = 0;
		}
		cond_resched();
	}
	if (ub_stats.reclaimed >= target)
		rc = 0;
	else if (!rc)
		rc = -EAGAIN;
finish:
	trace_mm_vmscan_memcg_reclaim_end(ub_stats.reclaimed);
	memalloc_noreclaim_restore(flags);
	set_task_reclaim_state(current, NULL);
	kfree(choices);
	ub_stats.result = rc;
	spin_lock(&ub_lock);
	ub_reclaiming = false;
	spin_unlock(&ub_lock);
	mutex_unlock(&ub_control);
	return rc;
}
#endif
