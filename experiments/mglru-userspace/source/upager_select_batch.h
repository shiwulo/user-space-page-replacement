#ifndef UPAGER_SELECT_BATCH_H
#define UPAGER_SELECT_BATCH_H

#include <stddef.h>
#include <stdint.h>
#include "upager_select.h"

#define UP_BATCH_GROUPS         8u
#define UP_BATCH_MAX_CANDIDATES (UP_BATCH_GROUPS * UP_MAX_CANDIDATES) /* 512 */

static inline void up_shuffle_u16(uint16_t *arr, size_t n, uint64_t *rng)
{
    for (size_t i = n; i > 1u; i--) {
        size_t j = up_rand_bounded(rng, i);
        uint16_t tmp = arr[i - 1u];
        arr[i - 1u] = arr[j];
        arr[j] = tmp;
    }
}

static inline void up_mask_set(uint64_t masks[UP_BATCH_GROUPS], uint16_t id)
{
    masks[id >> 6u] |= (UINT64_C(1) << (id & 63u));
}

/* Pure, deterministic global selector across up to 512 candidates (8 x 64).
 * No per-group quota: ranks/shuffles globally across [0, count), writing the
 * selected candidate indices into masks[0..7]. Uses helpers from upager_select.h.
 * Returns 0 on success, -1 on invalid arguments (always clears masks if non-NULL).
 */
static inline int up_select_batch(const uint8_t *flags,
                                  size_t count,
                                  size_t limit,
                                  enum up_select_policy policy,
                                  uint64_t seed,
                                  uint64_t masks[8])
{
    if (!masks) {
        return -1;
    }
    for (size_t g = 0u; g < UP_BATCH_GROUPS; g++) {
        masks[g] = UINT64_C(0);
    }
    if (!flags || count > UP_BATCH_MAX_CANDIDATES ||
        (policy != UP_POLICY_RANDOM && policy != UP_POLICY_COLD_FIRST)) {
        return -1;
    }
    if (count == 0u || limit == 0u) {
        return 0;
    }

    size_t want = (limit < count) ? limit : count;
    uint64_t rng = seed;

    if (policy == UP_POLICY_RANDOM) {
        uint16_t ids[UP_BATCH_MAX_CANDIDATES];
        for (size_t i = 0u; i < count; i++) {
            ids[i] = (uint16_t)i;
        }
        for (size_t i = 0u; i < want; i++) {
            size_t j = i + up_rand_bounded(&rng, count - i);
            uint16_t picked = ids[j];
            ids[j] = ids[i];
            ids[i] = picked;
            up_mask_set(masks, picked);
        }
        return 0;
    }

    uint16_t buckets[8][UP_BATCH_MAX_CANDIDATES];
    size_t bcount[8] = {0};

    for (size_t i = 0u; i < count; i++) {
        uint8_t rank = up_coldness_rank(flags[i]);
        buckets[rank][bcount[rank]++] = (uint16_t)i;
    }

    size_t picked_total = 0u;
    for (size_t rank = 0u; rank < 8u && picked_total < want; rank++) {
        size_t n = bcount[rank];
        if (n == 0u) {
            continue;
        }
        size_t need = want - picked_total;
        if (n <= need) {
            for (size_t i = 0u; i < n; i++) {
                up_mask_set(masks, buckets[rank][i]);
            }
            picked_total += n;
        } else {
            up_shuffle_u16(buckets[rank], n, &rng);
            for (size_t i = 0u; i < need; i++) {
                up_mask_set(masks, buckets[rank][i]);
            }
            picked_total += need;
        }
    }
    return 0;
}

#endif /* UPAGER_SELECT_BATCH_H */
