#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "upager_select.h"

static unsigned popcount64(uint64_t x)
{
    unsigned c = 0u;
    while (x) {
        x &= (x - UINT64_C(1));
        c++;
    }
    return c;
}

static void test_edge_and_fail_closed(void)
{
    uint8_t flags[UP_MAX_CANDIDATES] = {0};

    /* limit == 0 */
    assert(up_select_victims(flags, 16u, 0u, UP_POLICY_RANDOM, 42u) == 0u);
    assert(up_select_victims(flags, 64u, 0u, UP_POLICY_COLD_FIRST, 42u) == 0u);

    /* invalid count / NULL / unknown policy fail-closed */
    assert(up_select_victims(flags, 0u, 4u, UP_POLICY_RANDOM, 1u) == 0u);
    assert(up_select_victims(flags, 65u, 4u, UP_POLICY_RANDOM, 1u) == 0u);
    assert(up_select_victims(NULL, 8u, 4u, UP_POLICY_COLD_FIRST, 1u) == 0u);
    assert(up_select_victims(flags, 8u, 4u, (enum up_select_policy)99, 1u) == 0u);

    /* no out-of-range bits when count < 64 */
    uint64_t m = up_select_victims(flags, 13u, 13u, UP_POLICY_RANDOM, 7u);
    assert(m == ((UINT64_C(1) << 13u) - UINT64_C(1)));
}

static void test_count_64(void)
{
    uint8_t flags[UP_MAX_CANDIDATES];
    for (size_t i = 0u; i < UP_MAX_CANDIDATES; i++) {
        flags[i] = (uint8_t)(i & 0x7u);
    }

    /* Full 64-bit selection including bit 63, both policies & limit > count */
    assert(up_select_victims(flags, 64u, 64u, UP_POLICY_RANDOM, 0u) == UINT64_MAX);
    assert(up_select_victims(flags, 64u, 99u, UP_POLICY_COLD_FIRST, 0u) == UINT64_MAX);

    /* Partial selection on count == 64 */
    uint64_t m_rand = up_select_victims(flags, 64u, 17u, UP_POLICY_RANDOM, 12345u);
    uint64_t m_cold = up_select_victims(flags, 64u, 17u, UP_POLICY_COLD_FIRST, 12345u);
    assert(popcount64(m_rand) == 17u);
    assert(popcount64(m_cold) == 17u);

    /* Ensure index 63 can be selected cleanly when it is the sole coldest page */
    for (size_t i = 0u; i < 63u; i++) {
        flags[i] = (uint8_t)(UP_CAND_ACTIVE | UP_CAND_ACCESSED | UP_CAND_DIRTY);
    }
    flags[63] = 0u;
    assert(up_select_victims(flags, 64u, 1u, UP_POLICY_COLD_FIRST, 99u) ==
           (UINT64_C(1) << 63u));
}

static void test_reproducibility(void)
{
    uint8_t flags[UP_MAX_CANDIDATES];
    for (size_t i = 0u; i < UP_MAX_CANDIDATES; i++) {
        flags[i] = (uint8_t)((i % 2u == 0u) ? 0u : UP_CAND_ACCESSED);
    }

    uint64_t r1 = up_select_victims(flags, 64u, 16u, UP_POLICY_RANDOM, 0u);
    uint64_t r2 = up_select_victims(flags, 64u, 16u, UP_POLICY_RANDOM, 0u);
    uint64_t r3 = up_select_victims(flags, 64u, 16u, UP_POLICY_RANDOM, 1u);
    assert(r1 == r2 && popcount64(r1) == 16u);
    assert(r1 != r3);

    uint64_t c1 = up_select_victims(flags, 64u, 10u, UP_POLICY_COLD_FIRST, 777u);
    uint64_t c2 = up_select_victims(flags, 64u, 10u, UP_POLICY_COLD_FIRST, 777u);
    uint64_t c3 = up_select_victims(flags, 64u, 10u, UP_POLICY_COLD_FIRST, 778u);
    assert(c1 == c2 && popcount64(c1) == 10u);
    assert(c1 != c3);
}

static void test_cold_first_priority(void)
{
    /* 8 candidates covering all coldness tiers in scrambled index order */
    const uint8_t flags[8] = {
        /* 0: hottest */ (uint8_t)(UP_CAND_ACTIVE | UP_CAND_ACCESSED | UP_CAND_DIRTY),
        /* 1: tier 2  */ UP_CAND_ACCESSED,
        /* 2: tier 0  */ 0u,
        /* 3: tier 4  */ UP_CAND_ACTIVE,
        /* 4: tier 1  */ UP_CAND_DIRTY,
        /* 5: tier 0  */ 0u,
        /* 6: tier 3  */ (uint8_t)(UP_CAND_ACCESSED | UP_CAND_DIRTY),
        /* 7: tier 5  */ (uint8_t)(UP_CAND_ACTIVE | UP_CAND_DIRTY),
    };

    /* limit=2 -> must pick exactly the two tier-0 pages {2, 5} */
    uint64_t m2 = up_select_victims(flags, 8u, 2u, UP_POLICY_COLD_FIRST, 123u);
    assert(m2 == ((UINT64_C(1) << 2u) | (UINT64_C(1) << 5u)));

    /* limit=3 -> {2, 5} + tier-1 {4} */
    uint64_t m3 = up_select_victims(flags, 8u, 3u, UP_POLICY_COLD_FIRST, 123u);
    assert(m3 == (m2 | (UINT64_C(1) << 4u)));

    /* limit=5 -> {2, 5, 4} + tier-2 {1} + tier-3 {6}; never touches active {0,3,7} */
    uint64_t m5 = up_select_victims(flags, 8u, 5u, UP_POLICY_COLD_FIRST, 123u);
    assert(m5 == (m3 | (UINT64_C(1) << 1u) | (UINT64_C(1) << 6u)));
    assert((m5 & ((UINT64_C(1) << 0u) | (UINT64_C(1) << 3u) | (UINT64_C(1) << 7u))) == 0u);
}

int main(void)
{
    test_edge_and_fail_closed();
    test_count_64();
    test_reproducibility();
    test_cold_first_priority();
    puts("upager_select C11 unit tests PASSED");
    return 0;
}
