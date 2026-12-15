"""An untouched sibling must retain every reported counter and endpoint."""
import unittest
from check_scope import verify_side, snapshot, VM, STATE, CG
from check_mix import PAGE


class Scope(unittest.TestCase):
    def initial(self, offset=8192*PAGE):
        def row(tag, keys, data):
            return tag + " " + " ".join(f"{k}={data.get(k, 0)}" for k in keys.split())

        lines = [row("MIX_SCOPE_VM point=0", VM, {})]
        for i in range(2):
            s = dict(offset=i*offset, present=8192, resident=8192,
                     inactive_anon=3072*PAGE, inactive_file=3072*PAGE,
                     active_anon=5120*PAGE, active_file=5120*PAGE)
            lines.extend((row(f"MIX_SCOPE_STATE point=0 side={i}", STATE, s),
                          row(f"MIX_SCOPE_CG point=0 side={i}", CG, {})))
        return snapshot(lambda prefix: lines.pop(0), 0)

    def test_sibling(self):
        for i in (0, 1):
            for index, key in ((0, "present"), (1, "pgrefill"), (1, "pgscan_proactive")):
                with self.subTest(side=i, field=key):
                    after = self.initial()
                    after[1][1-i][index][key] += 1
                    with self.assertRaisesRegex(ValueError, "inactive sibling changed"):
                        verify_side(self.initial(), after, i, {}, "scope")

    def test_overlap(self):
        with self.assertRaises(ValueError):
            self.initial(0)
