/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Reusable userspace client for the MGLRU shared-memory CQ/SQ ring ABI.
 *
 * Pure C11, single producer / single consumer per ring.
 * - Maps CQ shared read-only at offset 0 and SQ shared read/write at page
 *   offset UP_RING_SQ_PGOFF.
 * - Uses acquire loads of kernel indices/flags and release stores of user
 *   indices, with strict bounds checks on monotonic u32 indices.
 * - Reconstructs struct up_mglru_epoch across full and delta REFRESH batches,
 *   and maintains an O(1) page-aligned physical-address -> relative slot table
 *   solely for currently ELIGIBLE slots (never logs or prints PA/PFN/VA).
 * - Handles select()/poll() readable wakeups (including state-change wakeups
 *   with an empty CQ and REVOKE POLLHUP|POLLERR) and UP_RING_OVERFLOW/-ENOSPC
 *   recovery via UP_RING_RESYNC.
 */
#ifndef UPAGER_RING_H
#define UPAGER_RING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <linux/upager_batch.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UPR_SLOTS (2U * UP_MGLRU_PAGES)

/* Optional syscall hooks for offline unit tests (NULL uses real fd ioctl/poll). */
struct up_ring_ops {
	int (*refresh)(void *priv);
	int (*resync)(void *priv);
	int (*enter)(void *priv);
	int (*check_poll)(void *priv, int *revents_out);
	void *priv;
};

struct up_ring_stats {
	uint64_t refreshes, resyncs, full_syncs;
	uint64_t ev_add, ev_mod, ev_del, ev_done;
	uint64_t sq_queued, sq_discarded, cq_discarded;
	uint64_t enters, done_ok, done_err;
	uint64_t empty_wakeups, overflows, revokes, proto_errors;
};

struct up_ring_client;

/* Open a ring from an ENABLEd region_fd via UP_PRE_MGLRU_RING and mmap CQ/SQ.
 * On failure returns NULL and sets *err_out (if non-NULL) to negative -errno. */
struct up_ring_client *up_ring_open(int region_fd, int *err_out);

/* Construct a client over caller-supplied poll_fd, CQ/SQ memory and ops
 * (used by offline unit tests with pipe/socketpair + select()). */
struct up_ring_client *up_ring_open_custom(int poll_fd,
					   const struct up_ring_cq *cq,
					   struct up_ring_sq *sq,
					   const struct up_ring_ops *ops,
					   int *err_out);

void up_ring_close(struct up_ring_client *r);

/* Pollable file descriptor for select() / poll(). */
int up_ring_fd(const struct up_ring_client *r);

/* Issue UP_RING_REFRESH(0) (automatically falling back to UP_RING_RESYNC(0) on
 * -ENOSPC or UP_RING_OVERFLOW), consume BEGIN..END, update reconstructed
 * up_mglru_epoch and eligible PA->slot map, and copy epoch to *epoch_out if
 * non-NULL.  Returns 0 on success or negative -errno. */
int up_ring_refresh(struct up_ring_client *r, struct up_mglru_epoch *epoch_out);

/* Discard unread CQ events and unsent SQ commands, issue UP_RING_RESYNC(0),
 * and consume the new full BEGIN(full=1)..END inventory. */
int up_ring_resync(struct up_ring_client *r, struct up_mglru_epoch *epoch_out);

/* Handle a select() readable notification on up_ring_fd(r):
 * - Returns -ESTALE if REVOKE / stale scope caused POLLHUP|POLLERR.
 * - Runs up_ring_resync() if UP_RING_OVERFLOW is set.
 * - Consumes pending CQ BEGIN..END batches, or triggers up_ring_refresh() when
 *   woken due to a kernel generation/state change with no CQ events queued.
 * Sets *updated_out (if non-NULL) to true if the epoch snapshot was updated. */
int up_ring_on_readable(struct up_ring_client *r, struct up_mglru_epoch *epoch_out,
			bool *updated_out);

/* Copy the latest reconstructed up_mglru_epoch without any syscall.
 * Returns -EAGAIN if no BEGIN..END batch has completed yet. */
int up_ring_get_epoch(const struct up_ring_client *r, struct up_mglru_epoch *epoch_out);

/* Resolve a physical address (page-aligned internally) to its logical slot
 * (0..8191 anon, 8192..16383 file).  Only currently ELIGIBLE slots with a
 * nonzero kernel-supplied phys_addr are indexed.  Never prints PA/PFN/VA.
 * Returns 0 on hit, -ENOENT on miss, -EINVAL on invalid arguments. */
int up_ring_lookup_pa(const struct up_ring_client *r, uint64_t phys_addr,
		      uint16_t *slot_out);

/* Stage one up_mglru_apply into SQ without calling UP_RING_ENTER yet.
 * Refuses with -ENOSPC when UP_RING_OVERFLOW is set or SQ is full. */
int up_ring_sq_enqueue(struct up_ring_client *r, const struct up_mglru_apply *req);

/* Consume one staged SQ command via UP_RING_ENTER(0) and read its UP_RING_DONE.
 * On -ENOSPC / UP_RING_OVERFLOW, stops submitting, discards CQ & unsent SQ via
 * UP_RING_RESYNC(0), and returns -ENOSPC. */
int up_ring_enter(struct up_ring_client *r, struct up_mglru_result *res_out,
		  int *done_status_out);

/* Convenience wrapper: stage one command into SQ and execute up_ring_enter().
 * Never substitutes replacement pages when *done_status_out is negative. */
int up_ring_apply(struct up_ring_client *r, const struct up_mglru_apply *req,
		  struct up_mglru_result *res_out, int *done_status_out);

const struct up_ring_stats *up_ring_get_stats(const struct up_ring_client *r);

#ifdef __cplusplus
}
#endif
#endif /* UPAGER_RING_H */
