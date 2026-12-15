"""Synthetic checks for the optional timestamp channel."""
import unittest

from check_r0 import NOMINAL, reconcile_pairs


class WaitPairs(unittest.TestCase):
    def setUp(self):
        key = dict(write_id=1, req_id=2, slot_epoch=3)
        self.submit = ("victim_req_submit", dict(key, round_deadline_ns=NOMINAL + 10))
        self.pair = ("up_ask_once", dict(write_id=1, req_id=2, epoch=3,
                                         pure_start_ns=12, end_ns=20))
        self.end = ("victim_req_complete", dict(key, wait_ns=8))
        self.events = [self.submit, self.pair, self.end]

    def test_reconcile(self):
        self.assertEqual(reconcile_pairs(self.events), [self.submit, self.end])
        self.assertEqual(reconcile_pairs([]), [])

    def test_identity_and_duration(self):
        for field in self.pair[1]:
            pair = self.pair[0], dict(self.pair[1])
            pair[1][field] += 1
            with self.subTest(field=field), self.assertRaises(ValueError):
                reconcile_pairs([self.submit, pair, self.end])

    def test_order_and_presence(self):
        for events in ([self.submit, self.end], self.events[:-1],
                       [self.pair, self.submit, self.end], self.events * 2,
                       [self.submit, self.pair, self.pair, self.end]):
            with self.subTest(events=events), self.assertRaises(ValueError):
                reconcile_pairs(events)

    def test_before_round(self):
        self.submit[1]["round_deadline_ns"] += 3
        with self.assertRaises(ValueError):
            reconcile_pairs(self.events)
