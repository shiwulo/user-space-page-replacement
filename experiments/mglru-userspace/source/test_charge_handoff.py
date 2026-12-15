# SPDX-License-Identifier: GPL-2.0
"""Offline ARM handoff proofs, including the two losing REPLACE states."""
from contextlib import redirect_stdout
from io import StringIO
from unittest import TestCase, main

from check_access import SLOT, csv, draw
from check_charge_handoff import handoff_matrix, verify_case
from check_regular_live import pressure_ledger
from test_charge_decision import ARM, CLAIM, DIRECT, FAULT, PATH, RETURN, RING, stack


def fixture(mode, cold=0, seed=71, race=-2):
    first = SLOT + cold * 128
    old = draw(range(first, first + 128), seed, 32)
    new = [] if mode == "hot" else draw(range(first + 64, first + 128), seed + 1, 32)
    selected = new if mode == "replace" else old
    pool = 64 if new else 0
    rc = {"replace": 0, "race": race, "hot": -61}[mode]
    freed = sum(1 << i for i, slot in enumerate(selected) if slot in range(first + 64, first + 128)
                and mode != "hot")
    recent = 0xffffffff ^ freed
    count = freed.bit_count()
    scan, steal = (32, 32) if mode == "replace" else (51, 43)
    samples, lines = [], []
    for n, young in enumerate((256, 128, 128), 1):
        samples.append(f"ACCESS_SAMPLE source=pte epoch={n} young={young} unknown=0 "
                       f"fresh={256 if n == 1 else 0} available={256-young} missed=0 "
                       "gap=0 overflows=0 refaults=0")
        picks = f"32 slots={csv(old)} upm=ok" if n == 3 else "0 slots=- upm=warmup"
        lines.append(f"SAMPLE status=ok errno=0 sample={n} epoch={n} nid=0 full={int(n == 1)} "
                     f"anon_pages=0 file_pages=256 anon_present=0 file_present=256 young={young} "
                     f"invalidated=0 tracked=256 gap=0 aged=0 max_seq=3 min_anon=0 min_file=0 "
                     f"nr_gens=4 picks={picks}")
    samples.extend([f"ACCESS_TIE source=pte epoch=3 seed={seed} type=1 generation=0 scanned=128 "
                    "tie=128 drawn=32 nominated=32 budget=32",
                    "READY status=ok window=4 ring_fd=3 interval_ms=250 hold_ms=3000 "
                    "swappiness=0 batch=32 slots=16384 replace_ms=500"])
    lines = samples + lines + [
        f"ARMED status=ok errno=0 epoch=3 count=32 slots={csv(old)} hold_ms=3000",
        f"HANDOFF seq=3 cold={pool} pool={pool} seed={seed+1} rc={rc} adopted={int(not rc)} "
        f"slots={csv(new) or '-'}",
        f"DONE status=ok code=0 epoch=3 count=32 slots={csv(selected)} isolated=0x{freed:08x} "
        f"pageout=0x00000000 reclaimed=0x{freed:08x} recent=0x{recent:08x} confirmed={count} "
        f"rejected={32-count} reason=charge",
        f"EXIT status=ok reason=max_dones samples=3 armed=1 dones=1 canceled=0 confirmed={count} "
        f"rejected={32-count} resets=0 resyncs=0 empty_wakeups=0",
    ]

    def ring(n, op, result=0):
        return RING + f"{n} tid=78 cgid=80 op={op} seq={min(n, 3)} rc={result}"

    dump = ["Kernel command line: upager_charge_trace=1 upager_reclaim_trace=1",
            "vmscan: UP_PATH enabled=1 limit=16", *(ring(n, 115) for n in (1, 2, 3)),
            PATH + "ub_ring_ioctl sample=1 route=arm op=118 posted=1 rc=0", *stack(ARM),
            ring(4, 118), f"UP_DECISION mode={mode} cold={cold} cgid=80 tid=72", ring(5, 128)]
    if rc in (0, -16):
        dump.append(ring(6, 129, rc))
    dump.extend([PATH + "ub_ring_reclaim sample=1 route=claim bg=0 anon=0 seq=3 index=0 run=0 "
                 f"count=32 rc=0 scanned={count} isolated={freed:08x} recent={recent:08x} "
                 f"sent=00000000 freed={freed:08x} budget=0", *stack(CLAIM),
                 PATH + "shrink_lruvec sample=1 route=direct prior=0 goal=32 "
                 f"freed={count} satisfied={int(not rc)}", *stack(DIRECT)])
    if rc:
        dump.extend([PATH + "ub_ring_reclaim sample=1 route=miss gate=empty take=0", *stack(CLAIM),
                     PATH + f"shrink_lruvec sample=2 route=direct prior={count} goal=32 freed=0 "
                     "satisfied=0"])
    dump.extend([PATH + "try_to_free_mem_cgroup_pages sample=1 route=charge request=1 "
                 f"goal=32 returned={steal}", *stack(RETURN),
                 f"vmscan: UP_CHARGE inactive sample=1 tid=72 cgid=80 scan={scan-count} "
                 f"steal={steal-count} reclaimed={steal} returned={steal}",
                 f"UP_CHARGE branch sample=1 prev=0 tid=72 cgid=80 pages=1 returned={steal} "
                 "margin=7 action=margin", *stack("upager_charge_branch " + FAULT),
                 "UP_CHARGE end sample=1 tid=72 cgid=80 result=charged"])
    if rc == -2:
        dump.append(ring(6, 129, rc))
    return lines, dump, mode, cold, seed, 80, scan, steal


class Handoff(TestCase):
    def test_cases(self):
        for mode, race in (("replace", 0), ("race", -2), ("race", -16), ("hot", -61)):
            for cold, seed in ((0, 71), (1, 11221)):
                data = fixture(mode, cold, seed, race)
                detail, user = verify_case(*data)
                self.assertEqual(detail["handoff_rc"], race)
                self.assertEqual(detail["native_scan"] + user.bit_count(), data[-2])
                self.assertEqual(detail["native_steal"] + user.bit_count(), data[-1])
                self.assertEqual(detail["misses"], int(bool(race)))
                self.assertFalse(user & ~(((1 << 64) - 1) << (64 + cold * 128)))

    def test_wrong_owner_and_order(self):
        for rc in (-2, -16):
            lines, dump, *args = fixture("race", race=rc)
            op = next(x for x in dump if "op=129" in x)
            rest = [x for x in dump if x != op]
            before = next(i for i, x in enumerate(rest) if "route=claim" in x)
            bad = before if rc == -2 else len(rest)
            for records in (rest, dump + [op], rest[:bad] + [op] + rest[bad:],
                            [x.replace(f"rc={rc}", f"rc={-18-rc}") for x in dump]):
                with self.assertRaises(ValueError):
                    verify_case(lines, records, *args)
        for mode in ("hot", "race", "replace"):
            lines, dump, *args = fixture(mode)
            for i in range(len(lines)):
                with self.assertRaises(ValueError):
                    verify_case(lines[:i] + lines[i+1:], dump, *args)
            for i, row in enumerate(dump):
                if " ? " not in row:
                    with self.subTest(mode=mode, i=i), self.assertRaises(ValueError):
                        verify_case(lines, dump[:i] + dump[i+1:], *args)

    def test_ticket_and_accounting(self):
        for mode in ("race", "replace", "hot"):
            lines, dump, *args = fixture(mode)
            for a, b in (("replace_ms=500", "replace_ms=600"), ("hold_ms=3000", "hold_ms=0"),
                         ("seed=72", "seed=71"), ("armed=1", "armed=2"), ("adopted=", "adopted=9"),
                         ("slots=", "slots=0,"), ("HANDOFF seq=3", "HANDOFF seq=4"),
                         ("recent=0x", "recent=0x1"), ("pool=", "pool=99")):
                with self.subTest(mode=mode, a=a), self.assertRaises(ValueError):
                    verify_case([x.replace(a, b) for x in lines], dump, *args)
            for a, b in (("op=128", "op=119"), ("seq=3", "seq=4"), ("op=128 seq=3 rc=0",
                         "op=128 seq=3 rc=-2"), ("tid=72", "tid=78"), ("PID: 78", "PID: 72"),
                         ("scanned=", "scanned=9"), ("scan=", "scan=9"), ("steal=", "steal=9"),
                         ("margin=7", "margin=0"), ("action=margin", "action=progress")):
                with self.subTest(mode=mode, a=a), self.assertRaises(ValueError):
                    verify_case(lines, [x.replace(a, b) for x in dump], *args)

    def test_no_ticket_substitution(self):
        for mode in ("replace", "race"):
            lines, dump, *args = fixture(mode)
            old = lines[-4].split(" slots=")[1].split()[0]
            proposed = lines[-3].split(" slots=")[1]
            self.assertNotEqual(old, proposed)
            used, other = (proposed, old) if mode == "replace" else (old, proposed)
            for i, before, after in ((-3, proposed, old), (-2, used, other),
                                     (-3, proposed, csv(reversed(proposed.split(",")))),
                                     (-4, old, proposed)):
                bad = lines.copy()
                bad[i] = bad[i].replace(before, after)
                with self.subTest(mode=mode, i=i), self.assertRaises(ValueError):
                    verify_case(bad, dump, *args)
        lines, dump, *args = fixture("hot")
        peek = next(i for i, x in enumerate(dump) if "op=128" in x)
        dump.insert(peek + 1, RING + "6 tid=78 cgid=80 op=129 seq=3 rc=-61")
        with self.assertRaises(ValueError):
            verify_case(lines, dump, *args)

    def test_stat_visibility(self):
        base = ("REGULAR_LIVE_MEMCG current=4096 limit=69632 setup_max=0 setup_steal=0 "
                "max=1 oom=0 oom_kill=0 pgscan=52 pgsteal=41 pgscan_direct=52 pgsteal_direct=41")
        for suffix in ("", " first_direct=41 reads=1", " first_direct=0 reads=2",
                       " first_direct=36 reads=301"):
            self.assertEqual(pressure_ledger(base + suffix, 37), (1, 52, 41, suffix))
        for suffix in (" first_direct=41", " reads=1", " first_direct=42 reads=1",
                       " first_direct=41 reads=2", " first_direct=37 reads=2",
                       " first_direct=5 reads=1", " first_direct=5 reads=0",
                       " first_direct=0 reads=302"):
            with self.subTest(suffix=suffix), self.assertRaises(ValueError):
                pressure_ledger(base + suffix, 37)
        with self.assertRaises(ValueError):
            pressure_ledger(base.replace("direct=41", "direct=30") + " first_direct=0 reads=3", 37)
        with self.assertRaises(ValueError):
            pressure_ledger(base, 37, require_readback=True)

    def test_matrix(self):
        cases = []
        for i, name in enumerate(("replace0", "race0", "hot0", "replace1", "race1", "hot1",
                                  "replace0", "replace0")):
            build = ("init", "kernel", "busybox", "fixture",
                     "delay" if name.startswith("race") else "normal", "pages")
            cases.append(("regular-" + name, build, i, int(i == 7), (7 + int(i == 7)) <<
                          (128 if name.endswith("1") else 0)))
        with redirect_stdout(StringIO()):
            handoff_matrix(cases)
            handoff_matrix(cases[:6])
        for i, col, value in ((0, 0, "regular-hot0"), (1, 1, cases[0][1]), (5, 2, 4),
                              (3, 4, 7), (6, 4, 8), (7, 3, 0), (7, 4, 7)):
            bad = list(cases)
            row = list(bad[i])
            row[col] = value
            bad[i] = tuple(row)
            with self.assertRaises(ValueError):
                handoff_matrix(bad)


if __name__ == "__main__":
    main()
