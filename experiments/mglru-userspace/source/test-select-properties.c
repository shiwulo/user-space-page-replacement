#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "upager_select.h"

static unsigned prop_popcount(uint64_t x)
{
    unsigned n = 0u;
    for (; x; x &= (x - UINT64_C(1))) n++;
    return n;
}

static uint8_t prop_rank(uint8_t f)
{
    return (uint8_t)(((f & UP_CAND_ACTIVE) ? 4u : 0u) |
                     ((f & UP_CAND_ACCESSED) ? 2u : 0u) |
                     ((f & UP_CAND_DIRTY) ? 1u : 0u));
}

static void check_cold_order(const uint8_t *flags, size_t count, uint64_t mask)
{
    uint8_t max_sel = 0u, min_unsel = 7u;
    int has_sel = 0, has_unsel = 0;
    for (size_t i = 0u; i < count; i++) {
        uint8_t r = prop_rank(flags[i]);
        if ((mask >> i) & UINT64_C(1)) {
            if (!has_sel || r > max_sel) max_sel = r;
            has_sel = 1;
        } else {
            if (!has_unsel || r < min_unsel) min_unsel = r;
            has_unsel = 1;
        }
    }
    if (has_sel && has_unsel) assert(max_sel <= min_unsel);
}

int main(void)
{
    const uint64_t seeds[2] = {UINT64_C(0), UINT64_C(0xfeedfacecafebeef)};
    uint64_t gen = UINT64_C(0x123456789abcdef0);
    unsigned diff_rand = 0u, diff_cold = 0u;

    for (size_t count = 1u; count <= 64u; count++) {
        uint8_t flags[64];
        for (size_t i = 0u; i < count; i++) {
            uint64_t z = (gen += UINT64_C(0x9e3779b97f4a7c15));
            z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
            flags[i] = (uint8_t)(z >> 56); /* arbitrary 0..255 incl. reserved bits */
        }
        uint64_t allowed = (count == 64u) ? UINT64_MAX : ((UINT64_C(1) << count) - UINT64_C(1));
        for (size_t limit = 0u; limit <= 65u; limit++) {
            size_t want = (limit < count) ? limit : count;
            for (int p = 0; p < 2; p++) {
                enum up_select_policy pol = p ? UP_POLICY_COLD_FIRST : UP_POLICY_RANDOM;
                uint64_t m0 = up_select_victims(flags, count, limit, pol, seeds[0]);
                uint64_t m0b = up_select_victims(flags, count, limit, pol, seeds[0]);
                uint64_t m1 = up_select_victims(flags, count, limit, pol, seeds[1]);
                uint64_t m1b = up_select_victims(flags, count, limit, pol, seeds[1]);
                assert(m0 == m0b && m1 == m1b);
                assert((m0 & ~allowed) == 0u && (m1 & ~allowed) == 0u);
                assert(prop_popcount(m0) == want && prop_popcount(m1) == want);
                if (limit == 0u) assert(m0 == 0u && m1 == 0u);
                if (pol == UP_POLICY_COLD_FIRST) {
                    check_cold_order(flags, count, m0);
                    check_cold_order(flags, count, m1);
                    if (m0 != m1) diff_cold++;
                } else if (m0 != m1) {
                    diff_rand++;
                }
            }
        }
    }
    assert(diff_rand > 0u && diff_cold > 0u);
    puts("up_select_victims property tests PASSED");
    return 0;
}
