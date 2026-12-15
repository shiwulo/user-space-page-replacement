#!/usr/bin/env python3
"""Compare a full file epoch against a failing offer-only control."""
from pathlib import Path
import sys

from check_repeat import check
from compare_restarts import collect


def compare(side, control, mapped):
    before = collect(control, "mapctl", side, 384, report_loss=True)
    after = collect(mapped, "filemap", side, 384)
    check(before[0] == after[0], "image, initial state, offer or pressure mismatch")
    check(before[1] != after[1], "identical masks")
    check(before[2] == after[2] and before[4:] == after[4:], "unmatched totals")
    check(before[3][0] == 0 and before[3][1] > 0 and after[3] == (0, 0), "early losses")
    print("side", side, "taken", after[2], "early", before[3], after[3], "all", after[4])


if __name__ == "__main__":
    if len(sys.argv) != 4 or sys.argv[1] not in ("0", "1"):
        sys.exit("usage: check_file_epoch.py 0|1 CONTROL_DIR FILEMAP_DIR")
    compare(int(sys.argv[1]), *map(Path, sys.argv[2:]))
