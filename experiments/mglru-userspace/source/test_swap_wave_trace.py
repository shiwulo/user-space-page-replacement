# SPDX-License-Identifier: GPL-2.0
"""Synthetic cross-wave and delayed-completion checks, with no guest dependency."""
from unittest import TestCase, main

from check_swap_wave_trace import verify_wave_trace
from test_charge_decision import CLAIM, PATH, RING, stack
from test_swap_trace import pair_fixture


def fixture(mode="paced", cold=0, *, progress=(0, 0, 3, 18), scan=71, returned=42,
            margin=5, result="charged"):
    # Start from a successful paired charge, removing its optional spare
    # and associated stack. The wave workload offers no spare command.
    root = pair_fixture("full", cold)
    i = next(i for i, row in enumerate(root) if "UP_CHARGE spare" in row)
    j = next(i for i, row in enumerate(root) if "route=claim" in row)
    k = next(i for i, row in enumerate(root) if "route=drain" in row)
    rows = [s.replace("mode=full", "mode="+mode) for s in root[:i] + root[j:k]]
    rearm = root[k:] + [
        RING + "7 tid=78 cgid=80 op=115 seq=5 rc=0",
        PATH + "ub_ring_ioctl sample=2 route=arm op=136 posted=2 rc=0",
        RING + "8 tid=78 cgid=80 op=136 seq=5 rc=0",
    ]

    def account(wave, scanned, stolen, total):
        rows.extend([
            PATH + f"try_to_free_mem_cgroup_pages sample={wave} route=charge request=1 goal=32 returned={total}",
            f"vmscan: UP_CHARGE inactive sample={wave} tid=72 cgid=80 scan={scanned} steal={stolen} "
            f"reclaimed={total} returned={total}",
            f"UP_CHARGE branch sample={wave} prev=0 tid=72 cgid=80 pages=1 returned={total} "
            f"margin={margin} action=margin",
            f"UP_CHARGE end sample={wave} tid=72 cgid=80 result={result}",
        ])

    def native(wave):
        for n, prior in enumerate(progress, 1):
            rows.append(PATH + f"ub_ring_reclaim sample={n} route=miss gate=empty take=0")
            if n == 1:
                rows.extend(s.replace("regular-live", "swap-choice") for s in stack(CLAIM))
            rows.append(PATH + f"shrink_lruvec sample={n+wave-1} route=direct prior={prior} "
                        "goal=32 freed=0 satisfied=0")
        account(wave, scan, returned, returned)

    if mode != "burst":
        rows.extend(rearm)
    rows.append("UP_CHOICE wave=2")
    if mode == "burst":
        native(2)
        rows += rearm + [RING + "9 tid=78 cgid=80 op=119 seq=5 rc=0"]
    else:
        rows.extend([
            PATH + "ub_ring_reclaim sample=3 route=claim bg=0 anon=1 seq=5 index=0 run=0 count=32 "
            "rc=0 scanned=32 isolated=ffffffff recent=00000000 sent=ffffffff freed=00000000 budget=0",
            PATH + "ub_ring_reclaim sample=2 route=pair seq=5 need=32 anon_freed=0 offered=32 prefix=32 rc=0",
            PATH + "ub_ring_reclaim sample=4 route=claim bg=0 anon=0 seq=5 index=0 run=0 count=32 "
            "rc=0 scanned=32 isolated=ffffffff recent=00000000 sent=00000000 freed=ffffffff budget=0",
            PATH + "shrink_lruvec sample=2 route=direct prior=0 goal=32 freed=32 satisfied=1",
        ])
        account(2, 0, 0, 32)
        rows += [PATH + "ub_ring_enter sample=2 route=drain seq=5 count=32 rc=0 "
                 "isolated=ffffffff freed=ffffffff",
                 RING + "9 tid=78 cgid=80 op=122 seq=5 rc=0"]
    if mode in ("four", "steady", "empty", "cool"):
        # Use the second wave as a template. Each trace site has a distinct
        # sample counter: two claims, three ring operations, one of each other.
        second = rows[rows.index(rearm[-3]):]
        for wave, seq, claims, ring in ((3, 6, (5, 6), (10, 11, 12)),
                                        (4, 7, (7, 8), (13, 14, 15)),
                                        (5, 9, (9, 10), (17, 18, 19))):
            if wave == 5:
                if mode in ("four", "steady"):
                    break
                rows += ["vmscan: UP_CHARGE ring_limit=32", RING + "16 tid=78 cgid=80 op=115 seq=8 rc=0"]
                if mode == "empty":
                    rows += [RING + "17 tid=78 cgid=80 op=115 seq=9 rc=0", "UP_CHOICE wave=5"]
                    native(5)
                    rows.append(RING + "18 tid=78 cgid=80 op=115 seq=10 rc=0")
                    break
            numbers = dict(zip((2, 3, 4, 7, 8, 9), (wave, *claims, *ring)))
            for row in second:
                if row == "UP_CHOICE wave=2":
                    rows.append(f"UP_CHOICE wave={wave}")
                else:
                    head, value = row.split("sample=")
                    old, tail = value.split(" ", 1)
                    rows.append(f"{head}sample={numbers[int(old)]} " + tail.replace("seq=5", f"seq={seq}"))
    return rows, mode, cold, 80


class WaveTraceTest(TestCase):
    def test_fifth_charge(self):
        for cold in (0, 1):
            self.assertEqual(verify_wave_trace(*fixture("cool", cold)), ((0, 0, 32),)*5)
            for progress, scan, stolen in (((0,), 32, 32), ((0,)*10 + (26,), 51, 51),
                                           ((0, 0, 9, 31), 99, 49)):
                args = fixture("empty", cold, progress=progress, scan=scan, returned=stolen)
                self.assertEqual(verify_wave_trace(*args), ((0, 0, 32),)*4 + ((scan, stolen, stolen),))
        for changes in (dict(progress=()), dict(progress=(0,)*12), dict(progress=(0, 3, 1)),
                        dict(progress=(1,)), dict(progress=(0, 32)), dict(scan=41)):
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                verify_wave_trace(*fixture("empty", **changes))

    def test_interleaved_refresh(self):
        rows, *args = fixture("empty")
        refresh = rows.pop()
        marker = rows.index("UP_CHOICE wave=5")
        split = next(i for i in range(marker, len(rows)) if " ub_ring_reclaim+" in rows[i])
        for i in range(marker+1, len(rows)+1):
            case = rows[:i] + [refresh] + rows[i:] + ["UP_ACCESS_END"]
            original = case.copy()
            self.assertEqual(verify_wave_trace(case, *args)[-1], (71, 42, 42))
            self.assertEqual(case, original)
        for bad in (rows[:marker] + [refresh] + rows[marker:],
                    rows + ["UP_ACCESS_END", refresh],
                    rows[:split] + [refresh] + rows[split+1:],
                    rows[:split] + [refresh, "UP_CHARGE unexpected"] + rows[split:],
                    rows[:split] + [refresh, rows[split]] + rows[split:]):
            with self.assertRaises(ValueError):
                verify_wave_trace(bad, *args)

    def test_extension_and_fifth_events(self):
        for mode in ("empty", "cool"):
            rows, *args = fixture(mode, 1)
            # Optional '?' frames cannot satisfy a required frame.
            rows = [s for s in rows if not s.lstrip().startswith("? ")]
            start = rows.index("vmscan: UP_CHARGE ring_limit=32")
            for i in range(start, len(rows)):
                for bad in (rows[:i]+rows[i+1:], rows[:i+1]+rows[i:]):
                    with self.subTest(mode=mode, line=i), self.assertRaises(ValueError):
                        verify_wave_trace(bad, *args)
                if mode == "empty" and i == len(rows)-1:
                    continue  # final refresh may precede charge completion
                bad = rows.copy()
                bad[i-1], bad[i] = bad[i], bad[i-1]
                with self.subTest(mode=mode, swap=i), self.assertRaises(ValueError):
                    verify_wave_trace(bad, *args)

    def test_fifth_fields(self):
        for mode, key, old, new in (
                ("empty", "ring_limit=", "=32", "=16"),
                ("cool", "enabled=1 limit=", "=16", "=32"),
                ("empty", "sample=16 tid=", "seq=8", "seq=9"),
                ("cool", "sample=17 tid=", "op=115", "op=136"),
                ("empty", "sample=18 tid=", "tid=78", "tid=72"),
                ("empty", "sample=18 tid=", "cgid=80", "cgid=81"),
                ("empty", "sample=18 tid=", "seq=10", "seq=9"),
                ("empty", "sample=18 tid=", "op=115", "op=122"),
                ("empty", "inactive sample=5", "tid=72", "tid=78"),
                ("empty", "branch sample=5", "cgid=80", "cgid=81"),
                ("cool", "sample=18 tid=", "seq=9", "seq=8"),
                ("cool", "sample=9 route=claim", "sent=ffffffff", "sent=00000000"),
                ("cool", "sample=5 route=pair", "prefix=32", "prefix=31"),
                ("cool", "sample=10 route=claim", "seq=9", "seq=8"),
                ("cool", "inactive sample=5", "scan=0", "scan=1"),
                ("cool", "sample=5 route=drain", "freed=ffffffff", "freed=fffffffe"),
                ("cool", "sample=19 tid=", "tid=78", "tid=72")):
            rows, *args = fixture(mode)
            bad = [s.replace(old, new) if key in s else s for s in rows]
            self.assertNotEqual(rows, bad)
            with self.subTest(mode=mode, key=key, old=old), self.assertRaises(ValueError):
                verify_wave_trace(bad, *args)

    def test_four_charges(self):
        for cold in (0, 1):
            for mode in ("four", "steady"):
                args = fixture(mode, cold, margin=7, result="stock")
                self.assertEqual(verify_wave_trace(*args), ((0, 0, 32),)*4)
                self.assertEqual(sum(s.startswith(RING) for s in args[0]), 15)
                short, *_ = fixture("paced", cold)
                with self.assertRaises(ValueError):
                    verify_wave_trace([s.replace("mode=paced", "mode="+mode) for s in short], *args[1:])

    def test_later_ownership_and_settlement(self):
        rows, *args = fixture("steady", 1)
        for key, old, new in (
                ("wave=3", "wave=3", "wave=2"), ("wave=4", "wave=4", "wave=3"),
                ("sample=10 tid=", "tid=78", "tid=80"),
                ("sample=13 tid=", "cgid=80", "cgid=79"),
                ("sample=14 tid=", "op=136", "op=119"),
                ("sample=15 tid=", "seq=7", "seq=6"),
                ("sample=5 route=claim", "sent=ffffffff", "sent=00000000"),
                ("sample=6 route=claim", "freed=ffffffff", "freed=fffffffe"),
                ("sample=4 route=arm", "posted=2", "posted=1"),
                ("sample=7 route=claim", "scanned=32", "scanned=31"),
                ("sample=4 route=pair", "prefix=32", "prefix=31"),
                ("sample=8 route=claim", "seq=7", "seq=6"),
                ("sample=4 route=direct", "prior=0", "prior=32"),
                ("sample=4 route=charge", "returned=32", "returned=64"),
                ("inactive sample=4", "scan=0", "scan=1"),
                ("branch sample=3", "tid=72", "tid=78"),
                ("end sample=4", "result=charged", "result=failed"),
                ("sample=4 route=drain", "freed=ffffffff", "freed=00000000")):
            i = next(i for i, s in enumerate(rows) if key in s)
            bad = rows.copy()
            bad[i] = bad[i].replace(old, new)
            self.assertNotEqual(bad, rows)
            with self.subTest(key=key), self.assertRaises(ValueError):
                verify_wave_trace(bad, *args)

    def test_four_op_limits_and_order(self):
        rows, *args = fixture("four")
        extra = RING + "16 tid=78 cgid=80 op=115 seq=8 rc=0"
        for bad in (rows + [extra], rows[:-1] + [extra], rows + stack(CLAIM)):
            with self.assertRaises(ValueError):
                verify_wave_trace(bad, *args)
        start = next(i for i, row in enumerate(rows) if row.startswith(RING + "10 "))
        for i in range(start, len(rows)):
            for bad in (rows[:i]+rows[i+1:], rows[:i+1]+rows[i:]):
                with self.subTest(line=i), self.assertRaises(ValueError):
                    verify_wave_trace(bad, *args)
            bad = rows.copy()
            bad[i-1], bad[i] = bad[i], bad[i-1]
            with self.subTest(swap=i), self.assertRaises(ValueError):
                verify_wave_trace(bad, *args)

    def test_charges(self):
        pair = (0, 0, 32)
        for cold in (0, 1):
            for mode in ("paced", "early"):
                self.assertEqual(verify_wave_trace(*fixture(mode, cold)), (pair, pair))
            for progress, scan, freed in (((0,), 32, 32), ((0, 2, 2, 29), 96, 50),
                                          ((0,)*14, 72, 37)):
                args = fixture("burst", cold, progress=progress, scan=scan,
                               returned=freed, margin=2, result="stock")
                self.assertEqual(verify_wave_trace(*args), (pair, (scan, freed, freed)))

    def test_native_bounds(self):
        for changes in (dict(progress=()), dict(progress=(1,)), dict(progress=(0, 9, 8)),
                        dict(progress=(0, 32)), dict(progress=(0,)*15), dict(scan=41),
                        dict(returned=0), dict(returned=10), dict(scan=1 << 64),
                        dict(margin=0), dict(margin=1 << 64), dict(result="failed")):
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                verify_wave_trace(*fixture("burst", **changes))

    def test_cross_wave_fields(self):
        for mode, old, new in (
                ("paced", "upager_reclaim_trace=1", "upager_reclaim_trace=0"),
                ("early", "upager_charge_trace=1", "upager_charge_trace=1 upager_charge_trace=1"),
                ("burst", "gate=empty", "gate=busy"),
                ("burst", "sample=3 route=miss", "sample=2 route=miss"),
                ("burst", "prior=3 goal=32 freed=0", "prior=3 goal=32 freed=1"),
                ("burst", "scan=71 steal=42", "scan=71 steal=32"),
                ("burst", "op=119", "op=122"), ("early", "op=122 seq=5", "op=119 seq=5"),
                ("paced", "wave=2", "wave=1"), ("early", "cold=0", "cold=1"),
                ("paced", "mode=paced", "mode=early"), ("early", "op=136 posted=2", "op=136 posted=1"),
                ("paced", "op=115 seq=5", "op=115 seq=4"),
                ("paced", "sample=8 tid=78", "sample=8 tid=79"),
                ("paced", "sample=2 tid=72", "sample=2 tid=73"),
                ("burst", "sample=2 tid=72 cgid=80", "sample=2 tid=72 cgid=81"),
                ("paced", "sample=2 prev=0", "sample=2 prev=1"),
                ("paced", "sample=3 route=claim", "sample=1 route=claim"),
                ("early", "anon=1 seq=5", "anon=1 seq=4"),
                ("early", "sent=ffffffff freed=00000000", "sent=00000000 freed=ffffffff"),
                ("early", "route=pair seq=5 need=32", "route=pair seq=5 need=31"),
                ("paced", "route=drain seq=5", "route=drain seq=4"),
                ("early", "isolated=ffffffff freed=ffffffff", "isolated=ffffffff freed=fffffffe"),
                ("paced", "sample=2 route=direct prior=0", "sample=2 route=direct prior=32"),
                ("paced", "scan=0 steal=0", "scan=1 steal=0"),
                ("early", "returned=32", "returned=64"),
                ("burst", "action=margin", "action=drain")):
            rows, *args = fixture(mode)
            bad = [s.replace(old, new) for s in rows]
            self.assertNotEqual(bad, rows)
            with self.subTest(mode=mode, key=old), self.assertRaises(ValueError):
                verify_wave_trace(bad, *args)

    def test_stacks_and_order(self):
        for mode in ("paced", "burst"):
            rows, *args = fixture(mode)
            for i, row in enumerate(rows):
                if not row.startswith(("UP_", "vmscan:", "CPU:")):
                    continue
                for bad in (rows[:i] + rows[i+1:], rows[:i+1] + rows[i:]):
                    with self.subTest(mode=mode, line=i), self.assertRaises(ValueError):
                        verify_wave_trace(bad, *args)
            i = rows.index("UP_CHOICE wave=2")
            for other in (i-1, i+1):
                bad = rows.copy()
                bad[i], bad[other] = bad[other], bad[i]
                with self.assertRaises(ValueError):
                    verify_wave_trace(bad, *args)
            for a, b in (("PID: 78", "PID: 72"), ("Comm: swap-choice", "Comm: regular-live"),
                         (" ub_ring_reclaim+", " ? ub_ring_reclaim+"),
                         (" ub_ring_ioctl+", " ? ub_ring_ioctl+"),
                         (" try_charge_memcg+", " ? try_charge_memcg+")):
                with self.subTest(mode=mode, key=a), self.assertRaises(ValueError):
                    verify_wave_trace([s.replace(a, b) for s in rows], *args)


if __name__ == "__main__":
    main()
