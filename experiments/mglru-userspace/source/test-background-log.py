#!/usr/bin/env python3
"""Mutation tests against synthetic examples or a private guest capture."""
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import re
import sys
import tempfile

from check_batch_run import verify


def example(stall):
    mode = "kswapd-stall" if stall else "kswapd-daemon"
    n, unused, expired, fallback = (0, 0, 4096, 55) if stall else (2048, 2048, 0, 0)
    pause = "PAUSED after=2\n" if stall else ""
    return f"""BATCH_BOOT synthetic
START {mode}
{pause}PRE free=2700 min=1000 low=1250 high=1500 managed=160000 bg=0 direct=0 used=600000000
ZONE start=2700 min=1000 low=3320 high=5640 managed=160000 scale=145
ZONE_END free=5700 high=5640 stable=1
STAGED generation=1 seq=16 selected=4096
BG_ROUTE generation=1 direct=0 kswapd=0
RETIRED generation=1 taken=0 isolated=0 reclaimed=0 unused=4096 expired=0 fallback=0
STAGED generation=2 seq=32 selected=4096
BG_ROUTE generation=2 direct=0 kswapd={n}
RETIRED generation=2 taken={n} isolated={n} reclaimed={n} unused={unused} expired={expired} fallback={fallback}
STOP generations=2 taken={n} reclaimed={n} error=0
BG_GLOBAL scan=2400 direct=0 direct_steal=0
BG_WORK scan=2048 steal=2048 kscan=2048 ksteal=2048 dscan=0 dsteal=0 file_delta=2048 absent=2048 anon=0 max=0 oom=0 data_ok=1
END {mode} 0
BATCH_COMPLETE failed=0
"""


def test(mode, raw):
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "serial"

        def run(text):
            path.write_text(text)
            with redirect_stdout(StringIO()):
                verify(path, mode)

        run(raw)
        lines = raw.splitlines()
        count = 0
        for i, line in enumerate(lines):
            if not line.startswith(("CROSS ", "PRE ", "ZONE ", "ZONE_END ", "STAGED ", "BG_", "PAUSED ", "RETIRED ", "STOP ")):
                continue
            changes = ["", line + "\n" + line]
            for m in re.finditer(r"(?<==)\d+", line):
                name = line[:m.start()].split()[-1][:-1]
                value = int(m[0])
                if name in ("global_bg", "max"):
                    new = -1
                elif name in ("free", "used", "start"):
                    new = 0
                elif (line.startswith("BG_GLOBAL ") and name == "scan") or name == "fallback":
                    new = int(not value)
                else:
                    new = value + 1
                changes.append(line[:m.start()] + str(new) + line[m.end():])
            for change in changes:
                try:
                    run("\n".join(lines[:i] + [change] + lines[i+1:]))
                except ValueError:
                    count += 1
                    continue
                raise RuntimeError((mode, line, change))
        print(mode, count, "mutations rejected")


if __name__ == "__main__":
    if len(sys.argv) == 1:
        for stall in (False, True):
            test("kswapd-stall" if stall else "kswapd-daemon", example(stall))
    elif len(sys.argv) == 3 and sys.argv[1] in ("kswapd-stall", "kswapd-daemon", "kswapd-cross", "kswapd-limit"):
        test(sys.argv[1], Path(sys.argv[2]).read_text())
    else:
        sys.exit("usage: test-background-log.py [kswapd-daemon|kswapd-stall|kswapd-cross|kswapd-limit serial.raw]")
