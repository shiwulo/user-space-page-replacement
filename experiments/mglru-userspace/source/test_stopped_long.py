"""A daemon stop with a live long ticket must leave no unattributed local deltas."""
import unittest
from check_bg_quota import stopped_long


class LiveStop(unittest.TestCase):
    def test_deltas(self):
        g = dict(anon=dict(taken=2068, queued=1516, reclaimed=376),
                 file=dict(taken=2892, reclaimed=2892), count=61, pageout=1692,
                 stop=dict(reason=0), waits=0)
        c = dict(pgscan=4960, pgsteal=3268, pgrefill=0, pgdeactivate=0)
        before, after = dict(out=1786), dict(out=3478)
        stopped_long(g, c, before, after)
        for record in (c, before, after, g["stop"]):
            for key in record:
                record[key] += 1
                with self.subTest(key=key), self.assertRaises(ValueError):
                    stopped_long(g, c, before, after)
                record[key] -= 1
        for change in (dict(count=0), dict(waits=1), dict(pageout=1693)):
            with self.subTest(change=change), self.assertRaises(ValueError):
                stopped_long(g | change, c, before, after)
