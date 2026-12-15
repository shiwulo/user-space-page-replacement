"""Cross-check a standalone quota daemon against individual windows or a burst."""
from check_mix import PAGE, STATE, VM, baseline, check_pressure, pressure_delta, tagged
from check_quota_daemon import verify_daemon, EARLY, BUDGET
from check_repeat import check, fields


def long_coverage(gens):
    active = []
    for g in gens:
        n = sum(r["taken_anon"] + r["taken_file"] > 0 for r in g["rows"])
        check(n <= g["count"] <= 64 and not g["overflow"], g["gen"])
        active.append(n)
    print(f"long inactive_rounds={active} total={sum(active)} "
          f"events={[g['reason'] for g in gens]} waits={[g['waits'] for g in gens]}")
    check(sum(active) > 64 and sum(n > 0 for n in active) >= 2, active)
    check(any(n and g["reason"] == "timer" for g, n in zip(gens[1:-1], active[1:-1])), active)
    check(active[-1] > 0 and gens[-1]["reason"] == "stop", active)


def verify_guest(take, suite):
    paced = suite.startswith("qd-long-")
    drop = 32 if paced else 128
    budget_guard = suite == "qd-budget-guard"
    tri_guard = budget_guard or suite in ("qd-tri-guard", "qd-early-guard")
    wide_guard = suite == "qd-wide-guard"
    blocked = wide_guard or suite == "qd-blocked"
    tail_guard = suite == "qd-tail-guard"
    quad_guard = tail_guard or suite == "qd-quad-guard"
    restart = suite == "qd-restart"
    expired = suite == "qd-expire"
    stall = expired or suite == "qd-stall"
    bg_guard = suite == "qd-bg-guard"
    quad = bg_guard or stall or restart or quad_guard or suite.startswith(("qd-burst-quad-", "qd-burst-tail-", "qd-long-tail-"))
    a, v0 = baseline(take, quad)
    if bg_guard:
        check(take("MIX_BG ") == "MIX_BG guards=4 limit=1024", suite)
    if restart:
        info = fields(take("MIX_RESTART "), "old new busy killed stale unused")
        check(0 < info["old"] and info["old"] + 16 <= info["new"] < 2**64 - 16 and
              info["busy"] == info["killed"] == info["stale"] == 1 and info["unused"] == 6144, info)
    if quad_guard:
        check(take("MIX_QUAD ") == f"MIX_QUAD guards={7 if tail_guard else 6} dropped=6144", suite)
    if tri_guard:
        check(take("MIX_TRI ") == f"MIX_TRI guards={10 if budget_guard else 7} unused=4608", suite)
    if wide_guard:
        check(take("MIX_WIDE ") == "MIX_WIDE guards=26 unused=3072", suite)
    limit = fields(take("MIX_LIMIT "), "bytes noswap swappiness")
    check(limit == dict(bytes=(a["bytes"] // PAGE - drop) * PAGE,
                        noswap=int(quad_guard or tri_guard), swappiness=200 if blocked else 100), limit)
    burst = bg_guard or stall or restart or paced or suite.startswith("qd-burst-")
    if stall:
        paused = fields(take("MIX_PAUSE "), "stopped")["stopped"]
    if burst:
        last, end = a["bytes"], 0
        for i in range(24 if paced else 4):
            step = fields(take("MIX_STEP "), "idx bytes current start end")
            check(step["idx"] == i and end <= step["start"] < step["end"] < 2**64, step)
            check(0 < step["current"] <= step["bytes"] == (last // PAGE - drop) * PAGE, step)
            if not i:
                start = step["start"]
            if paced:
                due = start + i * 220_000_000
                check(due <= step["start"] < due + 220_000_000, step)
            last, end = step["current"], step["end"]
        if paced:
            print(f"{suite} long_limits_ns={end - start}")
        else:
            print(f"{suite} four_limits_ns={end - start}")
    waves = []
    series = suite.startswith("qd-series-")
    for i in range(3 if series else 0):
        w = fields(take("MIX_WAVE "), "idx first last bytes current")
        z = tagged(take, "MIX_STATE phase=wave", STATE)
        v = tagged(take, "MIX_VM phase=wave", VM)
        prev = waves[-1][1] if waves else a
        check(w["idx"] == i and 0 < w["current"] <= w["bytes"] ==
              (prev["bytes"] // PAGE - 128) * PAGE, w)
        check(w["first"] == (waves[-1][0]["last"] + 1 if waves else 2)
              and w["last"] >= w["first"], w)
        waves.append((w, z, v))
    policy = "wide-file" if wide_guard else "plan-file" if blocked else suite[10:] if series else suite[3:]
    if burst:
        policy = "tail-half" if restart or stall else suite[8:] if paced else suite[9:]
    if tri_guard:
        policy = "tri-slim" if budget_guard else "tri-light" if suite == "qd-early-guard" else "tri-half"
    if quad_guard:
        policy = "tail-half" if tail_guard else "quad-half"
    if bg_guard:
        policy = "bg-wide"
    only = policy == "plan-only"
    if stall:
        resume = fields(take("MIX_RESUME "), "end")["end"]
        check(0 < paused <= start < end <= resume < 2**64, suite)
        check(start - paused >= 2_200_000_000 if expired else resume - paused < 1_400_000_000, suite)
    gens = verify_daemon(take, policy)
    if stall:
        check(len(gens) == 2 and gens[1]["reason"] in ("pri", "stop"), suite)
        check(not gens[0]["tail"]["calls"] and all(not gens[0][k]["dropped"]
              for k in ("anon", "file", "active", "active_anon")), suite)
    if restart:
        check(gens and gens[0]["seq_anon"] >= info["new"] + 16, info)
    # The sleeping worker owns at most the initial anonymous mapping and 8192 file pages.
    for g in gens:
        # Both active and inactive file weights are strictly fractional.
        # The sleeping worker cannot promote additional active file pages.
        for r, x in zip(g["rows"], g["aging"]):
            bound = (a["active_file"] // PAGE) >> r["priority"]
            check(x["before"] <= max(0, bound - 1), (r, x))
        for r in g["rows"]:
            check(r["cap_anon"] <= (a["present"] >> r["priority"]) and
                  r["cap_file"] <= (8192 >> r["priority"]), r)
    check(len(gens) >= 2 and gens[0]["reason"] == "timer" and
          not gens[0]["count"] and (bg_guard or expired or blocked or quad_guard or tri_guard or gens[1]["count"] > 0), suite)
    current = fields(take("MIX_EXIT "), "current")["current"]
    check(0 < current <= limit["bytes"], current)
    if burst:
        check(current == last, current)
        if paced:
            long_coverage(gens)
    if bg_guard:
        check(len(gens) == 2 and gens[1]["reason"] == "pri" and
              all(not g["count"] and not g["tail"]["calls"] and
                  all(g[k]["queued"] == 1536 for k in ("anon", "file", "active", "active_anon"))
                  for g in gens), suite)
        used = {k: dict(taken=0, reclaimed=0) for k in ("anon", "file")}
        other = check_pressure(take, suite, a, v0, used, 0, False)
        check(other["scan_anon"] > 0 and other["steal_file"] > 0, other)
        print(f"{suite} unused=6144 native={other}")
        return
    if expired:
        check(not gens[1]["count"] and not gens[1]["tail"]["calls"] and
              all(gens[1][k]["dropped"] == 1536 for k in ("anon", "file", "active", "active_anon")), suite)
        used = {k: dict(taken=0, reclaimed=0) for k in ("anon", "file")}
        other = check_pressure(take, suite, a, v0, used, 0, False)
        check(other["scan_anon"] > 0 and other["steal_file"] > 0, other)
        print(f"{suite} dropped=6144 native={other}")
        return
    if tri_guard or quad_guard:
        if tail_guard:
            check(all(not g["tail"]["calls"] for g in gens), suite)
        if quad_guard:
            check(all(not g["active_anon"]["dropped"] for g in gens), suite)
        check(gens[1]["reason"] == "pri" and all(not g["count"] for g in gens), suite)
        check(all(not g[k]["dropped"] for g in gens for k in ("anon", "file", "active")), suite)
        used = {k: dict(taken=0, reclaimed=0) for k in ("anon", "file")}
        other = check_pressure(take, suite, a, v0, used, 0, True)
        print(f"{suite} disabled_after_commit other={other}")
        return
    if blocked:
        check(gens[1]["reason"] == "pri" and all(not g["count"] for g in gens), suite)
        check(all(not g[k]["dropped"] for g in gens for k in ("anon", "file")), suite)
        used = {k: dict(taken=0, reclaimed=0) for k in ("anon", "file")}
        other = check_pressure(take, suite, a, v0, used, 0, False)
        check(other["scan_anon"] > 0, other)
        print(f"{suite} declined={len(gens)} other={other}")
        return
    used, pageout = totals(gens, series or burst, only)
    if burst:
        totals(gens[1:2], False, only)
    if waves:
        check(current == waves[-1][0]["current"], current)
        prior = {}
        for w, z, v in waves:
            check(w["last"] <= len(gens), w)
            actual, sent = totals(gens[w["first"] - 1:w["last"]], w["idx"] > 0, only)
            delta = pressure_delta(a, v0, z, v, 0, False)
            diff = {k: delta[k] - prior.get(k, 0) for k in delta}
            check(min(diff.values()) >= 0 and diff["steal"] > 0, diff)
            check(z["out"] - (waves[w["idx"] - 1][1]["out"] if w["idx"] else a["out"]) >= sent, z)
            prior = delta
            for name, result in actual.items():
                scan = diff["scan_" + name] - result["taken"]
                free = diff["steal_" + name] - result["reclaimed"]
                check(0 <= free <= scan, (w, diff, actual))
            print(f"{suite} wave={w['idx']} used={actual} scan={diff['scan']} steal={diff['steal']}")
        check(not any(g["count"] for g in gens[waves[-1][0]["last"]:]), suite)
    if policy.startswith("plan-"):
        rows = [r for g in gens for r in g["rows"]]
        tiny = [r for r in rows if r["before_anon"] + r["before_file"] == 1]
        rounded = [r for r in rows if not min(r["before_anon"], r["before_file"])]
        print(f"{suite} one_page={len(tiny)} rounded={len(rounded)}")
    aging = None
    aa = None
    if quad:
        rows = [x for g in gens for x in g["aging_anon"]]
        aa = {k: sum(x[k] for x in rows) for k in ("before", "assigned", "taken", "isolated", "aged")}
        check(all(not g["active_anon"]["dropped"] for g in gens), suite)
        check(aa["taken"] == aa["isolated"] == aa["aged"] > 0, aa)
        if policy.startswith("tail-"):
            calls = sum(g["tail"]["calls"] for g in gens)
            check(calls > 0, suite)
            print(f"{suite} loop_anon={aa['taken']} rebalance_calls={calls}")
            for k in aa:
                aa[k] += sum(g["tail"][k] for g in gens)
            check(aa["taken"] == aa["isolated"] == aa["aged"], aa)
        if policy in ("quad-half", "tail-half"):
            check(aa["assigned"] < aa["before"], aa)
    if quad or policy.startswith("tri-"):
        rows = [x for g in gens for x in g["aging"]]
        aging = {k: sum(x[k] for x in rows) for k in ("before", "assigned", "taken", "isolated", "aged")}
        check(all(not g["active"]["dropped"] for g in gens), suite)
        check(aging["taken"] == aging["isolated"] == aging["aged"] > 0, aging)
        if policy in EARLY:
            early = [x for g in gens for r, x in zip(g["rows"], g["aging"])
                     if not r["before_anon"] and not r["before_file"]]
            check(early, suite)
            print(f"{suite} age_only={len(early)} taken={sum(x['taken'] for x in early)}")
            check(aging["assigned"] == aging["taken"], aging)
        if policy in BUDGET:
            all_rows = [r for g in gens for r in g["rows"]]
            before, assigned, taken = [sum(r[key + "_" + name] for r in all_rows
                                         for name in ("anon", "file"))
                                       for key in ("before", "assigned", "taken")]
            check(0 < taken <= assigned < before, suite)
            print(f"{suite} inactive={before} assigned={assigned} taken={taken}")
        if policy in ("tri-half", "tri-light") + BUDGET:
            check(aging["assigned"] < aging["before"], aging)
    other = check_pressure(take, suite, a, v0, used, pageout, False, aging, aa)
    if policy in EARLY:
        check(not any(other.values()), other)
    print(f"{suite} rounds={[g['count'] for g in gens]} used={used} other={other}")


def totals(gens, allow_cache, only=False, *, expired=False):
    for g in gens:
        offset = 0
        for row in g["rows"]:
            n = row["taken_anon"]
            flags = g["anon_fifo"][offset:offset + n]
            offset += n
            # The kernel consumes set bits in ascending order. A clean,
            # already unmapped swap entry can be freed without new I/O.
            cached = sum((f & 12) == 8 for f in flags)
            check(len(flags) == n and (allow_cache or not cached) and
                  row["reclaimed_anon"] == cached and row["pageout"] == n - cached, row)

    used = {}
    for name in ("anon", "file"):
        for g in gens:
            t = g[name]
            dropped = expired and name == "anon" and g.get("reuse", {}).get("dropped", 0)
            check((not t["dropped"] or dropped) and t["isolated"] == t["taken"], t)
        used[name] = {k: sum(g[name][k] for g in gens) for k in ("taken", "reclaimed")}
    pageout = sum(g["pageout"] for g in gens)
    check(pageout + used["anon"]["reclaimed"] == used["anon"]["taken"] and
          (used["anon"]["taken"] == 0) == only and
          used["file"]["taken"] == used["file"]["reclaimed"] > 0, used)
    return used, pageout
