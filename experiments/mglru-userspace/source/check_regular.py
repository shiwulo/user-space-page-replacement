#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Check a read-only ext4 guest or four same-build file-only pressure boots."""
from pathlib import Path
import re
import sys

from check_access import require, ties, transcript
from check_access_matrix import digest
from check_access_path import PREFIX, dump_boot, verify_dump


SCOPE = ("REGULAR_SCOPE status=verified offset=4096 anon=0 file=64 eligible=64 young=64 "
         "ring=64 delta=1 nid=EINVAL bounds=EINVAL eof=EINVAL private=EINVAL "
         "anon_map=EINVAL block=EINVAL repeat=EBUSY extend=EBUSY revoked=ESTALE")


def volume(dump):
    """Match the mounted read-only filesystem to the unmounted image."""
    rows = [x for x in dump if x.startswith("EXT4-fs (vdb): ")]
    require(len(rows) == 2, "missing or unexpected ext4 events")
    mounted = re.fullmatch(
        r"EXT4-fs \(vdb\): mounted filesystem ([0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}) "
        r"ro without journal\..*", rows[0])
    require(mounted and rows[1] == f"EXT4-fs (vdb): unmounting filesystem {mounted[1]}.",
            "expected the same read-only volume throughout")
    return mounted[1]


def check(run):
    for name in ("root/run-case", "initrd.gz", "data.raw"):
        digest(run, name)
    common = tuple(digest(run, name) for name in
                   ("root/init", "bzImage", "root/bin/busybox", "volume/pages.bin"))
    case = re.fullmatch(r"(regular-(?:scope|cold[01])) (0|[1-9][0-9]{0,9})\n",
                        (run / "root/run-case").read_text("ascii"))
    require(case and int(case[2]) < 2**32, "invalid run case")
    mode, seed = case[1], int(case[2])
    serial_hash = digest(run, "serial.raw", "manifest.after")
    digest(run, "kernel.dump", "manifest.after")
    serial = (run / "serial.raw").read_text("ascii").splitlines()
    dump = (run / "kernel.dump").read_text("ascii").splitlines()
    volume(dump)
    lines = transcript(run / "serial.raw", mode)
    if mode == "regular-scope":
        digest(run, "root/bin/regular-scope")
        dump_boot(serial, dump)
        require([x for x in dump if "UP_PATH " in x] == [PREFIX + "enabled=1 limit=16"],
                "unexpected reclaim during scope check")
        require(lines == [SCOPE, "END regular-scope 0"], "scope controls")
        print(SCOPE, "sha256=" + serial_hash)
        return None
    common += tuple(digest(run, "root/bin/" + name)
                    for name in ("mglru-ringd-fixture", "upager-ringd"))
    waves = ties(lines, mode, seed, regular=True)
    boot = verify_dump(serial, dump)
    times = [int(line.split("pressure_ns=")[1]) for line in lines
             if line.startswith("ACCESS_PRESSURE ")]
    print(f"{mode} seed={seed} anon=0 file=256 nominated=32,32 isolated=32,32 "
          f"reclaimed=32,32 hot=0,0 refault=32,32 charge_returned=32,32 "
          f"pressure_ns={times[0]},{times[1]} sha256={serial_hash}")
    return mode, common, boot, seed, waves


def matrix(cases):
    require(len(cases) == 4 and all(cases), "need four pressure runs")
    modes, common, boots, seeds, waves = zip(*cases)
    require(modes == ("regular-cold0",) * 3 + ("regular-cold1",), "wrong order")
    require(len(set(boots)) == 4 and len(set(common)) == 1, "reused boot or build mismatch")
    require(seeds[0] == seeds[1] == seeds[3] != seeds[2], "seed controls")
    require(waves[0] == waves[1], "decision not reproducible")
    require(all(set(x) != set(y) for x, y in zip(waves[0], waves[2])), "reseed had no effect")
    require([[i + 128 for i in wave] for wave in waves[0]] == waves[3], "hot/cold reversal")
    print("regular_matrix=verified replay=exact reseed=changed mirrored=exact reclaimed=256 hot=0")


if __name__ == "__main__":
    try:
        require(len(sys.argv) in (2, 5), "expected one run, or cold0/repeat/reseed/cold1")
        cases = [check(Path(p)) for p in sys.argv[1:]]
        if len(cases) == 4:
            matrix(cases)
    except (ValueError, OSError) as exc:
        sys.exit(f"regular file verification failed: {exc}")
