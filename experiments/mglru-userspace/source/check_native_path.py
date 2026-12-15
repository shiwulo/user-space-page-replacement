#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Join native file-only reclaim's debugfs snapshot and deferred printk records."""
from collections import Counter
import re
import sys

from check_access import require, transcript
from check_native_scan import WAVES, UINT, numbers, scans, workload


MODE = "access-scan-path"
MAX_DETAIL = 128
MAX_LRU_BATCH = 64 * 64  # MIN_LRU_BATCH * 64 in this x86-64 guest


def detail(seq, row, line, counts, generation):
    # scans() has already verified the scope, branch order, and cumulative progress.
    fields = dict(item.split("=") for item in row.split()[1:])
    budget, progress, reclaimed, priority, epoch = (
        int(fields[k]) for k in ("budget", "progress", "reclaimed", "priority", "generation"))
    stop = fields["stop"]
    counts[stop] += 1
    context = f"path {seq}"
    # An online, directly targeted leaf ignores its own min protection.
    # Only the aging path can return a negative scan budget in this workload.
    if budget < 0:
        reason = "aged"
        require(priority < 12 and epoch > generation, f"{context} aging")
    elif budget == 0 and priority < 12:
        reason = "(?:shift|stalled)"
    else:
        reason = "shift"
    evict = budget > 0
    # Non-root reclaim only reaches should_abort_scan on the continue branch.
    # -1 means this call was skipped, or the outer function has yet to return.
    abort = 0 if stop == "continue" else -1
    rotate = -1 if stop == "continue" else int(budget < 0)
    prefix = (rf"UP_SCAN_PATH seq={seq} caller=lru_gen_shrink_lruvec reason={reason} "
              rf"swappiness=0 get_nr_to_scan={budget} evict_folios={progress if evict else -1} "
              rf"should_abort_scan={abort} try_to_shrink_lruvec={rotate} ")
    if not evict:
        suffix = ("up_choose=-1 get_type_to_scan=-1 get_tier_idx=-1 tier2=-1 "
                  "sort_folio=0 sorted=0 isolate_folio=0 isolated=0 skipped=0 "
                  "raw=-1 advanced=-1 forced=-1")
        require(re.fullmatch(prefix + suffix, line), f"{context} nonpositive budget")
        counts["shift_zero"] += budget == 0 and " reason=shift " in line
        counts["rotate_true"] += rotate == 1
        return epoch

    # native-scan bypasses explicit selection. At swappiness zero the only
    # eligible type is file and no alternate tier can have been requested.
    calls, sorted_pages, attempts, isolated, skipped, raw, advanced, forced = numbers(
        line, prefix + rf"up_choose=0 get_type_to_scan=1 get_tier_idx=[0-3] tier2=-1 "
        rf"sort_folio={UINT} sorted={UINT} isolate_folio={UINT} isolated={UINT} "
        rf"skipped={UINT} raw={UINT} advanced=([01]) forced=([01])", context)
    quota = min(budget, MAX_LRU_BATCH)
    # Each sort call consumes one folio of quota. Outcomes count base pages.
    require(attempts <= calls <= quota, f"{context} folio quota")
    require(calls - attempts <= sorted_pages and (calls == attempts) == (sorted_pages == 0),
            f"{context} sorted folios")
    require(int(isolated > 0) + int(skipped > 0) <= attempts <= isolated + skipped,
            f"{context} isolation outcomes")
    visited = sorted_pages + isolated + skipped
    require(visited < 1 << 31 and reclaimed <= isolated, f"{context} page counts")
    require(raw == (visited if isolated or calls == quota else 0), f"{context} scan return")
    require(progress == (0 if forced else raw + advanced), f"{context} eviction return")
    counts.update(evict=1, sort_calls=calls, isolate_calls=attempts, isolated=isolated)
    return epoch


def flow_report(flow, setup, debugfs, printk, cgid, scan, steal):
    vmas = 1 if flow == 1 else 8192
    resident = 8192 - steal
    require(setup == f"NATIVE_FLOW mode={flow} vmas={vmas} resident={resident} "
            "disabled=1 restored=1", "flow layout, residency or switch")
    require(debugfs == printk, "flow debugfs and printk disagree")
    cold, contended, special, single, walk, adjacent = numbers(
        debugfs, rf"UP_LRU_FLOW cgid={cgid} fill_add={resident} drain_del={resident} "
        rf"isolate_del={scan} failed=0 cold={UINT} contended={UINT} special={UINT} "
        rf"single={UINT} walk={UINT} adjacent={UINT} foreign=0 large=0",
        "flow scope and counters")
    # In this isolated workload every file folio has exactly one resident
    # PTE in the target cgroup, no writeback and no concurrent access.
    require(cold == steal and cold + contended + special + single + walk == scan,
            "look-around calls disagree with scan or steal")
    require(not (contended or special), "unexpected early return")
    if flow == 1:
        require(0 < adjacent <= 63 * walk, "missing or impossible adjacent walk")
    else:
        require(single > 0 and walk == adjacent == 0, "single-page VMA walk")
    return f" flow={flow} vmas={vmas} resident={resident} " + debugfs.split(" ", 2)[2]


def verify(mode, path, flow=0):
    require(mode == MODE, "expected access-scan-path")
    require(type(flow) is int and flow in (0, 1, 2), "invalid flow mode")
    lines = transcript(path, mode)
    start = WAVES + 2
    base = start + 3 + (3 if flow else 0)
    limit = 256 if flow else MAX_DETAIL
    require(base <= len(lines) <= base + 2 * limit
            and lines[-1] == f"END {mode} 0", "record count or end marker")
    size = re.search(r" pages=(8192|2048) waves=4 request_pages=(128|768) ", lines[0])
    require(size, "unsupported page count")
    pages, first = map(int, size.groups())
    require(first == 128 or pages == 8192, "unsupported scan combination")
    cgid, scan, steal, times = workload(lines, pages=pages, first=first)
    report = ""
    if flow:
        require((pages, first) == (8192, 128), "flow requires 8192 pages with 128-page requests")
        report = flow_report(flow, lines[start], lines[-3], lines[-2], cgid, scan, steal)
        # Remove only the three verified records, keeping the original path
        # order and all checks on the scan trace and its two totals.
        lines = lines[:start] + lines[start + 1:-3] + lines[-1:]
    n, = numbers(lines[-2], rf"UP_SCAN_PATH_TOTAL records={UINT} omitted=0", "path totals")
    require(WAVES <= n <= limit and len(lines) == start + 3 + 2 * n,
            "missing, truncated or extra records")
    require(lines[start + n] == f"UP_SCAN_TOTAL capacity=256 attempted={n} records={n} "
            "dropped=0 pending=0", "incomplete debugfs snapshot")
    rows = lines[start:start + n]
    scans(rows, cgid, steal, complete=True)
    counts = Counter()
    generation = 3
    for seq, row in enumerate(rows, 1):
        generation = detail(seq, row, lines[start + n + seq], counts, generation)
    require(counts["isolated"] == scan, "isolated pages disagree with pgscan")
    require(pages != 2048 or counts["shift_zero"], "small control missed zero shifted budget")
    require(first == 128 or counts["continue"], "large request missed should_abort_scan")
    return (f"native_path=verified pages={pages} first={first} pgscan={scan} pgsteal={steal} "
            f"latency_ns={','.join(map(str, times))} records={n} "
            f"get_nr_to_scan_calls={n} shift_zero={counts['shift_zero']} "
            f"evict_folios_calls={counts['evict']} get_type_to_scan_calls={counts['evict']} "
            f"get_tier_idx_calls={counts['evict']} sort_folio_calls={counts['sort_calls']} "
            f"isolate_folio_calls={counts['isolate_calls']} "
            f"should_abort_scan_calls={counts['continue']} "
            f"try_to_shrink_lruvec_returns={n - counts['continue']} "
            f"rotate_true={counts['rotate_true']} stop_budget={counts['budget']} "
            f"stop_no_progress={counts['no_progress']} stop_nonpositive={counts['nonpositive']}"
            f"{report}")


if __name__ == "__main__":
    if len(sys.argv) not in (3, 4) or (len(sys.argv) == 4 and sys.argv[3] not in ("0", "1", "2")):
        sys.exit("usage: check_native_path.py access-scan-path SERIAL [0|1|2]")
    try:
        print(verify(sys.argv[1], sys.argv[2], int(sys.argv[3]) if len(sys.argv) == 4 else 0))
    except (ValueError, OSError) as exc:
        sys.exit(f"native path verification failed: {exc}")
