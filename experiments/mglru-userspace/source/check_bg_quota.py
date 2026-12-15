"""Attribute one global reclaim wave to the target and its single working ticket."""
from check_mix import PAGE, STATE, VM, baseline, tagged
from check_quota_daemon import verify_daemon
from check_repeat import check, fields


def verify_bg(take, suite):
    check(take("ZONE_PCP ") == "ZONE_PCP wave=1 fraction=512", suite)
    check(take("ZONE_POLICY ") == "ZONE_POLICY swappiness=100", suite)
    pre = fields(take("PRE "), "free min low high managed bg direct used")
    a, v0 = baseline(take, True)
    fill = fields(take("ZONE_FILL "), "free target pages final")
    check(fill["target"] == pre["min"] + pre["managed"] * 130 // 10000 - 384, fill)
    check(fill["pages"] <= 8192 and (fill["pages"] > 0) == (fill["free"] > fill["target"] + 64) and
          pre["min"] + 1536 < fill["final"] <= fill["target"] + 64 and
          pre["used"] + (fill["pages"] + 64) * PAGE < 736 * 1024**2, fill)
    start = fields(take("ZONE "), "start min low high managed scale")
    end = fields(take("ZONE_END "), "free high stable")
    check(start["scale"] == 145 and start["managed"] == pre["managed"] > 0, start)
    check(start["min"] == pre["min"] > 0 and 0 < pre["used"] < 736 * 1024**2, pre)
    for sample, factor in ((pre, 10), (start, 145)):
        gap = max(sample["min"] // 4, sample["managed"] * factor // 10000)
        check(sample["low"] == sample["min"] + gap and sample["high"] == sample["low"] + gap, sample)
    check(pre["direct"] == pre["bg"] == 0 and pre["free"] > pre["min"] + 1536, pre)
    check(start["min"] + 1536 < start["start"] < start["low"] < start["high"] < start["start"] + 8192, start)
    check(end["stable"] == 1 and end["free"] >= end["high"] == start["high"], end)
    vm, cg = [], []
    for i in range(2):
        vm.append(tagged(take, f"ZONE_VM point={i}", "pgscan_kswapd pgsteal_kswapd pgscan_direct "
                         "pgsteal_direct pgsteal_file pgsteal_anon"))
        cg.append(tagged(take, f"ZONE_CG point={i}", "max oom oom_kill pgscan pgsteal pgscan_kswapd "
                         "pgsteal_kswapd pgscan_direct pgsteal_direct pgrefill pgdeactivate"))
    def delta(pair):
        d = {k: pair[1][k] - pair[0][k] for k in pair[0]}
        check(min(d.values()) >= 0 and d["pgscan_direct"] == d["pgsteal_direct"] == 0, d)
        return d
    w, c = delta(vm), delta(cg)
    check(c["max"] == c["oom"] == c["oom_kill"] == cg[0]["pgscan"] == cg[0]["pgsteal"] == 0, c)
    for k in ("pgscan", "pgsteal"):
        check(1024 <= c[k] == c[k+"_kswapd"] <= w[k+"_kswapd"], c)
    check(c["pgscan"] >= c["pgsteal"] and w["pgscan_kswapd"] >= w["pgsteal_kswapd"] ==
          w["pgsteal_file"] + w["pgsteal_anon"], w)
    compact = suite == "kswapd-bg-compact"
    alt = compact or suite == "kswapd-bg-alt"
    reserve = alt or suite == "kswapd-bg-reserve"
    stop = reserve or suite == "kswapd-bg-stop"
    deep = stop or suite == "kswapd-bg-deep"
    wide = suite == "kswapd-bg-wide"
    reverse = suite == "kswapd-direct-guard"
    gens = verify_daemon(take, "tail-half" if reverse else "bg-alt" if alt else "bg-reserve" if reserve else "bg-deep" if deep else "bg-wide" if wide else "bg-half", stop)
    check(len(gens) == 2, suite)
    idle, g = gens
    check(not idle["count"] and not idle["tail"]["calls"] and idle["reason"] == "timer", suite)
    check(fields(take("MIX_EXIT "), "current")["current"] > 0, suite)
    z = tagged(take, "MIX_STATE phase=after", STATE)
    v = tagged(take, "MIX_VM phase=after", VM)
    if compact:
        check(take("MIX_COMPACT ") == "MIX_COMPACT large_errno=11", suite)
        fresh = verify_daemon(take, "bg-compact")
        check(len(fresh) == 2 and [t["reason"] for t in fresh] == ["timer", "stop"] and
              fresh[0]["seq_anon"] >= g["seq_anon"] + 16, suite)
        for t in fresh:
            check(not t["count"] and not t["tail"]["calls"] and
                  all(t[k]["queued"] == 768 for k in ("anon", "file", "active", "active_anon")), suite)
        check(fields(take("MIX_EXIT "), "current")["current"] > 0, suite)
        final = tagged(take, "MIX_STATE phase=compact", STATE)
        vm2 = tagged(take, "MIX_VM phase=compact", VM)
        check(vm2 == v and all(final[k] == z[k] for k in z if k != "bytes"), final)
    check(take("MIX_READ ") == "MIX_READ data_ok=1 oom=0 killed=0", suite)
    check(take("END ") == f"END {suite} 0", suite)
    check(v["refill"] - v0["refill"] == c["pgrefill"] and
          v["deact"] - v0["deact"] == c["pgdeactivate"], v)
    check(v["scan"] == v0["scan"] and v["steal"] == v0["steal"] and
          v["bg"] - v0["bg"] == w["pgscan_kswapd"], v)
    file = a["resident"] - z["resident"]
    anon = c["pgsteal"] - file
    check(0 <= anon <= w["pgsteal_anon"] and 0 < file <= w["pgsteal_file"], z)
    check(z["present"] + z["swapped"] == a["present"] and z["in"] == a["in"] and
          z["swap"] == z["swapped"] * PAGE == z["cached"] + anon * PAGE, z)
    check(z["out"] - a["out"] == z["swapped"] >= g["pageout"], z)
    check(g["pageout"] == g["anon"]["taken"] and not g["anon"]["reclaimed"] and
          g["file"]["taken"] == g["file"]["reclaimed"], suite)
    names = ("anon", "file", "active", "active_anon")
    used = [g[k]["taken"] for k in names]
    scan = c["pgscan"] - sum(used[:2])
    steal = c["pgsteal"] - sum(g[k]["reclaimed"] for k in names[:2])
    aged = sum(r["aged"] for r in g["aging"] + g["aging_anon"]) + g["tail"]["aged"]
    refill = c["pgrefill"] - sum(used[2:])
    deact = c["pgdeactivate"] - aged
    print(f"{suite} rounds={g['count']} taken={used} tail={g['tail']['calls']} "
          f"other_scan={scan} other_steal={steal} other_refill={refill} other_deact={deact}")
    check(scan >= steal >= 0 and refill >= deact >= 0 and
          anon >= g["anon"]["reclaimed"] and file >= g["file"]["reclaimed"], c)
    if reverse:
        check(g["reason"] == "pri" and not g["count"] and not g["tail"]["calls"] and
              all(x[k]["queued"] == 1536 for x in gens for k in names), suite)
        return
    check(all(g[k]["isolated"] == g[k]["taken"] > 0 and not idle[k]["dropped"] for k in names), used)
    if stop:
        check(idle["stop"]["reason"] == 0 and g["stop"]["reason"] > 0, suite)
        print("background refusal", g["stop"])
    if alt:
        from check_quota_daemon import amounts
        changed = [r["idx"] for r in g["rows"] if r["assigned_file"] !=
                   amounts("bg-alt", r["before_anon"] + r["before_file"])[1]]
        check(changed, suite)
        print("alternate rows", changed)
    if deep:
        check(g["reason"] == "pri" and all(not g[k]["dropped"] for k in names), suite)
        def deep_row(i, r):
            if r["priority"] != 1 or r["before_anon"] + r["before_file"] <= 1024:
                return False
            if not all(r["taken_" + k] == r["assigned_" + k] > 0 for k in names[:2]):
                return False
            return all(x["aged"] == x["taken"] == x["assigned"] > 0
                       for x in (g["aging"][i], g["aging_anon"][i]))
        check(any(deep_row(i, r) for i, r in enumerate(g["rows"])), suite)
    if wide:
        check(any(r["before_anon"] + r["before_file"] > 512 for r in g["rows"]), suite)
    check(g["tail"]["calls"] > 0 and used[3] > g["tail"]["taken"], suite)
