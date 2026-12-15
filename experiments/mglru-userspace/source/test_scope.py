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

    def test_offline(self):
        from check_scope import verify_offline
        line = ("MIX_OFFLINE removed=1 old=39 fresh=42 stale=2 empty=11 "
                "survivor=0 seq0=1 seq1=17 queued=6144")
        def run(first):
            rows = iter([first, "MIX_SCOPE_READ side=0 data_ok=1",
                         "MIX_SCOPE_READ side=1 data_ok=1", "END qd-proactive-offline1 0"])
            verify_offline(lambda _: next(rows), "qd-proactive-offline1")
        run(line)
        for key, value in (("old=39", "old=42"), ("seq1=17", "seq1=16"),
                           ("stale=2", "stale=1"), ("empty=11", "empty=16"),
                           ("queued=6144", "queued=6143"), ("survivor=0", "survivor=1")):
            with self.subTest(key=key), self.assertRaises(ValueError):
                run(line.replace(key, value))
