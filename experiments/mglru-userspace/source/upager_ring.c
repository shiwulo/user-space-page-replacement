// SPDX-License-Identifier: GPL-2.0
/* Reusable userspace client for the MGLRU shared-memory CQ/SQ ring ABI. */
#define _POSIX_C_SOURCE 200809L
#include "upager_ring.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define PAMAP_SIZE 32768U
#define PAMAP_MASK (PAMAP_SIZE - 1U)

struct pa_map {
	uint64_t key[PAMAP_SIZE];
	int32_t slot[PAMAP_SIZE];	/* -1 = empty */
};

enum up_arm_flavor {
	UPR_ARM_NONE = 0,
	UPR_ARM_FILE = 1,
	UPR_ARM_SWAP = 2,
	UPR_ARM_BG = 3,
	UPR_ARM_BG_SWAP = 4,
	UPR_ARM_FILE_RUN = 5,
	UPR_ARM_SWAP_SPARE = 6,
	UPR_ARM_SWAP_FILE = 7,
};

struct up_ring_client {
	int fd;
	bool owns_fd, owns_mmap, have_epoch, revoked, last_full, armed, can_drain;
	bool discard_pending;
	enum up_arm_flavor arm_flavor;
	uint32_t run_count, run_index;
	uint16_t spare_slot; /* Raw file slot for FILE_RUN or the file half of SWAP_FILE. */
	uint16_t swap_spare_tag;
	struct up_ring_event paired_file_done;
	/* Packed effective slots eligible for the current spare ARM's DRAIN.
	 * A later failed submission may already have reused armed_req[]. */
	struct up_mglru_apply swap_drain;
	bool run_replaced, cool_requested;
	/* ARM releases SQ storage before the corresponding DONEs arrive. */
	struct up_mglru_apply armed_req[UP_RING_FILE_RUN_MAX];
	size_t page_sz, cq_map_len, sq_map_len;
	const struct up_ring_cq *cq;
	struct up_ring_sq *sq;
	struct up_ring_ops ops;
	bool custom_ops;
	uint32_t cq_head, sq_tail;
	struct up_mglru_epoch epoch;
	uint64_t slot_pa[UPR_SLOTS];
	uint64_t slot_since[UPR_SLOTS];
	struct pa_map pamap;
	struct up_ring_stats st;
};

static uint32_t load_acq_u32(const __u32 *p)
{
	return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

static void store_rel_u32(__u32 *p, uint32_t v)
{
	__atomic_store_n(p, v, __ATOMIC_RELEASE);
}

static uint64_t mix_pa(uint64_t x)
{
	x += 0x9e3779b97f4a7c15ULL;
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
	x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
	return x ^ (x >> 31);
}

static void pamap_clear(struct pa_map *m)
{
	memset(m->slot, 0xff, sizeof(m->slot));
}

static int32_t pamap_get(const struct pa_map *m, uint64_t pa)
{
	uint32_t i = (uint32_t)mix_pa(pa) & PAMAP_MASK;

	while (m->slot[i] >= 0) {
		if (m->key[i] == pa)
			return m->slot[i];
		i = (i + 1U) & PAMAP_MASK;
	}
	return -1;
}

static int32_t pamap_put(struct pa_map *m, uint64_t pa, int32_t slot)
{
	uint32_t i = (uint32_t)mix_pa(pa) & PAMAP_MASK;

	while (m->slot[i] >= 0) {
		if (m->key[i] == pa) {
			int32_t prev = m->slot[i];

			m->slot[i] = slot;
			return prev;
		}
		i = (i + 1U) & PAMAP_MASK;
	}
	m->key[i] = pa;
	m->slot[i] = slot;
	return -1;
}

static void pamap_del(struct pa_map *m, uint64_t pa)
{
	uint32_t i = (uint32_t)mix_pa(pa) & PAMAP_MASK, j;

	while (m->slot[i] >= 0 && m->key[i] != pa)
		i = (i + 1U) & PAMAP_MASK;
	if (m->slot[i] < 0)
		return;
	m->slot[i] = -1;
	j = i;
	for (;;) {
		uint32_t k;

		j = (j + 1U) & PAMAP_MASK;
		if (m->slot[j] < 0)
			return;
		k = (uint32_t)mix_pa(m->key[j]) & PAMAP_MASK;
		if ((i <= j) ? (i < k && k <= j) : (i < k || k <= j))
			continue;
		m->key[i] = m->key[j];
		m->slot[i] = m->slot[j];
		m->slot[j] = -1;
		i = j;
	}
}

static size_t page_round(size_t n, size_t psz)
{
	return (n + psz - 1U) & ~(psz - 1U);
}

static int neg_errno(void)
{
	return errno > 0 ? -errno : -EIO;
}

static int call_refresh(struct up_ring_client *r)
{
	if (r->custom_ops)
		return r->ops.refresh ? r->ops.refresh(r->ops.priv) : -ENOTTY;
	return ioctl(r->fd, UP_RING_REFRESH, 0UL) < 0 ? neg_errno() : 0;
}

static int call_resync(struct up_ring_client *r)
{
	if (r->custom_ops)
		return r->ops.resync ? r->ops.resync(r->ops.priv) : -ENOTTY;
	return ioctl(r->fd, UP_RING_RESYNC, 0UL) < 0 ? neg_errno() : 0;
}

static int call_enter(struct up_ring_client *r)
{
	if (r->custom_ops)
		return r->ops.enter ? r->ops.enter(r->ops.priv) : -ENOTTY;
	return ioctl(r->fd, UP_RING_ENTER, 0UL) < 0 ? neg_errno() : 0;
}

static int call_arm(struct up_ring_client *r)
{
	if (r->custom_ops)
		return r->ops.arm ? r->ops.arm(r->ops.priv) : -ENOTTY;
	return ioctl(r->fd, UP_RING_ARM, 0UL) < 0 ? neg_errno() : 0;
}

static int call_arm_swap(struct up_ring_client *r)
{
	if (r->custom_ops)
		return r->ops.arm_swap ? r->ops.arm_swap(r->ops.priv) : -ENOTTY;
	return ioctl(r->fd, UP_RING_ARM_SWAP, 0UL) < 0 ? neg_errno() : 0;
}

static int call_arm_bg(struct up_ring_client *r)
{
	if (r->custom_ops)
		return r->ops.arm_bg ? r->ops.arm_bg(r->ops.priv) : -ENOTTY;
	return ioctl(r->fd, UP_RING_ARM_BG, 0UL) < 0 ? neg_errno() : 0;
}

static int call_arm_bg_swap(struct up_ring_client *r)
{
	if (r->custom_ops)
		return r->ops.arm_bg_swap ? r->ops.arm_bg_swap(r->ops.priv) : -ENOTTY;
	return ioctl(r->fd, UP_RING_ARM_BG_SWAP, 0UL) < 0 ? neg_errno() : 0;
}

static int call_drain(struct up_ring_client *r)
{
	if (r->custom_ops)
		return r->ops.drain ? r->ops.drain(r->ops.priv) : -ENOTTY;
	return ioctl(r->fd, UP_RING_DRAIN, 0UL) < 0 ? neg_errno() : 0;
}

static int call_cancel(struct up_ring_client *r)
{
	if (r->custom_ops)
		return r->ops.cancel ? r->ops.cancel(r->ops.priv) : -ENOTTY;
	return ioctl(r->fd, UP_RING_CANCEL, 0UL) < 0 ? neg_errno() : 0;
}

static int call_poll_revents(struct up_ring_client *r, int *revents_out)
{
	struct pollfd pfd;
	int rc;

	if (r->custom_ops && r->ops.check_poll)
		return r->ops.check_poll(r->ops.priv, revents_out);
	if (r->fd < 0) {
		*revents_out = 0;
		return 0;
	}
	pfd.fd = r->fd;
	pfd.events = POLLIN | POLLOUT;
	pfd.revents = 0;
	rc = poll(&pfd, 1, 0);
	if (rc < 0)
		return neg_errno();
	*revents_out = pfd.revents;
	return 0;
}

static int check_ring_bounds(struct up_ring_client *r, uint32_t *cq_tail_out,
			     uint32_t *sq_head_out)
{
	uint32_t cq_tail = load_acq_u32(&r->cq->tail);
	uint32_t sq_head = load_acq_u32(&r->cq->sq_head);

	if ((cq_tail - r->cq_head) > UP_RING_CQ_SIZE ||
	    (r->sq_tail - sq_head) > UP_RING_SQ_SIZE) {
		r->st.proto_errors++;
		return -EPROTO;
	}
	if (cq_tail_out)
		*cq_tail_out = cq_tail;
	if (sq_head_out)
		*sq_head_out = sq_head;
	return 0;
}

static int guard_not_armed(struct up_ring_client *r)
{
	if (r->armed) {
		r->st.armed_busy_rejects++;
		return -EBUSY;
	}
	return 0;
}

static void mark_revoked(struct up_ring_client *r)
{
	r->can_drain = false;
	if (!r->revoked) {
		r->revoked = true;
		r->st.revokes++;
	}
}

static void drop_slot_pa(struct up_ring_client *r, uint16_t slot)
{
	uint64_t old_pa = r->slot_pa[slot];

	if (old_pa) {
		pamap_del(&r->pamap, old_pa);
		r->slot_pa[slot] = 0;
		r->slot_since[slot] = 0;
	}
}

static void set_slot_pa(struct up_ring_client *r, uint16_t slot, uint64_t pa)
{
	int32_t prev;

	if (pa == r->slot_pa[slot])
		return;
	drop_slot_pa(r, slot);
	if (!pa)
		return;
	prev = pamap_put(&r->pamap, pa, (int32_t)slot);
	if (prev >= 0 && (uint16_t)prev != slot) {
		r->slot_pa[prev] = 0;
		r->slot_since[prev] = 0;
	}
	r->slot_pa[slot] = pa;
	r->slot_since[slot] = r->epoch.seq;
}

/* Consume one atomic BEGIN .. END unit starting at r->cq_head. */
static int consume_one_batch(struct up_ring_client *r, uint32_t cq_tail)
{
	uint32_t pos = r->cq_head;
	struct up_ring_event beg = r->cq->event[pos & (UP_RING_CQ_SIZE - 1U)];
	uint64_t seq = beg.seq;
	uint32_t pages[2], changes = 0, t, i;
	bool full = beg.begin.full != 0;

	if (beg.op != UP_RING_BEGIN || beg.reserved != 0 ||
	    beg.begin.pages[0] > UP_MGLRU_PAGES ||
	    beg.begin.pages[1] > UP_MGLRU_PAGES) {
		r->st.proto_errors++;
		return -EPROTO;
	}
	if (!full && (!r->have_epoch || seq <= r->epoch.seq)) {
		r->st.proto_errors++;
		return -EPROTO;
	}
	pages[0] = beg.begin.pages[0];
	pages[1] = beg.begin.pages[1];

	/* Pre-scan the whole BEGIN..END unit before mutating state so a
	 * malformed or truncated batch never leaves a half-applied epoch. */
	{
		uint32_t scan = pos + 1U;
		bool saw_end = false;

		while (scan != cq_tail) {
			struct up_ring_event ev = r->cq->event[scan & (UP_RING_CQ_SIZE - 1U)];

			if (ev.seq != seq || ev.reserved != 0) {
				r->st.proto_errors++;
				return -EPROTO;
			}
			if (ev.op == UP_RING_END) {
				if (ev.slot != 0 || ev.state != 0 || ev.end.changes != changes) {
					r->st.proto_errors++;
					return -EPROTO;
				}
				saw_end = true;
				break;
			}
			if (ev.op != UP_RING_ADD && ev.op != UP_RING_MOD && ev.op != UP_RING_DEL) {
				r->st.proto_errors++;
				return -EPROTO;
			}
			if (ev.slot >= UPR_SLOTS ||
			    (ev.slot % UP_MGLRU_PAGES) >= pages[ev.slot / UP_MGLRU_PAGES]) {
				r->st.proto_errors++;
				return -EPROTO;
			}
			if (ev.op == UP_RING_DEL) {
				if (full || ev.state != 0 || ev.page.phys_addr != 0) {
					r->st.proto_errors++;
					return -EPROTO;
				}
			} else {
				uint64_t pa = ev.page.phys_addr;

				if (ev.state == 0 || (ev.op == UP_RING_MOD && full)) {
					r->st.proto_errors++;
					return -EPROTO;
				}
				if (ev.state & UP_MGLRU_ELIGIBLE) {
					if ((pa & ((uint64_t)r->page_sz - 1ULL)) != 0) {
						r->st.proto_errors++;
						return -EPROTO;
					}
				} else if (pa != 0) {
					r->st.proto_errors++;
					return -EPROTO;
				}
			}
			changes++;
			scan++;
		}
		if (!saw_end) {
			r->st.proto_errors++;
			return -EPROTO;
		}
	}

	if (full) {
		memset(&r->epoch, 0, sizeof(r->epoch));
		memset(r->slot_pa, 0, sizeof(r->slot_pa));
		memset(r->slot_since, 0, sizeof(r->slot_since));
		pamap_clear(&r->pamap);
		r->st.full_syncs++;
	} else {
		for (t = 0; t < 2U; t++) {
			for (i = pages[t]; i < r->epoch.pages[t]; i++) {
				r->epoch.state[t][i] = 0;
				drop_slot_pa(r, (uint16_t)(t * UP_MGLRU_PAGES + i));
			}
		}
	}

	r->epoch.seq = seq;
	r->epoch.nid = r->cq->nid;
	r->epoch.pages[0] = pages[0];
	r->epoch.pages[1] = pages[1];
	r->epoch.reserved = 0;

	pos++;
	for (;;) {
		struct up_ring_event ev = r->cq->event[pos & (UP_RING_CQ_SIZE - 1U)];
		uint32_t kind, idx;

		pos++;
		if (ev.op == UP_RING_END)
			break;
		kind = ev.slot / UP_MGLRU_PAGES;
		idx = ev.slot % UP_MGLRU_PAGES;
		if (ev.op == UP_RING_DEL) {
			r->epoch.state[kind][idx] = 0;
			drop_slot_pa(r, ev.slot);
			r->st.ev_del++;
		} else {
			uint64_t pa = (ev.state & UP_MGLRU_ELIGIBLE) ? ev.page.phys_addr : 0;

			r->epoch.state[kind][idx] = ev.state;
			set_slot_pa(r, ev.slot, pa);
			if (ev.op == UP_RING_ADD)
				r->st.ev_add++;
			else
				r->st.ev_mod++;
		}
	}

	r->cq_head = pos;
	store_rel_u32(&r->sq->cq_head, r->cq_head);
	r->have_epoch = true;
	r->last_full = full;
	r->can_drain = false;
	return 0;
}

static uint16_t done_slot(const struct up_mglru_apply *req, uint32_t i, uint16_t spare)
{
	if (spare && i == UP_MGLRU_BATCH - 1)
		return spare & ~UP_RING_ANON_SPARE;
	return req->slot[i];
}

static int validate_done_event(struct up_ring_client *r, const struct up_mglru_apply *req,
			       struct up_ring_event ev, uint32_t index)
{
	bool pair = r->arm_flavor == UPR_ARM_SWAP_FILE;
	bool prefix = pair && index == 1 && !ev.done.status;
	uint16_t accepted = 0;
	uint32_t i, valid_mask;

	if (ev.op != UP_RING_DONE || ev.seq != req->seq || ev.done.count > UP_MGLRU_BATCH ||
	    ev.done.count > req->count || (!prefix && (!ev.done.count || ev.done.count != req->count))) {
		r->st.proto_errors++;
		return -EPROTO;
	}
	/* Compare the entire wire value before decoding the slot. Anonymous
	 * slot zero has a nonzero tag, and file slots never have that tag. */
	if ((r->arm_flavor == UPR_ARM_FILE_RUN && r->run_index + 1 == r->run_count) ||
	    (pair && index == 1))
		accepted = r->spare_slot;
	else if (r->arm_flavor == UPR_ARM_SWAP_SPARE || (pair && !index))
		accepted = r->swap_spare_tag;
	if (ev.spare_slot && (ev.done.status || ev.done.count != UP_MGLRU_BATCH ||
			      ev.spare_slot != accepted)) {
		r->st.proto_errors++;
		return -EPROTO;
	}
	if ((r->arm_flavor == UPR_ARM_SWAP_SPARE || pair) &&
	    (ev.slot != index || ev.state != (pair ? 2U : 0U) || (index && ev.done.pageout) ||
	     (ev.done.status && (ev.done.isolated || ev.done.pageout ||
				 ev.done.reclaimed || ev.done.recent)))) {
		r->st.proto_errors++;
		return -EPROTO;
	}
	if (r->arm_flavor == UPR_ARM_FILE_RUN &&
	    (ev.slot != r->run_index || ev.state != r->run_count || ev.done.pageout ||
	     (ev.done.status && (ev.done.isolated || ev.done.reclaimed || ev.done.recent)))) {
		r->st.proto_errors++;
		return -EPROTO;
	}
	valid_mask = ev.done.count == 32U ? 0xffffffffU : (1U << ev.done.count) - 1U;
	if (ev.done.status == 0) {
		if ((r->have_epoch && ev.seq != r->epoch.seq) ||
		    ((ev.done.isolated | ev.done.pageout | ev.done.reclaimed |
		      ev.done.recent) & ~valid_mask) != 0 ||
		    (ev.done.reclaimed & ~ev.done.isolated) != 0 ||
		    (ev.done.pageout & ~ev.done.isolated) != 0 ||
		    (ev.done.recent & (ev.done.reclaimed | ev.done.pageout)) != 0) {
			r->st.proto_errors++;
			return -EPROTO;
		}
		for (i = 0; i < ev.done.count; i++) {
			if (req->slot[i] >= UPR_SLOTS) {
				r->st.proto_errors++;
				return -EPROTO;
			}
		}
	} else if (ev.done.status > 0) {
		r->st.proto_errors++;
		return -EPROTO;
	}
	return 0;
}

static int consume_done_event(struct up_ring_client *r, const struct up_mglru_apply *req,
			      struct up_mglru_result *res_out, int *done_status_out)
{
	struct up_ring_event ev = r->cq->event[r->cq_head & (UP_RING_CQ_SIZE - 1U)];
	bool pair = r->arm_flavor == UPR_ARM_SWAP_FILE;
	int rc = validate_done_event(r, req, ev, pair ? r->run_index : 0);

	if (rc)
		return rc;
	/* Validate both halves before changing PA history or releasing either
	 * CQ slot. Keep a private copy of the second until its own poll. */
	if (pair && !r->run_index) {
		struct up_ring_event file = r->cq->event[(r->cq_head + 1U) & (UP_RING_CQ_SIZE - 1U)];
		uint32_t budget = UP_MGLRU_BATCH;

		rc = validate_done_event(r, &r->armed_req[1], file, 1);
		if (rc)
			return rc;
		for (uint32_t bits = ev.done.reclaimed; bits; bits &= bits - 1U)
			budget--;
		if ((ev.done.status && ev.done.status != file.done.status) ||
		    (!file.done.status && file.done.count > budget)) {
			r->st.proto_errors++;
			return -EPROTO;
		}
		r->paired_file_done = file;
	} else if (pair && memcmp(&ev, &r->paired_file_done, sizeof(ev))) {
		r->st.proto_errors++;
		return -EPROTO;
	}
	if (!ev.done.status) {
		/* Reclaim breaks physical identity even if a refault gets the
		 * same PA before REFRESH. Keep the old PA as a delta baseline:
		 * an unchanged slot emits no event. Hide it until the next
		 * inventory, which must be consecutive or a full rebuild. */
		for (uint32_t i = 0; i < ev.done.count; i++) {
			uint16_t slot = done_slot(req, i, ev.spare_slot);

			if (!(ev.done.reclaimed & (1U << i)) || !r->slot_pa[slot])
				continue;
			if (ev.seq == UINT64_MAX)
				drop_slot_pa(r, slot);
			else
				r->slot_since[slot] = ev.seq + 1;
		}
	}

	r->cq_head++;
	store_rel_u32(&r->sq->cq_head, r->cq_head);
	r->st.ev_done++;
	if (ev.done.status == 0)
		r->st.done_ok++;
	else
		r->st.done_err++;

	memset(res_out, 0, sizeof(*res_out));
	res_out->seq = ev.seq;
	res_out->count = ev.done.count;
	res_out->spare_slot = ev.spare_slot;
	if (ev.done.status == 0) {
		res_out->isolated = ev.done.isolated;
		res_out->pageout = ev.done.pageout;
		res_out->reclaimed = ev.done.reclaimed;
		res_out->recent = ev.done.recent;
	}
	*done_status_out = ev.done.status;
	return 0;
}

/* Drain all pending BEGIN..END units; stops if UP_RING_DONE is at the head
 * when stop_on_done is true. */
static int drain_batches(struct up_ring_client *r, bool stop_on_done, bool *got_batch_out)
{
	uint32_t cq_tail;
	bool got = false;
	int rc;

	if (got_batch_out)
		*got_batch_out = false;
	rc = check_ring_bounds(r, &cq_tail, NULL);
	if (rc)
		return rc;
	while (r->cq_head != cq_tail) {
		uint16_t op = r->cq->event[r->cq_head & (UP_RING_CQ_SIZE - 1U)].op;

		if (stop_on_done && op == UP_RING_DONE)
			break;
		rc = consume_one_batch(r, cq_tail);
		if (rc)
			return rc;
		got = true;
	}
	if (got_batch_out)
		*got_batch_out = got;
	return 0;
}

static struct up_ring_client *init_common(int fd, bool owns_fd, bool owns_mmap,
					  size_t page_sz, size_t cq_len, size_t sq_len,
					  const struct up_ring_cq *cq,
					  struct up_ring_sq *sq,
					  const struct up_ring_ops *ops,
					  int *err_out)
{
	struct up_ring_client *r;

	if (!cq || !sq || cq->version != UP_RING_VERSION || cq->reserved != 0) {
		if (err_out)
			*err_out = -EPROTO;
		return NULL;
	}
	r = calloc(1, sizeof(*r));
	if (!r) {
		if (err_out)
			*err_out = -ENOMEM;
		return NULL;
	}
	r->fd = fd;
	r->owns_fd = owns_fd;
	r->owns_mmap = owns_mmap;
	r->page_sz = page_sz;
	r->cq_map_len = cq_len;
	r->sq_map_len = sq_len;
	r->cq = cq;
	r->sq = sq;
	if (ops) {
		r->ops = *ops;
		r->custom_ops = true;
	}
	r->cq_head = sq->cq_head;
	r->sq_tail = sq->tail;
	pamap_clear(&r->pamap);
	if (check_ring_bounds(r, NULL, NULL) != 0) {
		free(r);
		if (err_out)
			*err_out = -EPROTO;
		return NULL;
	}
	if (err_out)
		*err_out = 0;
	return r;
}

static struct up_ring_client *mmap_ring_fd(int fd, bool owns_fd, int *err_out)
{
	long sys_psz = sysconf(_SC_PAGESIZE);
	size_t psz, cq_len, sq_len;
	const struct up_ring_cq *cq;
	struct up_ring_sq *sq;
	struct up_ring_client *r;
	int err;

	if (fd < 0 || sys_psz <= 0) {
		if (err_out)
			*err_out = -EINVAL;
		return NULL;
	}
	if (fcntl(fd, F_GETFD) < 0) {
		if (err_out)
			*err_out = neg_errno();
		return NULL;
	}
	psz = (size_t)sys_psz;
	cq_len = page_round(sizeof(*cq), psz);
	sq_len = page_round(sizeof(*sq), psz);

	cq = mmap(NULL, cq_len, PROT_READ, MAP_SHARED, fd, 0);
	if (cq == MAP_FAILED) {
		err = neg_errno();
		if (owns_fd)
			close(fd);
		if (err_out)
			*err_out = err;
		return NULL;
	}
	sq = mmap(NULL, sq_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		  (off_t)UP_RING_SQ_PGOFF * (off_t)psz);
	if (sq == MAP_FAILED) {
		err = neg_errno();
		munmap((void *)(uintptr_t)cq, cq_len);
		if (owns_fd)
			close(fd);
		if (err_out)
			*err_out = err;
		return NULL;
	}
	r = init_common(fd, owns_fd, true, psz, cq_len, sq_len, cq, sq, NULL, &err);
	if (!r) {
		munmap(sq, sq_len);
		munmap((void *)(uintptr_t)cq, cq_len);
		if (owns_fd)
			close(fd);
		if (err_out)
			*err_out = err;
		return NULL;
	}
	return r;
}

struct up_ring_client *up_ring_open(int region_fd, int *err_out)
{
	int fd;

	if (region_fd < 0) {
		if (err_out)
			*err_out = -EINVAL;
		return NULL;
	}
	fd = ioctl(region_fd, UP_PRE_MGLRU_RING, 0UL);
	if (fd < 0) {
		if (err_out)
			*err_out = neg_errno();
		return NULL;
	}
	return mmap_ring_fd(fd, true, err_out);
}

struct up_ring_client *up_ring_attach(int ring_fd, int *err_out)
{
	return mmap_ring_fd(ring_fd, false, err_out);
}

struct up_ring_client *up_ring_open_custom(int poll_fd,
					   const struct up_ring_cq *cq,
					   struct up_ring_sq *sq,
					   const struct up_ring_ops *ops,
					   int *err_out)
{
	long sys_psz = sysconf(_SC_PAGESIZE);
	size_t psz = sys_psz > 0 ? (size_t)sys_psz : 4096U;

	return init_common(poll_fd, false, false, psz, sizeof(*cq), sizeof(*sq),
			   cq, sq, ops, err_out);
}

void up_ring_close(struct up_ring_client *r)
{
	if (!r)
		return;
	if (r->owns_mmap) {
		munmap(r->sq, r->sq_map_len);
		munmap((void *)(uintptr_t)r->cq, r->cq_map_len);
	}
	if (r->owns_fd && r->fd >= 0)
		close(r->fd);
	free(r);
}

int up_ring_fd(const struct up_ring_client *r)
{
	return r ? r->fd : -1;
}

bool up_ring_is_armed(const struct up_ring_client *r)
{
	return r ? r->armed : false;
}

bool up_ring_is_revoked(const struct up_ring_client *r)
{
	return r ? r->revoked : false;
}

bool up_ring_last_batch_full(const struct up_ring_client *r)
{
	return r ? r->last_full : false;
}

bool up_ring_can_drain(const struct up_ring_client *r)
{
	return r && !r->revoked && !r->armed && r->can_drain;
}

int up_ring_resync(struct up_ring_client *r, struct up_mglru_epoch *epoch_out)
{
	uint32_t cq_tail, sq_head;
	bool got = false;
	int rc;

	if (!r)
		return -EINVAL;
	rc = guard_not_armed(r);
	if (rc)
		return rc;
	if (r->revoked)
		return -ESTALE;
	r->can_drain = false;
	rc = check_ring_bounds(r, &cq_tail, &sq_head);
	if (rc)
		return rc;

	/* Discard unread CQ events before UP_RING_RESYNC (kernel requires used == 0)
	 * and record any unsent SQ commands that UP_RING_RESYNC will drop. */
	r->st.cq_discarded += cq_tail - r->cq_head;
	r->cq_head = cq_tail;
	store_rel_u32(&r->sq->cq_head, r->cq_head);

	rc = call_resync(r);
	if (rc < 0) {
		if (rc == -ESTALE)
			mark_revoked(r);
		return rc;
	}
	r->st.resyncs++;

	if ((load_acq_u32(&r->cq->flags) & UP_RING_OVERFLOW) ||
	    load_acq_u32(&r->cq->sq_head) != r->sq_tail) {
		r->st.proto_errors++;
		return -EPROTO;
	}
	r->st.sq_discarded += r->sq_tail - sq_head;
	r->last_full = false;
	rc = drain_batches(r, false, &got);
	if (rc)
		return rc;
	if (!got || !r->last_full) {
		r->st.proto_errors++;
		return -EPROTO;
	}
	r->discard_pending = false;
	if (epoch_out)
		*epoch_out = r->epoch;
	return 0;
}

int up_ring_refresh(struct up_ring_client *r, struct up_mglru_epoch *epoch_out)
{
	bool got = false;
	int rc;

	if (!r)
		return -EINVAL;
	rc = guard_not_armed(r);
	if (rc)
		return rc;
	if (r->revoked)
		return -ESTALE;
	r->can_drain = false;
	rc = check_ring_bounds(r, NULL, NULL);
	if (rc)
		return rc;
	if (r->discard_pending)
		return up_ring_resync(r, epoch_out);
	if (load_acq_u32(&r->cq->flags) & UP_RING_OVERFLOW) {
		r->st.overflows++;
		return up_ring_resync(r, epoch_out);
	}
	rc = drain_batches(r, false, NULL);
	if (rc)
		return rc;

	rc = call_refresh(r);
	if (rc == -ENOSPC || (load_acq_u32(&r->cq->flags) & UP_RING_OVERFLOW)) {
		r->st.overflows++;
		return up_ring_resync(r, epoch_out);
	}
	if (rc < 0) {
		if (rc == -ESTALE)
			mark_revoked(r);
		return rc;
	}
	r->st.refreshes++;

	rc = drain_batches(r, false, &got);
	if (rc)
		return rc;
	if (!got) {
		r->st.proto_errors++;
		return -EPROTO;
	}
	if (epoch_out)
		*epoch_out = r->epoch;
	return 0;
}

int up_ring_on_readable(struct up_ring_client *r, struct up_mglru_epoch *epoch_out,
			bool *updated_out)
{
	uint32_t cq_tail, flags;
	int revents = 0, rc;
	bool got = false;

	if (updated_out)
		*updated_out = false;
	if (!r)
		return -EINVAL;
	rc = guard_not_armed(r);
	if (rc)
		return rc;
	if (r->revoked)
		return -ESTALE;
	rc = check_ring_bounds(r, &cq_tail, NULL);
	if (rc)
		return rc;
	rc = call_poll_revents(r, &revents);
	if (rc)
		return rc;
	if (revents & POLLNVAL)
		return -EBADF;
	if (revents & POLLHUP) {
		mark_revoked(r);
		return -ESTALE;
	}
	flags = load_acq_u32(&r->cq->flags);
	if ((flags & UP_RING_OVERFLOW) || r->discard_pending) {
		if (flags & UP_RING_OVERFLOW)
			r->st.overflows++;
		rc = up_ring_resync(r, epoch_out);
		if (!rc && updated_out)
			*updated_out = true;
		return rc;
	}
	if (revents & POLLERR) {
		mark_revoked(r);
		return -ESTALE;
	}
	if (cq_tail != r->cq_head) {
		rc = drain_batches(r, false, &got);
		if (rc)
			return rc;
		if (got) {
			if (epoch_out)
				*epoch_out = r->epoch;
			if (updated_out)
				*updated_out = true;
		}
		return 0;
	}

	/* Readable wakeup with no CQ events indicates a kernel state/generation
	 * change requiring an immediate REFRESH. */
	r->st.empty_wakeups++;
	rc = up_ring_refresh(r, epoch_out);
	if (!rc && updated_out)
		*updated_out = true;
	return rc;
}

int up_ring_get_epoch(const struct up_ring_client *r, struct up_mglru_epoch *epoch_out)
{
	if (!r || !epoch_out)
		return -EINVAL;
	if (r->revoked)
		return -ESTALE;
	if (!r->have_epoch)
		return -EAGAIN;
	*epoch_out = r->epoch;
	return 0;
}

int up_ring_lookup_pa(const struct up_ring_client *r, uint64_t phys_addr,
		      uint16_t *slot_out)
{
	uint64_t aligned;
	int32_t slot;

	if (!r || !slot_out)
		return -EINVAL;
	if (r->revoked)
		return -ESTALE;
	aligned = phys_addr & ~((uint64_t)r->page_sz - 1ULL);
	if (!aligned)
		return -ENOENT;
	slot = pamap_get(&r->pamap, aligned);
	if (slot < 0 || r->slot_since[slot] > r->epoch.seq)
		return -ENOENT;
	*slot_out = (uint16_t)slot;
	return 0;
}

uint64_t up_ring_slot_since(const struct up_ring_client *r, uint64_t seq, uint32_t slot)
{
	if (!r || !r->have_epoch || r->revoked || slot >= UPR_SLOTS ||
	    seq != r->epoch.seq || !r->slot_pa[slot] || r->slot_since[slot] > seq ||
	    (load_acq_u32(&r->cq->flags) & UP_RING_OVERFLOW))
		return 0;
	return r->slot_since[slot];
}

int up_ring_sq_enqueue(struct up_ring_client *r, const struct up_mglru_apply *req)
{
	struct up_mglru_apply clean;
	uint32_t sq_head, i;
	int rc;

	if (!r || !req || req->reserved != 0 ||
	    req->count < 1U || req->count > UP_MGLRU_BATCH)
		return -EINVAL;
	rc = guard_not_armed(r);
	if (rc)
		return rc;
	if (r->revoked)
		return -ESTALE;
	if (r->discard_pending)
		return -EAGAIN;
	for (i = 0; i < req->count; i++) {
		if (req->slot[i] >= UPR_SLOTS)
			return -EINVAL;
	}
	for (; i < UP_MGLRU_BATCH; i++) {
		if (req->slot[i] != 0)
			return -EINVAL;
	}
	if (load_acq_u32(&r->cq->flags) & UP_RING_OVERFLOW)
		return -ENOSPC;
	rc = check_ring_bounds(r, NULL, &sq_head);
	if (rc)
		return rc;
	if ((r->sq_tail - sq_head) >= UP_RING_SQ_SIZE)
		return -EAGAIN;

	memset(&clean, 0, sizeof(clean));
	clean.seq = req->seq;
	clean.count = req->count;
	for (i = 0; i < req->count; i++)
		clean.slot[i] = req->slot[i];

	r->sq->cmd[r->sq_tail & (UP_RING_SQ_SIZE - 1U)] = clean;
	r->sq_tail++;
	store_rel_u32(&r->sq->tail, r->sq_tail);
	r->st.sq_queued++;
	return 0;
}

static int validate_apply_class(const struct up_mglru_apply *req, bool want_anon)
{
	uint32_t i;

	if (!req || req->reserved != 0 ||
	    req->count < 1U || req->count > UP_MGLRU_BATCH)
		return -EINVAL;
	for (i = 0; i < req->count; i++) {
		if (req->slot[i] >= UPR_SLOTS)
			return -EINVAL;
		if (want_anon ? (req->slot[i] >= UP_MGLRU_PAGES) :
				(req->slot[i] < UP_MGLRU_PAGES))
			return -EOPNOTSUPP;
	}
	for (; i < UP_MGLRU_BATCH; i++) {
		if (req->slot[i] != 0)
			return -EINVAL;
	}
	return 0;
}

/* The caller may reorder or omit DRAIN candidates. For a spare ARM only
 * the effective list is valid, even when the switched slot was zero. */
static int validate_swap_drain(const struct up_ring_client *r, const struct up_mglru_apply *req)
{
	const struct up_mglru_apply *d = &r->swap_drain;
	uint32_t seen = 0;
	int rc;

	if (!r->can_drain || !d->count)
		return 0;
	rc = validate_apply_class(req, true);
	if (rc)
		return rc;
	if (req->seq != d->seq)
		return -ESTALE;
	for (uint32_t i = 0; i < req->count; i++) {
		uint32_t j = 0;

		while (j < d->count && d->slot[j] != req->slot[i])
			j++;
		if (j == d->count || (seen & (1U << j)))
			return -EINVAL;
		seen |= 1U << j;
	}
	return 0;
}

static int enter_common(struct up_ring_client *r, bool is_drain,
			struct up_mglru_result *res_out, int *done_status_out)
{
	struct up_mglru_apply req;
	uint32_t sq_head_before, cq_tail, sq_head_after;
	bool spare_drain, denied = false;
	int rc;

	if (!r || !res_out || !done_status_out)
		return -EINVAL;
	rc = guard_not_armed(r);
	if (rc)
		return rc;
	if (r->revoked)
		return -ESTALE;
	if (r->discard_pending)
		return -EAGAIN;
	spare_drain = is_drain && r->can_drain && r->swap_drain.count;
	if (!spare_drain)
		r->can_drain = false;
	if (load_acq_u32(&r->cq->flags) & UP_RING_OVERFLOW) {
		r->st.overflows++;
		rc = up_ring_resync(r, NULL);
		return rc < 0 ? rc : -ENOSPC;
	}
	rc = check_ring_bounds(r, NULL, &sq_head_before);
	if (rc)
		return rc;
	if (r->sq_tail == sq_head_before)
		return -EAGAIN;

	/* ENTER consumes the oldest posted command. DRAIN may reorder the
	 * subset, so its bit positions refer to this command alone. */
	req = r->sq->cmd[sq_head_before & (UP_RING_SQ_SIZE - 1U)];
	if (spare_drain) {
		/* Only the kernel can advance an already published SQ head.
		 * Require an error DONE for a disallowed subset. */
		denied = validate_swap_drain(r, &req) != 0;
		r->can_drain = false;
	}
	rc = is_drain ? call_drain(r) : call_enter(r);
	if (rc == -ENOSPC || (load_acq_u32(&r->cq->flags) & UP_RING_OVERFLOW)) {
		int rrc;

		r->st.overflows++;
		rrc = up_ring_resync(r, NULL);
		return rrc < 0 ? rrc : -ENOSPC;
	}
	if (rc < 0) {
		if (denied)
			r->discard_pending = true;
		if (rc == -ESTALE)
			mark_revoked(r);
		return rc;
	}
	if (is_drain)
		r->st.drains++;
	else
		r->st.enters++;

	rc = check_ring_bounds(r, &cq_tail, &sq_head_after);
	if (rc)
		return rc;
	if (sq_head_after != sq_head_before + 1U) {
		r->st.proto_errors++;
		return -EPROTO;
	}
	rc = drain_batches(r, true, NULL);
	if (rc)
		return rc;
	if (r->cq_head == cq_tail) {
		r->st.proto_errors++;
		return -EPROTO;
	}
	if (spare_drain) {
		const struct up_ring_event *ev = &r->cq->event[r->cq_head & (UP_RING_CQ_SIZE - 1U)];

		if (ev->slot || ev->state || ev->done.pageout || (denied && !ev->done.status) ||
		    (ev->done.status && (ev->done.isolated || ev->done.reclaimed || ev->done.recent))) {
			r->st.proto_errors++;
			r->discard_pending = true;
			return -EPROTO;
		}
	}
	rc = consume_done_event(r, &req, res_out, done_status_out);
	/* ub_drain_validate rejects malformed subsets before consuming the
	 * receipt. Only -EINVAL establishes that the receipt survived. */
	if (!rc && spare_drain && *done_status_out == -EINVAL)
		r->can_drain = true;
	return rc;
}

int up_ring_enter(struct up_ring_client *r, struct up_mglru_result *res_out,
		  int *done_status_out)
{
	return enter_common(r, false, res_out, done_status_out);
}

int up_ring_drain_enter(struct up_ring_client *r, struct up_mglru_result *res_out,
			int *done_status_out)
{
	return enter_common(r, true, res_out, done_status_out);
}

int up_ring_apply(struct up_ring_client *r, const struct up_mglru_apply *req,
		  struct up_mglru_result *res_out, int *done_status_out)
{
	int rc;

	if (!r || !req || !res_out || !done_status_out)
		return -EINVAL;
	rc = guard_not_armed(r);
	if (rc)
		return rc;
	if (load_acq_u32(&r->cq->flags) & UP_RING_OVERFLOW) {
		r->st.overflows++;
		rc = up_ring_resync(r, NULL);
		return rc < 0 ? rc : -ENOSPC;
	}
	rc = up_ring_sq_enqueue(r, req);
	if (rc)
		return rc;
	return up_ring_enter(r, res_out, done_status_out);
}

int up_ring_drain(struct up_ring_client *r, const struct up_mglru_apply *req,
		  struct up_mglru_result *res_out, int *done_status_out)
{
	uint32_t sq_head_before;
	int rc;

	if (!r || !req || !res_out || !done_status_out)
		return -EINVAL;
	rc = guard_not_armed(r);
	if (rc)
		return rc;
	if (r->revoked)
		return -ESTALE;
	rc = validate_apply_class(req, true);
	if (rc)
		return rc;
	rc = validate_swap_drain(r, req);
	if (rc)
		return rc;
	if (!r->swap_drain.count)
		r->can_drain = false;
	if (load_acq_u32(&r->cq->flags) & UP_RING_OVERFLOW) {
		r->st.overflows++;
		rc = up_ring_resync(r, NULL);
		return rc < 0 ? rc : -ENOSPC;
	}
	rc = check_ring_bounds(r, NULL, &sq_head_before);
	if (rc)
		return rc;
	if (r->sq_tail != sq_head_before)
		return -EBUSY;
	rc = up_ring_sq_enqueue(r, req);
	if (rc)
		return rc;
	rc = up_ring_drain_enter(r, res_out, done_status_out);
	if (rc < 0 && !r->revoked &&
	    load_acq_u32(&r->cq->sq_head) != r->sq_tail)
		(void)up_ring_resync(r, NULL);
	return rc;
}

static bool have_arm_hook(const struct up_ring_client *r, enum up_arm_flavor flavor)
{
	if (!r->custom_ops)
		return true;
	switch (flavor) {
	case UPR_ARM_FILE:
		return r->ops.arm != NULL;
	case UPR_ARM_SWAP:
		return r->ops.arm_swap != NULL;
	case UPR_ARM_BG:
		return r->ops.arm_bg != NULL;
	case UPR_ARM_BG_SWAP:
		return r->ops.arm_bg_swap != NULL;
	case UPR_ARM_FILE_RUN:
		return r->ops.arm_file_run != NULL;
	default:
		return false;
	}
}

static int validate_bg_swap_epoch(const struct up_ring_client *r,
				  const struct up_mglru_apply *req)
{
	uint32_t i, j;

	for (i = 0; i < req->count; i++) {
		uint16_t s = req->slot[i];

		for (j = 0; j < i; j++) {
			if (req->slot[j] == s)
				return -EINVAL;
		}
		if (r->have_epoch && r->epoch.seq == req->seq) {
			uint16_t st;

			if (s >= r->epoch.pages[0])
				return -EINVAL;
			st = r->epoch.state[0][s];
			if (!(st & UP_MGLRU_PRESENT) ||
			    !(st & UP_MGLRU_ELIGIBLE) ||
			    (st & (UP_MGLRU_ACTIVE | UP_MGLRU_SWAPPED |
				   UP_MGLRU_WRITEBACK | UP_MGLRU_UNSUPPORTED)))
				return -EINVAL;
		}
	}
	return 0;
}

static int arm_common(struct up_ring_client *r, const struct up_mglru_apply *req,
		      enum up_arm_flavor flavor)
{
	uint32_t sq_head_before, sq_head_after;
	int rc;

	if (!r || !req)
		return -EINVAL;
	rc = guard_not_armed(r);
	if (rc)
		return rc;
	if (r->revoked)
		return -ESTALE;
	rc = validate_apply_class(req, flavor == UPR_ARM_SWAP ||
				       flavor == UPR_ARM_BG_SWAP);
	if (rc)
		return rc;
	r->can_drain = false;
	if (!have_arm_hook(r, flavor))
		return -ENOTTY;
	if (flavor == UPR_ARM_BG_SWAP) {
		rc = validate_bg_swap_epoch(r, req);
		if (rc)
			return rc;
	}
	if (load_acq_u32(&r->cq->flags) & UP_RING_OVERFLOW) {
		r->st.overflows++;
		rc = up_ring_resync(r, NULL);
		return rc < 0 ? rc : -ENOSPC;
	}
	rc = drain_batches(r, false, NULL);
	if (rc)
		return rc;
	rc = check_ring_bounds(r, NULL, &sq_head_before);
	if (rc)
		return rc;
	if (r->sq_tail != sq_head_before)
		return -EBUSY;

	rc = up_ring_sq_enqueue(r, req);
	if (rc)
		return rc;

	r->armed_req[0] = *req;
	if (flavor == UPR_ARM_SWAP)
		rc = call_arm_swap(r);
	else if (flavor == UPR_ARM_BG)
		rc = call_arm_bg(r);
	else if (flavor == UPR_ARM_BG_SWAP)
		rc = call_arm_bg_swap(r);
	else
		rc = call_arm(r);

	if (rc == 0) {
		rc = check_ring_bounds(r, NULL, &sq_head_after);
		if (rc)
			return rc;
		if (sq_head_after != sq_head_before + 1U) {
			r->st.proto_errors++;
			return -EPROTO;
		}
		r->armed = true;
		r->arm_flavor = flavor;
		if (flavor == UPR_ARM_SWAP)
			r->st.arm_swaps++;
		else if (flavor == UPR_ARM_BG)
			r->st.arm_bgs++;
		else if (flavor == UPR_ARM_BG_SWAP)
			r->st.arm_bg_swaps++;
		else
			r->st.arms++;
		return 0;
	}

	/* On failed ARM* the SQ is intact: discard unconsumed SQ via RESYNC. */
	if (rc == -ENOSPC || (load_acq_u32(&r->cq->flags) & UP_RING_OVERFLOW))
		r->st.overflows++;
	(void)up_ring_resync(r, NULL);
	return rc;
}

int up_ring_arm(struct up_ring_client *r, const struct up_mglru_apply *req)
{
	return arm_common(r, req, UPR_ARM_FILE);
}

static int validate_file_slot(const struct up_ring_client *r, uint8_t *seen, uint16_t slot)
{
	uint32_t idx = slot - UP_MGLRU_PAGES;
	uint8_t bit = (uint8_t)(1U << (idx % 8U));
	uint16_t st;

	if (slot < UP_MGLRU_PAGES)
		return -EOPNOTSUPP;
	if (idx >= r->epoch.pages[1] || (seen[idx / 8U] & bit))
		return -EINVAL;
	st = r->epoch.state[1][idx];
	if (!(st & UP_MGLRU_PRESENT) || !(st & UP_MGLRU_ELIGIBLE) ||
	    (st & (UP_MGLRU_SWAPPED | UP_MGLRU_WRITEBACK | UP_MGLRU_UNSUPPORTED)))
		return -EINVAL;
	seen[idx / 8U] |= bit;
	return 0;
}

static int validate_file_run(const struct up_ring_client *r,
			     const struct up_mglru_apply *reqs, uint32_t nr, uint16_t spare)
{
	uint8_t seen[(UP_MGLRU_PAGES + 7U) / 8U] = { 0 };
	uint32_t i, n;

	if (!r->have_epoch)
		return -EAGAIN;
	for (n = 0; n < nr; n++) {
		const struct up_mglru_apply *req = &reqs[n];
		int rc = validate_apply_class(req, false);

		if (rc)
			return rc;
		if (!req->seq || req->seq != r->epoch.seq)
			return -ESTALE;
		for (i = 0; i < req->count; i++) {
			rc = validate_file_slot(r, seen, req->slot[i]);
			if (rc)
				return rc;
		}
	}
	return spare ? validate_file_slot(r, seen, spare) : 0;
}

/* The kernel serializes this decision against claim. Even a queued DONE
 * must be left in place until the caller explicitly polls or cancels. */
static int direct_file_arm(const struct up_ring_client *r)
{
	if (!r || !r->armed)
		return -EINVAL;
	if (r->arm_flavor != UPR_ARM_FILE)
		return -EOPNOTSUPP;
	if (r->revoked || !r->armed_req[0].seq ||
	    (r->have_epoch && r->armed_req[0].seq != r->epoch.seq))
		return -ESTALE;
	if (load_acq_u32(&r->cq->flags) & UP_RING_OVERFLOW)
		return -ENOSPC;
	return 0;
}

int up_ring_peek(struct up_ring_client *r, struct up_ring_peek *out)
{
	struct up_ring_peek peek = { 0 };
	int rc = direct_file_arm(r);

	if (rc || !out)
		return rc ? rc : -EINVAL;
	peek.seq = r->armed_req[0].seq;
	if (r->custom_ops) {
		if (!r->ops.peek)
			return -ENOTTY;
		rc = r->ops.peek(r->ops.priv, &peek);
	} else {
		rc = ioctl(r->fd, UP_RING_PEEK, &peek);
		if (rc < 0)
			return neg_errno();
	}
	if (rc < 0)
		return rc;
	if (rc || peek.seq != r->armed_req[0].seq)
		return -EPROTO;
	*out = peek;
	return 0;
}

int up_ring_replace(struct up_ring_client *r, const struct up_mglru_apply *req)
{
	struct up_mglru_apply next;
	int rc = direct_file_arm(r);

	if (rc || !req)
		return rc ? rc : -EINVAL;
	next = *req;
	if (next.seq != r->armed_req[0].seq)
		return -ESTALE;
	if (next.count != r->armed_req[0].count)
		return -EINVAL;
	rc = r->have_epoch ? validate_file_run(r, &next, 1, 0) : validate_apply_class(&next, false);
	if (rc)
		return rc;
	if (r->custom_ops) {
		if (!r->ops.replace)
			return -ENOTTY;
		rc = r->ops.replace(r->ops.priv, &next);
	} else {
		rc = ioctl(r->fd, UP_RING_REPLACE, &next);
		if (rc < 0)
			return neg_errno();
	}
	if (rc)
		return rc < 0 ? rc : -EPROTO;
	r->armed_req[0] = next;
	return 0;
}

int up_ring_arm_file_run(struct up_ring_client *r,
			 const struct up_mglru_apply *reqs, uint32_t nr)
{
	struct up_mglru_apply *commands;
	uint32_t head, after, i;
	int rc;

	_Static_assert(UP_RING_FILE_RUN_MAX <= UP_RING_SQ_SIZE, "file run must fit in SQ");
	if (!r || !reqs || !nr || nr > UP_RING_FILE_RUN_MAX)
		return -EINVAL;
	rc = guard_not_armed(r);
	if (rc)
		return rc;
	if (r->revoked)
		return -ESTALE;
	if (!have_arm_hook(r, UPR_ARM_FILE_RUN))
		return -ENOTTY;
	if (r->discard_pending)
		return -EAGAIN;
	if (load_acq_u32(&r->cq->flags) & UP_RING_OVERFLOW) {
		r->st.overflows++;
		rc = up_ring_resync(r, NULL);
		return rc < 0 ? rc : -ENOSPC;
	}
	rc = drain_batches(r, false, NULL);
	if (rc)
		return rc;
	rc = check_ring_bounds(r, NULL, &head);
	if (rc)
		return rc;
	if (r->sq_tail != head)
		return -EBUSY;
	commands = r->armed_req;
	memcpy(commands, reqs, nr * sizeof(*commands));
	rc = validate_file_run(r, commands, nr, 0);
	if (rc)
		return rc;

	/* Publish the whole SQ unit once. The kernel consumes all posted
	 * commands and reserves all DONEs atomically, including on wrap. */
	r->can_drain = false;
	for (i = 0; i < nr; i++)
		r->sq->cmd[(head + i) & (UP_RING_SQ_SIZE - 1U)] = commands[i];
	r->run_count = nr;
	r->run_index = 0;
	r->spare_slot = 0;
	r->run_replaced = r->cool_requested = false;
	r->sq_tail += nr;
	store_rel_u32(&r->sq->tail, r->sq_tail);
	r->st.sq_queued += nr;
	if (r->custom_ops)
		rc = r->ops.arm_file_run(r->ops.priv);
	else
		rc = ioctl(r->fd, UP_RING_ARM_FILE_RUN, 0UL) < 0 ? neg_errno() : 0;
	after = load_acq_u32(&r->cq->sq_head);
	if (rc && after == head) {
		/* An invalidation can make RESYNC transiently fail too. Never
		 * let ENTER consume this failed run. REFRESH retries RESYNC. */
		if (rc == -ENOSPC || (load_acq_u32(&r->cq->flags) & UP_RING_OVERFLOW))
			r->st.overflows++;
		r->discard_pending = true;
		(void)up_ring_resync(r, NULL);
		return rc;
	}

	/* An impossible acknowledgement must never be mistaken for a clean
	 * failure. Do not let RESYNC or a later ARM discard possible DONEs. */
	r->armed = true;
	r->arm_flavor = UPR_ARM_FILE_RUN;
	if (rc || after != r->sq_tail) {
		r->st.proto_errors++;
		return -EPROTO;
	}
	r->st.arm_file_runs++;
	return 0;
}

/* Use the user's next DONE cursor. The kernel arbitrates a claim that
 * has advanced past this cursor, including a DONE already in the CQ. */
static int pending_file_run(const struct up_ring_client *r)
{
	if (!r || !r->armed)
		return -EINVAL;
	if (r->arm_flavor != UPR_ARM_FILE_RUN)
		return -EOPNOTSUPP;
	if (r->run_count > UP_RING_FILE_RUN_MAX || r->run_index >= r->run_count ||
	    load_acq_u32(&r->cq->sq_head) != r->sq_tail)
		return -EPROTO;
	if (r->revoked || !r->have_epoch || !r->armed_req[r->run_index].seq ||
	    r->armed_req[r->run_index].seq != r->epoch.seq)
		return -ESTALE;
	if (load_acq_u32(&r->cq->flags) & UP_RING_OVERFLOW)
		return -ENOSPC;
	return 0;
}

int up_ring_peek_run(struct up_ring_client *r, struct up_ring_run_peek *out)
{
	struct up_ring_run_peek peek = { 0 };
	int rc = pending_file_run(r);

	if (rc || !out)
		return rc ? rc : -EINVAL;
	peek.index = r->run_index;
	peek.batches = r->run_count;
	peek.view.seq = r->armed_req[r->run_index].seq;
	if (r->custom_ops) {
		if (!r->ops.peek_run)
			return -ENOTTY;
		rc = r->ops.peek_run(r->ops.priv, &peek);
	} else {
		rc = ioctl(r->fd, UP_RING_PEEK_RUN, &peek);
		if (rc < 0)
			return neg_errno();
	}
	if (rc < 0)
		return rc;
	if (rc || peek.index != r->run_index || peek.batches != r->run_count ||
	    peek.view.seq != r->armed_req[r->run_index].seq)
		return -EPROTO;
	*out = peek;
	return 0;
}

static int replace_run(struct up_ring_client *r, const struct up_mglru_apply *reqs,
		       uint32_t nr, bool trim, uint16_t spare)
{
	struct up_ring_run_spare update = { .slot = spare };
	struct up_ring_run_replace *next = &update.run;
	uint32_t i, index;
	int rc = pending_file_run(r);

	if (rc)
		return rc;
	index = r->run_index;
	if (!reqs || nr != r->run_count - index)
		return -EINVAL;
	next->index = index;
	next->batches = r->run_count;
	/* Validate disjointness over the whole run, including all slots of
	 * completed commands, then zero the prefix for the absolute ABI. */
	memcpy(next->cmd, r->armed_req, index * sizeof(*reqs));
	memcpy(next->cmd + index, reqs, nr * sizeof(*reqs));
	for (i = index; i < next->batches; i++) {
		if (next->cmd[i].seq != r->armed_req[i].seq)
			return -ESTALE;
		if ((trim || spare) && r->armed_req[i].count != UP_MGLRU_BATCH)
			return -EINVAL;
		/* validate_file_run bounds the final count and checks padding. */
		if ((!trim || i + 1 < next->batches) && next->cmd[i].count != r->armed_req[i].count)
			return -EINVAL;
	}
	rc = validate_file_run(r, next->cmd, next->batches, spare);
	if (rc)
		return rc;
	memset(next->cmd, 0, index * sizeof(*reqs));
	if (r->custom_ops && spare) {
		if (!r->ops.replace_spare)
			return -ENOTTY;
		rc = r->ops.replace_spare(r->ops.priv, &update);
	} else if (r->custom_ops) {
		int (*op)(void *, const struct up_ring_run_replace *) =
			trim ? r->ops.replace_trim : r->ops.replace_run;

		if (!op)
			return -ENOTTY;
		rc = op(r->ops.priv, next);
	} else {
		if (spare)
			rc = ioctl(r->fd, UP_RING_REPLACE_SPARE, &update);
		else
			rc = ioctl(r->fd, trim ? UP_RING_REPLACE_TRIM : UP_RING_REPLACE_RUN, next);
		if (rc < 0)
			return neg_errno();
	}
	if (rc)
		return rc < 0 ? rc : -EPROTO;
	memcpy(r->armed_req + index, next->cmd + index, nr * sizeof(*reqs));
	r->spare_slot = spare;
	r->run_replaced = !trim && !spare;
	return 0;
}

int up_ring_replace_run(struct up_ring_client *r,
			const struct up_mglru_apply *reqs, uint32_t nr)
{
	return replace_run(r, reqs, nr, false, 0);
}

int up_ring_replace_trim(struct up_ring_client *r,
			 const struct up_mglru_apply *reqs, uint32_t nr)
{
	return replace_run(r, reqs, nr, true, 0);
}

int up_ring_replace_spare(struct up_ring_client *r,
			  const struct up_mglru_apply *reqs, uint32_t nr, uint16_t slot)
{
	if (!slot)
		return -EINVAL;
	return replace_run(r, reqs, nr, false, slot);
}

int up_ring_cool_run(struct up_ring_client *r, struct up_ring_run_cool *out)
{
	struct up_ring_run_cool cool = { 0 };
	uint32_t i, n, pages;
	int rc = pending_file_run(r);

	if (rc)
		return rc;
	if (!out || !r->run_replaced || r->run_count - r->run_index < 2)
		return -EINVAL;
	if (r->cool_requested)
		return -EALREADY;
	for (n = r->run_index; n < r->run_count; n++)
		if (r->armed_req[n].count != UP_MGLRU_BATCH)
			return -EINVAL;
	if (r->custom_ops && !r->ops.cool_run)
		return -ENOTTY;
	cool.index = r->run_index;
	cool.batches = r->run_count;
	cool.seq = r->epoch.seq;
	r->cool_requested = true;
	if (r->custom_ops) {
		rc = r->ops.cool_run(r->ops.priv, &cool);
	} else {
		rc = ioctl(r->fd, UP_RING_COOL_RUN, &cool);
		if (rc < 0)
			return neg_errno();
	}
	if (rc < 0)
		return rc;
	if (rc || cool.index != r->run_index || cool.batches != r->run_count ||
	    cool.seq != r->epoch.seq)
		return -EPROTO;
	pages = r->epoch.pages[1];
	for (i = pages / 64; i < UP_MGLRU_PAGES / 64; i++)
		if (cool.marked[i] >> (i == pages / 64 ? pages % 64 : 0))
			return -EPROTO;
	/* Also exclude skipped nominations in the settled prefix. */
	for (n = 0; n < r->run_count; n++) {
		const struct up_mglru_apply *req = &r->armed_req[n];

		for (i = 0; i < req->count; i++) {
			uint32_t bit = req->slot[i] - UP_MGLRU_PAGES;

			if (cool.marked[bit / 64] & (UINT64_C(1) << (bit % 64)))
				return -EPROTO;
		}
	}
	*out = cool;
	return 0;
}

int up_ring_arm_swap(struct up_ring_client *r, const struct up_mglru_apply *req)
{
	return arm_common(r, req, UPR_ARM_SWAP);
}

static int validate_swap_choice(const struct up_ring_client *r,
				const struct up_mglru_apply *req, bool has_spare, uint32_t spare)
{
	int rc = validate_apply_class(req, true);

	if (rc)
		return rc;
	if (has_spare ? (req->count != UP_MGLRU_BATCH || spare >= UP_MGLRU_PAGES) : spare != 0)
		return -EINVAL;
	if (!r->have_epoch)
		return -EAGAIN;
	if (!req->seq || req->seq != r->epoch.seq)
		return -ESTALE;
	for (uint32_t i = 0; i < req->count + has_spare; i++) {
		uint16_t slot = i == req->count ? spare : req->slot[i];
		uint16_t state;

		if (slot >= r->epoch.pages[0])
			return -EINVAL;
		state = r->epoch.state[0][slot];
		if (!(state & UP_MGLRU_PRESENT) || !(state & UP_MGLRU_ELIGIBLE) ||
		    (state & (UP_MGLRU_YOUNG | UP_MGLRU_SWAPPED | UP_MGLRU_WRITEBACK |
			      UP_MGLRU_UNSUPPORTED)))
			return -EINVAL;
		for (uint32_t j = 0; j < i; j++)
			if (req->slot[j] == slot)
				return -EINVAL;
	}
	return 0;
}

static int arm_swap_choice(struct up_ring_client *r, const struct up_mglru_apply *req,
			   struct up_ring_swap_file options, bool pair)
{
	const struct up_ring_swap_spare reserve = { .slot = options.slot };
	bool has_spare = options.flags & UP_RING_SWAP_FILE_SPARE;
	uint32_t nr = pair ? 2U : 1U;
	uint32_t head, after, tail;
	int rc;

	if (!r || !req)
		return -EINVAL;
	rc = guard_not_armed(r);
	if (rc)
		return rc;
	if (r->revoked)
		return -ESTALE;
	if (options.reserved || (options.flags & ~UP_RING_SWAP_FILE_SPARE))
		return -EINVAL;
	if (r->custom_ops && (pair ? !r->ops.arm_swap_file : !r->ops.arm_swap_spare))
		return -ENOTTY;
	if (r->discard_pending)
		return -EAGAIN;
	if (load_acq_u32(&r->cq->flags) & UP_RING_OVERFLOW) {
		r->st.overflows++;
		rc = up_ring_resync(r, NULL);
		return rc < 0 ? rc : -ENOSPC;
	}
	rc = drain_batches(r, false, NULL);
	if (rc)
		return rc;
	rc = check_ring_bounds(r, NULL, &head);
	if (rc)
		return rc;
	if (head != r->sq_tail)
		return -EBUSY;
	rc = validate_swap_choice(r, req, has_spare, options.slot);
	if (rc)
		return rc;
	if (pair) {
		/* Check the full wire value before narrowing to a file slot. */
		if (options.file_spare && (req[1].count != UP_MGLRU_BATCH ||
		    options.file_spare < UP_MGLRU_PAGES || options.file_spare >= UPR_SLOTS))
			return -EINVAL;
		rc = validate_file_run(r, &req[1], 1, options.file_spare);
		if (rc)
			return rc;
		if (options.file_spare &&
		    (r->epoch.state[1][options.file_spare - UP_MGLRU_PAGES] & UP_MGLRU_YOUNG))
			return -EINVAL;
		for (uint32_t i = 0; i < req[1].count; i++)
			if (r->epoch.state[1][req[1].slot[i] - UP_MGLRU_PAGES] & UP_MGLRU_YOUNG)
				return -EINVAL;
	}
	/* Publish the two commands with a single release store, even on
	 * wrap. Neither SQ storage nor caller arguments survive the ioctl. */
	memcpy(r->armed_req, req, nr * sizeof(*req));
	for (uint32_t i = 0; i < nr; i++)
		r->sq->cmd[(head + i) & (UP_RING_SQ_SIZE - 1U)] = r->armed_req[i];
	r->sq_tail += nr;
	store_rel_u32(&r->sq->tail, r->sq_tail);
	r->st.sq_queued += nr;
	r->can_drain = false;
	if (r->custom_ops) {
		rc = pair ? r->ops.arm_swap_file(r->ops.priv, &options) :
			    r->ops.arm_swap_spare(r->ops.priv, &reserve);
	} else {
		rc = pair ? ioctl(r->fd, UP_RING_ARM_SWAP_FILE, &options) :
			    ioctl(r->fd, UP_RING_ARM_SWAP_SPARE, &reserve);
		if (rc < 0)
			rc = neg_errno();
	}
	/* A completed claim can publish DONE before ioctl returns. Only a
	 * rejection with both indices unchanged permits discarding the SQ. */
	tail = load_acq_u32(&r->cq->tail);
	after = load_acq_u32(&r->cq->sq_head);
	if (rc < 0 && after == head && tail == r->cq_head) {
		if (rc == -ENOSPC || (load_acq_u32(&r->cq->flags) & UP_RING_OVERFLOW))
			r->st.overflows++;
		r->discard_pending = true;
		(void)up_ring_resync(r, NULL);
		return rc;
	}
	r->armed = true;
	r->arm_flavor = pair ? UPR_ARM_SWAP_FILE : UPR_ARM_SWAP_SPARE;
	r->run_index = 0;
	r->spare_slot = options.file_spare;
	r->swap_spare_tag = has_spare ? UP_RING_ANON_SPARE | options.slot : 0;
	if (rc || after != r->sq_tail || (tail != r->cq_head && tail - r->cq_head != nr)) {
		r->st.proto_errors++;
		return -EPROTO;
	}
	if (pair)
		r->st.arm_swap_files++;
	else
		r->st.arm_swap_spares++;
	return 0;
}

int up_ring_arm_swap_spare(struct up_ring_client *r, const struct up_mglru_apply *req,
			   uint16_t slot)
{
	struct up_ring_swap_file options = { .slot = slot, .flags = UP_RING_SWAP_FILE_SPARE };

	return arm_swap_choice(r, req, options, false);
}

int up_ring_arm_swap_file(struct up_ring_client *r, const struct up_mglru_apply req[2],
			  const struct up_ring_swap_file *options)
{
	if (!options)
		return -EINVAL;
	return arm_swap_choice(r, req, *options, true);
}

int up_ring_arm_bg(struct up_ring_client *r, const struct up_mglru_apply *req)
{
	return arm_common(r, req, UPR_ARM_BG);
}

int up_ring_arm_bg_swap(struct up_ring_client *r, const struct up_mglru_apply *req)
{
	return arm_common(r, req, UPR_ARM_BG_SWAP);
}

static void save_swap_drain(struct up_ring_client *r, const struct up_mglru_result *res)
{
	uint32_t pending = res->pageout & ~res->reclaimed;
	struct up_mglru_apply *d = &r->swap_drain;

	d->seq = res->seq;
	d->count = 0;
	for (uint32_t i = 0; i < res->count; i++)
		if (pending & (1U << i))
			d->slot[d->count++] = done_slot(&r->armed_req[0], i, res->spare_slot);
}

static int try_consume_armed_done(struct up_ring_client *r,
				  struct up_mglru_result *res_out,
				  int *done_status_out, bool *got_done_out)
{
	enum up_arm_flavor flavor;
	uint32_t cq_tail, index = 0;
	int rc;

	*got_done_out = false;
	rc = check_ring_bounds(r, &cq_tail, NULL);
	if (rc)
		return rc;
	if (r->arm_flavor == UPR_ARM_FILE_RUN) {
		/* There can be only DONEs here. Never apply a new inventory
		 * while userspace has selected pages from the previous one. */
		if (r->run_index >= r->run_count ||
		    cq_tail - r->cq_head > r->run_count - r->run_index ||
		    load_acq_u32(&r->cq->sq_head) != r->sq_tail) {
			r->st.proto_errors++;
			return -EPROTO;
		}
		index = r->run_index;
	} else if (r->arm_flavor == UPR_ARM_SWAP_FILE) {
		uint32_t ready = cq_tail - r->cq_head;

		index = r->run_index;
		if (index > 1U || ((index || ready) && ready != 2U - index) ||
		    load_acq_u32(&r->cq->sq_head) != r->sq_tail) {
			r->st.proto_errors++;
			return -EPROTO;
		}
	} else if (r->arm_flavor == UPR_ARM_SWAP_SPARE) {
		if (cq_tail - r->cq_head > 1U || load_acq_u32(&r->cq->sq_head) != r->sq_tail) {
			r->st.proto_errors++;
			return -EPROTO;
		}
	} else {
		rc = drain_batches(r, true, NULL);
		if (rc)
			return rc;
	}
	if (r->cq_head == cq_tail)
		return 0;
	rc = consume_done_event(r, &r->armed_req[index], res_out, done_status_out);
	if (rc)
		return rc;
	flavor = r->arm_flavor;
	*got_done_out = true;
	if (flavor == UPR_ARM_FILE_RUN) {
		r->run_replaced = r->cool_requested = false;
		if (++r->run_index < r->run_count)
			return 0;
	}
	if (flavor == UPR_ARM_SWAP_FILE && !index) {
		save_swap_drain(r, res_out);
		r->run_index = 1;
		return 0;
	}
	r->armed = false;
	r->arm_flavor = UPR_ARM_NONE;
	r->spare_slot = 0;
	r->swap_spare_tag = 0;
	if (flavor == UPR_ARM_SWAP_SPARE || flavor == UPR_ARM_SWAP_FILE) {
		if (flavor == UPR_ARM_SWAP_SPARE)
			save_swap_drain(r, res_out);
		r->can_drain = r->swap_drain.count != 0;
	} else {
		r->swap_drain.count = 0;
		r->can_drain = ((flavor == UPR_ARM_SWAP || flavor == UPR_ARM_BG_SWAP) &&
				*done_status_out == 0 &&
				(res_out->pageout & ~res_out->reclaimed) != 0);
	}
	return 0;
}

int up_ring_poll_armed(struct up_ring_client *r, struct up_mglru_result *res_out,
		       int *done_status_out, bool *got_done_out)
{
	int revents = 0, rc;
	bool hup_or_err;

	if (got_done_out)
		*got_done_out = false;
	if (!r || !res_out || !done_status_out || !got_done_out || !r->armed)
		return -EINVAL;

	/* Consume DONE first if already published, even after HUP/ERR revoke. */
	rc = try_consume_armed_done(r, res_out, done_status_out, got_done_out);
	if (rc || *got_done_out)
		return rc;

	rc = call_poll_revents(r, &revents);
	if (rc)
		return rc;
	hup_or_err = (revents & POLLHUP) ||
		     ((revents & POLLERR) &&
		      !(load_acq_u32(&r->cq->flags) & UP_RING_OVERFLOW));
	if (hup_or_err)
		mark_revoked(r);

	/* Re-check CQ in case DONE arrived concurrently with poll/revoke. */
	rc = try_consume_armed_done(r, res_out, done_status_out, got_done_out);
	if (rc || *got_done_out)
		return rc;

	if (revents & POLLNVAL)
		return -EBADF;
	if (hup_or_err || r->revoked)
		return -ESTALE;
	return 0;
}

int up_ring_cancel(struct up_ring_client *r, struct up_mglru_result *res_out,
		   int *done_status_out)
{
	bool got = false;
	int rc;

	if (!r || !res_out || !done_status_out || !r->armed)
		return -EINVAL;
	/* A racing charge may have posted DONE right before CANCEL (even after revoke). */
	rc = try_consume_armed_done(r, res_out, done_status_out, &got);
	if (rc)
		return rc;
	if (got)
		return 0;

	rc = call_cancel(r);
	if (rc == 0) {
		r->st.cancels++;
		rc = try_consume_armed_done(r, res_out, done_status_out, &got);
		if (rc)
			return rc;
		if (!got) {
			r->st.proto_errors++;
			return -EPROTO;
		}
		return 0;
	}
	if (rc == -ENOENT) {
		rc = try_consume_armed_done(r, res_out, done_status_out, &got);
		if (rc)
			return rc;
		return got ? 0 : -ENOENT;
	}
	if (rc == -ESTALE)
		mark_revoked(r);
	return rc;	/* -EBUSY when charge is actively running in kernel; r->armed stays true */
}

const struct up_ring_stats *up_ring_get_stats(const struct up_ring_client *r)
{
	return r ? &r->st : NULL;
}
