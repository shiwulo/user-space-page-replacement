import unittest

from plan_restart import fit


class RestartPlan(unittest.TestCase):
    def test_early_exit(self):
        self.assertEqual(fit([(4, 0, 4), (512, 0, 0)], 4), (0, 0, 1, 50))

    def test_skip_refusal_is_illegal(self):
        with self.assertRaises(ValueError):
            fit([(4, 0, 2), (5, 5, 5)], 5)

    def test_smallest_scan(self):
        self.assertEqual(fit([(100, 50, 60)], 44), (0, 6, 1, 50))

    def test_bounds(self):
        for n in (0, -1, 1537):
            with self.assertRaises(ValueError):
                fit([(4, 0, 4)], n)
        with self.assertRaises(ValueError):
            fit([], 256)
