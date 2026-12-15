#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Compare four isolated pressure boots with independent seeded replay."""
import argparse
from hashlib import sha256
from pathlib import Path
import re
import sys

from check_access import host_evidence, require, ties, transcript


def digest(run, name, manifest="manifest.before"):
    actual = sha256((run / name).read_bytes()).hexdigest()
    rows = (run / manifest).read_text(encoding="ascii").splitlines()
    require([r for r in rows if r.endswith("  " + name)] == [actual + "  " + name],
            "manifest mismatch for " + name)
    return actual


def check_case(run, mode):
    common = tuple(digest(run, name) for name in (
        "bzImage", "root/init", "root/bin/mglru-ringd-fixture", "root/bin/upager-ringd",
        "root/bin/busybox", "data.raw"))
    digest(run, "root/tie-seed")
    common += (digest(run, "qemu-cpu.txt", "manifest.after"),)
    serial = digest(run, "serial.raw", "manifest.after")
    seed = (run / "root/tie-seed").read_text(encoding="ascii")
    require(re.fullmatch(r"(0|[1-9][0-9]{0,9})\n", seed), "seed file")
    lines = transcript(run / "serial.raw", mode)
    feed = ""
    if (run / "root/access-feed").exists():
        common += (digest(run, "root/access-feed"),)
        feed = (run / "root/access-feed").read_text(encoding="ascii").strip()
        require(feed in ("auto", "disabled", "all-loads", "host-linux"), "feed file")
    if feed == "host-linux":
        common += (digest(run, "host-vcpu-perf"), digest(run, "qemu-ram.json", "manifest.after"))
        digest(run, "host-perf.log", "manifest.after")
        host_evidence(run, lines)
    if (run / "qemu-memory.txt").exists() or feed == "host-linux":
        common += (digest(run, "qemu-memory.txt"),)
    waves = ties(lines, mode, int(seed), feed)
    times = [int(line.split("pressure_ns=")[1]) for line in lines
             if line.startswith("ACCESS_PRESSURE ")]
    print(f"{mode} seed={int(seed)} nominations=32,32 isolated=32,32 reclaimed=32,32 "
          f"refault=32,32 pressure_ns={times[0]},{times[1]} sha256={serial}")
    return common, serial, int(seed), waves


def compare(runs):
    require(len(runs) == 4, "four guests required")
    cases = [check_case(run, f"access-tie-cold{int(i == 3)}") for i, run in enumerate(runs)]
    common, serial, seeds, waves = zip(*cases)
    require(len(set(common)) == 1, "different kernel, workload or CPU settings")
    require(len(set(serial)) == 4, "reused transcript")
    require(seeds[0] == seeds[1] == seeds[3] != seeds[2], "seed controls")
    require(waves[0] == waves[1], "fixed seed failed to replay")
    require(all(set(a) != set(b) for a, b in zip(waves[0], waves[2])),
            "seed did not change group membership")
    require([[i + 128 for i in w] for w in waves[0]] == waves[3], "hot/cold reversal")
    print("tie_matrix=verified replay=identical different_seed=changed mirrored=exact")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runs", nargs=4, type=Path, help="cold0, repeat, reseed, cold1")
    try:
        compare(parser.parse_args().runs)
    except (ValueError, OSError) as exc:
        sys.exit(f"matrix verification failed: {exc}")
