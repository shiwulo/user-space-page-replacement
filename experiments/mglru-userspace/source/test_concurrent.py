"""Pure synthetic checks. This test never opens a cgroup or invokes reclaim."""
import unittest
from check_concurrent import overlap, side_result, PAGE, NAMES


class Concurrent(unittest.TestCase):
    def replay(self, **edits):
        lines = ["MIX_PAR_GATE ready=2 release_ns=10"]
        for i in range(2):
            r = dict(side=i, pid=20+i, cpu=i, cgroup=31+i, ready_ns=8+i,
                     start_ns=10+i, end_ns=12+i, bytes=2097152, swappiness=100, written=22, errno=0)
            if i:
                r.update(edits)
            lines.append("MIX_PAR_WRITE " + " ".join(f"{k}={v}" for k, v in r.items()))
        return overlap(lambda prefix: lines.pop(0))

    def test_intervals(self):
        self.assertEqual(self.replay(), 1)
        self.assertEqual(self.replay(start_ns=10, end_ns=11), 1)
        for values in (dict(start_ns=12), dict(start_ns=13, end_ns=14), dict(start_ns=9),
                       dict(end_ns=11), dict(ready_ns=11), dict(written=21), dict(errno=11),
                       dict(cpu=0), dict(pid=20), dict(cgroup=31), dict(swappiness=0)):
            with self.subTest(values=values), self.assertRaises(ValueError):
                self.replay(**values)

    def test_attribution(self):
        used = [169, 512, 371, 1401]
        a = dict(inactive_anon=3072*PAGE, inactive_file=3072*PAGE)
        z = dict(swapped=169, resident=7680, active_anon=3719*PAGE, inactive_anon=4473*PAGE,
                 active_file=4749*PAGE, inactive_file=2931*PAGE)
        c = dict(pgscan=681, pgscan_proactive=681, pgsteal=512, pgsteal_proactive=512,
                 pgrefill=1772, pgdeactivate=1772)
        ticket = dict(reason="stop", count=41, pageout=169, aging=[dict(aged=371)],
                      aging_anon=[dict(aged=249)], tail=dict(calls=48, aged=1152, taken=1152))
        for name, n in zip(NAMES, used):
            ticket[name] = dict(taken=n, isolated=n, dropped=0, reclaimed=n if name == "file" else 0)

        def verify():
            return side_result((a, dict.fromkeys(c, 0)), (z, c), ticket, "mock")

        self.assertEqual(verify(), used)
        for record in (z, c, ticket["tail"], ticket["aging"][0], ticket["aging_anon"][0]):
            for key in record:
                if key in ("calls", "taken"):
                    continue
                with self.subTest(key=key), self.assertRaises(ValueError):
                    record[key] += 1
                    try:
                        verify()
                    finally:
                        record[key] -= 1


class Cluster(unittest.TestCase):
    def test_intervals(self):
        from check_concurrent import cluster_intervals, intersections
        w = dict(pid=22, cpu=0, start_ns=15, end_ns=30)
        t = dict(gen=2, idx=1, pid=22, cpu=0, file=0, pages=32, start_ns=19, end_ns=26)
        g = dict(gen=2, rows=[dict(idx=0, taken_anon=0, taken_file=0),
                             dict(idx=1, taken_anon=45, taken_file=10)], clusters=[t])
        result = cluster_intervals(g, w)
        self.assertEqual(intersections(result, [(16, 20), (21, 25)]), (2, 5))
        with self.assertRaises(ValueError):
            intersections(result, [(26, 28)])
        for key, value in dict(pid=23, cpu=1, gen=1, idx=0, file=1, pages=45,
                               start_ns=14, end_ns=31).items():
            with self.subTest(field=key), self.assertRaises(ValueError):
                cluster_intervals(g | dict(clusters=[t | {key:value}]), w)
        with self.assertRaises(ValueError):
            cluster_intervals(g | dict(clusters=[]), w)


class BusyWindow(unittest.TestCase):
    def test_identity_and_time(self):
        from check_concurrent import read_busy
        writer = dict(cpu=1, pid=55, start_ns=10, end_ns=60)
        sample = dict(side=1, pid=55, cpu=1, passes=1, tails=0, anon=4, file=1,
                      active=2, active_anon=0, start_ns=19, end_ns=19)

        def replay(**change):
            line = "MIX_BUSY " + " ".join(f"{k}={v}" for k, v in (sample | change).items())
            return read_busy(lambda _: line, writer)

        self.assertEqual(replay(), [4, 1, 2, 0])
        self.assertEqual(replay(tails=1, end_ns=30), [4, 1, 2, 32])
        self.assertEqual(replay(anon=0, file=0, active=0, passes=0, tails=1), [0, 0, 0, 32])
        for key, v in dict(pid=54, cpu=0, side=0, passes=0, start_ns=9, end_ns=61).items():
            with self.subTest(key=key), self.assertRaises(ValueError):
                replay(**{key:v})

    def test_recovery(self):
        from check_concurrent import read_busy
        writer = dict(cpu=1, pid=55, start_ns=10, end_ns=60)

        def replay(passes=1, start=12, end=20, misses=0):
            rows = [f"MIX_RETRY side=1 passes={passes} tails=0 first_ns={start} last_ns={end}",
                    f"MIX_BUSY side=1 pid=55 cpu=1 passes={misses} tails=0 anon={misses} "
                    f"file=0 active=0 active_anon=0 start_ns={25*misses} end_ns={25*misses}"]
            return read_busy(lambda _: rows.pop(0), writer, True)

        self.assertEqual(replay(), [0]*4)
        self.assertEqual(replay(misses=1), [1, 0, 0, 0])
        for options in (dict(passes=0), dict(start=9), dict(end=61), dict(misses=2),
                        dict(start=26, end=29, misses=1)):
            with self.subTest(options=options), self.assertRaises(ValueError):
                replay(**options)


class DirectOverlap(unittest.TestCase):
    def replay(self, **edits):
        lines = ["MIX_PAR_GATE ready=2 release_ns=10"]
        for side in range(2):
            r = dict(side=side, pid=20+side, cpu=side, cgroup=31+side,
                     ready_ns=8+side, start_ns=10+side, end_ns=12+side,
                     before=67108864, limit=65011712, after=64978944, written=8, errno=0)
            if side:
                r.update(edits)
            lines.append("MIX_PAR_MAX " + " ".join(f"{k}={v}" for k, v in r.items()))
        return overlap(lambda prefix: lines.pop(0), direct=True)

    def test_limits(self):
        self.assertEqual(self.replay(), 1)
        for change in (dict(ready_ns=12), dict(pid=20), dict(cgroup=31), dict(cpu=0),
                       dict(before=67108863), dict(limit=65011713), dict(after=65011713),
                       dict(after=0), dict(written=7), dict(errno=11), dict(start_ns=12)):
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.replay(**change)


class ChargeOverlap(unittest.TestCase):
    def replay(self, fixed=False, **edits):
        lines = ["MIX_PAR_GATE ready=2 release_ns=10"]
        for side in range(2):
            alloc = dict(side=side, anon=8499*PAGE, cached=45*PAGE, bytes=352*PAGE, verified=1)
            writer = dict(side=side, pid=20+side, cpu=side, cgroup=31+side,
                          ready_ns=9, start_ns=10+side, end_ns=12+side,
                          before=16384*PAGE, limit=16640*PAGE, after=16640*PAGE,
                          written=352*PAGE, errno=0)
            for tag, record in (("ALLOC", alloc), ("PAR_CHARGE", writer)):
                if side:
                    record.update({k: v for k, v in edits.items() if k in record})
                lines.append("MIX_" + tag + " " + " ".join(f"{k}={v}" for k, v in record.items()))
        return overlap(lambda _: lines.pop(0), direct=True, charge=352, fixed=fixed)

    def test_fixed(self):
        self.assertEqual(self.replay(fixed=True, before=16436*PAGE), 1)
        for opts in (dict(before=16383*PAGE), dict(before=16640*PAGE),
                     dict(before=16436*PAGE, limit=16692*PAGE)):
            with self.subTest(opts=opts), self.assertRaises(ValueError):
                self.replay(fixed=True, **opts)

    def test_charge(self):
        self.assertEqual(self.replay(), 1)
        for k, v in dict(cached=0, anon=8544*PAGE, verified=0, bytes=351*PAGE, written=351*PAGE,
                         limit=16641*PAGE, after=16640*PAGE+1, errno=1, start_ns=12).items():
            with self.subTest(key=k), self.assertRaises(ValueError):
                self.replay(**{k: v})


class BurstDepth(unittest.TestCase):
    def test_successes_and_misses(self):
        from check_concurrent import read_busy

        def replay(side=0, second=1, misses=1):
            lines = [
                f"MIX_BURST side={side} first=1 second={second} third=0 fourth=1",
                "MIX_RETRY side=0 passes=3 tails=1 first_ns=14 last_ns=22",
                f"MIX_BUSY side=0 pid=21 cpu=0 passes={misses} tails=0 anon=2 file=3 "
                "active=0 active_anon=0 start_ns=23 end_ns=23",
            ]
            return read_busy(lambda _: lines.pop(0), dict(cpu=0, pid=21, start_ns=10, end_ns=30),
                             retry=True, burst=True)

        self.assertEqual(replay(), [2, 3, 0, 0])
        for opts in (dict(side=1), dict(second=2), dict(second=0), dict(misses=2)):
            with self.subTest(opts=opts), self.assertRaises(ValueError):
                replay(**opts)


class DirectBudget(unittest.TestCase):
    def test_volume(self):
        from check_quota_daemon import amounts, table_hash
        policy = "tail-half"
        self.assertEqual(table_hash(policy, 25, 100), table_hash(policy))
        for volume in (50, 75, 99, 100):
            for b in range(513):
                a, f = amounts(policy, b, 25, volume)
                self.assertEqual(a+f, (b*volume + 99)//100)
                self.assertEqual(bool(a), a+f > 1)
                self.assertEqual(bool(f), bool(b))
        for volume in (49, 101):
            with self.assertRaises(ValueError):
                amounts(policy, 10, 25, volume)

    def test_complete_assignment(self):
        from check_concurrent import complete_assignment
        ticket = dict(rows=[dict(assigned_file=35, taken_file=35, assigned_anon=12, taken_anon=12)],
                      aging=[dict(assigned=24, taken=24)], aging_anon=[dict(assigned=8, taken=8)])
        complete_assignment(ticket)
        for field, key in (("rows", "taken_file"), ("rows", "taken_anon"),
                           ("aging", "taken"), ("aging_anon", "taken")):
            row = ticket[field][0]
            row[key] -= 1
            with self.assertRaises(ValueError):
                complete_assignment(ticket)
            row[key] += 1
