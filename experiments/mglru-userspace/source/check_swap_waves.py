#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Cross-check repeated memory.max charges by one owner with one long-lived ring."""
from pathlib import Path
import re
import sys

from check_access import MASK, require
from check_swap_choice import FULL, MS, PAGE, Stage, memory, setup, stage
from check_swap_file import read_swap_run
from check_swap_wave_trace import verify_wave_trace
from check_wave_daemon import verify_wave_daemon

MODES = ("burst", "early", "paced")
FOUR = ("four", "steady")
FIVE = ("empty", "cool")
STAGES = ("before", "charge", "next", "second", "next3", "third", "next4", "fourth",
          "next5", "fifth")


def timing(lines, mode, waves):
    first = re.fullmatch(r"SWAP_PRESSURE late_ns=(\d+) resumed=0 begin_ns=(\d+) "
                         r"pressure_ns=(\d+) written=(\d+)", lines[2])
    require(first, "missing first charge")
    late, start, elapsed, total = map(int, first.groups())
    target = (800 if mode in ("paced", "steady") else 100) * MS
    require(1100*MS <= late < start and 1200*MS <= start < 1500*MS and
            elapsed > 0 and total > 0, "bad first charge")
    gaps = []
    for i in range(1, waves):
        if i == 4:
            target = 450*MS
        name = STAGES[2*i+1].upper()
        row = re.fullmatch(rf"SWAP_{name} gap_ns=(\d+) pressure_ns=(\d+) written=(\d+)",
                           lines[3*i+2])
        require(row, "missing charge timing")
        gap, duration, written = map(int, row.groups())
        elapsed += gap + duration
        total += written
        require(target <= gap < target + 50*MS and min(duration, written) > 0
                and start+elapsed <= MASK and total <= 512, "bad charge times or writes")
        gaps.append(gap)
    return gaps


def ledger(rows, fallback, trace, native):
    waves = len(trace)
    scan, steal, returned = trace[-1]
    require(all(x == (0, 0, 32) for x in trace[:-1]), "missing paired charge")
    if fallback:
        require(0 < native.bit_count() == steal == returned <= scan,
                "last charge missing native file losses")
    else:
        require(trace[-1] == (0, 0, 32) and not native, "native progress in rearmed charge")
    names = STAGES[:2*waves] + ("drain", "settled")
    require(len(rows) == len(names), "missing memory snapshots")
    stats = [memory(line, name) for line, name in zip(rows, names)]
    require(not any(stats[0][1:]), "reclaim before first charge")
    final = stats[-1]
    pages = 32*(waves - int(fallback))
    require(final.pgscan_direct == 2 * pages + scan and
            final.pgsteal_direct == pages + steal and
            final.pswpin == final.pswpout == pages, "settled direct or swap ledger")
    # rstat snapshots can lag. A swap PTE and the actual cache bit for that
    # address are checked separately from these cgroup-wide counters.
    for i, (prev, now) in enumerate(zip(stats, stats[1:]), 1):
        require(all(x <= y for x, y in zip(prev[3:7], now[3:7])), "regressing counters")
        charges = min(waves, (i+1)//2)
        require(now.max == charges, "wrong cumulative max events")
        bound = min(32*charges, pages)
        require(now.pswpout <= bound and max(now.swap, now.swapcached) <= bound*PAGE and
                (i == len(stats)-1 or (not now.pswpin and now.swap == bound*PAGE)),
                "swap accounting before readback")
        if charges < waves:
            require(now.pgscan_direct <= 2*bound and now.pgsteal_direct <= bound,
                    "direct charge before its marker")


def snapshot(swapped=0, pending=0, removed=0):
    return Stage(FULL ^ swapped, swapped, (FULL ^ swapped) | pending,
                 FULL ^ removed, FULL ^ removed)


def verify_pages(snaps, picks, mode, native, cold):
    pool = ((1 << 128)-1) << (128*cold)
    anon = files = pending = 0
    expected = []
    for i, (a, f) in enumerate(zip(picks[::2], picks[1::2])):
        if i == 4:
            # After the initial cold set is exhausted, only the former
            # hot half, now idle for a complete sampling interval, remains.
            require(mode == "cool" and anon == files == pool, "early pool change")
            pool = FULL ^ pool
        require(a.bit_count() == f.bit_count() == 32 and
                not ((a | f) & ~pool or anon & a or (files | native) & f),
                "hot or reused victim")
        expected.append(snapshot(anon, pending if mode == "burst" else 0, files))
        if mode == "burst" and i:
            # The late second pair was canceled. Only the first DRAIN remains.
            files |= native
        else:
            anon |= a
            files |= f
            pending = a
        expected.append(snapshot(anon, pending, files))
    if len(picks) == 8:
        require(anon == files == pool, "incomplete cold pool")
    if mode == "empty":
        # No ARM at all in wave five. DRAIN 4 precedes the final pressure.
        expected.append(snapshot(anon, 0, files))
        files |= native
        expected.append(snapshot(anon, 0, files))
    expected.extend((snapshot(anon, 0, files), snapshot()))
    require(len(snaps) == len(expected), "missing page snapshot")
    names = STAGES[:len(expected)-2] + ("drain", "readback")
    for name, observed, wanted in zip(names, snaps, expected):
        require(observed == wanted, f"wrong per-page outcome at {name}")


def verify(lines, mode, cold, trace):
    require(mode in MODES + FOUR + FIVE and cold in (0, 1), "bad wave case")
    setup(lines, mode, cold)
    waves = 5 if mode in FIVE else 4 if mode in FOUR else 2
    require(len(trace) == waves, "wrong number of direct returns")
    start = 3*waves + 4
    end = start + 2*waves + 2
    require(len(lines) > end+1 and
            lines[start-1] == "SWAP_READBACK data_ok=1 pressure_ok=1 daemon_rc=0",
            "readback or daemon failure")
    gaps = timing(lines, mode, waves)
    snaps = [stage(lines[3*i+offset], STAGES[2*i+j], 0)
             for i in range(waves) for j, offset in enumerate((1, 3))]
    snaps += [stage(lines[start-3], "drain", 0), stage(lines[start-2], "readback", 0)]
    fallback = mode in ("burst", "empty")
    native = snaps[-4].file_cached & ~snaps[-3].file_cached if fallback else 0
    ledger(lines[start:end], fallback, trace, native)
    picks = verify_wave_daemon(lines[end:-1], mode, cold, native)
    require(len(picks) == (waves - int(mode == "empty"))*2, "incomplete nominations")
    verify_pages(snaps, picks, mode, native, cold)
    return gaps, native, picks


def check(run):
    mode, cold, build, boot, sha, lines, dump = read_swap_run(run, MODES + FOUR + FIVE)
    trace = verify_wave_trace(dump, mode, cold, setup(lines, mode, cold))
    gaps, native, picks = verify(lines, mode, cold, trace)
    hot = ((1 << 128) - 1) << (128 * (1 - cold))
    pages = 32*(len(trace) - bool(native))
    direct = " ".join(f"direct{i}={row[2]}" for i, row in enumerate(trace, 1))
    print(f"swap-{mode}{cold} gap_ns={','.join(map(str, gaps))} {direct} "
          f"file_confirmed={pages} anon_drain={pages} native_scan={trace[-1][0]} "
          f"native_steal={trace[-1][1]} native_file_hot={(native & hot).bit_count()} "
          f"native_mask={native:064x} sha256={sha}")
    return mode, cold, build, boot, picks


def matrix(reports):
    require(reports, "empty matrix")
    modes = FIVE if reports[0][0] in FIVE else FOUR if reports[0][0] in FOUR else MODES
    order = [(m, c) for c in (0, 1) for m in modes]
    if len(reports) == 8:
        order *= 2
    if len(reports) == 9:
        order += [("burst", 1), ("early", 1), ("early", 0)]
    require([r[:2] for r in reports] == order, "wrong wave order")
    require(len({r[3] for r in reports}) == len(reports) and
            all(r[2] == reports[0][2] for r in reports), "duplicate boot or mixed builds")
    reference = reports[1][4]
    for mode, cold, _, _, picks in reports:
        # A late file nomination in burst mode is never consumed and is
        # drawn after native reclaim has already changed the candidate set.
        count = 8 if modes != MODES else 3 if mode == "burst" else 4
        require(len(picks) == (10 if mode == "cool" else max(count, 4)), "wrong nomination count")
        require(picks[:count] == tuple(x << (128*cold) for x in reference[:count]),
                "victim positions changed on reversal or repeat")
        if mode == "cool":
            require(picks[8:] == tuple(x >> (128*cold) for x in reference[8:]),
                    "wrong former hot half after cooling")


if __name__ == "__main__":
    try:
        require(len(sys.argv) in (2, 5, 7, 9, 10), "expected one boot or a wave matrix")
        runs = [check(Path(p)) for p in sys.argv[1:]]
        if len(runs) > 1:
            matrix(runs)
            charges = sum(len(r[4])//2 + (r[0] == "empty") for r in runs)
            print(f"swap_waves=verified boots={len(runs)} charges={charges}")
    except (ValueError, OSError) as error:
        sys.exit(f"wave verification failed: {error}")
