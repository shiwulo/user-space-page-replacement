"""Only consumed slots missing from the isolate mask can have a reason."""
import unittest
from check_reuse import read_misses


def replay(busy=0, mapped=0, writeback=0, dirty=0, stale=0, other=0,
           skipped=(), isolated=0, taken=0):
    g = dict(gen=2, skipped=set(skipped), reuse=dict(isolated=isolated, taken=taken))
    records = []
    names = ("busy", "mapped", "writeback", "dirty", "stale", "other")
    for w in range(7):
        line = f"QD_MISS gen=2 window={w}"
        for key, mask in zip(names, (busy, mapped, writeback, dirty, stale, other)):
            line += f" {key}=" + "".join(f"{mask >> (512*w+64*j) & ((1<<64)-1):016x}" for j in range(8))
        records.append(line)
    read_misses(lambda prefix: records.pop(0), g)
    return g["misses"]


class Misses(unittest.TestCase):
    def test_complete(self):
        names = replay(taken=1024, isolated=1024)
        self.assertEqual(sum(names.values()), 0)
        slots = (0, 63, 64, 511, 512, 3583)
        masks = dict(zip(names, (1 << i for i in slots)))
        self.assertEqual(replay(**masks, taken=8, isolated=2, skipped=slots), dict.fromkeys(names, 1))

    def test_exclusions(self):
        for change in (dict(writeback=2), dict(mapped=1), dict(skipped=[1]),
                       dict(taken=3), dict(isolated=0), dict(writeback=0)):
            with self.subTest(change=change), self.assertRaises(ValueError):
                replay(**(dict(writeback=1, skipped=[0], isolated=1, taken=2) | change))
