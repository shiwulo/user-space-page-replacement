#!/usr/bin/env python3
"""Validate a preselected percentage and compare against a fixed 80% control."""
from pathlib import Path
import re
import sys

from check_repeat import check
from compare_restarts import collect
from plan_restart import calibrate, fit


def compare(side, scale, training, planned, control):
    target = {"low": 192, "high": 384}[scale]
    predicted = fit(calibrate(training, side), target)
    base = collect(training, "inherit", side)
    fit_row = collect(planned, "fit"+scale, side, target)
    fixed = collect(control, "fixed"+scale, side, target, report_loss=True)
    check(fit_row[:2] == fixed[:2], "control differs in starting state, candidates or pressure")
    check(base[0][:-1] == fit_row[0][:-1] and base[1] == fit_row[1],
          "calibration state or candidate shift")
    log = (planned / "serial.raw").read_text().split("MIX_RESTART_LOG ")[1]
    volume = int(re.search(r"QD_VOLUME gen=1 percent=(\d+)", log)[1])
    check(volume == predicted[-1], "plan differs from calibration")
    actual = fit_row[2][1]-target, fit_row[2][0], log.count("QD_ROW "), volume
    check(fit_row[5] == actual[0]*4096 and fixed[5] == (fixed[2][1]-target)*4096,
          "excess does not match charge")
    print("side", side, "target", target, "predicted", predicted, "actual", actual,
          "fixed excess", fixed[5]//4096, "all faults", fit_row[4], fixed[4])


if __name__ == "__main__":
    if len(sys.argv) != 6 or sys.argv[1] not in ("0", "1") or sys.argv[2] not in ("low", "high"):
        sys.exit("usage: check_restart_plan.py 0|1 low|high INHERIT_DIR PLANNED_DIR FIXED_DIR")
    compare(int(sys.argv[1]), sys.argv[2], *map(Path, sys.argv[3:]))
