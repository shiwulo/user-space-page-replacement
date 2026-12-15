#!/usr/bin/env python3
"""Reject lost, reordered and inconsistent daemon or guest records."""
from pathlib import Path
import re
import sys
import tempfile

from check_batch_run import verify


def test(suite, raw):
    verify(raw, suite)
    lines = raw.read_text().splitlines()
    count = 0
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / "serial"
        for i, line in enumerate(lines):
            if not line.startswith(("DIRECT ", "PAUSED ", "WAVE ", "STAGED ", "RETIRED ", "STOP ", "POLICY ")):
                continue
            changes = ["", line + "\n" + line]
            for m in re.finditer(r"(?<==)\d+", line):
                if line[:m.start()].endswith("fallback=") and suite == "stream-stall" and int(m[0]):
                    value = 0
                elif line[:m.start()].endswith("seq="):
                    value = 0
                else:
                    value = int(m[0]) + 1
                changes.append(line[:m.start()] + str(value) + line[m.end():])
            for change in changes:
                path.write_text("\n".join(lines[:i] + [change] + lines[i + 1:]))
                try:
                    verify(path, suite)
                except ValueError:
                    count += 1
                    continue
                raise RuntimeError((line, change))
    print(count, "daemon mutations rejected")


if __name__ == "__main__":
    test(sys.argv[1], Path(sys.argv[2]))
