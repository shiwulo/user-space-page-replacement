"""Synthetic per-round accounting for mixed anonymous FIFO slots."""
import unittest

from check_quota_guest import totals


def sample():
    return dict(anon_fifo=[4, 9, 8, 4],
                rows=[dict(taken_anon=1, reclaimed_anon=0, pageout=1),
                      dict(taken_anon=2, reclaimed_anon=2, pageout=0)],
                anon=dict(taken=3, isolated=3, dropped=0, reclaimed=2),
                file=dict(taken=2, isolated=2, dropped=0, reclaimed=2),
                pageout=1)


class MixedFIFO(unittest.TestCase):
    def test_cached_followup(self):
        used, sent = totals([sample()], True)
        self.assertEqual((used["anon"]["reclaimed"], sent), (2, 1))

    def test_first_wave(self):
        with self.assertRaises(ValueError):
            totals([sample()], False)

    def test_wrong_slot_same_total(self):
        g = sample()
        g["anon_fifo"] = [8, 9, 4, 4]
        with self.assertRaises(ValueError):
            totals([g], True)

    def test_dirty_or_truncated(self):
        for flags in ([4, 9, 12, 4], [4, 9]):
            with self.subTest(flags=flags), self.assertRaises(ValueError):
                g = sample()
                g["anon_fifo"] = flags
                totals([g], True)
