// SPDX-License-Identifier: GPL-2.0
#include <linux/file.h>
#include <linux/hash.h>
#include <linux/memory_hotplug.h>
#include <linux/anon_inodes.h>

/* The second FIFO grows in the already consumed prefix of pages[]. */
struct ub_chain {
	DECLARE_BITMAP(allowed, UP_BG_WINDOWS * 256);
	struct up_pre_stats second;
	unsigned int authorized, head, unused, expired_at_retire;
	bool aging;
};

struct ub_reuse {
	struct up_reuse_info info;
	struct up_reuse_audit *audit;
	struct up_order_misses *misses;
	struct up_retry_stamps *stamps;
	struct up_retry_pairs *pairs;
	const u16 *order;
	const u16 *partner;
	bool mapped;
	bool ordered;
	struct ub_capture cap;
	struct folio *held[UP_REUSE_MAX];
	swp_entry_t entries[UP_REUSE_MAX];
	u16 origin[UP_REUSE_MAX];
};

struct ub_quota {
	struct ub_reuse *reuse;
	struct up_follow_info *follow;
	const u64 *follow_allow;
	unsigned int initial_file, node_pages;
	struct up_batch_reply *table;
	const u16 *anon, *file, *age, *age_anon, *alt_file;
	const struct up_direct_choice *choice;
	union {
		struct up_tail_result result;
		struct up_proactive_result pro;
	};
	bool proactive;
	struct up_quota_round row, *more;
	struct up_direct_extra *extra;
	struct up_scope_times *times;
	struct ub_capture *file_cap;
	struct up_file_paths paths;
	struct ub_file_refs refs;
	struct up_bg_stop stop;
	bool paired, file_only, trim, alternate, deep, extended, tail, quad, flexible, early, plan, running, closing, releasing, released, late;
};

/* Bounded selection for the guest pressure experiment. */
enum ub_scope { UB_UNSCOPED, UB_PROACTIVE_SCOPE, UB_DIRECT_SCOPE };

struct ub_try_meter {
	struct rcu_head rcu;
	unsigned long key;
	atomic64_t passes, tails, anon, file, active, active_anon;
};

struct ub_ticket {
	struct kref refs;
	struct ub_chain *chain;
	struct ub_quota *quota;
	struct up_pre_transfer transfer;
	bool from_chain, mixed;
	struct up_pre_mix mix;
	wait_queue_head_t notifications;
	struct delayed_work expiry;
	struct mem_cgroup *memcg;
	unsigned int windows, head, index_readers;
	int nid;
	bool explicit_node, direct_try, secondary, single_try, pooled;
	struct up_direct_tries tries;
	struct ub_try_meter *meter;
	enum ub_scope scope;
	enum lru_list lru;
	struct up_batch_offer *offer;
	struct folio **pages;
	unsigned int capacity;
	struct up_pre_stats stats;
	unsigned long deadline;
	bool writing, committed, expired, background, retired, counted;
	u32 unused, expired_at_retire, pageout, aged;
};

static bool ub_complete(const struct ub_ticket *t)
{
	const struct ub_chain *c = t->chain;

	if (t->quota)
		return t->quota->released;
	return t->stats.taken == t->stats.direct + t->stats.kswapd &&
	       (!c || c->second.taken == c->second.direct);
}

/* Registration and control always take both in this order. The second
 * direct ticket can reserve and finish under its own lock. Either lock
 * stabilizes registry pointers and the lane assigned at commit.
 */
static DEFINE_SPINLOCK(ub_ticket_lock);
static DEFINE_SPINLOCK(ub_peer_lock);

static void ub_registry_lock(void)
{
	spin_lock(&ub_ticket_lock);
	spin_lock(&ub_peer_lock);
}

static bool ub_registry_trylock(void)
{
	if (!spin_trylock(&ub_ticket_lock))
		return false;
	if (spin_trylock(&ub_peer_lock))
		return true;
	spin_unlock(&ub_ticket_lock);
	return false;
}

static void ub_registry_unlock(void)
{
	spin_unlock(&ub_peer_lock);
	spin_unlock(&ub_ticket_lock);
}

static spinlock_t *ub_lane(const struct ub_ticket *t)
{
	return t->secondary ? &ub_peer_lock : &ub_ticket_lock;
}

static DEFINE_MUTEX(ub_build_lock);
static struct ub_ticket *ub_live, *ub_next, *ub_peer;
static unsigned int ub_count;

/* The two live tickets can name distinct lruvecs. These keys are hints
 * only, never dereferenced. A stale match can only buy extra trylocks.
 * Lookup rechecks the lane before reading mutable ticket state.
 */
/* Bit zero disables the extra attempts for this target. */
#define UB_TRY_ONCE 1UL
static unsigned long ub_try_keys[2];

static spinlock_t *ub_route_lock(struct lruvec *lv)
{
	BUILD_BUG_ON(__alignof__(struct lruvec) < 2);
	return (READ_ONCE(ub_try_keys[1]) & ~UB_TRY_ONCE) == (unsigned long)lv ? &ub_peer_lock : &ub_ticket_lock;
}

static struct ub_try_meter __rcu *ub_meters[2];

/* Account against the matching target at exhaustion. The hint at the
 * start of the attempts may belong to an earlier generation. No ticket
 * pointer, folio or memcg reference is borrowed from the RCU object.
 */
static void ub_try_exhausted(spinlock_t *lock, struct lruvec *lv,
			     struct scan_control *sc, const unsigned long *nr)
{
	struct ub_try_meter *m;

	rcu_read_lock();
	m = rcu_dereference(ub_meters[lock == &ub_peer_lock]);
	if (!m || m->key != (unsigned long)lv)
		goto out;
	if (!nr) {
		atomic64_inc(&m->tails);
		goto out;
	}
	atomic64_inc(&m->passes);
	atomic64_add(nr[LRU_INACTIVE_ANON], &m->anon);
	atomic64_add(nr[LRU_INACTIVE_FILE], &m->file);
	if (sc->may_deactivate & DEACTIVATE_FILE)
		atomic64_add(nr[LRU_ACTIVE_FILE], &m->active);
	if (sc->may_deactivate & DEACTIVATE_ANON)
		atomic64_add(nr[LRU_ACTIVE_ANON], &m->active_anon);
out:
	rcu_read_unlock();
}

static void ub_try_hint(struct ub_ticket *t, bool enable)
{
	unsigned int slot;
	unsigned long key = 0;

	/* Scoped proactive tickets route on the same two lruvec hints.
	 * They never request daemon retries or own a direct miss meter.
	 * An uncommitted close must not clear a live sibling's key.
	 */
	if (!t->committed || (!t->direct_try && t->scope != UB_PROACTIVE_SCOPE))
		return;
	if (enable) {
		lockdep_assert_held(&ub_ticket_lock);
		lockdep_assert_held(&ub_peer_lock);
		t->secondary = !!ub_try_keys[0];
		key = (unsigned long)mem_cgroup_lruvec(t->memcg, NODE_DATA(t->nid));
		if (t->direct_try)
			t->meter->key = key;
		if (!t->direct_try || t->single_try)
			key |= UB_TRY_ONCE;
	}
	lockdep_assert_held(ub_lane(t));
	slot = t->secondary;
	rcu_assign_pointer(ub_meters[slot], enable ? t->meter : NULL);
	WRITE_ONCE(ub_try_keys[slot], key);
}

static atomic64_t ub_file_busy = ATOMIC64_INIT(0);

/* Explicit node tickets with compatible routes may share the global two-ticket limit.
 * Unlike a standby, the peer is immediately selectable. Detached tickets
 * still occupy capacity until their final put.
 */
static bool ub_can_bind(struct ub_ticket *parent, struct mem_cgroup *target,
			int nid, enum ub_scope scope, bool pooled)
{
	lockdep_assert_held(&ub_ticket_lock);
	lockdep_assert_held(&ub_peer_lock);
	if (ub_peer || ub_next)
		return false;
	if (parent || nid == NUMA_NO_NODE || !ub_count)
		return ub_live == parent && ub_count == !!parent;
	if (ub_count != 1 || !ub_live || !ub_live->explicit_node || ub_live->scope != scope)
		return false;
	if (scope) {
		/* Only two direct pools can span sibling groups AND nodes.
		 * Their hints and reservation locks are keyed by lruvec.
		 */
		if (ub_live->nid != nid &&
		    !(scope == UB_DIRECT_SCOPE && pooled && ub_live->pooled))
			return false;
		return ub_live->memcg != target &&
		       ub_live->memcg->css.parent == target->css.parent;
	}
	return ub_live->memcg == target && ub_live->nid != nid;
}

static struct ub_ticket *ub_for_node(struct lruvec *lv, spinlock_t *lock)
{
	struct ub_ticket *t;

	lockdep_assert_held(lock);
	t = ub_peer && ub_peer->nid == lruvec_pgdat(lv)->node_id &&
	    ub_peer->memcg == lruvec_memcg(lv) ? ub_peer : ub_live;
	/* A lockless hint can change while trying to reserve. */
	return t && ub_lane(t) == lock ? t : NULL;
}

static void ub_advance(struct ub_ticket *t)
{
	lockdep_assert_held(&ub_ticket_lock);
	lockdep_assert_held(&ub_peer_lock);
	if (ub_live == t) {
		WRITE_ONCE(ub_live, ub_peer ? ub_peer : ub_next);
		ub_peer = NULL;
		ub_next = NULL;
	} else if (ub_peer == t) {
		ub_peer = NULL;
	} else if (ub_next == t) {
		ub_next = NULL;
	}
}

static u64 ub_serial;

/* Under ub_ticket_lock. The second queue stops appending once the
 * last active batch has completed. Only queued pages must be excluded.
 */
static bool ub_cache_ready(const struct ub_ticket *t)
{
	const struct ub_chain *c = t->chain;

	lockdep_assert_held(&ub_ticket_lock);
	return c && t->lru == LRU_ACTIVE_ANON && t == ub_live && !ub_next && ub_count == 1 &&
	       t->committed && !t->retired && !t->expired && time_before(jiffies, t->deadline) &&
	       !t->stats.queued && !c->aging && c->second.taken >= 768 &&
	       c->second.queued && t->pageout;
}

static void ub_ticket_put(struct kref *ref)
{
	struct ub_ticket *t = container_of(ref, struct ub_ticket, refs);
	struct ub_ticket *parent = NULL;

	/* Count even closed tickets while reclaim still holds references. */
	if (t->counted) {
		ub_registry_lock();
		ub_count--;
		/* A discarded standby frees its slot at the last put. */
		if (t->from_chain && ub_live && ub_cache_ready(ub_live)) {
			parent = ub_live;
			kref_get(&parent->refs);
		}
		ub_registry_unlock();
	}
	mem_cgroup_put(t->memcg);
	if (t->quota) {
		kvfree(t->quota->reuse);
		kfree(t->quota->follow);
		kfree(t->quota->file_cap);
		kfree(t->quota->times);
		kfree(t->quota->more);
		kfree(t->quota->extra);
		kvfree(t->quota->table);
		kfree(t->quota);
	}
	if (t->meter)
		kfree_rcu(t->meter, rcu);
	kfree(t->chain);
	kvfree(t->offer);
	kvfree(t->pages);
	kfree(t);
	if (parent) {
		wake_up_interruptible_poll(&parent->notifications, EPOLLIN | EPOLLRDNORM);
		kref_put(&parent->refs, ub_ticket_put);
	}
}

/* No borrowed ticket or task pointer on the lockless refusal path. Only
 * the pinned task can complete its sample. A new begin resets the CPU.
 */
struct ub_writer_probe {
	struct up_writer_burst data;
	bool retry, direct, burst;
	u64 birth;
	pid_t owner;
};

static DEFINE_PER_CPU(struct ub_writer_probe, ub_writer_probes);

static bool ub_writer_owner(struct ub_writer_probe *p)
{
	return p->owner == current->pid && p->birth == current->start_boottime;
}

static long ub_writer_window(unsigned int cmd, unsigned long arg)
{
	struct ub_writer_probe *p;
	struct up_writer_burst out;

	if (current->nr_cpus_allowed != 1)
		return -EINVAL;
	p = get_cpu_ptr(&ub_writer_probes);
	if (cmd == UP_PRE_DIRECT_BURST_BEGIN || cmd == UP_PRE_DIRECT_RETRY_BEGIN ||
	    cmd == UP_PRE_DIRECT_BUSY_BEGIN || cmd == UP_PRE_BUSY_BEGIN || cmd == UP_PRE_RETRY_BEGIN) {
		memset(p, 0, sizeof(*p));
		p->owner = current->pid;
		p->birth = current->start_boottime;
		p->burst = cmd == UP_PRE_DIRECT_BURST_BEGIN;
		p->retry = p->burst || cmd == UP_PRE_RETRY_BEGIN || cmd == UP_PRE_DIRECT_RETRY_BEGIN;
		p->direct = p->burst || cmd == UP_PRE_DIRECT_BUSY_BEGIN || cmd == UP_PRE_DIRECT_RETRY_BEGIN;
		p->data.base.busy.pid = task_pid_vnr(current);
		p->data.base.busy.cpu = smp_processor_id();
		put_cpu_ptr(&ub_writer_probes);
		return 0;
	}
	if (!ub_writer_owner(p) || p->burst != (cmd == UP_PRE_DIRECT_BURST_END) ||
	    p->direct != (p->burst || cmd == UP_PRE_DIRECT_BUSY_END || cmd == UP_PRE_DIRECT_RETRY_END) ||
	    p->retry != (p->burst || cmd == UP_PRE_RETRY_END || cmd == UP_PRE_DIRECT_RETRY_END)) {
		put_cpu_ptr(&ub_writer_probes);
		return -ESTALE;
	}
	out = p->data;
	p->owner = 0;
	put_cpu_ptr(&ub_writer_probes);
	if (cmd == UP_PRE_BUSY_END || cmd == UP_PRE_DIRECT_BUSY_END)
		return copy_to_user((void __user *)arg, &out.base.busy, sizeof(out.base.busy)) ? -EFAULT : 0;
	if (cmd == UP_PRE_DIRECT_BURST_END)
		return copy_to_user((void __user *)arg, &out, sizeof(out)) ? -EFAULT : 0;
	return copy_to_user((void __user *)arg, &out.base, sizeof(out.base)) ? -EFAULT : 0;
}

static bool ub_retry_reservation(spinlock_t *lock, struct lruvec *lv, struct scan_control *sc, const unsigned long *nr)
{
	struct ub_writer_probe *p;
	struct up_writer_busy *s;

	if (current_is_kswapd() || (!sc->proactive && !sc->target_mem_cgroup))
		return false;
	p = get_cpu_ptr(&ub_writer_probes);
	/* A busy-only writer observes the daemon policy without replacing it. */
	if ((!ub_writer_owner(p) || !p->retry || !p->direct) && !sc->proactive &&
	    sc->target_mem_cgroup == lruvec_memcg(lv)) {
		unsigned long key = READ_ONCE(ub_try_keys[lock == &ub_peer_lock]);
		unsigned int i, tries = key & UB_TRY_ONCE ? 0 : 4;

		if ((key & ~UB_TRY_ONCE) != (unsigned long)lv)
			goto observe;
		for (i = 0; i < tries; i++) {
			cpu_relax();
			if (spin_trylock(lock)) {
				struct ub_ticket *t = ub_for_node(lv, lock);

				put_cpu_ptr(&ub_writer_probes);
				/* A hint can outlive its ticket. Never transfer a retry
				 * to an uncommitted or non-participating replacement.
				 */
				if (!t || !t->committed || !t->direct_try || t->single_try || t->retired ||
				    t->expired || time_after_eq(jiffies, t->deadline) ||
				    t->memcg != sc->target_mem_cgroup ||
				    t->nid != lruvec_pgdat(lv)->node_id || t->quota->closing) {
					spin_unlock(lock);
					return false;
				}
				if (nr)
					t->tries.scan[i]++;
				else
					t->tries.tail[i]++;
				return true;
			}
		}
		ub_try_exhausted(lock, lv, sc, nr);
	}
observe:
	if (ub_writer_owner(p) && p->direct == !sc->proactive) {
		if (p->retry) {
			unsigned int i, limit = p->burst ? ARRAY_SIZE(p->data.acquired) : 1;

			p->data.base.last_ns = ktime_get_ns();
			if (!p->data.base.first_ns)
				p->data.base.first_ns = p->data.base.last_ns;
			if (nr)
				p->data.base.passes++;
			else
				p->data.base.tails++;
			/* Do not retain ticket state from the failed attempt. */
			for (i = 0; i < limit; i++) {
				if (i)
					cpu_relax();
				if (spin_trylock(lock)) {
					if (p->burst)
						p->data.acquired[i]++;
					put_cpu_ptr(&ub_writer_probes);
					return true;
				}
			}
		}
		s = &p->data.base.busy;
		s->end_ns = ktime_get_ns();
		if (!s->start_ns)
			s->start_ns = s->end_ns;
		if (nr) {
			s->passes++;
			s->anon += nr[LRU_INACTIVE_ANON];
			s->file += nr[LRU_INACTIVE_FILE];
			if (sc->may_deactivate & DEACTIVATE_FILE)
				s->active += nr[LRU_ACTIVE_FILE];
			if (sc->may_deactivate & DEACTIVATE_ANON)
				s->active_anon += nr[LRU_ACTIVE_ANON];
		} else {
			s->tails++;
		}
	}
	put_cpu_ptr(&ub_writer_probes);
	return false;
}

#include "upager_quota.inc"

/* Detach under the lock, then drop references outside it. */
static void ub_expire(struct work_struct *work)
{
	struct ub_ticket *t = container_of(to_delayed_work(work), struct ub_ticket, expiry);
	unsigned int i, n, start, second = 0, off = 0;

	ub_registry_lock();
	t->expired = true;
	if (t->quota && t->committed) {
		bool release = ub_quota_detach(t);

		ub_registry_unlock();
		if (release)
			ub_quota_release(t);
		return;
	}
	if (t->chain) {
		struct ub_chain *c = t->chain;

		off = c->head;
		second = c->second.queued;
		c->head += second;
		c->second.queued = 0;
		c->second.dropped += second;
	}
	start = t->head;
	n = t->stats.queued;
	t->head += n;
	WRITE_ONCE(t->stats.queued, 0);
	t->stats.dropped += n;
	ub_registry_unlock();
	wake_up_interruptible_poll(&t->notifications, EPOLLPRI);
	for (i = 0; i < second; i++)
		folio_put(t->pages[off + i]);
	for (i = 0; i < n; i++)
		folio_put(t->pages[start + i]);
}

static int ub_ticket_close(struct inode *inode, struct file *file)
{
	struct ub_ticket *t = file->private_data;

	if (!t)
		return 0;
	ub_registry_lock();
	ub_advance(t);
	ub_registry_unlock();
	cancel_delayed_work_sync(&t->expiry);
	ub_expire(&t->expiry.work);
	kref_put(&t->refs, ub_ticket_put);
	return 0;
}

static int ub_pre_snapshot(struct file *file, unsigned int windows, bool background,
		     struct mem_cgroup *target, struct ub_ticket *parent,
		       unsigned long *exclude, enum lru_list lru, bool chain, bool quad, int nid, enum ub_scope scope,
		     bool mapped_only)
{
	struct scan_control sc = { .reclaim_idx = MAX_NR_ZONES - 1 };
	struct ub_ticket *t;
	struct lruvec *lv;
	struct folio *f;
	struct list_head *head, *pos;
	bool paired = target && (windows == UP_PAIR_WINDOWS || windows == UP_LONG_WINDOWS);
	bool span = target && windows == UP_SPAN_WINDOWS;
	bool flex = windows == UP_FLEX_WINDOWS;
	unsigned int base = 0, start = 0;
	bool from_head, explicit_node = nid != NUMA_NO_NODE;
	unsigned int seen = 0, i, count = 0;
	unsigned int limit = windows == 1 ? 64 : windows * UP_BATCH_MAX;
	unsigned int scan_limit = limit * 2 + (parent ? parent->stats.selected : 0);
	int rc = -EBUSY;

	if (lru_gen_enabled() || !current->mm)
		return -EOPNOTSUPP;
	if (nid == NUMA_NO_NODE) {
		if (num_node_state(N_MEMORY) != 1)
			return -EOPNOTSUPP;
		nid = first_node(node_states[N_MEMORY]);
	} else if (!node_state(nid, N_MEMORY)) {
		return -ENODEV;
	}
	t = kzalloc(sizeof(*t), GFP_KERNEL);
	if (!t)
		return -ENOMEM;
	kref_init(&t->refs);
	init_waitqueue_head(&t->notifications);
	INIT_DELAYED_WORK(&t->expiry, ub_expire);
	if (chain) {
		t->chain = kzalloc(sizeof(*t->chain), GFP_KERNEL);
		if (!t->chain) {
			rc = -ENOMEM;
			goto out;
		}
	}
	if (target && (quad || paired || span || windows == UP_FILE_WINDOWS || windows == 2 || windows == UP_WIDE_WINDOWS || windows == UP_TRI_WINDOWS)) {
		t->quota = kzalloc(sizeof(*t->quota), GFP_KERNEL);
		if (!t->quota) {
			rc = -ENOMEM;
			goto out;
		}
	}
	if (quad)
		t->quota->quad = true;
	if (t->quota && (span || windows == UP_FILE_WINDOWS))
		t->quota->file_only = true;
	if (paired)
		t->quota->paired = true;
	t->capacity = limit;
	t->offer = kvcalloc(windows, sizeof(*t->offer), GFP_KERNEL);
	t->pages = kvcalloc(limit, sizeof(*t->pages), GFP_KERNEL);
	if (!t->offer || !t->pages) {
		rc = -ENOMEM;
		goto out;
	}
	if (target) {
		if (!css_tryget_online(&target->css)) {
			rc = -ENODEV;
			goto out;
		}
		t->memcg = target;
	} else {
		t->memcg = get_mem_cgroup_from_mm(current->mm);
	}
	if (!t->memcg || mem_cgroup_is_root(t->memcg)) {
		rc = -EOPNOTSUPP;
		goto out;
	}
	if (!is_file_lru(lru) && mem_cgroup_get_nr_swap_pages(t->memcg) <= 0) {
		rc = -ENOSPC;
		goto out;
	}
	/* Joint bindings can use asymmetric inactive lists. */
	t->mixed = target && windows == 1;
	t->lru = lru;
	t->windows = windows;
	t->background = background;
	t->nid = nid;
	t->explicit_node = explicit_node;
	t->scope = scope;
	t->pooled = mapped_only; /* Immutable before registry publication. */
	lv = mem_cgroup_lruvec(t->memcg, NODE_DATA(nid));
	lru_add_drain();
	spin_lock_irq(&lv->lru_lock);
	if (flex)
		limit = UP_FLEX_ANON_WINDOWS * UP_BATCH_MAX;
	else if (paired)
		limit = (windows - UP_SPAN_WINDOWS) * UP_BATCH_MAX;
	else if (t->mixed || (t->quota && !t->quota->file_only))
		limit /= quad ? 4 : windows == UP_TRI_WINDOWS ? 3 : 2;
next_class:
	if (flex)
		scan_limit = 2 * (limit - start);
	/* Native anon rebalancing starts at the tail and runs after
	 * the reserved scan. Offer the opposite end for this class.
	 */
	head = &lv->lists[lru];
	from_head = quad && lru == LRU_ACTIVE_ANON;
	for (pos = from_head ? head->next : head->prev; pos != head;
	     pos = from_head ? pos->next : pos->prev) {
		struct up_batch_offer *q;

		f = list_entry(pos, struct folio, lru);
		if (++seen > scan_limit || count == limit)
			break;
		if (exclude && test_bit(hash_ptr(f, 16), exclude))
			continue;
		/* A pooled offer is resolved against live PTEs. Skip unmapped
		 * folios here, but still verify each mapping during lookup.
		 */
		if (mapped_only && !folio_mapped(f))
			continue;
		if (!up_classic_eligible(f, lv, &sc, is_file_lru(lru), is_active_lru(lru)) ||
		    (!is_file_lru(lru) && !folio_test_swapbacked(f)) ||
		    !folio_try_get(f))
			continue;
		q = &t->offer[base + (count - start) / UP_BATCH_MAX];
		q->flags[q->count++] = ub_folio_flags(f, lru);
		t->pages[count++] = f;
	}
	/* Keep snapshot references dense for expiry and cancellation.
	 * Only the offer array includes padding between class boundaries.
	 */
	if (flex) {
		if (count == start) {
			spin_unlock_irq(&lv->lru_lock);
			rc = -EAGAIN;
			goto out;
		}
		if (lru != LRU_ACTIVE_ANON) {
			base += lru == LRU_INACTIVE_ANON ? UP_FLEX_ANON_WINDOWS : UP_FLEX_CLASS_WINDOWS;
			lru = lru == LRU_INACTIVE_ANON ? LRU_INACTIVE_FILE :
			      lru == LRU_INACTIVE_FILE ? LRU_ACTIVE_FILE : LRU_ACTIVE_ANON;
			start = count;
			limit = count + UP_FLEX_CLASS_WINDOWS * UP_BATCH_MAX;
			seen = 0;
			goto next_class;
		}
	} else if ((t->mixed || t->quota) && lru == LRU_INACTIVE_ANON && count == limit) {
		lru = LRU_INACTIVE_FILE;
		limit = paired ? t->capacity : limit * 2;
		seen = 0;
		goto next_class;
	}
	if ((quad || windows == UP_TRI_WINDOWS) && lru == LRU_INACTIVE_FILE && count == limit) {
		lru = LRU_ACTIVE_FILE;
		limit += limit / 2;
		seen = 0;
		goto next_class;
	}
	if (quad && lru == LRU_ACTIVE_FILE && count == limit) {
		lru = LRU_ACTIVE_ANON;
		limit = t->capacity;
		seen = 0;
		goto next_class;
	}
	spin_unlock_irq(&lv->lru_lock);
	if (!count || ((paired || span) ? count <= t->capacity - UP_BATCH_MAX :
		       !flex && (t->mixed || t->quota) && count != t->capacity)) {
		rc = -EAGAIN;
		goto out;
	}
	ub_registry_lock();
	if (css_is_dying(&t->memcg->css)) {
		ub_registry_unlock();
		rc = -ENODEV;
		goto out;
	}
	if (!ub_can_bind(parent, target, explicit_node ? nid : NUMA_NO_NODE, scope, mapped_only) ||
	    (parent && (parent->chain || parent->background) &&
	     (parent->retired || parent->expired || time_after_eq(jiffies, parent->deadline))) ||
	    ub_serial > U64_MAX - windows) {
		ub_registry_unlock();
		goto out;
	}
	for (i = 0; i < windows; i++) {
		t->offer[i].seq = ++ub_serial;
		t->offer[i].limit = min(t->offer[i].count, t->quota ? 384U : windows == 1 ? 32U : 256U);
	}
	t->stats.queued = count;
	t->deadline = jiffies + 2 * HZ;
	file->private_data = t;
	t->counted = true;
	t->from_chain = parent && parent->chain;
	ub_count++;
	if (parent)
		ub_next = t;
	else if (ub_live)
		ub_peer = t;
	else
		WRITE_ONCE(ub_live, t);
	ub_registry_unlock();
	schedule_delayed_work(&t->expiry, 2 * HZ);
	return 0;
out:
	while (count)
		folio_put(t->pages[--count]);
	kref_put(&t->refs, ub_ticket_put);
	return rc;
}

static int ub_create(struct file *file, unsigned int windows, bool background,
		     struct mem_cgroup *target, struct ub_ticket *parent, enum lru_list lru, bool chain, bool quad, int nid, enum ub_scope scope,
		     bool mapped_only)
{
	unsigned long *exclude = NULL;
	unsigned int i, first = 0, end = 0;
	int rc = -EBUSY;

	if (!mutex_trylock(&ub_build_lock))
		return -EBUSY;
	ub_registry_lock();
	if (!ub_can_bind(parent, target, nid, scope, mapped_only) ||
	    (parent && (!parent->committed || parent->retired || parent->background != background ||
	     (background && (parent->expired || time_after_eq(jiffies, parent->deadline))) ||
	     (parent->chain && (lru != LRU_INACTIVE_ANON || !ub_cache_ready(parent)))))) {
		ub_registry_unlock();
		goto out;
	}
	if (parent) {
		if (parent->chain) {
			first = parent->chain->head;
			end = parent->chain->second.selected;
		} else {
			end = parent->stats.selected;
		}
	}
	ub_registry_unlock();
	if (parent) {
		/* The ioctl holds the parent file. Snapshot bounds under lock,
		 * then hash stable addresses without dereferencing. Consumption
		 * may advance while building. Collisions skip extra candidates.
		 */
		exclude = kvcalloc(BITS_TO_LONGS(BIT(16)), sizeof(*exclude), GFP_KERNEL);
		if (!exclude) {
			rc = -ENOMEM;
			goto out;
		}
		for (i = first; i < end; i++)
			__set_bit(hash_ptr(parent->pages[i], 16), exclude);
	}
	rc = ub_pre_snapshot(file, windows, background, target, parent, exclude, lru, chain, quad, nid, scope, mapped_only);
out:
	kvfree(exclude);
	mutex_unlock(&ub_build_lock);
	return rc;
}

static int ub_ticket_open(struct inode *inode, struct file *file)
{
	return ub_create(file, 1, false, NULL, NULL, LRU_INACTIVE_FILE, false, false, NUMA_NO_NODE, UB_UNSCOPED, false);
}

static int ub_bulk_open(struct inode *inode, struct file *file)
{
	return ub_create(file, UP_PRE_WINDOWS, false, NULL, NULL, LRU_INACTIVE_FILE, false, false, NUMA_NO_NODE, UB_UNSCOPED, false);
}

static int ub_background_open(struct inode *inode, struct file *file)
{
	return ub_create(file, UP_BG_WINDOWS, true, NULL, NULL, LRU_INACTIVE_FILE, false, false, NUMA_NO_NODE, UB_UNSCOPED, false);
}

static ssize_t ub_ticket_read(struct file *file, char __user *buf, size_t n, loff_t *off)
{
	struct ub_ticket *t = file->private_data;

	return simple_read_from_buffer(buf, n, off, t->offer, t->windows * sizeof(t->offer[0]));
}

static noinline bool ub_partner_valid(const u16 *partner)
{
	DECLARE_BITMAP(seen, UP_REUSE_MAX / 2);
	unsigned int i;

	bitmap_zero(seen, UP_REUSE_MAX / 2);
	for (i = 0; i < UP_REUSE_MAX / 2; i++) {
		unsigned int j = partner[i] - UP_REUSE_MAX / 2;

		if (j >= UP_REUSE_MAX / 2 || test_bit(j, seen))
			return false;
		__set_bit(j, seen);
	}
	return true;
}

static noinline bool ub_order_valid(const u16 *order)
{
	DECLARE_BITMAP(seen, UP_ORDER_SLOTS);
	unsigned int i;

	bitmap_zero(seen, UP_ORDER_SLOTS);
	for (i = 0; i < UP_ORDER_SLOTS; i++) {
		if (order[i] >= UP_ORDER_SLOTS || test_bit(order[i], seen))
			return false;
		__set_bit(order[i], seen);
	}
	return true;
}

/* Stable two-pass compaction over immutable offers. Never dereference
 * a folio here; expiry can put the snapshot until the commit check.
 */
static unsigned int ub_flex_compact(const struct ub_ticket *t,
				    const struct up_bg_flex_reply *r,
				    struct folio **picks, unsigned int *counts)
{
	unsigned int pass, i, j, keep = 0;

	for (pass = 0; pass < 2; pass++) {
		unsigned int src = 0;

		for (i = 0; i < (pass ? UP_FLEX_WINDOWS : UP_FLEX_ANON_WINDOWS); i++) {
			unsigned int kind = i < UP_FLEX_ANON_WINDOWS ? 0 :
					    1 + (i - UP_FLEX_ANON_WINDOWS) / UP_FLEX_CLASS_WINDOWS;

			for (j = 0; j < t->offer[i].count; j++, src++) {
				u64 bit = BIT_ULL(j % 64);
				bool front = !kind && (r->first[i][j / 64] & bit);

				if (front == !pass && (r->masks[i].mask[j / 64] & bit)) {
					picks[keep++] = t->pages[src];
					counts[kind]++;
				}
			}
		}
	}
	return keep;
}

static ssize_t ub_ticket_write(struct file *file, const char __user *buf, size_t n,
			       loff_t *off)
{
	struct ub_ticket *t = file->private_data;
	struct up_batch_reply *r;
	struct folio **picks, **source;
	unsigned int i, j, keep = 0;
	int rc = -ESTALE;

	DECLARE_BITMAP(allowed, UP_BG_WINDOWS * 256);
	unsigned int authorized = 0, first = 0, src = 0;
	unsigned int counts[4] = {};
	bool empty_table = false, release = false, bad_allow = false;
	bool paired = t->quota && t->quota->paired;
	bool ordered = paired && t->quota->reuse && t->quota->reuse->ordered;
	bool mapped = ordered && t->quota->reuse->mapped;
	const u16 *order = NULL, *partner = NULL;
	bool file_only = t->quota && t->quota->file_only;
	bool span = file_only && t->windows == UP_SPAN_WINDOWS;
	bool wide = t->quota && t->windows == UP_WIDE_WINDOWS;
	bool quad = t->quota && t->quota->quad;
	bool compact = quad && t->windows == UP_COMPACT_WINDOWS;
	bool deep = quad && t->quota->deep;
	bool six = deep && t->windows == UP_BG_SIX_WINDOWS;
	bool flex = deep && t->windows == UP_FLEX_WINDOWS;
	const u64 *follow_allow = NULL;
	unsigned int node_pages = 0;
	const u16 *alt_file = NULL;
	bool extended = quad && t->quota->extended;
	bool promote = t->pooled && n == sizeof(struct up_direct_promote);
	bool choice = promote || (t->pooled && n == sizeof(struct up_direct_choice));
	unsigned int picks_per_window = deep || file_only ? 448 : 384;
	unsigned int max_budget = paired || deep || file_only ? 2048 : extended ? 1024 : 512;
	bool tri = t->quota && t->windows == UP_TRI_WINDOWS;
	unsigned int per_class = flex ? UP_FLEX_CLASS_WINDOWS :
		paired ? t->windows - UP_SPAN_WINDOWS : t->windows / (quad ? 4 : tri ? 3 : 2);
	/* Sparse queues can be smaller than a table entry. Actual remaining
	 * capacity is checked before each reservation in ub_quota_take().
	 */
	unsigned int table_limit = flex ? max_budget :
		(file_only ? t->windows : per_class) * picks_per_window;
	const u16 *anon = NULL, *file_budget = NULL, *age = NULL, *age_anon = NULL;

	if (n != (mapped ? sizeof(struct up_bg_map_reply) :
		  ordered ? sizeof(struct up_bg_order_reply) :
		  paired && t->quota->reuse ? sizeof(struct up_bg_reuse_reply) :
		  paired && t->windows == UP_LONG_WINDOWS ? sizeof(struct up_bg_long_reply) :
		  paired ? sizeof(struct up_bg_pair_reply) :
		  span ? sizeof(struct up_bg_span_reply) :
		  file_only ? sizeof(struct up_bg_file_reply) :
		  compact ? sizeof(struct up_bg_compact_reply) :
		  flex ? sizeof(struct up_bg_flex_reply) :
		  six && t->quota->follow ? sizeof(struct up_bg_follow_reply) :
		  six ? sizeof(struct up_bg_six_reply) :
		  deep && t->quota->alternate ? sizeof(struct up_bg_alt_reply) :
		  deep ? sizeof(struct up_bg_deep_reply) :
		  extended ? sizeof(struct up_bg_wide_reply) :
		  promote ? sizeof(struct up_direct_promote) :
		  choice ? sizeof(struct up_direct_choice) :
		  t->quota && t->quota->extra ? sizeof(struct up_direct_reply) :
		  quad ? sizeof(struct up_quad_reply) : tri ? sizeof(struct up_tri_reply) :
		  wide ? sizeof(struct up_wide_reply) : t->quota ? sizeof(struct up_quota_reply) :
		  sizeof(r[0]) * t->windows * (t->chain ? 2 : 1)))
		return -EMSGSIZE;
	r = ordered ? vmemdup_user(buf, n) : memdup_user(buf, n);
	if (IS_ERR(r))
		return PTR_ERR(r);
	if (t->chain)
		bitmap_zero(allowed, UP_BG_WINDOWS * 256);
	picks = kvmalloc_array(t->capacity, sizeof(*picks), GFP_KERNEL);
	if (!picks) {
		kvfree(r);
		return -ENOMEM;
	}
	for (i = 0; i < t->windows; i++)
		if (r[i].seq != t->offer[i].seq)
			goto free;
	for (i = 0; i < t->windows; i++) {
		if (t->chain) {
			struct up_batch_reply *second = &r[t->windows + i];

			if (second->seq != r[i].seq)
				goto free;
			for (j = 0; j < UP_BATCH_WORDS; j++)
				if (second->mask[j] & ~r[i].mask[j]) {
					goto invalid;
				}
		}
		if (!ub_valid_mask(&r[i], &t->offer[i])) {
			goto invalid;
		}
	}
	/* Compaction concatenates classes. Preserve every queue boundary,
	 * including the two active queues, before taking any references away.
	 */
	if (t->pooled) {
		for (i = 0; i < t->windows; i += per_class) {
			unsigned int count = 0;

			for (j = i; j < i + per_class; j++)
				for (unsigned int k = 0; k < UP_BATCH_WORDS; k++)
					count += hweight64(r[j].mask[k]);
			if (count != per_class * picks_per_window)
				goto invalid;
		}
	}
	if (t->quota) {
		if (paired && t->windows == UP_LONG_WINDOWS) {
			struct up_bg_long_reply *bg = (void *)r;

			if (t->quota->reuse) {
				struct up_bg_reuse_reply *req = (void *)r;
				unsigned int bits = 0;

				for (i = 0; i < UP_LONG_ANON_WINDOWS; i++)
					for (j = 0; j < UP_BATCH_WORDS; j++) {
						if (r[i].mask[j] != U64_MAX)
							goto invalid;
						bits += hweight64(req->allow[i][j]);
					}
				if (bits > UP_REUSE_MAX)
					goto invalid;
				if (ordered) {
					order = ((struct up_bg_order_reply *)r)->order;
					if (mapped) {
						partner = ((struct up_bg_map_reply *)r)->partner;
						if (!ub_partner_valid(partner))
							goto invalid;
					}
					if (!ub_order_valid(order))
						goto invalid;
				}
			}

			if (memchr_inv(bg->reserved, 0, sizeof(bg->reserved)))
				goto invalid;
			anon = bg->anon;
			file_budget = bg->file;
		} else if (paired) {
			struct up_bg_pair_reply *bg = (void *)r;

			if (memchr_inv(bg->reserved, 0, sizeof(bg->reserved)))
				goto invalid;
			anon = bg->anon;
			file_budget = bg->file;
		} else if (span) {
			struct up_bg_span_reply *bg = (void *)r;

			if (memchr_inv(bg->reserved, 0, sizeof(bg->reserved)))
				goto invalid;
			file_budget = bg->file;
		} else if (file_only) {
			struct up_bg_file_reply *bg = (void *)r;

			if (memchr_inv(bg->reserved, 0, sizeof(bg->reserved)))
				goto invalid;
			file_budget = bg->file;
		} else if (compact) {
			struct up_bg_compact_reply *bg = (void *)r;

			if (t->quota->trim && memchr_inv(bg->anon, 0, sizeof(bg->anon)))
				goto invalid;
			anon = bg->anon;
			file_budget = bg->file;
			age = bg->age;
			age_anon = bg->age_anon;
		} else if (flex) {
			const struct up_bg_flex_reply *bg = (const void *)r;

			if (bg->reserved_node || bg->node_pages > SWAP_CLUSTER_MAX ||
			    memchr_inv(bg->reserved, 0, sizeof(bg->reserved)) ||
			    memchr_inv(bg->alt_file, 0, sizeof(bg->alt_file)))
				goto invalid;
			for (i = 0; i < UP_FLEX_ANON_WINDOWS; i++)
				for (j = 0; j < UP_BATCH_WORDS; j++)
					if (bg->first[i][j] & ~bg->masks[i].mask[j])
						goto invalid;
			anon = bg->anon;
			file_budget = bg->file;
			age = bg->age;
			age_anon = bg->age_anon;
			follow_allow = bg->allow;
			node_pages = bg->node_pages;
		} else if (six) {
			struct up_bg_six_reply *bg = (void *)r;

			if (t->quota->follow) {
				const struct up_bg_follow_reply *req = (const void *)r;

				follow_allow = req->allow;
				node_pages = req->node_pages;
				if (req->reserved || req->node_pages > SWAP_CLUSTER_MAX)
					goto invalid;
			}

			if (memchr_inv(bg->reserved, 0, sizeof(bg->reserved)))
				goto invalid;
			anon = bg->anon;
			file_budget = bg->file;
			age = bg->age;
			age_anon = bg->age_anon;
			alt_file = bg->alt_file;
		} else if (deep) {
			struct up_bg_deep_reply *bg = (struct up_bg_deep_reply *)r;

			anon = bg->anon;
			file_budget = bg->file;
			if (t->quota->alternate) {
				struct up_bg_alt_reply *alt = (void *)r;

				if (memchr_inv(alt->reserved, 0, sizeof(alt->reserved)))
					goto invalid;
				alt_file = alt->alt_file;
			}
			age = bg->age;
			age_anon = bg->age_anon;
		} else if (extended) {
			struct up_bg_wide_reply *bg = (struct up_bg_wide_reply *)r;

			anon = bg->anon;
			file_budget = bg->file;
			age = bg->age;
			age_anon = bg->age_anon;
		} else if (quad) {
			struct up_quad_reply *r4 = (struct up_quad_reply *)r;

			if (t->quota->extra) {
				const struct up_direct_reply *d = (const void *)r;

				if (!d->tail_pages || d->tail_pages > SWAP_CLUSTER_MAX ||
				    memchr_inv(d->reserved, 0, sizeof(d->reserved)))
					goto invalid;
			}
			anon = r4->anon;
			file_budget = r4->file;
			age = r4->age;
			age_anon = r4->age_anon;
		} else if (tri) {
			struct up_tri_reply *r3 = (struct up_tri_reply *)r;

			anon = r3->anon;
			file_budget = r3->file;
			age = r3->age;
		} else if (wide) {
			struct up_wide_reply *w = (struct up_wide_reply *)r;

			anon = w->anon;
			file_budget = w->file;
		} else {
			struct up_quota_reply *q = (struct up_quota_reply *)r;

			anon = q->anon;
			file_budget = q->file;
		}
		for (i = 0; alt_file && i <= max_budget; i++) {
			unsigned int f = alt_file[i];

			if (f && (f >= file_budget[i] || f > i ||
				  i - f > per_class * picks_per_window))
				goto invalid;
		}
		for (i = 0; age && i <= max_budget; i++)
			if (age[i] > i || age[i] < DIV_ROUND_UP(i, 2) ||
			    (deep && max(age[i], age_anon[i]) > table_limit) ||
			    (age_anon && (age_anon[i] > i || age_anon[i] < DIV_ROUND_UP(i, 2))))
				goto invalid;
		if (!ub_quota_valid(anon, file_budget, t->quota, table_limit))
			goto invalid;
		if (promote) {
			const struct up_direct_promote *p = (const void *)r;

			if (p->action != UP_FILE_PROMOTE || p->reserved || lru_gen_enabled() ||
			    !t->quota->file_cap)
				goto invalid;
		}
		if (choice) {
			const struct up_direct_choice *c = (const void *)r;

			if (c->reserved || !ub_quota_valid(c->prefer_anon, c->prefer_file,
							   t->quota, per_class * picks_per_window))
				goto invalid;
		}
		empty_table = (!anon || !memchr_inv(anon, 0, (max_budget + 1) * sizeof(*anon))) &&
			      !memchr_inv(file_budget, 0, (max_budget + 1) * sizeof(*file_budget));
	}
	if (t->mixed && (hweight64(r->mask[0]) != 32 ||
			 !lower_32_bits(r->mask[0]) || !upper_32_bits(r->mask[0])))
		goto invalid;
	/* Only one writer may compact the immutable offer array. Expiry
	 * can release the folios but cannot free the array while this file
	 * is held. Never dereference a pointer until commit succeeds.
	 */
	ub_registry_lock();
	if (t->writing || t->committed || t->expired || time_after_eq(jiffies, t->deadline) ||
	    css_is_dying(&t->memcg->css))
		goto fail;
	/* Never publish while offset lookups still hold folio references. */
	if (t->index_readers) {
		rc = -EAGAIN;
		goto fail;
	}
	t->writing = true;
	source = t->pages;
	ub_registry_unlock();
	if (flex) {
		keep = ub_flex_compact(t, (const void *)r, picks, counts);
		first = counts[0];
		for (i = counts[2]; i < UP_FOLLOW_WORDS * 64; i++)
			if (follow_allow[i / 64] & BIT_ULL(i % 64)) {
				bad_allow = true;
				break;
			}
	} else {
		for (i = 0; i < t->windows; i++) {
			for (j = 0; j < t->offer[i].count; j++) {
				unsigned int slot = i * UP_BATCH_MAX + j;
				struct folio *f = source[order && slot < UP_ORDER_SLOTS ? order[slot] : slot];

				if (r[i].mask[j / 64] & BIT_ULL(j % 64)) {
					if (t->chain && (r[t->windows + i].mask[j / 64] & BIT_ULL(j % 64))) {
						__set_bit(keep, allowed);
						authorized++;
					}
					picks[keep++] = f;
					if (!file_only && i < per_class)
						first++;
				}
			}
		}
	}
	ub_registry_lock();
	t->writing = false;
	/* Each mask has already been bounded by its individual limit. */
	if (t->quota && (flex ? (bad_allow || !first || !counts[1] || !counts[2] || !counts[3]) :
	    paired ? (!first || first == keep) : span ? !keep :
	    (!file_only && first != per_class * picks_per_window) ||
	    keep != t->windows * picks_per_window)) {
		rc = -EINVAL;
		goto fail;
	}
	if (t->committed || t->expired || time_after_eq(jiffies, t->deadline) ||
	    css_is_dying(&t->memcg->css))
		goto fail;
	if (t->from_chain && t == ub_next && ub_live && ub_live->chain)
		t->transfer.parent_queued = ub_live->chain->second.queued;
	t->pages = picks;
	if (t->chain) {
		bitmap_copy(t->chain->allowed, allowed, UP_BG_WINDOWS * 256);
		t->chain->authorized = authorized;
	}
	if (t->mixed) {
		t->mix.anon.selected = hweight32(lower_32_bits(r->mask[0]));
		t->mix.file.selected = keep - t->mix.anon.selected;
		t->mix.anon.queued = t->mix.anon.selected;
		t->mix.file.queued = t->mix.file.selected;
	}
	if (t->quota) {
		struct up_quota_result *result = &t->quota->result.quad.tri.base;

		t->quota->table = r;
		if (promote)
			t->quota->refs.promote = true;
		if (choice)
			t->quota->choice = (const void *)r;
		if (ordered) {
			t->quota->reuse->order = order;
			t->quota->reuse->partner = partner;
		}
		t->quota->anon = anon;
		t->quota->file = file_budget;
		t->quota->alt_file = alt_file;
		result->anon.selected = result->anon.queued = first;
		result->file.selected = result->file.queued = flex ? counts[1] :
			paired ? keep - first : file_only ? keep : first;
		t->quota->initial_file = result->file.selected;
		t->quota->follow_allow = follow_allow;
		t->quota->node_pages = node_pages;
		if (quad) {
			struct up_pre_stats *aa = &t->quota->result.quad.active_anon;

			t->quota->age_anon = age_anon;
			aa->selected = aa->queued = flex ? counts[3] : first;
		}
		if (tri || quad) {
			struct up_pre_stats *active = &t->quota->result.quad.tri.active;

			t->quota->age = age;
			active->selected = active->queued = flex ? counts[2] : first;
		}
	}
	t->stats.selected = keep;
	WRITE_ONCE(t->stats.queued, keep);
	t->committed = true;
	ub_try_hint(t, true);
	if (empty_table)
		release = ub_quota_detach(t);
	ub_registry_unlock();
	if (release)
		ub_quota_release(t);
	if (!keep)
		wake_up_interruptible_poll(&t->notifications, EPOLLPRI);
	for (i = 0; i < t->windows; i++)
		for (j = 0; j < t->offer[i].count; j++, src++)
			if (!(r[i].mask[j / 64] & BIT_ULL(j % 64)))
				folio_put(source[src]);
	kvfree(source);
	if (!t->quota)
		kvfree(r);
	return n;

invalid:
	ub_registry_lock();
	if (!t->committed && !t->expired && time_before(jiffies, t->deadline) &&
	    !css_is_dying(&t->memcg->css))
		rc = -EINVAL;
fail:
	ub_registry_unlock();
free:
	kvfree(picks);
	kvfree(r);
	return rc;
}

#include "upager_region.inc"

/* Only resolve offsets against a readable mapping supplied by the caller.
 * No folio addresses or global page identifiers leave the kernel.
 */
static long ub_indices(struct ub_ticket *t, void __user *arg, unsigned int cmd)
{
	struct up_pre_indices *out;
	struct folio *refs[64];
	struct file *file;
	unsigned int i, n, base;
	long rc = -ESTALE;

	out = kzalloc(sizeof(*out), GFP_KERNEL);
	if (!out)
		return -ENOMEM;
	if (copy_from_user(out, arg, offsetof(struct up_pre_indices, count))) {
		rc = -EFAULT;
		goto free;
	}
	/* Keep inactive and active file offsets on separate commands. */
	if (cmd == UP_PRE_FILE_YOUNG) {
		if (out->window < 4 || out->window >= 12) {
			rc = -EOPNOTSUPP;
			goto free;
		}
	} else if (cmd == UP_PRE_REGION_INDICES || cmd == UP_PRE_REGION_YOUNG) {
		if (out->window >= 4 && out->window < 12) {
			rc = -EOPNOTSUPP;
			goto free;
		}
	} else if (t->quota && t->quota->file_cap) {
		unsigned int first = cmd == UP_PRE_ACTIVE_INDICES ? 8 : 4;

		if (out->window < first || out->window >= first + 4) {
			rc = -EOPNOTSUPP;
			goto free;
		}
	}
	/* Mixed ordered tickets expose only the six file windows. */
	if (t->quota && t->quota->paired && out->window < UP_LONG_ANON_WINDOWS) {
		rc = -EOPNOTSUPP;
		goto free;
	}
	if (out->window >= t->windows || out->start >= t->offer[out->window].count) {
		rc = -EINVAL;
		goto free;
	}
	if (out->seq != t->offer[out->window].seq)
		goto free;
	file = fget(out->fd);
	if (!file) {
		rc = -EBADF;
		goto free;
	}
	if (!(file->f_mode & FMODE_READ) || !file->f_mapping ||
	    ((cmd == UP_PRE_REGION_INDICES || cmd == UP_PRE_REGION_YOUNG ||
	      cmd == UP_PRE_FILE_YOUNG) && file->f_op != &ub_region_ops)) {
		rc = -EACCES;
		goto put;
	}
	n = min_t(unsigned int, ARRAY_SIZE(refs), t->offer[out->window].count - out->start);
	base = out->window * UP_BATCH_MAX + out->start;
	ub_registry_lock();
	if (t->committed || t->expired || time_after_eq(jiffies, t->deadline)) {
		ub_registry_unlock();
		goto put;
	}
	if (t->writing || t->index_readers == UINT_MAX) {
		ub_registry_unlock();
		rc = -EAGAIN;
		goto put;
	}
	t->index_readers++;
	for (i = 0; i < n; i++) {
		refs[i] = t->pages[base + i];
		folio_get(refs[i]);
	}
	ub_registry_unlock();
	if (cmd == UP_PRE_REGION_INDICES || cmd == UP_PRE_REGION_YOUNG || cmd == UP_PRE_FILE_YOUNG) {
		rc = ub_region_offsets(file, refs, n, out->index, cmd != UP_PRE_REGION_INDICES,
				       cmd == UP_PRE_FILE_YOUNG);
		goto drop;
	}
	for (i = 0; i < n; i++) {
		struct folio *f = refs[i];

		if (!folio_trylock(f)) {
			rc = -EAGAIN;
			break;
		}
		if (folio_mapping(f) != file->f_mapping) {
			folio_unlock(f);
			rc = -EXDEV;
			break;
		}
		out->index[i] = f->index;
		folio_unlock(f);
	}
	if (i == n)
		rc = 0;
drop:
	for (i = 0; i < n; i++)
		folio_put(refs[i]);
	ub_registry_lock();
	t->index_readers--;
	if (!rc && (t->committed || t->expired || time_after_eq(jiffies, t->deadline)))
		rc = -ESTALE;
	ub_registry_unlock();
	out->count = n;
	if (!rc && copy_to_user(arg, out, sizeof(*out)))
		rc = -EFAULT;
put:
	fput(file);
free:
	kfree(out);
	return rc;
}

static long ub_successor(struct file *file, unsigned int cmd);

static long ub_ticket_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ub_ticket *t = file->private_data;
	struct up_pre_stats stats;
	bool notify = false, complete;

	if (cmd == UP_PRE_DIRECT_LANE || cmd == UP_PRE_PROACTIVE_LANE) {
		unsigned int lane;

		if (cmd == UP_PRE_DIRECT_LANE ? !t->direct_try : t->scope != UB_PROACTIVE_SCOPE)
			return -EOPNOTSUPP;
		ub_registry_lock();
		lane = t->committed ? t->secondary : 2;
		ub_registry_unlock();
		if (lane > 1)
			return -EAGAIN;
		return put_user(lane, (u32 __user *)arg);
	}
	if (cmd == UP_PRE_DIRECT_MISSES) {
		struct ub_try_meter *m = t->meter;
		struct up_direct_misses out;

		if (!m)
			return -EOPNOTSUPP;
		ub_registry_lock();
		complete = t->retired && t->quota->released;
		ub_registry_unlock();
		if (!complete)
			return -EAGAIN;
		/* Only this retired-fd query waits for pre-detach samplers. */
		synchronize_rcu();
		out.passes = atomic64_read(&m->passes);
		out.tails = atomic64_read(&m->tails);
		out.anon = atomic64_read(&m->anon);
		out.file = atomic64_read(&m->file);
		out.active = atomic64_read(&m->active);
		out.active_anon = atomic64_read(&m->active_anon);
		return copy_to_user((void __user *)arg, &out, sizeof(out)) ? -EFAULT : 0;
	}
	if (cmd == UP_PRE_DIRECT_TRIES) {
		if (!t->direct_try)
			return -EOPNOTSUPP;
		ub_registry_lock();
		complete = t->retired && t->quota->released;
		ub_registry_unlock();
		if (!complete)
			return -EAGAIN;
		return copy_to_user((void __user *)arg, &t->tries, sizeof(t->tries)) ? -EFAULT : 0;
	}
	if (cmd == UP_PRE_ACTIVE_INDICES || cmd == UP_PRE_REGION_INDICES ||
	    cmd == UP_PRE_REGION_YOUNG || cmd == UP_PRE_FILE_YOUNG) {
		if (!t->quota || !t->quota->file_cap || !t->quota->flexible)
			return -EOPNOTSUPP;
		return ub_indices(t, (void __user *)arg, cmd);
	}
	if (cmd == UP_PRE_INDICES && t->quota &&
	    (t->quota->file_cap || t->quota->file_only || (t->quota->reuse && t->quota->reuse->ordered)))
		return ub_indices(t, (void __user *)arg, cmd);
	if (cmd == UP_PRE_FILE_PATHS || cmd == UP_PRE_FILE_REFS || cmd == UP_PRE_FILE_ACTIONS) {
		struct ub_quota *q = t->quota;

		if (!q || !q->file_cap || (cmd != UP_PRE_FILE_PATHS && !t->pooled))
			return -EOPNOTSUPP;
		ub_registry_lock();
		complete = t->retired && q->released;
		ub_registry_unlock();
		if (!complete)
			return -EAGAIN;
		if (cmd == UP_PRE_FILE_ACTIONS)
			return copy_to_user((void __user *)arg, &q->refs.actions,
					    sizeof(q->refs.actions)) ? -EFAULT : 0;
		if (cmd == UP_PRE_FILE_REFS)
			return copy_to_user((void __user *)arg, &q->refs.base,
					    sizeof(q->refs.base)) ? -EFAULT : 0;
		return copy_to_user((void __user *)arg, &q->paths, sizeof(q->paths)) ? -EFAULT : 0;
	}
	if (cmd == UP_PRE_RETRY_PAIRS || cmd == UP_PRE_SAVED_NS || cmd == UP_PRE_RETRY_NS ||
	    cmd == UP_PRE_SCOPE_TIMES || cmd == UP_PRE_REUSE_INFO ||
	    cmd == UP_PRE_REUSE_AUDIT || cmd == UP_PRE_ORDER_MISSES) {
		struct ub_quota *q = t->quota;

		if (!q || (cmd == UP_PRE_SCOPE_TIMES ? !q->times : !q->reuse) ||
		    ((cmd == UP_PRE_SAVED_NS || cmd == UP_PRE_RETRY_NS) && !q->reuse->stamps) ||
		    (cmd == UP_PRE_RETRY_PAIRS && !q->reuse->pairs) ||
		    (cmd == UP_PRE_REUSE_AUDIT && !q->reuse->audit) ||
		    (cmd == UP_PRE_ORDER_MISSES && !q->reuse->misses))
			return -EOPNOTSUPP;
		ub_registry_lock();
		complete = t->retired && q->released;
		ub_registry_unlock();
		if (!complete)
			return -EAGAIN;
		if (cmd == UP_PRE_RETRY_PAIRS)
			return copy_to_user((void __user *)arg, q->reuse->pairs,
					    sizeof(*q->reuse->pairs)) ? -EFAULT : 0;
		if (cmd == UP_PRE_SAVED_NS || cmd == UP_PRE_RETRY_NS)
			return copy_to_user((void __user *)arg, &q->reuse->stamps[cmd == UP_PRE_RETRY_NS],
					    sizeof(struct up_retry_stamps)) ? -EFAULT : 0;
		if (cmd == UP_PRE_ORDER_MISSES)
			return copy_to_user((void __user *)arg, q->reuse->misses,
					    sizeof(*q->reuse->misses)) ? -EFAULT : 0;
		if (cmd == UP_PRE_REUSE_AUDIT)
			return copy_to_user((void __user *)arg, q->reuse->audit,
					    sizeof(*q->reuse->audit)) ? -EFAULT : 0;
		if (cmd == UP_PRE_REUSE_INFO)
			return copy_to_user((void __user *)arg, &q->reuse->info,
					    sizeof(q->reuse->info)) ? -EFAULT : 0;
		return copy_to_user((void __user *)arg, q->times, sizeof(*q->times)) ? -EFAULT : 0;
	}
	if (cmd == UP_PRE_FOLLOW_INFO) {
		struct ub_quota *q = t->quota;

		if (!q || !q->follow)
			return -EOPNOTSUPP;
		ub_registry_lock();
		complete = t->retired && q->released;
		ub_registry_unlock();
		if (!complete)
			return -EAGAIN;
		return copy_to_user((void __user *)arg, q->follow, sizeof(*q->follow)) ? -EFAULT : 0;
	}
	if (cmd == UP_PRE_BG_STOP)
		return ub_bg_read_stop(t, arg);

	if (t->quota)
		return ub_quota_retire(t, cmd, arg);
	if (t->mixed) {
		struct up_pre_mix out;
		bool ready;

		if (cmd != UP_PRE_MIX_RETIRE)
			return -EOPNOTSUPP;
		ub_registry_lock();
		if (!t->committed) {
			ub_registry_unlock();
			return -EINVAL;
		}
		if (!t->retired) {
			t->retired = true;
			ub_advance(t);
			if (!t->stats.taken && (t->expired || time_after_eq(jiffies, t->deadline))) {
				t->mix.anon.dropped = t->mix.anon.selected;
				t->mix.file.dropped = t->mix.file.selected;
				t->mix.anon.queued = t->mix.file.queued = 0;
			}
		}
		ready = ub_complete(t);
		out = t->mix;
		ub_registry_unlock();
		if (!ready)
			return -EAGAIN;
		wake_up_interruptible_poll(&t->notifications, EPOLLPRI);
		return copy_to_user((void __user *)arg, &out, sizeof(out)) ? -EFAULT : 0;
	}
	if (cmd == UP_PRE_TRANSFER) {
		struct up_pre_transfer transfer;

		if (!t->from_chain)
			return -EOPNOTSUPP;
		ub_registry_lock();
		if (!t->retired || !ub_complete(t)) {
			ub_registry_unlock();
			return -EAGAIN;
		}
		transfer = t->transfer;
		ub_registry_unlock();
		return copy_to_user((void __user *)arg, &transfer, sizeof(transfer)) ? -EFAULT : 0;
	}
	if (cmd == UP_PRE_REMAINING) {
		if (t->chain || t->lru != LRU_INACTIVE_FILE)
			return -EOPNOTSUPP;
		/* The file pins t. Only a refresh hint, including before commit
		 * and after retirement. Use RETIRE to settle a full snapshot.
		 */
		return put_user(READ_ONCE(t->stats.queued), (u32 __user *)arg);
	}
	if (cmd == UP_PRE_CHAIN) {
		struct up_pre_chain out = {};
		struct ub_chain *c = t->chain;

		if (!c)
			return -EOPNOTSUPP;
		ub_registry_lock();
		if (!t->retired || !ub_complete(t)) {
			ub_registry_unlock();
			return -EAGAIN;
		}
		out.second = c->second;
		out.second.queued = c->unused;
		out.second.dropped = c->expired_at_retire;
		out.authorized = c->authorized;
		out.cancelled = c->authorized - c->second.selected;
		ub_registry_unlock();
		return copy_to_user((void __user *)arg, &out, sizeof(out)) ? -EFAULT : 0;
	}
	if (cmd == UP_PRE_PAGEOUT || cmd == UP_PRE_AGED) {
		u32 submitted;

		ub_registry_lock();
		if (!t->retired || !ub_complete(t)) {
			ub_registry_unlock();
			return -EAGAIN;
		}
		submitted = cmd == UP_PRE_AGED ? t->aged : t->pageout;
		ub_registry_unlock();
		return put_user(submitted, (u32 __user *)arg);
	}
	if (cmd == UP_PRE_NEXT || cmd == UP_PRE_CACHE_NEXT || cmd == UP_PRE_BG_NEXT)
		return ub_successor(file, cmd);
	if (cmd == UP_PRE_INDICES && !is_file_lru(t->lru))
		return -EOPNOTSUPP;
	if (cmd == UP_PRE_INDICES)
		return ub_indices(t, (void __user *)arg, cmd);
	if (cmd != UP_PRE_STATS && cmd != UP_PRE_RETIRE)
		return -ENOTTY;
	ub_registry_lock();
	/* Stop admission under the same lock that charges taken. Completion
	 * charges direct or kswapd only after all shrink results are final.
	 * Expiry can still release references while the caller retries.
	 */
	if (cmd == UP_PRE_RETIRE && !t->retired) {
		bool past_deadline = time_after_eq(jiffies, t->deadline);

		if (!t->committed) {
			ub_registry_unlock();
			return -EINVAL;
		}
		notify = true;
		t->retired = true;
		ub_advance(t);
		if (t->chain) {
			struct ub_chain *c = t->chain;

			c->unused = c->second.queued;
			c->expired_at_retire = c->second.dropped;
			if (past_deadline) {
				c->expired_at_retire += c->unused;
				c->unused = 0;
			}
		}
		t->unused = t->stats.queued;
		t->expired_at_retire = t->stats.dropped;
		if (past_deadline) {
			t->expired_at_retire += t->unused;
			t->unused = 0;
		}
	}
	complete = ub_complete(t);
	stats = t->stats;
	if (t->retired) {
		stats.queued = t->unused;
		stats.dropped = t->expired_at_retire;
	}
	ub_registry_unlock();
	if (notify)
		wake_up_interruptible_poll(&t->notifications, EPOLLPRI);
	if (cmd == UP_PRE_RETIRE && !complete)
		return -EAGAIN;
	return copy_to_user((void __user *)arg, &stats, sizeof(stats)) ? -EFAULT : 0;
}

static const struct file_operations ub_ticket_ops = {
	.open = ub_ticket_open, .release = ub_ticket_close,
	.read = ub_ticket_read, .write = ub_ticket_write,
	.unlocked_ioctl = ub_ticket_ioctl,
};

static const struct file_operations ub_bulk_ops = {
	.open = ub_bulk_open, .release = ub_ticket_close,
	.read = ub_ticket_read, .write = ub_ticket_write,
	.unlocked_ioctl = ub_ticket_ioctl,
};

static const struct file_operations ub_background_ops = {
	.open = ub_background_open, .release = ub_ticket_close,
	.read = ub_ticket_read, .write = ub_ticket_write,
	.unlocked_ioctl = ub_ticket_ioctl,
};

/*
 * Before retirement POLLPRI requests a refresh. After retirement it
 * reports completion of all in-flight consumers, even past expiry.
 */
static __poll_t ub_ticket_poll(struct file *file, poll_table *wait)
{
	struct ub_ticket *t = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &t->notifications, wait);
	ub_registry_lock();
	if (t->retired || (t->mixed && t->stats.taken) || (t->quota && (t->quota->running || t->quota->closing))) {
		if (ub_complete(t))
			mask = EPOLLPRI;
	} else if (t->expired || time_after_eq(jiffies, t->deadline) ||
	    (t->committed && ((!t->stats.queued &&
	     (!t->chain || (!t->chain->aging && !t->chain->second.queued))) ||
	     (t->lru == LRU_INACTIVE_ANON && t->stats.selected == 1024 &&
	      t->stats.queued <= 256))))
		mask = EPOLLPRI;
	if (ub_cache_ready(t))
		mask |= EPOLLIN | EPOLLRDNORM;
	ub_registry_unlock();
	return mask;
}

static const struct file_operations ub_bound_ops = {
	.poll = ub_ticket_poll,
	.release = ub_ticket_close, .read = ub_ticket_read,
	.write = ub_ticket_write, .unlocked_ioctl = ub_ticket_ioctl,
};

static int ub_install_node(int nid, struct mem_cgroup *memcg, struct ub_ticket *parent,
		      enum lru_list lru, bool chain, bool background, unsigned int joint_cmd)
{
	bool audit = joint_cmd == UP_PRE_BIND_BG_AUDIT;
	bool mapped = joint_cmd == UP_PRE_BIND_BG_MAP;
	bool partner = mapped || joint_cmd == UP_PRE_BIND_BG_PARTNER;
	bool clocked = partner || joint_cmd == UP_PRE_BIND_BG_CLOCK;
	bool ordered = clocked || joint_cmd == UP_PRE_BIND_BG_ORDER;
	bool reuse = ordered || audit || joint_cmd == UP_PRE_BIND_BG_REUSE;
	bool log = reuse || joint_cmd == UP_PRE_BIND_BG_LOG;
	bool longer = log || joint_cmd == UP_PRE_BIND_BG_LONG;
	bool paired = longer || joint_cmd == UP_PRE_BIND_BG_PAIR;
	bool span = joint_cmd == UP_PRE_BIND_BG_SPAN;
	bool file_only = span || joint_cmd == UP_PRE_BIND_BG_FILE;
	bool trim = joint_cmd == UP_PRE_BIND_BG_TRIM;
	bool compact = trim || joint_cmd == UP_PRE_BIND_BG_COMPACT;
	bool bg_volume = joint_cmd == UP_PRE_BIND_BG_VOLUME;
	bool flex = bg_volume || joint_cmd == UP_PRE_BIND_BG_FLEX;
	bool follow = flex || joint_cmd == UP_PRE_BIND_BG_FOLLOW;
	bool six = follow || joint_cmd == UP_PRE_BIND_BG_SIX;
	bool alternate = six || joint_cmd == UP_PRE_BIND_BG_ALT;
	bool deep = alternate || joint_cmd == UP_PRE_BIND_BG_DEEP;
	bool extended = deep || joint_cmd == UP_PRE_BIND_BG_WIDE;
	bool timed = joint_cmd == UP_PRE_BIND_TIMED;
	bool pooled = joint_cmd == UP_PRE_BIND_DIRECT_POOL;
	bool scoped_lock = pooled || joint_cmd == UP_PRE_BIND_DIRECT_TRY || joint_cmd == UP_PRE_BIND_DIRECT_ONCE;
	bool volume = joint_cmd == UP_PRE_BIND_DIRECT_VOLUME || scoped_lock;
	bool long_direct = volume || joint_cmd == UP_PRE_BIND_DIRECT_LONG;
	bool file_audit = long_direct || joint_cmd == UP_PRE_BIND_DIRECT_AUDIT;
	enum ub_scope scope = file_audit || joint_cmd == UP_PRE_BIND_DIRECT_SCOPE ? UB_DIRECT_SCOPE :
			      timed || joint_cmd == UP_PRE_BIND_SCOPE ? UB_PROACTIVE_SCOPE : UB_UNSCOPED;
	bool proactive = scope == UB_PROACTIVE_SCOPE || joint_cmd == UP_PRE_BIND_PROACTIVE;
	bool tail = compact || proactive || scope == UB_DIRECT_SCOPE || extended ||
		    joint_cmd == UP_PRE_BIND_TAIL || joint_cmd == UP_PRE_BIND_BG_TAIL;
	bool quad = joint_cmd == UP_PRE_BIND_QUAD || tail;
	bool early = quad || joint_cmd == UP_PRE_BIND_EARLY || joint_cmd == UP_PRE_BIND_BUDGET;
	bool tri = joint_cmd == UP_PRE_BIND_TRI || early;
	struct file *ticket;
	int fd, rc;

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0)
		return fd;
	ticket = anon_inode_getfile("[upager-selection]", &ub_bound_ops, NULL, O_RDWR);
	if (IS_ERR(ticket)) {
		rc = PTR_ERR(ticket);
		goto put_fd;
	}
	rc = ub_create(ticket, longer ? UP_LONG_WINDOWS : paired ? UP_PAIR_WINDOWS : span ? UP_SPAN_WINDOWS : file_only ? UP_FILE_WINDOWS : compact ? UP_COMPACT_WINDOWS :
		       flex ? UP_FLEX_WINDOWS : six ? UP_BG_SIX_WINDOWS : quad ? UP_QUAD_WINDOWS : tri ? UP_TRI_WINDOWS :
		       joint_cmd == UP_PRE_BIND_WIDE ? UP_WIDE_WINDOWS :
		       joint_cmd ? (joint_cmd == UP_PRE_BIND_MIX ? 1 : 2) :
		       (background || is_active_lru(lru)) ? UP_BG_WINDOWS : UP_PRE_WINDOWS,
		       background, memcg, parent, lru, chain, quad, nid, scope, pooled);
	if (rc) {
		fput(ticket);
		goto put_fd;
	}
	/* Only the ioctl caller can commit, after fd_install. */
	if (paired || file_only || joint_cmd == UP_PRE_BIND_PLAN || joint_cmd == UP_PRE_BIND_WIDE || tri) {
		struct ub_ticket *t = ticket->private_data;

		if (long_direct) {
			t->quota->extra = kzalloc(sizeof(*t->quota->extra), GFP_KERNEL);
			if (!t->quota->extra) {
				fput(ticket);
				rc = -ENOMEM;
				goto put_fd;
			}
		}
		if (file_audit) {
			t->quota->file_cap = kzalloc(sizeof(struct ub_capture), GFP_KERNEL);
			if (!t->quota->file_cap) {
				fput(ticket);
				rc = -ENOMEM;
				goto put_fd;
			}
			t->quota->file_cap->paths = &t->quota->paths;
			if (pooled)
				t->quota->file_cap->refs = &t->quota->refs;
		}
		if (timed) {
			t->quota->times = kzalloc(sizeof(*t->quota->times), GFP_KERNEL);
			if (!t->quota->times) {
				fput(ticket);
				rc = -ENOMEM;
				goto put_fd;
			}
		}
		if (reuse) {
			size_t len = sizeof(struct ub_reuse) + (audit ? sizeof(struct up_reuse_audit) : 0);

			if (ordered)
				len += sizeof(struct up_order_misses);
			if (clocked)
				len += 2 * sizeof(struct up_retry_stamps);
			if (partner)
				len += sizeof(struct up_retry_pairs);
			t->quota->reuse = kvzalloc(len, GFP_KERNEL);
			if (!t->quota->reuse) {
				fput(ticket);
				rc = -ENOMEM;
				goto put_fd;
			}
			t->quota->reuse->ordered = ordered;
			t->quota->reuse->mapped = mapped;
			if (ordered)
				t->quota->reuse->misses = (void *)(t->quota->reuse + 1);
			if (clocked)
				t->quota->reuse->stamps = (void *)(t->quota->reuse->misses + 1);
			if (partner)
				t->quota->reuse->pairs = (void *)(t->quota->reuse->stamps + 2);
			if (audit)
				t->quota->reuse->audit = (void *)(t->quota->reuse + 1);
		}
		if (log) {
			t->quota->more = kcalloc(UP_LOG_EXTRA, sizeof(*t->quota->more), GFP_KERNEL);
			if (!t->quota->more) {
				fput(ticket);
				rc = -ENOMEM;
				goto put_fd;
			}
		}
		if (follow) {
			t->quota->follow = kzalloc(sizeof(*t->quota->follow), GFP_KERNEL);
			if (!t->quota->follow) {
				fput(ticket);
				rc = -ENOMEM;
				goto put_fd;
			}
		}
		t->quota->plan = true;
		t->quota->trim = paired || trim || file_only;
		t->quota->early = early;
		t->quota->tail = paired || tail || file_only;
		t->quota->extended = extended;
		t->quota->deep = deep;
		t->quota->alternate = alternate;
		if (flex) {
			unsigned int af = UP_FLEX_ANON_WINDOWS + UP_FLEX_CLASS_WINDOWS;

			for (unsigned int i = 0; i < t->windows; i++) {
				bool active_file = i >= af && i < af + UP_FLEX_CLASS_WINDOWS;

				t->offer[i].limit = min(t->offer[i].count,
						       active_file ? 448U : UP_BATCH_MAX);
			}
		} else if (pooled || paired || span) {
			for (unsigned int i = 0; i < t->windows; i++)
				t->offer[i].limit = t->offer[i].count;
		} else if (deep || file_only) {
			unsigned int i;

			for (i = 0; i < t->windows; i++)
				t->offer[i].limit = 448;
		}
		t->quota->proactive = proactive;
		if (scoped_lock) {
			t->meter = kzalloc(sizeof(*t->meter), GFP_KERNEL);
			if (!t->meter) {
				fput(ticket);
				rc = -ENOMEM;
				goto put_fd;
			}
			t->direct_try = true;
			t->single_try = pooled || joint_cmd == UP_PRE_BIND_DIRECT_ONCE;
		}
		t->quota->flexible = volume || bg_volume || joint_cmd == UP_PRE_BIND_BUDGET;
	}
	fd_install(fd, ticket);
	return fd;
put_fd:
	put_unused_fd(fd);
	return rc;
}

static int ub_install(struct mem_cgroup *memcg, struct ub_ticket *parent,
		      enum lru_list lru, bool chain, bool background, unsigned int joint_cmd)
{
	return ub_install_node(NUMA_NO_NODE, memcg, parent, lru, chain, background, joint_cmd);
}

static long ub_successor(struct file *file, unsigned int cmd)
{
	struct ub_ticket *t = file->private_data;

	if (file->f_op != &ub_bound_ops || !capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!current->mm || mm_match_cgroup(current->mm, t->memcg) ||
	    css_is_dying(&t->memcg->css))
		return -ENODEV;
	if (t->background != (cmd == UP_PRE_BG_NEXT))
		return -EOPNOTSUPP;
	if (cmd == UP_PRE_CACHE_NEXT && (!t->chain || t->lru != LRU_ACTIVE_ANON))
		return -EOPNOTSUPP;
	return ub_install(t->memcg, t, cmd == UP_PRE_CACHE_NEXT ? LRU_INACTIVE_ANON : t->lru,
			  false, t->background, 0);
}

/* Resolve an explicit controller, never the controller of an ancestor. */
static long ub_bind(struct file *ctl, unsigned int cmd, unsigned long arg)
{
	struct cgroup_subsys_state *css;
	struct cgroup *cg;
	struct mem_cgroup *memcg;
	int cgfd, rc, nid = NUMA_NO_NODE;

	if (cmd != UP_PRE_REGION_CREATE && cmd != UP_PRE_DIRECT_BURST_BEGIN && cmd != UP_PRE_DIRECT_BURST_END &&
	    cmd != UP_PRE_DIRECT_RETRY_BEGIN && cmd != UP_PRE_DIRECT_RETRY_END &&
	    cmd != UP_PRE_DIRECT_BUSY_BEGIN && cmd != UP_PRE_DIRECT_BUSY_END &&
	    cmd != UP_PRE_RETRY_BEGIN && cmd != UP_PRE_RETRY_END &&
	    cmd != UP_PRE_BUSY_BEGIN && cmd != UP_PRE_BUSY_END &&
	    cmd != UP_PRE_BIND && cmd != UP_PRE_BIND_ANON && cmd != UP_PRE_BIND_AGE_FILE &&
	    cmd != UP_PRE_BIND_CHAIN && cmd != UP_PRE_BIND_CHAIN_ANON &&
	    cmd != UP_PRE_BIND_BACKGROUND && cmd != UP_PRE_BIND_MIX &&
	    cmd != UP_PRE_BIND_QUOTA && cmd != UP_PRE_BIND_PLAN &&
	    cmd != UP_PRE_BIND_WIDE && cmd != UP_PRE_BIND_TRI &&
	    cmd != UP_PRE_BIND_EARLY && cmd != UP_PRE_BIND_BUDGET &&
	    cmd != UP_PRE_BIND_QUAD && cmd != UP_PRE_BIND_TAIL &&
	    cmd != UP_PRE_BIND_BG_TAIL && cmd != UP_PRE_BIND_BG_WIDE &&
	    cmd != UP_PRE_BIND_BG_MAP &&
	    cmd != UP_PRE_BIND_BG_PARTNER &&
	    cmd != UP_PRE_BIND_BG_CLOCK && cmd != UP_PRE_BIND_BG_ORDER && cmd != UP_PRE_BIND_BG_AUDIT && cmd != UP_PRE_BIND_BG_REUSE &&
	    cmd != UP_PRE_BIND_BG_LOG && cmd != UP_PRE_BIND_BG_LONG && cmd != UP_PRE_BIND_BG_PAIR && cmd != UP_PRE_BIND_BG_SPAN &&
	    cmd != UP_PRE_BIND_BG_FILE && cmd != UP_PRE_BIND_BG_COMPACT && cmd != UP_PRE_BIND_BG_TRIM &&
	    cmd != UP_PRE_BIND_BG_VOLUME && cmd != UP_PRE_BIND_BG_FLEX &&
	    cmd != UP_PRE_BIND_BG_FOLLOW && cmd != UP_PRE_BIND_BG_SIX &&
	    cmd != UP_PRE_BIND_BG_ALT && cmd != UP_PRE_BIND_BG_DEEP && cmd != UP_PRE_BIND_PROACTIVE &&
	    cmd != UP_PRE_BIND_DIRECT_POOL && cmd != UP_PRE_BIND_DIRECT_ONCE &&
	    cmd != UP_PRE_BIND_DIRECT_TRY && cmd != UP_PRE_BIND_DIRECT_VOLUME && cmd != UP_PRE_BIND_DIRECT_LONG &&
	    cmd != UP_PRE_BIND_DIRECT_AUDIT && cmd != UP_PRE_BIND_DIRECT_SCOPE &&
	    cmd != UP_PRE_BIND_TIMED && cmd != UP_PRE_BIND_NODE && cmd != UP_PRE_BIND_SCOPE && cmd != UP_PRE_FILE_BUSY)
		return -ENOTTY;
	if (!(ctl->f_mode & FMODE_WRITE) || !capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (cmd == UP_PRE_REGION_CREATE)
		return ub_region_create();
	if (cmd == UP_PRE_DIRECT_BURST_BEGIN || cmd == UP_PRE_DIRECT_BURST_END ||
	    cmd == UP_PRE_DIRECT_RETRY_BEGIN || cmd == UP_PRE_DIRECT_RETRY_END ||
	    cmd == UP_PRE_DIRECT_BUSY_BEGIN || cmd == UP_PRE_DIRECT_BUSY_END ||
	    cmd == UP_PRE_RETRY_BEGIN || cmd == UP_PRE_RETRY_END ||
	    cmd == UP_PRE_BUSY_BEGIN || cmd == UP_PRE_BUSY_END)
		return ub_writer_window(cmd, arg);
	if (cmd == UP_PRE_FILE_BUSY)
		return put_user((u64)atomic64_read(&ub_file_busy), (u64 __user *)arg);
	if (cmd == UP_PRE_BIND_DIRECT_POOL || cmd == UP_PRE_BIND_DIRECT_ONCE ||
	    cmd == UP_PRE_BIND_DIRECT_TRY || cmd == UP_PRE_BIND_DIRECT_VOLUME || cmd == UP_PRE_BIND_DIRECT_LONG ||
	    cmd == UP_PRE_BIND_DIRECT_AUDIT || cmd == UP_PRE_BIND_DIRECT_SCOPE ||
	    cmd == UP_PRE_BIND_TIMED || cmd == UP_PRE_BIND_NODE || cmd == UP_PRE_BIND_SCOPE) {
		struct up_node_bind req;

		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		if (req.reserved[0] || req.reserved[1] || req.nid >= MAX_NUMNODES)
			return -EINVAL;
		cgfd = req.cgfd;
		nid = req.nid;
	} else if (get_user(cgfd, (int __user *)arg)) {
		return -EFAULT;
	}
	cg = cgroup_get_from_fd(cgfd);
	if (IS_ERR(cg))
		return PTR_ERR(cg);
	css = cgroup_get_e_css(cg, &memory_cgrp_subsys);
	rc = -ENODEV;
	if (!css)
		goto put_cg;
	memcg = mem_cgroup_from_css(css);
	if (css->cgroup != cg || css_is_dying(css) || mem_cgroup_is_root(memcg) ||
	    (current->mm && mm_match_cgroup(current->mm, memcg)))
		goto put_css;
	switch (cmd) {
	case UP_PRE_BIND_DIRECT_POOL:
	case UP_PRE_BIND_DIRECT_ONCE:
	case UP_PRE_BIND_DIRECT_TRY:
	case UP_PRE_BIND_DIRECT_VOLUME:
	case UP_PRE_BIND_DIRECT_LONG:
	case UP_PRE_BIND_DIRECT_AUDIT:
	case UP_PRE_BIND_DIRECT_SCOPE:
	case UP_PRE_BIND_TIMED:
	case UP_PRE_BIND_SCOPE:
	case UP_PRE_BIND_NODE:
		get_online_mems();
		rc = ub_install_node(nid, memcg, NULL, LRU_INACTIVE_ANON, false, false,
				     cmd == UP_PRE_BIND_NODE ? UP_PRE_BIND_PROACTIVE : cmd);
		put_online_mems();
		break;
	case UP_PRE_BIND_BG_SPAN:
	case UP_PRE_BIND_BG_FILE:
		rc = ub_install(memcg, NULL, LRU_INACTIVE_FILE, false, true, cmd);
		break;
	case UP_PRE_BIND_BG_MAP:
	case UP_PRE_BIND_BG_PARTNER:
	case UP_PRE_BIND_BG_CLOCK:
	case UP_PRE_BIND_BG_ORDER:
	case UP_PRE_BIND_BG_AUDIT:
	case UP_PRE_BIND_BG_REUSE:
	case UP_PRE_BIND_BG_LOG:
	case UP_PRE_BIND_BG_LONG:
	case UP_PRE_BIND_BG_PAIR:
	case UP_PRE_BIND_BG_TRIM:
	case UP_PRE_BIND_BG_COMPACT:
	case UP_PRE_BIND_BG_VOLUME:
	case UP_PRE_BIND_BG_FLEX:
	case UP_PRE_BIND_BG_FOLLOW:
	case UP_PRE_BIND_BG_SIX:
	case UP_PRE_BIND_BG_ALT:
	case UP_PRE_BIND_BG_DEEP:
	case UP_PRE_BIND_BG_WIDE:
	case UP_PRE_BIND_BG_TAIL:
		rc = ub_install(memcg, NULL, LRU_INACTIVE_ANON, false, true, cmd);
		break;
	case UP_PRE_BIND_PROACTIVE:
	case UP_PRE_BIND_MIX:
	case UP_PRE_BIND_TAIL:
	case UP_PRE_BIND_QUAD:
	case UP_PRE_BIND_BUDGET:
	case UP_PRE_BIND_EARLY:
	case UP_PRE_BIND_TRI:
	case UP_PRE_BIND_WIDE:
	case UP_PRE_BIND_PLAN:
	case UP_PRE_BIND_QUOTA:
		rc = ub_install(memcg, NULL, LRU_INACTIVE_ANON, false, false, cmd);
		break;
	case UP_PRE_BIND_CHAIN_ANON:
		rc = ub_install(memcg, NULL, LRU_ACTIVE_ANON, true, false, 0);
		break;
	case UP_PRE_BIND_CHAIN:
	case UP_PRE_BIND_AGE_FILE:
		rc = ub_install(memcg, NULL, LRU_ACTIVE_FILE, cmd == UP_PRE_BIND_CHAIN, false, 0);
		break;
	case UP_PRE_BIND_ANON:
		rc = ub_install(memcg, NULL, LRU_INACTIVE_ANON, false, false, 0);
		break;
	default:
		rc = ub_install(memcg, NULL, LRU_INACTIVE_FILE, false,
				cmd == UP_PRE_BIND_BACKGROUND, 0);
		break;
	}
put_css:
	css_put(css);
put_cg:
	cgroup_put(cg);
	return rc;
}

static const struct file_operations ub_bind_ops = {
	.unlocked_ioctl = ub_bind,
};

/* Never ask userspace from reclaim. Fall through if unavailable. */
static noinline bool ub_consume(struct lruvec *lv, struct scan_control *sc,
			       enum lru_list lru, unsigned long nr_to_scan, unsigned long *reclaimed)
{
	struct folio *picks[32], *hold[32];
	struct ub_chain *c;
	struct up_pre_stats *stats;
	unsigned int start, held = 0;
	bool second;
	struct ub_ticket *t;
	unsigned int n, i, isolated = 0, pageout = 0, aged = 0;
	bool notify, ready;
	unsigned long got;

	if (!nr_to_scan || sc->proactive || !READ_ONCE(ub_live))
		return false;
	if (!is_file_lru(lru) &&
	    (current_is_kswapd() || !sc->may_swap || !sc->may_unmap || !sc->may_writepage ||
	     !(sc->gfp_mask & __GFP_IO) || sc->target_mem_cgroup != lruvec_memcg(lv) ||
	     mem_cgroup_get_nr_swap_pages(lruvec_memcg(lv)) <= 0))
		return false;
	if (!ub_registry_trylock()) {
		if (lru == LRU_INACTIVE_FILE && !current_is_kswapd() && cgroup_reclaim(sc))
			atomic64_inc(&ub_file_busy);
		return false;
	}
	t = ub_live;
	if (!t || t->mixed || t->quota || t->retired || !t->committed || t->memcg != lruvec_memcg(lv) ||
	    css_is_dying(&t->memcg->css) ||
	    lru_gen_enabled() || t->background != !!current_is_kswapd())
		goto skip;
	if (t->background ? cgroup_reclaim(sc) : sc->target_mem_cgroup != t->memcg)
		goto skip;
	second = t->chain && !is_active_lru(lru) &&
		 is_file_lru(t->lru) == is_file_lru(lru);
	if (!second && t->lru != lru)
		goto skip;
	if ((!t->chain || (second && !t->chain->aging && !t->chain->second.queued)) &&
	    ub_next && ub_next->stats.queued && ub_next->committed && !ub_next->expired &&
	    time_before(jiffies, ub_next->deadline) &&
	    (t->expired || !t->stats.queued || time_after_eq(jiffies, t->deadline))) {
		if (second && !t->expired && time_before(jiffies, t->deadline))
			ub_next->transfer.automatic = 1;
		ub_advance(t);
		t = ub_live;
		second = false;
	}
	c = t->chain;
	stats = second ? &c->second : &t->stats;
	if (t->expired || !stats->queued || time_after_eq(jiffies, t->deadline) ||
	    (c && !second && c->aging)) {
		stats->fallback++;
		goto skip;
	}
	kref_get(&t->refs);
	n = min_t(unsigned long, nr_to_scan, ARRAY_SIZE(picks));
	n = min(n, stats->queued);
	WRITE_ONCE(stats->queued, stats->queued - n);
	stats->taken += n;
	notify = !stats->queued ||
		 (lru == LRU_INACTIVE_ANON && stats->selected == 1024 &&
		  stats->queued <= 256 && stats->queued + n > 256);
	start = second ? c->head : t->head;
	memcpy(picks, t->pages + start, n * sizeof(*picks));
	if (second) {
		c->head += n;
	} else {
		t->head += n;
		if (c)
			c->aging = true;
	}
	ub_registry_unlock();

	if (c && !second) {
		for (i = 0; i < n; i++) {
			if (test_bit(start + i, c->allowed)) {
				folio_get(picks[i]);
				hold[held++] = picks[i];
			}
		}
	}
	if (is_active_lru(lru)) {
		shrink_active_list(n, lv, sc, lru, picks, &aged);
		got = 0;
	} else {
		got = shrink_inactive_list(n, lv, sc, lru, picks, &pageout);
	}
	for (i = 0; i < n; i++) {
		if (picks[i])
			folio_put(picks[i]);
		else
			isolated++;
	}
	if (!isolated) {
		got = 0;
		pageout = 0;
	}
	ub_registry_lock();
	if (c && !second) {
		/* Partial aging cannot identify which slots were rotated. */
		if (aged == n && isolated == n && ub_live == t && !t->retired &&
		    !t->expired && time_before(jiffies, t->deadline) &&
		    !css_is_dying(&t->memcg->css) && !lru_gen_enabled() &&
		    !WARN_ON_ONCE(c->second.selected + held > t->head)) {
			memcpy(t->pages + c->second.selected, hold, held * sizeof(*hold));
			c->second.selected += held;
			c->second.queued += held;
			held = 0;
		}
		c->aging = false;
	}
	t->aged += aged;
	t->pageout += pageout;
	stats->isolated += isolated;
	stats->reclaimed += got;
	if (t->background)
		stats->kswapd += n;
	else
		stats->direct += n;
	if (!got && !pageout && !(is_active_lru(lru) && isolated))
		stats->fallback++;
	if (t->retired)
		notify = ub_complete(t);
	ready = ub_cache_ready(t);
	ub_registry_unlock();
	if (notify || ready)
		wake_up_interruptible_poll(&t->notifications,
					   (notify ? EPOLLPRI : 0) | (ready ? EPOLLIN | EPOLLRDNORM : 0));
	while (held)
		folio_put(hold[--held]);
	kref_put(&t->refs, ub_ticket_put);
	if (!got && !pageout && !(is_active_lru(lru) && isolated))
		return false;
	*reclaimed = got;
	return true;
skip:
	ub_registry_unlock();
	return false;
}

/* Reserve both inactive legs or neither. Quota owners span the entire
 * scan. The smaller one-shot mode below always fits in one cluster
 * and is finished on the file leg before testing the stop condition.
 */
static noinline struct ub_ticket *ub_mix_take(struct lruvec *lv, struct scan_control *sc,
					     unsigned long *nr, const unsigned long *caps,
					     bool fractional)
{
	unsigned long a = nr[LRU_INACTIVE_ANON], f = nr[LRU_INACTIVE_FILE];
	struct mem_cgroup *memcg = lruvec_memcg(lv);
	unsigned int total, anon, file, i;
	struct ub_ticket *t;
	struct up_pre_mix *m;
	spinlock_t *lock = ub_route_lock(lv);
	bool age_only = !a && !f;
	bool route = ub_mix_route(lv, sc, memcg);
	bool trim = !fractional && current_is_kswapd() && sc->cache_trim_mode &&
		    !(sc->may_deactivate & DEACTIVATE_FILE) && !a && f && !nr[LRU_ACTIVE_ANON];
	bool anon_pass = current_is_kswapd() && a && !f && !caps[1] && a <= caps[0] &&
			 !(nr[LRU_ACTIVE_ANON] && (sc->may_deactivate & DEACTIVATE_ANON)) &&
			 !(nr[LRU_ACTIVE_FILE] && (sc->may_deactivate & DEACTIVATE_FILE));
	enum up_bg_stop_reason reason = UP_BG_STOP_NONE;

	if (age_only && (!nr[LRU_ACTIVE_FILE] || !(sc->may_deactivate & DEACTIVATE_FILE)))
		return NULL;
	if (!memcg || (!route && age_only))
		return NULL;
	if (!route)
		reason = UP_BG_STOP_ROUTE;
	else if (!fractional && !trim && !anon_pass)
		reason = UP_BG_STOP_WEIGHT;
	else if (!anon_pass && !age_only && ((!trim && !caps[0]) || !caps[1]))
		reason = UP_BG_STOP_CAP_ZERO;
	else if (a > 2048 || f > 2048 || a + f > 2048)
		reason = UP_BG_STOP_BUDGET;
	else if (!sc->may_swap || !sc->may_unmap || !sc->may_writepage ||
		 !(sc->gfp_mask & __GFP_IO))
		reason = UP_BG_STOP_PERMISSION;
	else if (mem_cgroup_get_nr_swap_pages(memcg) < (long)max(a + f, 1UL))
		reason = UP_BG_STOP_SWAP;
	if (!spin_trylock(lock) && !ub_retry_reservation(lock, lv, sc, nr))
		return NULL;
	t = ub_for_node(lv, lock);
	if (!t || (!t->mixed && !t->quota) || !t->committed || !t->stats.queued ||
	    t->memcg != memcg || t->nid != lruvec_pgdat(lv)->node_id ||
	    css_is_dying(&memcg->css) || t->retired ||
	    t->expired || time_after_eq(jiffies, t->deadline))
		goto skip;

	/* Unused references can impede pageout and mapping removal even
	 * on a route that cannot consume this policy. Only cancel when
	 * scanning the ticket's own lruvec. An in-flight owner releases
	 * its references at finish, without blocking the competing pass.
	 */
	if (!route || t->background != !!current_is_kswapd() ||
	    !!sc->proactive != !!(t->quota && t->quota->proactive)) {
		if (!t->quota || age_only)
			goto skip;
		if (t->quota->running) {
			ub_quota_detach(t);
			goto skip;
		}
		reason = UP_BG_STOP_ROUTE;
	}
	/* A file-only pass may never authorize an anonymous allocation.
	 * A trim ticket cannot consume a weighted or active pass either.
	 */
	if (reason != UP_BG_STOP_ROUTE) {
		if (t->quota && t->quota->paired) {
			if (!trim && !anon_pass)
				reason = UP_BG_STOP_WEIGHT;
		} else if (trim != !!(t->quota && t->quota->trim) || (anon_pass && !fractional)) {
			reason = UP_BG_STOP_WEIGHT;
		} else if (anon_pass) {
			reason = UP_BG_STOP_CAP_ZERO;
		}
	}
	if (age_only && (!t->quota || !t->quota->early))
		goto skip;
	if (t->quota) {
		if (t->quota->running || t->quota->closing)
			goto skip;
		if (!reason && (!a || !f) && !t->quota->plan)
			reason = UP_BG_STOP_EMPTY;
		if (!reason)
			reason = ub_quota_take(t, sc, nr, caps);
		if (reason) {
			/* A native pass must not contend with our unused
			 * nominations for pageout and mapping removal.
			 */
			if (!ub_quota_detach(t))
				goto skip;
			if (!t->quota->late && (t->pooled || t->quota->paired || t->quota->deep || t->quota->file_only ||
			    (t->background && t->quota->quad && t->windows == UP_COMPACT_WINDOWS)))
				ub_bg_record_stop(t, reason, sc, nr, caps);
			kref_get(&t->refs);
			spin_unlock(lock);
			ub_quota_release(t);
			kref_put(&t->refs, ub_ticket_put);
			return NULL;
		}
		spin_unlock(lock);
		return t;
	}
	if (reason || !a || !f || a + f < 4 || a + f > SWAP_CLUSTER_MAX)
		goto skip;
	m = &t->mix;
	total = a + f;
	file = DIV_ROUND_CLOSEST(total * m->file.selected, 32U);
	anon = total - file;
	if (!anon || !file || anon > caps[0] || file > caps[1] ||
	    anon > m->anon.selected || file > m->file.selected)
		goto skip;
	kref_get(&t->refs);
	m->before_anon = a;
	m->before_file = f;
	m->cap_anon = min_t(unsigned long, caps[0], U32_MAX);
	m->cap_file = min_t(unsigned long, caps[1], U32_MAX);
	m->priority = sc->priority;
	m->anon.taken = anon;
	m->file.taken = file;
	m->anon.queued -= anon;
	m->file.queued -= file;
	t->stats.taken = total;
	t->head = t->stats.selected;
	WRITE_ONCE(t->stats.queued, 0);
	spin_unlock(lock);

	/* The reservation owns the entire array. Drop both unused tails
	 * before scanning to avoid interfering with later native reclaim.
	 */
	for (i = anon; i < m->anon.selected; i++)
		folio_put(t->pages[i]);
	for (i = m->anon.selected + file; i < 32; i++)
		folio_put(t->pages[i]);
	nr[LRU_INACTIVE_ANON] = anon;
	nr[LRU_INACTIVE_FILE] = file;
	return t;
skip:
	spin_unlock(lock);
	return NULL;
}

static noinline unsigned long ub_mix_run(struct ub_ticket *t, struct lruvec *lv,
					 struct scan_control *sc, enum lru_list lru,
					 unsigned long n)
{
	bool file = is_file_lru(lru);
	struct up_pre_stats *s = file ? &t->mix.file : &t->mix.anon;
	struct folio **pages = t->pages + (file ? t->mix.anon.selected : 0);
	unsigned int i, isolated = 0, pageout = 0;
	unsigned long got = shrink_inactive_list(n, lv, sc, lru, pages, &pageout);

	for (i = 0; i < n; i++) {
		if (pages[i])
			folio_put(pages[i]);
		else
			isolated++;
	}
	/* A fatal signal while throttled can return a synthetic cluster. */
	if (!isolated)
		got = 0;
	ub_registry_lock();
	s->isolated = isolated;
	s->reclaimed = got;
	s->direct = n;
	t->mix.pageout += pageout;
	t->stats.direct += n;
	ub_registry_unlock();
	if (file) {
		wake_up_interruptible_poll(&t->notifications, EPOLLPRI);
		kref_put(&t->refs, ub_ticket_put);
	}
	return got;
}
