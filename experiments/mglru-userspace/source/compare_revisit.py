#!/usr/bin/env python3
"""Compare complete single- and two-sample reuse boots in both directions."""
import contextlib
import hashlib
import io
from pathlib import Path
import re
import sys

from check_batch_run import verify
from check_repeat import check, fields


def digest(path):
    with path.open("rb") as stream:
        h = hashlib.sha256()
        for block in iter(lambda: stream.read(1 << 20), b""):
            h.update(block)
        return h.hexdigest()


def trial(run):
    serial = run / "serial.raw"
    lines = serial.read_text().splitlines()
    starts = [s for s in lines if s.startswith("START ")]
    check(len(starts) == 1, starts)
    match = re.fullmatch(r"START (qd-direct-(revisit|return)([01]))", starts[0])
    check(match, starts)
    with contextlib.redirect_stdout(io.StringIO()):
        verify(serial, match[1])
    hashes = tuple(digest(run / path) for path in
                   ("bzImage", "root/bin/mix-fixture", "root/bin/upager-quota", "data.raw"))
    # Compare observed inputs and actual class totals. The chosen masks and
    # instantaneous kernel caps are allowed to vary between boots.
    evidence = []
    for line in lines:
        if line.startswith(("QD_REGION ", "QD_YOUNG ", "QD_REARM ", "QD_EXCLUDE ",
                            "QD_CLASS ", "QD_PLAN ", "QD_RATIO ", "QD_VOLUME ", "MIX_TOUCH ")):
            evidence.append(line)
        if line.startswith("QD_STRIDE "):
            evidence.append(re.sub(r" mask=[0-9a-f]{8} ids=", " ids=", line))
    tasks = [fields(line, "phase side minor major") for line in lines if line.startswith("MIX_TASK ")]
    check(len(tasks) == 8 and evidence, match[1])

    def count(phase):
        return tuple(sum(tasks[2*phase+i][key] - tasks[i][key] for i in range(2))
                     for key in ("minor", "major"))

    return (int(match[3]), match[2]), hashes, evidence, count(1), count(3)


def compare(runs):
    data = {}
    common = None
    for run in runs:
        key, hashes, evidence, reuse, total = trial(run)
        check(key not in data, ("duplicate", key))
        if common is None:
            common = hashes
        check(common == hashes, ("different kernel, worker, daemon or disk", key))
        data[key] = (evidence, reuse, total)
    check(len(data) == 4, "both policies required in both directions")
    for high in range(2):
        baseline, first, total = data[high, "revisit"]
        retained, second, other = data[high, "return"]
        check(baseline == retained and total == other, ("unmatched", high))
        print(f"high={high} reuse_minor_major single={first} double={second} full={total}")
    print("SHA256 kernel worker daemon data", *common)


if __name__ == "__main__":
    if len(sys.argv) != 5:
        sys.exit("usage: compare_revisit.py REVISIT0 RETURN0 REVISIT1 RETURN1")
    compare(map(Path, sys.argv[1:]))
