# SPDX-License-Identifier: GPL-2.0
"""Synthetic paired anon/file completions and attribution failures."""
from unittest import TestCase, main

from check_access import SLOT, csv
from check_swap_file import extra, matrix, spare_detail, touch_result, verify
from test_swap_choice import PRIMARY, TRACE, arrays, fixture as swap_fixture

# Separate oracle for seed 161. The 16-page arm uses just the first half.
FILE = (102, 56, 10, 126, 87, 7, 98, 21, 75, 24, 45, 65, 106, 34, 22, 50,
        55, 26, 5, 117, 71, 86, 81, 57, 93, 60, 119, 28, 83, 6, 33, 112)


def fixture(mode="full", cold=0, *, native_touch=False):
    lines, *_ = swap_fixture("late", cold)
    lines = [s.replace("mode=late", "mode="+mode).replace("swap-late", "swap-"+mode)
             .replace("young=384", "young=256") for s in lines]
    if mode == "base":
        return lines, mode, cold, TRACE
    n = 16 if mode == "half" else 32
    base = cold * 128
    picks = csv(SLOT+base+i for i in FILE[:n])
    freed = n - int(mode == "touch")
    anon = sum(1 << (base+i) for i in PRIMARY[:31]) | (1 << base)
    files = sum(1 << (base+i) for i in FILE[:freed])
    direct = (0, 0, 32) if mode == "full" else (47, 32, 32+freed)
    lost = swapped = 0
    if mode != "full":
        # Same extra losses as the single-command synthetic case.
        lost, swapped = 4 << base, 12 << base
        hot = 128-base
        files |= ((1 << 31)-1) << hot
        if native_touch:
            files ^= (1 << hot) | (1 << (base+112))
    lines[3] = arrays("charge", anon | swapped, lost, files)
    lines[4] = arrays("drain", anon | swapped, anon | lost, files)
    if mode == "touch":
        lines[2] = lines[2].replace("resumed=1", "resumed=2")
    for i in (8, 9, 10):
        lines[i] = (lines[i].replace("pgscan_direct=79", f"pgscan_direct={32+freed+direct[0]}")
                    .replace("pgsteal_direct=32", f"pgsteal_direct={direct[2]}"))
        if mode == "full":
            lines[i] = (lines[i].replace("swap=139264", "swap=131072")
                        .replace("swapcached=135168", "swapcached=131072")
                        .replace("swapcached=4096", "swapcached=131072")
                        .replace("pswpout=34", "pswpout=32").replace("pswpin=33", "pswpin=32"))
    ready = next(i for i, s in enumerate(lines) if s.startswith("READY "))
    lines[ready] += f" swap_file={n}"
    lines.insert(ready, "ACCESS_TIE source=pte epoch=4 seed=161 type=1 generation=1 "
                 f"scanned=128 tie=128 drawn={n} nominated={n} budget={n}")
    arm = next(i for i, s in enumerate(lines) if s.startswith("ARMED "))
    lines[arm-1] = (lines[arm-1].replace("picks=32", f"picks={32+n}")
                    .replace(" upm=ok", f",{picks} upm=ok"))
    lines[arm] += " run_index=0 run_count=2"
    lines.insert(arm+1, f"ARMED status=ok errno=0 epoch=4 count={n} slots={picks} "
                 "hold_ms=3000 run_index=1 run_count=2")
    done = next(i for i, s in enumerate(lines) if s.startswith("DONE "))
    iso, hot = {"full": ("ffffffff", "00000000"), "half": ("0000ffff", "00000000"),
                "touch": ("7fffffff", "80000000")}[mode]
    lines[done] += " run_index=0 run_count=2"
    lines.insert(done+1, f"DONE status=ok code=0 epoch=4 count={n} slots={picks} isolated=0x{iso} "
                 f"pageout=0x00000000 reclaimed=0x{iso} recent=0x{hot} confirmed={freed} "
                 f"rejected={n-freed} reason=charge run_index=1 run_count=2 withdrawn=0")
    lines[-3] = lines[-3].replace("charge_confirmed=0", f"charge_confirmed={freed}")
    lines[-2] = (lines[-2].replace("armed=1 dones=1", "armed=2 dones=2")
                 .replace("confirmed=32 rejected=1", f"confirmed={32+freed} rejected={1+n-freed}")
                 .replace("charge_confirmed=0", f"charge_confirmed={freed}"))
    return lines, mode, cold, direct


def spare_fixture(mode="rescue", cold=0, native_page=None):
    """Extend full and touch fixtures with a second, independent spare."""
    previous = "touch" if mode == "dual" else "full"
    lines, _, _, trace = fixture(previous, cold)
    base = cold*128
    primary, spare = SLOT+base+112, SLOT+base+1
    used = mode != "idlefile"
    lines = [s.replace("mode="+previous, "mode="+mode).replace("swap-"+previous, "swap-"+mode)
             for s in lines]
    if mode == "rescue":
        lines[2] = lines[2].replace("resumed=1", "resumed=2")
        # The last file bit now denotes the second member of the cold half.
        anon = sum(1 << (base+i) for i in PRIMARY[:31]) | (1 << base)
        files = sum(1 << (base+i) for i in FILE[:31]) | (1 << (base+1))
        lines[3] = arrays("charge", anon, 0, files)
        lines[4] = arrays("drain", anon, anon, files)
    if mode == "dual":
        lines[2] = lines[2].replace("resumed=2", "resumed=3")
        if native_page is not None:
            # Exchange one native hot-half loss for a rejected nomination.
            for i in (3, 4):
                for key in ("file_present", "file_cached"):
                    prior = lines[i].split(key+"=")[1].split()[0]
                    value = int(prior, 16) ^ (1 << (128-base)) ^ (1 << (base+native_page))
                    lines[i] = lines[i].replace(key+"="+prior, f"{key}={value:064x}")
    k = next(i for i, s in enumerate(lines) if s.startswith("READY "))
    lines[k] += " swap_file_spare=1"
    lines.insert(k, "ACCESS_TIE source=pte epoch=4 seed=162 type=1 generation=1 "
                 "scanned=96 tie=96 drawn=1 nominated=1 budget=1")
    k = next(i for i, s in enumerate(lines) if s.startswith("ARMED ") and "run_index=1" in s)
    lines[k] = lines[k].replace(" run_index=", f" spare={spare} spare_seed=162 run_index=")
    k = next(i for i, s in enumerate(lines) if s.startswith("DONE ") and "run_index=1" in s)
    if used:
        lines[k] = lines[k].replace(f",{primary} isolated=", f",{spare} isolated=")
        rejected = 2 if mode == "dual" else 1
        lines[-2] = lines[-2].replace(f"rejected={rejected}", f"rejected={rejected+1}")
    lines.insert(k, f"SPARE primary={primary} spare={spare} used={int(used)}")
    return lines, mode, cold, trace


class SwapFileTest(TestCase):
    def test_both_spares_matrix(self):
        cases = []
        for cold in (0, 1):
            for mode in ("base", "full", "half", "touch", "idlefile", "rescue", "dual"):
                new = mode in ("idlefile", "rescue", "dual")
                inputs = spare_fixture(mode, cold) if new else fixture(mode, cold)
                anon, files, charge, drain, *_ = verify(*inputs)
                cases.append((mode, cold, "same", len(cases), anon.mask, files))
                if new:
                    self.assertEqual(files.bit_count(), 31 if mode == "dual" else 32)
                    self.assertEqual((files >> (cold*128+112)) & 1, mode == "idlefile")
                    self.assertEqual((files >> (cold*128+1)) & 1, mode == "rescue")
                    if mode != "dual":
                        for snap in (charge, drain):
                            self.assertFalse(any(extra(snap, anon.mask, files)))
        cases.append(("rescue", 1, "same", 14, *cases[12][4:]))
        matrix(cases)
        for bad in (cases[:-1], cases[:-1]+cases[12:13], cases[::-1]):
            with self.assertRaises(ValueError):
                matrix(bad)
        for idx, source in ((14, 11), (11, 12), (13, 11), (5, 4)):
            bad = cases.copy()
            bad[idx] = (*bad[idx][:5], cases[source][5])
            with self.assertRaises(ValueError):
                matrix(bad)
        # Symmetric, same-population substitution including the repeat.
        bad = cases.copy()
        for i in (5, 12, 14):
            bad[i] = (*cases[i][:5], cases[i][5] ^ (6 << (128*cases[i][1])))
        with self.assertRaises(ValueError):
            matrix(bad)

    def test_native_dual(self):
        for cold in (0, 1):
            for page, label in ((112, "primary"), (1, "spare")):
                anon, files, _, drain, *_ = verify(*spare_fixture("dual", cold, page))
                report = spare_detail("dual", cold, anon, files, drain)
                self.assertIn(f"file_{label}_result=native_evicted", report)
                hot = int(report.split(" native_file_hot_mask=")[1].split()[0], 16)
                self.assertEqual(hot.bit_count(), 31)
                self.assertTrue(hot & (1 << (cold*128+page)))
                self.assertFalse(hot & files)

    def test_file_spare_controls(self):
        for mode, old, new in (
                ("idlefile", "used=0", "used=1"), ("dual", "resumed=3", "resumed=2"),
                ("rescue", "swap_file_spare=1", "swap_file_spare=0"),
                ("rescue", "spare_seed=162", "spare_seed=161"),
                ("rescue", "seed=162 type=1", "seed=162 type=0"),
                ("rescue", "primary=8304 spare=8193", "primary=8193 spare=8304"),
                ("rescue", ",8304 hold_ms=", ",8193 hold_ms="),
                ("rescue", ",8193 isolated=", ",8304 isolated="),
                ("idlefile", ",8304 isolated=", ",8193 isolated="),
                ("rescue", "confirmed=64 rejected=2", "confirmed=64 rejected=1"),
                ("dual", "confirmed=63 rejected=3", "confirmed=63 rejected=2"),
                ("dual", "recent=0x80000000", "recent=0x00000000")):
            lines, *args = spare_fixture(mode)
            bad = [s.replace(old, new) for s in lines]
            self.assertNotEqual(lines, bad)
            with self.subTest(mode=mode, key=old), self.assertRaises(ValueError):
                verify(bad, *args)
        lines, mode, cold, trace = spare_fixture()
        for i in (3, 4):
            # Same number of losses, wrong bit 31 ownership.
            bad = lines.copy()
            bad[i] = fixture("full")[0][i]
            with self.assertRaises(ValueError):
                verify(bad, mode, cold, trace)
        for i in range(11, len(lines)-1):
            for bad in (lines[:i]+lines[i+1:], lines[:i+1]+lines[i:]):
                with self.subTest(index=i), self.assertRaises(ValueError):
                    verify(bad, mode, cold, trace)
        for wrong in ((1, 0, 32), (1, 1, 33), (0, 0, 64)):
            with self.assertRaises(ValueError):
                verify(lines, mode, cold, wrong)

    def test_matrix(self):
        cases = []
        for cold in (0, 1):
            for mode, n in (("base", 0), ("full", 32), ("half", 16), ("touch", 31)):
                anon, files, charge, drain, settled, _ = verify(*fixture(mode, cold))
                self.assertEqual(anon.spare, 128*cold)
                self.assertTrue(anon.used)
                self.assertEqual(files.bit_count(), n)
                self.assertEqual(files, sum(1 << (128*cold+i) for i in FILE[:n]))
                for snap in (charge, drain):
                    losses = extra(snap, anon.mask, files)
                    self.assertEqual(tuple(x.bit_count() for x in losses),
                                     (0, 0, 0, 0) if mode == "full" else (2, 1, 31, 31))
                self.assertEqual(settled.pgsteal_direct, n if mode == "full" else n+32)
                cases.append((mode, cold, "build", len(cases), anon.mask, files))
        matrix(cases)
        cases.append(("full", 0, "build", 8, *cases[1][4:]))
        matrix(cases)
        for bad in (cases[:7], cases[::-1], cases+cases[:1]):
            with self.assertRaises(ValueError):
                matrix(bad)
        for row, col, value in ((1, 0, "touch"), (3, 1, 1), (4, 2, "new"), (6, 3, 1),
                                (7, 4, cases[3][4]), (8, 5, cases[3][5])):
            bad = cases.copy()
            bad[row] = tuple(value if i == col else x for i, x in enumerate(bad[row]))
            with self.assertRaises(ValueError):
                matrix(bad)

    def test_native_touch(self):
        for cold in (0, 1):
            for taken in (False, True):
                anon, files, charge, drain, *_ = verify(*fixture("touch", cold, native_touch=taken))
                bit = 1 << (128*cold+112)
                self.assertFalse(files & bit)
                for snap in (charge, drain):
                    self.assertEqual(bool(extra(snap, anon.mask, files)[3] & bit), taken)
                    self.assertEqual(touch_result(snap, cold), "native_evicted" if taken else "present")

    def test_daemon(self):
        for mode, a, b in (
                ("base", "young=256", "young=384"), ("full", "available=128", "available=256"),
                ("full", "seed=161", "seed=160"), ("half", "budget=16", "budget=32"),
                ("full", "generation=1", "generation=2"), ("half", "picks=48", "picks=32"),
                ("full", "swap_file=32", "swap_file=16"), ("full", "spare=0 ", "spare=- "),
                ("full", "8294,8248", "8248,8294"), ("full", "run_index=0", "run_index=1"),
                ("full", "withdrawn=0", "withdrawn=1"), ("touch", "resumed=2", "resumed=1"),
                ("touch", "recent=0x80000000", "recent=0x40000000"),
                ("touch", "confirmed=63 rejected=2", "confirmed=63 rejected=1"),
                ("half", "isolated=0x0000ffff", "isolated=0xffffffff"),
                ("full", "pageout=0xffffffff", "pageout=0x00000000"),
                ("half", "charge_confirmed=16", "charge_confirmed=0"),
                ("touch", "drain_confirmed=32", "drain_confirmed=31")):
            lines, *args = fixture(mode)
            bad = [s.replace(a, b) for s in lines]
            self.assertNotEqual(bad, lines)
            with self.subTest(mode=mode, field=a), self.assertRaises(ValueError):
                verify(bad, *args)
        lines, *args = fixture()
        for i in range(len(lines)):
            for bad in (lines[:i]+lines[i+1:], lines[:i+1]+lines[i:]):
                with self.subTest(line=i), self.assertRaises(ValueError):
                    verify(bad, *args)

    def test_positions_and_progress(self):
        lines, mode, cold, trace = fixture()
        anon, files, *_ = verify(lines, mode, cold, trace)
        wrong = files ^ (1 << 112) ^ (1 << 113)
        for field, lost in ((3, 0), (4, anon.mask)):
            bad = lines.copy()
            bad[field] = arrays("charge" if field == 3 else "drain", anon.mask, lost, wrong)
            with self.assertRaises(ValueError):
                verify(bad, mode, cold, trace)
        for invalid in ((1, 0, 32), (32, 32, 32), (1, 1, 33), (0, 0, 64)):
            with self.assertRaises(ValueError):
                verify(lines, mode, cold, invalid)
        for a, b in (("pgscan_direct=64", "pgscan_direct=32"), ("pgsteal_direct=32", "pgsteal_direct=64"),
                     ("data_ok=1", "data_ok=0"), ("pressure_ok=1", "pressure_ok=0"),
                     ("written=17", "written=0"), ("pswpin=32", "pswpin=31")):
            bad = [s.replace(a, b) for s in lines]
            self.assertNotEqual(lines, bad)
            with self.assertRaises(ValueError):
                verify(bad, mode, cold, trace)
        lines, mode, cold, trace = fixture("touch")
        for invalid in ((47, 32, 64), (48, 32, 63), (47, 31, 63)):
            with self.assertRaises(ValueError):
                verify(lines, mode, cold, invalid)

    def test_joint_substitutions(self):
        lines, mode, cold, trace = fixture("half")
        anon, files, charge, drain, *_ = verify(lines, mode, cold, trace)
        # Keep both snapshots internally consistent. Lose an unselected
        # position instead of a confirmed one, or omit one native loss.
        for flip in ((1 << 102) | (1 << 103), 1 << 128):
            bad = lines.copy()
            for i, name, snap in ((3, "charge", charge), (4, "drain", drain)):
                bad[i] = arrays(name, snap.swapped, snap.cached ^ ((1 << 256)-1),
                                snap.file_cached ^ ((1 << 256)-1) ^ flip)
            with self.subTest(flip=flip), self.assertRaises(ValueError):
                verify(bad, mode, cold, trace)
        # The tie and SAMPLE agree with one another but not the workload.
        bad = [s.replace("generation=1", "generation=2").replace("min_file=1", "min_file=2")
               for s in lines]
        with self.assertRaises(ValueError):
            verify(bad, mode, cold, trace)
        # Replacing the selected set everywhere still contradicts seed 161.
        bad = [s.replace("8294", "8295") for s in lines]
        file_loss = files ^ (1 << 102) ^ (1 << 103) | (((1 << 31)-1) << 128)
        bad[3] = arrays("charge", charge.swapped, 4, file_loss)
        bad[4] = arrays("drain", drain.swapped, 4 | anon.mask, file_loss)
        with self.assertRaises(ValueError):
            verify(bad, mode, cold, trace)


if __name__ == "__main__":
    main()
