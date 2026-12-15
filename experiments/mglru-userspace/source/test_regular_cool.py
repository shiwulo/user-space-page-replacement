# SPDX-License-Identifier: GPL-2.0
"""Synthetic controls for a second, bounded PTE observation window."""
from unittest import TestCase, main

from check_access import SLOT
from check_regular_cool import matrix
from check_regular_short import supplemental_loss, verify_short
from test_charge_decision import RING
from test_regular_short import fixture as trim_fixture


def fixture(mode="cool", cold=0):
    """Extend the trim fixture without relying on the cooling replay functions."""
    lines, dump, _ = trim_fixture(cold, True)
    lines = [s.replace("mode=trim", "mode="+mode).replace("regular-trim", "regular-"+mode)
             for s in lines]
    dump = [s.replace("mode=trim", "mode="+mode) for s in dump]
    lines[5] += " rest_ns=950010000 " + ("rested=0 rest_passes=75" if mode == "steady"
                                        else "rested=15 rest_passes=5")
    k = next(i for i, s in enumerate(dump) if "step=late" in s)
    dump.insert(k+1, dump[k].replace("step=late", "step=rest"))
    if mode == "rest":
        return lines, dump, cold, mode

    ready = next(i for i, row in enumerate(lines) if row.startswith("READY "))
    lines[ready] += " cool_ms=500"
    first_missing = int(lines[1].split("mask=")[1], 16)
    base = 256 * cold
    marked = (((1 << 128) - 1) << base) & ~first_missing
    cooled = marked & (0xffff << base) if mode != "steady" else 0
    idx = next(i for i, row in enumerate(lines) if row.startswith("HANDOFF "))
    lines.insert(idx+1, f"COOL seq=3 index=1 rc=0 marked=116 mask={marked:0128x}")
    idx = next(i for i, row in enumerate(lines) if "index=2 batches=4" in row)
    lines[idx] += " window_ns=500000000 " + ("cooled=15 added=1" if mode != "steady"
                                            else "cooled=0 added=0")
    lines[idx] += f" mask={cooled:0128x}"
    dump = [s.replace(RING + "8 ", RING + "9 ").replace(RING + "7 ", RING + "8 ") for s in dump]
    k = next(i for i, row in enumerate(dump) if "op=131" in row)
    dump.insert(k+1, RING + "7 tid=78 cgid=80 op=133 seq=3 rc=0 index=1 batches=4 marked=116")
    if mode == "steady":
        return lines, dump, cold, mode

    # Independent seed-15 fixture: the first 16 lost only slot 5, and
    # drawing from the other 15 with seed 23 selects relative slot 1.
    offset = cold * 256 + 1
    lines[idx] = (lines[idx].replace("cold=63", "cold=78")
                  .replace(" index=2", f",{offset + SLOT} index=2"))
    last = next(i for i, s in enumerate(lines) if "count=31 slots=" in s)
    lines[last] = (lines[last].replace("count=31", "count=32")
                   .replace(" isolated=", f",{offset + SLOT} isolated="))
    lines[-2] = lines[-2].replace("trimmed=1", "trimmed=0")
    dump = [s.replace("op=132", "op=131").replace("count=31", "count=32") for s in dump]
    if mode == "reheat":
        lines[5] += " resume_ns=1580010000 resumed=15 resume_passes=7"
        lines[last] = (lines[last].replace("recent=0x00000000", "recent=0x80000000")
                       .replace("rejected=0", "rejected=1"))
        lines[-2] = lines[-2].replace("rejected=0", "rejected=1")
        k = next(i for i, s in enumerate(dump) if "step=burst" in s)
        dump.insert(k, dump[k].replace("step=burst", "step=resume"))
        k = next(i for i, s in enumerate(dump) if "index=3 run=4" in s)
        dump[k] = dump[k].replace("recent=00000000", "recent=80000000")
        return lines, dump, cold, mode
    lines[last] = lines[last].replace("7fffffff", "ffffffff").replace("confirmed=31", "confirmed=32")
    lines[-2] = lines[-2].replace("confirmed=127", "confirmed=128")
    missing = int(lines[4][-128:], 16) ^ (1 << (256 * (1 - cold))) ^ (1 << offset)
    lines[4] = lines[4][:-128] + f"{missing:0128x}"
    begin = next(i for i, s in enumerate(dump) if "route=miss" in s)
    end = next(i for i, s in enumerate(dump) if "sample=4 route=charge" in s)
    del dump[begin:end]
    dump = [s.replace("scanned=31", "scanned=32").replace("7fffffff", "ffffffff")
            .replace("freed=31 satisfied=0", "freed=32 satisfied=1")
            .replace("scan=1 steal=1", "scan=0 steal=0") for s in dump]
    return lines, dump, cold, mode


class CoolingTest(TestCase):
    def test_supplemental_loss(self):
        for cold in (0, 1):
            page = cold * 256 + 1
            for mode, source in (("cool", "user"), ("reheat", "resident")):
                lines, *args = fixture(mode, cold)
                confirmed = verify_short(lines, *args)[0][-1]
                missing = int(lines[4][-128:], 16)
                self.assertEqual(supplemental_loss(lines, missing, confirmed), (page, source))
            missing = confirmed | (1 << page)
            self.assertEqual(supplemental_loss(lines, missing, confirmed), (page, "native"))

    def test_controls(self):
        cases = []
        for cold in (0, 1):
            for mode in ("rest", "steady", "cool"):
                masks, misses, _, _, _, scan = verify_short(*fixture(mode, cold))
                self.assertEqual((misses, scan), (0, 0) if mode == "cool" else (2, 1))
                cases.append((cold, "build", len(cases), masks, mode))
        matrix(cases)
        cases.append((0, "build", 6, cases[2][3], "cool"))
        matrix(cases)
        for cold in (0, 1):
            masks, misses, _, _, _, scan = verify_short(*fixture("reheat", cold))
            self.assertEqual((misses, scan), (2, 1))
            cases.append((cold, "build", len(cases), masks, "reheat"))
        matrix(cases[-2:])
        matrix(cases)
        for bad in (cases[-2:][::-1], cases[:2], cases[:-1]):
            with self.assertRaises(ValueError):
                matrix(bad)
        for i, col, value in ((0, 0, 1), (1, 1, "different"), (2, 2, 6), (6, 3, cases[0][3]),
                              (2, 3, cases[0][3]), (4, 4, "cool"), (8, 3, cases[5][3])):
            bad = cases.copy()
            bad[i] = tuple(value if j == col else v for j, v in enumerate(cases[i]))
            with self.subTest(case=i, col=col), self.assertRaises(ValueError):
                matrix(bad)

    def test_reheat(self):
        lines, dump, *args = fixture("reheat")
        for a, b in (("resumed=15", "resumed=14"), ("resume_passes=7", "resume_passes=6"),
                     ("resume_ns=1580010000", "resume_ns=1579999999"),
                     ("resume_ns=1580010000", "resume_ns=1650000000"),
                     ("window_ns=500000000", "window_ns=655000000"),
                     ("trimmed=0", "trimmed=1"), ("recent=0x80000000", "recent=0x40000000"),
                     ("confirmed=31 rejected=1", "confirmed=32 rejected=0"),
                     ("confirmed=127 rejected=1", "confirmed=127 rejected=0")):
            with self.subTest(key=a), self.assertRaises(ValueError):
                verify_short([s.replace(a, b) for s in lines], dump, *args)
        for a, b in (("recent=80000000", "recent=40000000"), ("step=resume", "step=rest"),
                     ("op=131 seq=3 rc=0 index=2", "op=132 seq=3 rc=0 index=2"),
                     ("count=32 rc=0 scanned=31", "count=31 rc=0 scanned=31"),
                     ("scan=1 steal=1", "scan=0 steal=0")):
            with self.subTest(key=a), self.assertRaises(ValueError):
                verify_short(lines, [s.replace(a, b) for s in dump], *args)
        k = next(i for i, s in enumerate(dump) if "step=resume" in s)
        for j in (k-1, k+1):
            bad = dump.copy()
            bad[k], bad[j] = bad[j], bad[k]
            with self.assertRaises(ValueError):
                verify_short(lines, bad, *args)

    def test_native_can_reclaim_rejected_slot(self):
        for cold in (0, 1):
            lines, *args = fixture("reheat", cold)
            before = verify_short(lines, *args)[0]
            # Replace the synthetic native loss by precisely the rejected
            # slot. The user's mask must be unchanged in both observations.
            final = before[-1] | (1 << (cold * 256 + 1))
            lines[4] = lines[4][:-128] + f"{final:0128x}"
            self.assertEqual(final.bit_count(), 128)
            self.assertEqual(verify_short(lines, *args)[0], before)

    def test_metadata(self):
        for mode, a, b in (
                ("rest", "rested=15", "rested=16"), ("rest", "rest_passes=5", "rest_passes=75"),
                ("steady", "rest_passes=75", "rest_passes=5"), ("steady", "cooled=0", "cooled=15"),
                ("steady", "trimmed=1", "trimmed=0"), ("cool", "rest_ns=950010000", "rest_ns=949999999"),
                ("cool", "trimmed=0", "trimmed=1"), ("cool", "window_ns=500000000", "window_ns=499999999"),
                ("cool", "window_ns=500000000", "window_ns=900000000"), ("cool", "cool_ms=500", ""),
                ("cool", "marked=116", "marked=115"), ("cool", "COOL seq=3", "COOL seq=2"),
                ("cool", "cooled=15", "cooled=16"), ("cool", "added=1", "added=0"),
                ("cool", "cold=78 pool=63", "cold=63 pool=63"), ("cool", "pool=63", "pool=78")):
            lines, *args = fixture(mode)
            with self.subTest(mode=mode, key=a), self.assertRaises(ValueError):
                verify_short([s.replace(a, b) for s in lines], *args)
        lines, *args = fixture()
        verify_short([s.replace("window_ns=500000000", "window_ns=500000001") for s in lines], *args)

    def test_kernel(self):
        lines, dump, *args = fixture()
        i = next(i for i, s in enumerate(dump) if "op=133" in s)
        for a, b in (("op=133", "op=130"), ("index=1", "index=2"), ("seq=3", "seq=4"),
                     ("tid=78", "tid=72"), ("cgid=80", "cgid=81"), ("rc=0", "rc=-116"),
                     (" marked=116", ""), ("marked=116", "marked=115")):
            bad = dump.copy()
            bad[i] = bad[i].replace(a, b)
            with self.subTest(key=a), self.assertRaises(ValueError):
                verify_short(lines, bad, *args)
        for k in (i-1, i+1):
            bad = dump.copy()
            bad[k], bad[i] = bad[i], bad[k]
            with self.assertRaises(ValueError):
                verify_short(lines, bad, *args)
        for a, b in (("op=131 seq=3 rc=0 index=2", "op=132 seq=3 rc=0 index=2"),
                     ("step=rest", "step=second"), ("scan=0 steal=0", "scan=1 steal=1")):
            with self.assertRaises(ValueError):
                verify_short(lines, [s.replace(a, b) for s in dump], *args)

    def test_joint_substitution(self):
        # Forge the same wrong tie in HANDOFF, DONE and mincore. The count
        # stays correct. Only independent replay can detect the substitution.
        lines, *args = fixture()
        new = [s.replace(",8193 index=2", ",8194 index=2")
               .replace(",8193 isolated=", ",8194 isolated=") for s in lines]
        new[4] = new[4][:-128] + f"{int(lines[4][-128:], 16) ^ 6:0128x}"
        self.assertEqual(sum(x != y for x, y in zip(lines, new)), 3)
        with self.assertRaises(ValueError):
            verify_short(new, *args)

    def test_cooling_masks(self):
        for cold in (0, 1):
            base = cold * 256
            lines, *args = fixture("cool", cold)
            mark = next(i for i, s in enumerate(lines) if s.startswith("COOL "))
            last = next(i for i, s in enumerate(lines) if " window_ns=" in s)
            marked = int(lines[mark][-128:], 16)
            cooled = int(lines[last][-128:], 16)
            # One marked page swaps with a first-wave loss. One cooled
            # page swaps with a marked page that never stopped being read.
            # Both corruptions leave the actual selected slot untouched.
            later = marked & ~cooled
            wrong_mark = marked ^ (1 << (base+5)) ^ (later & -later)
            wrong_cool = cooled ^ (1 << base) ^ (later & -later)
            for i, wrong, count in ((mark, wrong_mark, 116), (last, wrong_cool, 15)):
                self.assertEqual(wrong.bit_count(), count)
                self.assertTrue(wrong >> (base+1) & 1)
                for field in (f"{wrong:0128x}", lines[i][-127:], lines[i][-128:].upper()):
                    bad = lines.copy()
                    bad[i] = lines[i][:-128] + field
                    with self.subTest(cold=cold, line=i), self.assertRaises(ValueError):
                        verify_short(bad, *args)
            steady, *args = fixture("steady", cold)
            steady[last] = steady[last][:-1] + "1"
            with self.assertRaises(ValueError):
                verify_short(steady, *args)

    def test_missing_and_extra(self):
        for mode in ("cool", "steady", "rest", "reheat"):
            lines, dump, *args = fixture(mode)
            for i, row in enumerate(lines):
                if row.startswith(("READY ", "HANDOFF ", "COOL ", "DONE ")):
                    for replacement in ([], [row, row]):
                        with self.subTest(mode=mode, record=i), self.assertRaises(ValueError):
                            verify_short(lines[:i] + replacement + lines[i+1:], dump, *args)
            for i, row in enumerate(dump):
                if "op=13" in row or "step=rest" in row or "step=resume" in row:
                    for replacement in ([], [row, row]):
                        with self.subTest(mode=mode, event=i), self.assertRaises(ValueError):
                            verify_short(lines, dump[:i] + replacement + dump[i+1:], *args)


if __name__ == "__main__":
    main()
