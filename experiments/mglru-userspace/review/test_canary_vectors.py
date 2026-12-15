import unittest
from check_canary_vectors import instance, parse, unique


class Canary(unittest.TestCase):
    def test_instance(self):
        record = dict(slot=23, cpu=0, tp=1, prog=2, link=4, gone_errno=2,
                      checked=0, missed=0, inv0=8, inv1=9, run=17, inv=17,
                      skip0=0, skip1=9, skip=9)
        ids = dict(prog=set(), link=set())
        self.assertEqual(instance(record, 23, 0, [8, 9], ids), 9)
        with self.assertRaises(ValueError):
            instance(record, 23, 0, [8, 9], ids)
        for key in record:
            with self.subTest(field=key), self.assertRaises(ValueError):
                instance(record | {key: 0 if record[key] else 1}, 23, 0, [8, 9],
                         dict(prog=set(), link=set()))

    def test_duplicates_and_range(self):
        with self.assertRaises(ValueError):
            unique([("a", 1), ("a", 2)])
        for row in ("R a=0 a=1", "R a=1", "R a=-1 b=0", "R a=0 b=18446744073709551616"):
            with self.subTest(row=row), self.assertRaises(ValueError):
                parse(row, "R", "a b")
