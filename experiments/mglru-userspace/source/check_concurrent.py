"""Validate overlapping write intervals and per-sibling proactive attribution."""
from check_mix import PAGE
from check_proactive import NAMES, REQUEST, local_result, validate_active
from check_quota_daemon import verify_daemon
from check_repeat import check, fields
from check_scope import VM, snapshot


def overlap(take, writers=None, direct=False, charge=0, fixed=False, swap_bytes=None, handoff=None):
    gate = fields(take("MIX_PAR_GATE "), "ready release_ns")
    check(gate["ready"] == 2 and gate["release_ns"] > 0, gate)
    records = []
    for side in range(2):
        if charge:
            alloc = fields(take("MIX_ALLOC "), "side anon cached bytes verified")
            check(alloc["side"] == side and alloc["bytes"] == charge*PAGE and alloc["verified"] == 1 and
                  alloc["anon"] + (alloc["cached"] if swap_bytes is None else swap_bytes[side]) == (8192+charge)*PAGE, alloc)
        tail = "before limit after" if direct else "bytes swappiness"
        w = fields(take("MIX_PAR_CHARGE " if charge else "MIX_PAR_MAX " if direct else "MIX_PAR_WRITE "),
                   f"side pid cpu cgroup ready_ns start_ns end_ns {tail} written errno")
        check(w["side"] == w["cpu"] == side and w["pid"] > 1 and w["cgroup"] > 0, w)
        check(0 < w["ready_ns"] <= gate["release_ns"] <= w["start_ns"] < w["end_ns"], w)
        if charge:
            if fixed:
                check(16384*PAGE <= w["before"] < w["limit"] == 16640*PAGE, w)
            else:
                check(w["limit"] - w["before"] == 256*PAGE, w)
            check(direct and 0 < w["after"] <= w["limit"] and
                  w["written"] == charge*PAGE and not w["errno"], w)
        elif direct:
            check(w["before"] - w["limit"] == REQUEST and 0 < w["after"] <= w["limit"] and
                  w["written"] == len(str(w["limit"])) and not w["errno"], w)
        else:
            check(w["bytes"] == REQUEST and w["swappiness"] == 100 and
                  w["written"] == len(f"{REQUEST} swappiness=100") and not w["errno"], w)
        records.append(w)
    for key in ("pid", "cgroup"):
        check(records[0][key] != records[1][key], key)
    # Includes scheduling delays around write(2), not a kernel concurrency trace.
    duration = min(w["end_ns"] for w in records) - max(w["start_ns"] for w in records)
    if handoff is None:
        check(duration > 0, "nonoverlapping write intervals")
    else:
        check(records[handoff["first"]]["end_ns"] < handoff["exit_ns"] <
              handoff["resume_ns"] <= records[handoff["peer"]]["start_ns"], handoff)
    if writers is not None:
        writers.extend(records)
    return duration


def side_result(before, after, ticket, suite, skipped=(0, 0, 0, 0), direct=False, charge=False):
    a, c0 = before
    z, c1 = after
    c = {k: c1[k] - c0[k] for k in c0}
    used = [ticket[k]["taken"] for k in NAMES]
    validate_active(ticket, used, suite)
    ia, fi, af, aa = used
    # Reconcile actual demotions separately from the offered quotas.
    check(sum(row["aged"] for row in ticket["aging"]) == af and
          sum(row["aged"] for row in ticket["aging_anon"]) + ticket["tail"]["aged"] == aa, used)
    # Busy counts are requested pages only. Test the prediction against
    # the independent endpoint before rejecting all nonzero skips below.
    observed = [u + v for u, v in zip(used, skipped)]
    ia, fi, af, aa = observed
    actual = [z["swapped"], 8192 - z["resident"], af, aa]
    local_result(z, actual)
    check(used[0] <= actual[0] <= ia and used[1] <= actual[1] <= fi, actual)
    check(z["inactive_anon"] - a["inactive_anon"] == aa * PAGE and
          z["inactive_file"] - a["inactive_file"] == (af - actual[1]) * PAGE, z)
    route = "direct" if direct else "proactive"
    check(c["pgscan"] == c["pgscan_"+route] == ia + fi and
          c["pgsteal"] == c["pgsteal_"+route] == actual[1] >= (charge-256 if charge else REQUEST // PAGE) and
          c["pgrefill"] == c["pgdeactivate"] == af + aa, c)
    if any(skipped):
        print(f"outside ticket requested={list(skipped)} swapped={actual[0]-used[0]} "
              f"file_reclaimed={actual[1]-used[1]} aged={af+aa-used[2]-used[3]}")
    return observed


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


def read_busy(take, writer, retry=False, burst=False):
    if burst:
        depths = fields(take("MIX_BURST "), "side first second third fourth")
        check(retry and depths.pop("side") == writer["cpu"], depths)
    if retry:
        r = fields(take("MIX_RETRY "), "side passes tails first_ns last_ns")
    b = fields(take("MIX_BUSY "), "side pid cpu passes tails anon file active active_anon start_ns end_ns")
    check(b["side"] == b["cpu"] == writer["cpu"] and b["pid"] == writer["pid"], b)
    if retry:
        attempts = r["passes"] + r["tails"]
        check(r["side"] == b["side"] and r["passes"] >= b["passes"] and r["tails"] >= b["tails"], r)
        if burst:
            check(sum(depths.values()) + b["passes"] + b["tails"] == attempts, depths)
        if attempts:
            check(writer["start_ns"] <= r["first_ns"] <= r["last_ns"] <= writer["end_ns"], r)
            check(not b["start_ns"] or r["first_ns"] <= b["start_ns"], b)
        else:
            check(not (r["first_ns"] or r["last_ns"]), r)
        print(f"side={r['side']} retries={attempts} recovered={attempts-b['passes']-b['tails']}")
    n = [b[k] for k in NAMES]
    if b["passes"] or b["tails"]:
        check(writer["start_ns"] <= b["start_ns"] <= b["end_ns"] <= writer["end_ns"], b)
        check(bool(b["passes"]) == bool(sum(n)), b)
    else:
        check(not (b["start_ns"] or b["end_ns"] or any(n)), b)
    n[3] += 32 * b["tails"]
    return n


def complete_assignment(ticket):
    for row in ticket["rows"]:
        for kind in ("anon", "file"):
            check(row["assigned_" + kind] == row["taken_" + kind], row)
    for row in ticket["aging"] + ticket["aging_anon"]:
        check(row["assigned"] == row["taken"], row)


def verify_concurrent(take, suite):
    faults = []
    retry = suite in ("qd-proactive-retry0", "qd-proactive-retry1")
    retain = suite in ("qd-direct-retain0", "qd-direct-retain1")
    no_extra = suite in ("qd-direct-noextra0", "qd-direct-noextra1")
    miss_probe = no_extra or suite in ("qd-direct-miss0", "qd-direct-miss1")
    flush_epoch = suite in ("qd-direct-flush0", "qd-direct-flush1")
    rebind = suite[:-1] == "qd-direct-rebind"
    plans = {"qd-direct-filemap": (384, 80), "qd-direct-mapctl": (384, 80),
             "qd-direct-fitlow": (192, 56), "qd-direct-fithigh": (384, 56),
             "qd-direct-fixedlow": (192, 80), "qd-direct-fixedhigh": (384, 80),
             "qd-direct-fitmid": (256, 76), "qd-direct-tune": (256, 80)}
    tune = suite[:-1] in plans
    inherit = tune or suite[:-1] == "qd-direct-inherit"
    initial = inherit or suite[:-1] == "qd-direct-initial"
    pressure_pages, volume_start = plans.get(suite[:-1], (256 if initial else 48, 75))
    resume = initial or suite[:-1] == "qd-direct-resume"
    restart = resume or suite[:-1] == "qd-direct-restart"
    survive = restart or rebind or suite[:-1] == "qd-direct-survive"
    nodes = survive or suite[:-1] == "qd-direct-nodes"
    actions = nodes or suite[:-1] in ("qd-direct-override", "qd-direct-native")
    rise = nodes or suite[:-1] in ("qd-direct-rise", "qd-direct-override")
    track = actions or rise or suite in ("qd-direct-stay0", "qd-direct-stay1")
    late_ref = track or suite in ("qd-direct-ref0", "qd-direct-ref1")
    tight = late_ref or suite in ("qd-direct-tight0", "qd-direct-tight1")
    extend = tight or suite in ("qd-direct-extend0", "qd-direct-extend1")
    second = extend or suite in ("qd-direct-second0", "qd-direct-second1")
    renewal = second or suite in ("qd-direct-renewal0", "qd-direct-renewal1")
    spread = suite in ("qd-direct-spread0", "qd-direct-spread1")
    four = renewal or spread or suite in ("qd-direct-four0", "qd-direct-four1")
    normal = four or suite in ("qd-direct-normal0", "qd-direct-normal1")
    choice = (normal and not spread) or suite in ("qd-direct-choice0", "qd-direct-choice1")
    watch_pool = spread or choice or suite in ("qd-direct-watch0", "qd-direct-watch1")
    during = watch_pool or suite in ("qd-direct-during0", "qd-direct-during1")
    dense = during or suite in ("qd-direct-dense0", "qd-direct-dense1")
    pooled = dense or suite in ("qd-direct-pool0", "qd-direct-pool1")
    retained = pooled or suite in ("qd-direct-return0", "qd-direct-return1")
    revisit = retained or suite in ("qd-direct-revisit0", "qd-direct-revisit1")
    window = retained or suite in ("qd-direct-window0", "qd-direct-window1")
    restore = revisit or window or suite in ("qd-direct-readback0", "qd-direct-readback1")
    rearm = restore or suite in ("qd-direct-rearm0", "qd-direct-rearm1")
    renew = rearm or flush_epoch or suite in ("qd-direct-renew0", "qd-direct-renew1")
    reset_refs = renew or suite in ("qd-direct-epoch0", "qd-direct-epoch1")
    single_try = reset_refs or suite in ("qd-direct-single0", "qd-direct-single1")
    lanes = single_try or suite in ("qd-direct-lanes0", "qd-direct-lanes1")
    meter = lanes or suite in ("qd-direct-meter0", "qd-direct-meter1")
    delta_file = (meter and not reset_refs) or miss_probe or suite in ("qd-direct-delta0", "qd-direct-delta1")
    sample_file = reset_refs or delta_file or suite in ("qd-direct-allpte0", "qd-direct-allpte1")
    sample = sample_file or suite in ("qd-direct-sample0", "qd-direct-sample1")
    trace_try = sample or suite in ("qd-direct-tries0", "qd-direct-tries1")
    reserve = trace_try or suite in ("qd-direct-reserve0", "qd-direct-reserve1")
    plain = reserve or suite in ("qd-direct-plain0", "qd-direct-plain1")
    cool = plain or suite in ("qd-direct-cool0", "qd-direct-cool1")
    cycle = cool or retain or suite in ("qd-direct-cycle0", "qd-direct-cycle1")
    recent = cycle or suite in ("qd-direct-history0", "qd-direct-history1")
    observe = suite in ("qd-direct-observe0", "qd-direct-observe1")
    protect = observe or recent or suite in ("qd-direct-protect0", "qd-direct-protect1")
    region = protect or suite in ("qd-direct-region0", "qd-direct-region1")
    anon_map = region or suite in ("qd-direct-anonmap0", "qd-direct-anonmap1")
    page_flags = anon_map or suite in ("qd-direct-flags0", "qd-direct-flags1")
    mapped = page_flags or suite in ("qd-direct-mapped0", "qd-direct-mapped1")
    auto_age = mapped or suite in ("qd-direct-autoage0", "qd-direct-autoage1")
    auto_scan = auto_age or suite in ("qd-direct-autoscan0", "qd-direct-autoscan1")
    burst = auto_scan or suite in ("qd-direct-burst0", "qd-direct-burst1")
    shift = 2 if cycle else burst or suite in ("qd-direct-shift0", "qd-direct-shift1")
    adaptive = shift or suite in ("qd-direct-adaptive0", "qd-direct-adaptive1")
    volume = suite in ("qd-direct-volume0", "qd-direct-volume1")
    ratio = volume or adaptive or suite in ("qd-direct-ratio0", "qd-direct-ratio1")
    fixed = ratio or suite in ("qd-direct-fixed0", "qd-direct-fixed1")
    direct_retry = fixed or suite in ("qd-direct-retry0", "qd-direct-retry1")
    touch = suite in ("qd-direct-touch0", "qd-direct-touch1")
    charge = 896 if direct_retry else {
        "qd-direct-charge": 352, "qd-direct-mid": 512, "qd-direct-load": 896, "qd-direct-long": 896
    }.get(suite[:-1], 0)
    both = charge or suite in ("qd-direct-both0", "qd-direct-both1")
    bitmap = both or suite in ("qd-direct-bitmap0", "qd-direct-bitmap1")
    stride = bitmap or suite in ("qd-direct-stride0", "qd-direct-stride1")
    audit = touch or stride or suite in ("qd-direct-audit0", "qd-direct-audit1")
    direct_probe = audit or suite in ("qd-direct-lock0", "qd-direct-lock1")
    roll = suite[:-1] == "qd-proactive-rollpair"
    proactive_lane = roll or suite[:-1] == "qd-proactive-lane"
    lanes = lanes or proactive_lane
    probe = proactive_lane or retry or suite in ("qd-proactive-lock0", "qd-proactive-lock1")
    timed = probe or suite in ("qd-proactive-timed0", "qd-proactive-timed1")
    direct = direct_probe or suite in ("qd-direct-concurrent0", "qd-direct-concurrent1")
    check(direct or timed or suite in ("qd-proactive-concurrent0", "qd-proactive-concurrent1"), suite)
    high = int(suite[-1])
    if direct:
        placement = "nodes=2 guards=7" if nodes else "nid=0"
        check(take("MIX_DIRECT_PAR ") == f"MIX_DIRECT_PAR full={high} rejected=5 {placement}", suite)
    elif roll:
        change = fields(take("MIX_ROLL "), "removed old fresh busy")
        check(change["removed"] == high and change["busy"] == 1 and
              0 < change["old"] != change["fresh"] > 0, change)
        check(take("QD_SCOPE ") == "QD_SCOPE nid=0", suite)
        original, retired = verify_daemon(take, "proactive-aa-75", timed=True, lanes=True)
        for ticket, reason in ((original, "timer"), (retired, "stop")):
            check(ticket["reason"] == reason and not ticket["count"] and
                  not ticket["tail"]["calls"] and not ticket["clusters"] and
                  all(ticket[k]["queued"] == 1536 for k in NAMES), suite)
        check(original["seq_anon"] + 16 <= retired["seq_anon"], change)
        check(fields(take("MIX_EXIT "), "current")["current"] > 0, suite)
    else:
        check(take("MIX_SCOPE_GUARDS ") ==
              f"MIX_SCOPE_GUARDS high={high} nid=0 same=1 unrelated=1 mixed=2 busy=2", suite)
    absent, demoted, anon_delta = {}, {}, {}
    if touch or stride:
        for side in range(2) if both else (high,):
            reads = 48 if adaptive and side != high else 192
            touched = 372 if dense and side == high else reads
            if reset_refs and not renew:
                check(take("MIX_EPOCH ") == f"MIX_EPOCH side={side} resets=3", suite)
            if cool and not sample:
                check(take("MIX_COLD ") ==
                      f"MIX_COLD side={side} phase=2 first={3+5*side} stride=32 pages=96", suite)
            check(take("MIX_TOUCH ") ==
                  f"MIX_TOUCH side={side} stride={0 if bitmap else 16} reads={touched} lost=0", suite)
            if stride:
                from check_stride import read_absent, read_demotions
                if anon_map:
                    from check_stride import read_transitions
                    anon_delta[side] = read_transitions(take, side, "ANON", 0)
                if page_flags:
                    demoted[side] = read_demotions(take, side)
                absent[side] = read_absent(take, side, bitmap, reads, delta_file)
                if dense:
                    check(demoted[side].isdisjoint(range(3136, 3328)), "dense file demotions")
                    check(anon_delta[side].isdisjoint(range(7936, 8128)), "dense anonymous demotions")
                    if side == high:
                        check(absent[side].isdisjoint(range(192)), "dense file losses")
    v0, before = snapshot(take, 0, third=high if roll else None, direct=direct, nodes=nodes)
    writers, clusters = [], []
    reads_live = []
    if tight:
        check(take("MIX_PRIME ") == "MIX_PRIME sides=2 start=1024 pages=256", suite)
    if four:
        check(take("MIX_CPUS ") == "MIX_CPUS online=4 reader0=2 reader1=3", "reader placement")
    if during:
        for side in range(2):
            read = fields(take("MIX_DURING "), "side passes anon file first_ns last_ns")
            check(read["side"] == side and read["passes"] > 0 and read["anon"] == read["file"] == 192, read)
            reads_live.append(read)
    ns = overlap(take, writers, direct, charge, fixed)
    if four:
        joint = min(r["last_ns"] for r in reads_live) - max(r["first_ns"] for r in reads_live)
        check(0 < joint <= ns, "no common reader interval")
        print(suite, "reader interval overlap", joint)
    for read, writer in zip(reads_live, writers):
        check(writer["start_ns"] <= read["first_ns"] < read["last_ns"] <= writer["end_ns"], read)
        print(suite, "live reader", read["side"], "passes", read["passes"])
    requested = [[0] * 4 for _ in range(2)]
    if miss_probe or probe or (direct_probe and not plain):
        requested = [read_busy(take, w, retry or (direct_retry and not miss_probe), burst and not miss_probe) for w in writers]
        print(f"{suite} skipped_requests={requested}")
    v1, after = snapshot(take, 1, third=high if roll else None, direct=direct, charge=charge, nodes=nodes)
    for side in range(2):
        d = fields(take("MIX_PAR_DELTA "), "side pages swapped absent")
        a, z = before[side][0], after[side][0]
        check(d["side"] == side and d["pages"] == 8192 and
              d["swapped"] == z["swapped"] - a["swapped"] > 0 and
              d["absent"] == a["resident"] - z["resident"] > 0, d)
    extra, slots2 = [], []
    if second:
        check(take("MIX_SECOND ") == "MIX_SECOND gen=5", suite)
        if late_ref:
            check(take("MIX_LATE ") == f"MIX_LATE reads_per_side=1 normal={high} offset=1024", suite)
        if track:
            check(take("MIX_TARGET ") ==
                  f"MIX_TARGET side={high} offset=1024 before=0 after={int(rise)} same=1", suite)
        end_anon, end_demoted, end_absent = {}, {}, {}
        for side in range(2):
            check(take("MIX_TOUCH ") ==
                  f"MIX_TOUCH side={side} stride=0 reads={372 if side == high else 48} lost=0", suite)
            end_anon[side] = read_transitions(take, side, "ANON", 0)
            end_demoted[side] = read_demotions(take, side)
            end_absent[side] = read_absent(take, side, True, 192 if side == high else 48)
        later = []
        handoff = None
        if survive:
            handoff = fields(take("MIX_HANDOFF "), "first peer exit_ns resume_ns")
            check(handoff["peer"] == high and handoff["first"] == 1-high, handoff)
            if rebind:
                fresh = fields(take("MIX_REBIND "), "stale fresh slot commit_ns close_ns queued taken rejected")
                check(handoff["exit_ns"] < fresh["commit_ns"] < handoff["resume_ns"] and
                      fresh["queued"] == 6144 and not fresh["taken"] and fresh["rejected"] == 1, fresh)
            if restart:
                new = fields(take("MIX_RESTART "), "side old new staged_ns exit_ns")
                check(new["side"] == 1-high and new["old"] != new["new"] and
                      min(new["old"], new["new"]) > 1 and
                      handoff["exit_ns"] < new["staged_ns"] < handoff["resume_ns"], new)
            vmid, mid = snapshot(take, 3, direct=True, charge=True, nodes=True)
            check(mid[high] == after[high], "peer changed before release")
        overlap(take, later, True, handoff=handoff)
        check(max(w["end_ns"] for w in writers) < min(w["start_ns"] for w in later), later)
        v2, end = snapshot(take, 2, direct=True, charge=True, nodes=nodes)
        if rebind:
            check(later[high]["end_ns"] < fresh["close_ns"], fresh)
        if restart:
            check(later[high]["end_ns"] < new["exit_ns"], new)
        if survive:
            check(mid[1-high] == end[1-high], "retired side changed")
        for side in range(2):
            check(later[side]["cgroup"] == writers[side]["cgroup"], later)
            d = fields(take("MIX_PAR_DELTA "), "side pages swapped absent")
            a, z = after[side][0], end[side][0]
            check(d["side"] == side and d["pages"] == 8192 and
                  d["swapped"] == z["swapped"] - a["swapped"] > 0 and
                  d["absent"] == a["resident"] - z["resident"] > 0, d)
    if resume:
        side = 1-high
        third = fields(take("MIX_THIRD "), "side before limit after start_ns end_ns")
        check(third["side"] == side and third["before"] - third["limit"] == pressure_pages*PAGE and
              0 < third["after"] <= third["limit"] and
              later[high]["end_ns"] < third["start_ns"] < third["end_ns"] < new["exit_ns"], third)
        from check_stride import history
        third_touch = fields(take("MIX_TOUCH "), "side stride reads lost")
        final_anon = read_transitions(take, side, "ANON", 0)
        final_demoted = read_transitions(take, side, "DEMOTED", 3072)
        final_absent = read_transitions(take, side, "ABSENT", 0)
        check(third_touch["side"] == side and third_touch["stride"] == 0 and third_touch["reads"] == 48 and
              third_touch["lost"] == len(final_absent & history(side, 48)), third_touch)
        if inherit:
            check(not third_touch["lost"], "recent file losses after heat transfer")
        v3, final = snapshot(take, 4, direct=True, charge=True, nodes=True)
        check(final[high] == end[high], "peer changed during replacement pressure")
    seq, used, slots = [], [], []
    if roll:
        check(writers[high]["cgroup"] == change["fresh"] and
              change["old"] not in [w["cgroup"] for w in writers], change)
        seq.extend((original["seq_anon"], retired["seq_anon"]))
    staged = []
    for side in range(2):
        check(take("MIX_SCOPE_LOG ") == f"MIX_SCOPE_LOG side={side}", suite)
        check(take("QD_SCOPE ") == f"QD_SCOPE nid={side if nodes else 0}", suite)
        policy = "proactive-aa-75" if side == high else "proactive-half"
        if direct:
            policy = "tail-full" if not ratio and side == high else "tail-half"
        gens = verify_daemon(take, policy, full_map=suite[:-1] == "qd-direct-filemap" and side != high,
                             timed=timed, audit_file=audit, long_direct=direct_retry or suite[:-1] == "qd-direct-long",
                             high=high if adaptive else None, shift=shift, auto_volume=auto_scan, auto_age=auto_age, mapped=mapped, region=region, protect=protect, recent=2 if retain else int(recent), observe=observe, reserve=reserve and not no_extra, trace_try=trace_try and not no_extra, sample=sample, sample_file=sample_file, delta_file=delta_file, meter=meter, lanes=lanes, single_try=single_try, reset_refs=reset_refs, renew=renew and not rearm, flush_epoch=flush_epoch, rearm=rearm, keep_window=window, pooled=pooled, dense=dense, watch_pool=watch_pool, choice=choice, normal=normal, feedback=second, extend=extend, tight=tight, late_ref=late_ref, rise=rise, actions=actions,
                             renewed=(after[side][0], anon_delta[side], absent[side], demoted[side]) if renewal else None,
                             percent=(25 if side == high or volume else 12) if ratio and not adaptive else 0,
                             volume=(100 if side == high else 75) if volume else 0,
                             stride=side if side in absent else None, bitmap="both" if both else bitmap)
        check(len(gens) == 2 + shift + renewal - int(roll and side == high), suite)
        if roll:
            if side == high:
                replacement = gens[0]
                check(replacement["slot"] == retired["slot"], "replacement lost freed slot")
            else:
                check(gens[0]["seq_anon"]+16 <= gens[1]["seq_anon"], "survivor order")
        if inherit and side != high:
            inherited = tuple(set.union(*(g["heat"][k] for g in gens[-3:])) for k in range(2))
        seq.extend(g["seq_anon"] for g in gens)
        if renewal:
            next_ticket = gens.pop()
            if second:
                t = next_ticket
                slots2.append(t["slot"])
                staged.append(t["seq_anon"])
                complete_assignment(t)
                counts = [t[k]["taken"] for k in NAMES]
                # Keep the strict outcome gate even when a withheld page
                # explains the difference between isolation and removal.
                if t["paths"]["kept"]:
                    prefix = t["fifo"][:counts[1]]
                    lost = end_absent[side] - absent[side]
                    retained = [(index, page) for index, page in enumerate(prefix) if page not in lost]
                    print(suite, "side", side, "second file prefix retained (index, offset)",
                          retained, "outside prefix", sorted(lost.difference(prefix)))
                keep = int(late_ref and side == high)
                validate_active(t, counts, "second wave", retained=keep)
                ia, fi, af, aa = counts
                removed = t["fifo"][:fi]
                if late_ref:
                    check(1024 in removed and 1024 not in absent[side], "late target not consumed")
                    if keep:
                        removed.remove(1024)
                q, h = t["anon_queues"]
                if tight:
                    check(end_anon[side].isdisjoint(range(1024, 1280)), "additional reads lost")
                for prior, changed, picks in ((anon_delta[side], end_anon[side], q[:ia] + h[:aa]),
                                            (absent[side], end_absent[side], removed),
                                            (demoted[side], end_demoted[side], t["active_fifo"][:af])):
                    check(prior.isdisjoint(picks) and changed == prior.union(picks), "second queue")
                a, z = after[side][1], end[side][1]
                check(z["pgscan_direct"] - a["pgscan_direct"] == ia + fi and
                      z["pgsteal_direct"] - a["pgsteal_direct"] == fi - keep >= 512 and
                      z["pgrefill"] - a["pgrefill"] == z["pgdeactivate"] - a["pgdeactivate"] == af + aa,
                      counts)
                extra.append(counts)
            else:
                check(next_ticket["reason"] == "stop" and not next_ticket["count"] and
                      not next_ticket["tail"]["calls"] and
                      all(next_ticket[k]["queued"] == 1536 for k in NAMES), suite)
        live = gens[-1]
        if lanes:
            slots.append(live["slot"])
        for idle in gens[:-1]:
            check(idle["reason"] == "timer" and not idle["count"] and not idle["tail"]["calls"]
                  and all(idle[k]["queued"] == 1536 for k in NAMES), suite)
            if timed:
                check(not idle["clusters"], suite)
        if timed:
            clusters.append(cluster_intervals(live, writers[side]))
        if auto_scan:
            complete_assignment(live)
        if choice:
            primary = sum(bool(r["assigned_file"] and not r["assigned_anon"]) for r in live["rows"]
                          if r["before_anon"] + r["before_file"] >= 2)
            backup = sum(r["before_anon"] + r["before_file"] > r["cap_file"] and r["assigned_anon"] > 0
                         for r in live["rows"])
            check(primary and backup, (primary, backup))
            print(suite, "side", side, "file first", primary, "backup", backup)
        if volume or auto_scan:
            before_total = sum(r["before_anon"] + r["before_file"] for r in live["rows"])
            assigned = sum(r["assigned_anon"] + r["assigned_file"] for r in live["rows"])
            check(0 < assigned <= before_total and (assigned == before_total) == ((side == high) != auto_scan), live["count"])
            print(suite, "side", side, "budget", before_total, "assigned", assigned)
        if anon_map:
            swapped = len({p for p in anon_delta[side] if p < 3072})
            cooled = len(anon_delta[side]) - swapped
            check(swapped == live["pageout"] and cooled == live["active_anon"]["taken"], (swapped, cooled))
            if region:
                if protect and not observe:
                    from check_stride import anon_history
                    if retain or (sample and not reset_refs):
                        check(anon_delta[side].isdisjoint(anon_history(side, len(gens)-2)), "older anonymous read")
                    if window or (recent and not reset_refs):
                        check(anon_delta[side].isdisjoint(anon_history(side, len(gens)-1)), "prior anonymous read")
                    if pooled:
                        check(anon_delta[side].isdisjoint(range(192)), "dense reads lost")
                    check(anon_delta[side].isdisjoint(anon_history(side, len(gens))), "protected anonymous page")
                ia, aa = live["anon_queues"]
                if reset_refs or (cool and not sample):
                    released = set(ia[:swapped]) & anon_history(side, 2)
                    check(released and released <= anon_delta[side], "released cohort unused")
                    print(suite, "side", side, "released and swapped", len(released))
                check(anon_delta[side] == set(ia[:swapped] + aa[:cooled]), "exact anonymous transitions")
            print(suite, "side", side, "swap transitions", swapped, "anon demotions", cooled)
        if page_flags:
            n = live["active"]["taken"]
            check(len(demoted[side]) == n and demoted[side] == set(live["active_fifo"][:n]),
                  "actual file demotions")
            print(suite, "side", side, "exact demotions", n)
        if restore:
            from check_stride import history
            prior_anon = len(anon_delta[side] & anon_history(side, len(gens)-1))
            prior_file = len(absent[side] & history(side, 48 if side == high else 192))
            if window:
                check(not prior_file and not prior_anon, "prior reads affected")
            print(suite, "side", side, "prior anonymous transitions", prior_anon,
                  "prior file losses", prior_file)
        if side in absent:
            check(absent[side] == set(live["fifo"][:live["file"]["taken"]]), "actual file losses")
            print(suite, "side", side, "selected absent", len(absent[side]))
        if touch and side == high:
            check(not any(requested[side]), requested)
            used.append(touch_result(before[side], after[side], live, suite))
        else:
            used.append(side_result(before[side], after[side], live, suite, requested[side], direct, charge))
        check(fields(take("MIX_EXIT "), "current")["current"] > 0, suite)
    if restart:
        side = 1-high
        check(take("MIX_RESTART_LOG ") == f"MIX_RESTART_LOG side={side}" and
              take("QD_SCOPE ") == f"QD_SCOPE nid={side}", "replacement scope")
        state = (end[side][0], end_anon[side], end_absent[side], end_demoted[side])
        rows = verify_daemon(take, "tail-half", audit_file=True, long_direct=True,
                             high=high, shift=shift, auto_volume=True, auto_age=True, mapped=True,
                             region=True, protect=True, sample=True, sample_file=True, lanes=True,
                             single_try=True, reset_refs=True, rearm=True, keep_window=True, pooled=True,
                             dense=True, watch_pool=True, choice=True, normal=True, feedback=True,
                             extend=True, late_ref=True, rise=True, actions=True, restart=True, trim_initial=initial, start_percent=volume_start,
                             inherited=inherited if inherit else None,
                             renewed=state, stride=side, bitmap="both", meter=True, trace_try=True, reserve=True)
        check(len(rows) == 1, "replacement generation count")
        r = rows[0]
        check(r["slot"] == slots2[side] and r["seq_anon"] >= staged[high]+16 and
              r["reason"] == "stop", "replacement ticket")
        if resume:
            complete_assignment(r)
            counts = [r[k]["taken"] for k in NAMES]
            validate_active(r, counts, "replacement pressure")
            ia, fi, af, aa = counts
            q, h = r["anon_queues"]
            for old, now, picks in ((end_anon[side], final_anon, q[:ia]+h[:aa]),
                                    (end_absent[side], final_absent, r["fifo"][:fi]),
                                    (end_demoted[side], final_demoted, r["active_fifo"][:af])):
                check(old.isdisjoint(picks) and now == old.union(picks), "replacement queue")
            a, z = end[side][1], final[side][1]
            check(z["pgscan_direct"] - a["pgscan_direct"] == ia+fi and
                  z["pgsteal_direct"] - a["pgsteal_direct"] == fi >= pressure_pages and
                  z["pgrefill"] - a["pgrefill"] == z["pgdeactivate"] - a["pgdeactivate"] == af+aa,
                  counts)
            check([v3[k]-v2[k] for k in VM.split()] == [ia, fi, 0, fi, 0, 0], counts)
            local_result(final[side][0], [sum(v) for v in zip(used[side], extra[side], counts)])
            print(suite, "replacement consumption", counts, third_touch)
        else:
            check(not r["count"] and not r["tail"]["calls"] and
                  all(r[k]["queued"] == 1536 for k in NAMES), "idle replacement")
        check(fields(take("MIX_EXIT "), "current")["current"] > 0, suite)
    if timed:
        count, joint = intersections(*clusters)
        check(joint <= ns, joint)
        print(f"{suite} cluster_intersections={count} cluster_overlap_ns={joint}")
    if lanes:
        check(sorted(slots) == [0, 1], slots)
        print(suite, "live lock slots", slots)
    seq.sort()
    if roll:
        check(seq[-1] == replacement["seq_anon"], "early replacement")
    check(all(a + 16 <= b for a, b in zip(seq, seq[1:])), seq)
    if ratio and not volume:
        check(used[high][0] * used[1-high][1] > used[1-high][0] * used[high][1], used)
    elif not ratio:
        check(used[high][3] > used[1-high][3], used)
    delta = [v1[k] - v0[k] for k in VM.split()]
    anon, file = (sum(row[k] for row in used) for k in (0, 1))
    file_steal = sum(8192 - z[0]["resident"] for z in after)
    check(delta == [anon, file, 0, file_steal, 0, 0], delta)
    if second:
        check(sorted(slots2) == [0, 1], slots2)
        if survive:
            check(staged[1-high] + 16 <= staged[high], ("peer bound first", staged))
            if rebind:
                check(fresh["stale"] == staged[1-high] and fresh["fresh"] >= staged[high]+16 and
                      fresh["slot"] == slots2[1-high] != slots2[high], fresh)
            for side, start, finish in ((1-high, v1, vmid), (high, vmid, v2)):
                a, f = extra[side][:2]
                check([finish[k]-start[k] for k in VM.split()] ==
                      [a, f, 0, f-int(side == high), 0, 0], ("handoff counters", side))
            print(suite, "post-exit peer", high, "slot", slots2[high], "seq", staged)
        for side in range(2):
            totals = [a+b for a, b in zip(used[side], extra[side])]
            totals[1] -= int(late_ref and side == high)
            # Net active-file change includes the observed promotion.
            totals[2] -= int(rise and side == high)
            local_result(end[side][0], totals)
        a, f = (sum(row[i] for row in extra) for i in (0, 1))
        check([v2[k] - v1[k] for k in VM.split()] == [a, f, 0, f-int(late_ref), 0, 0], extra)
        after, anon_delta, absent = end, end_anon, end_absent
        print(suite, "second consumption", extra)
    if resume:
        after = final
        anon_delta = {**end_anon, 1-high: final_anon}
        absent = {**end_absent, 1-high: final_absent}
    if restore:
        previous = {}
        keys = "pgfault pgmajfault workingset_refault_anon workingset_refault_file pswpin pgscan_direct"
        tasks = {}
        last = 2 + int(revisit)
        for phase in range(last+1):
            for side in range(2):
                if revisit:
                    task = fields(take("MIX_TASK "), "phase side minor major")
                    check((task["phase"], task["side"]) == (phase, side), task)
                r = fields(take("MIX_RESTORE "), "phase side present resident " + keys)
                base = after[side][0]
                returned_anon = returned_file = 0
                if revisit and phase:
                    returned_anon = len({p for p in anon_delta[side] & anon_history(side, 3) if p < 3072})
                    returned_file = len(absent[side] & history(side, 48 if side == high else 192))
                    if phase == 1 and extend and (inherit or not resume or side == high):
                        if returned_anon or returned_file:
                            faults.append((side, returned_anon, sorted(absent[side] &
                                           history(side, 48 if side == high else 192))))
                check((r["phase"], r["side"]) == (phase, side) and
                      r["present"] == (8192 if phase >= last-1 else base["present"] + returned_anon) and
                      r["resident"] == (8192 if phase == last else base["resident"] + returned_file), r)
                check(r["pgscan_direct"] == after[side][1]["pgscan_direct"] and
                      r["pswpin"] == base["in"] == 0, r)
                if phase:
                    delta = [r[k] - previous[side][k] for k in keys.split()]
                    # Strict signature of this swapcache and MADV_RANDOM fixture only.
                    a = r["present"] - previous[side]["present"]
                    f = r["resident"] - previous[side]["resident"]
                    if revisit:
                        check(task["minor"] - tasks[side]["minor"] == a and
                              task["major"] - tasks[side]["major"] == f, (task, tasks[side], a, f))
                    expected = [a+f, f, 0, f, 0, 0]
                    check(delta == expected, (side, phase, delta, expected))
                    print(suite, "readback", phase, side, delta)
                if revisit:
                    tasks[side] = task
                previous[side] = r
    if roll:
        check(take("MIX_ORIGINAL ") == "MIX_ORIGINAL data_ok=1", suite)
    for side in range(2):
        check(take("MIX_SCOPE_READ ") == f"MIX_SCOPE_READ side={side} data_ok=1", suite)
    if not direct and not roll:
        check(take("MIX_READ ") == "MIX_READ data_ok=1 oom=0 killed=0", suite)
    check(take("END ") == f"END {suite} 0", suite)
    if any(map(any, requested)):
        raise ValueError(f"skipped requests match scan and age deltas {requested}, not full coverage")
    print(f"{suite} write_interval_overlap_ns={ns} taken={used}")
    return faults


def touch_result(before, after, ticket, suite):
    state, c1 = after
    c0 = before[1]
    c = {k: c1[k]-c0[k] for k in c0}
    used = [ticket[k]["taken"] for k in NAMES]
    ia, fi, af, aa = used
    paths = ticket["paths"]
    check(0 < paths["kept"] == paths["referenced"] <= 192 and
          paths["freed"] == fi-paths["kept"] >= REQUEST // PAGE, paths)
    check(ticket["reason"] in ("stop", "pri") and ticket["count"] and
          all(ticket[k]["taken"] == ticket[k]["isolated"] > 0 and not ticket[k]["dropped"]
              for k in NAMES), suite)
    check(ticket["tail"]["calls"] and ticket["tail"]["taken"] < aa and
          ticket["pageout"] == ia and not ticket["anon"]["reclaimed"], ticket["tail"])
    check(sum(row["aged"] for row in ticket["aging"]) == af and
          sum(row["aged"] for row in ticket["aging_anon"]) + ticket["tail"]["aged"] == aa, used)
    local_result(state, (ia, paths["freed"], af, aa))
    check(c["pgscan"] == c["pgscan_direct"] == ia+fi and
          c["pgsteal"] == c["pgsteal_direct"] == paths["freed"] and
          c["pgrefill"] == c["pgdeactivate"] == af+aa, c)
    return used
