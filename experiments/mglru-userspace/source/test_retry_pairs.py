"""Only a disjoint, already authorized alternate may move forward."""
import unittest

from check_reuse import pair_order, read_pairs


class TestPair(unittest.TestCase):
    def test_positions(self):
        for n in (0, 12, 512, 513, 579, 1023, 1024):
            for taken in range(n+1):
                checked = set(range(min(taken, max(n-512, 0))))
                blocked = {i for i in checked if i % 2}
                both = {i for i in blocked if i % 3}
                moved = blocked - both
                pairs = dict(checked=checked, blocked=blocked, both=both, switched=moved)
                expected = [i ^ 512 if i % 512 in moved else i for i in range(n)]
                self.assertEqual(pair_order(pairs, n, taken), expected)

    def test_wire(self):
        line = "QD_PAIRS gen=2"
        for label, mask in (("checked", (1 << 65)-1), ("blocked", 1 << 64 | 1),
                            ("both", 1), ("switched", 1 << 64)):
            line += " " + label + "=" + "".join(f"{mask >> (64*i) & (2**64-1):016x}" for i in range(8))
        pairs = read_pairs(lambda _: line, 2)
        order = pair_order(pairs, 577, 111)
        self.assertEqual(order[64], 576)
        self.assertEqual(order[576], 64)
        for bad in (line[:-1], line+"0", line.replace("gen=2", "gen=1")):
            with self.assertRaises(ValueError):
                read_pairs(lambda _: bad, 2)
        for key, values in (("checked", set()), ("blocked", {65}), ("both", {0, 64}),
                            ("switched", {0}), ("switched", {64, 65})):
            with self.subTest(key=key), self.assertRaises(ValueError):
                pair_order({**pairs, key: values}, 577, 111)
