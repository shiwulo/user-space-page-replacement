#!/usr/bin/env python3
"""Pair file activation controls with matching queues and pressure outcomes."""
from pathlib import Path
import sys

from check_repeat import check
from compare_history import trial


def compare(runs):
    seen = {}
    common = None
    for run in runs:
        key, artifacts, inputs, masks, counts = trial(run, promotion=True)
        check(key not in seen, ("duplicate", key))
        if common is None:
            common = artifacts
        check(common == artifacts, ("artifact mismatch", key))
        seen[key] = inputs, masks, counts
    check(len(seen) == 4, "both directions and policies required")
    policies = {key[1] for key in seen}
    check(policies in ({"rise", "stay"}, {"override", "native"}), "mixed controls")
    control, action = ("stay", "rise") if "rise" in policies else ("native", "override")
    for high in (0, 1):
        unchanged, promoted = seen[high, control], seen[high, action]
        for field, a, b in zip(("inputs and outcomes", "masks", "faults"), unchanged, promoted):
            check(a == b, ("unmatched", high, field))
        # The individual verifiers require the same frame within each boot,
        # and check both the page flag and net active-file count.
        print(f"normal={high} offset=1024 {control}_active=0 {action}_active=1 faults={promoted[-1]}")
    print("SHA256 kernel worker daemon data", *common)


if __name__ == "__main__":
    if len(sys.argv) != 5:
        sys.exit("usage: compare_promote.py STAY0 RISE0 STAY1 RISE1")
    compare(map(Path, sys.argv[1:]))
