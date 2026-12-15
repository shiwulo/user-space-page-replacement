#!/usr/bin/env python3
"""Explain final file-set differences in four-generation PTE trials.

Diagnostic only. A complete guest log and a valid file FIFO are required.
Use check_batch_run.py for the outcome of the full trial.
"""
import re
import sys
from pathlib import Path

from check_concurrent import read_busy
from check_repeat import check, fields
from check_scope import CG, STATE
from check_stride import delta_reads, history, read_stride


def audit_busy(lines, logs, meter, renewal=False):
    """Keep busy requests, actual scans and file removals separate."""
    records = iter(line for line in lines if line.startswith(
        ("MIX_PAR_GATE ", "MIX_ALLOC ", "MIX_PAR_CHARGE ", "MIX_BUSY ")))

    def take(prefix):
        line = next(records, "")
        check(line.startswith(prefix), prefix)
        return line

    writers = []
    gate = fields(take("MIX_PAR_GATE "), "ready release_ns")
    check(gate["ready"] == 2 and gate["release_ns"], gate)
    for side in range(2):
        alloc = fields(take("MIX_ALLOC "), "side anon cached bytes verified")
        check(alloc["side"] == side and alloc["verified"] == 1 and alloc["bytes"] == 896*4096, alloc)
        gap = (8192+896)*4096 - alloc["anon"] - alloc["cached"]
        print(f"side={side} allocation_gap_bytes={gap}")
        w = fields(take("MIX_PAR_CHARGE "),
                   "side pid cpu cgroup ready_ns start_ns end_ns before limit after written errno")
        check(w["side"] == w["cpu"] == side and w["pid"] > 1 and w["cgroup"] and
              0 < w["ready_ns"] <= gate["release_ns"] <= w["start_ns"] < w["end_ns"] and
              16384*4096 <= w["before"] < w["limit"] == 16640*4096 and
              0 < w["after"] <= w["limit"] and w["written"] == alloc["bytes"] and not w["errno"], w)
        writers.append(w)
    check(all(writers[0][k] != writers[1][k] for k in ("pid", "cgroup")) and
          max(w["start_ns"] for w in writers) < min(w["end_ns"] for w in writers), writers)
    for side, log in enumerate(logs):
        if meter:
            rows = [fields(line, "gen passes tails anon file active active_anon")
                    for line in log.splitlines() if line.startswith("QD_EXHAUST ")]
            check([r.pop("gen") for r in rows] == list(range(1, 5 + renewal)), "meter order")
            if renewal:
                check(not any(rows.pop().values()), "idle renewal miss")
            check(not any(any(r.values()) for r in rows[:-1]), "idle misses")
            r = rows[-1]
            skipped = [r[k] for k in ("anon", "file", "active", "active_anon")]
            check(r["passes"] or not any(skipped), "missing pass")
            skipped[-1] += 32*r["tails"]
        else:
            skipped = read_busy(take, writers[side])
        states = [fields(line, "point side " + STATE) for line in lines
                  if line.startswith("MIX_SCOPE_STATE ") and f" side={side} " in line]
        stats = [fields(line, "point side " + CG) for line in lines
                 if line.startswith("MIX_SCOPE_CG ") and f" side={side} " in line]
        for pair in (stats, states):
            check([x["point"] for x in pair] == [0, 1], "point order")
        check(states[0]["resident"] == 8192 and states[0]["swapped"] == 0, states[0])
        def diff(key):
            return stats[1][key] - stats[0][key]

        used = []
        for name in ("anon", "file", "active", "active_anon"):
            rows = re.findall(rf"(?m)^QD_CLASS gen=4 name={name} selected=1536 taken=(\d+) ", log)
            check(len(rows) == 1 and int(rows[0]) <= 1536, name)
            used.append(int(rows[0]))
        scan_gap = diff("pgscan_direct") - sum(used[:2])
        age_gap = diff("pgdeactivate") - sum(used[2:])
        file_gap = 8192 - states[1]["resident"] - used[1]
        swap_gap = states[1]["swapped"] - used[0]
        check(diff("pgscan") == diff("pgscan_direct") and diff("pgrefill") == diff("pgdeactivate"),
              "unexpected route")
        print(f"side={side} skipped={skipped} scan_gap={scan_gap} age_gap={age_gap} "
              f"file_gap={file_gap} swap_gap={swap_gap} cached={states[1]['cached']}")
        check(scan_gap == sum(skipped[:2]) and age_gap == sum(skipped[2:]), "unexplained gap")
    check(next(records, None) is None, "extra writer record")


def audit(raw):
    lines = raw.splitlines()
    starts = [line for line in lines if line.startswith("START ")]
    check(len(starts) == 1, "single trial required")
    match = re.fullmatch(r"START qd-direct-(allpte|delta|miss|noextra|meter|lanes|single|epoch|renew|flush|rearm|readback|window|revisit|return|pool|dense|during|watch|choice|normal|four|spread|renewal)([01])", starts[0])
    check(match and lines.count("END " + starts[0][6:] + " 0") == 1 and
          lines.count("BATCH_COMPLETE failed=0") == 1, "incomplete guest")
    delta, high = match[1] not in ("allpte", "epoch", "renew", "flush", "rearm", "readback", "window", "revisit", "return", "pool", "dense", "during", "watch", "choice", "normal", "four", "spread", "renewal"), int(match[2])
    logs = re.split(r"(?m)^MIX_SCOPE_LOG side=([01])$", raw)
    check(len(logs) == 5 and logs[1::2] == ["0", "1"], "scope order")
    if match[1] in ("miss", "noextra", "meter", "lanes", "single", "epoch", "renew", "flush", "rearm", "readback", "window", "revisit", "return", "pool", "dense", "during", "watch", "choice", "normal", "four", "spread", "renewal"):
        audit_busy(lines, logs[2::2], match[1] in ("meter", "lanes", "single", "epoch", "renew", "flush", "rearm", "readback", "window", "revisit", "return", "pool", "dense", "during", "watch", "choice", "normal", "four", "spread", "renewal"), match[1] == "renewal")
    for side, log in enumerate(logs[2::2]):
        picks = re.findall(r"(?m)^QD_PICK gen=4 name=(file|active) window=([0-3]) .* mask=([0-9a-f]{128})$", log)
        check([(name, int(w)) for name, w, _ in picks] ==
              [(name, w) for name in ("file", "active") for w in range(4)], "pick order")
        records = iter(line for line in log.splitlines()
                       if line.startswith(("QD_EXCLUDE gen=4 ", "QD_STRIDE gen=4 ")))

        def take(prefix):
            line = next(records, "")
            check(line.startswith(prefix), prefix)
            return line

        prior = set()
        if match[1] in ("window", "return", "pool", "dense", "during", "watch", "choice", "normal", "four", "spread", "renewal"):
            from check_stride import read_bitmap
            rows = iter(line for line in log.splitlines() if line.startswith("QD_EXCLUDE gen=3 "))
            prior, _ = read_bitmap(lambda _: next(rows, ""), 3, side, high=1-high,
                                   mapped=True, sample_file=True)
        fifo, _, _ = read_stride(take, 4, side, [p[2] for p in picks], bitmap=True,
                                 high=high, mapped=True, sample_file=True,
                                 delta_file=delta, previous_file=None, window=prior, dense=match[1] in ("dense", "during", "watch", "choice", "normal", "four", "spread", "renewal"))
        check(next(records, None) is None, "extra file records")
        consumed = re.findall(r"(?m)^QD_CLASS gen=4 name=file selected=1536 taken=(\d+) ", log)
        check(len(consumed) == 1 and int(consumed[0]) <= len(fifo), "consumption")
        prefix = set(fifo[:int(consumed[0])])
        chunks = re.findall(rf"(?m)^MIX_ABSENT side={side} start=(\d+) mask=([0-9a-f]{{128}})$", logs[0])
        check([int(start) for start, _ in chunks] == list(range(0, 8192, 512)), "absence order")
        absent = {int(start) + 64*k + b for start, bits in chunks for k in range(8)
                  for b in range(64) if int(bits[16*k:16*k+16], 16) >> b & 1}
        reads = 192 if high == side else 48
        last = {(p//16)*16 + (p + (8 if delta else 0)) % 16 for p in history(side, reads)}
        if match[1] in ("dense", "during", "watch", "choice", "normal", "four", "spread", "renewal") and side == high:
            last.update(range(192))
            reads = len(last)
        all_reads = delta_reads(side, 4, high) if delta else last
        check(f"MIX_TOUCH side={side} stride=0 reads={reads} lost={len(absent & last)}" in lines,
              "last-phase loss")
        print(f"side={side} absent={len(absent)} taken={len(prefix)} "
              f"outside_prefix={sorted(absent-prefix)} retained_prefix={sorted(prefix-absent)} "
              f"outside_selection={sorted(absent-set(fifo))} "
              f"read_absent={sorted(all_reads & absent)} latest_absent={sorted(last & absent)}")


if __name__ == "__main__":
    audit(Path(sys.argv[1]).read_text())
