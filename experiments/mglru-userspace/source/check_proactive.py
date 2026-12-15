"""One ordinary memory.reclaim write outside a sleeping workload's memcg."""
from check_mix import PAGE, STATE, VM, baseline, tagged
from check_quota_daemon import verify_daemon
from check_repeat import check, fields

MODES = ("qd-proactive-guard", "qd-proactive-half", "qd-proactive-n0", "qd-proactive-n1")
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


def verify_proactive(take, suite):
    check(suite in MODES, suite)
    guard = suite == MODES[0]
    a, v0 = baseline(take, True)
    node = int(suite[-1]) if suite in MODES[2:] else None
    if node is not None:
        placement(take, node, 0, a)
        check(take("MIX_NODE_GUARDS ") == f"MIX_NODE_GUARDS nid={node} rejected=5", suite)
    c0 = tagged(take, "MIX_PRO_CG point=0", CG)
    write = fields(take("MIX_PRO_WRITE "), "bytes swappiness written errno elapsed_ns")
    check(write["bytes"] == REQUEST and write["swappiness"] == 100 and write["errno"] == 0 and
          write["written"] == len(f"{REQUEST} swappiness=100") and write["elapsed_ns"] > 0, write)
    if node is not None:
        check(take("QD_NODE ") == f"QD_NODE nid={node}", suite)
    gens = verify_daemon(take, "tail-half" if guard else "proactive-half")
    check(len(gens) == 2, suite)
    idle, g = gens
    check(idle["reason"] == "timer" and not idle["count"] and not idle["tail"]["calls"] and
          all(idle[k]["queued"] == 1536 for k in NAMES), suite)
    check(fields(take("MIX_EXIT "), "current")["current"] > 0, suite)
    c1 = tagged(take, "MIX_PRO_CG point=1", CG)
    z = tagged(take, "MIX_STATE phase=after", STATE)
    v1 = tagged(take, "MIX_VM phase=after", VM)
    if node is not None:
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
        check(g["reason"] in ("stop", "pri") and g["count"] and sum(used[:2]) > 0 and
              all(not g[k]["dropped"] for k in NAMES), suite)
        check(g["anon"]["reclaimed"] + g["file"]["reclaimed"] + g["pageout"] > 0, suite)
        check(all(g[k]["taken"] == g[k]["isolated"] > 0 for k in NAMES), used)
        check(g["tail"]["calls"] and g["tail"]["taken"] < used[3], g["tail"])
        check(g["pageout"] == used[0] and not g["anon"]["reclaimed"] and
              g["file"]["reclaimed"] == used[1], used)
        check(all(pair == (0, 0) for pair in other.values()) and refill == deact == 0, other)
        check(a["active_anon"] - z["active_anon"] == used[3] * PAGE and
              a["active_file"] - z["active_file"] == used[2] * PAGE, z)
