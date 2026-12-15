# SPDX-License-Identifier: GPL-2.0
"""Repeated charges, independent cache samples, lagging counters and final readback."""
from unittest import TestCase, main

from check_swap_waves import FIVE, FOUR, MODES, matrix, verify
from check_wave_daemon import verify_wave_daemon
from test_swap_choice import arrays
from test_wave_daemon import fixture


def records(mode="early", cold=1):
    daemon, _, _, native = fixture(mode, cold)
    a, f, b, g = verify_wave_daemon(daemon, mode, cold, native)
    burst = mode == "burst"
    anon = a if burst else a | b
    files = f | (native if burst else g)
    gap = 801 if mode == "paced" else 101
    total = anon.bit_count()
    taken = native.bit_count()
    trace = (0, 0, 32), ((taken, taken, taken) if burst else (0, 0, 32))
    lines = [f"SWAP_SETUP mode={mode} cold={cold} seed=159 cgid=14 pages=256",
             arrays("before"),
             "SWAP_PRESSURE late_ns=1100000000 resumed=0 begin_ns=1200500000 "
             "pressure_ns=4000000 written=45",
             arrays("charge", a, 0, f), arrays("next", a, 0 if burst else a, f),
             f"SWAP_SECOND gap_ns={gap}000000 pressure_ns=4000000 written=34",
             arrays("second", anon, 0 if burst else a, files),
             arrays("drain", anon, anon, files), arrays("readback"),
             "SWAP_READBACK data_ok=1 pressure_ok=1 daemon_rc=0"]
    for i, name in enumerate(("before", "charge", "next", "second", "drain", "settled")):
        n = (0, 32, 32, total, total, total)[i]
        # Native events intentionally lag by one snapshot.
        extra = taken if i >= 4 else 0
        lines.append(f"SWAP_MEM stage={name} current=2351104 swap={4096*n} swapcached={4096*n} "
                     f"pswpout={n} pswpin={n if i == 5 else 0} pgscan_direct={2*n+extra} "
                     f"pgsteal_direct={n+extra} max={min(2, (i+1)//2)} oom=0 oom_kill=0")
    lines.extend(daemon)
    lines.append(f"END swap-{mode}{cold} 0")
    return lines, mode, cold, trace


def complete_records(mode="four", cold=0):
    """Four pairs, optionally followed by one more fault after pool exhaustion."""
    if mode in MODES:
        return records(mode, cold)
    daemon, _, _, native = fixture(mode, cold)
    masks = verify_wave_daemon(daemon, mode, cold, native)
    names = ("before", "charge", "next", "second", "next3", "third", "next4", "fourth")
    if mode in FIVE:
        names += ("next5", "fifth")
    waves = len(names)//2
    lines = [f"SWAP_SETUP mode={mode} cold={cold} seed=159 cgid=14 pages=256"]
    gap = 800 if mode == "steady" else 100
    anon = files = 0
    for i in range(waves):
        lines.append(arrays(names[2*i], anon, anon, files))
        if i == 4:
            gap = 450
        if i:
            lines.append(f"SWAP_{names[2*i+1].upper()} gap_ns={gap+i}000000 "
                         "pressure_ns=4000000 written=64")
        else:
            lines.append("SWAP_PRESSURE late_ns=1100000000 resumed=0 begin_ns=1200500000 "
                         "pressure_ns=4000000 written=45")
        # The latest 32 swap PTEs still have cache until their own DRAIN.
        empty = mode == "empty" and i == 4
        pending = 0 if empty else masks[2*i]
        files |= native if empty else masks[2*i+1]
        lines.append(arrays(names[2*i+1], anon | pending, anon, files))
        anon |= pending
    lines.extend((arrays("drain", anon, anon, files), arrays("readback"),
                  "SWAP_READBACK data_ok=1 pressure_ok=1 daemon_rc=0"))
    for i, name in enumerate(names + ("drain", "settled")):
        charges = min(waves, (i+1)//2)
        n = 32*min(len(masks)//2, charges)
        extra = native.bit_count() if charges == 5 else 0
        # rstat can still report the last cached batch after mincore shows it gone.
        cached = 32 if i and name != "settled" else 0
        lines.append(f"SWAP_MEM stage={name} current=2351104 swap={4096*n if cached else 0} "
                     f"swapcached={4096*cached} pswpout={n} pswpin={n if name == 'settled' else 0} "
                     f"pgscan_direct={2*n+extra} pgsteal_direct={n+extra} max={charges} oom=0 oom_kill=0")
    lines.extend(daemon)
    lines.append(f"END swap-{mode}{cold} 0")
    trace = ((0, 0, 32),)*(len(masks)//2)
    if native:
        trace += ((native.bit_count(),)*3,)
    return lines, mode, cold, trace


class EmptyPool(TestCase):
    def test_same_pressure_different_activity(self):
        reports = []
        for c in (0, 1, 0, 1):
            for mode in FIVE:
                gaps, native, picks = verify(*complete_records(mode, c))
                self.assertEqual(gaps[-1], 454000000)
                self.assertEqual(len(picks), 8 if mode == "empty" else 10)
                prior_hot = ((1 << 128)-1) << (128*(1-c))
                self.assertEqual(native & prior_hot, native)
                self.assertEqual(native.bit_count(), 51 if mode == "empty" else 0)
                for last in picks[8:]:
                    self.assertEqual(last & prior_hot, last)
                reports.append((mode, c, "build", len(reports), picks))
        matrix(reports[:4])
        matrix(reports)
        m, c, b, i, picks = reports[-1]
        with self.assertRaises(ValueError):
            matrix(reports[:-1]+[(m, c, b, i, picks[:8]+reports[1][-1][8:])])

    def test_last_fault_controls(self):
        for mode in FIVE:
            lines, _, cold, trace = complete_records(mode, 0)
            for index, old, new in (
                    (14, "gap_ns=454", "gap_ns=104"),
                    (27, "max=4", "max=5"), (28, "max=5", "max=4"),
                    (29, "pgsteal_direct=", "pgsteal_direct=4"),
                    (30, "pswpin=", "pswpin=9")):
                bad = lines.copy()
                bad[index] = lines[index].replace(old, new)
                self.assertNotEqual(bad, lines)
                with self.assertRaises(ValueError):
                    verify(bad, mode, cold, trace)
            bad = lines.copy()
            bad[15] = bad[13].replace("stage=next5", "stage=fifth")
            with self.assertRaises(ValueError):
                verify(bad, mode, cold, trace)
            other = complete_records("cool" if mode == "empty" else "empty", cold)
            with self.assertRaises(ValueError):
                verify(lines, mode, cold, other[-1])
            with self.assertRaises(ValueError):
                verify(lines[:31]+other[0][31:-1]+lines[-1:], mode, cold, trace)


class TwoWaves(TestCase):
    def test_ledger_and_reversal(self):
        cases = [(m, c) for c in (0, 1) for m in MODES]
        cases += [("burst", 1), ("early", 1), ("early", 0)]
        results = []
        for i, (mode, cold) in enumerate(cases):
            _, native, picks = verify(*records(mode, cold))
            self.assertEqual(bool(native), mode == "burst")
            results.append((mode, cold, "build", i, picks))
        matrix(results[:6])
        matrix(results)
        for replacement in (results[4], ("early", 0, "other", 8, results[1][-1]),
                            ("early", 0, "build", 8, results[4][-1])):
            with self.assertRaises(ValueError):
                matrix(results[:-1] + [replacement])

    def test_conflicting_memory_timing_or_readback(self):
        for mode in MODES:
            lines, _, cold, trace = records(mode)
            for index, old, new in (
                (2, "resumed=0", "resumed=1"), (5, "written=34", "written=500"),
                (5, "gap_ns=", "gap_ns=9"), (9, "data_ok=1", "data_ok=0"),
                (10, "max=0", "max=1"), (12, "max=1", "max=2"),
                (12, "pgscan_direct=64", "pgscan_direct=128"),
                (13, "max=2", "max=1"), (14, "pswpin=0", "pswpin=1"),
                (15, "oom=0", "oom=1"), (15, "swap=", "swap=8"),
                (15, "pgsteal_direct=", "pgsteal_direct=9"),
                (15, "pswpin=", "pswpin=1"), (15, "pswpout=", "pswpout=2"),
            ):
                changed = lines.copy()
                self.assertIn(old, lines[index])
                changed[index] = lines[index].replace(old, new, 1)
                with self.subTest(mode=mode, index=index, field=old), self.assertRaises(ValueError):
                    verify(changed, mode, cold, trace)

    def test_cross_step_and_page_identity(self):
        for mode in MODES:
            lines, _, cold, trace = records(mode)
            for source, target in ((7, 6), (4, 6), (6, 4), (8, 7), (1, 3)):
                changed = lines.copy()
                changed[target] = lines[target].split(" present=")[0] + " present=" + \
                    lines[source].split(" present=")[1]
                with self.subTest(mode=mode, source=source, target=target), self.assertRaises(ValueError):
                    verify(changed, mode, cold, trace)
            for wrong in (((0, 0, 64), trace[1]), (trace[0], (0, 0, 64))):
                with self.assertRaises(ValueError):
                    verify(lines, mode, cold, wrong)
        # Hide a page swap by keeping both file counts constant at every stage.
        lines, mode, cold, trace = records()
        for i in (6, 7):
            before = int(lines[i].split(" file_cached=")[1], 16)
            after = before ^ (before & -before) ^ ((~before) & (before+1))
            self.assertEqual(before.bit_count(), after.bit_count())
            lines[i] = lines[i].replace(f"{before:064x}", f"{after:064x}")
        with self.assertRaisesRegex(ValueError, "per-page"):
            verify(lines, mode, cold, trace)


class FourWaves(TestCase):
    def test_reversal_and_repeat(self):
        runs = []
        for cold in (0, 1, 0, 1):
            for mode in FOUR:
                gaps, native, picks = verify(*complete_records(mode, cold))
                base = 800 if mode == "steady" else 100
                self.assertEqual(gaps, [(base+i)*1000000 for i in (1, 2, 3)])
                self.assertEqual(native, 0)
                self.assertEqual(len(picks), 8)
                for kind in (0, 1):
                    self.assertEqual(sum(picks[kind::2]), ((1 << 128)-1) << (128*cold))
                runs.append((mode, cold, "build", len(runs), picks))
        matrix(runs[:4])
        matrix(runs)
        mode, cold, _, boot, picks = runs[-1]
        for last in ((mode, cold, "other", boot, picks), (mode, cold, "build", 3, picks),
                     (mode, cold, "build", boot, runs[1][-1]),
                     (mode, cold, "build", boot, picks[:-2]),
                     (mode, cold, "build", boot, picks[:4]+picks[6:]+picks[4:6])):
            with self.assertRaises(ValueError):
                matrix(runs[:-1]+[last])
        with self.assertRaises(ValueError):
            matrix(runs[:2]+runs[2:4][::-1])

    def test_late_charges_and_ledger(self):
        for mode in FOUR:
            lines, *args = complete_records(mode, 1)
            gap = 800 if mode == "steady" else 100
            for index, old, new in (
                (8, f"gap_ns={gap+2}000000", f"gap_ns={gap+50}000000"),
                (11, f"gap_ns={gap+3}000000", f"gap_ns={gap*1000000-1}"),
                (8, "written=64", "written=0"), (11, "written=64", "written=384"),
                (8, "pressure_ns=4000000", "pressure_ns=0"),
                (11, "pressure_ns=4000000", "pressure_ns=18446744073709551615"),
                (15, "daemon_rc=0", "daemon_rc=1"), (20, "max=2", "max=3"),
                (21, "max=3", "max=2"), (22, "pgscan_direct=192", "pgscan_direct=193"),
                (22, "pgsteal_direct=96", "pgsteal_direct=97"), (23, "max=4", "max=3"),
                (23, "swap=524288", "swap=393216"), (24, "pswpin=0", "pswpin=1"),
                (25, "pswpin=128", "pswpin=127"), (25, "pswpout=128", "pswpout=129"),
                (25, "pgscan_direct=256", "pgscan_direct=257"),
                (25, "pgsteal_direct=128", "pgsteal_direct=256"),
            ):
                changed = lines.copy()
                self.assertIn(old, lines[index])
                changed[index] = lines[index].replace(old, new, 1)
                with self.subTest(mode=mode, index=index, field=old), self.assertRaises(ValueError):
                    verify(changed, *args)

    def test_wave_order_and_direct_returns(self):
        lines, mode, cold, trace = complete_records()
        for a, b in ((7, 10), (8, 11), (9, 12), (21, 23)):
            bad = lines.copy()
            bad[a], bad[b] = bad[b], bad[a]
            with self.assertRaises(ValueError):
                verify(bad, mode, cold, trace)
        for wrong in (trace[:3], trace+trace[:1], trace[:2]+((0, 0, 31), (0, 0, 33)),
                      trace[:3]+((1, 1, 32),), trace[:3]+((0, 0, 64),)):
            with self.assertRaises(ValueError):
                verify(lines, mode, cold, wrong)

    def test_late_cache_identity(self):
        for cold in (0, 1):
            lines, *args = complete_records("steady", cold)
            _, _, (a, f, b, g, c, h, d, j) = verify(lines, *args)
            # Keep the swap PTEs, total cache residency and final union unchanged.
            # Exchange which wave is still cached, or when the file pages left.
            for index, row in (
                (9, arrays("third", a | b | c, a | c, f | g | h)),
                (9, arrays("third", a | b | c, a | b, f | g | j)),
                (10, arrays("next4", a | b | c, a | b, f | g | h)),
                (12, arrays("fourth", a | b | c | d, a | b | d, f | g | h | j)),
                (13, arrays("drain", a | b | c | d, a | b | c, f | g | h | j)),
            ):
                bad = lines.copy()
                bad[index] = row
                with self.subTest(cold=cold, index=index), self.assertRaisesRegex(ValueError, "per-page"):
                    verify(bad, *args)


if __name__ == "__main__":
    main()
