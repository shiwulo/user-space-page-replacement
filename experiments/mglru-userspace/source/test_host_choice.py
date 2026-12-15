# SPDX-License-Identifier: GPL-2.0
"""Synthetic controls for the two-window PEBS comparison."""
from unittest import TestCase, main

from check_access import tagged_window
from check_access_matrix import check_effect


class Comparison(TestCase):
    def test_causal_control(self):
        shadow = [list(range(32)), list(range(32, 64))]
        protected = [list(range(8, 40)), list(range(40, 72))]
        self.assertEqual(check_effect(shadow, protected, 0), [8, 0])
        for before, after in ((shadow, shadow), (protected, shadow), (shadow, protected[:1]),
                              (shadow, [protected[0], [64] * 32]),
                              (shadow, [protected[0], [0] + protected[1][1:]]),
                              (protected, [protected[1], protected[0]])):
            with self.subTest(before=before, after=after), self.assertRaises(ValueError):
                check_effect(before, after, 0)

    def test_byte_join(self):
        lines = [
            "ACCESS_ALIAS window=1 first=0 mapped=128 repeated=8 loads=524288 begin_ns=20 end_ns=30",
            "ACCESS_HOST window=1 samples=22 exact=22 nonzero=21 ram=16 lost=0 "
            "overflow=0 err=0 cycles=90 cycles_err=0 sent=9",
            "ACCESS_SCOPE epoch=2 checked=1 continuous=1",
            f"ACCESS_TAG epoch=2 armed_ns=10 stop_ns=40 reply_ns=10000 mask={255:064x}",
            "ACCESS_GPA epoch=2 matched=8 anon=0 file_low=8 file_high=0 young=0",
            "ACCESS_FEED mode=host-protect source=host_pebs reason=ok epoch=2 errno=0 "
            "samples=9 valid=8 invalid=0 lost=0 overflow=0 used=8 extra=8 foreign=0 "
            "stale=0 outside=1 throttled=0 malformed=0",
        ]

        def check(rows):
            ordered = []
            tagged_window(rows, ordered, 2, "host-protect", 0)
            if rows != ordered:
                raise ValueError("transcript changed")

        check(lines)
        for old, new in [("first=0", "first=1"), ("continuous=1", "continuous=0"),
                         ("armed_ns=10", "armed_ns=21"), ("stop_ns=40", "stop_ns=29"),
                         ("reply_ns=10000", "reply_ns=150000001"), ("ff", "fe"),
                         ("young=0", "young=1"), ("extra=8", "extra=0"),
                         ("lost=0", "lost=1"), ("exact=22", "exact=20"),
                         ("sent=9", "sent=7"), ("valid=8", "valid=7"),
                         ("host-protect", "host-shadow")]:
            with self.subTest(field=old), self.assertRaises(ValueError):
                check([line.replace(old, new) for line in lines])


if __name__ == "__main__":
    main()
