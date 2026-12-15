# SPDX-License-Identifier: GPL-2.0
"""Synthetic short-pool controls. No guest artifacts are required."""
from unittest import TestCase, main

from check_access import SLOT, csv, draw
from check_regular_short import matrix, native_regions, pair, verify_short
from test_charge_decision import CLAIM, PATH, RING, stack
from test_regular_series import fixture as first_update


def fixture(cold=0, trim=False):
    # Keep the first two waves of the synthetic successful first handoff.
    serial, trace, *_ = first_update("series", cold, 15)
    mode = "trim" if trim else "short"
    lines = [x.replace("mode=series", "mode=" + mode).replace("regular-series", "regular-" + mode)
             for x in serial]
    lines[5] += " again_ns=1300010000 more=13 more_touches=35"
    if not trim:
        lines[5] = lines[5].replace("after=384", "after=350")
        lines[6] = lines[6].replace("=128", "=162")
    ready = next(i for i, s in enumerate(lines) if s.startswith("READY "))
    lines[ready] += " replace_rounds=2" + (" trim_last=1" if trim else "")
    third = next(i for i, s in enumerate(lines) if s.startswith("DONE ") and "run_index=2" in s)
    mask = int(lines[2].split("mask=")[1], 16)
    if trim:
        pool = [i + SLOT for i in range(256*cold + 144, 256*cold + 256) if not (mask >> i & 1)]
        draw1 = draw(pool, 22, 32)
        draw2 = [s for s in pool if s not in draw1]
        update = "rc=0 adopted=1 slots=" + csv(draw1 + draw2)
        lines[-2] = lines[-2].replace("confirmed=128", "confirmed=127") + " trimmed=1"
    else:
        update = "rc=-61 adopted=0 slots=-"
        lines[-2] = lines[-2].replace("confirmed=128 rejected=0", "confirmed=117 rejected=11")
    lines.insert(third, f"HANDOFF seq=3 cold=63 pool=63 seed=22 {update} index=2 batches=4")
    dump = [x.replace("mode=series", "mode=" + mode) for x in trace]
    k = next(i for i, s in enumerate(dump) if "step=burst" in s)
    dump = dump[:k] + [f"UP_SERIES mode={mode} cold={cold} step=again tid=72",
                       RING + "7 tid=78 cgid=80 op=130 seq=3 rc=0 index=2 batches=4", dump[k]]
    if trim:
        dump.insert(-1, RING + "8 tid=78 cgid=80 op=132 seq=3 rc=0 index=2 batches=4")
        batches = (("00000000", "ffffffff", 32), ("00000000", "7fffffff", 31))
    else:
        batches = (("08204008", "f7dfbff7", 28), ("050c2011", "faf3dfee", 25))
    for i, (hot, freed, count) in enumerate(batches):
        idx = third + i + 1
        slots = lines[idx].split(" slots=")[1].split()[0]
        size = 31 if trim and i else 32
        if trim:
            new = csv(draw2 if i else draw1)
            lines[idx] = lines[idx].replace(slots, new).replace("count=32", f"count={size}")
            slots = new
        for j, slot in enumerate(map(int, slots.split(","))):
            if int(freed, 16) >> j & 1:
                mask |= 1 << (slot - SLOT)
        lines[idx] = (lines[idx].replace("0xffffffff", "0x" + freed)
                      .replace("recent=0x00000000", "recent=0x" + hot)
                      .replace("confirmed=32 rejected=0", f"confirmed={count} rejected={size-count}"))
        dump.extend([PATH + f"ub_ring_reclaim sample={3+i} route=claim bg=0 anon=0 seq=3 "
                     f"index={2+i} run=4 count={size} rc=0 scanned={count} isolated={freed} "
                     f"recent={hot} sent=00000000 freed={freed} budget=0",
                     PATH + f"shrink_lruvec sample={3+i} route=direct prior={0 if trim else 28*i} "
                     f"goal=32 freed={count} satisfied={1-i if trim else i}"])
        if trim and not i:
            lines[3] = lines[3][:-128] + f"{mask:0128x}"
            dump.extend(trace[k+3:k+7])
    if not trim:
        lines[3] = lines[3].split("missing=")[0] + f"missing=117 mask={mask:0128x}"
    native = ((1 << (1 if trim else 45)) - 1) << (256 * (1-cold))
    lines[4] = lines[4].split("missing=")[0] + f"missing={128 if trim else 162} mask={mask | native:0128x}"
    charges = [(4, 32, 1)] if trim else [(3, 53, 0), (4, 45, 45)]
    for n, total, stock in charges:
        if n == 4:
            for step, prior in enumerate((31, 31) if trim else (0, 2, 15), 1):
                dump.append(PATH + f"ub_ring_reclaim sample={step} route=miss gate=empty take=0")
                if step == 1:
                    dump.extend(stack(CLAIM))
                dump.append(PATH + f"shrink_lruvec sample={4+step} route=direct prior={prior} "
                            "goal=32 freed=0 satisfied=0")
        dump.extend([PATH + f"try_to_free_mem_cgroup_pages sample={n} route=charge request=1 "
                     f"goal=32 returned={total}",
                     f"vmscan: UP_CHARGE inactive sample={n} tid=72 cgid=80 scan={stock} "
                     f"steal={stock} reclaimed={total} returned={total}",
                     f"UP_CHARGE branch sample={n} prev=0 tid=72 cgid=80 pages=1 returned={total} "
                     f"margin={total} action=margin",
                     f"UP_CHARGE end sample={n} tid=72 cgid=80 result=charged"])
    return lines, dump, cold


class ShortTest(TestCase):
    def test_native_regions(self):
        for cold in (0, 1):
            base = cold * 256
            confirmed = (1 << base) | (1 << (base+128)) | (1 << (base+144))
            residual = (1 << (256-base)) | (1 << (511-base))
            residual |= sum(1 << (base+i) for i in (127, 129, 143, 145, 180, 255))
            self.assertEqual(native_regions(cold, confirmed | residual, confirmed), (2, 1, 2, 3))
            for invalid in (residual, confirmed | (1 << 512)):
                with self.assertRaises(ValueError):
                    native_regions(cold, invalid, confirmed)

    def test_shortage(self):
        runs = []
        for cold in (0, 1):
            masks, misses, outcomes, _, _, native = verify_short(*fixture(cold))
            self.assertEqual((misses, native), (3, 45))
            self.assertEqual(outcomes, ["stock", "stock", "charged", "charged"])
            self.assertEqual([m.bit_count() for m in masks], [32, 64, 117])
            runs.append((cold, "build", cold, masks, "short"))
        pair(*runs)
        for item in ((0, "build", 1, masks), (1, "other", 1, masks), (1, "build", 0, masks),
                     (1, "build", 1, runs[0][3])):
            with self.assertRaises(ValueError):
                pair(runs[0], (*item, "short"))

    def test_trim(self):
        cases = []
        for cold in (0, 1):
            masks = verify_short(*fixture(cold))[0]
            cases.append((cold, "build", 2*cold, masks, "short"))
            masks, misses, _, _, _, native = verify_short(*fixture(cold, True), "trim")
            self.assertEqual([m.bit_count() for m in masks], [32, 64, 96, 127])
            self.assertEqual((misses, native), (2, 1))
            cases.append((cold, "build", 2*cold+1, masks, "trim"))
        matrix(cases)
        for bad in (cases[::-1], cases[1:] + cases[:1], cases[:2] * 2):
            with self.assertRaises(ValueError):
                matrix(bad)
        for col, value in ((1, "other"), (2, 0), (3, cases[0][3]), (4, "short")):
            bad = cases.copy()
            bad[1] = tuple(value if i == col else v for i, v in enumerate(bad[1]))
            with self.assertRaises(ValueError):
                matrix(bad)

    def test_trim_mismatch(self):
        lines, dump, cold = fixture(0, True)
        for a, b in (("op=132", "op=131"), ("count=31 rc=0", "count=32 rc=0"),
                     ("scanned=31", "scanned=32"), ("prior=31", "prior=30"),
                     ("freed=31 satisfied=0", "freed=31 satisfied=1"),
                     ("scan=1 steal=1", "scan=0 steal=0"), ("isolated=7fffffff", "isolated=ffffffff")):
            with self.subTest(a=a), self.assertRaises(ValueError):
                verify_short(lines, [x.replace(a, b) for x in dump], cold, "trim")
        last = next(x for x in lines if "count=31 slots=" in x)
        slots = last.split("slots=")[1].split()[0]
        for a, b in ((" trim_last=1", ""), (" trimmed=1", ""), ("confirmed=127", "confirmed=128"),
                     ("count=31 slots=", "count=32 slots="), ("seed=22 rc=0", "seed=22 rc=-61"),
                     (slots, ",".join(reversed(slots.split(","))))):
            with self.subTest(a=a), self.assertRaises(ValueError):
                verify_short([x.replace(a, b) for x in lines], dump, cold, "trim")

    def test_kernel(self):
        lines, dump, cold = fixture()
        for a, b in (("rc=0 index=2", "rc=0 index=1"), ("op=130 seq=3", "op=131 seq=3"),
                     ("scanned=28", "scanned=32"), ("recent=050c2011", "recent=050c2012"),
                     ("prior=28", "prior=27"), ("freed=28 satisfied=0", "freed=28 satisfied=1"),
                     ("returned=53", "returned=25"), ("prev=0", "prev=1"), ("margin=53", "margin=0"),
                     ("scan=45", "scan=44"), ("steal=45", "steal=46"), ("returned=45", "returned=44"),
                     ("sample=5 route=direct prior=0", "sample=5 route=direct prior=1"),
                     ("prior=15", "prior=1"), ("prior=2 goal", "prior=32 goal"),
                     ("gate=empty", "gate=busy"), ("action=margin", "action=retry"),
                     ("cgid=80 scan=45", "cgid=81 scan=45"), ("tid=72 cgid=80 result", "tid=78 cgid=80 result")):
            bad = [s.replace(a, b) for s in dump]
            with self.subTest(a=a), self.assertRaises(ValueError):
                verify_short(lines, bad, cold)
        k = next(i for i, row in enumerate(dump) if "step=burst" in row)
        extra = RING + "8 tid=78 cgid=80 op=131 seq=3 rc=0 index=2 batches=4"
        for bad in (dump[:k] + [extra] + dump[k:], dump + stack(CLAIM), dump + dump[-1:]):
            with self.assertRaises(ValueError):
                verify_short(lines, bad, cold)

    def test_serial(self):
        lines, dump, cold = fixture(1)
        for a, b in (("seed=15", "seed=16"), ("seed=22", "seed=21"), ("pool=63", "pool=64"),
                     ("rc=-61", "rc=-116"), ("adopted=0", "adopted=1"), ("more=13", "more=16"),
                     ("rounds=2", "rounds=1"), ("again_ns=1300010000", "again_ns=1199999999"),
                     ("after=350", "after=384"), ("missing=117", "missing=128"),
                     ("more_touches=35", "more_touches=34"), ("rejected=11", "rejected=0"),
                     ("recent=0x08204008", "recent=0x08204010"), ("confirmed=25", "confirmed=32"),
                     ("pgscan_direct=162", "pgscan_direct=163"), ("pgsteal=162", "pgsteal=161")):
            with self.subTest(a=a), self.assertRaises(ValueError):
                verify_short([s.replace(a, b) for s in lines], dump, cold)
        # Replace one already reclaimed user slot with a new native loss.
        # The final count still matches but the earlier user mask is no longer present.
        user = int(lines[3].split("mask=")[1], 16)
        final = int(lines[4].split("mask=")[1], 16)
        lines[4] = lines[4][:-128] + f"{final ^ (user & -user) ^ (1 << 45):0128x}"
        with self.assertRaises(ValueError):
            verify_short(lines, dump, cold)

    def test_missing(self):
        lines, dump, cold = fixture()
        for i, row in enumerate(dump):
            if " ? " not in row:
                with self.subTest(kernel=i), self.assertRaises(ValueError):
                    verify_short(lines, dump[:i] + dump[i+1:], cold)
        for i in range(len(lines)):
            with self.subTest(serial=i), self.assertRaises(ValueError):
                verify_short(lines[:i] + lines[i+1:], dump, cold)


if __name__ == "__main__":
    main()
