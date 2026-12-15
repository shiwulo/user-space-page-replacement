"""One ordinary memory.reclaim write outside a sleeping workload's memcg."""
from check_mix import PAGE, STATE, VM, baseline, tagged
from check_quota_daemon import verify_daemon
from check_repeat import check, fields

MODES = ("qd-proactive-guard", "qd-proactive-half", "qd-proactive-n0", "qd-proactive-n1",
         "qd-proactive-dual0", "qd-proactive-dual1",
         "qd-proactive-pair0", "qd-proactive-pair1",
         "qd-proactive-split0", "qd-proactive-split1")
CG = ("max oom oom_kill pgscan pgsteal pgscan_proactive pgsteal_proactive "
      "pgscan_direct pgsteal_direct pgscan_kswapd pgsteal_kswapd pgrefill pgdeactivate")
NAMES = ("anon", "file", "active", "active_anon")
REQUEST = 2 * 1024**2


def placement(take, nid, point, state):
    remaining = set(range(4))
    keys = ("inactive_anon", "inactive_file", "active_file", "active_anon")
    for _ in keys:
        row = fields(take("MIX_NODE "), "point class nid local remote")
        k = row["class"]
        check(k in remaining and row["point"] == point and row["nid"] == nid and
              row["remote"] == 0 and row["local"] == state[keys[k]] > 0, row)
        remaining.remove(k)


LRU = "inactive_anon inactive_file active_file active_anon"
DUAL = "present swapped resident " + LRU


def dual_snapshot(take, point, state):
    rows = []
    for nid in range(2):
        r = fields(take("MIX_DUAL "), "point nid offset " + DUAL)
        check((r["point"], r["nid"], r["offset"]) == (point, nid, nid * 8192 * PAGE), r)
        check(r["present"] + r["swapped"] == 8192 and r["resident"] <= 8192, r)
        check(all(r[k] % PAGE == 0 for k in LRU.split()), r)
        check(r["inactive_file"] + r["active_file"] == r["resident"] * PAGE and
              r["present"] * PAGE <= r["inactive_anon"] + r["active_anon"] <= 8192 * PAGE, r)
        if not point:
            check(r["present"] == r["resident"] == 8192 and
                  r["inactive_anon"] == r["inactive_file"] == 3072 * PAGE and
                  r["active_anon"] == r["active_file"] == 5120 * PAGE, r)
        rows.append(r)
    check(all(rows[0][k] + rows[1][k] == state[k] for k in DUAL.split()), state)
    return rows


def local_result(local, used):
    check(local["swapped"] == used[0] and 8192 - local["resident"] == used[1] and
          local["active_file"] == (5120 - used[2]) * PAGE and
          local["active_anon"] == (5120 - used[3]) * PAGE and
          local["inactive_anon"] + local["active_anon"] == 8192 * PAGE, local)


def read_ticket(take, suite, node, guard, full=False):
    if node is not None:
        check(take("QD_NODE ") == f"QD_NODE nid={node}", suite)
    policy = "tail-half" if guard else "proactive-aa-full" if full else "proactive-half"
    gens = verify_daemon(take, policy)
    check(len(gens) == 2, suite)
    idle, g = gens
    check(idle["reason"] == "timer" and not idle["count"] and not idle["tail"]["calls"] and
          all(idle[k]["queued"] == 1536 for k in NAMES), suite)
    current = fields(take("MIX_EXIT "), "current")["current"]
    check(current > 0, suite)
    return idle, g, current


def validate_active(g, used, suite, *, retained=0):
    reasons = ("timer",) if suite in ("qd-direct-renewal0", "qd-direct-renewal1", "qd-direct-second0", "qd-direct-second1", "qd-direct-extend0", "qd-direct-extend1", "qd-direct-tight0", "qd-direct-tight1", "qd-direct-ref0", "qd-direct-ref1", "qd-direct-rise0", "qd-direct-rise1", "qd-direct-stay0", "qd-direct-stay1", "qd-direct-override0", "qd-direct-override1", "qd-direct-native0", "qd-direct-native1", "qd-direct-nodes0", "qd-direct-nodes1", "qd-direct-survive0", "qd-direct-survive1", "qd-direct-rebind0", "qd-direct-rebind1", "qd-direct-restart0", "qd-direct-restart1", "qd-direct-resume0", "qd-direct-resume1", "qd-direct-initial0", "qd-direct-initial1", "qd-direct-inherit0", "qd-direct-inherit1", "qd-direct-tune0", "qd-direct-fitlow0", "qd-direct-fitlow1", "qd-direct-fithigh0", "qd-direct-fithigh1", "qd-direct-fixedlow0", "qd-direct-fixedlow1", "qd-direct-fixedhigh0", "qd-direct-fixedhigh1", "qd-direct-fitmid0", "qd-direct-fitmid1", "qd-direct-filemap0", "qd-direct-filemap1", "qd-direct-mapctl0", "qd-direct-mapctl1", "qd-direct-tune1") else ("stop", "pri")
    check(g["reason"] in reasons and g["count"] and sum(used[:2]) > 0 and
          all(not g[k]["dropped"] for k in NAMES), suite)
    check(g["anon"]["reclaimed"] + g["file"]["reclaimed"] + g["pageout"] > 0, suite)
    check(all(g[k]["taken"] == g[k]["isolated"] > 0 for k in NAMES), used)
    check(g["tail"]["calls"] and g["tail"]["taken"] < used[3], g["tail"])
    check(g["pageout"] == used[0] and not g["anon"]["reclaimed"] and
          g["file"]["reclaimed"] == used[1] - retained, used)


def combined(a, b):
    result = {k: {f: a[k][f] + b[k][f] for f in ("taken", "reclaimed")} for k in NAMES}
    for k in ("count", "aging", "aging_anon"):
        result[k] = a[k] + b[k]
    result["tail"] = {"aged": a["tail"]["aged"] + b["tail"]["aged"]}
    return result


def dual_result(rows, node, used, other, deact):
    local, remote = rows[node], rows[1 - node]
    local_result(local, used)
    check(other["file"][0] == other["file"][1] == 8192 - remote["resident"] > 0 and
          other["anon"][0] == remote["swapped"] + other["anon"][1] and
          (8192 - other["anon"][1]) * PAGE == remote["inactive_anon"] + remote["active_anon"] and
          remote["swapped"] > 0, remote)
    check(deact > 0 and remote["active_anon"] + remote["active_file"] == (10240 - deact) * PAGE
          and max(remote["active_anon"], remote["active_file"]) <= 5120 * PAGE, remote)


def verify_proactive(take, suite):
    check(suite in MODES, suite)
    guard = suite == MODES[0]
    dual = suite in MODES[4:]
    pair = suite in MODES[6:]
    if dual:
        a = tagged(take, "MIX_STATE phase=before", STATE)
        v0 = tagged(take, "MIX_VM phase=before", VM)
        check(a["swap"] == a["cached"] == 0 and a["bytes"] >= 32768 * PAGE, a)
    else:
        a, v0 = baseline(take, True)
    node = int(suite[-1]) if suite in MODES[2:] else None
    if dual:
        dual_snapshot(take, 0, a)
        check(take("MIX_DUAL_GUARDS ") == f"MIX_DUAL_GUARDS nid={node} rejected=4", suite)
    elif node is not None:
        placement(take, node, 0, a)
        check(take("MIX_NODE_GUARDS ") == f"MIX_NODE_GUARDS nid={node} rejected=5", suite)
    if pair:
        check(take("MIX_PAIR ") == f"MIX_PAIR first={node} busy=2", suite)
    c0 = tagged(take, "MIX_PRO_CG point=0", CG)
    write = fields(take("MIX_PRO_WRITE "), "bytes swappiness written errno elapsed_ns")
    check(write["bytes"] == REQUEST and write["swappiness"] == 100 and write["errno"] == 0 and
          write["written"] == len(f"{REQUEST} swappiness=100") and write["elapsed_ns"] > 0, write)
    split = suite in MODES[8:]
    idle, g, current = read_ticket(take, suite, node, guard, split)
    if pair:
        idle2, second, current2 = read_ticket(take, suite, 1 - node, False)
        if split:
            check(g["active_anon"]["taken"] > second["active_anon"]["taken"], suite)
        starts = sorted(x["seq_anon"] for x in (idle, g, idle2, second))
        check(current == current2 and starts[0] == idle["seq_anon"] and
              all(a + 16 <= b for a, b in zip(starts, starts[1:])), starts)
    c1 = tagged(take, "MIX_PRO_CG point=1", CG)
    z = tagged(take, "MIX_STATE phase=after", STATE)
    v1 = tagged(take, "MIX_VM phase=after", VM)
    if dual:
        rows = dual_snapshot(take, 1, z)
        for nid in range(2):
            check(take("MIX_DUAL_READ ") == f"MIX_DUAL_READ nid={nid} data_ok=1", suite)
    elif node is not None:
        placement(take, node, 1, z)
    check(take("MIX_READ ") == "MIX_READ data_ok=1 oom=0 killed=0", suite)
    check(take("END ") == f"END {suite} 0", suite)

    # For memcg reclaim, global VM counters split by LRU type, not by route.
    c = {k: c1[k] - c0[k] for k in c0}
    v = {k: v1[k] - v0[k] for k in v0}
    check(min(c.values()) >= 0 and min(v.values()) >= 0, (c, v))
    check(not any(c0[k] for k in c0 if k not in ("pgrefill", "pgdeactivate")), c0)
    check(c["max"] == c["oom"] == c["oom_kill"] == 0 and v["scan"] == v["steal"] == v["bg"] == 0, c)
    for event in ("scan", "steal"):
        key = "pg" + event
        check(c[key + "_direct"] == c[key + "_kswapd"] == 0 and
              c[key] == c[key + "_proactive"] == v[event + "_anon"] + v[event + "_file"], (c, v))
    check(c["pgscan"] >= c["pgsteal"] >= REQUEST // PAGE, c)
    check(c["pgrefill"] == v["refill"] and c["pgdeactivate"] == v["deact"], (c, v))
    check(z["resident"] + v["steal_file"] == a["resident"] and
          z["present"] + z["swapped"] == a["present"] and z["in"] == a["in"] and
          z["swap"] == z["swapped"] * PAGE == z["cached"] + v["steal_anon"] * PAGE and
          z["out"] - a["out"] == z["swapped"] >= g["pageout"], z)

    if pair:
        for nid, ticket in ((node, g), (1 - node, second)):
            used = [ticket[k]["taken"] for k in NAMES]
            validate_active(ticket, used, suite)
            local_result(rows[nid], used)
            print(f"{suite} nid={nid} taken={used} rounds={ticket['count']}")
        g = combined(g, second)

    # Expose residuals, including native work outside a ticket's usable rows.
    other = {}
    for name in NAMES[:2]:
        scan = v["scan_" + name] - g[name]["taken"]
        steal = v["steal_" + name] - g[name]["reclaimed"]
        check(scan >= steal >= 0, (name, scan, steal))
        other[name] = (scan, steal)
    aged = sum(row["aged"] for row in g["aging"] + g["aging_anon"]) + g["tail"]["aged"]
    refill = v["refill"] - g["active"]["taken"] - g["active_anon"]["taken"]
    deact = v["deact"] - aged
    check(refill >= deact >= 0, (refill, deact))
    used = [g[k]["taken"] for k in NAMES]
    print(f"{suite} elapsed_ns={write['elapsed_ns']} rounds={g['count']} taken={used} "
          f"other_scan_steal={other} other_refill={refill} other_deact={deact}")
    if guard:
        check(g["reason"] == "pri" and not g["count"] and not g["tail"]["calls"] and
              all(g[k]["queued"] == 1536 for k in NAMES), suite)
    else:
        if pair:
            check(all(pair_counts == (0, 0) for pair_counts in other.values()) and
                  refill == deact == 0, (other, refill, deact))
            return
        validate_active(g, used, suite)
        if dual:
            check(refill == deact, (refill, deact))
            dual_result(rows, node, used, other, deact)
            return
        check(all(pair == (0, 0) for pair in other.values()) and refill == deact == 0, other)
        check(a["active_anon"] - z["active_anon"] == used[3] * PAGE and
              a["active_file"] - z["active_file"] == used[2] * PAGE, z)


def verify_peer(take):
    initial = None
    for point, phase in enumerate(("before", "after")):
        state = tagged(take, "MIX_STATE phase=" + phase, STATE)
        vm = tagged(take, "MIX_VM phase=" + phase, VM)
        rows = dual_snapshot(take, point, state)
        check(state["swap"] == state["cached"] == 0, state)
        snapshot = (vm, state["in"], state["out"],
                    [[r[k] for k in DUAL.split()] for r in rows])
        if not point:
            initial = snapshot
            check(take("MIX_DUAL_GUARDS ") == "MIX_DUAL_GUARDS nid=0 rejected=4", state)
            for nid in range(2):
                line = take("MIX_PEER_GUARD ")
                check(line == f"MIX_PEER_GUARD first={nid} binds=5 busy=9 retired=2 last={80*(nid+1)}", line)
        else:
            check(initial == snapshot, snapshot)
    for nid in range(2):
        check(take("MIX_DUAL_READ ") == f"MIX_DUAL_READ nid={nid} data_ok=1", nid)
    check(take("MIX_READ ") == "MIX_READ data_ok=1 oom=0 killed=0", state)
    check(take("END ") == "END qd-peer-guard 0", state)
