"""Two independent fixed pressure waves on the same background daemon."""
from check_mix import PAGE, STATE, VM, baseline, tagged
from check_quota_daemon import verify_daemon
from check_repeat import check, fields

NAMES = ("anon", "file", "active", "active_anon")


def state(take, phase):
    return tagged(take, "MIX_STATE phase=" + phase, STATE), tagged(take, "MIX_VM phase=" + phase, VM)


def read_wave(take, wave, *, previous=None, refresh=True, continued=None):
    suite = f"refresh wave={wave}"
    check(take("ZONE_PCP ") == f"ZONE_PCP wave={wave} fraction=512", suite)
    check(take("ZONE_POLICY ") == "ZONE_POLICY swappiness=100", suite)
    pre = fields(take("PRE "), "free min low high managed bg direct used")
    if previous is not None:
        a, v0 = previous
    elif continued is not None:
        check(wave == 2, wave)
        a, v0 = state(take, "before2")
        check(v0 == continued[1] and all(a[k] == continued[0][k] for k in a if k != "bytes"),
              "workload changed between pressure waves")
    elif wave == 1:
        a, v0 = baseline(take, True)
    else:
        a, v0 = state(take, "before2")
        check(a["present"] == a["resident"] == 8192 and a["swapped"] == a["swap"] == a["cached"] == 0, a)
        check(a["active_anon"] == a["active_file"] == 5120 * PAGE and
              a["inactive_anon"] == a["inactive_file"] == 3072 * PAGE and a["bytes"] > 128 * PAGE, a)
    ticket = fields(take("MIX_WAVE "), "wave staged retired") if refresh else dict(
        wave=wave, staged=2, retired=1)
    check(ticket["wave"] == wave and ticket["staged"] == ticket["retired"] + 1, ticket)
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
    check(c["max"] == c["oom"] == c["oom_kill"] == 0, c)
    for k in ("pgscan", "pgsteal"):
        check(1024 <= c[k] == c[k+"_kswapd"] <= w[k+"_kswapd"], c)
    check(c["pgscan"] >= c["pgsteal"] and w["pgscan_kswapd"] >= w["pgsteal_kswapd"] ==
          w["pgsteal_file"] + w["pgsteal_anon"], w)
    check(not any(cg[0][k] for k in ("max", "oom", "oom_kill", "pgscan_direct", "pgsteal_direct")), cg)
    check(vm[0]["pgscan_kswapd"] == v0["bg"] and cg[0]["pgrefill"] == v0["refill"] and
          cg[0]["pgdeactivate"] == v0["deact"], cg)
    return ticket["staged"], a, v0, w, c, vm, cg


def ticket_deactivated(g):
    aged = sum(r["aged"] for r in g["aging"] + g["aging_anon"]) + g["tail"]["aged"]
    return aged + (g["node_age"]["aged"] if "node_age" in g else 0)


def account(suite, a, v0, z, v, w, c, g, *, paired=False, expired=False, flex=False):
    check(v["refill"] - v0["refill"] == c["pgrefill"] and
          v["deact"] - v0["deact"] == c["pgdeactivate"], v)
    check(v["scan"] == v0["scan"] and v["steal"] == v0["steal"] and
          v["bg"] - v0["bg"] == w["pgscan_kswapd"], v)
    file = a["resident"] - z["resident"]
    anon = c["pgsteal"] - file
    check(0 <= anon <= w["pgsteal_anon"] and 0 < file <= w["pgsteal_file"], z)
    check(z["present"] + z["swapped"] == a["present"] + a["swapped"] and z["in"] == a["in"] and
          z["swap"] == z["swapped"] * PAGE == z["cached"] + anon * PAGE + a["swap"] - a["cached"], z)
    check(z["out"] - a["out"] == z["swapped"] - a["swapped"] >= g["pageout"], z)
    if flex:
        check(g["anon"]["taken"] == g["pageout"] + g["anon"]["reclaimed"] and
              g["file"]["taken"] == g["file"]["reclaimed"], suite)
    elif paired:
        from check_quota_guest import totals
        used_pair, sent = totals([g], allow_cache=True, expired=expired)
        retry = g.get("reuse", {}).get("reclaimed", 0)
        initial = used_pair["anon"]["reclaimed"] - retry
        check(0 <= initial <= a["cached"] // PAGE, a)
        print("paired cached reclaimed", initial, "new pageout", sent, "retry reclaimed", retry)
    else:
        check(g["pageout"] == g["anon"]["taken"] and not g["anon"]["reclaimed"] and
              g["file"]["taken"] == g["file"]["reclaimed"], suite)
    names = ("anon", "file", "active", "active_anon")
    used = [g[k]["taken"] for k in names]
    scan = c["pgscan"] - sum(used[:2])
    steal = c["pgsteal"] - sum(g[k]["reclaimed"] for k in names[:2])
    aged = ticket_deactivated(g)
    refill = c["pgrefill"] - sum(used[2:])
    deact = c["pgdeactivate"] - aged
    print(f"{suite} rounds={g['count']} taken={used} tail={g['tail']['calls']} "
          f"other_scan={scan} other_steal={steal} other_refill={refill} other_deact={deact}")
    check(scan >= steal >= 0 and refill >= deact >= 0 and
          anon >= g["anon"]["reclaimed"] and file >= g["file"]["reclaimed"], c)
    return used


def attribute(wave, data, after, gens):
    suite = f"refresh wave={wave}"
    gen, a, v0, w, c, _, _ = data
    z, v = after
    idle, g = gens[gen - 2:gen]
    used = account(suite, a, v0, z, v, w, c, g)
    names = NAMES
    check(all(g[k]["isolated"] == g[k]["taken"] > 0 and not idle[k]["dropped"] for k in names), used)
    check(idle["stop"]["reason"] == 0 and g["stop"]["reason"] > 0, suite)
    print("background refusal", g["stop"])
    from check_quota_daemon import amounts
    changed = [r["idx"] for r in g["rows"] if r["assigned_file"] !=
               amounts("bg-alt", r["before_anon"] + r["before_file"])[1]]
    check(changed, suite)
    print("alternate rows", changed)
    check(g["reason"] == "pri" and all(not g[k]["dropped"] for k in names), suite)
    def deep_row(i, r):
        if r["priority"] != 1 or r["before_anon"] + r["before_file"] <= 1024:
            return False
        if not all(r["taken_" + k] == r["assigned_" + k] > 0 for k in names[:2]):
            return False
        return all(x["aged"] == x["taken"] == x["assigned"] > 0
                   for x in (g["aging"][i], g["aging_anon"][i]))
    check(any(deep_row(i, r) for i, r in enumerate(g["rows"])), suite)
    check(g["tail"]["calls"] > 0 and used[3] > g["tail"]["taken"], suite)


def verify_refresh(take):
    one = read_wave(take, 1)
    check(one[0] == 2 and all(not x for x in one[6][0].values()), one[6][0])
    mid = state(take, "after1")
    if mid[0]["active_file"] < 2048 * PAGE:
        check(take("MIX_GAP ") == "MIX_GAP after=2 again=1", "no failed bind before reload")
    reset = fields(take("MIX_RESET "), "data_ok staged retired")
    check(reset["data_ok"] == 1 and reset["retired"] >= 2 and
          reset["staged"] - reset["retired"] in (0, 1), reset)
    two = read_wave(take, 2)
    check(two[0] >= reset["retired"] + 2 and two[0] > reset["staged"], reset)
    check(two[5][0] == one[5][1], "inter-wave system reclaim")
    for k, old in one[6][1].items():
        # MADV_COLD can deactivate pages while resetting the workload.
        new = two[6][0][k]
        check(new >= old if k in ("pgrefill", "pgdeactivate") else new == old, (k, old, new))
    check(all(mid[1][k] == two[2][k] for k in mid[1] if k not in ("refill", "deact")) and
          mid[0]["out"] == two[1]["out"] and mid[0]["in"] <= two[1]["in"], mid)
    gens = verify_daemon(take, "bg-alt", stop=True, refresh=True)
    check(len(gens) >= two[0], len(gens))
    for g in gens:
        if g["gen"] in (one[0], two[0]):
            continue
        check(g["reason"] == ("stop" if g["gen"] == len(gens) else "timer") and
              not g["count"] and not g["tail"]["calls"] and not g["stop"]["reason"] and
              all(g[k]["queued"] == 1792 for k in NAMES), g["gen"])
    check(fields(take("MIX_EXIT "), "current")["current"] > 0, "exit")
    end = state(take, "after")
    check(take("MIX_READ ") == "MIX_READ data_ok=1 oom=0 killed=0", "readback")
    check(take("END ") == "END kswapd-bg-refresh 0", "guest exit")
    left = [mid[0][k] // PAGE for k in ("inactive_anon", "inactive_file", "active_file", "active_anon")]
    check(left[2] >= 2048 or gens[2]["retry"]["again"] > 0, left)
    print("after1 LRU pages", left, "retry", gens[2]["retry"], "generations", one[0], two[0])
    attribute(1, one, mid, gens)
    attribute(2, two, end, gens)
