"""Mutation tests against a caller-supplied private serial file."""
from pathlib import Path
import re
import sys

from check_r0 import inspect


def mutations(data):
    for field in ("pure_wait_ns", "total_write_ns", "limit_ns", "wait_ns", "submitted",
                  "skip_budget", "terminal_count", "slot_epoch", "reply_consumed", "data_ok",
                  "drop_reason", "nr_slots", "consumed", "reclaimed_pages", "received", "honored"):
        match = re.search(rb"\b" + field.encode() + rb"=([0-9]+)", data)
        a, b = match.span(1)
        value = 0 if field == "total_write_ns" else int(match[1]) + 1
        yield field, data[:a] + str(value).encode() + data[b:]
    for key in (b"overrun: 0", b"commit overrun: 0", b"dropped events: 0",
                b"read events: 0", b"AFTER_TWO_SILENT", b"R0_END ok 0", b"R0_DONE"):
        yield key, data.replace(key, key + b"1", 1)
    for key in (b"reclaim_write_begin:", b"victim_req_submit:", b"victim_req_complete:",
                b"victim_reply_drop:", b"classic_userspace_isolate:", b"classic_scan_account:",
                b"reclaim_write_end:", b"DAEMON_REPLY ", b"R0_CPU 1"):
        row = next(l for l in data.splitlines(keepends=True) if key in l)
        yield key, data.replace(row, b"", 1)
        yield key, data.replace(row, row * 2, 1)


def exercise_serial(path):
    data = path.read_bytes()
    if inspect(data)["over_bound"]:
        raise ValueError("over bound")
    for i, (label, altered) in enumerate(mutations(data), 1):
        if data == altered:
            raise ValueError(("unchanged", label))
        try:
            inspect(altered)
        except (ValueError, KeyError, IndexError):
            continue
        raise AssertionError(("accepted", label))
    print(i, "mutations rejected")


if __name__ == "__main__":
    for filename in sys.argv[1:]:
        exercise_serial(Path(filename))
