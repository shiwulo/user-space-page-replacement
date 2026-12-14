#ifndef UPAGER_SELECT_H
#define UPAGER_SELECT_H

#include <stddef.h>
#include <stdint.h>

#define UP_MAX_CANDIDATES 64u

#define UP_CAND_ACCESSED ((uint8_t)(1u << 0))
#define UP_CAND_ACTIVE   ((uint8_t)(1u << 1))
#define UP_CAND_DIRTY    ((uint8_t)(1u << 2))

enum up_select_policy {
    UP_POLICY_RANDOM = 0,
    UP_POLICY_COLD_FIRST = 1,
};

static inline uint64_t up_splitmix64_next(uint64_t *state)
{
    uint64_t z = (*state += UINT64_C(0x9e3779b97f4a7c15));
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    return z ^ (z >> 31);
}

static inline size_t up_rand_bounded(uint64_t *state, size_t bound)
{
    if (bound <= 1u) {
        return 0u;
    }
    uint64_t b = (uint64_t)bound;
    uint64_t threshold = (UINT64_C(0) - b) % b;
    uint64_t r;

    do {
        r = up_splitmix64_next(state);
    } while (r < threshold);
    return (size_t)(r % b);
}

static inline uint8_t up_coldness_rank(uint8_t flags)
{
    /* Lower rank is colder / preferred for eviction:
     * active (4) > accessed (2) > dirty (1). */
    return (uint8_t)(((flags & UP_CAND_ACTIVE)   ? 4u : 0u) |
                     ((flags & UP_CAND_ACCESSED) ? 2u : 0u) |
                     ((flags & UP_CAND_DIRTY)    ? 1u : 0u));
}

static inline void up_shuffle_u8(uint8_t *arr, size_t n, uint64_t *rng)
{
    for (size_t i = n; i > 1u; i--) {
        size_t j = up_rand_bounded(rng, i);
        uint8_t tmp = arr[i - 1u];
        arr[i - 1u] = arr[j];
        arr[j] = tmp;
    }
}

/* Pure, deterministic candidate selector over snapshot indices [0, count).
 * Returns a u64 bitmask with at most min(count, limit) bits set (candidate ID
 * is array index; no PFNs or pointers). Fails closed (returns 0) on invalid
 * arguments (flags == NULL, count == 0, count > 64, limit == 0, unknown policy).
 */
static inline uint64_t up_select_victims(const uint8_t *flags,
                                         size_t count,
                                         size_t limit,
                                         enum up_select_policy policy,
                                         uint64_t seed)
{
    if (!flags || count == 0u || count > UP_MAX_CANDIDATES || limit == 0u) {
        return UINT64_C(0);
    }

    size_t want = (limit < count) ? limit : count;
    uint64_t rng = seed;
    uint64_t mask = UINT64_C(0);

    if (policy == UP_POLICY_RANDOM) {
        uint8_t ids[UP_MAX_CANDIDATES];
        for (size_t i = 0u; i < count; i++) {
            ids[i] = (uint8_t)i;
        }
        for (size_t i = 0u; i < want; i++) {
            size_t j = i + up_rand_bounded(&rng, count - i);
            uint8_t picked = ids[j];
            ids[j] = ids[i];
            ids[i] = picked;
            mask |= (UINT64_C(1) << picked);
        }
        return mask;
    }

    if (policy == UP_POLICY_COLD_FIRST) {
        uint8_t buckets[8][UP_MAX_CANDIDATES];
        size_t bcount[8] = {0};

        for (size_t i = 0u; i < count; i++) {
            uint8_t rank = up_coldness_rank(flags[i]);
            buckets[rank][bcount[rank]++] = (uint8_t)i;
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
                    mask |= (UINT64_C(1) << buckets[rank][i]);
                }
                picked_total += n;
            } else {
                up_shuffle_u8(buckets[rank], n, &rng);
                for (size_t i = 0u; i < need; i++) {
                    mask |= (UINT64_C(1) << buckets[rank][i]);
                }
                picked_total += need;
            }
        }
        return mask;
    }

    return UINT64_C(0);
}

#endif /* UPAGER_SELECT_H */
