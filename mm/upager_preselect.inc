// SPDX-License-Identifier: GPL-2.0
/* Single-use file-page selection for the guest pressure experiment. */
struct ub_ticket {
	struct kref refs;
	struct delayed_work expiry;
	struct mem_cgroup *memcg;
	struct up_batch_offer offer;
	struct folio *pages[64];
	struct up_pre_stats stats;
	unsigned long deadline;
	bool committed, expired;
};

static DEFINE_SPINLOCK(ub_ticket_lock);
static struct ub_ticket *ub_live;
static u64 ub_serial;

static void ub_ticket_put(struct kref *ref)
{
	struct ub_ticket *t = container_of(ref, struct ub_ticket, refs);

	mem_cgroup_put(t->memcg);
	kfree(t);
}

/* Detach under the lock, then drop references outside it. */
static void ub_expire(struct work_struct *work)
{
	struct ub_ticket *t = container_of(to_delayed_work(work), struct ub_ticket, expiry);
	struct folio *drop[64];
	unsigned int i, n;

	spin_lock(&ub_ticket_lock);
	t->expired = true;
	n = t->stats.queued;
	t->stats.queued = 0;
	t->stats.dropped += n;
	memcpy(drop, t->pages, n * sizeof(*drop));
	spin_unlock(&ub_ticket_lock);
	for (i = 0; i < n; i++)
		folio_put(drop[i]);
}

static int ub_ticket_close(struct inode *inode, struct file *file)
{
	struct ub_ticket *t = file->private_data;

	spin_lock(&ub_ticket_lock);
	WRITE_ONCE(ub_live, NULL);
	spin_unlock(&ub_ticket_lock);
	cancel_delayed_work_sync(&t->expiry);
	ub_expire(&t->expiry.work);
	kref_put(&t->refs, ub_ticket_put);
	return 0;
}

static int ub_ticket_open(struct inode *inode, struct file *file)
{
	struct scan_control sc = { .reclaim_idx = MAX_NR_ZONES - 1 };
	struct ub_ticket *t;
	struct lruvec *lv;
	int rc = -EBUSY;

	if (lru_gen_enabled() || num_node_state(N_MEMORY) != 1 || !current->mm)
		return -EOPNOTSUPP;
	t = kzalloc(sizeof(*t), GFP_KERNEL);
	if (!t)
		return -ENOMEM;
	kref_init(&t->refs);
	INIT_DELAYED_WORK(&t->expiry, ub_expire);
	t->memcg = get_mem_cgroup_from_mm(current->mm);
	if (!t->memcg || mem_cgroup_is_root(t->memcg)) {
		rc = -EOPNOTSUPP;
		goto out;
	}
	spin_lock(&ub_ticket_lock);
	if (ub_live || ub_serial == U64_MAX) {
		spin_unlock(&ub_ticket_lock);
		goto out;
	}
	t->offer.seq = ++ub_serial;
	WRITE_ONCE(ub_live, t);
	spin_unlock(&ub_ticket_lock);
	file->private_data = t;
	lv = mem_cgroup_lruvec(t->memcg, NODE_DATA(first_node(node_states[N_MEMORY])));
	lru_add_drain();
	spin_lock_irq(&lv->lru_lock);
	ub_snapshot(lv, &sc, LRU_INACTIVE_FILE, &t->offer, t->pages, ARRAY_SIZE(t->pages));
	spin_unlock_irq(&lv->lru_lock);
	if (!t->offer.count) {
		ub_ticket_close(inode, file);
		return -EAGAIN;
	}
	t->offer.limit = min(t->offer.count, 32U);
	t->stats.queued = t->offer.count;
	t->deadline = jiffies + 2 * HZ;
	schedule_delayed_work(&t->expiry, 2 * HZ);
	return 0;
out:
	kref_put(&t->refs, ub_ticket_put);
	return rc;
}

static ssize_t ub_ticket_read(struct file *file, char __user *buf, size_t n, loff_t *off)
{
	struct ub_ticket *t = file->private_data;

	return simple_read_from_buffer(buf, n, off, &t->offer, sizeof(t->offer));
}

static ssize_t ub_ticket_write(struct file *file, const char __user *buf, size_t n,
			       loff_t *off)
{
	struct ub_ticket *t = file->private_data;
	struct up_batch_reply r;
	struct folio *drop[64];
	unsigned int i, d = 0, keep = 0;

	if (n != sizeof(r))
		return -EMSGSIZE;
	if (copy_from_user(&r, buf, n))
		return -EFAULT;
	if (!ub_valid_mask(&r, &t->offer))
		return -EINVAL;
	spin_lock(&ub_ticket_lock);
	if (t->committed || t->expired || time_after_eq(jiffies, t->deadline) ||
	    r.seq != t->offer.seq) {
		spin_unlock(&ub_ticket_lock);
		return -ESTALE;
	}
	for (i = 0; i < t->offer.count; i++) {
		if (r.mask[0] & BIT_ULL(i))
			t->pages[keep++] = t->pages[i];
		else
			drop[d++] = t->pages[i];
	}
	t->stats.selected = keep;
	t->stats.queued = keep;
	t->committed = true;
	spin_unlock(&ub_ticket_lock);
	for (i = 0; i < d; i++)
		folio_put(drop[i]);
	return n;
}

static long ub_ticket_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ub_ticket *t = file->private_data;
	struct up_pre_stats stats;

	if (cmd != UP_PRE_STATS)
		return -ENOTTY;
	spin_lock(&ub_ticket_lock);
	stats = t->stats;
	spin_unlock(&ub_ticket_lock);
	return copy_to_user((void __user *)arg, &stats, sizeof(stats)) ? -EFAULT : 0;
}

static const struct file_operations ub_ticket_ops = {
	.open = ub_ticket_open, .release = ub_ticket_close,
	.read = ub_ticket_read, .write = ub_ticket_write,
	.unlocked_ioctl = ub_ticket_ioctl,
};

/* Never ask userspace from reclaim. Fall through if unavailable. */
static noinline bool ub_consume(struct lruvec *lv, struct scan_control *sc,
			       unsigned long nr_to_scan, unsigned long *reclaimed)
{
	struct folio *picks[32];
	struct ub_ticket *t;
	unsigned int n, i, isolated = 0;
	unsigned long got;

	if (!nr_to_scan || sc->proactive || !READ_ONCE(ub_live) ||
	    !spin_trylock(&ub_ticket_lock))
		return false;
	t = ub_live;
	if (!t || !t->committed || t->memcg != lruvec_memcg(lv) ||
	    lru_gen_enabled() || !cgroup_reclaim(sc) || current_is_kswapd() ||
	    sc->target_mem_cgroup != t->memcg)
		goto skip;
	if (!t->stats.queued || time_after_eq(jiffies, t->deadline)) {
		t->stats.fallback++;
		goto skip;
	}
	kref_get(&t->refs);
	n = min_t(unsigned long, nr_to_scan, t->stats.queued);
	t->stats.queued -= n;
	t->stats.taken += n;
	memcpy(picks, t->pages + t->stats.queued, n * sizeof(*picks));
	spin_unlock(&ub_ticket_lock);

	got = shrink_inactive_list(n, lv, sc, LRU_INACTIVE_FILE, picks);
	for (i = 0; i < n; i++) {
		if (picks[i])
			folio_put(picks[i]);
		else
			isolated++;
	}
	if (!isolated)
		got = 0;
	spin_lock(&ub_ticket_lock);
	t->stats.isolated += isolated;
	t->stats.reclaimed += got;
	if (current_is_kswapd())
		t->stats.kswapd += n;
	else
		t->stats.direct += n;
	spin_unlock(&ub_ticket_lock);
	kref_put(&t->refs, ub_ticket_put);
	*reclaimed = got;
	return true;
skip:
	spin_unlock(&ub_ticket_lock);
	return false;
}
