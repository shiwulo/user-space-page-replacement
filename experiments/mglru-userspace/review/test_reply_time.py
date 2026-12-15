import unittest
from check_reply_time import classify


class Bracket(unittest.TestCase):
    def setUp(self):
        self.submit = dict(write_id=3, req_id=9, slot_epoch=9, nr_slots=8,
                           round_deadline_ns=125000000, budget_deadline_ns=112000000)
        self.reply = dict(write_id=3, req_id=9, epoch=9, slots=8, slot=2, delay_us=18000,
                          seen=100000000, start=118000000, end=118010000, errno=116)
        self.drop = dict(req_id=9, rx_req_id=9, slot_epoch=9, rx_epoch=9, slot=2, drop_reason=1)

    def test_split(self):
        self.assertEqual(classify(self.submit, self.reply, (7, -1, 8), self.drop, 18000), 6000000)

    def test_uncertain(self):
        for key, v in (("epoch", 10), ("req_id", 8), ("slot", 1), ("write_id", 4),
                       ("end", 125000000), ("start", 111999999), ("errno", 0)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                classify(self.submit, {**self.reply, key: v}, (7, -1, 8), self.drop, 18000)
        for key in self.drop:
            with self.subTest(key=key), self.assertRaises(ValueError):
                classify(self.submit, self.reply, (7, -1, 8), {**self.drop, key: 0}, 18000)

    def test_straddle(self):
        before = dict(self.reply, start=111999000, end=111999999, delay_us=0, errno=0)
        self.assertEqual(classify(self.submit, before, (1, 2, 8), None, 0), 1)
        with self.assertRaises(ValueError):
            classify(self.submit, dict(before, end=112000000), (1, 2, 8), None, 0)
