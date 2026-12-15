/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_UPAGER_BATCH_H
#define _UAPI_UPAGER_BATCH_H
#include <linux/types.h>
#include <linux/ioctl.h>

#define UP_BATCH_INACTIVE _IO(0xb7, 3)
#define UP_BATCH_AGE_FOLLOW _IO(0xb7, 2)
#define UP_BATCH_AGE_FIRST _IO(0xb7, 1)

/* Experimental guest ABI. Indices are valid only for the named request. */
#define UP_BATCH_WORDS 8
#define UP_BATCH_MAX (64 * UP_BATCH_WORDS)
#define UP_BATCH_REFERENCED 1
#define UP_BATCH_ACTIVE 2
#define UP_BATCH_DIRTY 4
#define UP_BATCH_UNMAPPED_SWAP 8
#define UP_BATCH_FILE 16
/* Slot i is the ith set bit of the preceding active reply, in bit order. */
#define UP_BATCH_FOLLOWED 32
#define UP_PRE_WINDOWS 4
#define UP_BG_WINDOWS 16
struct up_pre_indices {
	__u32 fd;
	__u32 window;
	__aligned_u64 seq;
	__u32 start;
	__u32 count;
	__aligned_u64 index[64];
};
#define UP_PRE_INDICES _IOWR(0xb7, 5, struct up_pre_indices)
struct up_pre_stats {
	__u32 selected, queued, taken, dropped;
	__u32 isolated, reclaimed, direct, kswapd;
	__aligned_u64 fallback;
};
/* Submit a cgroup v2 directory fd. Returns a new selection fd. */
#define UP_PRE_BIND _IOW(0xb7, 6, __s32)
#define UP_PRE_STATS _IOR(0xb7, 4, struct up_pre_stats)
/* Stop new takes. Retry EAGAIN until in-flight reclaim completes.
 * queued and dropped freeze at retirement. Close releases unused pages.
 */
#define UP_PRE_RETIRE _IOR(0xb7, 7, struct up_pre_stats)
/* Prepare one disjoint successor on an externally bound selection fd. */
#define UP_PRE_NEXT _IO(0xb7, 8)
#define UP_PRE_BIND_ANON _IOW(0xb7, 9, __s32)
/* Successful pageout submissions, available after retirement. */
#define UP_PRE_PAGEOUT _IOR(0xb7, 10, __u32)
/* Active file nomination uses UP_BG_WINDOWS offers, for direct pressure only. */
#define UP_PRE_BIND_AGE_FILE _IOW(0xb7, 11, __s32)
#define UP_PRE_AGED _IOR(0xb7, 12, __u32)
/* Write two arrays of UP_BG_WINDOWS replies. The second is a subset of
 * the first on the same offers. Only fully aged batches are forwarded.
 */
#define UP_PRE_BIND_CHAIN _IOW(0xb7, 13, __s32)
struct up_pre_chain {
	struct up_pre_stats second;
	__u32 authorized, cancelled;
};
#define UP_PRE_CHAIN _IOR(0xb7, 14, struct up_pre_chain)
#define UP_PRE_BIND_CHAIN_ANON _IOW(0xb7, 15, __s32)
/* POLLIN on the active anon chain offers an inactive successor. */
#define UP_PRE_CACHE_NEXT _IO(0xb7, 16)
struct up_pre_transfer {
	__u32 parent_queued;
	__u32 automatic;
};
#define UP_PRE_TRANSFER _IOR(0xb7, 20, struct up_pre_transfer)
/* Guest-wide failed ticket trylocks for memcg direct inactive file. */
#define UP_PRE_FILE_BUSY _IOR(0xb7, 17, __u64)
/* External single-ticket inactive file selection for global kswapd only. */
#define UP_PRE_BIND_BACKGROUND _IOW(0xb7, 18, __s32)
/* Disjoint inactive file successor on a background selection only. */
#define UP_PRE_BG_NEXT _IO(0xb7, 23)
/* One advisory queue length, no accounting or retirement guarantee. */
#define UP_PRE_REMAINING _IOR(0xb7, 19, __u32)

/* One joint offer, first 32 inactive anon then 32 inactive file.
 * Select exactly 32, with at least one from each class. One take only.
 * queued at retirement counts unused nominations, including released tails.
 */
#define UP_PRE_BIND_MIX _IOW(0xb7, 21, __s32)
struct up_pre_mix {
	struct up_pre_stats anon, file;
	__u32 before_anon, before_file, cap_anon, cap_file, priority, pageout;
};
#define UP_PRE_MIX_RETIRE _IOR(0xb7, 22, struct up_pre_mix)

struct up_batch_offer {
	__aligned_u64 seq;
	__u32 count;
	__u32 limit;
	__u8 flags[UP_BATCH_MAX];
};

struct up_batch_reply {
	__aligned_u64 seq;
	__aligned_u64 mask[UP_BATCH_WORDS];
};

/* IA then IF. Class masks and the split for each total scan budget are
 * independent. Each mask selects 384 of 512. Zero pairs decline the
 * corresponding total. A declined or infeasible direct pass ends the
 * ticket, releasing unused slots before native fallback. An all-zero
 * table releases its slots at commit. Retirement reports unused slots
 * as queued even after early release, and expiry as dropped.
 */
/* PLAN uses the QUOTA wire format and retire command. If both weights
 * and both protected caps are positive, PLAN may assign the whole
 * budget to one class, including a total of one. As for QUOTA, either
 * queue becoming empty ends the ticket.
 */
#define UP_PRE_BIND_PLAN _IOW(0xb7, 26, __s32)
#define UP_PRE_BIND_QUOTA _IOW(0xb7, 24, __s32)
struct up_quota_reply {
	struct up_batch_reply masks[2];
	__u16 anon[513], file[513];
};

/* WIDE uses PLAN rules, four 512-slot offers per class. The first
 * four offers cover anonymous pages. Select 384 from each offer.
 * The per-pass budget stays at most 512, across 64 recorded passes.
 */
#define UP_PRE_BIND_WIDE _IOW(0xb7, 27, __s32)
#define UP_WIDE_WINDOWS 8
struct up_wide_reply {
	struct up_batch_reply masks[UP_WIDE_WINDOWS];
	__u16 anon[513], file[513];
};

struct up_quota_round {
	__u32 before_anon, before_file, cap_anon, cap_file, priority;
	__u32 assigned_anon, assigned_file, taken_anon, taken_file;
	__u32 isolated_anon, isolated_file, reclaimed_anon, reclaimed_file, pageout;
};

struct up_quota_result {
	struct up_pre_stats anon, file;
	__u32 count, overflow;
	struct up_quota_round rows[64];
};
#define UP_PRE_QUOTA_RETIRE _IOR(0xb7, 25, struct up_quota_result)
/* Extend WIDE with four active-file offers. An enabled active-file
 * budget b may be reduced to any integer in [ceil(b/2), b].
 */
#define UP_TRI_WINDOWS 12
#define UP_PRE_BIND_TRI _IOW(0xb7, 28, __s32)
struct up_tri_reply {
	struct up_batch_reply masks[UP_TRI_WINDOWS];
	__u16 anon[513], file[513], age[513];
};
struct up_age_row {
	__u32 before, assigned, taken, isolated, aged;
};
struct up_tri_result {
	struct up_quota_result base;
	struct up_pre_stats active;
	struct up_age_row aging[64];
};
#define UP_PRE_TRI_RETIRE _IOR(0xb7, 29, struct up_tri_result)
/* EARLY also consumes a positive active-file budget on passes with
 * neither inactive class scheduled. Such rows have zero inactive totals.
 * The TRI wire format and retire command are unchanged.
 */
#define UP_PRE_BIND_EARLY _IOW(0xb7, 30, __s32)
/* BUDGET also lets userspace set the combined inactive budget.
 * For original b > 0 allow ceil(b/2) through b, or (0,0) to decline.
 * No inactive scans may be introduced when b == 0.
 */
#define UP_PRE_BIND_BUDGET _IOW(0xb7, 31, __s32)
/* QUAD appends four active-anon windows to the EARLY format.
 * Only scan-loop aging participates. The later anon rebalance is native.
 */
#define UP_QUAD_WINDOWS 16
#define UP_PRE_BIND_QUAD _IOW(0xb7, 32, __s32)
struct up_quad_reply {
	struct up_batch_reply masks[UP_QUAD_WINDOWS];
	__u16 anon[513], file[513], age[513], age_anon[513];
};
struct up_quad_result {
	struct up_tri_result tri;
	struct up_pre_stats active_anon;
	struct up_age_row aging_anon[64];
};
#define UP_PRE_QUAD_RETIRE _IOR(0xb7, 33, struct up_quad_result)
/* Reuse QUAD offers and reply. The additional anonymous rebalance
 * after a scan consults age_anon[SWAP_CLUSTER_MAX] independently.
 * Its consumption is included in quad.active_anon, not in scan rows.
 */
#define UP_PRE_BIND_TAIL _IOW(0xb7, 34, __s32)
/* Global kswapd only, scoped to the bound non-root lruvec. */
#define UP_PRE_BIND_BG_TAIL _IOW(0xb7, 36, __s32)
struct up_tail_result {
	struct up_quad_result quad;
	struct up_age_row tail;
	__u32 calls, reserved;
};
#define UP_PRE_TAIL_RETIRE _IOR(0xb7, 35, struct up_tail_result)
/* Background offers and ledger unchanged. Only the reply tables grow. */
#define UP_PRE_BIND_BG_WIDE _IOW(0xb7, 37, __s32)
struct up_bg_wide_reply {
	struct up_batch_reply masks[UP_QUAD_WINDOWS];
	__u16 anon[1025], file[1025], age[1025], age_anon[1025];
};
/* Explicit memory.reclaim route. Same offers and reply as TAIL.
 * Proactive counters follow IA, IF, AF, AA offer order.
 */
#define UP_PRE_BIND_PROACTIVE _IOW(0xb7, 38, __s32)
struct up_proactive_result {
	struct up_tail_result base;
	__u32 proactive[4];
};
#define UP_PRE_PROACTIVE_RETIRE _IOR(0xb7, 39, struct up_proactive_result)
/* One explicit memory node and memcg for the proactive route only. */
struct up_node_bind {
	__s32 cgfd;
	__u32 nid;
	__u32 reserved[2];
};
/* Two sibling memory cgroups may coexist on the same explicit node.
 * Each fd uses the proactive reply and retirement format.
 */
#define UP_PRE_BIND_SCOPE _IOW(0xb7, 42, struct up_node_bind)
/* Diagnostic only. Bracket the first inactive cluster of each round.
 * Times are CLOCK_MONOTONIC ns. The writer uses its active PID namespace.
 */
#define UP_PRE_BIND_TIMED _IOW(0xb7, 53, struct up_node_bind)
struct up_cluster_time {
	__aligned_u64 start_ns, end_ns;
	__u32 pid, cpu, file, pages;
};
struct up_scope_times {
	struct up_cluster_time first[64];
};
#define UP_PRE_SCOPE_TIMES _IOR(0xb7, 54, struct up_scope_times)
/* One diagnostic window for a single pinned proactive writer on this CPU.
 * Sum requested pages on failed trylock, not pages scanned or reclaimed.
 */
struct up_writer_busy {
	__aligned_u64 start_ns, end_ns, anon, file, active, active_anon;
	__u32 pid, cpu, passes, tails;
};
#define UP_PRE_BUSY_BEGIN _IO(0xb7, 55)
#define UP_PRE_BUSY_END _IOR(0xb7, 56, struct up_writer_busy)
/* Same diagnostic, one additional nonblocking reservation attempt after
 * contention. The existing busy fields count only unresolved misses.
 */
struct up_writer_retry {
	struct up_writer_busy busy;
	__aligned_u64 first_ns, last_ns;
	__u32 passes, tails;
};
#define UP_PRE_RETRY_BEGIN _IO(0xb7, 57)
#define UP_PRE_RETRY_END _IOR(0xb7, 58, struct up_writer_retry)
#define UP_PRE_BIND_NODE _IOW(0xb7, 40, struct up_node_bind)
/* Same 16 offers as BG_WIDE, exactly 448 picks per window. */
#define UP_PRE_BIND_BG_DEEP _IOW(0xb7, 41, __s32)
struct up_bg_deep_reply {
	struct up_batch_reply masks[UP_QUAD_WINDOWS];
	__u16 anon[2049], file[2049], age[2049], age_anon[2049];
};
/* Optional second distribution for an exhausted file queue. A zero
 * alternate disables it. Anonymous share is the rest of the same budget.
 */
#define UP_PRE_BIND_BG_ALT _IOW(0xb7, 44, __s32)
struct up_bg_alt_reply {
	struct up_bg_deep_reply primary;
	__u16 alt_file[2049];
	__u16 reserved[3];
};
/* BG_ALT with six offers per class. Keep the 2048-page budget per round
 * and select exactly 448 pages from each of the 24 offers.
 */
#define UP_PRE_BIND_BG_SIX _IOW(0xb7, 104, __s32)
#define UP_BG_SIX_WINDOWS 24
struct up_bg_six_reply {
	struct up_batch_reply masks[UP_BG_SIX_WINDOWS];
	__u16 anon[2049], file[2049], age[2049], age_anon[2049];
	__u16 alt_file[2049];
	__u16 reserved[3];
};
/* Each bit permits one later inactive-file visit after successful aging.
 * Word 0 bit 0 denotes the first selected active-file slot, in offer order.
 * The file ledger includes saved slots after its initial 2688 nominations.
 */
#define UP_PRE_BIND_BG_FOLLOW _IOW(0xb7, 105, __s32)
#define UP_FOLLOW_WORDS 42
struct up_bg_follow_reply {
	struct up_bg_six_reply base;
	__aligned_u64 allow[UP_FOLLOW_WORDS];
	/* Per kswapd node-aging opportunity, 0 retains native aging. */
	__u32 node_pages, reserved;
};
struct up_follow_info {
	__aligned_u64 saved[UP_FOLLOW_WORDS];
	__u32 calls;
	struct up_age_row node;
};
#define UP_PRE_FOLLOW_INFO _IOR(0xb7, 106, struct up_follow_info)
/* Fixed window positions, independent lengths. Inactive anon occupies
 * 0..11, inactive file 12..17, active file 18..23 and active anon 24..29.
 * Empty windows still have sequence numbers. Select at least one candidate
 * per class. Within inactive anon visit first (a subset of masks) before
 * the remaining nominations, preserving ascending slot order in each set.
 * allow indexes only the compacted active file selection as in BG_FOLLOW.
 */
#define UP_PRE_BIND_BG_FLEX _IOW(0xb7, 107, __s32)
/* Same reply and candidate layout as BG_FLEX. For every native
 * inactive budget b, require ceil(b / 2) <= anon[b] + file[b] <= b,
 * including a zero sum at b=0. Per-class and live limits still apply.
 */
#define UP_PRE_BIND_BG_VOLUME _IOW(0xb7, 108, __s32)
#define UP_FLEX_ANON_WINDOWS 12
#define UP_FLEX_CLASS_WINDOWS 6
#define UP_FLEX_WINDOWS (UP_FLEX_ANON_WINDOWS + 3 * UP_FLEX_CLASS_WINDOWS)
struct up_bg_flex_reply {
	struct up_batch_reply masks[UP_FLEX_WINDOWS];
	__u16 anon[2049], file[2049], age[2049], age_anon[2049], alt_file[2049];
	__u16 reserved[3];
	__aligned_u64 allow[UP_FOLLOW_WORDS];
	__u32 node_pages, reserved_node;
	__aligned_u64 first[UP_FLEX_ANON_WINDOWS][UP_BATCH_WORDS];
};
/* Read-only after retirement of a BG_DEEP ticket. Only the main scan
 * refusal which closed an idle, unexpired ticket is recorded. NONE
 * means no such event; it does not imply that every pass used a ticket.
 */
enum up_bg_stop_reason {
	UP_BG_STOP_NONE = 0,
	UP_BG_STOP_ROUTE = 1,
	UP_BG_STOP_WEIGHT = 2,
	UP_BG_STOP_CAP_ZERO = 3,
	UP_BG_STOP_BUDGET = 4,
	UP_BG_STOP_PERMISSION = 5,
	UP_BG_STOP_SWAP = 6,
	UP_BG_STOP_EMPTY = 7,
	UP_BG_STOP_CAP_ANON = 8,
	UP_BG_STOP_CAP_FILE = 9,
	UP_BG_STOP_LEFT_ANON = 10,
	UP_BG_STOP_LEFT_FILE = 11,
	UP_BG_STOP_ROWS = 12,
	UP_BG_STOP_AA_RANGE = 13,
	UP_BG_STOP_AA_LEFT = 14,
	UP_BG_STOP_AF_RANGE = 15,
	UP_BG_STOP_AF_LEFT = 16,
};
struct up_bg_stop {
	__u32 reason, accepted, priority, age_mask; /* bit 0 AF, bit 1 AA */
	__aligned_u64 before[4], cap[2]; /* IA, IF, AF, AA; caps IA, IF */
	__u32 want[4], left[4]; /* disabled or out-of-range wants are zero */
};
/* Also available after retirement on DIRECT_POOL. Zero reason means
 * no recorded refusal, not proof of full coverage.
 */
#define UP_PRE_BG_STOP _IOR(0xb7, 43, struct up_bg_stop)
/* Four classes with two offers each. Use UP_PRE_TAIL_RETIRE. */
#define UP_COMPACT_WINDOWS 8
#define UP_PRE_BIND_BG_COMPACT _IOW(0xb7, 45, __s32)
/* Same wire layout. Only file rows in a kswapd cache-trim pass. */
#define UP_PRE_BIND_BG_TRIM _IOW(0xb7, 46, __s32)
/* Only inactive file candidates. Zero declines the pass. Use TAIL_RETIRE. */
#define UP_PRE_BIND_BG_FILE _IOW(0xb7, 47, __s32)
#define UP_FILE_WINDOWS 5
struct up_bg_file_reply {
	struct up_batch_reply masks[UP_FILE_WINDOWS];
	__u16 file[2049], reserved[3];
};
/* Five complete file windows plus a nonempty, possibly short last one.
 * Caller selects any nonempty subset and may decline individual budgets.
 */
#define UP_PRE_BIND_BG_SPAN _IOW(0xb7, 48, __s32)
#define UP_SPAN_WINDOWS 6
struct up_bg_span_reply {
	struct up_batch_reply masks[UP_SPAN_WINDOWS];
	__u16 file[2049], reserved[3];
};
/* Independent full-or-zero tables for single-class background passes.
 * Inactive anon windows precede file windows. Only the last may be short.
 */
#define UP_PRE_BIND_BG_PAIR _IOW(0xb7, 49, __s32)
#define UP_PAIR_ANON_WINDOWS 5
#define UP_PAIR_WINDOWS (UP_PAIR_ANON_WINDOWS + UP_SPAN_WINDOWS)
struct up_bg_pair_reply {
	struct up_batch_reply masks[UP_PAIR_WINDOWS];
	__u16 anon[2049], file[2049], reserved[2];
};

/* Same rules as BG_PAIR, with two more inactive anon windows. */
#define UP_PRE_BIND_BG_LONG _IOW(0xb7, 50, __s32)
#define UP_LONG_ANON_WINDOWS 7
#define UP_LONG_WINDOWS (UP_LONG_ANON_WINDOWS + UP_SPAN_WINDOWS)
struct up_bg_long_reply {
	struct up_batch_reply masks[UP_LONG_WINDOWS];
	__u16 anon[2049], file[2049], reserved[2];
};

/* Same offers and reply as BG_LONG. Inactive classes only.
 * base.quad.tri.base.count includes the extra rows. No aging data
 * exists beyond the first 64 rounds. Unused rows are zero.
 */
#define UP_PRE_BIND_BG_LOG _IOW(0xb7, 51, __s32)
#define UP_LOG_EXTRA 32
struct up_bg_log_result {
	struct up_tail_result base;
	struct up_quota_round more[UP_LOG_EXTRA];
};
#define UP_PRE_LOG_RETIRE _IOR(0xb7, 52, struct up_bg_log_result)

/* Full IA selection. Authorize up to 1024 original slots for one
 * additional clean swapcache attempt, after the initial FIFO.
 */
#define UP_PRE_BIND_BG_REUSE _IOW(0xb7, 59, __s32)
#define UP_REUSE_MAX 1024
struct up_bg_reuse_reply {
	struct up_bg_long_reply base;
	__aligned_u64 allow[UP_LONG_ANON_WINDOWS][UP_BATCH_WORDS];
};
struct up_reuse_info {
	struct up_pre_stats retry;
	__aligned_u64 sent[UP_LONG_ANON_WINDOWS][UP_BATCH_WORDS];
	__aligned_u64 saved[UP_LONG_ANON_WINDOWS][UP_BATCH_WORDS];
	__aligned_u64 consumed[UP_LONG_ANON_WINDOWS][UP_BATCH_WORDS];
	__aligned_u64 isolated[UP_LONG_ANON_WINDOWS][UP_BATCH_WORDS];
	__aligned_u64 reclaimed[UP_LONG_ANON_WINDOWS][UP_BATCH_WORDS];
};
#define UP_PRE_REUSE_INFO _IOR(0xb7, 60, struct up_reuse_info)

/* Same wire reply as BG_REUSE. Classify expired, unused retry holds
 * before putting them. This does not isolate or consume the folio.
 */
#define UP_PRE_BIND_BG_AUDIT _IOW(0xb7, 61, __s32)
struct up_reuse_audit {
	__aligned_u64 mapped[UP_LONG_ANON_WINDOWS][UP_BATCH_WORDS];
	__aligned_u64 ready[UP_LONG_ANON_WINDOWS][UP_BATCH_WORDS];
	__aligned_u64 busy[UP_LONG_ANON_WINDOWS][UP_BATCH_WORDS];
	__aligned_u64 other[UP_LONG_ANON_WINDOWS][UP_BATCH_WORDS];
};
#define UP_PRE_REUSE_AUDIT _IOR(0xb7, 62, struct up_reuse_audit)

/* A permutation of all original IA ordinals, in consumption order.
 * Both allow[] and the retirement masks remain in original coordinates.
 */
#define UP_PRE_BIND_BG_ORDER _IOW(0xb7, 63, __s32)
#define UP_ORDER_SLOTS (UP_LONG_ANON_WINDOWS * UP_BATCH_MAX)
struct up_bg_order_reply {
	struct up_bg_reuse_reply base;
	__u16 order[UP_ORDER_SLOTS];
};

/* BG_ORDER only. First exclusion for a retry taken but not isolated. */
struct up_order_misses {
	__aligned_u64 busy[UP_LONG_ANON_WINDOWS][UP_BATCH_WORDS];
	__aligned_u64 mapped[UP_LONG_ANON_WINDOWS][UP_BATCH_WORDS];
	__aligned_u64 writeback[UP_LONG_ANON_WINDOWS][UP_BATCH_WORDS];
	__aligned_u64 dirty[UP_LONG_ANON_WINDOWS][UP_BATCH_WORDS];
	__aligned_u64 stale[UP_LONG_ANON_WINDOWS][UP_BATCH_WORDS];
	__aligned_u64 other[UP_LONG_ANON_WINDOWS][UP_BATCH_WORDS];
};
#define UP_PRE_ORDER_MISSES _IOR(0xb7, 64, struct up_order_misses)

/* Ordered ticket with monotonic cluster samples in saved FIFO order.
 * First pass return and retry entry bracket the interval outside reclaim.
 * Unused entries are zero. Neither sample signals completion of swap I/O.
 */
struct up_retry_stamps {
	__aligned_u64 ns[UP_REUSE_MAX];
};
#define UP_PRE_BIND_BG_CLOCK _IOW(0xb7, 65, __s32)
#define UP_PRE_SAVED_NS _IOR(0xb7, 66, struct up_retry_stamps)
#define UP_PRE_RETRY_NS _IOR(0xb7, 67, struct up_retry_stamps)

/* Explicit alternative to strict retry FIFO. Try saved slot i+512 first
 * only when i is under writeback and its partner is not. No extra retry.
 * All four maps use original saved FIFO positions i in [0,512).
 */
struct up_retry_pairs {
	__aligned_u64 checked[8], blocked[8], both[8], switched[8];
};
#define UP_PRE_BIND_BG_PARTNER _IOW(0xb7, 68, __s32)
#define UP_PRE_RETRY_PAIRS _IOR(0xb7, 69, struct up_retry_pairs)

/* Userspace selects a permutation of [512,1024) in saved FIFO space.
 * A missing partner in a partial FIFO leaves that position unchanged.
 */
struct up_bg_map_reply {
	struct up_bg_order_reply base;
	__u16 partner[UP_REUSE_MAX / 2];
};
#define UP_PRE_BIND_BG_MAP _IOW(0xb7, 70, __s32)
/* Direct memcg pressure only. TAIL offers, reply and retirement. Two
 * different siblings may bind on the same node. No proactive pairing.
 */
#define UP_PRE_BIND_DIRECT_SCOPE _IOW(0xb7, 71, struct up_node_bind)
/* Diagnostic only. Count failed reservations in the pinned writer's
 * non-proactive, targeted direct reclaim. Never retry the acquisition.
 */
#define UP_PRE_DIRECT_BUSY_BEGIN _IO(0xb7, 72)
#define UP_PRE_DIRECT_BUSY_END _IOR(0xb7, 73, struct up_writer_busy)
/* Opt-in terminal path counts for isolated inactive file folios only.
 * The final five fields describe disjoint subsets of kept.
 */
struct up_file_paths {
	__u32 freed, kept, busy, referenced, unmap, missing, remove_failed;
};
#define UP_PRE_BIND_DIRECT_AUDIT _IOW(0xb7, 74, struct up_node_bind)
#define UP_PRE_FILE_PATHS _IOR(0xb7, 75, struct up_file_paths)


struct up_direct_reply {
	struct up_quad_reply base;
	__u16 tail_pages;
	__u16 reserved[3];
};

/* Optional longer DIRECT_POOL reply. Use the preferred row when it
 * fits both live caps and queues, otherwise try the base allocation.
 */
struct up_direct_choice {
	struct up_direct_reply base;
	__u16 prefer_anon[513], prefer_file[513];
	__u32 reserved;
};

/* Optional DIRECT_POOL extension for the classic LRU. Promote a
 * referenced inactive file folio that would otherwise be kept inactive.
 * Never changes the outcome of a negative or indeterminate lookup.
 */
#define UP_FILE_PROMOTE 1U
struct up_direct_promote {
	struct up_direct_choice base;
	__u32 action, reserved;
};

struct up_direct_extra {
	struct up_quota_round rows[64];
	struct up_age_row active[64], active_anon[64];
};

struct up_direct_result {
	struct up_tail_result base;
	struct up_direct_extra extra;
};
/* Long direct ledger, with half to all of each inactive scan budget. */
struct up_anon_region {
	__aligned_u64 start;
	__u32 pages, reserved;
};
#define UP_PRE_REGION_CREATE _IO(0xb7, 84)
#define UP_PRE_REGION_SET _IOW(0xb7, 85, struct up_anon_region)
/* Same region-relative page number, plus the sampled PTE young bit.
 * The query does not clear the bit or change page state.
 */
#define UP_PRE_YOUNG_FLAG (1ULL << 63)
#define UP_PRE_REGION_YOUNG _IOWR(0xb7, 89, struct up_pre_indices)
/* Same owner registers a shared read-only file mapping after REGION_SET.
 * FILE_YOUNG returns file page indices plus UP_PRE_YOUNG_FLAG.
 */
/* After a separate accessed-bit reset, invalidate translations in the
 * two registered ranges. This operation does not clear accessed bits.
 */
#define UP_PRE_REGION_FLUSH _IO(0xb7, 95)
/* Owner authorizes range-only PTE sampling resets. Holes are not counted. */
struct up_region_epoch {
	__u32 present[2], young[2]; /* anon, file */
};
#define UP_PRE_REGION_ALLOW_EPOCH _IO(0xb7, 96)
#define UP_PRE_REGION_EPOCH _IOR(0xb7, 97, struct up_region_epoch)
/* Separate owner opt-in for file offsets outside live ticket offers.
 * The least significant bit of each byte denotes its lowest page.
 */
struct up_region_file_epoch {
	struct up_region_epoch base;
	__u64 first;
	__u8 accessed[1024];
};
#define UP_PRE_REGION_ALLOW_FILE_MAP _IO(0xb7, 101)
#define UP_PRE_REGION_FILE_EPOCH _IOR(0xb7, 102, struct up_region_file_epoch)
#define UP_PRE_REGION_FILE_SET _IOW(0xb7, 90, struct up_anon_region)
#define UP_PRE_FILE_YOUNG _IOWR(0xb7, 91, struct up_pre_indices)
#define UP_PRE_REGION_INDICES _IOWR(0xb7, 86, struct up_pre_indices)
#define UP_PRE_ACTIVE_INDICES _IOWR(0xb7, 83, struct up_pre_indices)
/* Optional raw observations for a userspace multi-gen LRU. The owner
 * registers one or both ranges, then enables a single (memcg, node) scope.
 * Slots are logical offsets for this region fd, never physical identities.
 * Row 0 is anonymous, row 1 is the read-only block mapping. Empty PTEs
 * are zero. A swapped PTE carries no device, offset or folio identity.
 * ACTIVE is raw PG_active. ELIGIBLE is a classic-LRU hint, not a pin.
 * Unsupported or contended mappings do not contribute young bits.
 */
#define UP_MGLRU_PAGES 8192
#define UP_MGLRU_PRESENT    0x0001
#define UP_MGLRU_YOUNG      0x0002
#define UP_MGLRU_SWAPPED    0x0004
#define UP_MGLRU_ACTIVE     0x0008
#define UP_MGLRU_WORKINGSET 0x0010
#define UP_MGLRU_ELIGIBLE   0x0020
#define UP_MGLRU_DIRTY      0x0040
#define UP_MGLRU_WRITEBACK  0x0080
#define UP_MGLRU_REFS_SHIFT 8
#define UP_MGLRU_REFS_MASK  0x0700
#define UP_MGLRU_UNSUPPORTED 0x0800
struct up_mglru_epoch {
	__aligned_u64 seq;
	__u32 nid, pages[2], reserved;
	__u16 state[2][UP_MGLRU_PAGES];
};
/* The array is larger than the ioctl size field. Pass a pointer to
 * exactly one up_mglru_epoch. A failed walk or copy may consume young
 * bits. A sequence gap means the reader must invalidate its history.
 */
struct up_mglru_query {
	__aligned_u64 data;
	__u32 bytes, reserved;
};
#define UP_PRE_MGLRU_ENABLE _IOW(0xb7, 109, __u32) /* owner opts into sampling and reclaim on node */
/* Alternative to ENABLE after REGION_SET only. The owner authorizes
 * anonymous slots only, with pages[1] == 0. FILE_SET cannot extend
 * this scope, even after revocation. Use a fresh fd for both ranges.
 */
#define UP_PRE_MGLRU_ENABLE_ANON _IOW(0xb7, 123, __u32)
/* Atomic opt-in on an empty region fd for an existing shared, read-only
 * range of a regular file on a read-only filesystem. Only whole pages
 * within i_size are allowed. No anonymous row, file slots still start
 * at UP_MGLRU_PAGES. A failure leaves the region unbound.
 */
struct up_mglru_file {
	__aligned_u64 start;
	__u32 pages, nid;
};
#define UP_PRE_MGLRU_ENABLE_FILE _IOW(0xb7, 127, struct up_mglru_file)
#define UP_PRE_MGLRU_EPOCH _IOW(0xb7, 110, struct up_mglru_query)
#define UP_PRE_MGLRU_REVOKE _IO(0xb7, 111) /* owner, terminal for MGLRU */

/* One proactive selection per delivered epoch. slot is an offset in
 * state[0] for anon or UP_MGLRU_PAGES + a state[1] offset for file.
 * Only eligible offsets may be selected. Zero unused entries. No
 * automatic replacement on stale mappings or busy folios.
 */
#define UP_MGLRU_BATCH 32
struct up_mglru_apply {
	__aligned_u64 seq;
	__u32 count, reserved;
	__u16 slot[UP_MGLRU_BATCH];
};
/* Bit i describes request entry i. An isolated page may be put back.
 * Recent is a young PTE at lookup or final unmap, even after isolation.
 * Pageout records PAGE_SUCCESS, not a completed write or a free. The
 * snapshot is immutable until the next successful APPLY.
 */
struct up_mglru_result {
	__aligned_u64 seq;
	__u32 count, isolated, pageout, reclaimed, recent;
	union {
		__u32 reserved;
		__u32 spare_slot; /* Local copy of optional ring DONE metadata. */
	};
};
#define UP_PRE_MGLRU_APPLY _IOW(0xb7, 112, struct up_mglru_apply)
#define UP_PRE_MGLRU_RESULT _IOR(0xb7, 113, struct up_mglru_result)

/* Optional privileged inventory for perf address correlation. A region
 * owner opens one ring after ENABLE. Map CQ shared read-only at offset 0
 * and SQ shared read/write at page offset UP_RING_SQ_PGOFF. Lengths are
 * sizeof(struct up_ring_cq/sq) rounded up to a page. The two sides must
 * use acquire loads of peer indices and release stores of their indices.
 * Monotonic u32 indices wrap. Each ring has a single userspace consumer
 * and producer. All reserved fields are zero.
 */
#define UP_PRE_MGLRU_RING _IO(0xb7, 114)
#define UP_RING_REFRESH   _IO(0xb7, 115)
#define UP_RING_RESYNC    _IO(0xb7, 116)
#define UP_RING_ENTER     _IO(0xb7, 117)
/* ARM copies one file-only command into a private one-shot batch for
 * the next matching owner memory.max charge. Unclaimed commands time
 * out after 10 seconds. Success advances sq_head and reserves a DONE
 * slot. There is no waiting for userspace in reclaim. While armed only
 * CANCEL and optional direct file PEEK/REPLACE are accepted.
 * CANCEL posts DONE with -ECANCELED unless already
 * running (-EBUSY) or absent (-ENOENT). On failed ARM the SQ is intact.
 * While busy, poll suppresses writable and empty-CQ readable hints.
 * POLLPRI (select exceptfds) optionally signals a mapping change
 * since sampling while the batch is still awaiting a claim. A caller
 * can try CANCEL and refresh after DONE. Claim may race this hint.
 * A running batch suppresses POLLPRI even on its own invalidations.
 * Cancel before closing if a mapping or duplicate fd will survive.
 * HUP and ERR take precedence over readiness even with unread events.
 * Revocation does not undo work already performed. CANCEL remains
 * available after revocation. Check CQ tail for the actual completion,
 * including after -ENOENT or when a running job finishes after -EBUSY.
 * Neither poll flags nor a local timeout constitute a DONE.
 */
#define UP_RING_ARM       _IO(0xb7, 118)
#define UP_RING_CANCEL    _IO(0xb7, 119)
/* Separate opt-ins. ARM_SWAP is a homogeneous anonymous batch for
 * memory.max charge reclaim. ARM_BG is file only and is never taken
 * by a direct reclaimer. An I/O submission does not imply a free.
 */
#define UP_RING_ARM_SWAP  _IO(0xb7, 120)
#define UP_RING_ARM_BG    _IO(0xb7, 121)
/* ARM_BG_SWAP opts into kswapd reclaim of inactive anonymous pages.
 * Only the inactive anonymous scan budget of the matching node and
 * memory cgroup can fund this whole batch. No direct reclaim may take it.
 * Completion masks have the same meaning as for ARM_SWAP.
 */
#define UP_RING_ARM_BG_SWAP _IO(0xb7, 124)
/* ARM_FILE_RUN atomically accepts all 1..4 posted file commands. They
 * must use the same inventory and disjoint slots. One matching owner
 * memory.max visit to the target LRU vector can claim one command,
 * in FIFO order. An allocation may trigger multiple visits.
 * The entire run shares ARM's 10-second deadline. Reserve and read one
 * DONE per accepted command, with slot = zero-based command index and
 * state = total commands. Each mask indexes that command alone.
 *
 * An unclaimed suffix gets empty masks on cancellation, expiry, an
 * unexpected mapping change or a failed claim. A successful claim may
 * return partial masks. Its exact unmaps do not stale the suffix.
 * CANCEL during a claim returns -EBUSY. Read completions and retry
 * CANCEL if needed. REFRESH requires the entire run to have finished.
 */
#define UP_RING_ARM_FILE_RUN _IO(0xb7, 125)
#define UP_RING_FILE_RUN_MAX 4

/* Read-only check of the registration inherited by an owner's child.
 * Supply the latest idle snapshot and the parent's ranges. Only generation
 * is returned. Compare it across the sampling interval. ARM must still
 * revalidate the inventory, as this does not pin the mappings.
 */
struct up_ring_scope {
	__u64 seq;
	__u64 owner_tgid;
	__u64 anon_start;
	__u64 file_start;
	__u64 generation;
};
#define UP_RING_CHECK_SCOPE _IOWR(0xb7, 126, struct up_ring_scope)
/* Single direct file ARM only. Input the armed seq. At most one
 * successful PEEK per arm. Bit i in cold corresponds to file slot
 * UP_MGLRU_PAGES + i. Set bits were eligible in that inventory and still
 * mapped without a young bit at lookup. PEEK never clears accessed bits.
 * This is a hint, not a reservation. Claim may race either operation.
 *
 * REPLACE takes one same-seq, same-count apply using only those bits.
 * Success supersedes the entire unclaimed list exactly once. The same
 * SQ/CQ indices, deadline and single DONE reservation apply. Interpret
 * that DONE in replacement order only on success. On any error settle
 * the last accepted list, including after -EBUSY or -ENOENT. Neither
 * operation enqueues a command, consumes an epoch or posts a DONE.
 */
struct up_ring_peek {
	__aligned_u64 seq;
	__aligned_u64 cold[UP_MGLRU_PAGES / 64];
};
#define UP_RING_PEEK    _IOWR(0xb7, 128, struct up_ring_peek)
#define UP_RING_REPLACE _IOW(0xb7, 129, struct up_mglru_apply)
/* A FILE_RUN keeps one registry entry, one deadline, and one DONE per
 * command. Supply the zero-based next unclaimed index and original
 * number of batches on both calls. PEEK_RUN also takes view.seq and
 * returns the same cold bitmap as PEEK minus all earlier nominations,
 * including earlier skips. One successful peek per index.
 *
 * Submit the entire pending suffix at its original indices. Zero unused
 * commands, including the consumed prefix. Each count and seq must match
 * its predecessor. All slots must be distinct. One successful replacement
 * per index. If a claim wins, keep the last accepted ordering and drain
 * real DONEs before considering a new peek at the next index.
 */
struct up_ring_run_peek {
	__u32 index, batches;
	struct up_ring_peek view;
};
struct up_ring_run_replace {
	__u32 index, batches;
	struct up_mglru_apply cmd[UP_RING_FILE_RUN_MAX];
};
#define UP_RING_PEEK_RUN    _IOWR(0xb7, 130, struct up_ring_run_peek)
#define UP_RING_REPLACE_RUN _IOW(0xb7, 131, struct up_ring_run_replace)
/* Same PEEK_RUN receipt, cursor and deadline. All still-pending old
 * commands must have 32 entries. Keep the number of commands. Only
 * the last may be reduced, to 1..32 valid entries. Its DONE will carry
 * that accepted count, including on cancellation or expiry. As always
 * unmet reclaim demand can lead to native scanning.
 */
#define UP_RING_REPLACE_TRIM _IOW(0xb7, 132, struct up_ring_run_replace)
/* Optional sampling boundary after a full REPLACE_RUN, with at least
 * two commands pending. Input the accepted cursor and seq. Output bits
 * identify eligible file slots with a clear young bit at REFRESH, a set
 * bit at PEEK_RUN, and a successful test-and-clear here.
 * No slot in the accepted run is touched. Once per cursor, including a
 * failed copyout. A later PEEK_RUN must independently establish coldness.
 */
struct up_ring_run_cool {
	__u32 index, batches;
	__aligned_u64 seq;
	__aligned_u64 marked[UP_MGLRU_PAGES / 64];
};
#define UP_RING_COOL_RUN _IOWR(0xb7, 133, struct up_ring_run_cool)
/* Like REPLACE_RUN, with one conditional nomination for position 31 of
 * the final command. All pending commands must remain full. slot is one
 * eligible cold file slot outside the consumed prefix and new suffix.
 * Only a young primary PTE with matching identity at initial lookup
 * switches that position to the spare. No retry after isolation.
 *
 * On a switch a successful final DONE carries spare_slot == slot and
 * bit 31 of every mask refers exclusively to the spare, even if skipped.
 * Otherwise spare_slot is zero. There is still one DONE per command and
 * at most 32 isolation attempts. A later successful replacement drops
 * the old spare. No COOL_RUN on a REPLACE_SPARE receipt.
 */
struct up_ring_run_spare {
	struct up_ring_run_replace run;
	__u32 slot, reserved;
};
#define UP_RING_REPLACE_SPARE _IOW(0xb7, 134, struct up_ring_run_spare)
/* Direct anonymous ARM with one alternative to the last of 32 entries.
 * The SQ carries the primary command. Pass the additional raw anonymous
 * slot here, including slot zero. All 33 slots must be distinct, eligible
 * and not young in the same inventory. The usual charge and swap limits
 * apply to one batch. A matching young primary permits one spare lookup.
 *
 * A successful switch sets DONE.spare_slot to UP_RING_ANON_SPARE | slot.
 * Masks at bit 31 then refer only to the alternate, including pageout
 * and recent. Zero means no switch. DRAIN takes untagged effective slots
 * restricted to pending pageouts from that completion.
 */
#define UP_RING_ANON_SPARE (1U << 15)
struct up_ring_swap_spare {
	__u32 slot, reserved;
};
#define UP_RING_ARM_SWAP_SPARE _IOW(0xb7, 135, struct up_ring_swap_spare)
/* One direct claim, two SQ commands from the same cold inventory. First
 * submit anonymous slots, then a read-only file list in priority order.
 * Each has 1..32 distinct slots. Optional spare requires 32 anon slots
 * and follows ARM_SWAP_SPARE rules. With flags zero, slot must be zero.
 * A nonzero file_spare is a distinct cold file slot. It requires 32
 * submitted file entries. Only a full 32-entry file prefix can use it
 * for a matching young last entry. In that case the second DONE carries
 * the raw file slot in spare_slot and bit 31 refers to the substitute.
 *
 * Two DONEs are published together with state 2 and slot 0, then 1.
 * The first follows ARM_SWAP[_SPARE]. The second covers only the file
 * prefix needed after actual anon frees, capped at 32 minus those frees
 * and the outstanding direct goal. A successful file count can be zero.
 * Errors carry the submitted count without masks. If the first fails
 * both report its error. File failure never erases the anonymous DONE.
 * DRAIN remains anonymous only. For a pending receipt advance cq_head
 * past both DONEs before DRAIN or it returns -EBUSY without consuming SQ.
 */
#define UP_RING_SWAP_FILE_SPARE (1U << 0)
struct up_ring_swap_file {
	__u32 slot, flags;
	__u32 file_spare, reserved;
};
#define UP_RING_ARM_SWAP_FILE _IOW(0xb7, 136, struct up_ring_swap_file)
/* After ARM_SWAP, ARM_BG_SWAP, ARM_SWAP_SPARE or ARM_SWAP_FILE and before refreshing,
 * DRAIN accepts one SQ command with the same seq and a nonempty subset
 * of submitted but unreclaimed logical slots, in any caller-chosen
 * order without duplicates. The first valid request
 * consumes the entire opportunity, even if pages are busy. It expires
 * after 10 seconds and may become stale earlier on mapping changes.
 * After DONE, a CLEAR outside all pending pages still invalidates the
 * inventory but need not invalidate DRAIN. Overlap with any pending
 * page invalidates the entire receipt, even for a smaller request.
 * As with ENTER, inspect DONE.status. Masks refer to DRAIN order.
 * DRAIN only removes clean swap cache. It issues no I/O, leaves swap
 * PTEs intact and earns no credit toward the preceding reclaim.
 */
#define UP_RING_DRAIN     _IO(0xb7, 122)
#define UP_RING_VERSION 1
#define UP_RING_CQ_SIZE 32768
#define UP_RING_SQ_SIZE 32
#define UP_RING_SQ_PGOFF 4096
#define UP_RING_OVERFLOW 1
#define UP_RING_BEGIN 1
#define UP_RING_ADD   2
#define UP_RING_DEL   3
#define UP_RING_MOD   4
#define UP_RING_END   5
#define UP_RING_DONE  6

/* REFRESH emits BEGIN, changed slots and END as a unit. BEGIN.full
 * requires discarding the old inventory. ADD and MOD carry the new
 * state. phys_addr is valid only for eligible slots and is never an
 * eviction key. DEL removes a slot. An absent slot has state zero.
 * First refresh and sequence gaps emit full inventories. A gap may lose
 * young bits, so also reset aging history. Request an initial REFRESH
 * or RESYNC before waiting for changes. Only after this first request
 * does readability without events signal an invalidation. Permanent revocation
 * reports HUP and ERR. Previously mapped snapshots remain readable.
 *
 * Successful ENTER consumes one up_mglru_apply. DONE.status contains
 * zero or a negative errno. Failed ENTER consumes nothing. ENOSPC
 * latches OVERFLOW and stops submissions. Drain or discard the CQ
 * before RESYNC. Successful RESYNC drops outstanding SQ commands
 * without DONE and publishes a new full inventory. Ring ioctls take a
 * zero argument except CHECK_SCOPE, PEEK, REPLACE, PEEK_RUN, REPLACE_RUN,
 * REPLACE_TRIM, COOL_RUN, REPLACE_SPARE, ARM_SWAP_SPARE and ARM_SWAP_FILE
 * take pointers.
 */
struct up_ring_event {
	__aligned_u64 seq;
	__u16 op, slot, state;
	union {
		__u16 reserved;
		__u16 spare_slot; /* File slot or tagged anonymous slot on a switch. */
	};
	union {
		struct { __u32 pages[2], full; } begin;
		struct { __aligned_u64 phys_addr; } page;
		struct { __u32 changes; } end;
		struct {
			__s32 status;
			__u32 count, isolated, pageout, reclaimed, recent;
		} done;
	};
};

struct up_ring_cq {
	__u32 version, nid, flags, reserved;
	__u32 tail, sq_head;
	__aligned_u64 overflows;
	struct up_ring_event event[UP_RING_CQ_SIZE];
};

struct up_ring_sq {
	__u32 cq_head, tail;
	struct up_mglru_apply cmd[UP_RING_SQ_SIZE];
};

/* DIRECT_ONCE with a 1536-page total per class across four masks. */
#define UP_PRE_BIND_DIRECT_POOL _IOW(0xb7, 98, struct up_node_bind)

/* Disjoint subsets of up_file_paths.referenced for pooled tickets.
 * A negative rmap result does not establish a userspace access.
 */
struct up_file_refs {
	__u32 locked, indeterminate, positive;
};
#define UP_PRE_FILE_REFS _IOR(0xb7, 99, struct up_file_refs)

/* After all native activation tests, count remaining classic file
 * KEEP candidates with a positive lookup and userspace overrides.
 */
struct up_file_actions {
	__u32 eligible, promoted;
};
#define UP_PRE_FILE_ACTIONS _IOR(0xb7, 100, struct up_file_actions)
/* Same lanes and meters as DIRECT_TRY, no additional lock attempts. */
#define UP_PRE_BIND_DIRECT_ONCE _IOW(0xb7, 94, struct up_node_bind)
/* Same reply as VOLUME. Permit four additional nonblocking lock attempts
 * only for this direct-reclaim target while its policy is committed.
 */
#define UP_PRE_BIND_DIRECT_TRY _IOW(0xb7, 87, struct up_node_bind)
/* Successful additional lock acquisitions by attempt, before route checks. */
struct up_direct_tries {
	__u64 scan[4], tail[4];
};
/* Requests sampled at retry exhaustion, before any native fallback. */
struct up_direct_misses {
	__u64 passes, tails, anon, file, active, active_anon;
};
/* Immutable slot after commit on scoped proactive or direct try tickets. */
#define UP_PRE_PROACTIVE_LANE _IOR(0xb7, 103, __u32)
#define UP_PRE_DIRECT_LANE _IOR(0xb7, 93, __u32)
#define UP_PRE_DIRECT_MISSES _IOR(0xb7, 92, struct up_direct_misses)
#define UP_PRE_DIRECT_TRIES _IOR(0xb7, 88, struct up_direct_tries)
#define UP_PRE_BIND_DIRECT_VOLUME _IOW(0xb7, 82, struct up_node_bind)
#define UP_PRE_BIND_DIRECT_LONG _IOW(0xb7, 76, struct up_node_bind)
/* Diagnostic only. Count successful lock acquisitions at each retry depth. */
struct up_writer_burst {
	struct up_writer_retry base;
	__u32 acquired[4];
};
#define UP_PRE_DIRECT_BURST_BEGIN _IO(0xb7, 80)
#define UP_PRE_DIRECT_BURST_END _IOR(0xb7, 81, struct up_writer_burst)
#define UP_PRE_DIRECT_RETRY_BEGIN _IO(0xb7, 78)
#define UP_PRE_DIRECT_RETRY_END _IOR(0xb7, 79, struct up_writer_retry)
#define UP_PRE_DIRECT_RETIRE _IOR(0xb7, 77, struct up_direct_result)

struct up_bg_compact_reply {
	struct up_batch_reply masks[UP_COMPACT_WINDOWS];
	__u16 anon[513], file[513], age[513], age_anon[513];
};
#endif
