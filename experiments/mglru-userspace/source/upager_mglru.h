/* SPDX-License-Identifier: GPL-2.0 */
/*
 * User space multi-generational LRU core (one instance per memcg/node).
 *
 * Pure C11, no kernel headers.  The daemon feeds opaque uint64_t page
 * cookies plus raw observations (type, young, refs, workingset, eligible);
 * no PFN, address or swap entry is ever needed.  Generation ordering,
 * tier protection, type selection and refault feedback are decided here,
 * following mm/vmscan.c: read_ctrl_pos(), positive_ctrl_err(),
 * get_tier_idx(), get_type_to_scan(), sort_folio(), scan_folios(),
 * inc_min_seq(), try_to_inc_min_seq(), inc_max_seq(), reset_ctrl_pos(),
 * should_run_aging(), plus mm/workingset.c lru_gen_eviction()/refault().
 *
 * "selected" and "reclaimed" are different states: upm_select() only
 * isolates candidates (UPM_SELECTED); eviction feedback (evicted[] and the
 * shadow used for refaults) is recorded by upm_confirm() alone.  A
 * rejected candidate is put back with upm_reject(). A cancelled, unclaimed
 * nomination is withdrawn with upm_withdraw().
 *
 * Not thread safe: the caller serialises calls on one upm_vec.
 *
 * What this first version does not cover is listed at the bottom of
 * this header.
 */
#ifndef UPAGER_MGLRU_H
#define UPAGER_MGLRU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UPM_ANON		0	/* LRU_GEN_ANON */
#define UPM_FILE		1	/* LRU_GEN_FILE */
#define UPM_TYPES		2

#define UPM_MIN_GENS		2U	/* MIN_NR_GENS */
#define UPM_MAX_GENS		4U	/* MAX_NR_GENS, also the largest window */
#define UPM_TIERS		4U	/* MAX_NR_TIERS */
#define UPM_HIST		4U	/* NR_HIST_GENS */
#define UPM_REFS_MAX		4U	/* BIT(LRU_REFS_WIDTH), LRU_REFS_WIDTH=2 */
#define UPM_MIN_SWAPPINESS	0U
#define UPM_MAX_SWAPPINESS	200U
#define UPM_SWAPPINESS_ANON_ONLY 201U
#define UPM_MIN_BATCH		64U	/* MIN_LRU_BATCH, BITS_PER_LONG */
#define UPM_MAX_BATCH		4096U	/* MAX_LRU_BATCH */
#define UPM_REPLACE_PAGES	32U	/* one armed file batch */
#define UPM_REPLACE_BATCHES	4U	/* maximum pending file batches */

/* upm_page.flags */
#define UPM_F_WORKINGSET	0x01U	/* PG_workingset */
#define UPM_F_ELIGIBLE		0x02U	/* zone <= reclaim_idx equivalent */
#define UPM_F_SWAPCACHE		0x04U	/* anon page already in swap cache */
#define UPM_F_ACTIVE		0x08U	/* placed as faulted in (PG_active) */
#define UPM_F_REFAULT		0x10U	/* consume a shadow for this cookie */
#define UPM_F_ALL		0x1fU

/* Return codes.  Negative is an error and leaves all state unchanged. */
enum upm_status {
	UPM_OK = 0,
	UPM_NEED_AGING = 1,	/* upm_select: no eviction possible before upm_age() */
	UPM_NO_CANDIDATE = 2,	/* upm_select: nothing in the oldest generation passed */
	UPM_E_INVAL = -1,	/* bad argument or type mismatch */
	UPM_E_DUP = -2,		/* cookie already tracked */
	UPM_E_FULL = -3,	/* bounded array exhausted */
	UPM_E_NOENT = -4,	/* unknown, stale or invalidated cookie */
	UPM_E_STATE = -5,	/* wrong state, e.g. confirm of a resident page */
	UPM_E_NOMEM = -6
};

enum upm_reject_reason {
	UPM_REJ_KEEP = 0,	/* isolation / pageout failed or nomination withdrawn */
	UPM_REJ_ACTIVATED = 1,	/* page was seen hot meanwhile (PG_active) */
	UPM_REJ_BUSY = 2,	/* temporarily unusable (locked, writeback) */
	UPM_REJ_REASONS = 3
};

struct upm_cfg {
	uint32_t window;		/* generations kept, 2..4 */
	uint32_t capacity;		/* tracked pages, 1..UPM_MAX_CAPACITY */
	uint32_t shadow_capacity;	/* evicted-page shadows, 0 disables refault feedback */
	uint32_t memcg_id;		/* informational */
	uint32_t node_id;		/* informational */
};
#define UPM_MAX_CAPACITY	(1U << 22)

/* A newly tracked page. refs is the folio_lru_refs() equivalent 0..4. */
struct upm_page {
	uint64_t cookie;
	uint32_t type;		/* UPM_ANON / UPM_FILE */
	uint32_t refs;		/* 0..UPM_REFS_MAX, total accesses incl. PG_referenced */
	uint32_t flags;		/* UPM_F_* */
	uint32_t nr_pages;	/* 0 means 1 */
};

/* Raw observation of an already tracked page since the previous one. */
struct upm_obs {
	uint64_t cookie;
	uint32_t type;		/* must equal the tracked type */
	bool young;		/* page-table accessed bit seen: folio_update_gen() */
	uint32_t fd_accesses;	/* new fd/syscall accesses: lru_gen_inc_refs() each */
	bool eligible;		/* current reclaim eligibility */
};

struct upm_pick {
	uint64_t cookie;
	uint32_t type;
	uint32_t tier;
	uint32_t nr_pages;
	uint64_t seq;		/* generation it was isolated from */
};

struct upm_select_info {
	int status;		/* UPM_OK, UPM_NEED_AGING or UPM_NO_CANDIDATE */
	uint32_t type;		/* type that produced the picks (or last tried) */
	uint32_t tier;		/* get_tier_idx() used */
	uint32_t picked;	/* entries written to picks[] */
	uint64_t scanned;	/* pages looked at (kernel "scanned") */
	uint64_t sorted;	/* pages moved to a younger gen instead of picked */
	uint64_t protected_pages; /* counted into protected[] */
	uint64_t ineligible_pages;
	bool need_aging;	/* evictable_min_seq + 2 > max_seq afterwards */
	uint32_t tie_size;	/* partial cutoff group only, zero for a full group */
	uint32_t tie_drawn;	/* number sampled without replacement from that group */
};

struct upm_ctrl_pos {
	uint64_t refaulted, total;
	uint32_t gain;
};

struct upm_page_info {
	uint32_t type;
	uint64_t seq;		/* absolute generation sequence */
	uint32_t gen_age;	/* 0 = max_seq (youngest), larger is older */
	uint32_t refs, tier;
	bool workingset, eligible, selected;
	uint32_t nr_pages;
};

struct upm_stats {
	uint64_t added, observed, young_promoted, young_referenced;
	uint64_t selected, selected_pages;
	uint64_t reclaimed, reclaimed_pages;
	uint64_t rejected[UPM_REJ_REASONS], rejected_pages;
	uint64_t invalidated;
	uint64_t protected_moves, ineligible_moves;
	uint64_t aged, min_seq_incs;
	uint64_t refault_hits, refault_recent, refault_stale;
	uint64_t shadow_dropped;
	uint64_t err_dup, err_full, err_noent, err_state, err_inval;
	uint64_t no_candidate, need_aging;
};

struct upm_vec;

/* Lifecycle.  upm_create() allocates all storage up front. */
struct upm_vec *upm_create(const struct upm_cfg *cfg, int *err);
void upm_destroy(struct upm_vec *v);

/* Input.  upm_add() places a page by lru_gen_folio_seq() rules. */
int upm_add(struct upm_vec *v, const struct upm_page *p);
int upm_observe(struct upm_vec *v, const struct upm_obs *o);
/* Seeded selection only. Update on each trusted snapshot. Lower cost
 * precedes higher cost (e.g. active + 2 * dirty), initial cost zero. */
int upm_set_cost(struct upm_vec *v, uint64_t cookie, uint32_t cost);
/* Page freed/unmapped/migrated elsewhere: forget it without any feedback. */
int upm_invalidate(struct upm_vec *v, uint64_t cookie);

/* Aging.  upm_should_age() is should_run_aging(); upm_age() is inc_max_seq(). */
bool upm_should_age(const struct upm_vec *v, uint32_t swappiness, uint64_t *nr_to_scan);
int upm_age(struct upm_vec *v, uint32_t swappiness);

/*
 * Isolate up to cap candidates (scan_folios() semantics, nr_to_scan pages
 * worth of folio visits).  Hot pages are never nominated: pages above the
 * tier cutoff or with a full ref count are promoted to a younger gen and
 * not returned.  Picks stay isolated until confirmed, rejected or withdrawn.
 */
int upm_select(struct upm_vec *v, uint32_t swappiness, uint64_t nr_to_scan,
	       struct upm_pick *picks, uint32_t cap, struct upm_select_info *info);

/*
 * Opt-in tie breaking for base pages. Requires one cookie per current folio
 * in this memcg/node and eligible observations from a trusted window.
 * Reject vectors containing larger folios. Visit at most min(nr_to_scan,
 * UPM_MAX_BATCH) oldest entries across both types, nominate at most
 * min(cap, UPM_MIN_BATCH). Rank within a type and generation by tier,
 * refs, workingset, cost and swap-cache status. Only a partially selected group
 * is randomized. Log seed and retain the same input state for replay.
 */
int upm_select_seeded(struct upm_vec *v, uint32_t swappiness, uint64_t nr_to_scan,
		      struct upm_pick *picks, uint32_t cap, struct upm_select_info *info,
		      uint64_t seed);

/*
 * Stage a replacement for a pending suffix of 1..UPM_REPLACE_BATCHES
 * full file batches. Settle the completed prefix first and exclude all
 * its slots from cold. Supply disjoint old and next arrays of
 * batches * UPM_REPLACE_PAGES picks and an info array of batches records.
 * Bit cookie % 64 of cold[cookie / 64] may retain existing eligibility.
 * Missing bits (including out of range) exclude a file page. Rank the
 * original generation again, including still-cold old picks, without a
 * second observation, promotion or aging pass. Draw b uses seed + b
 * modulo 2^64 and excludes every earlier draw. info[b].scanned counts
 * eligible candidates ranked in that draw, capped at UPM_MAX_BATCH.
 *
 * On success, next and the returned independent vector hold all new picks.
 * Adopt both only after the kernel accepts the replacement. Destroy the
 * unused vector with upm_destroy(). On NULL, next is untouched and the
 * only valid record is info[0]. Its status is UPM_NO_CANDIDATE for an
 * insufficient pool or a negative error code.
 */
struct upm_vec *upm_replace_file_run(const struct upm_vec *v, const struct upm_pick *old,
				     uint32_t batches, const uint64_t *cold, uint32_t words,
				     uint64_t seed, struct upm_pick *next,
				     struct upm_select_info *info);
/*
 * Opt in to a shorter final draw. All input batches must still be full.
 * Each output except the last has UPM_REPLACE_PAGES picks. The last has
 * 1..UPM_REPLACE_PAGES. Read each length from info[b].picked and leave
 * unused output slots out of the submission. A pool too small for even
 * one pick in the last batch returns UPM_NO_CANDIDATE in info[0].status.
 */
struct upm_vec *upm_replace_file_trim(const struct upm_vec *v, const struct upm_pick *old,
				      uint32_t batches, const uint64_t *cold, uint32_t words,
				      uint64_t seed, struct upm_pick *next,
				      struct upm_select_info *info);
/*
 * Like trim, but append up to 31 cooled pages to a nonempty short final
 * draw. The caller certifies that each cooled bit refers to the same
 * previously eligible page excluded solely for a young PTE and observed
 * over a distinct interval. Exclude all settled commands from both maps.
 * Only previously ineligible resident pages in cold & cooled can supplement
 * the original pool. The final seed ranks this group separately. Its tie
 * fields describe that draw, picked includes any additions, and scanned
 * continues to describe the original pool. Only admitted pages regain
 * eligibility in the staged vector.
 */
struct upm_vec *upm_replace_file_cooled(const struct upm_vec *v, const struct upm_pick *old,
					uint32_t batches, const uint64_t *cold,
					const uint64_t *cooled, uint32_t words, uint64_t seed,
					struct upm_pick *next, struct upm_select_info *info);
/* Same staged picks as cooled. If exactly one ordinary slot is missing
 * and a second cooled page qualifies, select it separately at seed+batches.
 * On success spare->nr_pages is one if selected, zero otherwise. The
 * caller must withdraw an unused spare or settle it instead of the last
 * primary after rejecting that primary. spare must not alias old or next.
 */
struct upm_vec *upm_replace_file_spare(const struct upm_vec *v, const struct upm_pick *old,
				       uint32_t batches, const uint64_t *cold,
				       const uint64_t *cooled, uint32_t words, uint64_t seed,
				       struct upm_pick *next, struct upm_select_info *info,
				       struct upm_pick *spare);
/* Single-batch form of upm_replace_file_run(). */
struct upm_vec *upm_replace_file(const struct upm_vec *v,
				 const struct upm_pick old[UPM_REPLACE_PAGES],
				 const uint64_t *cold, uint32_t words, uint64_t seed,
				 struct upm_pick next[UPM_REPLACE_PAGES],
				 struct upm_select_info *info);

/* Feedback: the page was really evicted / was not. */
int upm_confirm(struct upm_vec *v, uint64_t cookie);
int upm_reject(struct upm_vec *v, uint64_t cookie, enum upm_reject_reason why);
/*
 * On the live vector, only after the kernel confirmed -ECANCELED for an
 * unclaimed nomination. The replacement APIs also use this on a private
 * copy, whose filtered eligibility is committed only on REPLACE success.
 * Restore the scan position and heat, clamping the generation to the live
 * window. Eligibility is cleared. Supply a complete new observation before
 * selecting again. Count the withdrawal in rejected[UPM_REJ_KEEP] and
 * rejected_pages to keep the stats ABI, without activation or refault feedback.
 */
int upm_withdraw(struct upm_vec *v, uint64_t cookie);

/* Introspection (read_ctrl_pos(), get_tier_idx(), get_type_to_scan()). */
void upm_read_ctrl_pos(const struct upm_vec *v, uint32_t type, uint32_t tier,
		       uint32_t gain, struct upm_ctrl_pos *pos);
bool upm_positive_ctrl_err(const struct upm_ctrl_pos *sp, const struct upm_ctrl_pos *pv);
uint32_t upm_get_tier_idx(const struct upm_vec *v, uint32_t type);
uint32_t upm_get_type_to_scan(const struct upm_vec *v, uint32_t swappiness);
uint64_t upm_max_seq(const struct upm_vec *v);
uint64_t upm_min_seq(const struct upm_vec *v, uint32_t type);
uint32_t upm_nr_gens(const struct upm_vec *v, uint32_t type);
uint64_t upm_gen_pages(const struct upm_vec *v, uint32_t type, uint64_t seq);
uint32_t upm_tracked(const struct upm_vec *v);	/* resident + selected */
uint32_t upm_selected_count(const struct upm_vec *v);
uint32_t upm_window(const struct upm_vec *v);
uint32_t upm_tier_of(uint32_t refs, bool workingset);	/* lru_tier_from_refs() */
int upm_page_info(const struct upm_vec *v, uint64_t cookie, struct upm_page_info *out);
const struct upm_stats *upm_get_stats(const struct upm_vec *v);
/* Counters of the ctrl history, hist = seq % UPM_HIST (test/diagnostic). */
uint64_t upm_hist_evicted(const struct upm_vec *v, uint32_t hist, uint32_t type, uint32_t tier);
uint64_t upm_hist_refaulted(const struct upm_vec *v, uint32_t hist, uint32_t type, uint32_t tier);
uint64_t upm_hist_protected(const struct upm_vec *v, uint32_t hist, uint32_t type, uint32_t tier);
/* Internal consistency check for tests: 0 when index/lists agree. */
int upm_selfcheck(const struct upm_vec *v);

/*
 * Not covered in version 1 (see kernel for the full behaviour):
 *  - zones / reclaim_idx: a single boolean `eligible` replaces zone order;
 *  - unevictable / mlocked / large-folio splitting, folio_nr_pages is the
 *    caller supplied nr_pages and is never split;
 *  - the page-table walker (iterate_mm_list/walk_mm), look-around, bloom
 *    filters and PMD/non-leaf young bits: the daemon reports `young`;
 *  - memcg LRU bins/shards, mem_cgroup-wide aging order, min_ttl thrashing
 *    guard, lru_gen_enabled toggles and debugfs/sysfs knobs;
 *  - reclaiming rotation (lru_gen_folio_seq(reclaiming=true)) of writeback
 *    pages, PG_reclaim handling, retry of clean unmapped folios;
 *  - batched inc_min_seq (MAX_LRU_BATCH early return): inc_min_seq() is
 *    always completed in one call;
 *  - shadow-entry token wrap (EVICTION_MASK) and cross-lruvec shadows:
 *    shadows are an exact, bounded table that drops its oldest entry;
 *  - refs recorded in a shadow are not restored: the kernel stores them in
 *    LRU_REFS bits that the next set_mask_bits(PG_referenced) overwrites,
 *    and folio_lru_refs() reads 0 without PG_referenced;
 *  - mixed swappiness switching mid-scan, SWAPPINESS_ANON_ONLY is accepted
 *    but memcg proactive reclaim policy is the daemon's business.
 */

#ifdef __cplusplus
}
#endif
#endif /* UPAGER_MGLRU_H */
