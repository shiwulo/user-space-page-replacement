"""Two equal populations must remain distinguishable after reclaim."""
import unittest
from check_proactive import PAGE, dual_result, dual_snapshot, DUAL


class Dual(unittest.TestCase):
    def setUp(self):
        self.used = [92, 273, 212, 615]
        self.other = {"anon": (136, 11), "file": (260, 260)}
        self.rows = [
            dict(zip(DUAL.split(), (8100, 92, 7919, 3687*PAGE, 3011*PAGE, 4908*PAGE, 4505*PAGE))),
            dict(zip(DUAL.split(), (8067, 125, 7932, 4268*PAGE, 3221*PAGE, 4711*PAGE, 3913*PAGE))),
        ]

    def snapshot(self, offset=8192*PAGE):
        lines = iter(f"MIX_DUAL point=1 nid={i} offset={i*offset} " +
                     " ".join(f"{k}={v}" for k, v in r.items()) for i, r in enumerate(self.rows))
        return dual_snapshot(lambda _: next(lines), 1,
                             {k: sum(r[k] for r in self.rows) for k in DUAL.split()})

    def test_node_identity(self):
        rows = self.snapshot()
        dual_result(rows, 0, self.used, self.other, 1616)
        with self.assertRaises(ValueError):
            dual_result(rows, 1, self.used, self.other, 1616)

    def test_duplicate_offset(self):
        with self.assertRaises(ValueError):
            self.snapshot(0)

    def test_shift_cache(self):
        self.rows[0]["inactive_anon"] -= PAGE
        self.rows[1]["inactive_anon"] += PAGE
        with self.assertRaises(ValueError):
            dual_result(self.snapshot(), 0, self.used, self.other, 1616)
