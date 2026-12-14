#!/usr/bin/env python3
"""Exercise the guest verifier on recorded native and policy swap results."""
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
            if not line.startswith(("WAITS ", "RESELECT ", "SWAP", "POINT ", "ACCOUNT ", "PAGEOUT ", "STAGED ", "RETIRED ", "STOP ")):
                continue
            changes = ["", line + "\n" + line]
            for m in re.finditer(r"(?<==)\d+", line):
                # Counts without an independent exact reference get an out-of-range value.
                if line[:m.start()].endswith(("fallback=", "seq=")):
                    continue
                changes.append(line[:m.start()] + "999999999" + line[m.end():])
            for change in changes:
                tmp.write_text("\n".join(lines[:i] + [change] + lines[i + 1:]))
                try:
                    verify(tmp, mode)
                except ValueError:
                    count += 1
                    continue
                raise RuntimeError((line, change))
    print(count, "swap mutations rejected")


if __name__ == "__main__":
    test(sys.argv[1], Path(sys.argv[2]))
