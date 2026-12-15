#!/usr/bin/env python3
"""Reject missing, duplicated or corrupted pressure and contention records."""
from contextlib import redirect_stdout
import io
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from check_batch_run import verify


def run(path, mode):
    lines = path.read_text().splitlines()
    count = 0
    with TemporaryDirectory() as directory, redirect_stdout(io.StringIO()):
        tmp = Path(directory) / "serial"
        verify(path, mode)
        for i, line in enumerate(lines):
            if not line.startswith(("BUSY ", "COLD ", "CONTENTION ", "DIRECT ", "HANDOFF_COMPLETE ")):
                continue
            variants = ["", line + "\n" + line]
            for m in re.finditer(r"(?<==)\d+", line):
                # A nonzero miss count has no fixed ratio to actual pages.
                if mode == "busy" and line[:m.start()].endswith("misses="):
                    new = "-1"
                else:
                    new = str(int(m[0]) + 1)
                variants.append(line[:m.start()] + new + line[m.end():])
            for variant in variants:
                tmp.write_text("\n".join(lines[:i] + [variant] + lines[i + 1:]))
                try:
                    verify(tmp, mode)
                except ValueError:
                    count += 1
                else:
                    raise RuntimeError((mode, line, variant))
    if not count:
        raise RuntimeError("no pressure records")
    return count


if __name__ == "__main__":
    if len(sys.argv) != 3 or sys.argv[1] not in ("busy", "hint", "stream", "stream-stall"):
        sys.exit("usage: test-contention-log.py busy|hint|stream|stream-stall serial.raw")
    print(run(Path(sys.argv[2]), sys.argv[1]), "mutations rejected")
