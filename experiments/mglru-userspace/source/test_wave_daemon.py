# SPDX-License-Identifier: GPL-2.0
"""Two-wave daemon transcript controls with fixed draws, independent of the replay."""
from unittest import TestCase, main

from check_access import SLOT, csv
from check_wave_daemon import verify_wave_daemon
from test_swap_choice import PRIMARY, fixture as swap_fixture

FIRST_FILE = (0, 52, 68, 9, 13, 27, 22, 121, 80, 127, 115, 33, 48, 65, 125, 61,
              92, 84, 5, 63, 100, 41, 73, 11, 4, 56, 103, 38, 51, 82, 93, 112)
SECOND_ANON = (8, 26, 94, 89, 23, 108, 44, 104, 69, 9, 66, 0, 3, 50, 14, 20,
               116, 87, 47, 17, 95, 103, 121, 4, 113, 117, 35, 19, 74, 77, 52, 81)
SECOND_FILE = (2, 18, 28, 126, 76, 58, 10, 26, 21, 90, 20, 43, 97, 7, 1, 69,
               17, 54, 108, 81, 117, 64, 71, 25, 31, 29, 88, 102, 111, 6, 104, 79)
BURST_FILE = (67, 83, 76, 110, 107, 86, 74, 95, 96, 75, 97, 81, 111, 79, 119, 91,
              87, 116, 123, 105, 72, 99, 90, 117, 108, 69, 118, 102, 101, 98, 126, 104)


def fixture(mode="paced", cold=0):
    burst = mode == "burst"
    # The two burst controls lose 48 extra pages, all cold or all hot.
    native = (0x15ee6fdbdf7bfd5ce, 0xffffffffffff)[cold] if burst else 0
    avail = 48 if burst and not cold else 96
    young = 208 if burst and cold else 256
    base = 128*cold
    a, b, c, d = [csv(base+offset+i for i in order) for offset, order in (
        (0, PRIMARY), (SLOT, FIRST_FILE), (0, SECOND_ANON),
        (SLOT, BURST_FILE if avail == 48 else SECOND_FILE))]
    initial = [s.replace("young=384", "young=256") for s in swap_fixture("single", cold)[0]]
    lines = [s for s in initial if s.startswith("ACCESS_")]
    lines.extend([
        "ACCESS_TIE source=pte epoch=4 seed=160 type=1 generation=1 scanned=128 tie=128 "
        "drawn=32 nominated=32 budget=32",
        f"ACCESS_SAMPLE source=pte epoch=5 young={young} unknown={112 if burst else 64} "
        "fresh=0 available=96 missed=0 gap=0 overflows=0 refaults=0",
        "ACCESS_TIE source=pte epoch=5 seed=161 type=0 generation=2 scanned=96 tie=96 "
        "drawn=32 nominated=32 budget=32",
        f"ACCESS_TIE source=pte epoch=5 seed=162 type=1 generation=2 scanned={avail} tie={avail} "
        "drawn=32 nominated=32 budget=32",
        "READY status=ok window=4 ring_fd=3 interval_ms=250 hold_ms=3000 swappiness=201 "
        f"batch=32 slots=16384 mode=anon drain=1 drain_ms={25 if mode == 'early' else 300} swap_file=32"])
    lines.extend(s for s in initial if s.startswith("SAMPLE ") and "picks=0 " in s)
    good = ("isolated=0xffffffff pageout=0xffffffff reclaimed=0x00000000 recent=0x00000000 "
            "confirmed=0 rejected=0 reason=charge pending=32 pageout_unreclaimed=32")
    freed = "isolated=0xffffffff pageout=0x00000000 reclaimed=0xffffffff recent=0x00000000"
    canceled = ("isolated=0x00000000 pageout=0x00000000 reclaimed=0x00000000 recent=0x00000000 "
                "confirmed=0 rejected=32 reason=timeout_cancel")
    for epoch, anon, files in ((4, a, b), (5, c, d)):
        if epoch == 4:
            lines.append("SAMPLE status=ok errno=0 sample=4 epoch=4 nid=0 full=0 anon_pages=256 "
                         "file_pages=256 anon_present=256 file_present=256 young=256 invalidated=0 "
                         "tracked=512 gap=0 aged=1 max_seq=4 min_anon=2 min_file=1 nr_gens=3 "
                         f"picks=64 slots={a},{b} upm=ok")
        else:
            lines.append("SAMPLE status=ok errno=0 sample=5 epoch=5 nid=0 full=0 anon_pages=256 "
                         f"file_pages=256 anon_present=224 file_present={176 if burst else 224} "
                         f"young={young} invalidated={48 if burst else 0} tracked={400 if burst else 448} "
                         "gap=0 aged=1 max_seq=5 min_anon=2 min_file=2 nr_gens=4 "
                         f"picks=64 slots={c},{d} upm=ok")
        arm = f"ARMED status=ok errno=0 epoch={epoch} count=32 slots="
        lines.extend([arm + anon + " hold_ms=3000 run_index=0 run_count=2",
                      arm + files + " hold_ms=3000 run_index=1 run_count=2"])
        if burst and epoch == 5:
            cancel = "DONE status=canceled code=-125 epoch=5 count=32 slots="
            lines.extend([f"{cancel}{c} {canceled} pending=0 pageout_unreclaimed=0 run_index=0 run_count=2",
                          f"{cancel}{d} {canceled} run_index=1 run_count=2 withdrawn=0"])
        else:
            done = f"DONE status=ok code=0 epoch={epoch} count=32 slots="
            lines.extend([f"{done}{anon} {good} run_index=0 run_count=2",
                          f"{done}{files} {freed} confirmed=32 rejected=0 reason=charge "
                          "run_index=1 run_count=2 withdrawn=0",
                          f"DRAIN status=ok code=0 epoch={epoch} count=32 slots={anon} {freed} "
                          "charge_confirmed=32 drain_confirmed=32 unreclaimed=0 rejected=0 reason=drain"])
    head = "EXIT status=ok reason=max_dones samples=5 armed=4 dones=4 "
    if burst:
        lines.append(head + "canceled=2 confirmed=64 rejected=64 resets=0 resyncs=0 empty_wakeups=1 "
                     "charge_confirmed=32 drain_runs=1 drain_confirmed=32 drain_unreclaimed=0")
    else:
        lines.append(head + "canceled=0 confirmed=128 rejected=0 resets=0 resyncs=0 empty_wakeups=1 "
                     "charge_confirmed=64 drain_runs=2 drain_confirmed=64 drain_unreclaimed=0")
    return lines, mode, cold, native


class WaveDaemonTest(TestCase):
    def test_six_cases_and_canceled_offers(self):
        for mode in ("early", "paced", "burst"):
            for cold in (0, 1):
                files = BURST_FILE if mode == "burst" and not cold else SECOND_FILE
                expected = tuple(sum(1 << (128*cold+i) for i in picks)
                                 for picks in (PRIMARY, FIRST_FILE, SECOND_ANON, files))
                self.assertEqual(verify_wave_daemon(*fixture(mode, cold)), expected)

    def test_no_skipped_extra_or_reordered_rows(self):
        for mode in ("burst", "paced"):
            lines, *args = fixture(mode)
            for i in range(len(lines)):
                for replacement in ([], [lines[i]]*2, [lines[i]+" unknown=0"]):
                    with self.assertRaises(ValueError):
                        verify_wave_daemon(lines[:i]+replacement+lines[i+1:], *args)
                if i:
                    bad = lines.copy()
                    bad[i-1], bad[i] = bad[i], bad[i-1]
                    with self.assertRaises(ValueError):
                        verify_wave_daemon(bad, *args)

    def test_corrupted_fields(self):
        for mode, old, new in (
                ("early", "drain_ms=25", "drain_ms=300"), ("paced", "interval_ms=250", "interval_ms=25"),
                ("burst", "hold_ms=3000", "hold_ms=300"), ("paced", "seed=161", "seed=159"),
                ("burst", "scanned=48 tie=48", "scanned=96 tie=96"),
                ("burst", "unknown=112", "unknown=64"), ("burst", "invalidated=48", "invalidated=0"),
                ("early", "available=96", "available=128"), ("early", "min_file=2", "min_file=1"),
                ("early", "slots=8,26,", "slots=26,8,"), ("paced", "slots=8194,", "slots=8192,"),
                ("burst", "slots=8259,", "slots=8194,"),
                ("early", "pageout=0xffffffff", "pageout=0x7fffffff"),
                ("paced", "reclaimed=0xffffffff", "reclaimed=0x00000000"),
                ("burst", "code=-125", "code=0"), ("burst", "timeout_cancel", "charge"),
                ("burst", "pending=0", "pending=32"), ("burst", "withdrawn=0", "withdrawn=32"),
                ("burst", "canceled=2", "canceled=0"), ("burst", "confirmed=64", "confirmed=128"),
                ("early", "drain_runs=2", "drain_runs=1"),
                ("paced", "drain_confirmed=64", "drain_confirmed=32"),
                ("early", "empty_wakeups=1", "empty_wakeups=18446744073709551616")):
            with self.subTest(mode=mode, old=old):
                lines, *args = fixture(mode)
                bad = [s.replace(old, new) for s in lines]
                self.assertNotEqual(lines, bad)
                with self.assertRaises(ValueError):
                    verify_wave_daemon(bad, *args)

    def test_consistent_but_wrong_nomination(self):
        # Edit SAMPLE, ARMED and all receipts together. A check comparing
        # those rows alone would accept the same mask in a different order.
        for mode, offset, order in (("early", 0, SECOND_ANON),
                                    ("paced", SLOT, SECOND_FILE),
                                    ("burst", SLOT, BURST_FILE)):
            lines, *args = fixture(mode)
            old = csv(offset+i for i in order)
            new = csv(offset+i for i in reversed(order))
            bad = [s.replace(old, new) for s in lines]
            self.assertEqual(sum(s != t for s, t in zip(lines, bad)), 3 if offset else 4)
            with self.assertRaises(ValueError):
                verify_wave_daemon(bad, *args)

    def test_invalid_external_evidence(self):
        lines, _, _, native = fixture("burst")
        for mode, cold, lost in (("burst", 0, 0), ("early", 0, native), ("burst", 1, native),
                                 ("burst", 0, -1), ("burst", 0, native | (1 << 256)),
                                 ("burst", 0, native ^ 3), ("burst", 0, native ^ (1 << 67) ^ 2),
                                 ("burst", 0, (1 << 48)-1)):
            with self.assertRaises(ValueError):
                verify_wave_daemon(lines, mode, cold, lost)
        normal, *_ = fixture()
        for mode, cold, lost in (("fake", 0, 0), ("paced", False, 0), ("paced", 0, False),
                                 ("paced", 0, 1), ("early", 0, 0)):
            with self.assertRaises(ValueError):
                verify_wave_daemon(normal, mode, cold, lost)


if __name__ == "__main__":
    main()
