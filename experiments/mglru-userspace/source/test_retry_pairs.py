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

    def test_mirror(self):
        from check_reuse import read_map
        expected = list(range(1023, 511, -1))
        lines = [f"QD_MAP gen=2 start={i} slots=" + "".join(f"{j:04x}" for j in expected[i:i+128])
                 for i in range(0, 512, 128)]
        def parse(rows):
            it = iter(rows)
            return read_map(lambda _: next(it), 2)
        self.assertEqual(parse(lines), expected)
        for bad in (lines[0][:-1], lines[1], lines[0].replace("03ff", "0200"),
                    lines[0].replace("gen=2", "gen=3")):
            with self.assertRaises(ValueError):
                parse([bad] + lines[1:])
        checked = {510, 511}
        pairs = dict(checked=checked, blocked=checked, switched=checked, both=set())
        self.assertEqual(pair_order(pairs, 514, 512, expected)[510:], [513, 512, 511, 510])
        for bad in (expected[:-1], [511]+expected[1:], [1024]+expected[1:], [512]+expected[1:]):
            with self.assertRaises(ValueError):
                pair_order(pairs, 514, 512, bad)
