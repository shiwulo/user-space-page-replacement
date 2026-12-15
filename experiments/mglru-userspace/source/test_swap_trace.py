# SPDX-License-Identifier: GPL-2.0
"""Negative controls for separating asynchronous writes from direct reclaim."""
from unittest import TestCase, main

from check_swap_trace import verify_pair_trace, verify_trace
from test_charge_decision import ARM, CLAIM, DIRECT, FAULT, PATH, RETURN, RING, stack


def fixture(mode="late", cold=0, misses=2):
    def owner(frames):
        return [x.replace("regular-live", "swap-choice") for x in stack(frames)]

    def ring(n, op, seq=4):
        return RING + f"{n} tid=78 cgid=80 op={op} seq={seq} rc=0"

    op = 120 if mode == "single" else 135
    n, sent, recent = (32, "ffffffff", "00000000") if mode in ("late", "idle") else (
        31, "7fffffff", "80000000")
    rows = ["Kernel command line: upager_charge_trace=1 upager_reclaim_trace=1",
            "vmscan: UP_PATH enabled=1 limit=16",
            *(ring(i, 115, i) for i in range(1, 5)),
            PATH + f"ub_ring_ioctl sample=1 route=arm op={op} posted=1 rc=0",
            *stack(ARM), ring(5, op), f"UP_CHOICE mode={mode} cold={cold} cgid=80 tid=72"]
    if mode != "single":
        a, b = (229, 128) if cold else (101, 0)
        rows += [f"vmscan: UP_CHARGE spare seq=4 index=0 primary={a} spare={b} "
                 f"used={int(mode in ('late', 'both'))}", *owner(CLAIM)]
    rows += [PATH + "ub_ring_reclaim sample=1 route=claim bg=0 anon=1 seq=4 index=0 run=0 "
             f"count=32 rc=0 scanned={n} isolated={sent} recent={recent} sent={sent} "
             "freed=00000000 budget=0", *owner(CLAIM),
             PATH + "shrink_lruvec sample=1 route=direct prior=0 goal=32 freed=0 satisfied=0",
             *owner(DIRECT)]
    for i in range(1, misses + 1):
        rows += [PATH + f"ub_ring_reclaim sample={i} route=miss gate=empty take=0"]
        if i == 1:
            rows += owner(CLAIM)
        rows += [PATH + f"shrink_lruvec sample={i+1} route=direct prior={i} goal=32 freed=0 satisfied=0"]
    rows += [PATH + "try_to_free_mem_cgroup_pages sample=1 route=charge request=1 goal=32 returned=40",
             *owner(RETURN),
             "vmscan: UP_CHARGE inactive sample=1 tid=72 cgid=80 scan=89 steal=40 reclaimed=40 returned=40",
             "UP_CHARGE branch sample=1 prev=0 tid=72 cgid=80 pages=1 returned=40 margin=40 action=margin",
             *owner("upager_charge_branch " + FAULT),
             "UP_CHARGE end sample=1 tid=72 cgid=80 result=stock",
             PATH + f"ub_ring_enter sample=1 route=drain seq=4 count={n} rc=0 "
             f"isolated={sent} freed={sent}", *stack(ARM), ring(6, 122)]
    return rows


def pair_fixture(mode="rescue", cold=1):
    files = 0 if mode == "base" else 16 if mode == "half" else 32
    recent = mode in ("touch", "dual")
    freed = files - recent
    native = 32 - freed
    rows = fixture("late", cold, int(native != 0))
    if files:
        rows = [s.replace("op=135", "op=136").replace("posted=1", "posted=2") for s in rows]
        i = next(i for i, row in enumerate(rows) if "route=direct" in row)
        pair = [PATH + "ub_ring_reclaim sample=1 route=pair seq=4 need=32 anon_freed=0 "
                f"offered={files} prefix={files} rc=0",
                *(x.replace("regular-live", "swap-choice") for x in stack(CLAIM))]
        if mode in ("rescue", "idlefile", "dual"):
            base = 8320 if cold else 8192
            pair.append(f"vmscan: UP_CHARGE spare seq=4 index=0 primary={base+112} "
                        f"spare={base+1} used={int(mode != 'idlefile')}")
        mask = (1 << freed) - 1
        hot = 0x80000000 if recent else 0
        pair.append(PATH + "ub_ring_reclaim sample=2 route=claim bg=0 anon=0 seq=4 index=0 run=0 "
                    f"count={files} rc=0 scanned={freed} isolated={mask:08x} recent={hot:08x} "
                    f"sent=00000000 freed={mask:08x} budget=0")
        rows[i] = PATH + f"shrink_lruvec sample=1 route=direct prior=0 goal=32 freed={freed} " + \
            f"satisfied={int(not native)}"
        rows[i:i] = pair
    return [s.replace("mode=late", "mode="+mode).replace("prior=1 ", f"prior={freed} ")
            .replace("scan=89 steal=40 reclaimed=40", f"scan={native} steal={native} reclaimed=32")
            .replace("returned=40", "returned=32") for s in rows]


class PairedTrace(TestCase):
    def test_conditional_files(self):
        for cold in (0, 1):
            for mode, n in (("base", 32), ("half", 16), ("touch", 1), ("dual", 1),
                            ("full", 0), ("idlefile", 0), ("rescue", 0)):
                rows = pair_fixture(mode, cold)
                self.assertEqual(verify_pair_trace(rows, mode, cold, 80), (n, n, 32))
                with self.assertRaises(ValueError):
                    verify_trace(rows, mode, cold, 80)

    def test_wrong_credit_or_order(self):
        rows = pair_fixture()
        for a, b in (("posted=2", "posted=1"), ("op=136", "op=135"),
                     ("need=32", "need=33"), ("anon_freed=0", "anon_freed=32"),
                     ("prefix=32", "prefix=31"), ("primary=8432", "primary=8433"),
                     ("spare=8321 used=1", "spare=8321 used=0"),
                     ("sample=2 route=claim", "sample=1 route=claim"),
                     ("sent=00000000", "sent=ffffffff"), ("satisfied=1", "satisfied=0"),
                     ("scan=0 steal=0", "scan=32 steal=32"), ("returned=32", "returned=64")):
            i = next(i for i, row in enumerate(rows) if a in row)
            with self.subTest(field=a), self.assertRaises(ValueError):
                verify_pair_trace(rows[:i] + [rows[i].replace(a, b)] + rows[i+1:], "rescue", 1, 80)

    def test_missing_pair_stack(self):
        rows = pair_fixture()
        i = next(i for i, row in enumerate(rows) if "route=pair" in row)
        with self.assertRaises(ValueError):
            verify_pair_trace(rows[:i+1] + rows[i+1+len(stack(CLAIM)):], "rescue", 1, 80)


class SwapTrace(TestCase):
    def test_claim_and_drain(self):
        for cold in (0, 1):
            for mode in ("single", "idle", "late", "both"):
                self.assertEqual(verify_trace(fixture(mode, cold), mode, cold, 80), (89, 40, 40))

    def test_saturated(self):
        with self.assertRaises(ValueError):
            verify_trace(fixture(misses=15), "late", 0, 80)

    def test_corrupt_trace(self):
        rows = fixture()
        for a, b in (("op=135", "op=120"), ("cgid=80", "cgid=81"), ("primary=101", "primary=100"),
                     ("spare=0", "spare=32768"), ("used=1", "used=0"), ("anon=1", "anon=0"),
                     ("sent=ffffffff", "sent=7fffffff"), ("freed=00000000", "freed=ffffffff"),
                     ("prior=2", "prior=0"), ("satisfied=0", "satisfied=1"), ("scan=89", "scan=39"),
                     ("steal=40", "steal=72"), ("returned=40", "returned=72"),
                     ("action=margin", "action=retry"), ("result=stock", "result=oom"),
                     ("drain seq=4", "drain seq=3"), ("op=122", "op=115"),
                     ("route=drain", "route=claim"), ("Comm: swap-choice", "Comm: regular-live")):
            i = next(i for i, row in enumerate(rows) if a in row)
            with self.subTest(field=a), self.assertRaises(ValueError):
                verify_trace(rows[:i] + [rows[i].replace(a, b)] + rows[i+1:], "late", 0, 80)

    def test_missing_or_extra_record(self):
        rows = fixture()
        for i, row in enumerate(rows):
            if row.strip().startswith("? "):
                continue
            with self.subTest(i=i), self.assertRaises(ValueError):
                verify_trace(rows[:i] + rows[i+1:], "late", 0, 80)
        with self.assertRaises(ValueError):
            verify_trace(rows + rows[-1:], "late", 0, 80)


if __name__ == "__main__":
    main()
