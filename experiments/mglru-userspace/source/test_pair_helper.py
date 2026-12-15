"""Run the actual cluster reorder helper with deterministic writeback flags."""
from pathlib import Path
import subprocess
import tempfile
import unittest


class PairHelper(unittest.TestCase):
    def test_cluster(self):
        root = Path(__file__).resolve().parents[3]
        source = (root / "mm/upager_quota.inc").read_text()
        start = source.index("static void ub_pair_retry(")
        helper = source[start:source.index("\n}", start)+2]
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / "pair"
            subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-no-pie", "-x", "c", "-",
                            "-I", root / "include/uapi/linux", "-o", exe], input=MOCK+helper+CASES,
                           text=True, check=True)
            subprocess.run([exe], check=True)


MOCK = r"""
#include <assert.h>
#include "upager_batch.h"
typedef __u64 u64;
#define BIT_ULL(i) (1ULL << (i))
#define swap(a,b) do { __typeof__(a) tmp = a; a = b; b = tmp; } while (0)
struct ub_reuse {
    struct up_retry_pairs *pairs;
    const unsigned short *partner;
    struct up_reuse_info info;
    unsigned *held[1024], entries[1024], origin[1024];
};
static unsigned folio_test_writeback(unsigned *f) { return *f; }
"""

CASES = r"""
int main(void)
{
    for (unsigned mirror = 0; mirror < 2; mirror++)
    for (unsigned count = 0; count <= 1024; count++) {
        struct up_retry_pairs p = {0};
        struct ub_reuse u = {.pairs = &p};
        unsigned flags[1024];
        unsigned short map[512];
        for (unsigned i = 0; i < 512; i++)
            map[i] = mirror ? 1023-i : 512+i;
        u.partner = mirror ? map : 0;
        u.info.retry.selected = count;
        for (unsigned i = 0; i < count; i++) {
            flags[i] = (i >> (i >= 512)) & 1;
            u.held[i] = flags+i;
            u.entries[i] = i+91;
            u.origin[i] = 3583-i;
        }
        for (unsigned pos = 0; pos < count;) {
            unsigned n = 1 + pos % 32;
            if (n > count-pos)
                n = count-pos;
            ub_pair_retry(&u, pos, n);
            for (unsigned i = pos; i < pos+n; i++) {
                unsigned k = i < 512 ? i : mirror ? 1023-i : i-512, j = i;
                if (map[k] < count && flags[k] && !flags[map[k]])
                    j = i < 512 ? map[k] : k;
                assert(u.held[i] == flags+j && u.entries[i] == j+91 && u.origin[i] == 3583-j);
                u.held[i] = 0;
            }
            pos += n;
        }
        for (unsigned i = 0; i < 512; i++) {
            unsigned checked = map[i] < count, blocked = checked && flags[i];
            unsigned both = blocked && flags[map[i]];
            u64 bit = BIT_ULL(i%64);
            assert(!!(p.checked[i/64] & bit) == checked);
            assert(!!(p.blocked[i/64] & bit) == blocked);
            assert(!!(p.both[i/64] & bit) == both);
            assert(!!(p.switched[i/64] & bit) == (blocked && !both));
        }
    }
}
"""
