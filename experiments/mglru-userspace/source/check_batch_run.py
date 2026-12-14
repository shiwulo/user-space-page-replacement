#!/usr/bin/env python3
"""Verify a complete guest serial stream, including daemon and memcg totals."""
import re
import sys
from pathlib import Path


def check(ok, context):
    if not ok:
        raise ValueError(context)


def verify(path, suite):
    large = suite == "large"
    cases = ("cold drain drain cold cold drain drain cold cold drain" if large
             else "off zero bad silent duplicate random cold drain").split()
    if suite == "file":
        cases = ["file-zero", "file"]
    lines = path.read_text(errors="replace").splitlines()
    check(not any(re.search(r"BUG:|WARNING:|Kernel panic|Oops:", s) for s in lines), path)
    records = iter(s for s in lines if s.startswith(("BATCH", "START ", "END ", "DAEMON ")))

    def take(prefix):
        line = next(records, "")
        check(line.startswith(prefix), (prefix, line))
        return line

    def fields(kind):
        line = take(kind + " mode=" + mode + " ")
        pairs = [s.split("=", 1) for s in line.split()[2:]]
        values = dict(pairs)
        check(len(values) == len(pairs), line)
        if kind == "DAEMON":
            check(re.fullmatch("[0-9a-f]{16}", values.pop("mask_digest")), line)
        return {k: int(v) for k, v in values.items()}

    take("BATCH_BOOT ")
    for mode in cases:
        check(take("START ") == "START " + mode, mode)
        daemon = fields("DAEMON") if mode != "off" else None
        b = fields("BATCH")
        n = b["rounds"]
        got = b["reclaimed"]
        if suite == "file":
            check(b["present"] + got == 8192 and b["swap"] == b["cached"] == 0, b)
        else:
            check(b["present"] + b["swap"] == (32768 if large else 8192), b)
            check(b["swap"] == got + b["cached"] and b["cached"] >= 0, b)
        check(b["target"] == (16384 if large else 128), b)
        check(b["data_ok"] == b["daemon_ok"] == 1 and b["bg"] == b["oom"] == 0, b)
        check(0 <= b["wait_ns"] <= 30000000 and 0 <= b["stalled"] <= n <= 1024, b)
        check(b["scan"] == b["picked"] >= b["isolated"] >= got == b["steal"] >= 0, b)
        check(b["received"] == b["consumed"] + b["rejected"], b)
        if daemon is not None:
            check(daemon == dict(requests=n, picks=b["picked"], rejected=b["rejected"]), b)
        if mode in ("off", "zero", "bad", "silent", "file-zero"):
            check(b["err"] == -b["rc"] == 11 and b["swap"] == b["picked"] == 0, b)
            check(n == (mode != "off") and b["consumed"] == (mode in ("zero", "file-zero")), b)
            check(b["rejected"] == (mode == "bad"), b)
            check((b["wait_ns"] == 0) == (mode == "off"), b)
            if mode in ("bad", "silent"):
                check(b["wait_ns"] >= 25000000, b)
        else:
            check(b["err"] == b["rc"] == 0 and got == b["target"], b)
            check(n == b["consumed"] > 0 and b["rejected"] == (n if mode == "duplicate" else 0), b)
        check(take("END ") == "END " + mode + " 0", mode)
    check(take("BATCH_COMPLETE ") == "BATCH_COMPLETE failed=0" and not list(records), path)
    print(path, len(cases), "cases passed")


if __name__ == "__main__":
    if len(sys.argv) != 3 or sys.argv[1] not in ("small", "large", "file"):
        sys.exit("usage: check_batch_run.py small|large|file serial.raw")
    verify(Path(sys.argv[2]), sys.argv[1])
