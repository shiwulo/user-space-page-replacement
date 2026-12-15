"""Synthetic pending-request order and identity checks."""
import unittest
from check_pending import pair_records


class Pending(unittest.TestCase):
    def setUp(self):
        self.submit = ("victim_req_submit", dict(write_id=7, req_id=9, slot_epoch=11, nr_slots=8))
        self.drop = dict(abi_version=1, ctx_class=0, write_id=0, req_id=0, slot_epoch=0,
                         rx_req_id=8, rx_epoch=11, slot=0, drop_reason=4)
        self.done = ("victim_req_complete", dict(terminal=2, selected_slot=8))
        self.pair = dict(write=7, req=9, epoch=11, n=8, wrong_req=8, wrong_epoch=11,
                         wrong_slot=0, first_errno=116, same=1, slot=8, second_errno=22)

    def test_identity(self):
        def run(drop, pair):
            return pair_records([self.submit, ("victim_reply_drop", drop), self.done], [pair], "req", True)
        self.assertEqual(run(self.drop, self.pair), [self.submit, self.done])
        for key in self.drop:
            with self.subTest(key=key), self.assertRaises(ValueError):
                run(self.drop | {key: self.drop[key]+1}, self.pair)
        for key in self.pair:
            with self.subTest(key=key), self.assertRaises(ValueError):
                run(self.drop, self.pair | {key: self.pair[key]+1})

    def test_order(self):
        d = ("victim_reply_drop", self.drop)
        for events in ([self.submit, self.done], [d, self.submit, self.done],
                       [self.submit, d, d, self.done], [self.submit, self.done, d]):
            with self.assertRaises(ValueError):
                pair_records(events, [self.pair], "req", True)

    def test_epoch(self):
        d = self.drop | dict(ctx_class=1, write_id=7, req_id=9, slot_epoch=11,
                             rx_req_id=9, rx_epoch=10, drop_reason=3)
        events = [self.submit, ("victim_reply_drop", d), self.done]
        pair = self.pair | dict(wrong_req=9, wrong_epoch=10)
        self.assertEqual(pair_records(events, [pair], "epoch", True), [self.submit, self.done])
        with self.assertRaises(ValueError):
            pair_records(events, [pair], "req", True)
