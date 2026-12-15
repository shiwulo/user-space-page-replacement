"""Two mixed waves over the same sleeping task and unreset swap cache."""
from check_mix import PAGE
from check_quota_daemon import verify_daemon
from check_refresh import NAMES, account, read_wave, state, ticket_deactivated
from check_repeat import check, fields


def check_prefix(g, cached, probe, service):
    raw, fifo = g["anon_raw"], g["anon_fifo"]
    used = g["anon"]["taken"]
    # The only unmapped swap slots in this sleeping fixture are the
    # previous wave's clean writes. Neither a flag nor a PTE is a steal.
    def clean(flag):
        return flag & 12 == 8

    check(0 < cached < len(raw) and 0 < used <= len(raw) == len(fifo) and
          sum(map(clean, raw)) == cached and
          (service or (used <= cached and all(clean(f) for f in raw[:used]))),
          ("initial prefix", used, cached, len(raw)))
    if probe:
        check(used >= 1552 and len(raw) >= 2576 and
              all(not f & 8 for f in raw[2560:2576]), "probe source")
        check(fifo == raw[:1536] + raw[2560:2576] + raw[1536:2560] + raw[2576:],
              "probe order")
    else:
        check(all(clean(f) == (i < cached) for i, f in enumerate(fifo)), "cached prefix")
    start = 0
    for row in g["rows"]:
        n = row["taken_anon"]
        prior = sum(map(clean, fifo[start:start + n]))
        check(row["isolated_anon"] == n and row["reclaimed_anon"] == prior and
              row["pageout"] == n - prior, row)
        start += n
    expected = max(0, used - cached) if service else 16 if probe else 0
    check(start == used and g["pageout"] == expected and
          g["anon"]["reclaimed"] == used - expected > 0, (used, expected))
    print("cycle second wave cached steals", used - expected, "new writes", expected)


def checked_wave(wave, data, end, g, probe=False, service=0):
    gen, a, v0, w, c, vm, _ = data
    z, v = end
    print("cycle", wave, "gen", gen, g["policy"], "offers", g["offers"],
          "stop", g["stop"]["reason"], "node_calls", g["node_age"]["calls"],
          "cache", a["cached"] // PAGE, z["cached"] // PAGE)
    used = account(f"cycle wave {wave}", a, v0, z, v, w, c, g, flex=wave == 2)
    check(sum(v["scan_" + k] - v0["scan_" + k] for k in ("anon", "file")) ==
          w["pgscan_kswapd"], "guest scans")
    for sample, point in zip((v0, v), vm):
        for key in ("steal_anon", "steal_file"):
            check(sample[key] == point["pg" + key], (sample, point))
    for k in ("anon", "file"):
        scans = v["scan_" + k] - v0["scan_" + k]
        check(scans - g[k]["taken"] >= w["pgsteal_" + k] - g[k]["reclaimed"] >= 0,
              ("outside target", k, scans))
    print("outside target", "scanned", w["pgscan_kswapd"] - c["pgscan"],
          "reclaimed", w["pgsteal_kswapd"] - c["pgsteal"])
    check(g["count"] > 0 and not g["stop"]["reason"] and
          all(not g[k]["dropped"] and g[k]["taken"] == g[k]["isolated"] for k in NAMES), used)
    check(c["pgscan"] == sum(used[:2]) and
          c["pgsteal"] == g["anon"]["reclaimed"] + g["file"]["reclaimed"] and
          c["pgrefill"] == sum(used[2:]) and c["pgdeactivate"] == ticket_deactivated(g), c)
    check(z["out"] - a["out"] == g["pageout"] and
          a["resident"] - z["resident"] == g["file"]["reclaimed"] and
          z["cached"] == a["cached"] + PAGE * (g["pageout"] - g["anon"]["reclaimed"]), z)
    check(g["reason"] in ("timer", "stop"), g["reason"])
    for kind, name in (("anon", "active_anon"), ("file", "active")):
        # This sleeper cannot promote pages or refault between samples.
        aged = g[name]["taken"]
        check(a["active_" + kind] - z["active_" + kind] == aged * PAGE and
              z["inactive_" + kind] - a["inactive_" + kind] ==
              (aged - g[kind]["reclaimed"]) * PAGE, (kind, aged, a, z))
    if service:
        check(g["service"] == service and g["policy"] == "bg-flex", g["policy"])
        before = assigned = taken = 0
        for row in g["rows"]:
            b = row["before_anon"] + row["before_file"]
            n = row["assigned_anon"] + row["assigned_file"]
            actual = row["taken_anon"] + row["taken_file"]
            check(n == (b * service + 99) // 100 and actual <= n, row)
            before += b
            assigned += n
            taken += actual
        check(0 < taken == c["pgscan"] <= assigned <= before and
              (assigned < before) == (service < 100), (before, assigned, taken))
        print("service", service, "original", before, "assigned", assigned, "taken", taken)
    if wave == 1:
        first_policy = "bg-flex" if service else "bg-follow"
        check(g["offers"] == [3072] * 4, g["offers"])
        check(g["node_age"]["calls"] and g["reason"] == "timer" and g["policy"] == first_policy and
              g["file"]["reclaimed"] > 2688 and z["cached"] == z["swap"] > 0, z)
    else:
        pages = [a[k] // PAGE for k in ("inactive_anon", "inactive_file", "active_file", "active_anon")]
        check(g["policy"] == "bg-flex" and g["offers"] == pages and
              0 < min(pages[1:]) < 3072, (g["offers"], pages))
        check_prefix(g, a["cached"] // PAGE, probe, service)


def verify_cycle(take, *, probe=False, service=0):
    check(take("MIX_BOOST ") == "MIX_BOOST disabled=1", "boost")
    one = read_wave(take, 1)
    check(one[0] == 2 and not any(one[6][0].values()), one[0])
    mid = state(take, "after1")
    two = read_wave(take, 2, continued=mid)
    check(two[0] > one[0] and two[5][0] == one[5][1] and two[6][0] == one[6][1],
          "inter-wave reclaim or aging")
    gens = verify_daemon(take, "bg-follow", stop=True, refresh=True, cycle=not service,
                         probe=probe, service=service)
    check(len(gens) >= two[0], len(gens))
    for g in gens:
        if g["gen"] in (one[0], two[0]):
            continue
        check(g["reason"] == ("stop" if g is gens[-1] else "timer") and not g["count"] and
              not g["tail"]["calls"] and not g["node_age"]["calls"] and not g["stop"]["reason"] and
              all(g[k]["selected"] == g[k]["queued"] for k in NAMES), g["gen"])
    current = fields(take("MIX_EXIT "), "current")["current"]
    check(current > 0, "exit")
    end = state(take, "after")
    check(take("MIX_BOOST ") == "MIX_BOOST restored=1", "restore")
    check(take("MIX_READ ") == "MIX_READ data_ok=1 oom=0 killed=0", "readback")
    mode = "kswapd-bg-cycle-probe" if probe else "kswapd-bg-cycle"
    if service:
        mode = f"kswapd-bg-service{service}"
    check(take("END ") == f"END {mode} 0", "guest exit")
    checked_wave(1, one, mid, gens[one[0] - 1], service=service)
    checked_wave(2, two, end, gens[two[0] - 1], probe, service)
