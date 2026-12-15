"""Two sibling cgroups, two independent proactive writers on node zero."""
from check_mix import PAGE, tagged
from check_proactive import CG, NAMES, REQUEST, local_result, validate_active
from check_quota_daemon import verify_daemon
from check_repeat import check, fields

VM = "scan_anon scan_file steal_anon steal_file bg direct"
STATE = ("offset present swapped resident swap cached out in "
         "inactive_anon inactive_file active_file active_anon")


def snapshot(take, point, empty=None, third=None, direct=False, charge=False, nodes=False):
    vm = tagged(take, f"MIX_SCOPE_VM point={point}", VM)
    sides = []
    for side in range(2):
        suffix = f" point={point} side={side}"
        if nodes:
            placement = [tagged(take, "MIX_NODE" + suffix + f" nid={nid}", "ia fi af aa")
                         for nid in range(2)]
        s = tagged(take, "MIX_SCOPE_STATE" + suffix, STATE)
        if nodes:
            keys = ("inactive_anon", "inactive_file", "active_file", "active_anon")
            check(not any(placement[1-side].values()) and
                  [placement[side][k] for k in ("ia", "fi", "af", "aa")] ==
                  [s[k] for k in keys], (point, side, placement))
        c = tagged(take, "MIX_SCOPE_CG" + suffix, CG)
        if side == empty:
            check(s["offset"] == side * PAGE * 8192 and s["present"] == s["resident"] == 8192 and
                  all(not s[k] for k in s if k not in ("offset", "present", "resident")) and
                  not any(c.values()), (s, c))
            sides.append((s, c))
            continue
        check(s["offset"] == (2 if side == third else side) * PAGE * 8192 and s["present"] + s["swapped"] == 8192 and
              s["swap"] == s["cached"] == s["swapped"] * PAGE and s["out"] == s["swapped"] and
              not s["in"] and s["active_file"] + s["inactive_file"] == s["resident"] * PAGE and
              s["active_anon"] + s["inactive_anon"] == 8192 * PAGE, s)
        excluded = ("pgscan_proactive", "pgsteal_proactive") if direct else ("pgscan_direct", "pgsteal_direct")
        check(all(c[k] == 0 for k in ("oom", "oom_kill", "pgscan_kswapd", "pgsteal_kswapd") + excluded), c)
        check(bool(c["max"]) == (charge and point > 0), c)
        if point == 0:
            check(s["active_anon"] == s["active_file"] == 5120 * PAGE and
                  s["inactive_anon"] == s["inactive_file"] == 3072 * PAGE and
                  s["resident"] == s["present"] == 8192, s)
            check(not any(c[k] for k in c if k not in ("pgrefill", "pgdeactivate")), c)
        sides.append((s, c))
    return vm, sides


def verify_side(before, after, side, ticket, suite):
    vm0, a = before
    vm1, b = after
    check(a[1-side] == b[1-side], ("inactive sibling changed", side))
    z, c1 = b[side]
    c0 = a[side][1]
    c = {k: c1[k] - c0[k] for k in c0}
    used = [ticket[k]["taken"] for k in NAMES]
    validate_active(ticket, used, suite)
    local_result(z, used)
    ia, fi, af, aa = used
    check(c["pgscan"] == c["pgscan_proactive"] == ia + fi and
          c["pgsteal"] == c["pgsteal_proactive"] == fi >= REQUEST // PAGE and
          c["pgrefill"] == c["pgdeactivate"] == af + aa, c)
    delta = [vm1[k] - vm0[k] for k in VM.split()]
    check(delta == [ia, fi, 0, fi, 0, 0], delta)
    print(f"{suite} side={side} taken={used} rounds={ticket['count']}")
    return aa


def changes(take, writer, points):
    for side in range(2):
        r = fields(take("MIX_SCOPE_DELTA "), "writer side pages swapped absent")
        a, b = (points[i][1][side][0] for i in (writer, writer + 1))
        check(r["writer"] == writer and r["side"] == side and r["pages"] == 8192 and
              r["swapped"] == b["swapped"] - a["swapped"] and
              r["absent"] == a["resident"] - b["resident"], r)
        if side != writer:
            check(r["swapped"] == r["absent"] == 0, r)


def verify_scope(take, suite):
    high = int(suite[-1])
    check(take("MIX_SCOPE_GUARDS ") ==
          f"MIX_SCOPE_GUARDS high={high} nid=0 same=1 unrelated=1 mixed=2 busy=2", suite)
    points = [snapshot(take, 0)]
    for side in range(2):
        w = fields(take("MIX_SCOPE_WRITE "), "side bytes swappiness written errno elapsed_ns")
        check(w["side"] == side and w["bytes"] == REQUEST and w["swappiness"] == 100 and
              w["written"] == len(f"{REQUEST} swappiness=100") and not w["errno"] and
              w["elapsed_ns"] > 0, w)
        points.append(snapshot(take, side + 1))
        changes(take, side, points)
    seq, aged = [], []
    for side in range(2):
        check(take("MIX_SCOPE_LOG ") == f"MIX_SCOPE_LOG side={side}", suite)
        check(take("QD_SCOPE ") == "QD_SCOPE nid=0", suite)
        policy = "proactive-aa-75" if side == high else "proactive-half"
        gens = verify_daemon(take, policy)
        check(len(gens) == 2, suite)
        idle, live = gens
        check(idle["reason"] == "timer" and not idle["count"] and not idle["tail"]["calls"]
              and all(idle[k]["queued"] == 1536 for k in NAMES), suite)
        seq.extend(g["seq_anon"] for g in gens)
        aged.append(verify_side(points[side], points[side+1], side, live, suite))
        check(fields(take("MIX_EXIT "), "current")["current"] > 0, suite)
    seq.sort()
    check(all(a + 16 <= b for a, b in zip(seq, seq[1:])), seq)
    check(aged[high] > aged[1-high], aged)
    for side in range(2):
        check(take("MIX_SCOPE_READ ") == f"MIX_SCOPE_READ side={side} data_ok=1", suite)
    check(take("MIX_READ ") == "MIX_READ data_ok=1 oom=0 killed=0", suite)
    check(take("END ") == f"END {suite} 0", suite)


def verify_offline(take, suite):
    gone = int(suite[-1])
    r = fields(take("MIX_OFFLINE "), "removed old fresh stale empty survivor seq0 seq1 queued")
    check(r["removed"] == gone and r["survivor"] == 1-gone and
          r["old"] > 0 and r["fresh"] > 0 and r["old"] != r["fresh"] and
          r["stale"] == 2 and r["empty"] == 11 and r["queued"] == 6144 and
          0 < r["seq0"] <= r["seq1"] - 16, r)
    for side in range(2):
        check(take("MIX_SCOPE_READ ") == f"MIX_SCOPE_READ side={side} data_ok=1", suite)
    check(take("END ") == f"END {suite} 0", suite)


def verify_survive(take, suite):
    gone = int(suite[-1])
    live = 1 - gone
    r = fields(take("MIX_SURVIVE "), "removed old fresh writer written errno elapsed_ns")
    check(r["removed"] == gone and r["writer"] == live and r["old"] > 0 and
          r["fresh"] > 0 and r["old"] != r["fresh"] and
          r["written"] == len(f"{REQUEST} swappiness=100") and not r["errno"] and r["elapsed_ns"] > 0, r)
    before, after = (snapshot(take, i, gone) for i in range(2))
    changes(take, live, {live: before, live+1: after})
    seq = []
    for side in range(2):
        check(take("MIX_SCOPE_LOG ") == f"MIX_SCOPE_LOG side={side}", suite)
        check(take("QD_SCOPE ") == "QD_SCOPE nid=0", suite)
        first, second = verify_daemon(take, "proactive-aa-75" if side == gone else "proactive-half")
        seq.extend((first["seq_anon"], second["seq_anon"]))
        for g, reason in ((first, "timer"), (second, "stop")):
            if g is second and side == live:
                verify_side(before, after, live, g, suite)
            else:
                check(g["reason"] == reason and not g["count"] and not g["tail"]["calls"] and
                      all(g[k]["queued"] == 1536 and not g[k]["taken"] for k in NAMES), suite)
        current = fields(take("MIX_EXIT "), "current")["current"]
        check(current == 0 if side == gone else current > 0, suite)
    seq.sort()
    check(all(a+16 <= b for a, b in zip(seq, seq[1:])), seq)
    for side in range(2):
        check(take("MIX_SCOPE_READ ") == f"MIX_SCOPE_READ side={side} data_ok=1", suite)
    check(take("END ") == f"END {suite} 0", suite)


def old_tickets(take, suite, gone):
    seq = []
    for side in range(2):
        check(take("MIX_SCOPE_LOG ") == f"MIX_SCOPE_LOG side={side}", suite)
        check(take("QD_SCOPE ") == "QD_SCOPE nid=0", suite)
        first, second = verify_daemon(take, "proactive-aa-75" if side == gone else "proactive-half")
        for g, reason in ((first, "timer"), (second, "stop")):
            seq.append(g["seq_anon"])
            check(g["reason"] == reason and not g["count"] and not g["tail"]["calls"] and
                  all(g[k]["queued"] == 1536 and not g[k]["taken"] for k in NAMES), suite)
        check(fields(take("MIX_EXIT "), "current")["current"] > 0, suite)
    return seq


def verify_recreate(take, suite):
    gone = int(suite[-1])
    rebound = "rebind" in suite
    swap = 0 if "recreate" in suite else 100
    if rebound:
        seq = old_tickets(take, suite, gone)
    r = fields(take("MIX_RECREATE "), "removed old fresh bytes swappiness written")
    check(r["removed"] == gone and r["old"] > 0 and r["fresh"] > 0 and r["old"] != r["fresh"]
          and r["bytes"] == REQUEST and r["swappiness"] == swap
          and r["written"] == len(f"{REQUEST} swappiness={swap}"), r)
    before, after = (snapshot(take, i, third=gone) for i in range(2))
    changes(take, gone, {gone: before, gone+1: after})
    check(before[1][1-gone] == after[1][1-gone], suite)
    state, cg = after[1][gone]
    initial = before[1][gone][1]
    delta = {k: cg[k]-initial[k] for k in cg}
    scan, steal = delta["pgscan"], delta["pgsteal"]
    check(scan == delta["pgscan_proactive"] >= steal >= REQUEST // PAGE and
          steal == delta["pgsteal_proactive"] == 8192-state["resident"] and bool(state["swapped"]) == bool(swap), delta)
    vm = [after[0][k]-before[0][k] for k in VM.split()]
    check(vm == [state["swapped"], scan-state["swapped"], 0, steal, 0, 0], vm)
    if rebound:
        check(take("MIX_SCOPE_LOG ") == f"MIX_SCOPE_LOG side={gone}", suite)
        check(take("QD_SCOPE ") == "QD_SCOPE nid=0", suite)
        first, second = verify_daemon(take, "proactive-aa-75")
        check(first["seq_anon"] >= max(seq)+16 and second["seq_anon"] >= first["seq_anon"]+16, suite)
        check(first["reason"] == "timer" and not first["count"] and not first["tail"]["calls"]
              and all(first[k]["queued"] == 1536 for k in NAMES), suite)
        verify_side(before, after, gone, second, suite)
        check(fields(take("MIX_EXIT "), "current")["current"] > 0, suite)
    else:
        seq = old_tickets(take, suite, gone)
        print(suite, "native scan", scan, "steal", steal)
    seq.sort()
    check(all(a+16 <= b for a, b in zip(seq, seq[1:])), seq)
    check(take("MIX_ORIGINAL ") == "MIX_ORIGINAL data_ok=1", suite)
    for side in range(2):
        check(take("MIX_SCOPE_READ ") == f"MIX_SCOPE_READ side={side} data_ok=1", suite)
    check(take("END ") == f"END {suite} 0", suite)


def verify_rolling(take, suite):
    gone = int(suite[-1])
    live = 1-gone
    r = fields(take("MIX_ROLL "), "removed old fresh busy")
    check(r["removed"] == gone and r["busy"] == 1 and r["old"] > 0 and r["fresh"] > 0 and
          r["fresh"] != r["old"], r)
    check(take("QD_SCOPE ") == "QD_SCOPE nid=0", suite)
    old, retired = verify_daemon(take, "proactive-aa-75")
    for g, why in ((old, "timer"), (retired, "stop")):
        check(g["reason"] == why and not g["count"] and not g["tail"]["calls"] and
              all(g[k]["queued"] == 1536 and not g[k]["taken"] for k in NAMES), suite)
    check(fields(take("MIX_EXIT "), "current")["current"] > 0, suite)
    points = [snapshot(take, 0, third=gone)]
    for i, side in enumerate((gone, live)):
        w = fields(take("MIX_SCOPE_WRITE "), "side bytes swappiness written errno elapsed_ns")
        check(w["side"] == side and w["bytes"] == REQUEST and w["swappiness"] == 100 and
              w["written"] == len(f"{REQUEST} swappiness=100") and not w["errno"] and
              w["elapsed_ns"] > 0, w)
        points.append(snapshot(take, i+1, third=gone))
        changes(take, side, {side: points[i], side+1: points[i+1]})
    seq = [old["seq_anon"], retired["seq_anon"]]
    check(seq[0]+16 <= seq[1], seq)
    for side in range(2):
        check(take("MIX_SCOPE_LOG ") == f"MIX_SCOPE_LOG side={side}", suite)
        check(take("QD_SCOPE ") == "QD_SCOPE nid=0", suite)
        if side == gone:
            new, = verify_daemon(take, "proactive-aa-75")
            high = verify_side(points[0], points[1], gone, new, suite)
        else:
            first, kept = verify_daemon(take, "proactive-half")
            check(first["reason"] == "timer" and not first["count"] and not first["tail"]["calls"]
                  and all(first[k]["queued"] == 1536 for k in NAMES), suite)
            check(first["seq_anon"] + 16 <= kept["seq_anon"], suite)
            seq.extend((first["seq_anon"], kept["seq_anon"]))
            low = verify_side(points[1], points[2], live, kept, suite)
        check(fields(take("MIX_EXIT "), "current")["current"] > 0, suite)
    seq.sort()
    check(all(a+16 <= b for a, b in zip(seq, seq[1:])) and
          seq[-1]+16 <= new["seq_anon"] and high > low, suite)
    check(take("MIX_ORIGINAL ") == "MIX_ORIGINAL data_ok=1", suite)
    for side in range(2):
        check(take("MIX_SCOPE_READ ") == f"MIX_SCOPE_READ side={side} data_ok=1", suite)
    check(take("END ") == f"END {suite} 0", suite)


def verify_direct(take, suite):
    split = "split" in suite
    full = int(suite[-1])
    first = 0 if split else full
    aged = []
    check(take("MIX_DIRECT ") == f"MIX_DIRECT first={first} rejected=5 nid=0", suite)
    points = [snapshot(take, 0, direct=True)]
    for i in range(2):
        side = first ^ i
        r = fields(take("MIX_DIRECT_MAX "), "side before limit after")
        check(r["side"] == side and r["before"] - r["limit"] == REQUEST and
              0 < r["after"] <= r["limit"], r)
        points.append(snapshot(take, i+1, direct=True))
        changes(take, side, {side: points[i], side+1: points[i+1]})
    seq = []
    for side in range(2):
        check(take("MIX_SCOPE_LOG ") == f"MIX_SCOPE_LOG side={side}", suite)
        check(take("QD_SCOPE ") == "QD_SCOPE nid=0", suite)
        idle, g = verify_daemon(take, "tail-full" if split and side == full else "tail-half")
        check(idle["reason"] == "timer" and not idle["count"] and not idle["tail"]["calls"]
              and all(idle[k]["queued"] == 1536 for k in NAMES), suite)
        check(idle["seq_anon"]+16 <= g["seq_anon"], suite)
        seq.extend((idle["seq_anon"], g["seq_anon"]))
        i = first ^ side
        vm0, a = points[i]
        vm1, b = points[i+1]
        check(a[1-side] == b[1-side], suite)
        z, c1 = b[side]
        c = {k: c1[k]-a[side][1][k] for k in c1}
        used = [g[k]["taken"] for k in NAMES]
        validate_active(g, used, suite)
        local_result(z, used)
        ia, fi, af, aa = used
        check(c["pgscan"] == c["pgscan_direct"] == ia+fi and
              c["pgsteal"] == c["pgsteal_direct"] == fi >= REQUEST // PAGE and
              c["pgrefill"] == c["pgdeactivate"] == af+aa, c)
        delta = [vm1[k]-vm0[k] for k in VM.split()]
        check(delta == [ia, fi, 0, fi, 0, 0], delta)
        aged.append(aa)
        print(suite, "side", side, "direct", used)
        check(fields(take("MIX_EXIT "), "current")["current"] > 0, suite)
    if split:
        check(aged[full] > aged[1-full], aged)
    seq.sort()
    check(all(a+16 <= b for a, b in zip(seq, seq[1:])), seq)
    for side in range(2):
        check(take("MIX_SCOPE_READ ") == f"MIX_SCOPE_READ side={side} data_ok=1", suite)
    check(take("END ") == f"END {suite} 0", suite)
