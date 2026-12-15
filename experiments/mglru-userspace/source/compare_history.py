#!/usr/bin/env python3
"""Compare two- and three-epoch policies only on matched two-wave inputs."""
import contextlib
import io
from pathlib import Path
import re
import sys

from check_batch_run import verify
from check_repeat import check, fields
from compare_revisit import digest


def trial(run, *, promotion=False):
    path = run / "serial.raw"
    lines = path.read_text().splitlines()
    starts = [s for s in lines if s.startswith("START ")]
    check(len(starts) == 1, starts)
    variants = "rise|stay|override|native" if promotion else "extend|second"
    m = re.fullmatch(rf"START (qd-direct-({variants})([01]))", starts[0])
    check(m, starts)
    with contextlib.redirect_stdout(io.StringIO()):
        verify(path, m[1])
    artifacts = tuple(digest(run / name) for name in
                      ("bzImage", "root/bin/mix-fixture", "root/bin/upager-quota", "data.raw"))
    inputs, masks = [], []
    for line in lines:
        if not line.startswith(("QD_REARM ", "QD_YOUNG ", "QD_REGION ", "QD_EXCLUDE ",
                                "QD_PICK ", "QD_STRIDE ", "QD_PLAN ", "QD_RATIO ", "QD_VOLUME ",
                                "QD_FEEDBACK ", "MIX_CPUS ", "MIX_PAR_DELTA ", "MIX_TOUCH ")):
            continue
        line = re.sub(r" seq=\d+ ", " ", line)
        if line.startswith(("QD_PICK gen=5 ", "QD_STRIDE gen=5 ")):
            # Only the final masks may differ. Keep IDs, flags and order.
            mask = re.search(r" mask=([0-9a-f]+)", line)
            check(mask, "missing mask")
            masks.append(mask[1])
            line = line[:mask.start()] + line[mask.end():]
        inputs.append(line)
    tasks = [fields(s, "phase side minor major") for s in lines if s.startswith("MIX_TASK ")]
    check(len(tasks) == 8 and masks, m[1])
    counts = [tuple(sum(tasks[i+j][k] - tasks[i][k] for i in range(2))
                    for k in ("minor", "major")) for j in (2, 6)]
    if promotion:
        inputs.extend(line for line in lines if line.startswith((
            "MIX_LATE ", "MIX_PRIME ", "MIX_ANON ", "MIX_ABSENT ", "MIX_DEMOTED ",
            "QD_REFS ", "QD_PATHS ", "QD_ROW ", "QD_AGE ", "QD_AGE_ANON ", "QD_TAIL ")))
    return (int(m[3]), m[2]), artifacts, inputs, masks, counts


def compare(runs):
    seen = {}
    common = None
    for run in runs:
        key, artifacts, inputs, masks, counts = trial(run)
        check(key not in seen, ("duplicate", key))
        if common is None:
            common = artifacts
        check(common == artifacts, ("artifact mismatch", key))
        seen[key] = inputs, masks, counts
    check(len(seen) == 4, "both directions and policies required")
    for high in (0, 1):
        one, old, base = seen[high, "second"]
        two, new, extended = seen[high, "extend"]
        check(one == two, ("unmatched inputs or pressure deltas", high))
        check(old != new and base[1] == extended[1], ("masks or full read", high))
        print(f"high={high} revisit/full minor-major second={base} extend={extended}")
    print("SHA256 kernel worker daemon data", *common)


if __name__ == "__main__":
    if len(sys.argv) != 5:
        sys.exit("usage: compare_history.py SECOND0 EXTEND0 SECOND1 EXTEND1")
    compare(map(Path, sys.argv[1:]))
