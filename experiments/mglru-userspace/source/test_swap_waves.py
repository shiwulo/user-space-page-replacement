# SPDX-License-Identifier: GPL-2.0
"""Two charges, independently sampled caches, lagging cgroup counters and final readback."""
from unittest import TestCase, main

from check_swap_waves import MODES, matrix, verify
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


if __name__ == "__main__":
    main()
