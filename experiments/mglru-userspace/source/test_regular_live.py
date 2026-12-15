# SPDX-License-Identifier: GPL-2.0
"""Synthetic empty-registry, stack and matched-run controls."""
import contextlib
import io
from unittest import TestCase, main

from check_access_path import PREFIX, DIRECT, RETURN, verify_dump
from check_regular_live import decision_matrix, fallback, matrix
from test_access_path import fixture


def frames(symbols):
    return ["Call Trace:", " <TASK>", *(f" {name}+0x1/0x10" for name in symbols), " </TASK>"]


def native(passes=3):
    dump = [PREFIX + "enabled=1 limit=16"]
    for n in range(1, passes + 1):
        dump.append(PREFIX + f"fn=ub_ring_reclaim sample={n} route=miss gate=empty take=0")
        if n == 1:
            dump.extend(frames(("ub_ring_reclaim",) + DIRECT))
        dump.append(PREFIX + f"fn=shrink_lruvec sample={n} route=direct prior={n-1} goal=32 "
                    "freed=0 satisfied=0")
        if n == 1:
            dump.extend(frames(DIRECT))
    dump.append(PREFIX + "fn=try_to_free_mem_cgroup_pages sample=1 route=charge "
                "request=1 goal=32 returned=55")
    return dump + frames(RETURN) + ["UP_ACCESS_END"]


class LiveTest(TestCase):
    def test_one_claim(self):
        serial, dump = fixture()
        serial = [x for x in serial if "epoch=4" not in x]
        dump = [x for x in dump if "sample=2" not in x]
        verify_dump(serial, dump, waves=1)
        with self.assertRaises(ValueError):
            verify_dump(serial, dump)
        with self.assertRaises(ValueError):
            verify_dump(*fixture(), waves=1)

    def test_fallback(self):
        self.assertEqual(fallback(native()), (3, 55))
        for a, b in (("empty", "busy"), ("take=0", "take=1"), ("freed=0", "freed=1"),
                     ("prior=2", "prior=0"), ("prior=1", "prior=32"), ("returned=55", "returned=1"),
                     ("sample=3", "sample=4"), (" ub_ring_reclaim+", " ? ub_ring_reclaim+")):
            with self.subTest(a=a, b=b), self.assertRaises(ValueError):
                fallback([x.replace(a, b) for x in native()])
        for invalid in (native(16), native()[1:], native()[:-2], native(0)):
            with self.assertRaises(ValueError):
                fallback(invalid)

    def test_comparison(self):
        cases = [(f"regular-{mode}", "common", i, 2 if i == 3 else 1, mask)
                 for i, (mode, mask) in enumerate(zip(
                     ("off0", "live0", "live0", "live0", "off1", "live1"),
                     (7, 5, 5, 9, 7, 5 << 128)))]
        with contextlib.redirect_stdout(io.StringIO()):
            matrix(cases)
        for i, column, value in ((4, 0, "regular-off0"), (1, 1, "other"),
                                 (1, 2, 0), (3, 3, 1), (3, 4, 5), (2, 4, 8), (5, 4, 5)):
            bad = list(cases)
            changed = list(bad[i])
            changed[column] = value
            bad[i] = tuple(changed)
            with self.subTest(i=i, column=column), self.assertRaises(ValueError):
                matrix(bad)


    def test_decision_matrix(self):
        modes = ("late0", "renew0", "flip0", "empty0", "late1", "renew1", "flip1", "empty1",
                 "renew0", "renew0")
        masks = (3, 7, 3, 3, 3, 7 << 128, 3, 3, 7, 14)
        cases = [("regular-" + mode, "build", i, int(i == 9), masks[i])
                 for i, mode in enumerate(modes)]
        with contextlib.redirect_stdout(io.StringIO()):
            decision_matrix(cases)
        for i, col, value in ((0, 0, "regular-renew0"), (2, 1, "different"), (3, 2, 4),
                              (1, 3, 1), (9, 3, 0), (5, 4, 7), (8, 4, 14), (9, 4, 7)):
            bad = list(cases)
            row = list(bad[i])
            row[col] = value
            bad[i] = tuple(row)
            with self.subTest(i=i, col=col), self.assertRaises(ValueError):
                decision_matrix(bad)


if __name__ == "__main__":
    main()
