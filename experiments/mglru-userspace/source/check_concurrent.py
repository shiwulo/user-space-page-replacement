"""Validate overlapping write intervals and per-sibling proactive attribution."""
from check_mix import PAGE
from check_proactive import NAMES, REQUEST, local_result, validate_active
from check_quota_daemon import verify_daemon
from check_repeat import check, fields
from check_scope import VM, snapshot


def overlap(take, writers=None):
    gate = fields(take("MIX_PAR_GATE "), "ready release_ns")
    check(gate["ready"] == 2 and gate["release_ns"] > 0, gate)
    records = []
    for side in range(2):
        w = fields(take("MIX_PAR_WRITE "), "side pid cpu cgroup ready_ns start_ns end_ns "
                   "bytes swappiness written errno")
        check(w["side"] == w["cpu"] == side and w["pid"] > 1 and w["cgroup"] > 0, w)
        check(0 < w["ready_ns"] <= gate["release_ns"] <= w["start_ns"] < w["end_ns"], w)
        check(w["bytes"] == REQUEST and w["swappiness"] == 100 and
              w["written"] == len(f"{REQUEST} swappiness=100") and not w["errno"], w)
        records.append(w)
    for key in ("pid", "cgroup"):
        check(records[0][key] != records[1][key], key)
    # Includes scheduling delays around write(2), not a kernel concurrency trace.
    duration = min(w["end_ns"] for w in records) - max(w["start_ns"] for w in records)
    check(duration > 0, "nonoverlapping write intervals")
    if writers is not None:
        writers.extend(records)
    return duration


def side_result(before, after, ticket, suite):
    a, c0 = before
    z, c1 = after
    c = {k: c1[k] - c0[k] for k in c0}
    used = [ticket[k]["taken"] for k in NAMES]
    validate_active(ticket, used, suite)
    local_result(z, used)
    ia, fi, af, aa = used
    # Reconcile actual demotions separately from the offered quotas.
    check(sum(row["aged"] for row in ticket["aging"]) == af and
          sum(row["aged"] for row in ticket["aging_anon"]) + ticket["tail"]["aged"] == aa, used)
    check(z["inactive_anon"] - a["inactive_anon"] == aa * PAGE and
          z["inactive_file"] - a["inactive_file"] == (af - fi) * PAGE, z)
    check(c["pgscan"] == c["pgscan_proactive"] == ia + fi and
          c["pgsteal"] == c["pgsteal_proactive"] == fi >= REQUEST // PAGE and
          c["pgrefill"] == c["pgdeactivate"] == af + aa, c)
    return used


def cluster_intervals(g, writer):
    expected = [r for r in g["rows"] if r["taken_anon"] or r["taken_file"]]
    check(len(expected) == len(g["clusters"]), "cluster coverage")
    out = []
    last = writer["start_ns"]
    for r, t in zip(expected, g["clusters"]):
        check((t["gen"], t["idx"], t["pid"], t["cpu"]) ==
              (g["gen"], r["idx"], writer["pid"], writer["cpu"]), t)
        pages = r["taken_anon"] or r["taken_file"]
        check(t["file"] == int(not r["taken_anon"]) and t["pages"] == min(pages, 32), t)
        check(last <= t["start_ns"] < t["end_ns"] <= writer["end_ns"], t)
        out.append((t["start_ns"], t["end_ns"]))
        last = t["end_ns"]
    return out


def intersections(first, second):
    widths = [min(b, d) - max(a, c) for a, b in first for c, d in second
              if max(a, c) < min(b, d)]
    check(widths, "no intersecting first-cluster intervals")
    return len(widths), sum(widths)


def verify_concurrent(take, suite):
    timed = suite in ("qd-proactive-timed0", "qd-proactive-timed1")
    check(timed or suite in ("qd-proactive-concurrent0", "qd-proactive-concurrent1"), suite)
    high = int(suite[-1])
    check(take("MIX_SCOPE_GUARDS ") ==
          f"MIX_SCOPE_GUARDS high={high} nid=0 same=1 unrelated=1 mixed=2 busy=2", suite)
    v0, before = snapshot(take, 0)
    writers, clusters = [], []
    ns = overlap(take, writers)
    v1, after = snapshot(take, 1)
    for side in range(2):
        d = fields(take("MIX_PAR_DELTA "), "side pages swapped absent")
        a, z = before[side][0], after[side][0]
        check(d["side"] == side and d["pages"] == 8192 and
              d["swapped"] == z["swapped"] - a["swapped"] > 0 and
              d["absent"] == a["resident"] - z["resident"] > 0, d)
    seq, used = [], []
    for side in range(2):
        check(take("MIX_SCOPE_LOG ") == f"MIX_SCOPE_LOG side={side}", suite)
        check(take("QD_SCOPE ") == "QD_SCOPE nid=0", suite)
        gens = verify_daemon(take, "proactive-aa-75" if side == high else "proactive-half", timed=timed)
        check(len(gens) == 2, suite)
        idle, live = gens
        check(idle["reason"] == "timer" and not idle["count"] and not idle["tail"]["calls"]
              and all(idle[k]["queued"] == 1536 for k in NAMES), suite)
        if timed:
            check(not idle["clusters"], suite)
            clusters.append(cluster_intervals(live, writers[side]))
        seq.extend(g["seq_anon"] for g in gens)
        used.append(side_result(before[side], after[side], live, suite))
        check(fields(take("MIX_EXIT "), "current")["current"] > 0, suite)
    if timed:
        count, joint = intersections(*clusters)
        check(joint <= ns, joint)
        print(f"{suite} cluster_intersections={count} cluster_overlap_ns={joint}")
    seq.sort()
    check(all(a + 16 <= b for a, b in zip(seq, seq[1:])), seq)
    check(used[high][3] > used[1-high][3], used)
    delta = [v1[k] - v0[k] for k in VM.split()]
    anon, file = (sum(row[k] for row in used) for k in (0, 1))
    check(delta == [anon, file, 0, file, 0, 0], delta)
    for side in range(2):
        check(take("MIX_SCOPE_READ ") == f"MIX_SCOPE_READ side={side} data_ok=1", suite)
    check(take("MIX_READ ") == "MIX_READ data_ok=1 oom=0 killed=0", suite)
    check(take("END ") == f"END {suite} 0", suite)
    print(f"{suite} write_interval_overlap_ns={ns} taken={used}")
