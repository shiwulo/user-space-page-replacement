// SPDX-License-Identifier: GPL-2.0
/* One privileged producer/consumer pair per registered range pair.
 * User indices live on a separate writable page. No index supplied by
 * userspace is trusted for indexing or determining an allocation size.
 */
static struct ub_ring_image *ub_ring_alloc_image(const struct ub_region *r)
{
	unsigned long anon = (r->end - r->start) >> PAGE_SHIFT;
	unsigned long file = (r->file_end - r->file_start) >> PAGE_SHIFT;
	struct ub_ring_image *img;
	size_t n, words;

	if ((!anon && !file) || anon > UP_MGLRU_PAGES || file > UP_MGLRU_PAGES)
		return NULL;
	n = anon + file;
	/* Store both address rows first to keep every u64 aligned, even
	 * when one of the two registrations has an odd number of pages.
	 */
	words = n + DIV_ROUND_UP(n * sizeof(u16), sizeof(u64));
	img = vzalloc(struct_size(img, storage, words));
	if (!img)
		return NULL;
	img->pages[0] = anon;
	img->pages[1] = file;
	if (anon) {
		img->phys[0] = img->storage;
		img->state[0] = (u16 *)(img->storage + n);
	}
	if (file) {
		img->phys[1] = img->storage + anon;
		img->state[1] = (u16 *)(img->storage + n) + anon;
	}
	return img;
}

enum ub_job_phase {
	UB_JOB_IDLE,
	UB_JOB_ARMED,
	UB_JOB_RUNNING,
};

/* Values only. No swap device, cache or mm_users reference survives. */
struct ub_drain {
	u64 seq;
	unsigned long expires;
	u32 pending;
	bool paired;
	u16 slot[UP_MGLRU_BATCH];
	swp_entry_t entry[UP_MGLRU_BATCH];
};

struct ub_ring {
	struct file *owner;
	struct ub_mglru_scope *scope;
	struct up_ring_cq *cq;
	struct up_ring_sq *sq;
	struct ub_ring_image *last, *next;
	struct ub_ring_job *job;
	struct ub_drain drain;
	struct delayed_work timeout;
	enum ub_job_phase phase;
	u64 generation, armed_generation;
	bool sampling;
	struct up_ring_peek peek;
	DECLARE_BITMAP(peek_young, UP_MGLRU_PAGES);
	u32 peek_index, peek_batches;
	bool replaced, coolable;
};

static int ub_ring_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct ub_ring *b = file->private_data;
	unsigned long len = vma->vm_end - vma->vm_start;
	void *area;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!ub_mglru_current(b->scope))
		return -ESTALE;
	if (!(vma->vm_flags & VM_SHARED) || !(vma->vm_flags & VM_READ) ||
	    (vma->vm_flags & VM_EXEC))
		return -EINVAL;
	if (vma->vm_pgoff == 0 && len == PAGE_ALIGN(sizeof(*b->cq))) {
		if (vma->vm_flags & VM_WRITE)
			return -EACCES;
		vm_flags_clear(vma, VM_MAYWRITE);
		area = b->cq;
	} else if (vma->vm_pgoff == UP_RING_SQ_PGOFF &&
		   len == PAGE_ALIGN(sizeof(*b->sq))) {
		area = b->sq;
	} else {
		return -EINVAL;
	}
	vm_flags_mod(vma, VM_DONTCOPY | VM_DONTEXPAND | VM_DONTDUMP, VM_MAYEXEC);
	return remap_vmalloc_range(vma, area, 0);
}

static __poll_t ub_ring_poll(struct file *file, poll_table *wait)
{
	struct ub_ring *b = file->private_data;
	struct ub_mglru_scope *s = b->scope;
	unsigned long flags;
	u32 used, posted;
	enum ub_job_phase phase;
	bool busy;
	__poll_t mask = 0;

	poll_wait(file, &s->changed, wait);
	if (!capable(CAP_SYS_ADMIN) || !ub_mglru_current(s))
		return EPOLLHUP | EPOLLERR;
	/* A consumer can advance cq_head as soon as tail is published. */
	spin_lock_irqsave(&s->change_lock, flags);
	used = b->cq->tail - smp_load_acquire(&b->sq->cq_head);
	posted = smp_load_acquire(&b->sq->tail) - b->cq->sq_head;
	phase = READ_ONCE(b->phase);
	busy = phase != UB_JOB_IDLE;
	/* A fork during handoff can invalidate the owner's PTEs before
	 * the consumer has asked for an inventory. Its first full sample
	 * already includes these changes. Do not race its initial timer.
	 */
	if (used || (!busy && b->sampling && s->generation != b->generation))
		mask |= EPOLLIN | EPOLLRDNORM;
	/* A stale, unclaimed batch cannot pass ub_charge_isolate().
	 * Let an interested daemon cancel and resample early. Claim
	 * can race this hint. A running job may cause its own CLEARs.
	 */
	if (phase == UB_JOB_ARMED && s->generation != b->armed_generation)
		mask |= EPOLLPRI;
	spin_unlock_irqrestore(&s->change_lock, flags);
	if (used > UP_RING_CQ_SIZE || posted > UP_RING_SQ_SIZE)
		return EPOLLERR;
	if (READ_ONCE(b->cq->flags) & UP_RING_OVERFLOW)
		return mask | EPOLLERR;
	if (!busy && posted < UP_RING_SQ_SIZE)
		mask |= EPOLLOUT | EPOLLWRNORM;
	return mask;
}

/* Index arithmetic is modulo 2^32. The kernel owns both indices used
 * to access the arrays. The terminal stores publish whole batches.
 */
static struct up_ring_event *ub_ring_event(struct ub_ring *b, u32 pos, u64 seq, u16 op)
{
	struct up_ring_event *e = &b->cq->event[pos & (UP_RING_CQ_SIZE - 1)];

	memset(e, 0, sizeof(*e));
	e->seq = seq;
	e->op = op;
	return e;
}

static int ub_ring_overflow(struct ub_ring *b)
{
	unsigned long flags;

	spin_lock_irqsave(&b->scope->change_lock, flags);
	b->scope->watch.seq = 0;
	spin_unlock_irqrestore(&b->scope->change_lock, flags);
	b->drain.pending = 0;
	b->scope->ready = 0;
	b->cq->overflows++;
	smp_store_release(&b->cq->flags, UP_RING_OVERFLOW);
	return -ENOSPC;
}

static int ub_ring_refresh(struct ub_ring *b, u32 free, bool resync, u32 sq_tail)
{
	struct ub_mglru_scope *s = b->scope;
	struct ub_ring_image *out = b->next;
	struct up_ring_event *e;
	u32 tail = b->cq->tail, start = tail;
	unsigned long flags;
	u64 generation;
	bool full;
	int rc;

	b->drain.pending = 0;
	spin_lock_irqsave(&s->change_lock, flags);
	s->watch.seq = 0;
	b->sampling = true;
	generation = s->generation;
	rc = s->invalidating ? -EAGAIN : 0;
	spin_unlock_irqrestore(&s->change_lock, flags);
	if (rc)
		return rc;

	rc = ub_mglru_sample(s, out);
	if (rc)
		return rc;

	full = resync || !b->last->seq || out->seq != b->last->seq + 1;

	/* Leave room for END. A partially built batch is never published. */
	if (free < 2)
		return ub_ring_overflow(b);
	e = ub_ring_event(b, tail++, out->seq, UP_RING_BEGIN);
	e->begin.full = full;
	memcpy(e->begin.pages, out->pages, sizeof(out->pages));
	for (unsigned int t = 0; t < 2; t++) {
		for (unsigned int i = 0; i < out->pages[t]; i++) {
			u16 slot = t * UP_MGLRU_PAGES + i;
			u16 old = full ? 0 : b->last->state[t][i];
			u16 state = out->state[t][i];
			u64 phys = out->phys[t][i];

			if (old == state && (full || phys == b->last->phys[t][i]))
				continue;
			if (tail - start >= free - 1)
				return ub_ring_overflow(b);
			e = ub_ring_event(b, tail++, out->seq, !state ? UP_RING_DEL :
					  old ? UP_RING_MOD : UP_RING_ADD);
			e->slot = slot;
			e->state = state;
			e->page.phys_addr = phys;
		}
	}
	e = ub_ring_event(b, tail++, out->seq, UP_RING_END);
	e->end.changes = tail - start - 2;

	spin_lock_irqsave(&s->change_lock, flags);
	if (!ub_mglru_current(s)) {
		rc = -ESTALE;
	} else if (s->invalidating || generation != s->generation) {
		rc = -EAGAIN;
	} else {
		s->ready = out->seq;
		WRITE_ONCE(b->generation, generation);
		swap(b->last, b->next);
		if (resync)
			smp_store_release(&b->cq->sq_head, sq_tail);
		WRITE_ONCE(b->cq->flags, 0);
		smp_store_release(&b->cq->tail, tail);
	}
	spin_unlock_irqrestore(&s->change_lock, flags);
	return rc;
}

#include "upager_charge.inc"
#include "upager_replace.inc"
#include "upager_drain.inc"

static int ub_ring_enter(struct ub_ring *b, u32 free, u32 posted, bool drain)
{
	struct ub_mglru_scope *s = b->scope;
	struct up_mglru_result *result = &s->result;
	struct up_mglru_apply req;
	struct up_ring_event *e;
	u32 head = b->cq->sq_head, tail = b->cq->tail;
	unsigned long flags;
	int rc;

	if (!posted)
		return -EAGAIN;
	if (!free)
		return ub_ring_overflow(b);
	/* A racing writer can submit garbage. Validate only the private
	 * snapshot and never fetch the command again after validation.
	 */
	memcpy(&req, &b->sq->cmd[head & (UP_RING_SQ_SIZE - 1)], sizeof(req));
	barrier();
	if (drain) {
		rc = ub_ring_drain(b, &req);
		ub_path(true, "route=drain seq=%llu count=%u rc=%d isolated=%08x freed=%08x",
			req.seq, req.count, rc, rc ? 0 : result->isolated,
			rc ? 0 : result->reclaimed);
	} else {
		spin_lock_irqsave(&s->change_lock, flags);
		rc = (s->invalidating || b->generation != s->generation) ? -ESTALE : 0;
		spin_unlock_irqrestore(&s->change_lock, flags);
		if (!rc)
			rc = ub_mglru_apply(s, &req, b->last, b->generation);
	}
	e = ub_ring_event(b, tail, req.seq, UP_RING_DONE);
	e->done.status = rc;
	e->done.count = req.count <= UP_MGLRU_BATCH ? req.count : 0;
	if (!rc) {
		e->done.isolated = result->isolated;
		e->done.pageout = result->pageout;
		e->done.reclaimed = result->reclaimed;
		e->done.recent = result->recent;
	}
	spin_lock_irqsave(&s->change_lock, flags);
	if (drain && !b->drain.pending)
		s->watch.seq = 0;
	smp_store_release(&b->cq->sq_head, head + 1);
	smp_store_release(&b->cq->tail, tail + 1);
	spin_unlock_irqrestore(&s->change_lock, flags);
	return 0;
}

/* Match the registered ranges against the mm bound to this ring.
 * Equal endpoint PFNs alone do not exclude an intervening invalidation.
 */
static int ub_ring_check_scope(struct ub_ring *b, void __user *arg)
{
	struct ub_mglru_scope *s = b->scope;
	struct ub_region *r = s->region;
	struct up_ring_scope q;
	struct task_struct *owner;
	unsigned long flags;
	bool match;
	int rc = -ESTALE;

	if (copy_from_user(&q, arg, sizeof(q)))
		return -EFAULT;
	if (!q.seq || !q.owner_tgid || q.generation)
		return -EINVAL;
	rcu_read_lock();
	owner = rcu_dereference(current->real_parent);
	task_lock(owner);
	match = owner->mm == r->mm && task_tgid_vnr(owner) == q.owner_tgid;
	task_unlock(owner);
	rcu_read_unlock();
	if (!match || q.anon_start != r->start || !r->mapping_file ||
	    q.file_start != r->file_start)
		return -ESTALE;

	mutex_lock(&r->lock);
	if (ub_ring_phase(b) != UB_JOB_IDLE) {
		rc = -EBUSY;
	} else {
		spin_lock_irqsave(&s->change_lock, flags);
		if (ub_mglru_current(s) && b->last->seq == q.seq &&
		    s->ready == q.seq && !s->invalidating &&
		    b->generation == s->generation) {
			q.generation = b->generation;
			rc = 0;
		}
		spin_unlock_irqrestore(&s->change_lock, flags);
	}
	mutex_unlock(&r->lock);
	if (!rc && copy_to_user(arg, &q, sizeof(q)))
		return -EFAULT;
	return rc;
}

#include "upager_rejoin.inc"

/* The region mutex still protects last. A successful CANCEL is tied to
 * the inventory that was withdrawn, not the next successful refresh.
 */
static void ub_trace_file_cmd(struct ub_ring *b, unsigned int cmd, int rc, u32 index,
			      u32 batches, u32 marked)
{
	/* Four paired charges already take 15 records. Mark the extension
	 * so a replay can distinguish a longer trace from the old cutoff.
	 */
	enum { limit = 32 };
	static atomic_t remaining = ATOMIC_INIT(limit);
	int left = atomic_dec_if_positive(&remaining);
	int sample = limit - left;

	if (left < 0)
		return;
	if (sample == 16)
		pr_info("UP_CHARGE ring_limit=%d\n", limit);
	/* Log the caller's captured cursor. A competing claim could already
	 * have advanced the live one by the time this message is emitted.
	 */
	if (cmd == UP_RING_COOL_RUN)
		pr_info("UP_CHARGE ring sample=%d tid=%d cgid=%llu op=%u seq=%llu rc=%d index=%u batches=%u marked=%u\n",
			sample, current->pid, cgroup_id(b->scope->memcg->css.cgroup),
			_IOC_NR(cmd), b->last->seq, rc, index, batches, marked);
	else if (cmd == UP_RING_PEEK_RUN || cmd == UP_RING_REPLACE_RUN ||
		 cmd == UP_RING_REPLACE_TRIM || cmd == UP_RING_REPLACE_SPARE)
		pr_info("UP_CHARGE ring sample=%d tid=%d cgid=%llu op=%u seq=%llu rc=%d index=%u batches=%u\n",
			sample, current->pid, cgroup_id(b->scope->memcg->css.cgroup),
			_IOC_NR(cmd), b->last->seq, rc, index, batches);
	else
		pr_info("UP_CHARGE ring sample=%d tid=%d cgid=%llu op=%u seq=%llu rc=%d\n",
			sample, current->pid, cgroup_id(b->scope->memcg->css.cgroup),
			_IOC_NR(cmd), b->last->seq, rc);
}

static long ub_ring_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ub_ring *b = file->private_data;
	struct ub_mglru_scope *s = b->scope;
	bool arm = cmd == UP_RING_ARM || cmd == UP_RING_ARM_SWAP ||
		   cmd == UP_RING_ARM_BG || cmd == UP_RING_ARM_BG_SWAP ||
		   cmd == UP_RING_ARM_FILE_RUN || cmd == UP_RING_ARM_SWAP_SPARE ||
		   cmd == UP_RING_ARM_SWAP_FILE;
	u32 spare = U32_MAX, file_spare = 0;
	u32 used, posted, sq_tail;
	u32 index = 0, batches = 0, marked = 0;
	bool rejoin = false;
	int rc;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (cmd == UP_RING_CHECK_SCOPE)
		return ub_ring_check_scope(b, (void __user *)arg);
	if (cmd == UP_RING_REPLACE_SPARE) {
		struct up_ring_run_spare req;

		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		index = req.run.index;
		batches = req.run.batches;
		mutex_lock(&s->region->lock);
		rc = ub_ring_replace_spare(b, &req);
		goto out;
	}
	if (cmd == UP_RING_COOL_RUN) {
		struct up_ring_run_cool __user *q = (void __user *)arg;
		struct up_ring_run_cool *sample;

		sample = kzalloc(sizeof(*sample), GFP_KERNEL);
		if (!sample)
			return -ENOMEM;
		if (copy_from_user(sample, q, offsetof(struct up_ring_run_cool, marked)) ||
		    fault_in_safe_writeable((char __user *)q, sizeof(*q))) {
			kfree(sample);
			return -EFAULT;
		}
		index = sample->index;
		batches = sample->batches;
		mutex_lock(&s->region->lock);
		rc = ub_ring_cool_run(b, sample);
		if (!rc && static_branch_unlikely(&upager_trace_max))
			for (unsigned int i = 0; i < ARRAY_SIZE(sample->marked); i++)
				marked += hweight64(sample->marked[i]);
		if (!rc && copy_to_user_nofault(q, sample, sizeof(*q)))
			rc = -EFAULT;
		kfree(sample);
		goto out;
	}
	if (cmd == UP_RING_PEEK_RUN || cmd == UP_RING_REPLACE_RUN || cmd == UP_RING_REPLACE_TRIM) {
		struct up_ring_run_peek __user *q = (void __user *)arg;
		struct up_ring_run_replace req;
		u64 seq = 0;

		if (cmd != UP_RING_PEEK_RUN) {
			if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
				return -EFAULT;
		} else if (get_user(req.index, &q->index) || get_user(req.batches, &q->batches) ||
			   get_user(seq, &q->view.seq) ||
			   fault_in_safe_writeable((char __user *)&q->view, sizeof(q->view))) {
			return -EFAULT;
		}
		index = req.index;
		batches = req.batches;
		mutex_lock(&s->region->lock);
		if (req.index >= req.batches || req.batches > UP_RING_FILE_RUN_MAX)
			rc = -EINVAL;
		else if (cmd == UP_RING_PEEK_RUN)
			rc = ub_ring_peek_at(b, seq, req.index, req.batches, &q->view);
		else
			rc = ub_ring_replace_run(b, &req, cmd == UP_RING_REPLACE_TRIM, 0);
		goto out;
	}
	if (cmd == UP_RING_PEEK || cmd == UP_RING_REPLACE) {
		struct up_mglru_apply req;
		struct up_ring_peek __user *query = (void __user *)arg;
		u64 seq = 0;

		if (cmd == UP_RING_REPLACE) {
			if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
				return -EFAULT;
		} else if (get_user(seq, &query->seq) ||
			   fault_in_safe_writeable((char __user *)query, sizeof(*query))) {
			return -EFAULT;
		}
		mutex_lock(&s->region->lock);
		if (cmd == UP_RING_PEEK)
			rc = ub_ring_peek(b, seq, query);
		else
			rc = ub_ring_replace(b, &req);
		goto out;
	}
	if (cmd == UP_RING_ARM_SWAP_SPARE) {
		struct up_ring_swap_spare swap;

		if (copy_from_user(&swap, (void __user *)arg, sizeof(swap)))
			return -EFAULT;
		if (swap.reserved)
			return -EINVAL;
		spare = swap.slot;
	} else if (cmd == UP_RING_ARM_SWAP_FILE) {
		struct up_ring_swap_file pair;

		if (copy_from_user(&pair, (void __user *)arg, sizeof(pair)))
			return -EFAULT;
		if ((pair.flags & ~UP_RING_SWAP_FILE_SPARE) || (!pair.flags && pair.slot) ||
		    pair.slot >= UP_MGLRU_PAGES || pair.reserved)
			return -EINVAL;
		file_spare = pair.file_spare;
		if (pair.flags)
			spare = pair.slot;
	} else if (arg) {
		return -EINVAL;
	}
	if (cmd != UP_RING_REFRESH && cmd != UP_RING_RESYNC && cmd != UP_RING_ENTER &&
	    cmd != UP_RING_CANCEL && cmd != UP_RING_DRAIN && !arm)
		return -ENOTTY;
	mutex_lock(&s->region->lock);
	if (cmd == UP_RING_CANCEL) {
		rc = ub_ring_cancel(b);
		goto out;
	}
	if (ub_ring_phase(b) != UB_JOB_IDLE) {
		rc = -EBUSY;
		goto out;
	}
	used = b->cq->tail - smp_load_acquire(&b->sq->cq_head);
	sq_tail = smp_load_acquire(&b->sq->tail);
	posted = sq_tail - b->cq->sq_head;
	if (!ub_mglru_current(s)) {
		rc = -ESTALE;
	} else if (used > UP_RING_CQ_SIZE || posted > UP_RING_SQ_SIZE) {
		rc = -EINVAL;
	} else if (cmd == UP_RING_DRAIN && b->drain.pending && b->drain.paired && used) {
		rc = -EBUSY;
	} else if (cmd == UP_RING_RESYNC) {
		if (used) {
			rc = -EBUSY;
		} else {
			rc = ub_ring_refresh(b, UP_RING_CQ_SIZE, true, sq_tail);
		}
	} else if (b->cq->flags & UP_RING_OVERFLOW) {
		rc = -ENOSPC;
	} else if (arm) {
		rc = ub_ring_arm(file, UP_RING_CQ_SIZE - used, posted, cmd, spare, file_spare);
		ub_path(true, "route=arm op=%u posted=%u rc=%d", _IOC_NR(cmd), posted, rc);
	} else if (cmd == UP_RING_ENTER || cmd == UP_RING_DRAIN) {
		rc = ub_ring_enter(b, UP_RING_CQ_SIZE - used, posted, cmd == UP_RING_DRAIN);
	} else {
		rc = ub_ring_refresh(b, UP_RING_CQ_SIZE - used, false, sq_tail);
		if (ub_rejoin_needed(static_branch_unlikely(&ub_lru_rejoin),
				     cmd, rc, s->waiting_count))
			rejoin = ub_rejoin_prepare(b);
	}
out:
	if (static_branch_unlikely(&upager_trace_max) &&
	    (cmd == UP_RING_CANCEL || cmd == UP_RING_REFRESH ||
	     cmd == UP_RING_RESYNC || cmd == UP_RING_ARM ||
	     cmd == UP_RING_PEEK || cmd == UP_RING_REPLACE ||
	     cmd == UP_RING_ARM_FILE_RUN || cmd == UP_RING_PEEK_RUN ||
	     cmd == UP_RING_REPLACE_RUN || cmd == UP_RING_REPLACE_TRIM ||
	     cmd == UP_RING_COOL_RUN || cmd == UP_RING_REPLACE_SPARE ||
	     cmd == UP_RING_ARM_SWAP || cmd == UP_RING_ARM_SWAP_SPARE ||
	     cmd == UP_RING_ARM_SWAP_FILE || cmd == UP_RING_DRAIN))
		ub_trace_file_cmd(b, cmd, rc, index, batches, marked);
	mutex_unlock(&s->region->lock);
	if (rejoin)
		ub_rejoin_submit();
	wake_up_interruptible_poll(&s->changed, EPOLLIN | EPOLLOUT | EPOLLERR);
	return rc;
}

static void ub_ring_free(struct ub_ring *b)
{
	kfree(b->job);
	vfree(b->cq);
	vfree(b->sq);
	vfree(b->last);
	vfree(b->next);
	kfree(b);
}

static int ub_ring_release(struct inode *inode, struct file *file)
{
	struct ub_ring *b = file->private_data;
	struct ub_mglru_scope *s = b->scope;
	unsigned long flags;

	cancel_delayed_work_sync(&b->timeout);
	ub_ring_unpublish(b);
	mutex_lock(&s->region->lock);
	spin_lock_irqsave(&s->change_lock, flags);
	s->watch.seq = 0;
	spin_unlock_irqrestore(&s->change_lock, flags);
	s->ready = 0;
	s->ring_open = false;
	mutex_unlock(&s->region->lock);
	fput(b->owner);
	ub_ring_free(b);
	return 0;
}

static const struct file_operations ub_ring_ops = {
	.mmap = ub_ring_mmap,
	.poll = ub_ring_poll,
	.unlocked_ioctl = ub_ring_ioctl,
	.release = ub_ring_release,
};

static int ub_ring_open(struct file *owner)
{
	struct ub_region *r = owner->private_data;
	struct ub_mglru_scope *s = r->mglru;
	struct ub_ring *b;
	int fd;

	lockdep_assert_held(&r->lock);
	if (current->mm != r->mm)
		return -EXDEV;
	if (!ub_mglru_current(s))
		return -ESTALE;
	if (s->ring_open)
		return -EBUSY;
	b = kzalloc(sizeof(*b), GFP_KERNEL);
	if (!b)
		return -ENOMEM;
	b->cq = vmalloc_user(PAGE_ALIGN(sizeof(*b->cq)));
	b->sq = vmalloc_user(PAGE_ALIGN(sizeof(*b->sq)));
	b->last = ub_ring_alloc_image(r);
	b->next = ub_ring_alloc_image(r);
	b->job = kzalloc(sizeof(*b->job), GFP_KERNEL);
	if (!b->cq || !b->sq || !b->last || !b->next || !b->job) {
		ub_ring_free(b);
		return -ENOMEM;
	}
	INIT_DELAYED_WORK(&b->timeout, ub_ring_expire);
	b->cq->version = UP_RING_VERSION;
	b->cq->nid = s->nid;
	b->generation = READ_ONCE(s->generation);
	b->scope = s;
	b->owner = get_file(owner);
	fd = anon_inode_getfd("[upager-ring]", &ub_ring_ops, b, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		fput(b->owner);
		ub_ring_free(b);
	} else {
		s->ring_open = true;
		s->ready = 0;
	}
	return fd;
}

#ifdef CONFIG_UPAGER_MGLRU_KUNIT_TEST
#include "upager_ring_test.inc"
#endif
