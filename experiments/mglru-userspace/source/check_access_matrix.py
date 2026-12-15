#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Replay seeded pressure runs and optionally check same-boot kernel returns."""
import argparse
from hashlib import sha256
from pathlib import Path
import re
import sys

from check_access import TAGGED, host_evidence, require, ties, transcript
from check_access_path import verify_dump


def digest(run, name, manifest="manifest.before"):
    actual = sha256((run / name).read_bytes()).hexdigest()
    rows = (run / manifest).read_text(encoding="ascii").splitlines()
    require([r for r in rows if r.endswith("  " + name)] == [actual + "  " + name],
            "manifest mismatch for " + name)
    return actual


def check_case(run, mode, expected_feed=None, boots=None):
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
        feed_hash = digest(run, "root/access-feed")
        feed = (run / "root/access-feed").read_text(encoding="ascii").strip()
        require(feed in ("auto", "disabled", "all-loads", "host-linux", *TAGGED), "feed file")
        if expected_feed is None:
            common += (feed_hash,)
    if expected_feed is not None:
        require(feed == expected_feed and feed in TAGGED, "unexpected comparison arm")
        digest(run, "initrd.gz")
    if feed == "host-linux" or feed in TAGGED:
        common += (digest(run, "host-vcpu-perf"), digest(run, "qemu-ram.json", "manifest.after"))
        digest(run, "host-perf.log", "manifest.after")
        host_evidence(run, lines, tagged=feed in TAGGED)
    if (run / "qemu-memory.txt").exists() or feed == "host-linux" or feed in TAGGED:
        common += (digest(run, "qemu-memory.txt"),)
    waves = ties(lines, mode, int(seed), feed)
    if boots is not None:
        require(feed in TAGGED, "path check requires tagged host feed")
        digest(run, "access.dump", "manifest.after")
        boot = verify_dump((run / "serial.raw").read_text("ascii").splitlines(),
                           (run / "access.dump").read_text("ascii").splitlines())
        require(boot not in boots, "reused boot")
        boots.add(boot)
        print("kernel_path=verified first_stacks=4 claims=3,4 charge_returned=32,32")
    times = [int(line.split("pressure_ns=")[1]) for line in lines
             if line.startswith("ACCESS_PRESSURE ")]
    print(f"{mode} seed={int(seed)} nominations=32,32 isolated=32,32 reclaimed=32,32 "
          f"refault=32,32 pressure_ns={times[0]},{times[1]} sha256={serial}")
    return common, serial, int(seed), waves


def check_effect(shadow, protected, first):
    aliases = set(range(first, first + 8))
    require(len(shadow) == len(protected) == 2, "missing pair")
    hits = []
    for before, after in zip(shadow, protected):
        require(len(set(before)) == len(set(after)) == 32, "incomplete or duplicate victims")
        require(set(before) != set(after), "same victim set")
        require(aliases.isdisjoint(after), "reclaimed a protected hot page")
        hits.append(len(aliases.intersection(before)))
    require(hits[0] > 0, "no effect on first-wave hot victims")
    return hits


def compare_protection(runs, require_path=False):
    """Pair the same load and seed, reverse the regions, then change seed."""
    require(len(runs) == 6, "expected three shadow/protect pairs")
    boots = set() if require_path else None
    cases = [check_case(run, f"access-tie-cold{int(i in (2, 3))}", TAGGED[i % 2], boots)
             for i, run in enumerate(runs)]
    common, serial, seeds, waves = zip(*cases)
    require(len(set(common)) == 1 and len(set(serial)) == len(runs),
            "different builds or reused transcript")
    require(seeds[0] == seeds[1] == seeds[2] == seeds[3] != seeds[4] == seeds[5], "seed controls")
    for arm in (0, 1):
        require([[i + 128 for i in w] for w in waves[arm]] == waves[arm + 2], "alias reversal")
        require(all(set(x) != set(y) for x, y in zip(waves[arm], waves[arm + 4])), "reseed")
    total = 0
    for i in range(0, 6, 2):
        hits = check_effect(waves[i], waves[i + 1], 8192 + 128 * (i == 2))
        total += sum(hits)
        print(f"pair={i // 2 + 1} seed={seeds[i]} shadow_hot={hits[0]},{hits[1]} protected_hot=0,0")
    print(f"host_protection=verified reclaimed_per_arm=192 shadow_hot={total} protected_hot=0")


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
    parser.add_argument("--protection", action="store_true",
                        help="three shadow/protect pairs for cold0, cold1, cold0 reseeded")
    parser.add_argument("--require-path", action="store_true",
                        help="require a distinct kernel dump for every protection boot")
    parser.add_argument("--path-case", choices=("access-tie-cold0", "access-tie-cold1"),
                        help="verify one tagged boot with its kernel dump")
    parser.add_argument("runs", nargs="+", type=Path, help="default order is cold0, repeat, reseed, cold1")
    try:
        args = parser.parse_args()
        if args.path_case:
            require(not args.protection and len(args.runs) == 1, "one tagged boot required")
            run = args.runs[0]
            feed = (run / "root/access-feed").read_text("ascii").strip()
            check_case(run, args.path_case, feed, set())
        elif args.protection:
            compare_protection(args.runs, args.require_path)
        else:
            require(not args.require_path, "use --require-path with --protection")
            compare(args.runs)
    except (ValueError, OSError) as exc:
        sys.exit(f"matrix verification failed: {exc}")
