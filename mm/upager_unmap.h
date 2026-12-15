/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MM_UPAGER_UNMAP_H
#define MM_UPAGER_UNMAP_H

/* No VMA pointer survives the initial walk. The mm is held by the caller. */
struct ub_unmap {
	struct mm_struct *mm;
	const bool *stale;
	unsigned long addr;
	bool recent, removed;
};

#ifdef CONFIG_UPAGER_MGLRU
bool ub_try_to_unmap(struct folio *folio, struct ub_unmap *target);
#endif

#endif
