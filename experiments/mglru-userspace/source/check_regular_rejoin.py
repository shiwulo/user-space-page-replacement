#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Verify a mixed CPU batch on a read-only file, including close before work."""
from pathlib import Path
import re
import sys

from check_access import require, transcript
from check_access_matrix import digest
from check_access_path import PREFIX, dump_boot, stack
from check_rejoin import WORKQUEUE, _work
from check_regular import volume
from check_resident_path import INVENTORY_STACK


def check_file(mode, lines, dump):
    early = int(mode == "regular-rejoin-close")
    enabled = int(mode != "regular-rejoin-off")
    trace = int(mode != "regular-rejoin-quiet")
    command = [x for x in dump if x.startswith("Kernel command line:")]
    require(len(command) == 1, "missing kernel command")
    for key, value in (("upager_lru_rejoin", enabled), ("upager_inventory_trace", trace)):
        require([x for x in command[0].split() if x.partition("=")[0].replace("-", "_") == key]
                == [f"{key}={value}"], "wrong launch flags")
    require(len(lines) == 2 and lines[-1] == f"END {mode} 0", "unexpected guest log")
    row = re.fullmatch(r"REJOIN_FILE cgid=([1-9][0-9]*) first=16 count=8 outside=4 resync=0 refresh=2 "
                       rf"early={early} issue_ns=([1-9][0-9]*) lru={8*enabled} other_lru=0 "
                       r"stable=12 post_drain=12",
                       lines[0])
    require(row and 1 < int(row[1]) < 2**64 and int(row[2]) < 40000000, "mixed batch probe")
    cg = int(row[1])
    require([line for line in dump if "UP_PATH " in line] == [PREFIX + "enabled=1 limit=16"],
            "unexpected reclaim")
    markers = [i for i, line in enumerate(dump) if "UP_REJOIN_TEST" in line]
    require(len(markers) == 1 and dump[markers[0]] == f"UP_REJOIN_TEST ready early={early}",
            "missing post-ioctl marker")
    ready = markers[0]
    inventory = [i for i, x in enumerate(dump) if "UP_INVENTORY" in x]
    workers = [i for i, x in enumerate(dump) if "UP_REJOIN " in x]
    require(sum(x.strip() == "Call Trace:" for x in dump) == trace * (1 + enabled),
            "unexpected stack count")
    expected = [f"vmscan: UP_INVENTORY event=1 cgid={cg} seq=1 pages=8 eligible=0 off_lru=8"]
    if enabled and not early:
        expected.append(f"vmscan: UP_INVENTORY event=2 cgid={cg} seq=4 pages=8 eligible=8 off_lru=0")
    require([dump[i] for i in inventory] == (expected if trace else []), "file recheck failed")
    require(len(workers) == 2 * trace * enabled, "unexpected LRU work count")
    if trace:
        end = workers[0] if enabled else ready
        require(inventory[0] < end, "inventory order")
        stack(dump[inventory[0]+1:end], INVENTORY_STACK)
    if enabled and trace:
        start, finish = workers
        require(start < ready < finish and (early or finish < inventory[1]),
                "close or refresh outside pending work")
        elapsed = _work(dump, start, finish, 1, cg, 2, 8, 255)
        require(ready < dump.index(WORKQUEUE, start, finish), "worker ran before probe marker")
        kept = int(dump[finish].split(" kept=")[1].split()[0])
        require(kept >= 4 and elapsed > int(row[2]), "batch lost an unrelated reference")
        return f"kept={kept} worker_ns={elapsed} early={early}"
    return f"enabled={enabled} trace={trace}"


def verify_file(run):
    for name in ("bzImage", "root/init", "root/run-case", "root/bin/regular-rejoin",
                 "root/bin/busybox", "volume/pages.bin", "initrd.gz", "data.raw"):
        digest(run, name)
    for name in ("serial.raw", "kernel.dump"):
        digest(run, name, "manifest.after")
    cfg = re.fullmatch(r"(regular-rejoin(?:-close|-off|-quiet)?) (0|[1-9][0-9]{0,9})\n",
                       (run / "root/run-case").read_text("ascii"))
    require(cfg and int(cfg[2]) < 2**32, "unknown regular file test")
    serial = (run / "serial.raw").read_text("ascii").splitlines()
    dump = (run / "kernel.dump").read_text("ascii").splitlines()
    dump_boot(serial, dump)
    volume(dump)
    summary = check_file(cfg[1], transcript(run / "serial.raw", cfg[1]), dump)
    return f"PASS {cfg[1]} stable=12 other_lru=0 {summary}"


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("usage: check_regular_rejoin.py RUN")
    try:
        print(verify_file(Path(sys.argv[1])))
    except (OSError, ValueError) as exc:
        sys.exit(f"FAIL {exc}")
