"""Negative controls for node-local placement, independent of guest timing."""
import unittest
from check_proactive import placement


class TestPlacement(unittest.TestCase):
    def test_nodes(self):
        state = dict(inactive_anon=8192, inactive_file=4096, active_file=12288, active_anon=16384)
        for nid in range(2):
            rows = [f"MIX_NODE point=1 class={i} nid={nid} local={n} remote=0"
                    for i, n in enumerate(state.values())]
            stream = iter(reversed(rows))
            placement(lambda _: next(stream), nid, 1, state)
            for old, new in (("point=1", "point=0"), ("class=0", "class=1"),
                             ("class=0", "class=4"), ("local=8192", "local=0"),
                             ("remote=0", "remote=4096"), (f"nid={nid}", f"nid={1-nid}")):
                stream = iter([rows[0].replace(old, new)] + rows[1:])
                with self.subTest(node=nid, old=old), self.assertRaises(ValueError):
                    placement(lambda _: next(stream), nid, 1, state)
