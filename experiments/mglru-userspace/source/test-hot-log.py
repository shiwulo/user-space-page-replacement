#!/usr/bin/env python3
"""Check that changing the subset, FIFO attribution or daemon totals fails."""
from pathlib import Path
import re
import sys
import tempfile

from check_batch_run import verify


def test(mode, path):
    verify(path, mode)
    lines = path.read_text().splitlines()
    count = 0
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory) / "serial"
        for i, line in enumerate(lines):
            if not line.startswith(("TRANSFER ", "RESELECT ", "WAITS ", "ANON_", "SWAP", "PAGEOUT ", "ACCOUNT ", "POINT ", "HOT", "AGED ", "CHAIN ", "STAGED ", "RETIRED ", "STOP ",
                                    "DEACTIVATE ", "FOLLOW ", "EXPIRED ")):
                continue
            changes = ["", line + "\n" + line]
            for m in re.finditer(r"(?<==)\d+", line):
                field = line[:m.start()]
                if line.startswith("TRANSFER ") and field.endswith(("automatic=", "queued=")):
                    new = 2 if field.endswith("automatic=") else 0
                elif mode in ("swap-cascade", "swap-pipe") and field.endswith(("fallback=", "events=", "busy=", "retire=", "seq=")):
                    new = -1
                elif field.endswith("fallback="):
                    new = -1 if mode == "swap-hot" else int(not int(m[0]))
                elif field.endswith("odd="):
                    new = 8193
                else:
                    new = int(m[0]) + 1
                changes.append(field + str(new) + line[m.end():])
            for change in changes:
                tmp.write_text("\n".join(lines[:i] + [change] + lines[i + 1:]))
                try:
                    verify(tmp, mode)
                except ValueError:
                    count += 1
                    continue
                raise RuntimeError((line, change))
    print(count, "mutations rejected")


if __name__ == "__main__":
    test(sys.argv[1], Path(sys.argv[2]))
