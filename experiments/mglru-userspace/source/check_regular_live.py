#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Check fixed-time file pressure without using daemon output to pace the workload."""
from pathlib import Path
import re
import sys

from check_access import SLOT, csv, draw, require, transcript
from check_access_matrix import digest
from check_access_path import PREFIX, DIRECT, RETURN, dump_boot, stack, verify_dump
from check_regular import volume


def fallback(dump):
    """Only empty registry observations followed by direct native reclaim."""
    events = [i for i, row in enumerate(dump) if "UP_PATH " in row]
    require(len(events) >= 4 and dump[events[0]] == PREFIX + "enabled=1 limit=16",
            "missing fallback diagnostics")
    # Each site can publish at most 16 samples. A saturated log cannot
    # establish how many passes the kernel needed, so don't accept it.
    require(len(events) % 2 == 0 and len(events) < 34, "incomplete or saturated fallback")
    attempts = (len(events) - 2) // 2
    prior = 0
    for n in range(1, attempts + 1):
        miss, direct, end = events[2 * n - 1:2 * n + 2]
        require(dump[miss] == PREFIX +
                f"fn=ub_ring_reclaim sample={n} route=miss gate=empty take=0", "registry gate")
        progress = re.fullmatch(re.escape(PREFIX) +
            rf"fn=shrink_lruvec sample={n} route=direct prior=(\d+) goal=32 freed=0 satisfied=0",
            dump[direct])
        require(progress and prior <= int(progress[1]) < 32, "unexpected ring progress")
        prior = int(progress[1])
        if n == 1:
            require(int(progress[1]) == 0, "preexisting progress")
            stack(dump[miss + 1:direct], ("ub_ring_reclaim",) + DIRECT)
            stack(dump[direct + 1:end], DIRECT)
    last = events[-1]
    charge = re.fullmatch(re.escape(PREFIX) +
        r"fn=try_to_free_mem_cgroup_pages sample=1 route=charge request=1 goal=32 returned=(\d+)",
        dump[last])
    require(charge and int(charge[1]) > 0 and int(charge[1]) >= prior,
            "missing or inconsistent native charge return")
    stack(dump[last + 1:], RETURN)
    return attempts, int(charge[1])


def selected(lines, cold, seed):
    first = SLOT + 128 * cold
    slots = draw(range(first, first + 128), seed, 32)
    ids = csv(slots)
    expected = []
    for epoch in (1, 2, 3):
        young, fresh, eligible = (256, 256, 0) if epoch == 1 else (128, 0, 128)
        expected.append(f"ACCESS_SAMPLE source=pte epoch={epoch} young={young} unknown=0 "
                        f"fresh={fresh} available={eligible} missed=0 gap=0 overflows=0 refaults=0")
    expected.extend([
        f"ACCESS_TIE source=pte epoch=3 seed={seed} type=1 generation=0 scanned=128 "
        "tie=128 drawn=32 nominated=32 budget=32",
        "READY status=ok window=4 ring_fd=3 interval_ms=250 hold_ms=3000 "
        "swappiness=0 batch=32 slots=16384",
    ])
    for epoch in (1, 2, 3):
        tail = f"32 slots={ids} upm=ok" if epoch == 3 else "0 slots=- upm=warmup"
        expected.append(f"SAMPLE status=ok errno=0 sample={epoch} epoch={epoch} nid=0 "
                        f"full={int(epoch == 1)} anon_pages=0 file_pages=256 anon_present=0 "
                        f"file_present=256 young={256 if epoch == 1 else 128} invalidated=0 "
                        "tracked=256 gap=0 aged=0 max_seq=3 min_anon=0 min_file=0 nr_gens=4 "
                        f"picks={tail}")
    expected.extend([
        f"ARMED status=ok errno=0 epoch=3 count=32 slots={ids} hold_ms=3000",
        f"DONE status=ok code=0 epoch=3 count=32 slots={ids} isolated=0xffffffff "
        "pageout=0x00000000 reclaimed=0xffffffff recent=0x00000000 confirmed=32 "
        "rejected=0 reason=charge",
    ])
    require(lines[:-1] == expected, "PTE windows, tie replay or completion")
    require(re.fullmatch(r"EXIT status=ok reason=max_dones samples=3 armed=1 dones=1 canceled=0 "
                         r"confirmed=32 rejected=0 resets=0 resyncs=0 empty_wakeups=\d+",
                         lines[-1]), "daemon did not settle")
    return sum(1 << (i - SLOT) for i in slots)


def check(run):
    for name in ("root/run-case", "initrd.gz", "data.raw"):
        digest(run, name)
    common = tuple(digest(run, name) for name in ("root/init", "bzImage", "root/bin/busybox",
                   "root/bin/regular-live", "root/bin/upager-ringd", "volume/pages.bin"))
    case = re.fullmatch(r"regular-(live|off)([01]) (0|[1-9][0-9]{0,9})\n",
                        (run / "root/run-case").read_text("ascii"))
    require(case and int(case[3]) < 2**32, "invalid case")
    mode, cold, seed = case[1], int(case[2]), int(case[3])
    name = f"regular-{mode}{cold}"
    serial_hash = digest(run, "serial.raw", "manifest.after")
    digest(run, "kernel.dump", "manifest.after")
    serial = (run / "serial.raw").read_text("ascii").splitlines()
    dump = (run / "kernel.dump").read_text("ascii").splitlines()
    lines = transcript(run / "serial.raw", name)
    volume(dump)
    boot = dump_boot(serial, dump)
    require(len(lines) >= 4 and lines[-1] == f"END {name} 0", "missing workload output")
    require(lines[0] == f"REGULAR_LIVE_SETUP mode={mode} cold={cold} seed={seed} pages=256 "
            "offset=4096 interval_ms=10 delay_ms=1200 headroom=16 capacity=128", "workload setup")
    result = re.fullmatch(rf"REGULAR_LIVE_RESULT mode={mode} cold={cold} touches=120 "
        r"delay_ns=(\d+) begin_ns=(\d+) pressure_ns=(\d+) pages_written=(\d+) before=256 missing=(\d+) "
        r"mask=([0-9a-f]{64}) after=(\d+) data_ok=1 pressure_ok=1 post=256 daemon_rc=(-?\d+)", lines[1])
    require(result, "incomplete workload result")
    delay, begin, pressure, written, missing = map(int, result.groups()[:5])
    mask = int(result[6], 16)
    require(1_200_000_000 <= delay <= begin < 1_400_000_000 and 0 < pressure < 3_000_000_000
            and 0 < written <= 128 and 0 < missing == mask.bit_count() == 256 - int(result[7]),
            "timing or residency mismatch")
    ledger = re.fullmatch(r"REGULAR_LIVE_MEMCG current=(\d+) limit=(\d+) setup_max=0 setup_steal=0 "
        r"max=(\d+) oom=0 oom_kill=0 pgscan=(\d+) pgsteal=(\d+) pgscan_direct=(\d+) "
        r"pgsteal_direct=(\d+)", lines[2])
    require(ledger, "missing memory controller record")
    current, limit, events, scan, steal, direct, reclaimed = map(int, ledger.groups())
    require(limit == current + 16 * 4096 and current and events > 0 and scan == direct
            and scan >= steal == reclaimed >= missing, "inconsistent pressure totals")
    if mode == "live":
        require(result[8] == "0" and missing == steal == 32, "user batch incomplete")
        expected = selected(lines[3:-1], cold, seed)
        require(mask == expected, "observed eviction differs from daemon victims")
        verify_dump(["MGLRU_RINGD_" + x if x.startswith("DONE ") else x
                     for x in serial], dump, waves=1)
        attempts, returned = 0, 32
    else:
        require(result[8] == "-1" and len(lines) == 4, "unexpected daemon in control")
        attempts, returned = fallback(dump)
        require(returned >= steal, "native progress does not cover observed steals")
    hot = (mask & (((1 << 128) - 1) << (128 * (1 - cold)))).bit_count()
    print(f"{name} seed={seed} begin_ns={begin} missing={missing} hot={hot} empty_checks={attempts} "
          f"charge_returned={returned} direct_steals={steal} pressure_ns={pressure} sha256={serial_hash}")
    return name, common, boot, seed, mask


def matrix(cases):
    names, common, boots, seeds, masks = zip(*cases)
    require(names == ("regular-off0", "regular-live0", "regular-live0", "regular-live0",
                      "regular-off1", "regular-live1"), "expected off, on, repeat, reseed, off1, on1")
    require(len(set(boots)) == 6 and len(set(common)) == 1, "reused boot or mismatched build")
    require(seeds[0] == seeds[1] == seeds[2] == seeds[4] == seeds[5] != seeds[3], "seed controls")
    require(masks[1] == masks[2] and masks[1] != masks[3] and masks[1] << 128 == masks[5],
            "replay, reseed or reversal")
    print("fixed_time=verified native_fallback=verified userspace_victims=128 hot=0")


if __name__ == "__main__":
    try:
        require(len(sys.argv) in (2, 7), "expected one run or six matched runs")
        cases = [check(Path(d)) for d in sys.argv[1:]]
        if len(cases) == 6:
            matrix(cases)
    except (ValueError, OSError) as exc:
        sys.exit(f"live verification failed: {exc}")
