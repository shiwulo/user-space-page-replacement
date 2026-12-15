#!/usr/bin/env python3
"""Choose an initial volume from an independently replayed calibration boot."""
import contextlib
import io
from pathlib import Path
import re
import sys

from check_batch_run import verify
from check_quota_daemon import amounts
from check_repeat import check


def fit(rows, target):
    """Hold the offered budgets and caps fixed. Stop at the first sufficient prefix."""
    check(1 <= target <= 1536, "file target")
    candidates = []
    for volume in range(50, 101):
        anon = files = 0
        for index, (budget, cap_a, cap_f) in enumerate(rows, 1):
            a, f = amounts("tail-half", budget, 12, volume)
            if budget <= min(cap_f, 1536-files):
                a, f = 0, budget
            if a > cap_a or f > cap_f or anon+a > 1536 or files+f > 1536:
                break
            anon += a
            files += f
            if files >= target:
                candidates.append((files-target, anon, index, volume))
                break
    check(candidates, "no feasible observed prefix")
    return min(candidates)


def calibrate(directory, side):
    with contextlib.redirect_stdout(io.StringIO()):
        verify(directory / "serial.raw", f"qd-direct-inherit{side}")
    log = (directory / "serial.raw").read_text().split("MIX_RESTART_LOG ")[1]
    rows = []
    for line in log.splitlines():
        if line.startswith("QD_ROW "):
            r = dict(re.findall(r"(\w+)=(\d+)", line))
            rows.append((int(r["before_anon"])+int(r["before_file"]),
                         int(r["cap_anon"]), int(r["cap_file"])))
    check(rows, "empty calibration")
    return rows


if __name__ == "__main__":
    if len(sys.argv) < 4 or sys.argv[1] not in ("0", "1"):
        sys.exit("usage: plan_restart.py 0|1 INHERIT_DIR TARGET_PAGES ...")
    rows = calibrate(Path(sys.argv[2]), int(sys.argv[1]))
    for arg in sys.argv[3:]:
        excess, anon, count, volume = fit(rows, int(arg))
        print(f"target={arg} --start-percent {volume} predicted_excess={excess} anon={anon} rows={count}")
