/* numa3 research guest only; explicitly triggered memcg reclaim, not allocation. */
#define UP_N 8
#define UP_MAX_OFFERS 64
static DEFINE_MUTEX(up_call);
static DEFINE_SPINLOCK(up_lock);
static DECLARE_WAIT_QUEUE_HEAD(up_wait);
static u64 up_seq;
static unsigned int up_nr;
static int up_reply = -1;
static bool up_pending;
static atomic_t up_open = ATOMIC_INIT(0);
static atomic64_t up_offer, up_honored, up_fallback, up_invalid, up_reclaimed;
static unsigned long up_picked_pfn;

static int up_attach(struct inode *inode, struct file *file)
{
	return atomic_cmpxchg(&up_open, 0, 1) ? -EBUSY : 0;
}

static int up_detach(struct inode *inode, struct file *file)
{
	atomic_set(&up_open, 0);
	wake_up(&up_wait);
	return 0;
}

static ssize_t up_request_read(struct file *file, char __user *out,
			      size_t len, loff_t *off)
{
	char buf[96];
	int n;
	spin_lock(&up_lock);
	n = scnprintf(buf, sizeof(buf), "%llu %u\n", up_seq,
		      up_pending ? up_nr : 0);
	spin_unlock(&up_lock);
	return simple_read_from_buffer(out, len, off, buf, n);
}

static ssize_t up_reply_write(struct file *file, const char __user *in,
			      size_t len, loff_t *off)
{
	char buf[64];
	u64 seq;
	unsigned int slot;
	int ret = 0;
	if (!len || len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, in, len))
		return -EFAULT;
	buf[len] = 0;
	if (sscanf(buf, "%llu %u", &seq, &slot) != 2)
		return -EINVAL;
	spin_lock(&up_lock);
	if (!up_pending || seq != up_seq || up_reply >= 0)
		ret = -ESTALE;
	else if (slot >= up_nr)
		ret = -EINVAL;
	else
		WRITE_ONCE(up_reply, slot);
	spin_unlock(&up_lock);
	if (ret) {
		atomic64_inc(&up_invalid);
		return ret;
	}
	wake_up(&up_wait);
	return len;
}

static ssize_t up_stats_read(struct file *file, char __user *out,
			    size_t len, loff_t *off)
{
	char buf[256];
	int n = scnprintf(buf, sizeof(buf),
		"offers=%lld honored=%lld fallback=%lld invalid=%lld reclaimed=%lld pfn=%lu\n",
		atomic64_read(&up_offer), atomic64_read(&up_honored),
		atomic64_read(&up_fallback), atomic64_read(&up_invalid),
		atomic64_read(&up_reclaimed), READ_ONCE(up_picked_pfn));
	return simple_read_from_buffer(out, len, off, buf, n);
}

static const struct file_operations up_request_fops = {
	.open = up_attach, .release = up_detach, .read = up_request_read, .llseek = default_llseek,
};
static const struct file_operations up_reply_fops = {
	.write = up_reply_write,
};
static const struct file_operations up_stats_fops = {
	.read = up_stats_read, .llseek = default_llseek,
};

static bool up_intercept(const struct scan_control *sc, struct lruvec *lruvec)
{
	/* Only the explicit test writer and its target leaf cgroup. */
	return sc->proactive && !root_reclaim((struct scan_control *)sc) &&
		sc->target_mem_cgroup == lruvec_memcg(lruvec) &&
		!strcmp(current->comm, "upager-test");
}

/* Called only with up_call held and without the LRU lock or a block plug. */
static int up_ask(struct scan_control *sc, unsigned int n)
{
 int reply;
	spin_lock(&up_lock);
	up_seq++;
	up_nr = n;
	up_pending = true;
	WRITE_ONCE(up_reply, -1);
	spin_unlock(&up_lock);
	sc->upager_offers++;
	atomic64_inc(&up_offer);
	/* No LRU lock held. Never entered from device or allocation reclaim. */
	wait_event_timeout(up_wait, READ_ONCE(up_reply) >= 0 ||
			   !atomic_read(&up_open), msecs_to_jiffies(30));
	spin_lock(&up_lock);
	reply = READ_ONCE(up_reply);
	up_pending = false;
	spin_unlock(&up_lock);

 return reply;
}

static bool up_classic_scope(struct lruvec *lv, struct scan_control *sc)
{
 return !lru_gen_enabled() && sc->proactive && !root_reclaim(sc) &&
        sc->target_mem_cgroup == lruvec_memcg(lv) && sc->may_swap &&
        sc->may_unmap && (sc->gfp_mask & __GFP_IO) &&
        !strcmp(current->comm, "upager-classic");
}

static unsigned long up_classic_reclaim(struct lruvec *lv, struct scan_control *sc)
{
 struct folio *f, *choices[UP_N], *selected = NULL;
 unsigned int n = 0, seen = 0, i;
 unsigned long reclaimed = 0, pfn = 0;
 int reply;

 if (sc->upager_offers >= UP_MAX_OFFERS || !atomic_read(&up_open) ||
     !mutex_trylock(&up_call)) {
  atomic64_inc(&up_fallback);
  return 0;
 }
 lru_add_drain();
 spin_lock_irq(&lv->lru_lock);
 list_for_each_entry_reverse(f, &lv->lists[LRU_INACTIVE_ANON], lru) {
  if (++seen > 64)
   break;
  if (up_classic_eligible(f, lv, sc, false, false) && folio_try_get(f)) {
   choices[n++] = f;
   if (n == UP_N)
    break;
  }
 }
 spin_unlock_irq(&lv->lru_lock);
 if (!n)
  goto out;
 reply = up_ask(sc, n);
 if (reply >= 0 && reply < n) {
  selected = choices[reply];
  pfn = folio_pfn(selected);
 }
 for (i = 0; i < n; i++)
  if (choices[i] != selected)
   folio_put(choices[i]);
 if (!selected)
  goto out;
 reclaimed = shrink_inactive_list(1, lv, sc, LRU_INACTIVE_ANON, &selected, NULL);
 if (selected) {
  folio_put(selected);
  goto out;
 }
 atomic64_inc(&up_honored);
 if (reclaimed) {
  WRITE_ONCE(up_picked_pfn, pfn);
  atomic64_add(reclaimed, &up_reclaimed);
 }
 mutex_unlock(&up_call);
 return reclaimed;
out:
 atomic64_inc(&up_fallback);
 mutex_unlock(&up_call);
 return 0;
}

static int up_choose(struct lruvec *lv, struct scan_control *sc, int swappiness,
		     int *type, struct list_head *dst)
{
	struct folio *choices[UP_N], *f;
	struct lru_gen_folio *lrugen = &lv->lrugen;
	unsigned int n = 0, checked = 0, zone, gen, i;
	unsigned long seq;
	int reply = -1, chosen = 0;

	if (!up_intercept(sc, lv))
		return 0;
	if (sc->upager_offers >= UP_MAX_OFFERS || !atomic_read(&up_open) ||
	    !mutex_trylock(&up_call)) {
		atomic64_inc(&up_fallback);
		return 0;
	}
	/* First milestone: 4 KiB anonymous folios within the candidate window. */
	*type = LRU_GEN_ANON;
	if (swappiness <= MIN_SWAPPINESS || !(sc->gfp_mask & __GFP_IO) || !sc->may_unmap)
		goto finish;

	spin_lock_irq(&lv->lru_lock);
	seq = lrugen->min_seq[*type];
	gen = lru_gen_from_seq(seq);
	if (get_nr_gens(lv, *type) > MIN_NR_GENS) {
		for (zone = 0; zone <= sc->reclaim_idx && n < UP_N && checked < 64; zone++) {
			list_for_each_entry_reverse(f, &lrugen->folios[gen][*type][zone], lru) {
				if (++checked > 64)
					break;
				if (folio_lru_gen(f) != gen || !folio_test_lru(f) ||
				    folio_nr_pages(f) != 1 || !folio_evictable(f) ||
				    folio_test_writeback(f) || folio_maybe_dma_pinned(f))
					continue;
				if (folio_try_get(f)) {
					choices[n++] = f;
					if (n == UP_N)
						break;
				}
			}
		}
	}
	spin_unlock_irq(&lv->lru_lock);
	if (!n)
		goto finish;

	reply = up_ask(sc, n);

	if (reply >= 0 && reply < n) {
		f = choices[reply];
		spin_lock_irq(&lv->lru_lock);
		if (lrugen->min_seq[*type] == seq && folio_lru_gen(f) == gen &&
		    folio_test_lru(f) && folio_memcg(f) == lruvec_memcg(lv) &&
		    folio_pgdat(f) == lruvec_pgdat(lv) && folio_evictable(f) &&
		    folio_zonenum(f) <= sc->reclaim_idx && folio_nr_pages(f) == 1 &&
		    !folio_test_writeback(f) && !folio_maybe_dma_pinned(f) &&
		    isolate_folio(lv, f, sc)) {
			list_add(&f->lru, dst);
			chosen = 1;
			count_memcg_events(lruvec_memcg(lv), PGSCAN_KSWAPD + reclaimer_offset(sc), 1);
			__count_vm_events(PGSCAN_ANON, 1);
			trace_mm_vmscan_lru_isolate(sc->reclaim_idx, sc->order,
				n, 1, 0, 1, LRU_INACTIVE_ANON);
		}
		spin_unlock_irq(&lv->lru_lock);
	}
	for (i = 0; i < n; i++)
		folio_put(choices[i]);
finish:
	if (chosen)
		atomic64_inc(&up_honored);
	else
		atomic64_inc(&up_fallback);
	mutex_unlock(&up_call);
	return chosen;
}

