#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "upager_select_batch.h"

static unsigned pop64(uint64_t x)
{
    unsigned n = 0u;
    for (; x; x &= (x - UINT64_C(1))) n++;
    return n;
}

static size_t pop_batch(const uint64_t masks[8])
{
    size_t total = 0u;
    for (size_t g = 0u; g < 8u; g++) total += pop64(masks[g]);
    return total;
}

static void check_bounds(const uint64_t masks[8], size_t count)
{
    for (size_t g = 0u; g < 8u; g++) {
        size_t base = g * 64u;
        uint64_t allowed = 0u;
        if (count > base) {
            size_t rem = count - base;
            allowed = (rem >= 64u) ? UINT64_MAX : ((UINT64_C(1) << rem) - UINT64_C(1));
        }
        assert((masks[g] & ~allowed) == 0u);
    }
}

static void check_global_cold_order(const uint8_t *flags, size_t count, const uint64_t masks[8])
{
    uint8_t max_sel = 0u, min_unsel = 7u;
    int has_sel = 0, has_unsel = 0;
    for (size_t i = 0u; i < count; i++) {
        uint8_t r = up_coldness_rank(flags[i]);
        int sel = (int)((masks[i >> 6u] >> (i & 63u)) & UINT64_C(1));
        if (sel) {
            if (!has_sel || r > max_sel) max_sel = r;
            has_sel = 1;
        } else {
            if (!has_unsel || r < min_unsel) min_unsel = r;
            has_unsel = 1;
        }
    }
    if (has_sel && has_unsel) assert(max_sel <= min_unsel);
}

static void fill_flags(uint8_t *buf, size_t n, uint64_t *st)
{
    for (size_t i = 0u; i < n; i++) {
        buf[i] = (uint8_t)(up_splitmix64_next(st) >> 56);
    }
}

static void test_fail_closed_and_no_quota(void)
{
    uint8_t flags[UP_BATCH_MAX_CANDIDATES] = {0};
    uint64_t masks[8] = {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u};

    assert(up_select_batch(flags, 10u, 5u, UP_POLICY_RANDOM, 1u, NULL) == -1);
    assert(up_select_batch(NULL, 10u, 5u, UP_POLICY_RANDOM, 1u, masks) == -1);
    assert(pop_batch(masks) == 0u);
    assert(up_select_batch(flags, 513u, 10u, UP_POLICY_COLD_FIRST, 1u, masks) == -1);
    assert(up_select_batch(flags, 10u, 5u, (enum up_select_policy)9, 1u, masks) == -1);
    assert(up_select_batch(flags, 0u, 5u, UP_POLICY_RANDOM, 1u, masks) == 0 && pop_batch(masks) == 0u);

    /* Global ranking without per-group quota: all 64 coldest pages live in group 7 */
    for (size_t i = 0u; i < 448u; i++) {
        flags[i] = (uint8_t)(UP_CAND_ACTIVE | UP_CAND_ACCESSED | UP_CAND_DIRTY);
    }
    for (size_t i = 448u; i < 512u; i++) flags[i] = 0u;
    assert(up_select_batch(flags, 512u, 64u, UP_POLICY_COLD_FIRST, 42u, masks) == 0);
    for (size_t g = 0u; g < 7u; g++) assert(masks[g] == 0u);
    assert(masks[7] == UINT64_MAX);
}

static void test_single_64_regression(void)
{
    const size_t counts[] = {1u, 13u, 63u, 64u};
    const size_t limits[] = {0u, 1u, 17u, 63u, 64u, 65u};
    const uint64_t seeds[2] = {UINT64_C(0), UINT64_C(0xdeadbeefcafebabe)};
    uint64_t st = UINT64_C(0xabcddcba12345678);

    for (size_t ci = 0u; ci < sizeof(counts) / sizeof(counts[0]); ci++) {
        size_t count = counts[ci];
        uint8_t flags[64];
        fill_flags(flags, count, &st);
        for (size_t li = 0u; li < sizeof(limits) / sizeof(limits[0]); li++) {
            size_t limit = limits[li];
            for (int p = 0; p < 2; p++) {
                enum up_select_policy pol = p ? UP_POLICY_COLD_FIRST : UP_POLICY_RANDOM;
                for (int s = 0; s < 2; s++) {
                    uint64_t masks[8];
                    uint64_t ref = up_select_victims(flags, count, limit, pol, seeds[s]);
                    assert(up_select_batch(flags, count, limit, pol, seeds[s], masks) == 0);
                    assert(masks[0] == ref);
                    for (size_t g = 1u; g < 8u; g++) assert(masks[g] == 0u);
                }
            }
        }
    }
}

static void test_boundary_properties(void)
{
    const size_t counts[] = {63u, 64u, 65u, 511u, 512u};
    const size_t limits[] = {0u, 1u, 32u, 63u, 64u, 65u, 256u, 511u, 512u, 513u};
    const uint64_t seeds[2] = {UINT64_C(0), UINT64_C(0xfeedfacecafebeef)};
    uint64_t st = UINT64_C(0x13579bdf2468ace0);
    unsigned diff_rand = 0u, diff_cold = 0u;

    for (size_t ci = 0u; ci < sizeof(counts) / sizeof(counts[0]); ci++) {
        size_t count = counts[ci];
        uint8_t flags[UP_BATCH_MAX_CANDIDATES] = {0};
        fill_flags(flags, count, &st);
        for (size_t li = 0u; li < sizeof(limits) / sizeof(limits[0]); li++) {
            size_t limit = limits[li];
            size_t want = (limit < count) ? limit : count;
            for (int p = 0; p < 2; p++) {
                enum up_select_policy pol = p ? UP_POLICY_COLD_FIRST : UP_POLICY_RANDOM;
                uint64_t m0[8], m0b[8], m1[8], m1b[8];
                assert(up_select_batch(flags, count, limit, pol, seeds[0], m0) == 0);
                assert(up_select_batch(flags, count, limit, pol, seeds[0], m0b) == 0);
                assert(up_select_batch(flags, count, limit, pol, seeds[1], m1) == 0);
                assert(up_select_batch(flags, count, limit, pol, seeds[1], m1b) == 0);
                int differs = 0;
                for (size_t g = 0u; g < 8u; g++) {
                    assert(m0[g] == m0b[g] && m1[g] == m1b[g]);
                    if (m0[g] != m1[g]) differs = 1;
                }
                check_bounds(m0, count);
                check_bounds(m1, count);
                assert(pop_batch(m0) == want && pop_batch(m1) == want);
                if (pol == UP_POLICY_COLD_FIRST) {
                    check_global_cold_order(flags, count, m0);
                    check_global_cold_order(flags, count, m1);
                    if (differs) diff_cold++;
                } else if (differs) {
                    diff_rand++;
                }
            }
        }
    }
    assert(diff_rand > 0u && diff_cold > 0u);
}

int main(void)
{
    test_fail_closed_and_no_quota();
    test_single_64_regression();
    test_boundary_properties();
    puts("up_select_batch C11 property & regression tests PASSED");
    return 0;
}
