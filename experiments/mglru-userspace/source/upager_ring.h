/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Reusable userspace client for the MGLRU shared-memory CQ/SQ ring ABI.
 *
 * Pure C11, single producer / single consumer per ring.
 * - Opens a ring from region_fd (up_ring_open) or attaches directly to an
 *   inherited ring_fd across exec (up_ring_attach).
 * - Maps CQ shared read-only at offset 0 and SQ shared read/write at page
 *   offset UP_RING_SQ_PGOFF.
 * - Uses acquire loads of kernel indices/flags and release stores of user
 *   indices, with strict bounds checks on monotonic u32 indices.
 * - Reconstructs struct up_mglru_epoch across full and delta REFRESH batches,
 *   and maintains an O(1) page-aligned physical-address -> relative slot table
 *   solely for currently ELIGIBLE slots (never logs or prints PA/PFN/VA).
 * - Supports synchronous UP_RING_ENTER / UP_RING_DRAIN and asynchronous
 *   one-shot UP_RING_ARM / UP_RING_ARM_SWAP / UP_RING_ARM_SWAP_SPARE / UP_RING_ARM_BG /
 *   UP_RING_ARM_BG_SWAP, paired UP_RING_ARM_SWAP_FILE and queued
 *   UP_RING_ARM_FILE_RUN / UP_RING_CANCEL.
 */
#ifndef UPAGER_RING_H
#define UPAGER_RING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <linux/upager_batch.h>

#ifndef UP_RING_ARM_BG_SWAP
#define UP_RING_ARM_BG_SWAP _IO(0xb7, 124)
#endif
#ifndef UP_RING_ARM_FILE_RUN
#define UP_RING_ARM_FILE_RUN _IO(0xb7, 125)
#define UP_RING_FILE_RUN_MAX 4
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define UPR_SLOTS (2U * UP_MGLRU_PAGES)

/* Optional syscall hooks for offline unit tests (ops == NULL uses real fd
 * ioctl/poll; a NULL ioctl hook in custom ops fails with -ENOTTY without
 * invoking any other callback). */
struct up_ring_ops {
	int (*refresh)(void *priv);
	int (*resync)(void *priv);
	int (*enter)(void *priv);
	int (*check_poll)(void *priv, int *revents_out);
	int (*arm)(void *priv);
	int (*cancel)(void *priv);
	void *priv;
	int (*arm_swap)(void *priv);
	int (*arm_bg)(void *priv);
	int (*drain)(void *priv);
	int (*arm_bg_swap)(void *priv);
	int (*arm_file_run)(void *priv);
	int (*peek)(void *priv, struct up_ring_peek *out);
	int (*replace)(void *priv, const struct up_mglru_apply *req);
	int (*peek_run)(void *priv, struct up_ring_run_peek *out);
	int (*replace_run)(void *priv, const struct up_ring_run_replace *req);
	int (*replace_trim)(void *priv, const struct up_ring_run_replace *req);
	int (*cool_run)(void *priv, struct up_ring_run_cool *out);
	int (*replace_spare)(void *priv, const struct up_ring_run_spare *req);
	int (*arm_swap_spare)(void *priv, const struct up_ring_swap_spare *req);
	int (*arm_swap_file)(void *priv, const struct up_ring_swap_file *options);
};

struct up_ring_stats {
	uint64_t refreshes, resyncs, full_syncs;
	uint64_t ev_add, ev_mod, ev_del, ev_done;
	uint64_t sq_queued, sq_discarded, cq_discarded;
	uint64_t enters, done_ok, done_err;
	uint64_t empty_wakeups, overflows, revokes, proto_errors;
	uint64_t arms, cancels, armed_busy_rejects;
	uint64_t arm_swaps, arm_bgs, drains;
	uint64_t arm_bg_swaps;
	uint64_t arm_file_runs;
	uint64_t arm_swap_spares;
	uint64_t arm_swap_files;
};

struct up_ring_client;

/* Open a ring from an ENABLEd region_fd via UP_PRE_MGLRU_RING and mmap CQ/SQ.
 * On failure returns NULL and sets *err_out (if non-NULL) to negative -errno. */
struct up_ring_client *up_ring_open(int region_fd, int *err_out);

/* Attach directly to an already-opened ring_fd (e.g. inherited across exec)
 * and mmap CQ/SQ.  Does not close ring_fd on up_ring_close(). */
struct up_ring_client *up_ring_attach(int ring_fd, int *err_out);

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

/* True while an UP_RING_ARM batch is outstanding (REFRESH/ARM forbidden). */
bool up_ring_is_armed(const struct up_ring_client *r);

/* True once permanent scope revocation (POLLHUP/POLLERR or -ESTALE) is seen. */
bool up_ring_is_revoked(const struct up_ring_client *r);

/* True if the most recently consumed BEGIN..END batch was a full inventory. */
bool up_ring_last_batch_full(const struct up_ring_client *r);

/* Issue UP_RING_REFRESH(0) (automatically falling back to UP_RING_RESYNC(0) on
 * -ENOSPC or UP_RING_OVERFLOW), consume BEGIN..END, update reconstructed
 * up_mglru_epoch and eligible PA->slot map, and copy epoch to *epoch_out if
 * non-NULL.  Returns -EBUSY while armed. */
int up_ring_refresh(struct up_ring_client *r, struct up_mglru_epoch *epoch_out);

/* Discard unread CQ events and unsent SQ commands, issue UP_RING_RESYNC(0),
 * and consume the new full BEGIN(full=1)..END inventory.  -EBUSY while armed. */
int up_ring_resync(struct up_ring_client *r, struct up_mglru_epoch *epoch_out);

/* Handle a select() readable notification on up_ring_fd(r) when NOT armed:
 * - Returns -EBUSY if currently armed (use up_ring_poll_armed() instead).
 * - Returns -ESTALE if REVOKE / stale scope caused POLLHUP|POLLERR.
 * - Runs up_ring_resync() if UP_RING_OVERFLOW is set.
 * - Consumes pending CQ BEGIN..END batches, or triggers up_ring_refresh() when
 *   woken due to a kernel generation/state change with no CQ events queued. */
int up_ring_on_readable(struct up_ring_client *r, struct up_mglru_epoch *epoch_out,
			bool *updated_out);

/* Copy the latest reconstructed up_mglru_epoch without any syscall.
 * This is the inventory as sampled. DONE does not rewrite the sample.
 * Returns -EAGAIN if no BEGIN..END batch has completed yet. */
int up_ring_get_epoch(const struct up_ring_client *r, struct up_mglru_epoch *epoch_out);

/* Resolve a physical address (page-aligned internally) to its logical slot
 * (0..8191 anon, 8192..16383 file).  Only currently ELIGIBLE slots with a
 * nonzero kernel-supplied phys_addr are indexed. A reclaimed slot is
 * unavailable from consumption of DONE until a new inventory confirms
 * eligibility. Never prints PA/PFN/VA.
 * Returns 0 on hit, -ENOENT on miss, -EINVAL on invalid arguments. */
int up_ring_lookup_pa(const struct up_ring_client *r, uint64_t phys_addr,
		      uint16_t *slot_out);

/* First inventory with this canonical eligible identity. Zero if stale,
 * missing, reclaimed or superseded by another slot. Reclaim ends identity
 * even if the next inventory reports the same PA. No PA escapes. */
uint64_t up_ring_slot_since(const struct up_ring_client *r, uint64_t seq, uint32_t slot);
static inline bool up_ring_slot_unique(const struct up_ring_client *r, uint64_t seq,
				      uint32_t slot)
{
	return up_ring_slot_since(r, seq, slot) != 0;
}

/* Stage one up_mglru_apply into SQ without calling UP_RING_ENTER yet.
 * Refuses with -EBUSY while armed, or -ENOSPC when UP_RING_OVERFLOW is set. */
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

/* Stage one file-only up_mglru_apply into SQ and issue UP_RING_ARM(0).
 * Success advances sq_head by 1 without emitting DONE yet and marks the client
 * armed until DONE is consumed. A direct file ARM can also be inspected
 * and replaced while still unclaimed.
 * On failure, cleans up the unconsumed SQ entry via RESYNC and returns -errno. */
int up_ring_arm(struct up_ring_client *r, const struct up_mglru_apply *req);

/* Query cold file offsets for an outstanding direct file ARM. Input seq
 * comes from the accepted ARM. Output is untouched on error. The bitmap
 * is advisory and does not prevent a concurrent claim. */
int up_ring_peek(struct up_ring_client *r, struct up_ring_peek *out);

/* Replace the whole direct file ARM using its existing sequence and count.
 * Only success changes the slot order used to decode the single DONE.
 * Neither PEEK nor REPLACE polls, advances SQ/CQ or cancels the ARM.
 * After any error keep settling the outstanding batch normally. */
int up_ring_replace(struct up_ring_client *r, const struct up_mglru_apply *req);

/* Submit 1..4 disjoint file batches from the current inventory as one run.
 * Each poll_armed/cancel returns at most one DONE, in command order. Keep
 * calling while up_ring_is_armed() holds, including during shutdown. An
 * ambiguous SQ acknowledgement returns -EPROTO with armed still set.
 * A rejected run triggers RESYNC. If that fails, REFRESH retries RESYNC
 * and the pending SQ entries cannot be executed with ENTER.
 * No automatic downgrade to a single ARM on unsupported kernels. */
int up_ring_arm_file_run(struct up_ring_client *r,
			 const struct up_mglru_apply *reqs, uint32_t nr);

/* Query the pending suffix at the next unconsumed DONE index. A claim
 * can still win. The output is unchanged on any failure. */
int up_ring_peek_run(struct up_ring_client *r, struct up_ring_run_peek *out);

/* Pass a packed array, reqs[0] for the next unconsumed command, through
 * the end of the run. Keep each command's seq and count and avoid every
 * prefix slot. Only synchronous success changes future DONE decoding.
 * Neither operation consumes completions. On failure keep settling the
 * previously accepted commands via poll_armed/cancel. */
int up_ring_replace_run(struct up_ring_client *r,
			const struct up_mglru_apply *reqs, uint32_t nr);

/* Like replace_run, but every previously accepted pending command must
 * be full, and only the last replacement may shrink to 1..32 slots.
 * Success retains one DONE per command, with its new slot count. */
int up_ring_replace_trim(struct up_ring_client *r,
			 const struct up_mglru_apply *reqs, uint32_t nr);

/* Replace a full suffix and reserve one distinct absolute file slot for
 * the final command's last entry. Any successful replacement supersedes
 * the previous reserve. Failures leave the accepted commands and reserve
 * intact. COOL is unavailable at a cursor replaced with a spare. */
int up_ring_replace_spare(struct up_ring_client *r,
			  const struct up_mglru_apply *reqs, uint32_t nr, uint16_t slot);

/* After successful replace_run, start one observation at the same cursor
 * with at least two full commands pending. Only unselected file slots
 * can be marked. A dispatched ioctl may have cleared young bits even on
 * error, so do not retry at this cursor. Errors leave out and DONE order
 * unchanged. */
int up_ring_cool_run(struct up_ring_client *r, struct up_ring_run_cool *out);

/* Stage one homogeneous anon-only up_mglru_apply (slots 0..8191) into SQ and
 * issue UP_RING_ARM_SWAP(0) for owner memory.max anonymous swap reclaim.
 * Unlocks a one-shot UP_RING_DRAIN window when DONE completes with status == 0
 * and (DONE.pageout & ~DONE.reclaimed) != 0. */
int up_ring_arm_swap(struct up_ring_client *r, const struct up_mglru_apply *req);

/* Arm one full direct anonymous batch plus a distinct cold anonymous
 * slot (unencoded, including zero). An ambiguous acknowledgement leaves
 * the client armed and returns -EPROTO. Never retry as ordinary ARM_SWAP.
 * A successful DONE carries zero or UP_RING_ANON_SPARE | slot. In the
 * latter case bit 31 describes slot in every mask. Use the unencoded
 * effective slots from pageout & ~reclaimed when submitting DRAIN. */
int up_ring_arm_swap_spare(struct up_ring_client *r, const struct up_mglru_apply *req,
			   uint16_t slot);

/* One direct claim with two cold lists from the same inventory. Start
 * with zeroed options. Each full list may have an independent spare.
 * For anonymous slots use UP_RING_SWAP_FILE_SPARE and slot. For file
 * slots use the raw absolute file_spare. Poll or cancel twice to consume
 * the jointly published DONEs in anonymous, file order. A successful file
 * DONE describes an effective prefix of 0..req[1].count slots. Only a
 * 32-slot prefix can report a switch, with the raw file slot in spare_slot.
 * Errors carry the submitted count. DRAIN opens
 * only after both DONEs and uses only the effective anonymous slots.
 * Ambiguous acknowledgement leaves the client armed with -EPROTO. */
int up_ring_arm_swap_file(struct up_ring_client *r, const struct up_mglru_apply req[2],
			  const struct up_ring_swap_file *options);

/* Stage one homogeneous file-only up_mglru_apply (slots 8192..16383) into SQ
 * and issue UP_RING_ARM_BG(0) for background kswapd inactive-file reclaim. */
int up_ring_arm_bg(struct up_ring_client *r, const struct up_mglru_apply *req);

/* Stage one homogeneous inactive-anon up_mglru_apply (slots 0..8191) into SQ
 * and issue UP_RING_ARM_BG_SWAP(0) for background kswapd inactive-anon swap
 * reclaim.  Never falls back to direct ARM_SWAP or file ARM/ARM_BG.  Unlocks
 * a one-shot UP_RING_DRAIN window when DONE completes with status == 0 and
 * (DONE.pageout & ~DONE.reclaimed) != 0. */
int up_ring_arm_bg_swap(struct up_ring_client *r, const struct up_mglru_apply *req);

/* Hint after a successful anonymous DONE (both DONEs for ARM_SWAP_FILE)
 * with (pageout & ~reclaimed) != 0. REFRESH, RESYNC, ENTER, ARM*, DRAIN
 * and revocation end it. For ARM_SWAP_SPARE and ARM_SWAP_FILE, a subset rejected
 * with -EINVAL leaves the DRAIN opportunity open. The kernel checks
 * the live receipt and its expiry at submission. */
bool up_ring_can_drain(const struct up_ring_client *r);

/* Consume one staged SQ command via UP_RING_DRAIN(0). Submit any nonempty
 * subset of pending effective slots without duplicates, in caller-chosen
 * order. DONE masks index this DRAIN command. The kernel consumes a staged
 * invalid subset and reports the error through DONE.status. A stale
 * receipt (-ESTALE) does not establish permanent revocation. */
int up_ring_drain_enter(struct up_ring_client *r, struct up_mglru_result *res_out,
			int *done_status_out);

/* Validate an anonymous request (slots 0..8191), stage one SQ command,
 * and execute up_ring_drain_enter(). For ARM_SWAP_SPARE and ARM_SWAP_FILE
 * reject an invalid subset locally before publishing any SQ entry. */
int up_ring_drain(struct up_ring_client *r, const struct up_mglru_apply *req,
		  struct up_mglru_result *res_out, int *done_status_out);

/* Non-blocking check for UP_RING_DONE while armed (never calls REFRESH).
 * - If DONE is in CQ: consumes it, sets *got_done_out=true, populates
 *   *res_out and *done_status_out, and returns 0. Only the last DONE
 *   of a file run or pair clears armed state. A full successful DONE can
 *   report an accepted spare in res_out->spare_slot. In that case all
 *   mask bits at index 31 describe the spare, including recent. The same rule applies
 *   to a DONE returned through up_ring_cancel().
 * - If CQ is empty and poll reports POLLHUP/POLLERR: latches revoked while
 *   keeping armed=true (*got_done_out=false) and returns -ESTALE so the caller
 *   can still issue UP_RING_CANCEL or wait boundedly for an in-flight DONE.
 * - If CQ is empty and still waiting: sets *got_done_out=false and returns 0. */
int up_ring_poll_armed(struct up_ring_client *r, struct up_mglru_result *res_out,
		       int *done_status_out, bool *got_done_out);

/* Cancel an armed batch via UP_RING_CANCEL(0) and consume its UP_RING_DONE
 * (typically *done_status_out == -ECANCELED, or a racing charge result if the
 * charge completed right before CANCEL).  Remains usable after revoke while an
 * accepted ARM is still outstanding.  Returns -EBUSY (keeping armed=true) if
 * the charge is actively running in kernel (caller should wait briefly and
 * poll_armed / retry boundedly). For a file run, a queued DONE takes
 * precedence over CANCEL. Recheck armed and cancel the suffix as needed. */
int up_ring_cancel(struct up_ring_client *r, struct up_mglru_result *res_out,
		   int *done_status_out);

const struct up_ring_stats *up_ring_get_stats(const struct up_ring_client *r);

#ifdef __cplusplus
}
#endif
#endif /* UPAGER_RING_H */
