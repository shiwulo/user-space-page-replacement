#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Compare a pause alone, a new young-bit window alone, and both together."""
from pathlib import Path
import sys

from check_access import draw, require
from check_regular_short import check, pair


def matrix(cases):
    """Compare user-confirmed slots. The separate native loss need not be reproducible."""
    if len(cases) == 2:
        require(all(row[4] == "reheat" for row in cases), "expected reheat0 and reheat1")
        pair(*cases)
        return
    require(len(cases) in (6, 7, 9), "expected six cooling runs, optional repeat and reheat pair")
    order = [(cold, mode) for cold in (0, 1) for mode in ("rest", "steady", "cool")]
    order.extend(((0, "cool"), (0, "reheat"), (1, "reheat")))
    require([(row[0], row[4]) for row in cases] == order[:len(cases)], "cooling case order")
    require(len({row[2] for row in cases}) == len(cases) and all(row[1] == cases[0][1]
            for row in cases), "repeated boot or mixed build")
    for a, b in zip(cases[:3], cases[3:6]):
        pair(a, b)
    for cold in (0, 1):
        rest, steady, cool = (row[3] for row in cases[3*cold:3*cold+3])
        require(len(rest) == len(cool) == 4 and rest == steady and rest[:3] == cool[:3],
                "changed historical candidates or control victims")
        # In file-offset coordinates, derive the tie once more using only
        # first-wave losses, without the daemon's selected-slot sequence.
        pool = [i for i in range(256*cold, 256*cold+16) if not (rest[0] >> i & 1)]
        require(len(pool) == 15 and rest[-1].bit_count() == 127 and cool[-1].bit_count() == 128
                and rest[-1] ^ cool[-1] == 1 << draw(pool, 23, 1)[0],
                "the single added victim is not the replayed cooled page")
        if len(cases) == 9:
            require(cases[7+cold][3] == rest, "reheating did not reject only the added slot")
    if len(cases) >= 7:
        require(cases[2][3] == cases[6][3], "cooling selection changed on repeat")


if __name__ == "__main__":
    try:
        require(len(sys.argv) in (2, 3, 7, 8, 10),
                "expected one run, a reheat pair or a six/seven/nine run cooling matrix")
        reports = [check(Path(d), cooling=True) for d in sys.argv[1:]]
        if len(reports) > 1:
            matrix(reports)
            if len(reports) == 2:
                print("reheat=verified paired_boots=2")
            else:
                suffix = " reheat=2" if len(reports) == 9 else ""
                print(f"cooling=verified paired_boots=6 repeat={int(len(reports) >= 7)}{suffix}")
    except (ValueError, OSError) as exc:
        sys.exit(f"cooling verification failed: {exc}")
