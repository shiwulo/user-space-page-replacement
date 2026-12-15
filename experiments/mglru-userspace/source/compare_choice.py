#!/usr/bin/env python3
"""Pair single- and dual-table four-vCPU boots with matching page queues."""
import contextlib
import io
from pathlib import Path
import re
import sys

from check_batch_run import verify
from check_repeat import check, fields
from compare_revisit import digest


def trial(run):
    path = run / "serial.raw"
    lines = path.read_text().splitlines()
    starts = [s for s in lines if s.startswith("START ")]
    check(len(starts) == 1, starts)
    m = re.fullmatch(r"START (qd-direct-(four|spread)([01]))", starts[0])
    check(m, starts)
    with contextlib.redirect_stdout(io.StringIO()):
        verify(path, m[1])
    artifacts = tuple(digest(run / name) for name in
                      ("bzImage", "root/bin/mix-fixture", "root/bin/upager-quota", "data.raw"))
    # Sequence numbers depend on bind order. Each individual checker
    # already enforces the generation and sequence invariants.
    inputs = [re.sub(r" seq=\d+ ", " ", s) for s in lines if s.startswith((
        "QD_REARM ", "QD_YOUNG ", "QD_REGION ", "QD_EXCLUDE ", "QD_STRIDE ",
        "QD_PICK ", "QD_PLAN ", "QD_RATIO ", "QD_VOLUME ", "MIX_TOUCH ", "MIX_CPUS "))]
    tasks = [fields(s, "phase side minor major") for s in lines if s.startswith("MIX_TASK ")]
    check(len(tasks) == 8 and inputs, m[1])
    counts = [tuple(tasks[i+6][k] - tasks[i][k] for k in ("minor", "major")) for i in range(2)]
    return (int(m[3]), m[2]), artifacts, inputs, counts


def compare(runs):
    seen = {}
    common = None
    for run in runs:
        key, artifacts, inputs, counts = trial(run)
        check(key not in seen, ("duplicate", key))
        if common is None:
            common = artifacts
        check(common == artifacts, ("artifact mismatch", key))
        seen[key] = inputs, counts
    check(len(seen) == 4, "both directions and policies required")
    for high in (0, 1):
        one, base = seen[high, "spread"]
        two, choice = seen[high, "four"]
        check(one == two, ("queue or sampling mismatch", high))
        print(f"high={high} full_read_minor_major adaptive={base} file_first={choice}")
    print("SHA256 kernel worker daemon data", *common)


if __name__ == "__main__":
    if len(sys.argv) != 5:
        sys.exit("usage: compare_choice.py SPREAD0 FOUR0 SPREAD1 FOUR1")
    compare(map(Path, sys.argv[1:]))
