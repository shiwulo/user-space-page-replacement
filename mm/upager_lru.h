/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MM_UPAGER_LRU_H
#define MM_UPAGER_LRU_H

#include <linux/pagevec.h>
#include <uapi/linux/upager_batch.h>

/* A hint about a registered file offset. No PTE, physical address or
 * folio reference crosses the sampling boundary.
 */
struct ub_rejoin_filter {
	struct address_space *mapping;
	pgoff_t first;
	struct mem_cgroup *memcg;
	int nid;
	DECLARE_BITMAP(missing, UP_MGLRU_PAGES);
};

static inline bool ub_rejoin_needed(bool enabled, unsigned int cmd, int rc,
				    unsigned int missing)
{
	return enabled && cmd == UP_RING_REFRESH && !rc && missing;
}

static inline bool ub_rejoin_match(const struct ub_rejoin_filter *f,
				   struct address_space *mapping, pgoff_t index,
				   struct mem_cgroup *memcg, int nid)
{
	return mapping == f->mapping && memcg == f->memcg && nid == f->nid &&
	       index >= f->first && index - f->first < UP_MGLRU_PAGES &&
	       test_bit(index - f->first, f->missing);
}

/* Both batches are private to this CPU under cpu_fbatches.lock. Transfer
 * the pending references in order. Each is released once by the normal
 * folio_batch_move_lru() path for whichever batch receives it.
 */
static inline void ub_rejoin_split(struct folio_batch *pending,
				   struct folio_batch *take, unsigned long selected)
{
	unsigned int i, keep = 0;

	BUILD_BUG_ON(PAGEVEC_SIZE > BITS_PER_LONG);
	for (i = 0; i < folio_batch_count(pending); i++) {
		struct folio *folio = pending->folios[i];

		if (selected & BIT(i))
			folio_batch_add(take, folio);
		else
			pending->folios[keep++] = folio;
	}
	pending->nr = keep;
}

bool upager_lru_add_pending(unsigned int cpu);
struct ub_rejoin_stats {
	unsigned int batches, kept;
	int last_cpu;
};

unsigned int upager_lru_rejoin_local(const struct ub_rejoin_filter *f,
				     unsigned long *moved,
				     struct ub_rejoin_stats *stats, bool trace);

#endif
