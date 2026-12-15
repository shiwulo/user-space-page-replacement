#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Check one native MGLRU proactive reclaim boot and its bounded scan log."""
import re
import sys

from check_access import require, transcript


CAPACITY = {"access-scan-off": 0, "access-scan-on": 256, "access-scan-drop": 1}
WAVES = 4
PAGES = 8192
UINT = r"(0|[1-9][0-9]{0,19})"


def numbers(line, pattern, why):
    match = re.fullmatch(pattern, line)
    require(match, why)
    values = tuple(map(int, match.groups()))
    require(all(n < 1 << 64 for n in values), f"overflow in {why}")
    return values


def workload(lines, pages=PAGES, first=128):
    cgid, = numbers(lines[0],
                    rf"NATIVE_SCAN_SETUP cgid={UINT} pages={pages} waves={WAVES} "
                    rf"request_pages={first} swappiness=0", "setup")
    require(cgid > 0, "missing cgroup id")
    times = []
    for wave in range(1, WAVES + 1):
        ns, = numbers(lines[wave],
                      rf"NATIVE_SCAN_WAVE wave={wave} requested={first if wave == 1 else 128} "
                      rf"latency_ns={UINT} rc=0",
                      f"memory.reclaim write {wave}")
        require(ns > 0, "zero latency")
        times.append(ns)
    scan, steal, proactive, freed, missing = numbers(
        lines[WAVES + 1],
        rf"NATIVE_SCAN_RESULT pgscan={UINT} pgsteal={UINT} pgscan_proactive={UINT} "
        rf"pgsteal_proactive={UINT} pgscan_direct=0 pgsteal_direct=0 pgscan_kswapd=0 "
        rf"pgsteal_kswapd=0 oom=0 oom_kill=0 missing={UINT} checked_bytes={pages * 4096} "
        rf"data_ok=1 post={pages}", "native readback and counters")
    require(scan == proactive and steal == freed == missing, "reclaim attribution")
    require(scan >= steal and WAVES <= missing <= pages, "reclaim progress")
    return cgid, scan, steal, times


def scans(rows, cgid, steal, complete):
    carried = recovered = finished = 0
    last_priority = None
    generation = 3  # lru_gen_init_lruvec() starts max_seq at MIN_NR_GENS + 1.
    for seq, row in enumerate(rows, 1):
        fields, _, stop = row.partition(" stop=")
        priority, epoch, budget, progress, scanned, reclaimed = numbers(
            fields, rf"UP_SCAN seq={seq} cgid={cgid} nid=0 proactive=1 max_charge=0 "
            rf"kswapd=0 root=0 priority={UINT} generation={UINT} "
            rf"budget=(-1|0|[1-9][0-9]{{0,18}}) progress={UINT} scanned={UINT} "
            rf"reclaimed={UINT}", f"scan {seq} scope or fields")
        require(priority <= 12 and epoch >= generation, f"scan {seq} priority or max_seq")
        require(not carried or priority == last_priority, f"scan {seq} changed priority mid-pass")
        last_priority, generation = priority, epoch
        require(budget < 1 << 63 and progress < 1 << 31, f"scan {seq} counter range")
        # evict_folios returns control progress. A min_seq transition may
        # make it zero even when folios were reclaimed in this iteration.
        require(scanned == carried + progress, f"scan {seq} cumulative progress")
        if budget <= 0:
            require(progress == reclaimed == 0, f"scan {seq} evicted without a budget")
            expected = "nonpositive"
        elif progress == 0:
            expected = "no_progress"
        elif scanned >= budget:
            expected = "budget"
        else:
            # should_abort_scan() always returns false for non-root reclaim.
            expected = "continue"
        require(stop == expected, f"scan {seq} expected stop={expected}")
        carried = scanned if stop == "continue" else 0
        finished += stop != "continue"
        recovered += reclaimed
    require(recovered <= steal, "recorded more than pgsteal")
    if complete:
        # Each successful write may traverse try_to_shrink_lruvec repeatedly.
        require(not carried and finished >= WAVES, "missing complete reclaim passes")
        require(recovered == steal, "complete scan log disagrees with pgsteal")
    return recovered


def verify(mode, path):
    require(mode in CAPACITY, "unknown scan mode")
    lines = transcript(path, mode)
    capacity = CAPACITY[mode]
    require(WAVES + 4 <= len(lines) <= WAVES + 4 + capacity
            and lines[-1] == f"END {mode} 0", "record count or end marker")
    cgid, scan, steal, times = workload(lines)
    rows = lines[WAVES + 2:-2]
    attempted, records, dropped = numbers(
        lines[-2], rf"UP_SCAN_TOTAL capacity={capacity} attempted={UINT} records={UINT} "
        rf"dropped={UINT} pending=0", "queue totals")
    require(records == len(rows) == min(capacity, attempted)
            and attempted == records + dropped, "queue accounting")
    if mode == "access-scan-off":
        require(attempted == 0, "disabled observer recorded attempts")
    elif mode == "access-scan-drop":
        require(attempted >= WAVES and dropped > 0, "missing intentional loss")
    else:
        require(dropped == 0, "unexpected loss")
    recovered = scans(rows, cgid, steal, mode == "access-scan-on")
    return (f"native_scan=verified mode={mode} pgscan={scan} pgsteal={steal} "
            f"latency_ns={','.join(map(str, times))} attempted={attempted} "
            f"records={records} dropped={dropped} observed_reclaimed={recovered}")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit("usage: check_native_scan.py MODE SERIAL")
    try:
        print(verify(*sys.argv[1:]))
    except (ValueError, OSError) as exc:
        sys.exit(f"native scan verification failed: {exc}")
