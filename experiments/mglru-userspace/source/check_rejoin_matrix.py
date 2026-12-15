#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Compare three resident boots with rejoin off, rejoin on and owner-local drain."""
import argparse
from pathlib import Path
import re
import sys

from check_access import csv, require
from check_resident import verify_run


def inputs(run, mode):
    """Compare the launcher's named inputs after verify_run checked individual hashes."""
    require((run / "lru-rejoin").read_text("ascii") == f"{mode}\n", "missing rejoin setting")
    command = [line.split()[3:] for line in (run / "access.dump").read_text("ascii").splitlines()
               if line.startswith("Kernel command line:")]
    require(len(command) == 1, "expected one kernel command line")
    flags = [arg for arg in command[0] if arg.partition("=")[0].replace("-", "_")
             == "upager_lru_rejoin"]
    require(flags == [f"upager_lru_rejoin={mode}"], "missing or inconsistent rejoin boot flag")

    # initrd includes local-drain. Compare its binaries individually. The
    # initial swap digest is compared before the guest formats that disk.
    shared = {}
    for manifest, excluded in (
            ("manifest.before", {"initrd.gz", "root/local-drain", "lru-rejoin"}),
            ("manifest.after", {"serial.raw", "access.dump", "host-perf.log"})):
        seen = set()
        for line in (run / manifest).read_text("ascii").splitlines():
            row = re.fullmatch(r"([0-9a-f]{64})  (.+)", line)
            require(row and row[2] not in seen, f"invalid or duplicate entry in {manifest}")
            seen.add(row[2])
            if row[2] not in excluded:
                shared[manifest, row[2]] = row[1]
    return shared, [arg for arg in command[0] if arg not in flags]


def verify_matrix(kind, off_dir, on_dir, local_dir):
    runs = (off_dir, on_dir, local_dir)
    cases = [verify_run(kind, run) for run in runs]
    off, on, local = cases
    require([(r["rejoin"], r["drain"]) for r in cases] == [(0, 0), (1, 0), (1, 1)],
            "expected OFF, ON, LOCAL in order")
    require(len({r["boot"] for r in cases}) == 3, "reused boot")
    require(len({(r["feed"], r["seed"], r["period"]) for r in cases}) == 1,
            "different feed, seed or duration")
    baseline = inputs(off_dir, 0)
    require(inputs(on_dir, 1) == baseline == inputs(local_dir, 1),
            "different binaries, disks or machine settings")

    # verify_run has already replayed the slot order and checked every
    # nomination against DONE and mincore. Compare each wave separately.
    require(off["masks"] == on["masks"] == local["masks"], "different per-wave victims")
    gap = off["missing"][-1]
    require(not off["work_ns"] and gap > 0 and off["refs"] + gap == 96,
            "OFF must retain a measured gap at the final refresh")
    require(on["refs"] == 96 and on["missing"][-1] == 0 and
            len(on["work_ns"]) == 3 and all(t > 0 for t in on["work_ns"]) and
            [i for i, n in enumerate(on["missing"]) if n] == on["epochs"],
            "ON must complete three nonempty rejoin requests")
    require(local["refs"] == 96 and not any(local["missing"]) and not local["work_ns"],
            "LOCAL must recover every identity without asynchronous work")
    return cases


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kind", choices=("quick", "minute"))
    for name in ("OFF", "ON", "LOCAL"):
        parser.add_argument(name.lower(), type=Path, metavar=name)
    args = parser.parse_args(argv)
    try:
        off, on, local = verify_matrix(args.kind, args.off, args.on, args.local)
    except (OSError, ValueError) as exc:
        print("FAIL", exc, file=sys.stderr)
        return 1
    print(f"PASS rejoin_matrix={args.kind} feed={on['feed']} seed={on['seed']} "
          f"refaults_off_on_local={csv([off['refs'], on['refs'], local['refs']])} "
          f"off_remaining={off['missing'][-1]} on_moved={csv(n for n in on['missing'] if n)} "
          f"work_ns={csv(on['work_ns'])} local_requests=0 same_victims=96")
    return 0


if __name__ == "__main__":
    sys.exit(main())
