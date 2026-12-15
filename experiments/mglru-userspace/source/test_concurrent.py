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
