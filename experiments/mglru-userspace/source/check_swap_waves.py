#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Cross-check two memory.max charges by one owner with one long-lived ring."""
from pathlib import Path
import re
import sys

from check_access import MASK, require
from check_swap_choice import FULL, MS, PAGE, Stage, memory, setup, stage
from check_swap_file import read_swap_run
from check_swap_wave_trace import verify_wave_trace
from check_wave_daemon import verify_wave_daemon

MODES = ("burst", "early", "paced")
STAGES = ("before", "charge", "next", "second", "drain", "readback")


def timing(lines, mode):
    first = re.fullmatch(r"SWAP_PRESSURE late_ns=(\d+) resumed=0 begin_ns=(\d+) "
                         r"pressure_ns=(\d+) written=(\d+)", lines[2])
    second = re.fullmatch(r"SWAP_SECOND gap_ns=(\d+) pressure_ns=(\d+) written=(\d+)", lines[5])
    require(first and second, "missing first or second charge")
    late, start, a, n = map(int, first.groups())
    gap, b, m = map(int, second.groups())
    target = (800 if mode == "paced" else 100) * MS
    require(1100*MS <= late < start and 1200*MS <= start < 1500*MS and
            target <= gap < target + 50*MS and 0 < n < n+m <= 512 and
            min(a, b) > 0 and start+a+gap+b <= MASK, "bad charge times or writes")
    return gap


def ledger(rows, burst, trace, native):
    first, second = trace
    scan, steal, returned = second
    require(first == (0, 0, 32), "first charge did not use the initial pair")
    if burst:
        require(0 < native.bit_count() == steal == returned <= scan,
                "second charge missing native file losses")
    else:
        require(second == first and not native, "native progress in rearmed charge")
    require(len(rows) == 6, "missing memory snapshots")
    stats = [memory(line, name) for line, name in zip(rows, (*STAGES[:-1], "settled"))]
    require(not any(stats[0][1:]), "reclaim before first charge")
    require([x.max for x in stats] == [0, 1, 1, 2, 2, 2], "not two separate max events")
    final = stats[-1]
    pages = 32 if burst else 64
    require(final.pgscan_direct == 2 * pages + scan and
            final.pgsteal_direct == pages + steal and
            final.pswpin == final.pswpout == pages, "settled direct or swap ledger")
    # rstat snapshots can lag. A swap PTE and the actual cache bit for that
    # address are checked separately from these cgroup-wide counters.
    for i, (prev, now) in enumerate(zip(stats, stats[1:]), 1):
        require(all(x <= y for x, y in zip(prev[3:7], now[3:7])), "regressing counters")
        bound = 32 if i < 3 else pages
        require(now.pswpout <= bound and max(now.swap, now.swapcached) <= bound*PAGE and
                (i == 5 or (not now.pswpin and now.swap == bound*PAGE)),
                "swap accounting before readback")
        if i < 3:
            require(now.pgscan_direct <= 64 and now.pgsteal_direct <= 32,
                    "second charge before its marker")


def snapshot(swapped=0, pending=0, removed=0):
    return Stage(FULL ^ swapped, swapped, (FULL ^ swapped) | pending,
                 FULL ^ removed, FULL ^ removed)


def verify_pages(snaps, picks, burst, native):
    a, f, b, g = picks
    require(not (a & b or f & g or native & (f | g)) and
            all(x.bit_count() == 32 for x in picks), "reused victim")
    final_anon = a if burst else a | b
    final_file = f | (native if burst else g)
    expected = (snapshot(), snapshot(a, a, f), snapshot(a, a if burst else 0, f),
                snapshot(final_anon, a if burst else b, final_file),
                snapshot(final_anon, 0, final_file), snapshot())
    require(len(snaps) == len(expected), "missing page snapshot")
    for name, observed, wanted in zip(STAGES, snaps, expected):
        require(observed == wanted, f"wrong per-page outcome at {name}")


def verify(lines, mode, cold, trace):
    require(mode in MODES and cold in (0, 1), "bad wave case")
    setup(lines, mode, cold)
    require(len(lines) > 17 and lines[9] == "SWAP_READBACK data_ok=1 pressure_ok=1 daemon_rc=0",
            "readback or daemon failure")
    gap = timing(lines, mode)
    snaps = [stage(lines[idx], name, 0) for idx, name in zip((1, 3, 4, 6, 7, 8), STAGES)]
    burst = mode == "burst"
    native = snaps[2].file_cached & ~snaps[3].file_cached if burst else 0
    ledger(lines[10:16], burst, trace, native)
    picks = verify_wave_daemon(lines[16:-1], mode, cold, native)
    verify_pages(snaps, picks, burst, native)
    return gap, native, picks


def check(run):
    mode, cold, build, boot, sha, lines, dump = read_swap_run(run, MODES)
    trace = verify_wave_trace(dump, mode, cold, setup(lines, mode, cold))
    gap, native, picks = verify(lines, mode, cold, trace)
    hot = ((1 << 128) - 1) << (128 * (1 - cold))
    pages = 32 if mode == "burst" else 64
    print(f"swap-{mode}{cold} gap_ns={gap} direct1={trace[0][2]} direct2={trace[1][2]} "
          f"file_confirmed={pages} anon_drain={pages} native_scan={trace[1][0]} "
          f"native_steal={trace[1][1]} native_file_hot={(native & hot).bit_count()} "
          f"native_mask={native:064x} sha256={sha}")
    return mode, cold, build, boot, picks


def matrix(reports):
    order = [(m, c) for c in (0, 1) for m in MODES]
    if len(reports) == 9:
        order += [("burst", 1), ("early", 1), ("early", 0)]
    require([r[:2] for r in reports] == order, "wrong two-wave order")
    require(len({r[3] for r in reports}) == len(reports) and
            all(r[2] == reports[0][2] for r in reports), "duplicate boot or mixed builds")
    reference = reports[1][4]
    for mode, cold, _, _, picks in reports:
        # A late file nomination in burst mode is never consumed and is
        # drawn after native reclaim has already changed the candidate set.
        count = 3 if mode == "burst" else 4
        require(picks[:count] == tuple(x << (128*cold) for x in reference[:count]),
                "victim positions changed on reversal or repeat")


if __name__ == "__main__":
    try:
        require(len(sys.argv) in (2, 7, 10), "expected one boot, two directions or nine boots")
        runs = [check(Path(p)) for p in sys.argv[1:]]
        if len(runs) > 1:
            matrix(runs)
            print(f"swap_waves=verified boots={len(runs)} charges={2*len(runs)}")
    except (ValueError, OSError) as error:
        sys.exit(f"two-wave verification failed: {error}")
