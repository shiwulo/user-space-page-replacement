#!/usr/bin/env python3
"""Explain final file-set differences in four-generation PTE trials.

Diagnostic only. A complete guest log and a valid file FIFO are required.
Use check_batch_run.py for the outcome of the full trial.
"""
import re
import sys
from pathlib import Path

from check_repeat import check
from check_stride import delta_reads, history, read_stride


def audit(raw):
    lines = raw.splitlines()
    starts = [line for line in lines if line.startswith("START ")]
    check(len(starts) == 1, "single trial required")
    match = re.fullmatch(r"START qd-direct-(allpte|delta)([01])", starts[0])
    check(match and lines.count("END " + starts[0][6:] + " 0") == 1 and
          lines.count("BATCH_COMPLETE failed=0") == 1, "incomplete guest")
    delta, high = match[1] == "delta", int(match[2])
    logs = re.split(r"(?m)^MIX_SCOPE_LOG side=([01])$", raw)
    check(len(logs) == 5 and logs[1::2] == ["0", "1"], "scope order")
    for side, log in enumerate(logs[2::2]):
        picks = re.findall(r"(?m)^QD_PICK gen=4 name=(file|active) window=([0-3]) .* mask=([0-9a-f]{128})$", log)
        check([(name, int(w)) for name, w, _ in picks] ==
              [(name, w) for name in ("file", "active") for w in range(4)], "pick order")
        records = iter(line for line in log.splitlines()
                       if line.startswith(("QD_EXCLUDE gen=4 ", "QD_STRIDE gen=4 ")))

        def take(prefix):
            line = next(records, "")
            check(line.startswith(prefix), prefix)
            return line

        fifo, _, _ = read_stride(take, 4, side, [p[2] for p in picks], bitmap=True,
                                 high=high, mapped=True, sample_file=True,
                                 delta_file=delta, previous_file=None)
        check(next(records, None) is None, "extra file records")
        consumed = re.findall(r"(?m)^QD_CLASS gen=4 name=file selected=1536 taken=(\d+) ", log)
        check(len(consumed) == 1 and int(consumed[0]) <= len(fifo), "consumption")
        prefix = set(fifo[:int(consumed[0])])
        chunks = re.findall(rf"(?m)^MIX_ABSENT side={side} start=(\d+) mask=([0-9a-f]{{128}})$", logs[0])
        check([int(start) for start, _ in chunks] == list(range(0, 8192, 512)), "absence order")
        absent = {int(start) + 64*k + b for start, bits in chunks for k in range(8)
                  for b in range(64) if int(bits[16*k:16*k+16], 16) >> b & 1}
        reads = 192 if high == side else 48
        last = {(p//16)*16 + (p + (8 if delta else 0)) % 16 for p in history(side, reads)}
        all_reads = delta_reads(side, 4, high) if delta else last
        check(f"MIX_TOUCH side={side} stride=0 reads={reads} lost={len(absent & last)}" in lines,
              "last-phase loss")
        print(f"side={side} absent={len(absent)} taken={len(prefix)} "
              f"outside_prefix={sorted(absent-prefix)} retained_prefix={sorted(prefix-absent)} "
              f"outside_selection={sorted(absent-set(fifo))} "
              f"read_absent={sorted(all_reads & absent)} latest_absent={sorted(last & absent)}")


if __name__ == "__main__":
    audit(Path(sys.argv[1]).read_text())
