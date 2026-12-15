"""Expiry credits require unspent retry slots and a fully attributed wave."""
import unittest

from check_bg_quota import expired_reuse


class ExpiredReuse(unittest.TestCase):
    def setUp(self):
        self.g = dict(reason="pri", stop=dict(reason=0), pageout=3208,
                      reuse=dict(selected=1024, taken=536, dropped=488),
                      anon=dict(taken=4120, reclaimed=912, queued=0, dropped=488),
                      file=dict(taken=2892, reclaimed=2892, queued=0, dropped=0),
                      active=dict(queued=0, dropped=0), active_anon=dict(queued=0, dropped=0))
        self.cg = dict(pgscan=7012, pgsteal=3804, pgrefill=0, pgdeactivate=0)
        self.before = dict(out=1786)
        self.after = dict(out=4994)

    def replay(self):
        expired_reuse(self.g, self.cg, self.before, self.after)

    def test_one_short(self):
        self.replay()
        for record in (self.before, self.after, self.cg, self.g["stop"], self.g["reuse"],
                       self.g["anon"], self.g["file"], self.g["active"], self.g["active_anon"]):
            for k in record:
                record[k] += 1
                with self.subTest(k=k), self.assertRaises(ValueError):
                    self.replay()
                record[k] -= 1

    def test_both_queues_expire(self):
        self.g["anon"].update(taken=702, reclaimed=376, dropped=3208)
        self.g["reuse"].update(selected=326, taken=0, dropped=326)
        self.cg.update(pgscan=3594, pgsteal=3268)
        self.g["pageout"] = 326
        self.after["out"] = 2112
        self.replay()
        self.g["anon"]["dropped"] = 326
        with self.assertRaises(ValueError):
            self.replay()

    def test_no_unspent_retry(self):
        self.g["reuse"].update(selected=536, dropped=0)
        self.g["anon"]["dropped"] = 0
        with self.assertRaises(ValueError):
            self.replay()
