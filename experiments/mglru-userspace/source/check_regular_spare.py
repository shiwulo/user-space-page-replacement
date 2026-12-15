#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Compare the primary, spare switch, and native fallback for one final slot."""
from pathlib import Path
import sys

from check_access import draw, require
from check_regular_short import SPARE_CASES, check, pair


def matrix(cases):
    order = [(cold, mode) for cold in (0, 1) for mode in SPARE_CASES]
    if len(cases) == 9:
        order.append((0, "partial"))
    require([(row[0], row[4]) for row in cases] == order, "spare case order")
    require(len({row[2] for row in cases}) == len(cases) and
            all(row[1] == cases[0][1] for row in cases), "repeated boot or mixed build")
    for a, b in zip(cases[:4], cases[4:8]):
        pair(a, b)
    for cold in (0, 1):
        first = cold * 4
        single, spare, partial, double = (row[3] for row in cases[first:first+4])
        require(len(single) == len(spare) == len(partial) == 4 and single == double and
                single[:3] == spare[:3] == partial[:3], "different command prefix or fallback")
        # Draw again in mapping coordinates, using only the control's first
        # 32 losses. Compare confirmed user losses, never the native residual.
        base = cold * 256
        pool = {i for i in range(base, base+16) if not single[0] >> i & 1}
        require(len(pool) == 15 and single[3].bit_count() == 127, "wrong control population")
        primary = draw(pool, 23, 1)[0]
        alternate = draw(pool - {primary}, 24, 1)[0]
        require(base <= primary < base+8 <= alternate < base+16 and
                not (single[3] & ((1 << primary) | (1 << alternate))) and
                spare[3] == single[3] | (1 << primary) and
                partial[3] == single[3] | (1 << alternate), "wrong last-slot switch")
    if len(cases) == 9:
        require(cases[8][3] == cases[2][3], "spare switch changed on repeat")


if __name__ == "__main__":
    try:
        require(len(sys.argv) in (2, 9, 10),
                "expected one run or single0 spare0 partial0 double0 "
                "single1 spare1 partial1 double1 [partial0]")
        reports = [check(Path(d), spare=True) for d in sys.argv[1:]]
        if len(reports) > 1:
            matrix(reports)
            print(f"spare=verified paired_boots=8 repeat={len(reports)-8}")
    except (ValueError, OSError) as exc:
        sys.exit(f"spare verification failed: {exc}")
