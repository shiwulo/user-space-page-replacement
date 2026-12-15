"""Attribute one global reclaim wave to the target and its single working ticket."""
from check_mix import PAGE, STATE, VM, tagged
from check_quota_daemon import FOLLOW, FOLLOW_BASE, HISTORY, LIVE, TWO, JOINT, KEEP, LOG, LONG, PAIRED, verify_daemon
from check_repeat import check, fields


def resident(take, point):
    pages = set()
    for base in range(0, 8192, 512):
        prefix = f"MIX_RESIDENT point={point} base={base} bits="
        bits = take(prefix)[len(prefix):]
        check(len(bits) == 512 and set(bits) <= {"0", "1"}, "bitmap")
        pages.update(base+i for i, bit in enumerate(bits) if bit == "1")
    return pages


def stopped_long(g, c, before, after, maximum=64):
    # A live ticket retired by the workload must cover every target scan.
    a, f = g["anon"], g["file"]
    check(not g["stop"]["reason"] and g["waits"] == 0 and a["queued"] > 0 and
          0 < g["count"] <= maximum and c["pgscan"] == a["taken"] + f["taken"] and
          c["pgsteal"] == a["reclaimed"] + f["reclaimed"] and
          c["pgrefill"] == c["pgdeactivate"] == 0 and
          after["out"] - before["out"] == g["pageout"], c)


def expired_reuse(t, c2, z, final):
    from check_refresh import NAMES
    retry = t["reuse"]
    a = t["anon"]
    check(t["reason"] == "pri" and not t["stop"]["reason"] and
          not any(t[k]["queued"] for k in NAMES) and
          not any(t[k]["dropped"] for k in NAMES[1:]) and
          0 < retry["dropped"] == retry["selected"] - retry["taken"] and
          a["dropped"] == retry["dropped"] + max(0, 3584 - a["taken"]), t["anon"])
    check(c2["pgscan"] == a["taken"] + t["file"]["taken"] and
          c2["pgsteal"] == a["reclaimed"] + t["file"]["reclaimed"] and
          c2["pgrefill"] == c2["pgdeactivate"] == 0 and
          final["out"] - z["out"] == t["pageout"], c2)
    print("expired retry", retry)


def read_probes(take, ids, saved, two=False):
    previous = None
    for idx in (sorted(set(ids)) if two else (min(ids), max(ids))):
        m = fields(take("MIX_PROBE "), "index hit ios0 ios1 sectors0 sectors1")
        hit = int(idx in saved)
        check((m["index"], m["hit"]) == (idx, hit) and
              m["ios1"] - m["ios0"] == 1 - hit and
              m["sectors1"] - m["sectors0"] == (1 - hit) * (PAGE // 512), m)
        if previous:
            check(previous == (m["ios0"], m["sectors0"]), m)
        previous = m["ios1"], m["sectors1"]


def verify_follow(policy, g, c):
    from check_refresh import ticket_deactivated
    native_node = g["node_age"]["pages"] == 0
    check((g["node_age"]["calls"] == 0) == native_node, g["node_age"])
    a, f = g["anon"], g["file"]
    extra = max(0, f["taken"] - FOLLOW_BASE)
    aged = ticket_deactivated(g)
    outside = (c["pgscan"] - a["taken"] - f["taken"],
               c["pgsteal"] - a["reclaimed"] - f["reclaimed"],
               c["pgrefill"] - g["active"]["taken"] - g["active_anon"]["taken"],
               c["pgdeactivate"] - aged)
    refusal = g["stop"]["reason"]
    print("follow saved", g["follow"], "consumed", extra, "node calls", g["node_age"]["calls"],
          "outside", outside, "refusal", refusal)
    check(g["reason"] == ("pri" if refusal else "stop"), policy)
    if policy == "bg-follow-zero":
        check(not g["follow"] and not extra and refusal and outside[1] > 0, policy)
    else:
        check(0 < extra <= g["follow"] and f["reclaimed"] > FOLLOW_BASE, policy)
        if native_node:
            check(not refusal and outside[:2] == (0, 0) and
                  outside[2] == outside[3] > 0 and outside[2] % 32 == 0, outside)
        elif policy == "bg-follow":
            check(not refusal and not any(outside), (policy, refusal, outside))


def verify_bg(take, suite):
    from check_refresh import NAMES, account, read_wave
    audit = suite in ("kswapd-bg-reuse-audit", "kswapd-bg-reuse-audit-map")
    remap = suite in ("kswapd-bg-reuse-remap", "kswapd-bg-reuse-audit-map")
    expiry = audit or remap or suite == "kswapd-bg-reuse-expire"
    probe = suite in ("kswapd-bg-probe-low", "kswapd-bg-probe-high")
    flip = suite in ("kswapd-bg-lfu-flip", "kswapd-bg-lru-flip")
    history_guard = suite == "kswapd-bg-historyguard"
    mirror = suite in ("kswapd-bg-lfu-two-mirror", "kswapd-bg-lru-two-mirror")
    partner = mirror or suite in ("kswapd-bg-lfu-two-pair", "kswapd-bg-lru-two-pair")
    clocked = partner or suite in ("kswapd-bg-lfu-two-time", "kswapd-bg-lru-two-time")
    auto = clocked or suite in ("kswapd-bg-lfu-two-auto", "kswapd-bg-lru-two-auto")
    warm = auto or suite in ("kswapd-bg-lfu-two-warm", "kswapd-bg-lru-two-warm")
    recorded = warm or history_guard or flip or suite[7:] in HISTORY
    one = recorded or probe or suite in ("kswapd-bg-keep-low-one", "kswapd-bg-keep-high-one")
    policy = "bg-reuse-audit" if audit else "bg-reuse-new" if expiry else suite[7:]
    if history_guard:
        policy = "bg-lfu-live"
    elif flip or warm:
        policy = policy[:-7] if mirror else policy[:-5]
    elif probe:
        policy = policy.replace("probe", "keep")
    elif one and not recorded:
        policy = policy[:-4]
    two = policy in TWO
    keep = policy in KEEP + JOINT
    paired = policy in PAIRED
    span = paired or suite.startswith("kswapd-bg-span")
    files = span or suite == "kswapd-bg-file"
    trim = files or suite == "kswapd-bg-trim"
    guard = suite == "kswapd-bg-trim-guard"
    if trim or guard or suite in ("kswapd-bg-pairguard", "kswapd-bg-reuseguard", "kswapd-bg-orderguard", "kswapd-bg-mapguard"):
        check(take("MIX_BOOST ") == "MIX_BOOST disabled=1", suite)
    _, a, v0, w, c, vm, cg = read_wave(take, 1, refresh=False)
    check(not any(cg[0].values()), cg)
    carry = guard or trim or suite == "kswapd-bg-continue"
    compact = carry or suite in ("kswapd-bg-pairguard", "kswapd-bg-reuseguard", "kswapd-bg-orderguard", "kswapd-bg-mapguard", "kswapd-bg-compact", "kswapd-bg-endguard", "kswapd-bg-offsetguard")
    split = suite == "kswapd-bg-six-split"
    node_pages = {"bg-follow-native": 0, "bg-follow-half": 16}.get(policy, 32)
    if node_pages != 32:
        policy = "bg-follow"
    follow = policy in FOLLOW
    six = follow or split or suite == "kswapd-bg-six"
    alt = compact or six or suite == "kswapd-bg-alt"
    reserve = alt or suite == "kswapd-bg-reserve"
    stop = reserve or suite == "kswapd-bg-stop"
    deep = stop or suite == "kswapd-bg-deep"
    wide = suite == "kswapd-bg-wide"
    reverse = suite == "kswapd-direct-guard"
    first_policy = ("tail-half" if reverse else policy if six else "bg-alt" if alt else
                    "bg-reserve" if reserve else "bg-deep" if deep else "bg-wide" if wide else "bg-half")
    gens = verify_daemon(take, first_policy, stop, node_pages=node_pages)
    check(len(gens) == 2, suite)
    idle, g = gens
    check(not idle["count"] and not idle["tail"]["calls"] and idle["reason"] == "timer", suite)
    check(fields(take("MIX_EXIT "), "current")["current"] > 0, suite)
    z = tagged(take, "MIX_STATE phase=after", STATE)
    v = tagged(take, "MIX_VM phase=after", VM)
    if compact:
        if suite == "kswapd-bg-mapguard":
            check(take("MIX_MAP ") == "MIX_MAP rejected=5 mirror=512", suite)
        if suite == "kswapd-bg-orderguard":
            check(take("MIX_ORDER ") == "MIX_ORDER rejected=5 reverse=3584", suite)
        if suite == "kswapd-bg-reuseguard":
            check(take("MIX_REUSE ") == "MIX_REUSE rejected=5 alternating=1024 saved=0", suite)
        if suite == "kswapd-bg-pairguard":
            n = z["inactive_file"] // PAGE - 2560
            check(0 < n < 512 and take("MIX_PAIR ") == f"MIX_PAIR final={n} rejected=7 anon=2 file=1", suite)
        if suite == "kswapd-bg-offsetguard":
            check(take("MIX_INDEX ") == "MIX_INDEX last=1 bad_fd=1 wrong_mapping=1 stale=2 past=1", suite)
        if suite in ("kswapd-bg-endguard", "kswapd-bg-offsetguard"):
            n = z["inactive_file"] // PAGE - 2560
            check(0 < n < 512 and take("MIX_SPAN ") ==
                  f"MIX_SPAN final={n} index={n-1} queued=1", suite)
        if recorded:
            events = [5120, 4096, 5120, 5120, 5120, 4096] if flip else [4096, 5120, 4096, 4096, 4096, 5120]
            if two:
                events = [4096, 4608, 4096, 4608, 5120, 5632]
            trace = "MIX_HISTORY ids=" + ",".join(map(str, events))
            if policy not in LIVE:
                check(take("MIX_HISTORY ") == trace, suite)
        if one:
            knob = fields(take("MIX_CLUSTER "), "before active")
            check(knob["before"] > 0 and knob["active"] == 0, knob)
        if keep:
            before = resident(take, 0)
        if auto:
            check(take("MIX_AUTO ") == "MIX_AUTO ios=0 sectors=0", suite)
        elif warm:
            warmup = fields(take("MIX_WARM "), "index reads ios sectors active inactive")
            index = 4608 if policy == TWO[0] else 5632
            check(warmup["index"] == index and warmup["reads"] == 3 and
                  not warmup["ios"] and not warmup["sectors"], warmup)
            print("warm", warmup)
        guard_seq = g["seq_anon"] + 16
        if history_guard:
            for i, error in enumerate((11, 22, 22)):
                ticket, = verify_daemon(take, policy, stop=True, reject=error)
                check(ticket["reason"] == "timer" and not ticket["count"] and
                      not ticket["tail"]["calls"] and ticket["history"] == events[:2] and
                      set(ticket["offsets"]) <= before and ticket["saved"] == events[1] and
                      ticket["first_seq"] >= guard_seq, suite)
                guard_seq = ticket["first_seq"] + 13
                check(take("MIX_REJECT ") == f"MIX_REJECT case={i} exit=1", suite)
        if policy in LIVE:
            check(take("MIX_HISTORY ") == trace, suite)
        check(take("MIX_COMPACT ") == "MIX_COMPACT large_errno=11", suite)
        if expiry:
            start = fields(take("MIX_PAUSE "), "stopped")["stopped"]
        if carry:
            _, _, _, w2, c2, sys2, cg2 = read_wave(take, 2, previous=(z, v), refresh=False)
            check(sys2[0] == vm[1] and cg2[0] == cg[1], "inter-wave activity")
        if remap:
            pre = tagged(take, "MIX_STATE phase=preremap", STATE)
            pre_vm = tagged(take, "MIX_VM phase=preremap", VM)
            mapped = tagged(take, "MIX_STATE phase=remapped", STATE)
            mapped_vm = tagged(take, "MIX_VM phase=remapped", VM)
        if expiry:
            timing = fields(take("MIX_RESUME "), "finished end")
            check(0 < start < timing["finished"] < start + 1_400_000_000 and
                  timing["end"] >= timing["finished"] + 2_200_000_000, timing)
        fresh = verify_daemon(take, policy if span else "bg-file" if files else "bg-trim" if trim else "bg-compact", stop=carry, warm=auto, clocked=clocked, partner=partner, mirror=mirror)
        check(len(fresh) == 2, suite)
        retired_live = not expiry and policy in LONG and fresh[1]["reason"] == "stop"
        reason = "pri" if carry and not retired_live else "stop"
        check([t["reason"] for t in fresh] == ["timer", reason] and
              fresh[0]["first_seq"] >= guard_seq, suite)
        expected = [0, 2240, 0, 0] if files else [768] * 4
        if span:
            available = z["inactive_file"] // PAGE
            check(2560 < available < 3072, z)
            expected[1] = (available+1)//2 if suite.endswith("-half") else available
            if paired:
                expected[0] = 3584 if policy in LONG else 2560
            if paired or keep:
                expected[1] -= 2 if two else 1
            check(fresh[1]["file"]["selected"] == expected[1], suite)
        for t in fresh[:1] if carry else fresh:
            check(not t["count"] and not t["tail"]["calls"] and
                  [t[k]["queued"] for k in NAMES] == expected, suite)
        check(fields(take("MIX_EXIT "), "current")["current"] > 0, suite)
        final = tagged(take, "MIX_STATE phase=compact", STATE)
        vm2 = tagged(take, "MIX_VM phase=compact", VM)
        if remap:
            change = mapped["present"] - pre["present"]
            check(0 < change == pre["swapped"] - mapped["swapped"] and
                  change * PAGE == pre["cached"] and pre_vm == mapped_vm == vm2, mapped)
            check(all(mapped[k] == final[k] for k in ("present", "swapped", "resident", "in", "out"))
                  and all(pre[k] == mapped[k] for k in ("resident", "in", "out")), final)
            check(fresh[1]["reuse"]["dropped"] <= change, change)
            print("remapped resident swap entries", change)
            final, vm2 = pre, pre_vm
        if keep:
            after = resident(take, 1)
            if one:
                check(take("MIX_CLUSTER ") == f"MIX_CLUSTER active=0 restored={knob['before']}", suite)
            ids = fresh[1]["offsets"]
            if policy in JOINT:
                saved = fresh[1]["retained"]
                if recorded:
                    lfu = policy.startswith("bg-lfu")
                    initial = events
                    if policy in LIVE:
                        initial = events[:2 if lfu else 1]
                        check(fresh[0]["retained"] != saved, suite)
                    check([t["history"] for t in fresh] == [initial, events], suite)
                    check(all(set(events) <= set(t["offsets"]) for t in fresh), suite)
                    if two:
                        check(saved == set(events[:2] if lfu else events[-2:]), suite)
                    else:
                        check(saved == {events[0] if lfu else events[-1]}, suite)
            else:
                saved = {ids[0 if suite.endswith("-first") else -1]}
            check(len(before) == z["resident"] and len(after) == final["resident"], suite)
            check(all(set(u["offsets"]) <= before for u in fresh), suite)
            if warm:
                check(final["active_file"] == z["active_file"] + PAGE, final)
                if not auto:
                    check(warmup["index"] == fresh[1]["saved"], warmup)
            check(after == (before - set(ids)) | saved and final["inactive_file"] == (len(saved) - int(warm)) * PAGE, saved)
            check(fresh[1]["file"]["queued"] == 0 and (paired or not fresh[1]["stop"]["reason"]), suite)
            if probe or recorded:
                read_probes(take, events if recorded else ids, saved, two)
            print("kept offset", saved, "first", ids[0], "last", ids[-1], "removed", len(before-after))
        if carry:
            t = fresh[1]
            if "misses" in t:
                print("second pass not isolated", t["misses"])
            if expiry:
                expired_reuse(t, c2, z, final)
                if audit:
                    category = "mapped" if remap else "ready"
                    check(t["audit"][category] == t["reuse"]["dropped"], t["audit"])
                    print("expired slots", t["audit"])
            taken = account("compact second", z, v, final, vm2, w2, c2, t,
                            paired=paired, expired=expiry)
            if retired_live:
                stopped_long(t, c2, z, final, 96 if policy in LOG else 64)
            if trim or guard:
                check(not t["tail"]["calls"] and (expiry or all(not t[k]["dropped"] for k in NAMES)), suite)
                if paired:
                    rows = t["rows"]
                    check(taken[0] > 0 and taken[2:] == [0, 0] and
                          t["anon"]["selected"] == expected[0] + t.get("reuse", {}).get("selected", 0), taken)
                    check(taken[1] == expected[1] == z["resident"] - final["resident"], taken)
                    check(final["inactive_file"] == (2 if two and not warm else 1) * PAGE and t["file"]["queued"] == 0, final)
                    split = next((i for i, r in enumerate(rows) if r["taken_anon"]), 0)
                    check(split and all(r["taken_file"] for r in rows[:split]) and
                          all(r["taken_anon"] for r in rows[split:]), split)
                    check(all(r["before_anon"] == r["taken_anon"] and not r["cap_file"]
                              for r in rows[split:]), split)
                    print("pair file rounds", split, "anon rounds", len(rows) - split)
                else:
                    check(not any((taken[0], taken[2], taken[3])), taken)
                if guard:
                    check(not t["count"] and not taken[1] and t["stop"]["reason"] == 2, suite)
                else:
                    if suite == "kswapd-bg-span":
                        check(t["stop"]["reason"] == 2 and final["inactive_file"] == PAGE and
                              t["file"]["queued"] == 1 and z["resident"] - final["resident"] == taken[1], t["stop"])
                    if suite == "kswapd-bg-span-half":
                        check(t["stop"]["reason"] == 11 and
                              t["stop"]["before_file"] > t["file"]["queued"] > 0, t["stop"])
                    if span and suite.endswith("-cap"):
                        check(t["stop"]["reason"] == 7 and t["stop"]["before_file"] > 512 and
                              t["stop"]["left_file"] >= t["stop"]["before_file"], suite)
                    elif files:
                        check(any(r["before_file"] > 512 for r in t["rows"]), suite)
                    check(t["count"] > 1 and taken[1] == t["file"]["reclaimed"] > 0, taken)
                    check(all(r["before_file"] == r["taken_file"] for r in t["rows"]), suite)
                print("compact stop", t["stop"])
            else:
                check(t["count"] and all(t[k]["taken"] == t[k]["isolated"] > 0 and
                      not t[k]["dropped"] for k in NAMES), taken)
        else:
            check(vm2 == v and all(final[k] == z[k] for k in z if k != "bytes"), final)
    if trim or guard or suite in ("kswapd-bg-pairguard", "kswapd-bg-reuseguard", "kswapd-bg-orderguard", "kswapd-bg-mapguard"):
        check(take("MIX_BOOST ") == "MIX_BOOST restored=1", suite)
    check(take("MIX_READ ") == "MIX_READ data_ok=1 oom=0 killed=0", suite)
    check(take("END ") == f"END {suite} 0", suite)
    used = account(suite, a, v0, z, v, w, c, g)
    names = NAMES
    if reverse:
        check(g["reason"] == "pri" and not g["count"] and not g["tail"]["calls"] and
              all(x[k]["queued"] == 1536 for x in gens for k in names), suite)
        return
    check(all(g[k]["isolated"] == g[k]["taken"] > 0 and not idle[k]["dropped"] for k in names), used)
    if follow:
        check(not idle["stop"]["reason"] and not idle["node_age"]["calls"], suite)
        verify_follow(policy, g, c)
    elif stop:
        check(idle["stop"]["reason"] == 0 and g["stop"]["reason"] > 0, suite)
        print("background refusal", g["stop"])
    if alt:
        from check_quota_daemon import amounts
        changed = [r["idx"] for r in g["rows"] if r["assigned_file"] !=
                   amounts(first_policy, r["before_anon"] + r["before_file"])[1]]
        if six:
            # The larger ticket may never need the alternate table. Require
            # actual consumption beyond the old four-window capacity instead.
            check(max(used) > 4 * 448, used)
            if split:
                check(any(512 < r["before_anon"] + r["before_file"] <= 1024
                          for r in g["rows"] if r["idx"] in changed), changed)
        else:
            check(changed, suite)
        print("alternate rows", changed)
    if deep:
        check((follow or g["reason"] == "pri") and all(not g[k]["dropped"] for k in names), suite)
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
    node_taken = g["node_age"]["taken"] if follow else 0
    check(g["tail"]["calls"] > 0 and used[3] > g["tail"]["taken"] + node_taken, suite)
