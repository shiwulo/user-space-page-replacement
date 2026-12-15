"""Expiry reports are a partition of unconsumed saved slots."""
import unittest

from check_reuse import read_audit


def audit(mapped=1, ready=2, busy=0, other=0, gen=2, dropped=2, slots=(0, 1)):
    g = dict(gen=2, expired_slots=set(slots), reuse=dict(dropped=dropped))
    lines = []
    for w in range(7):
        line = f"QD_AUDIT gen={gen} window={w}"
        for name, bits in (("mapped", mapped), ("ready", ready), ("busy", busy), ("other", other)):
            line += f" {name}=" + "".join(f"{bits >> (w*512+j*64) & ((1<<64)-1):016x}" for j in range(8))
        lines.append(line)
    read_audit(lambda prefix: lines.pop(0), g)
    return g["audit"]


class Audit(unittest.TestCase):
    def test_boundaries(self):
        self.assertEqual(audit(), dict(mapped=1, ready=1, busy=0, other=0))
        self.assertEqual(audit(mapped=0, ready=0, busy=1 << 511, other=1 << 3583,
                               slots=(511, 3583)), dict(mapped=0, ready=0, busy=1, other=1))

    def test_partition(self):
        for change in (dict(gen=3), dict(mapped=3), dict(ready=0), dict(ready=4),
                       dict(busy=1), dict(other=2), dict(dropped=1), dict(slots=(0, 2))):
            with self.subTest(change=change), self.assertRaises(ValueError):
                audit(**change)
