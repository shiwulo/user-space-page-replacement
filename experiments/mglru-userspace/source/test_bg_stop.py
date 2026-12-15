"""A short queue must be the first independently visible refusal."""
import unittest
from check_bg_stop import read_stop, NAMES


class Stop(unittest.TestCase):
    def setUp(self):
        self.g = dict(gen=2, count=14, reason="pri")
        self.r = dict(gen=2, reason=11, accepted=14, priority=7, age_mask=3)
        for name, count in zip(NAMES, (11, 14, 18, 8)):
            self.r["before_"+name] = count
        self.r.update(cap_anon=36, cap_file=22)
        for name, want in zip(NAMES, (6, 19, 9, 4)):
            self.r["want_"+name] = want
        for name, left in zip(NAMES, (404, 17, 259, 793)):
            self.r["left_"+name] = left
            self.g[name] = {"queued": left}

    def read(self, **updates):
        line = "QD_BG_STOP " + " ".join(f"{k}={v}" for k, v in (self.r | updates).items())
        return read_stop(lambda _: line, self.g)

    def test_file(self):
        self.assertEqual(self.read()["reason"], 11)
        for key, n in (("reason", 10), ("accepted", 15), ("left_file", 16),
                       ("want_file", 18), ("cap_file", 18), ("age_mask", 0)):
            with self.subTest(field=key), self.assertRaises(ValueError):
                self.read(**{key:n})
        self.assertEqual(self.read(cap_file=18, reason=9)["reason"], 9)

    def test_idle(self):
        with self.assertRaises(ValueError):
            self.read(reason=0)
        self.r = {k: (2 if k == "gen" else 0) for k in self.r}
        self.assertEqual(self.read()["reason"], 0)

    def test_secondary_budget(self):
        from check_quota_daemon import preferred
        def split(anon, file, cap=301):
            return preferred("bg-alt", 222, [cap, 183], [anon, file])
        self.assertEqual(split(164, 65), (158, 64))
        self.assertEqual(split(158, 64, 158), (158, 64))
        for params in ((157, 65), (164, 63), (164, 65, 157), (164, 167)):
            with self.subTest(params=params):
                self.assertEqual(split(*params), (55, 167))

    def test_paired_refusal(self):
        self.g.update(count=64)
        self.r.update(accepted=64, reason=12, age_mask=0, before_anon=2, before_file=0,
                      cap_file=0, want_anon=2, want_file=0, want_active=0, want_active_anon=0)
        for name in NAMES[1:]:
            self.g[name]["queued"] = self.r["left_" + name] = 0

        def replay(**updates):
            line = "QD_BG_STOP " + " ".join(f"{k}={v}" for k, v in (self.r | updates).items())
            return read_stop(lambda _: line, self.g, "bg-pair")["reason"]

        self.assertEqual(replay(), 12)
        self.assertEqual(replay(age_mask=1, reason=2), 2)
        self.assertEqual(replay(before_file=1, want_anon=0, reason=2), 2)
        self.assertEqual(replay(before_anon=405, want_anon=405, cap_anon=405, reason=10), 10)
        for change in (dict(age_mask=2), dict(cap_file=1), dict(want_file=2),
                       dict(reason=2), dict(want_active=1), dict(before_file=1, reason=2)):
            with self.subTest(change=change), self.assertRaises(ValueError):
                replay(**change)
