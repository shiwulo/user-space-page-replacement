#!/usr/bin/env python3
"""Replay the matched initial, inherit and tune guests in that order."""
import contextlib
import hashlib
import io
from pathlib import Path
import re
import sys

from check_batch_run import ReadbackLoss, verify
from check_repeat import check


def collect(directory, case, side, target=256, *, report_loss=False):
    raw = (directory / "serial.raw").read_text()
    suite = f"qd-direct-{case}{side}"
    with contextlib.redirect_stdout(io.StringIO()):
        try:
            verify(directory / "serial.raw", suite)
        except ReadbackLoss as error:
            if not report_loss:
                raise
            print(suite, "FAILED third generation readback", error, file=sys.stderr)
    before, rest = raw.split("MIX_THIRD ")
    pressure, ticket = rest.split("MIX_RESTART_LOG ")
    image = hashlib.sha256((directory / "bzImage").read_bytes()).hexdigest()
    state = [s for s in before.splitlines()
             if s.startswith(("MIX_ANON ", "MIX_ABSENT ", "MIX_DEMOTED ", "MIX_SCOPE_STATE point=2 "))]
    candidates = [s for s in ticket.splitlines()
                  if s.startswith(("QD_STRIDE ", "QD_REGION ", "QD_YOUNG "))]
    offers = [re.sub(r" mask=[0-9a-f]+ ids=", " ids=", s) for s in candidates]
    check(len(state) == 170 and len(offers) == 256, suite)
    limits = re.match(r"side=\d before=(\d+) limit=(\d+) after=(\d+)", pressure)
    start, limit, end = map(int, limits.groups())
    counts = tuple(map(int, re.findall(r"(?m)^QD_CLASS .*? taken=(\d+)", ticket)))
    work = [(int(a), int(b)) for a, b in re.findall(
        rf"(?m)^MIX_TASK phase=\d side={1-side} minor=(\d+) major=(\d+)", ticket)]
    delta = [(a-work[0][0], b-work[0][1]) for a, b in work]
    check(len(counts) == len(work) == 4 and start-limit == target*4096, suite)
    return (image, state, offers, start, limit), candidates, counts, delta[1], delta[-1], limit-end


def compare(side, directories):
    cases = ("initial", "inherit", "tune")
    rows = [collect(path, case, side) for path, case in zip(directories, cases, strict=True)]
    base, saved, tuned = rows
    check(base[0] == saved[0] == tuned[0], "image, state, offer order or pressure mismatch")
    check(base[1] != saved[1] == tuned[1], "expected only history to change masks")
    check(base[2] == saved[2] and base[4:] == saved[4:], "unmatched history totals")
    check(all(base[3]) and saved[3] == tuned[3] == (0, 0), "early readback")
    check(0 <= tuned[5] < saved[5] and 256 <= tuned[2][1] < saved[2][1], "excess reclaim")
    for case, row in zip(cases, rows):
        print(case, side, "taken", row[2], "early", row[3], "all", row[4], "below_limit_bytes", row[5])


if __name__ == "__main__":
    if len(sys.argv) != 5 or sys.argv[1] not in ("0", "1"):
        sys.exit("usage: compare_restarts.py 0|1 INITIAL_DIR INHERIT_DIR TUNE_DIR")
    compare(int(sys.argv[1]), list(map(Path, sys.argv[2:])))
