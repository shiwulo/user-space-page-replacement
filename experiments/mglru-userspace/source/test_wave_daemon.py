# SPDX-License-Identifier: GPL-2.0
"""Daemon transcript controls with fixed draws, independent of the replay."""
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
THIRD_ANON = (107, 123, 82, 100, 30, 45, 79, 11, 2, 93, 70, 33, 112, 15, 63, 25,
              10, 36, 38, 22, 68, 65, 28, 127, 106, 55, 102, 115, 78, 76, 53, 72)
THIRD_FILE = (99, 34, 98, 116, 107, 32, 87, 60, 85, 8, 37, 94, 44, 91, 70, 110,
              62, 67, 66, 12, 106, 59, 3, 86, 40, 78, 19, 119, 14, 47, 57, 77)
FOURTH_ANON = (1, 6, 13, 16, 21, 27, 29, 32, 34, 37, 39, 41, 42, 46, 48, 49,
               58, 73, 80, 84, 86, 90, 91, 97, 99, 109, 110, 111, 119, 120, 124, 126)
FOURTH_FILE = (15, 16, 23, 24, 30, 35, 36, 39, 42, 45, 46, 49, 50, 53, 55, 72,
               74, 75, 83, 89, 95, 96, 101, 105, 109, 113, 114, 118, 120, 122, 123, 124)


def fixture(mode="paced", cold=0):
    burst = mode == "burst"
    four = mode in ("four", "steady")
    # The two burst controls lose 48 extra pages, all cold or all hot.
    native = (0x15ee6fdbdf7bfd5ce, 0xffffffffffff)[cold] if burst else 0
    avail = 48 if burst and not cold else 96
    young = 208 if burst and cold else 256
    base = 128*cold
    pairs = [(PRIMARY, FIRST_FILE), (SECOND_ANON, BURST_FILE if avail == 48 else SECOND_FILE)]
    if four:
        pairs += [(THIRD_ANON, THIRD_FILE), (FOURTH_ANON, FOURTH_FILE)]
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
        "drawn=32 nominated=32 budget=32"])
    if four:
        for epoch, seed, unknown, left, drawn in ((6, 163, 128, 64, 32), (7, 165, 192, 32, 0)):
            lines.append(f"ACCESS_SAMPLE source=pte epoch={epoch} young=256 unknown={unknown} "
                         f"fresh=0 available={left} missed=0 gap=0 overflows=0 refaults=0")
            for kind in (0, 1):
                lines.append(f"ACCESS_TIE source=pte epoch={epoch} seed={seed+kind} type={kind} "
                             f"generation=2 scanned={left} tie={64 if drawn else 0} drawn={drawn} "
                             "nominated=32 budget=32")
    delay = 25 if mode in ("early", "four") else 300
    lines.append("READY status=ok window=4 ring_fd=3 interval_ms=250 hold_ms=3000 swappiness=201 "
                 f"batch=32 slots=16384 mode=anon drain=1 drain_ms={delay} swap_file=32")
    lines.extend(s for s in initial if s.startswith("SAMPLE ") and "picks=0 " in s)
    good = ("isolated=0xffffffff pageout=0xffffffff reclaimed=0x00000000 recent=0x00000000 "
            "confirmed=0 rejected=0 reason=charge pending=32 pageout_unreclaimed=32")
    freed = "isolated=0xffffffff pageout=0x00000000 reclaimed=0xffffffff recent=0x00000000"
    canceled = ("isolated=0x00000000 pageout=0x00000000 reclaimed=0x00000000 recent=0x00000000 "
                "confirmed=0 rejected=32 reason=timeout_cancel")
    samples = (
        "anon_present=256 file_present=256 young=256 invalidated=0 tracked=512 gap=0 "
        "aged=1 max_seq=4 min_anon=2 min_file=1 nr_gens=3",
        f"anon_present=224 file_present={176 if burst else 224} young={young} "
        f"invalidated={48 if burst else 0} tracked={400 if burst else 448} gap=0 "
        "aged=1 max_seq=5 min_anon=2 min_file=2 nr_gens=4",
        "anon_present=192 file_present=192 young=256 invalidated=0 tracked=384 gap=0 "
        "aged=0 max_seq=5 min_anon=2 min_file=2 nr_gens=4",
        "anon_present=160 file_present=160 young=256 invalidated=0 tracked=320 gap=0 "
        "aged=0 max_seq=5 min_anon=4 min_file=4 nr_gens=2")
    for epoch, (anon_slots, file_slots) in enumerate(pairs, 4):
        anon = csv(base+i for i in anon_slots)
        files = csv(base+SLOT+i for i in file_slots)
        lines.append(f"SAMPLE status=ok errno=0 sample={epoch} epoch={epoch} nid=0 full=0 "
                     f"anon_pages=256 file_pages=256 {samples[epoch-4]} "
                     f"picks=64 slots={anon},{files} upm=ok")
        arm = f"ARMED status=ok errno=0 epoch={epoch} count=32 slots="
        lines.extend([arm + anon + " hold_ms=3000 run_index=0 run_count=2",
                      arm + files + " hold_ms=3000 run_index=1 run_count=2"])
        if burst and epoch == 5:
            cancel = "DONE status=canceled code=-125 epoch=5 count=32 slots="
            lines.extend([f"{cancel}{anon} {canceled} pending=0 pageout_unreclaimed=0 "
                          "run_index=0 run_count=2",
                          f"{cancel}{files} {canceled} run_index=1 run_count=2 withdrawn=0"])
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
    elif four:
        lines.append("EXIT status=ok reason=max_dones samples=7 armed=8 dones=8 canceled=0 "
                     "confirmed=256 rejected=0 resets=0 resyncs=0 empty_wakeups=3 "
                     "charge_confirmed=128 drain_runs=4 drain_confirmed=128 drain_unreclaimed=0")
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

    def test_four_cold_groups_per_type(self):
        orders = (PRIMARY, FIRST_FILE, SECOND_ANON, SECOND_FILE,
                  THIRD_ANON, THIRD_FILE, FOURTH_ANON, FOURTH_FILE)
        for cold in (0, 1):
            expected = tuple(sum(1 << (128*cold+i) for i in group) for group in orders)
            for mode in ("four", "steady"):
                masks = verify_wave_daemon(*fixture(mode, cold))
                self.assertEqual(masks, expected)
                for kind in (0, 1):
                    seen = 0
                    for mask in masks[kind::2]:
                        self.assertEqual(mask.bit_count(), 32)
                        self.assertFalse(seen & mask)
                        seen |= mask
                    self.assertEqual(seen, ((1 << 128)-1) << (128*cold))

    def test_no_skipped_extra_or_reordered_rows(self):
        for mode in ("burst", "paced", "four"):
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
                ("four", "seed=163", "seed=161"), ("steady", "seed=166", "seed=165"),
                ("steady", "scanned=64 tie=64", "scanned=64 tie=32"),
                ("four", "tie=0 drawn=0", "tie=32 drawn=32"),
                ("four", "drawn=0 nominated=32", "drawn=0 nominated=0"),
                ("steady", "unknown=192", "unknown=128"),
                ("four", "tracked=320", "tracked=384"),
                ("steady", "aged=0 max_seq=5", "aged=1 max_seq=6"),
                ("four", "min_anon=4 min_file=4", "min_anon=2 min_file=2"),
                ("four", "armed=8 dones=8", "armed=8 dones=6"),
                ("steady", "charge_confirmed=128", "charge_confirmed=256"),
                ("steady", "DRAIN status=ok code=0 epoch=7", "DRAIN status=ok code=0 epoch=6"),
                ("four", "drain_runs=4", "drain_runs=3"),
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
                                    ("four", 0, THIRD_ANON),
                                    ("four", SLOT, FOURTH_FILE),
                                    ("steady", 0, FOURTH_ANON),
                                    ("steady", SLOT, THIRD_FILE),
                                    ("burst", SLOT, BURST_FILE)):
            lines, *args = fixture(mode)
            old = csv(offset+i for i in order)
            new = csv(offset+i for i in reversed(order))
            bad = [s.replace(old, new) for s in lines]
            self.assertEqual(sum(s != t for s, t in zip(lines, bad)), 3 if offset else 4)
            with self.assertRaises(ValueError):
                verify_wave_daemon(bad, *args)

    def test_no_reuse_or_exchange_across_waves(self):
        lines, *args = fixture("steady")
        for offset, earlier, final in ((0, PRIMARY, FOURTH_ANON),
                                       (SLOT, THIRD_FILE, FOURTH_FILE)):
            old = csv(offset+i for i in final)
            for replacement in (earlier, (earlier[0], *final[1:])):
                bad = [s.replace(old, csv(offset+i for i in replacement)) for s in lines]
                with self.assertRaises(ValueError):
                    verify_wave_daemon(bad, *args)
            # Swapping complete waves leaves the final union of page masks intact.
            prev = csv(offset+i for i in earlier)
            bad = [s.replace(old, "@").replace(prev, old).replace("@", prev) for s in lines]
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
                                 ("paced", 0, 1), ("early", 0, 0), ("steady", 0, 0)):
            with self.assertRaises(ValueError):
                verify_wave_daemon(normal, mode, cold, lost)
        full, *_ = fixture("four")
        for mode, cold, lost in (("steady", 0, 0), ("early", 0, 0), ("four", 1, 0), ("four", 0, 1)):
            with self.assertRaises(ValueError):
                verify_wave_daemon(full, mode, cold, lost)


if __name__ == "__main__":
    main()
