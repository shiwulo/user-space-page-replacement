# SPDX-License-Identifier: GPL-2.0
"""Synthetic, offline tests of the resident worker transcript."""
import unittest

from check_resident_worker import verify_worker

BATCH = (1 << 32) - 1
MS = 1_000_000


def fixture(period=8000, seed=17, feed="disabled"):
    lines = [f"RESIDENT_START period_ms={period} seed={seed} feed={feed} "
             "origin_ns=2000000000 cgid=7 owner_pid=31 daemon_pid=32"]
    total = 0
    for phase, first in enumerate((0, 128, 0), 1):
        base = 2000 + (phase - 1) * period
        lines.append(f"RESIDENT_PHASE phase={phase} first={first} start_ns={(base + 2) * MS}")
        for win, offset in enumerate((3250, 3500), 1):
            lines.append(f"ACCESS_ALIAS phase={phase} window={win} first={first} "
                         "mapped=128 repeated=8 loads=524288 "
                         f"begin_ns={(base + offset + 1) * MS} end_ns={(base + offset + 4) * MS}")
        current = (768 + total) * 4096
        written = phase * 16 + 1
        total += written
        lines.append(f"RESIDENT_PRESSURE phase={phase} request_ns={(base + 4101) * MS} "
                     f"begin_ns={(base + 4102) * MS} end_ns={(base + 4105) * MS} "
                     f"written={written} cumulative={total} before=256 after=224 "
                     f"mask={BATCH << first:064x} post=256 anon=256 data_ok=1")
        lines.append(f"RESIDENT_MEMCG phase={phase} current={current} limit={current + 65536} "
                     "setup_max=0 setup_steal=0 max=1 oom=0 oom_kill=0 "
                     "pgscan=32 pgsteal=32 pgscan_direct=32 pgsteal_direct=32")
        lines.append(f"RESIDENT_DONE phase={phase} ticks={period // 50} "
                     f"end_ns={(base + period + 1) * MS}")
    lines.append(f"RESIDENT_END elapsed_ns={(3 * period + 12) * MS} daemon_rc=0")
    return lines


class WorkerTests(unittest.TestCase):
    def reject(self, lines):
        with self.assertRaises(ValueError):
            verify_worker(lines, 8000, 17, "disabled")

    def changes(self, cases):
        for index, old, new in cases:
            with self.subTest(index=index, field=old, replacement=new):
                rows = fixture()
                self.assertIn(old, rows[index])
                rows[index] = rows[index].replace(old, new, 1)
                self.reject(rows)

    def test_valid(self):
        for config in [(8000, 17, "disabled"), (60000, 0, "host-shadow"),
                       (60000, 2**32 - 1, "host-protect")]:
            result = verify_worker(fixture(*config), *config)
            period = config[0]
            phases = result.pop("phases")
            self.assertEqual(result, dict(origin=2000 * MS, cgid=7, owner=31, daemon=32,
                                          elapsed=(3 * period + 12) * MS))
            self.assertEqual([p["mask"] for p in phases], [BATCH, BATCH << 128, BATCH])
            self.assertEqual(phases[0], dict(start=2002 * MS, request=6101 * MS,
                                             begin=6102 * MS, end=6105 * MS, mask=BATCH,
                                             aliases=[(5251 * MS, 5254 * MS),
                                                      (5501 * MS, 5504 * MS)], ticks=period // 50))

    def test_order_and_framing(self):
        rows = fixture()
        for lines in [rows[1:], rows[:-1], rows + [""], rows + [rows[-1]],
                      rows[:4] + [rows[5], rows[4]] + rows[6:],
                      rows[:3] + [rows[2]] + rows[4:], rows[:7] + rows[13:19] + rows[7:13] + rows[-1:]]:
            self.reject(lines)
        self.changes([(0, "cgid=7", "cgid=0"), (0, "daemon_pid=32", "daemon_pid=31"),
                      (0, "owner_pid=31", "owner_pid=031"), (0, "seed=17", "seed=18"),
                      (0, "disabled", "host-shadow"), (0, "8000", "60000"),
                      (1, "first=0", "first=128"), (8, "phase=2", "phase=1"),
                      (3, "window=2", "window=1"), (14, "loads=524288", "loads=1"),
                      (11, "phase=2", "phase=3"), (12, "ticks=160", "ticks=159"),
                      (-1, "daemon_rc=0", "daemon_rc=1"), (-1, "daemon_rc=0", "daemon_rc=0 extra")])

    def test_time(self):
        self.changes([(1, "2002000000", "1999999999"), (1, "2002000000", "2100000001"),
                      (2, "5251000000", "5249999999"), (2, "5254000000", "5251000000"),
                      (2, "5254000000", "5501000000"), (3, "5504000000", "6101000000"),
                      (4, "6101000000", "6099999999"), (4, "6102000000", "6100999999"),
                      (4, "6105000000", "6102000000"), (4, "6105000000", "10000000000"),
                      (6, "10001000000", "9999999999"), (7, "10002000000", "10000500000"),
                      (18, "26001000000", "26100000001"), (-1, "24012000000", "24000000000"),
                      (-1, "24012000000", "24100000001")])
        # Move the whole interval to isolate the latest allowed start.
        for index, start, end, late in [(2, 5251, 5254, 5350), (4, 6102, 6105, 6300)]:
            rows = fixture()
            rows[index] = rows[index].replace(str(start * MS), str(late * MS))
            rows[index] = rows[index].replace(str(end * MS), str((late + 1) * MS))
            verify_worker(rows, 8000, 17, "disabled")
            rows[index] = rows[index].replace(str(late * MS), str(late * MS + 1))
            self.reject(rows)

    def test_evictions(self):
        self.changes([(4, "written=17", "written=0"), (10, "cumulative=50", "cumulative=33"),
                      (16, "written=49 cumulative=99", "written=129 cumulative=179"),
                      (4, "before=256", "before=255"), (10, "after=224", "after=225"),
                      (4, "post=256", "post=224"), (4, "anon=256", "anon=254"),
                      (4, "data_ok=1", "data_ok=0"),
                      (10, f"{BATCH << 128:064x}", f"{BATCH:064x}")])
        for bad in (f"{BATCH >> 1:064x}", f"{BATCH + (1 << 40):064x}",
                    f"{BATCH - 1 + (1 << 128):064x}", f"{BATCH:064X}", f"{BATCH:063x}"):
            self.changes([(4, f"{BATCH:064x}", bad)])

    def test_counters(self):
        self.changes([(5, "limit=3211264", "limit=3215360"),
                      (5, "current=3145728 limit=3211264", "current=3145729 limit=3211265"),
                      (5, "max=1", "max=0"), (5, "max=1", f"max={2**64}")])
        for name in ("setup_max", "setup_steal", "oom", "oom_kill"):
            self.changes([(11, f"{name}=0", f"{name}=1")])
        for name in ("pgscan", "pgsteal", "pgscan_direct", "pgsteal_direct"):
            self.changes([(17, f"{name}=32", f"{name}=33")])


if __name__ == "__main__":
    unittest.main()
