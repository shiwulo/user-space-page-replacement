# SPDX-License-Identifier: GPL-2.0
"""Synthetic, ordered anonymous swap records. No guest or swap device needed."""
from unittest import TestCase, main

from check_swap_choice import matrix, native, result, verify

ALL = (1 << 256) - 1
PRIMARY = (43, 59, 96, 83, 54, 24, 71, 12, 92, 67, 88, 85, 62, 125, 5, 31,
           75, 56, 57, 18, 60, 118, 7, 122, 98, 51, 61, 40, 105, 114, 64, 101)
TRACE = (47, 32, 32)


def arrays(name, swapped=0, lost=0, file=0):
    return (f"SWAP_STAGE stage={name} present={ALL ^ swapped:064x} swapped={swapped:064x} "
            f"cached={ALL ^ lost:064x} file_present={ALL ^ file:064x} file_cached={ALL ^ file:064x}")


def fixture(mode="late", cold=0):
    base = cold * 128
    has_spare = mode != "single"
    used = mode in ("late", "both")
    rejected = int(mode in ("single", "both"))
    n = 32 - rejected
    resumed = {"idle": 0, "single": 1, "late": 1, "both": 2}[mode]
    picks = [slot + base for slot in PRIMARY]
    done = picks[:31] + [base] if used else picks
    drained = sum(1 << i for i in done[:n])
    # One additional anonymous page remains swapcached, one is evicted,
    # and 31 file pages are lost to direct reclaim.
    native_lost = 1 << (base+2)
    swapped = drained | native_lost | (1 << (base+3))
    file = (1 << 31)-1
    lines = [f"SWAP_SETUP mode={mode} cold={cold} seed=159 cgid=14 pages=256",
             arrays("before"),
             f"SWAP_PRESSURE late_ns=1100000000 resumed={resumed} begin_ns=1200100000 "
             "pressure_ns=4000000 written=17",
             arrays("charge", swapped, native_lost, file),
             arrays("drain", swapped, native_lost | drained, file), arrays("readback"),
             "SWAP_READBACK data_ok=1 pressure_ok=1 daemon_rc=0"]
    for name, swap, cached, out, reads, scanned, stolen, events in (
            ("before", 0, 0, 0, 0, 0, 0, 0), ("charge", n+2, n+1, n+2, 0, 47+n, 32, 1),
            ("drain", n+2, 1, n+2, 0, 47+n, 32, 1), ("settled", 0, 0, n+2, n+1, 47+n, 32, 1)):
        lines.append(f"SWAP_MEM stage={name} current=4194304 swap={swap*4096} swapcached={cached*4096} "
                     f"pswpout={out} pswpin={reads} pgscan_direct={scanned} pgsteal_direct={stolen} "
                     f"max={events} oom=0 oom_kill=0")
    for epoch in range(1, 5):
        coverage = ("young=512 unknown=0 fresh=512 available=0" if epoch == 1 else
                    "young=384 unknown=0 fresh=0 available=128")
        lines.append(f"ACCESS_SAMPLE source=pte epoch={epoch} {coverage} missed=0 gap=0 "
                     "overflows=0 refaults=0")
    lines.append("ACCESS_TIE source=pte epoch=4 seed=159 type=0 generation=2 scanned=128 "
                 "tie=128 drawn=32 nominated=32 budget=32")
    if has_spare:
        lines.append("ACCESS_TIE source=pte epoch=4 seed=160 type=0 generation=2 scanned=96 "
                     "tie=96 drawn=1 nominated=1 budget=1")
    lines.append("READY status=ok window=4 ring_fd=3 interval_ms=250 hold_ms=3000 swappiness=201 "
                 "batch=32 slots=16384 mode=anon drain=1 drain_ms=300" +
                 (" swap_spare=1" if has_spare else ""))
    armed = ",".join(map(str, picks))
    for i, state in enumerate((
            "aged=0 max_seq=3 min_anon=0 min_file=0 nr_gens=4 picks=0 slots=- upm=warmup",
            "aged=0 max_seq=3 min_anon=0 min_file=0 nr_gens=4 picks=0 slots=- upm=warmup",
            "aged=0 max_seq=3 min_anon=2 min_file=0 nr_gens=2 picks=0 slots=- upm=need_aging",
            f"aged=1 max_seq=4 min_anon=2 min_file=1 nr_gens=3 picks=32 slots={armed} upm=ok"), 1):
        lines.append(f"SAMPLE status=ok errno=0 sample={i} epoch={i} nid=0 full={int(i == 1)} "
                     "anon_pages=256 file_pages=256 anon_present=256 file_present=256 "
                     f"young={512 if i == 1 else 384} invalidated=0 tracked=512 gap=0 {state}")
    lines.append(f"ARMED status=ok errno=0 epoch=4 count=32 slots={armed} hold_ms=3000" +
                 (f" spare={base} spare_seed=160" if has_spare else ""))
    if has_spare:
        lines.append(f"SPARE primary={base+101} spare={base} used={int(used)}")
    sent, hot = ("7fffffff", "80000000") if rejected else ("ffffffff", "00000000")
    lines.extend([
        f"DONE status=ok code=0 epoch=4 count=32 slots={','.join(map(str, done))} "
        f"isolated=0x{sent} pageout=0x{sent} reclaimed=0x00000000 recent=0x{hot} "
        f"confirmed=0 rejected={rejected} reason=charge pending={n} pageout_unreclaimed={n}",
        f"DRAIN status=ok code=0 epoch=4 count={n} slots={','.join(map(str, done[:n]))} "
        f"isolated=0x{sent} pageout=0x00000000 reclaimed=0x{sent} recent=0x00000000 "
        f"charge_confirmed=0 drain_confirmed={n} unreclaimed=0 rejected=0 reason=drain",
        f"EXIT status=ok reason=max_dones samples=4 armed=1 dones=1 canceled=0 confirmed={n} "
        f"rejected={rejected+int(used)} resets=0 resyncs=0 empty_wakeups=2 charge_confirmed=0 "
        f"drain_runs=1 drain_confirmed={n} drain_unreclaimed=0", f"END swap-{mode}{cold} 0"])
    return lines, mode, cold, TRACE


class SwapChoiceTest(TestCase):
    def test_matrix(self):
        runs = []
        for cold in (0, 1):
            base = 128*cold
            for mode in ("single", "idle", "late", "both"):
                choice, charge, drain, _, _ = verify(*fixture(mode, cold))
                self.assertEqual(choice.armed, tuple(base+i for i in PRIMARY))
                self.assertEqual(choice.spare, None if mode == "single" else base)
                self.assertEqual(choice.mask.bit_count(), 32 if mode in ("late", "idle") else 31)
                for snap in (charge, drain):
                    self.assertEqual(native(snap, choice.mask),
                                     (12 << base, 4 << base, (1 << 31)-1, (1 << 31)-1))
                self.assertEqual(result(base, choice.mask, drain),
                                 "drain" if mode == "late" else "present")
                self.assertEqual(result(base+2, choice.mask, drain), "native_evicted")
                self.assertEqual(result(base+3, choice.mask, drain), "native_cached")
                runs.append((mode, cold, "common", len(runs), choice.mask))
        matrix(runs)
        runs.append(("late", 0, "common", 8, runs[2][-1]))
        matrix(runs)
        for bad in (runs[::-1], runs[:7], runs + runs[:1]):
            with self.assertRaises(ValueError):
                matrix(bad)
        for row, col, value in ((1, 0, "single"), (2, 1, 1), (3, 2, "new"), (4, 3, 0),
                                (5, 4, runs[6][4]), (8, 4, runs[1][4])):
            bad = runs.copy()
            bad[row] = tuple(value if i == col else x for i, x in enumerate(bad[row]))
            with self.assertRaises(ValueError):
                matrix(bad)

    def test_zero_spare_and_order(self):
        for mode, a, b in (("late", "spare=0 ", "spare=- "), ("idle", "spare=0 ", "spare=1 "),
                           ("late", "used=1", "used=0"), ("idle", "used=0", "used=1"),
                           ("both", "resumed=2", "resumed=1"), ("both", "used=1", "used=0"),
                           ("late", "generation=2", "generation=3"), ("idle", "seed=160", "seed=159"),
                           ("single", "drain_ms=300", "drain_ms=300 swap_spare=1"),
                           ("late", "64,0 isolated=", "64,101 isolated="),
                           ("idle", "64,101 isolated=", "64,0 isolated="),
                           ("late", "slots=43,59", "slots=59,43"),
                           ("late", "reclaimed=0x00000000", "reclaimed=0xffffffff"),
                           ("late", "charge_confirmed=0", "charge_confirmed=32"),
                           ("late", "confirmed=32 rejected=1", "confirmed=32 rejected=0"),
                           ("both", "confirmed=31 rejected=2", "confirmed=31 rejected=1"),
                           ("both", "recent=0x80000000", "recent=0x40000000"),
                           ("single", "pending=31", "pending=32")):
            lines, *args = fixture(mode)
            bad = [s.replace(a, b) for s in lines]
            self.assertNotEqual(lines, bad)
            with self.subTest(mode=mode, key=a), self.assertRaises(ValueError):
                verify(bad, *args)
        lines, *args = fixture()
        for i in range(len(lines)):
            for bad in (lines[:i]+lines[i+1:], lines[:i+1]+lines[i:]):
                with self.subTest(line=i), self.assertRaises(ValueError):
                    verify(bad, *args)

    def test_wrong_position_same_population(self):
        lines, *args = fixture()
        # Slot zero is the actual spare. Slot two is a native loss and
        # slot three is a native swap PTE still resident in swapcache.
        for index, key, delta in ((3, "cached", 5), (4, "cached", 9),
                                  (4, "present", 2), (3, "swapped", 2),
                                  (4, "file_present", 1), (1, "file_cached", 1),
                                  (5, "cached", 1), (5, "file_present", 1)):
            bad = lines.copy()
            text = bad[index].split(" "+key+"=")[1].split()[0]
            bad[index] = bad[index].replace(key+"="+text, f"{key}={int(text, 16)^delta:064x}", 1)
            with self.subTest(index=index, key=key), self.assertRaises(ValueError):
                verify(bad, *args)
        bad = lines.copy()
        bad[-3] = bad[-3].replace("slots=43,59", "slots=59,43")
        with self.assertRaises(ValueError):
            verify(bad, *args)

    def test_native_reclaim_of_rejected_slots(self):
        # Both were rejected. Independent native scans may swap either
        # page, including slot zero, without giving the daemon credit.
        for cold in (0, 1):
            lines, *args = fixture("both", cold)
            expected = verify(lines, *args)[0].mask
            base = 128 * cold
            swapped = expected | (1 << base) | (1 << (base+101))
            file = (1 << 31) - 1
            lines[3] = arrays("charge", swapped, 1 << base, file)
            lines[4] = arrays("drain", swapped, expected | (1 << base), file)
            choice, _, drain, *_ = verify(lines, *args)
            self.assertEqual(choice.mask, expected)
            self.assertEqual(result(base, choice.mask, drain), "native_evicted")
            self.assertEqual(result(base+101, choice.mask, drain), "native_cached")

    def test_native_bounds_and_lagging_swapcache(self):
        lines, *args = fixture()
        # The cumulative memcg gauge can still show the earlier 33 cached
        # pages, although DRAIN demonstrably removed 32 from mincore.
        lines[9] = lines[9].replace("swapcached=4096", "swapcached=135168")
        choice, charge, drain, *_ = verify(lines, *args)
        self.assertEqual((charge.cached & charge.swapped).bit_count(), 33)
        self.assertEqual((drain.cached & drain.swapped).bit_count(), 1)
        for index, a, b in ((8, "current=4194304", "current=4194303"),
                            (9, "swapcached=135168", "swapcached=204800"),
                            (10, "pswpin=33", "pswpin=35"), (10, "pswpout=34", "pswpout=49")):
            bad = lines.copy()
            bad[index] = bad[index].replace(a, b)
            self.assertNotEqual(lines, bad)
            with self.subTest(key=a), self.assertRaises(ValueError):
                verify(bad, *args)
        # A thirty-second lost file page plus one native anonymous loss
        # exceeds the 32 physical steals despite internally valid arrays.
        bad = lines.copy()
        bad[3] = arrays("charge", charge.swapped, 4, (1 << 32)-1)
        bad[4] = arrays("drain", drain.swapped, choice.mask | 4, (1 << 32)-1)
        with self.assertRaises(ValueError):
            verify(bad, *args)
        # Narrow the native scan count to the number of native steals. The
        # still-cached extra swap PTE requires at least one additional scan.
        bad = [s.replace("pgscan_direct=79", "pgscan_direct=64") for s in lines]
        with self.assertRaises(ValueError):
            verify(bad, "late", 0, (32, 32, 32))

    def test_ledger_and_readback(self):
        lines, *args = fixture()
        for a, b in (("pressure_ok=1", "pressure_ok=0"), ("data_ok=1", "data_ok=0"),
                     ("daemon_rc=0", "daemon_rc=1"), ("late_ns=1100000000", "late_ns=1099999999"),
                     ("begin_ns=1200100000", "begin_ns=1500000000"), ("written=17", "written=0"),
                     ("oom=0", "oom=1"), ("max=1", "max=2"), ("pswpin=33", "pswpin=32"),
                     ("pswpout=34", "pswpout=31"), ("pgsteal_direct=32", "pgsteal_direct=64"),
                     ("pgscan_direct=79", "pgscan_direct=47"), ("swap=139264", "swap=34")):
            bad = [s.replace(a, b) for s in lines]
            self.assertNotEqual(lines, bad)
            with self.subTest(key=a), self.assertRaises(ValueError):
                verify(bad, *args)
        for trace in ((47, 32, 64), (46, 32, 32), (47, 31, 31)):
            with self.assertRaises(ValueError):
                verify(lines, *args[:2], trace)


if __name__ == "__main__":
    main()
