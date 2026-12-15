#!/usr/bin/env python3
"""Verify a complete guest serial stream, including daemon and memcg totals."""
import re
import sys
from pathlib import Path


def check(ok, context):
    if not ok:
        raise ValueError(context)


def verify_hot(take, mode):
    line = take("HOT ")
    check(line == "HOT active=33554432 inactive=0 resident=8192", line)
    if mode in ("hot-daemon", "hot-paired"):
        check(take("STAGED ") == "STAGED generation=1 seq=16 selected=4096", mode)
        line = take("DEACTIVATE ")
        m = re.fullmatch(r"DEACTIVATE generation=1 aged=(\d+)", line)
        check(m, line)
        actual = int(m[1])
        reclaimed = 0
        if mode == "hot-paired":
            line = take("FOLLOW ")
            m = re.fullmatch(r"FOLLOW generation=1 approved=2048 cancelled=(\d+) forwarded=(\d+) "
                             r"taken=(\d+) queued=(\d+) expired=0 isolated=(\d+) reclaimed=(\d+) fallback=0", line)
            check(m, line)
            cancelled, forwarded, used, left, iso, reclaimed = map(int, m.groups())
            check(cancelled + forwarded == 2048 and forwarded == (actual + 1) // 2 == used + left, line)
            check(used == iso == reclaimed > 0, line)
        line = take("RETIRED ")
        check(0 < actual <= 4096 and line == f"RETIRED generation=1 taken={actual} isolated={actual} "
              f"reclaimed=0 unused={4096-actual} expired=0 fallback=0", line)
        check(take("STOP ") == f"STOP generations=1 taken={actual+reclaimed} reclaimed={reclaimed} error=0", mode)
    line = take("AGED ")
    m = re.fullmatch(r"AGED selected=(\d+) taken=(\d+) isolated=(\d+) aged=(\d+) queued=(\d+) "
                     r"fallback=(\d+) refill=(\d+) deact=(\d+) steal=(\d+) direct=(\d+) "
                     r"absent=(\d+) matched=(\d+) odd=(\d+) anon=0 bg=0", line)
    check(m, line)
    selected, n, isolated, aged, queued, calls, refill, deact, steal, direct, absent, matched, odd = map(int, m.groups())
    check(0 < absent == steal == direct <= deact == refill and odd <= absent, line)
    if mode in ("hot-daemon", "hot-paired"):
        check(mode != "hot-paired" or steal == reclaimed, line)
        check(refill == actual and not (selected or n or isolated or aged or queued or matched or calls), line)
    elif mode in ("hot-native", "hot-empty"):
        check(not (selected or n or isolated or aged or queued or matched), line)
        check((calls > 0) == (mode == "hot-empty"), line)
    else:
        first_drop = second_drop = 0
        if mode in ("hot-expire", "hot-fault"):
            line = take("EXPIRED ")
            m = re.fullmatch(rf"EXPIRED first=(\d+) second=(\d+) fault={int(mode == 'hot-fault')}", line)
            check(m, line)
            first_drop, second_drop = map(int, m.groups())
            if mode == "hot-expire":
                check(not queued and first_drop > 0 and second_drop > 0, line)
            else:
                check(not first_drop and not second_drop and queued, line)
        check(2048 < selected == n + queued + first_drop <= 4096 and not calls, line)
        check(n == isolated == aged == refill and matched == absent, line)
        if mode in ("hot-chain", "hot-half", "hot-zero", "hot-expire", "hot-fault"):
            fraction = {"hot-expire": 2, "hot-fault": 2, "hot-chain": 2, "hot-half": 1, "hot-zero": 0}[mode]
            line = take("CHAIN ")
            m = re.fullmatch(r"CHAIN approved=(\d+) cancelled=(\d+) forwarded=(\d+) taken=(\d+) "
                             r"queued=(\d+) isolated=(\d+) reclaimed=(\d+) prefix=(\d+) "
                             r"fallback=(\d+) scan=(\d+)", line)
            check(m, line)
            approved, cancelled, forwarded, used, left, iso, got, prefix, fallback, scan = map(int, m.groups())
            check(selected == 4096 and approved == 2048 * fraction == cancelled + forwarded, line)
            check(forwarded == (aged * fraction + 1) // 2 == used + left + second_drop, line)
            if mode in ("hot-expire", "hot-fault"):
                check(bool(left) == (mode == "hot-fault"), line)
            check(used == iso == got == prefix == (absent if fraction else 0), line)
            check(scan == steal and (fallback > 0) == (fraction == 0), line)
        elif mode == "hot-policy":
            check(selected == 4096, line)
        else:
            check(odd == (absent if mode == "hot-odd" else 0), line)
    check(take("HOT_COMPLETE ") == "HOT_COMPLETE data_ok=1 oom=0", mode)
    check(take("END ") == f"END {mode} 0", mode)


def verify_cascade(take, pipeline):
    check(take("RESELECT ") == "RESELECT generation=1 drain=0 selected=1024 clean=0 events=0", "initial")
    check(take("STAGED ") == "STAGED generation=1 seq=16 selected=1024", "initial")
    staged = {}
    events, prev = 1, 16

    def cache(line, retired):
        nonlocal events, prev
        gen = len(staged) + 2
        m = re.fullmatch(rf"RESELECT generation={gen} drain=1 selected=(\d+) clean=(\d+) events=(\d+)", line)
        check(m and 0 < int(m[1]) == int(m[2]) <= 1024 and events <= int(m[3]) <= retired + int(pipeline), line)
        events = int(m[3])
        selected = int(m[1])
        line = take("STAGED ")
        m = re.fullmatch(rf"STAGED generation={gen} seq=(\d+) selected={selected}", line)
        check(m and int(m[1]) >= prev + 4, line)
        prev = int(m[1])
        staged[gen] = selected

    if pipeline:
        cache(take("RESELECT "), 0)
        check(events == 1, events)
    check(take("PAGEOUT ") == "PAGEOUT generation=1 submitted=1024", "initial")
    check(take("DEACTIVATE ") == "DEACTIVATE generation=1 aged=1024", "initial")
    line = take("FOLLOW ")
    check(re.fullmatch(r"FOLLOW generation=1 approved=1024 cancelled=0 forwarded=1024 taken=1024 "
                       r"queued=0 expired=0 isolated=1024 reclaimed=0 fallback=\d+", line), line)
    line = take("RETIRED ")
    check(re.fullmatch(r"RETIRED generation=1 taken=1024 isolated=1024 reclaimed=0 "
                       r"unused=0 expired=0 fallback=\d+", line), line)
    gen, got = 1, 0
    while True:
        line = take(("RESELECT ", "TRANSFER ", "PAGEOUT ", "WAITS "))
        if line.startswith("WAITS "):
            m = re.fullmatch(r"WAITS retire=(\d+) busy=(\d+)", line)
            check(m and int(m[1]) <= 5000 * gen and int(m[2]) <= 16 * gen, line)
            break
        if line.startswith("RESELECT "):
            cache(line, gen)
            check(len(staged) + 1 <= gen + (2 if pipeline else 1), line)
            continue
        gen += 1
        check(gen in staged, line)
        selected = staged[gen]
        if pipeline and gen == 2:
            m = re.fullmatch(r"TRANSFER generation=2 queued=(\d+) automatic=([01])", line)
            check(m and 0 < int(m[1]) <= 256, line)
            print("queued_at_commit", m[1], "automatic", m[2])
            line = take("PAGEOUT ")
        check(line == f"PAGEOUT generation={gen} submitted=0", gen)
        line = take("RETIRED ")
        m = re.fullmatch(rf"RETIRED generation={gen} taken=(\d+) isolated=(\d+) reclaimed=(\d+) "
                         r"unused=(\d+) expired=0 fallback=\d+", line)
        check(m and int(m[1]) == int(m[2]) == int(m[3]) and int(m[1]) + int(m[4]) == selected, line)
        if pipeline and gen == 2:
            check(int(m[3]) > 0, line)
        got += int(m[3])
    check(take("STOP ") == f"STOP generations={gen} taken={2048+got} reclaimed={got} error=0", gen)
    check(gen == len(staged) + 1 and gen > 1 and got > 0, "missing same-window clean reclaim")
    return got


def verify_swap(take, mode):
    prior = seq = sent = pre = scans = 0
    recycle = mode == "swap-recycle"
    hot = mode in ("swap-hot", "swap-warm", "swap-cascade", "swap-pipe")
    if hot:
        check(take("ANON_START ") == "ANON_START active=33554432 inactive=0", mode)
    observed = second = 0
    for phase in range(2 if mode == "swap-drain" else 1):
        check(take("SWAP_PHASE ") == f"SWAP_PHASE id={phase}", phase)
        staged = {}
        retired = got = taken = submitted = fallbacks = 0
        if mode in ("swap-cascade", "swap-pipe"):
            got = verify_cascade(take, mode == "swap-pipe")
            submitted = 1024
            taken = submitted + got
        elif mode == "swap-hot":
            check(take("STAGED ") == "STAGED generation=1 seq=16 selected=4096", mode)
            check(take("PAGEOUT ") == "PAGEOUT generation=1 submitted=4096", mode)
            check(take("DEACTIVATE ") == "DEACTIVATE generation=1 aged=4096", mode)
            line = take("FOLLOW ")
            check(re.fullmatch(r"FOLLOW generation=1 approved=4096 cancelled=0 forwarded=4096 taken=4096 "
                               r"queued=0 expired=0 isolated=4096 reclaimed=0 fallback=\d+", line), line)
            line = take("RETIRED ")
            check(re.fullmatch(r"RETIRED generation=1 taken=4096 isolated=4096 reclaimed=0 "
                               r"unused=0 expired=0 fallback=\d+", line), line)
            check(take("STOP ") == "STOP generations=1 taken=8192 reclaimed=0 error=0", mode)
            # Only the inactive stage contributes to pgscan_direct.
            taken = submitted = 4096
        elif mode not in ("swap-native", "swap-warm"):
            while True:
                line = take(("RESELECT " if recycle else "STAGED ", "PAGEOUT ", "WAITS " if recycle else "STOP "))
                if recycle and line.startswith("WAITS "):
                    wait = re.fullmatch(r"WAITS retire=(\d+) busy=(\d+)", line)
                    check(wait and int(wait[1]) <= 5000 * retired and int(wait[2]) <= 5 * retired, line)
                    line = take("STOP ")
                if line.startswith("STOP "):
                    break
                if line.startswith(("RESELECT ", "STAGED ")):
                    if recycle:
                        gen = len(staged) + 1
                        m = re.fullmatch(rf"RESELECT generation={gen} drain={int(gen > 2)} selected=(\d+) "
                                         r"clean=(\d+) events=(\d+)", line)
                        check(m, line)
                        count, clean, events = map(int, m.groups())
                        check(events >= observed and events <= retired, line)
                        check((count == 1024 and clean == events == 0) if gen <= 2
                              else (clean == count and events > 0 and sent + submitted > 0), line)
                        observed = events
                        line = take("STAGED ")
                    gen = len(staged) + 1
                    m = re.fullmatch(rf"STAGED generation={gen} seq=(\d+) selected=(\d+)", line)
                    check(m and gen <= retired + 2 and int(m[1]) >= seq + 4, line)
                    seq, staged[gen] = map(int, m.groups())
                    check(0 < staged[gen] <= 1024 and (not recycle or staged[gen] == count), line)
                    continue
                retired += 1
                m = re.fullmatch(rf"PAGEOUT generation={retired} submitted=(\d+)", line)
                check(m and retired in staged, line)
                sent_now = int(m[1])
                line = take("RETIRED ")
                m = re.fullmatch(rf"RETIRED generation={retired} taken=(\d+) isolated=(\d+) reclaimed=(\d+) "
                                 r"unused=(\d+) expired=0 fallback=(\d+)", line)
                check(m, line)
                n, isolated, reclaimed, unused, calls = map(int, m.groups())
                check(max(sent_now, reclaimed) <= isolated <= n and n + unused == staged[retired], line)
                if recycle and retired <= 2:
                    check(sent_now == n == isolated > 0 and not reclaimed, line)
                if recycle and retired > 2:
                    second += reclaimed
                if phase or (recycle and retired > 2):
                    check(not sent_now and n == isolated == reclaimed, line)
                submitted += sent_now
                got += reclaimed
                taken += n
                fallbacks += calls
            check(retired == len(staged) >= (1 if phase else 2), staged)
            check(line == f"STOP generations={retired} taken={taken} reclaimed={got} error=0", line)
            check((got and not fallbacks) if phase else submitted > 0, staged)
        line = take("POINT ")
        m = re.fullmatch(r"POINT steal=(\d+) out=(\d+) cached=(\d+) current=(\d+) idle=3", line)
        check(m, line)
        steal, out, cached, current = map(int, m.groups())
        check(0 < current <= (28 if phase else 30) * 1024**2, line)
        check(0 < steal <= out <= steal + cached and 0 <= got <= steal - prior, line)
        if phase:
            check(steal == prior + got and out == previous_out and cached + got == previous_cache, line)
        prior, previous_out, previous_cache = steal, out, cached
        scans += taken
        sent += submitted
        pre += got
    if hot:
        line = take("ANON_END ")
        m = re.fullmatch(r"ANON_END refill=(\d+) deact=(\d+)", line)
        check(m and 0 < out <= int(m[1]) == int(m[2]) <= 8192, line)
    line = take("ACCOUNT ")
    account = line
    line = take("SWAP ")
    m = re.search(r" scan=(\d+) ", line)
    check(m and account == f"ACCOUNT direct_scan={m[1]} bytes={current} swap={(steal+cached)*4096} in=0 zero=0 lazy=0", account)
    m = re.fullmatch(r"SWAP present=(\d+) swapped=(\d+) cached=(\d+) scan=(\d+) steal=(\d+) "
                     r"direct=(\d+) anon=(\d+) file=0 bg=0 out=(\d+)", line)
    check(m, line)
    present, swapped, cache, scan, total, direct, anon, written = map(int, m.groups())
    check(present + swapped == 8192 and swapped == steal + cached and cache == cached, line)
    check(steal == total == direct == anon and sent <= written == out and scan >= max(scans, steal), line)
    if mode in ("swap-cascade", "swap-pipe"):
        check(written == swapped == sent == 1024 and scan >= written + steal, line)
        print(f"other_scan={scan-scans} excess_scan={scan-written-steal}")
    elif hot:
        check(written == swapped and scan == written + steal, line)
        if mode == "swap-hot":
            check(written == submitted == 4096, line)
    check(take("SWAP_COMPLETE ") == "SWAP_COMPLETE data_ok=1 oom=0 disabled_rejected=1", mode)
    check(take("END ") == f"END {mode} 0", mode)
    if recycle:
        check(second == pre > 0 and sent == written == swapped and scans == pre + sent, mode)
        print(f"events={observed} retire_waits={wait[1]} busy_retries={wait[2]} native_scan={scan-scans} fallback_calls={fallbacks}")
    print(f"policy_submitted={sent} policy_reclaimed={pre} other_reclaimed={steal-pre} cached={cached}")


def verify_stream(take, mode):
    stall = mode == "stream-stall"
    missing = 0
    for phase in range(3):
        check(take("COLD ") == f"COLD phase={phase} active=0 inactive=33554432 anon=0 refill=0", mode)
        if stall and not phase:
            check(take("PAUSED ") == "PAUSED after=2", mode)
        line = take("WAVE ")
        gen = 0 if phase else 2
        m = re.fullmatch(rf"WAVE phase={phase} generation={gen} absent=(\d+)", line)
        check(m and 1024 <= int(m[1]) <= 8192, line)
        missing += int(m[1])
    staged = {}
    seq = taken = reclaimed = retired = fallbacks = 0
    while True:
        line = take(("STAGED ", "RETIRED ", "STOP "))
        if line.startswith("STOP "):
            break
        if line.startswith("STAGED "):
            gen = len(staged) + 1
            m = re.fullmatch(rf"STAGED generation={gen} seq=(\d+) selected=(\d+)", line)
            check(m and gen <= retired + 2 and int(m[1]) >= seq + 4, line)
            seq, staged[gen] = map(int, m.groups())
            check(0 < staged[gen] <= 1024, line)
            continue
        retired += 1
        m = re.fullmatch(rf"RETIRED generation={retired} taken=(\d+) isolated=(\d+) reclaimed=(\d+) "
                         r"unused=(\d+) expired=(\d+) fallback=(\d+)", line)
        check(m and retired in staged and len(staged) >= 2, line)
        n, isolated, got, unused, expired, calls = map(int, m.groups())
        check(got == isolated == n and not expired and n + unused == staged[retired], line)
        check(retired > 2 or (staged[retired] == 1024 and got > 0), line)
        if stall:
            check((calls > 0) == (retired == 2), line)
        taken += n
        reclaimed += got
        fallbacks += calls
    check(retired == len(staged) >= 2 and reclaimed <= missing, staged)
    check(line == f"STOP generations={retired} taken={taken} reclaimed={reclaimed} error=0", line)
    check(take("CONTENTION ") == "CONTENTION file_busy=0", mode)
    line = take("DIRECT ")
    m = re.fullmatch(r"DIRECT scan=(\d+) steal=(\d+) anon=0 out=0 refill=(\d+)", line)
    check(m and int(m[2]) == missing and int(m[1]) >= max(missing, taken) and int(m[3]) == 0, line)
    line = take("POLICY ")
    check(line == f"POLICY scan={m[1]} steal={missing} bg=0 data_ok=1 oom=0", line)
    if stall:
        check(retired == 2 and taken == reclaimed == 2048 < missing and fallbacks > 0, staged)
    else:
        check(retired >= 3 and reclaimed == missing and int(m[1]) == taken and not fallbacks, staged)
    check(take("END ") == f"END {mode} 0", line)
    print(f"preselected={reclaimed} other={missing - reclaimed} total={missing} native_scan={int(m[1])-taken} refill={m[3]} fallback_calls={fallbacks}")


def verify_cross(take, mode):
    limit = mode == "kswapd-limit"
    size = 4096 if limit else 1024
    line = take("CROSS ")
    m = re.fullmatch(rf"CROSS limit={int(limit)} selected={size} unused={size} taken=0 expired=0 "
                     r"global_bg=(\d+) global_direct=0", line)
    check(m, line)
    bg = int(m[1])
    line = take("BG_WORK ")
    m = re.fullmatch(r"BG_WORK scan=(\d+) steal=(\d+) kscan=(\d+) ksteal=(\d+) dscan=(\d+) dsteal=(\d+) "
                     r"file_delta=(\d+) absent=(\d+) anon=0 max=(\d+) oom=0 data_ok=1", line)
    check(m, line)
    scan, steal, ks, kt, ds, dt, delta, absent, events = map(int, m.groups())
    check(scan >= steal == delta == absent > 0 and absent <= 8192, line)
    if limit:
        check(ks == kt == bg == 0 and ds == scan and dt == steal, line)
    else:
        check(ds == dt == events == 0 and bg >= ks == scan and kt == steal, line)
    check(take("END ") == f"END {mode} 0", mode)


def verify_background(take, mode):
    stall = mode == "kswapd-stall"
    gen = taken = total = calls = 0
    while True:
        line = take(("STAGED ", "STOP "))
        if line.startswith("STOP "):
            break
        gen += 1
        m = re.fullmatch(rf"STAGED generation={gen} seq={16 * gen} selected=(\d+)", line)
        check(m and 0 < int(m[1]) <= 4096 and (gen > 2 or int(m[1]) == 4096), line)
        selected = int(m[1])
        line = take("BG_ROUTE ")
        route = re.fullmatch(rf"BG_ROUTE generation={gen} direct=0 kswapd=(\d+)", line)
        check(route, line)
        line = take("RETIRED ")
        m = re.fullmatch(rf"RETIRED generation={gen} taken=(\d+) isolated=(\d+) reclaimed=(\d+) "
                         r"unused=(\d+) expired=(\d+) fallback=(\d+)", line)
        check(m, line)
        n, iso, got, unused, expired, fallback = map(int, m.groups())
        check(int(route[1]) == n == iso == got and selected == n + unused + expired, line)
        check(expired == (4096 if stall and gen == 2 else 0), line)
        check(gen != 1 or (not n and not fallback), line)
        taken += n
        total += got
        calls += fallback
    check(gen >= 2 and line == f"STOP generations={gen} taken={taken} reclaimed={total} error=0", line)
    line = take("BG_GLOBAL ")
    m = re.fullmatch(r"BG_GLOBAL scan=(\d+) direct=0 direct_steal=0", line)
    check(m, line)
    global_scan = int(m[1])
    line = take("BG_WORK ")
    m = re.fullmatch(r"BG_WORK scan=(\d+) steal=(\d+) kscan=(\d+) ksteal=(\d+) dscan=0 dsteal=0 "
                     r"file_delta=(\d+) absent=(\d+) anon=0 max=0 oom=0 data_ok=1", line)
    check(m, line)
    scan, steal, kscan, ksteal, file_delta, absent = map(int, m.groups())
    check(global_scan >= scan == kscan >= steal == ksteal == file_delta == absent > 0, line)
    check(steal <= 8192 and scan >= taken and steal >= total, line)
    if stall:
        check(gen == 2 and not total and calls > 0, line)
    else:
        check(total >= 1024 and total == steal and scan == taken and not calls, line)
    check(take("END ") == f"END {mode} 0", mode)
    print(f"kswapd_preselected={total} other={steal-total} native_scan={scan-taken} fallback_calls={calls}")


class ReadbackLoss(ValueError):
    """Raised only after the entire stream passes structural and accounting checks."""


def verify(path, suite):
    faults = []
    large = suite == "large"
    cases = ("cold drain drain cold cold drain drain cold cold drain" if large
             else "off zero bad silent disconnect duplicate random cold drain").split()
    if suite in ("file", "age", "age-anon", "follow"):
        cases = [suite + "-zero", suite]
    if suite == "follow":
        cases.insert(1, "follow-half")
    if suite == "mixed":
        cases = ["mix32", "mix96"]
    if suite == "pressure":
        cases = ["native", "empty", "expire", "staged"]
    if suite in ("bulk", "charge"):
        cases = [suite] * 3
    if suite.startswith("kswapd"):
        cases = [suite]
    if suite == "controls":
        cases = ["bulk-late", "bulk-expire", "bulk-exhaust", "bulk-stale", "bulk-locked"]
    if suite.startswith(("hot-", "swap-", "mix-", "quota-", "qd-")) or suite in ("service", "hint", "busy", "handoff", "stream", "stream-stall"):
        cases = [suite]
    if suite.startswith("policyd"):
        cases = [suite.partition("-")[2] or "cold"]
    lines = path.read_text(errors="replace").splitlines()
    check(not any(re.search(r"BUG:|WARNING:|Kernel panic|Oops:", s) for s in lines), path)
    if suite in ("qd-direct-cap0", "qd-direct-cap1"):
        from check_direct_cap import verify_cap
        verify_cap(lines, suite)
        print(path, "1 negative control cases passed")
        return
    records = iter(s for s in lines if s.startswith(("QD_", "MIX_", "CROSS ", "BG_", "TRANSFER ", "BUSY ", "CONTENTION ", "COLD ", "ANON_", "EXPIRED ", "FOLLOW ", "CHAIN ", "DEACTIVATE ", "HOT", "AGED ", "WAITS ", "RESELECT ", "SWAP", "ACCOUNT ", "PAGEOUT ", "POINT ", "PAUSED ", "DIRECT ", "HANDOFF", "WAVE ", "POLICY ", "STAGED ", "RETIRED ", "STOP ", "BATCH", "READY ", "SERVICE", "PRE ", "ZONE", "PRESS ", "START ", "END ", "DAEMON ")))

    def take(prefix):
        line = next(records, "")
        check(line.startswith(prefix), (prefix, line))
        return line

    def fields(kind):
        line = take(kind + " mode=" + mode + " ")
        pairs = [s.split("=", 1) for s in line.split()[2:]]
        values = dict(pairs)
        check(len(values) == len(pairs), line)
        if kind == "DAEMON":
            check(re.fullmatch("[0-9a-f]{16}", values.pop("mask_digest")), line)
        numbers = {k: int(v) for k, v in values.items()}
        if kind == "PRESS":
            check(all(v >= 0 for v in numbers.values()), numbers)
            check((mode in ("bulk-stale", "bulk-locked") or numbers["matched"] == numbers["taken"]) and numbers["anon_steal"] == 0, numbers)
            check(numbers["file_delta"] == numbers["steal"], numbers)
        return numbers

    take("BATCH_BOOT ")
    for mode in cases:
        check(take("START ") == "START " + mode, mode)
        if suite.startswith("hot-"):
            verify_hot(take, mode)
            continue
        if suite.startswith("swap-"):
            verify_swap(take, mode)
            continue
        if suite.startswith("stream"):
            verify_stream(take, mode)
            continue
        if suite in ("busy", "hint"):
            total = policy = misses = 0
            for phase in range(3):
                line = take("BUSY ")
                m = re.fullmatch(rf"BUSY phase={phase} misses=(\d+) taken=(\d+) isolated=(\d+) "
                                 r"reclaimed=(\d+) fallback=0 absent=(\d+)", line)
                check(m, line)
                lost, n, isolated, got, absent = map(int, m.groups())
                check(n == isolated == got <= min(absent, 1024) and 0 < absent <= 8192, line)
                check(lost or got == absent, line)
                total += absent
                policy += got
                misses += lost
            line = take("HANDOFF_COMPLETE ")
            m = re.fullmatch(rf"HANDOFF_COMPLETE total={total} scan=(\d+) steal={total} "
                             rf"direct_scan=(\d+) direct_steal={total}", line)
            check(m and int(m[1]) == int(m[2]) >= total >= policy, line)
            if suite == "hint":
                check(not misses and int(m[1]) == total == policy > 0, line)
            else:
                check(misses > 0 and total > policy, line)
            check(take("END ") == f"END {mode} 0", mode)
            print(f"trylock_failures={misses} other_scan={int(m[1])-policy} other_steal={total-policy}")
            continue
        if suite == "handoff":
            total = 0
            for phase in range(3):
                line = take("HANDOFF ")
                first = 0 if phase else 1024
                m = re.fullmatch(rf"HANDOFF phase={phase} first={first} second=(\d+) absent=(\d+)", line)
                check(m, line)
                second, absent = map(int, m.groups())
                check(1 <= second <= 1024 and first + second == absent, line)
                total += absent
            line = take("HANDOFF_COMPLETE ")
            check(line == f"HANDOFF_COMPLETE total={total} scan={total} steal={total} "
                  f"direct_scan={total} direct_steal={total}", line)
            check(take("END ") == "END handoff 0", mode)
            continue
        if suite.startswith("policyd"):
            from check_direct_history import verify_direct
            verify_direct(take, mode)
            continue
        if suite == "service":
            last = 0
            for phase in range(3):
                check(take("READY ") == f"READY phase={phase} bytes=33554432", phase)
                line = take("SERVICE ")
                pairs = [pair.split("=") for pair in line.split()[1:]]
                b = {k: int(v) for k, v in pairs}
                check(len(pairs) == len(b) and b["phase"] == phase and b["seq"] >= last + 4, b)
                last = b["seq"]
                check(b["selected"] == b["taken"] + b["queued"] == 1024 and b["queued"] >= 0, b)
                check(512 <= b["pre"] == b["taken"] == b["scan"] == b["steal"] ==
                      b["absent"] == b["matched"], b)
                check(b["bg"] == b["fallback"] == 0, b)
            check(take("SERVICE_COMPLETE ") == "SERVICE_COMPLETE data_ok=1 oom=0", mode)
            check(take("END ") == "END service 0", mode)
            continue
        if suite == "kswapd-bg-refresh":
            from check_refresh import verify_refresh
            verify_refresh(take)
            continue
        if suite in ("kswapd-tail-half", "kswapd-bg-wide", "kswapd-bg-deep", "kswapd-bg-stop", "kswapd-bg-reserve", "kswapd-bg-alt", "kswapd-bg-compact", "kswapd-bg-continue", "kswapd-bg-trim", "kswapd-bg-file", "kswapd-bg-pairguard", "kswapd-bg-reuseguard", "kswapd-bg-orderguard", "kswapd-bg-mapguard", "kswapd-bg-log", "kswapd-bg-reuse", "kswapd-bg-reuse-zero", "kswapd-bg-reuse-new", "kswapd-bg-order-cache", "kswapd-bg-order-write", "kswapd-bg-watch-write", "kswapd-bg-watch-split", "kswapd-bg-keep-low", "kswapd-bg-keep-low-one", "kswapd-bg-probe-low", "kswapd-bg-lfu", "kswapd-bg-lfu-two-mirror", "kswapd-bg-lru-two-mirror", "kswapd-bg-lfu-two-pair", "kswapd-bg-lru-two-pair", "kswapd-bg-lfu-two-time", "kswapd-bg-lru-two-time", "kswapd-bg-lfu-two-auto", "kswapd-bg-lru-two-auto", "kswapd-bg-lfu-two-warm", "kswapd-bg-lru-two-warm", "kswapd-bg-lfu-two", "kswapd-bg-lru-two", "kswapd-bg-historyguard", "kswapd-bg-lfu-live", "kswapd-bg-lru-live", "kswapd-bg-lfu-flip", "kswapd-bg-lru-flip", "kswapd-bg-lru", "kswapd-bg-probe-high", "kswapd-bg-keep-high-one", "kswapd-bg-keep-high", "kswapd-bg-watch-cache", "kswapd-bg-reuse-expire", "kswapd-bg-reuse-remap", "kswapd-bg-reuse-audit", "kswapd-bg-reuse-audit-map", "kswapd-bg-long", "kswapd-bg-pair", "kswapd-bg-span", "kswapd-bg-span-first", "kswapd-bg-span-last", "kswapd-bg-endguard", "kswapd-bg-offsetguard", "kswapd-bg-span-half", "kswapd-bg-span-cap", "kswapd-bg-trim-guard", "kswapd-direct-guard"):
            from check_bg_quota import verify_bg
            verify_bg(take, suite)
            continue
        if suite in ("qd-deep-guard", "qd-file-guard"):
            from check_mix import baseline
            baseline(take, True)
            check(take("MIX_DEEP ") == "MIX_DEEP windows=16 limit=448 budget=2048 capacity=1792 unused=7168", suite)
            check(take("MIX_ALT ") == "MIX_ALT windows=16 limit=448 budget=2048 capacity=1792 alt_file=256", suite)
            check(take("MIX_TRIM ") == "MIX_TRIM mixed=0 partial=0 repeat=0 budget=512", suite)
            if suite == "qd-file-guard":
                check(take("MIX_FILE_ONLY ") == "MIX_FILE_ONLY windows=5 limit=448 capacity=2240 budget=2048", suite)
            check(take("MIX_DEEP_READ ") == "MIX_DEEP_READ data_ok=1", suite)
            check(take("END ") == f"END {suite} 0", suite)
            continue
        if suite == "qd-peer-guard":
            from check_proactive import verify_peer
            verify_peer(take)
            continue
        if suite in ("qd-direct-concurrent0", "qd-direct-concurrent1", "qd-direct-lock0", "qd-direct-lock1", "qd-direct-audit0", "qd-direct-audit1", "qd-direct-touch0", "qd-direct-touch1", "qd-direct-stride0", "qd-direct-stride1", "qd-direct-bitmap0", "qd-direct-bitmap1", "qd-direct-both0", "qd-direct-both1", "qd-direct-charge0", "qd-direct-charge1", "qd-direct-mid0", "qd-direct-mid1", "qd-direct-load0", "qd-direct-load1", "qd-direct-long0", "qd-direct-long1", "qd-direct-retry0", "qd-direct-retry1", "qd-direct-fixed0", "qd-direct-fixed1", "qd-direct-ratio0", "qd-direct-ratio1", "qd-direct-adaptive0", "qd-direct-adaptive1", "qd-direct-shift0", "qd-direct-shift1", "qd-direct-burst0", "qd-direct-burst1", "qd-direct-volume0", "qd-direct-volume1", "qd-direct-autoscan0", "qd-direct-autoscan1", "qd-direct-autoage0", "qd-direct-autoage1", "qd-direct-mapped0", "qd-direct-mapped1", "qd-direct-flags0", "qd-direct-flags1", "qd-direct-anonmap0", "qd-direct-anonmap1", "qd-direct-region0", "qd-direct-region1", "qd-direct-protect0", "qd-direct-protect1", "qd-direct-history0", "qd-direct-history1", "qd-direct-fitmid0", "qd-direct-fitmid1", "qd-direct-fixedhigh0", "qd-direct-fixedhigh1", "qd-direct-fixedlow0", "qd-direct-fixedlow1", "qd-direct-fithigh0", "qd-direct-fithigh1", "qd-direct-fitlow0", "qd-direct-fitlow1", "qd-direct-tune0", "qd-direct-tune1", "qd-direct-inherit0", "qd-direct-inherit1", "qd-direct-initial0", "qd-direct-initial1", "qd-direct-resume0", "qd-direct-resume1", "qd-direct-restart0", "qd-direct-restart1", "qd-direct-rebind0", "qd-direct-rebind1", "qd-direct-survive0", "qd-direct-survive1", "qd-direct-nodes0", "qd-direct-nodes1", "qd-direct-native0", "qd-direct-native1", "qd-direct-override0", "qd-direct-override1", "qd-direct-stay0", "qd-direct-stay1", "qd-direct-rise0", "qd-direct-rise1", "qd-direct-ref0", "qd-direct-ref1", "qd-direct-tight0", "qd-direct-tight1", "qd-direct-extend0", "qd-direct-extend1", "qd-direct-second0", "qd-direct-second1", "qd-direct-renewal0", "qd-direct-renewal1", "qd-direct-spread0", "qd-direct-spread1", "qd-direct-four0", "qd-direct-four1", "qd-direct-normal0", "qd-direct-normal1", "qd-direct-choice0", "qd-direct-choice1", "qd-direct-cap0", "qd-direct-cap1", "qd-direct-watch0", "qd-direct-watch1", "qd-direct-during0", "qd-direct-during1", "qd-direct-dense0", "qd-direct-dense1", "qd-direct-pool0", "qd-direct-pool1", "qd-direct-return0", "qd-direct-return1", "qd-direct-revisit0", "qd-direct-revisit1", "qd-direct-window0", "qd-direct-window1", "qd-direct-readback0", "qd-direct-readback1", "qd-direct-rearm0", "qd-direct-rearm1", "qd-direct-flush0", "qd-direct-flush1", "qd-direct-renew0", "qd-direct-renew1", "qd-direct-epoch0", "qd-direct-epoch1", "qd-direct-single0", "qd-direct-single1", "qd-direct-lanes0", "qd-direct-lanes1", "qd-direct-meter0", "qd-direct-meter1", "qd-direct-noextra0", "qd-direct-noextra1", "qd-direct-miss0", "qd-direct-miss1", "qd-direct-delta0", "qd-direct-delta1", "qd-direct-allpte0", "qd-direct-allpte1", "qd-direct-sample0", "qd-direct-sample1", "qd-direct-tries0", "qd-direct-tries1", "qd-direct-reserve0", "qd-direct-reserve1", "qd-direct-plain0", "qd-direct-plain1", "qd-direct-cool0", "qd-direct-cool1", "qd-direct-retain0", "qd-direct-retain1", "qd-direct-cycle0", "qd-direct-cycle1", "qd-direct-observe0", "qd-direct-observe1", "qd-proactive-retry0", "qd-proactive-retry1", "qd-proactive-lock0", "qd-proactive-lock1", "qd-proactive-timed0", "qd-proactive-timed1", "qd-proactive-concurrent0", "qd-proactive-concurrent1"):
            from check_concurrent import verify_concurrent
            faults.extend(verify_concurrent(take, suite))
            continue
        if suite in ("qd-proactive-rolling0", "qd-proactive-rolling1"):
            from check_scope import verify_rolling
            verify_rolling(take, suite)
            continue
        if suite in ("qd-proactive-recreate0", "qd-proactive-recreate1", "qd-proactive-replace0",
                     "qd-proactive-replace1", "qd-proactive-rebind0", "qd-proactive-rebind1"):
            from check_scope import verify_recreate
            verify_recreate(take, suite)
            continue
        if suite in ("qd-proactive-survive0", "qd-proactive-survive1"):
            from check_scope import verify_survive
            verify_survive(take, suite)
            continue
        if suite in ("qd-proactive-offline0", "qd-proactive-offline1"):
            from check_scope import verify_offline
            verify_offline(take, suite)
            continue
        if suite in ("qd-direct-scope0", "qd-direct-scope1", "qd-direct-split0", "qd-direct-split1"):
            from check_scope import verify_direct
            verify_direct(take, suite)
            continue
        if suite in ("qd-proactive-scope0", "qd-proactive-scope1"):
            from check_scope import verify_scope
            verify_scope(take, suite)
            continue
        if suite.startswith("qd-proactive-"):
            from check_proactive import verify_proactive
            verify_proactive(take, suite)
            continue
        if suite.startswith("qd-"):
            from check_quota_guest import verify_guest
            verify_guest(take, suite)
            continue
        if suite.startswith("quota-"):
            from check_quota import verify_quota
            verify_quota(take, suite)
            continue
        if suite.startswith("mix-"):
            from check_mix import verify_mix
            verify_mix(take, suite)
            continue
        if suite in ("kswapd-repeat", "kswapd-pcp", "kswapd-pair", "kswapd-pair-fixed"):
            from check_repeat import verify_repeat
            verify_repeat(take, suite)
            continue
        if suite.startswith("kswapd"):
            if mode == "kswapd-limit":
                verify_cross(take, mode)
                continue

            def zone(prefix, keys):
                line = take(prefix)
                pairs = line.split()[1:]
                check([pair.partition("=")[0] for pair in pairs] == keys.split(), line)
                values = dict(pair.split("=") for pair in pairs)
                check(all(v.isascii() and v.isdigit() for v in values.values()), line)
                return {k: int(v) for k, v in values.items()}
            if mode == "kswapd-stall":
                check(take("PAUSED ") == "PAUSED after=2", mode)
            pre = zone("PRE ", "free min low high managed bg direct used")
            start = zone("ZONE ", "start min low high managed scale")
            end = zone("ZONE_END ", "free high stable")
            scale = 145 if mode in ("kswapd-daemon", "kswapd-stall", "kswapd-cross", "kswapd-wide", "kswapd-handoff") else 130
            check(start["scale"] == scale and start["managed"] == pre["managed"] > 0, start)
            check(start["min"] == pre["min"] > 0 and 0 < pre["used"] < 736 * 1024**2, pre)
            for sample, factor in ((pre, 10), (start, scale)):
                gap = max(sample["min"] // 4, sample["managed"] * factor // 10000)
                check(sample["low"] == sample["min"] + gap and
                      sample["high"] == sample["low"] + gap, sample)
            check(start["high"] - start["start"] < 8192, start)
            check(pre["direct"] == pre["bg"] == 0 and pre["free"] > pre["min"] + 1536, pre)
            check(start["min"] + 1536 < start["start"] < start["low"] < start["high"], start)
            check(end["stable"] == 1 and end["free"] >= end["high"] == start["high"], end)
            if mode == "kswapd-handoff":
                from check_bg_handoff import verify_bg_handoff
                verify_bg_handoff(take)
                continue
            if mode == "kswapd-cross":
                verify_cross(take, mode)
                continue
            if mode in ("kswapd-daemon", "kswapd-stall"):
                verify_background(take, mode)
                continue
            b = fields("PRESS")
            check(b["selected"] == (4096 if mode in ("kswapd", "kswapd-wide", "kswapd-expire") else 0), b)
            check(b["dropped"] == (4096 if mode == "kswapd-expire" else 0), b)
            check(b["selected"] == b["taken"] + b["queued"] + b["dropped"], b)
            check(b["kswapd"] == b["taken"] == b["isolated"] == b["pre"], b)
            if mode in ("kswapd", "kswapd-wide"):
                check(b["pre"] == b["steal"] >= 1024 and b["other"] == b["fallback_calls"] == 0, b)
            else:
                check(b["pre"] == 0 and (b["fallback_calls"] > 0) == (mode != "kswapd-native"), b)
            check(b["direct"] == b["direct_scan"] == b["oom"] == b["max_events"] == 0, b)
            check(b["bg"] >= b["scan"] >= b["steal"] == b["absent"] == b["other"] + b["pre"] > 0, b)
            check(b["data_ok"] == 1 and take("END ") == "END " + mode + " 0", b)
            continue
        if suite in ("bulk", "charge"):
            b = fields("PRESS")
            if suite == "charge":
                check(b["max_events"] > 0, b)
            check(b["selected"] == b["queued"] + b["taken"] == 1024, b)
            check(b["queued"] >= 0 and b["taken"] == b["isolated"] == b["direct"] == b["pre"], b)
            check(512 <= b["pre"] == b["scan"] == b["steal"] == b["absent"], b)
            check(all(b[k] == 0 for k in ("dropped", "other", "kswapd", "fallback_calls", "bg", "oom")), b)
            check(b["data_ok"] == 1 and take("END ") == "END " + mode + " 0", b)
            continue
        if suite == "controls":
            b = fields("PRESS")
            check(b["queued"] == b["kswapd"] == b["bg"] == b["oom"] == 0, b)
            check(b["direct"] == b["taken"] >= b["isolated"] >= b["pre"], b)
            check(b["scan"] >= b["steal"] == b["absent"] == b["other"] + b["pre"] > b["pre"], b)
            check(b["selected"] == (0 if mode == "bulk-late" else 1024), b)
            check(b["dropped"] == {"bulk-late": 2048, "bulk-expire": 1024}.get(mode, 0), b)
            check(b["taken"] == (0 if b["dropped"] else 1024), b)
            check(b["fallback_calls"] > 0 or mode == "bulk-late", b)
            if mode == "bulk-locked":
                check(b["isolated"] == b["matched"] == 0, b)
            elif mode == "bulk-stale":
                check(b["isolated"] < b["taken"] and b["matched"] == b["pre"] == 0, b)
            elif mode == "bulk-exhaust":
                check(b["pre"] == 1024, b)
            check(b["data_ok"] == 1 and take("END ") == "END " + mode + " 0", b)
            continue
        if suite == "pressure":
            b = fields("PRESS")
            want = 32 if mode == "staged" else 0
            check(b["queued"] == b["kswapd"] == b["bg"] == b["oom"] == 0, b)
            check(b["selected"] == b["taken"] + b["dropped"], b)
            check(b["dropped"] == (32 if mode == "expire" else 0), b)
            check(b["taken"] == b["isolated"] == b["pre"] == b["direct"] == want, b)
            check(b["scan"] >= b["steal"] == b["absent"] == b["other"] + want > want, b)
            check(b["fallback_calls"] == 0 if mode == "native" else b["fallback_calls"] > 0, b)
            check(b["data_ok"] == 1 and take("END ") == "END " + mode + " 0", b)
            continue
        daemon = fields("DAEMON") if mode != "off" else None
        b = fields("BATCH")
        n = b["rounds"]
        got = b["reclaimed"]
        check(b["age_picks"] == b["aged"] == b["cg_deacts"] == b["deacts"] == (128 if mode in ("age", "age-anon", "follow", "follow-zero", "follow-half") else 0), b)
        if suite == "mixed":
            quota = 32 if mode == "mix32" else 96
            check(b["file_steal"] == b["file_delta"] == b["absent"] == quota, b)
            check(b["anon_steal"] + quota == got and b["present"] + b["swap"] == 8192, b)
            check(b["swap"] == b["anon_steal"] + b["cached"] and b["cached"] >= 0, b)
        elif suite in ("file", "age", "follow"):
            check(b["file_steal"] == b["file_delta"] == b["absent"] == got and not b["anon_steal"], b)
            check(b["present"] + got == 8192 and b["swap"] == b["cached"] == 0, b)
        else:
            check(b["anon_steal"] == got and b["file_steal"] == 0, b)
            check(b["present"] + b["swap"] == (32768 if large else 8192), b)
            check(b["swap"] == got + b["cached"] and b["cached"] >= 0, b)
        check(b["target"] == (16384 if large else 128), b)
        check(b["data_ok"] == b["daemon_ok"] == 1 and b["bg"] == b["oom"] == 0, b)
        check(0 <= b["wait_ns"] <= 30000000 and 0 <= b["stalled"] <= n <= 1024, b)
        check(b["scan"] == b["picked"] >= b["isolated"] >= got == b["steal"] >= 0, b)
        check(b["received"] == b["consumed"] + b["rejected"], b)
        if daemon is not None:
            check(daemon == dict(requests=n, picks=b["picked"] + b["age_picks"], rejected=b["rejected"]), b)
        if suite == "follow":
            check(n == b["consumed"] == 2 and b["rejected"] == 1, b)
            check(b["picked"] == b["isolated"] == got, b)
            if mode in ("follow-zero", "follow-half"):
                check(b["err"] == -b["rc"] == 11 and got == (64 if mode == "follow-half" else 0), b)
            else:
                check(b["err"] == b["rc"] == 0 and got == 128, b)
        elif mode in ("off", "zero", "bad", "silent", "disconnect", "file-zero", "age-zero", "age-anon-zero"):
            check(b["err"] == -b["rc"] == 11 and b["swap"] == b["picked"] == 0, b)
            check(n == (mode != "off") and b["consumed"] == (mode in ("zero", "file-zero", "age-zero", "age-anon-zero")), b)
            check(b["rejected"] == (mode == "bad"), b)
            check((b["wait_ns"] == 0) == (mode == "off"), b)
            if mode in ("bad", "silent"):
                check(b["wait_ns"] >= 25000000, b)
        else:
            check(b["err"] == b["rc"] == 0 and got == b["target"], b)
            check(n == b["consumed"] > 0 and b["rejected"] == (n if mode == "duplicate" else 0), b)
        check(take("END ") == "END " + mode + " 0", mode)
    check(take("BATCH_COMPLETE ") == "BATCH_COMPLETE failed=0" and not list(records), path)
    if faults:
        raise ReadbackLoss(faults)
    print(path, len(cases), "cases passed")


if __name__ == "__main__":
    if len(sys.argv) != 3 or sys.argv[1] not in ("small", "large", "mix-anon", "mix-file", "mix-noswap", "quota-anon", "quota-file", "quota-off", "qd-file", "qd-anon", "qd-balanced", "qd-series-file", "qd-series-anon", "qd-series-balanced", "qd-series-plan-file", "qd-series-plan-anon", "qd-series-plan-balanced", "qd-series-plan-only", "qd-blocked", "qd-wide-guard", "qd-tri-guard", "qd-early-guard", "qd-budget-guard", "qd-quad-guard", "qd-tail-guard", "qd-burst-tail-full", "qd-burst-tail-half", "qd-burst-quad-full", "qd-burst-quad-half", "qd-burst-tri-trim", "qd-burst-tri-slim", "qd-burst-tri-early", "qd-long-tri-light", "qd-long-tail-half", "qd-restart", "qd-stall", "qd-expire", "qd-deep-guard", "qd-file-guard", "qd-bg-guard", "qd-proactive-guard", "qd-proactive-half", "qd-proactive-n0", "qd-proactive-n1", "qd-proactive-dual0", "qd-proactive-dual1", "qd-proactive-pair0", "qd-proactive-pair1", "qd-proactive-split0", "qd-proactive-split1", "qd-proactive-offline0", "qd-proactive-offline1", "qd-proactive-survive0", "qd-proactive-survive1", "qd-proactive-recreate0", "qd-proactive-recreate1", "qd-proactive-replace0", "qd-proactive-replace1", "qd-proactive-rebind0", "qd-proactive-rebind1", "qd-proactive-rolling0", "qd-proactive-rolling1", "qd-proactive-scope0", "qd-proactive-scope1", "qd-direct-scope0", "qd-direct-scope1", "qd-direct-split0", "qd-direct-split1", "qd-direct-concurrent0", "qd-direct-concurrent1", "qd-direct-lock0", "qd-direct-lock1", "qd-direct-audit0", "qd-direct-audit1", "qd-direct-touch0", "qd-direct-touch1", "qd-direct-stride0", "qd-direct-stride1", "qd-direct-bitmap0", "qd-direct-bitmap1", "qd-direct-both0", "qd-direct-both1", "qd-direct-charge0", "qd-direct-charge1", "qd-direct-mid0", "qd-direct-mid1", "qd-direct-load0", "qd-direct-load1", "qd-direct-long0", "qd-direct-long1", "qd-direct-retry0", "qd-direct-retry1", "qd-direct-fixed0", "qd-direct-fixed1", "qd-direct-ratio0", "qd-direct-ratio1", "qd-direct-adaptive0", "qd-direct-adaptive1", "qd-direct-shift0", "qd-direct-shift1", "qd-direct-burst0", "qd-direct-burst1", "qd-direct-volume0", "qd-direct-volume1", "qd-direct-autoscan0", "qd-direct-autoscan1", "qd-direct-autoage0", "qd-direct-autoage1", "qd-direct-mapped0", "qd-direct-mapped1", "qd-direct-flags0", "qd-direct-flags1", "qd-direct-anonmap0", "qd-direct-anonmap1", "qd-direct-region0", "qd-direct-region1", "qd-direct-protect0", "qd-direct-protect1", "qd-direct-history0", "qd-direct-history1", "qd-direct-fitmid0", "qd-direct-fitmid1", "qd-direct-fixedhigh0", "qd-direct-fixedhigh1", "qd-direct-fixedlow0", "qd-direct-fixedlow1", "qd-direct-fithigh0", "qd-direct-fithigh1", "qd-direct-fitlow0", "qd-direct-fitlow1", "qd-direct-tune0", "qd-direct-tune1", "qd-direct-inherit0", "qd-direct-inherit1", "qd-direct-initial0", "qd-direct-initial1", "qd-direct-resume0", "qd-direct-resume1", "qd-direct-restart0", "qd-direct-restart1", "qd-direct-rebind0", "qd-direct-rebind1", "qd-direct-survive0", "qd-direct-survive1", "qd-direct-nodes0", "qd-direct-nodes1", "qd-direct-native0", "qd-direct-native1", "qd-direct-override0", "qd-direct-override1", "qd-direct-stay0", "qd-direct-stay1", "qd-direct-rise0", "qd-direct-rise1", "qd-direct-ref0", "qd-direct-ref1", "qd-direct-tight0", "qd-direct-tight1", "qd-direct-extend0", "qd-direct-extend1", "qd-direct-second0", "qd-direct-second1", "qd-direct-renewal0", "qd-direct-renewal1", "qd-direct-spread0", "qd-direct-spread1", "qd-direct-four0", "qd-direct-four1", "qd-direct-normal0", "qd-direct-normal1", "qd-direct-choice0", "qd-direct-choice1", "qd-direct-cap0", "qd-direct-cap1", "qd-direct-watch0", "qd-direct-watch1", "qd-direct-during0", "qd-direct-during1", "qd-direct-dense0", "qd-direct-dense1", "qd-direct-pool0", "qd-direct-pool1", "qd-direct-return0", "qd-direct-return1", "qd-direct-revisit0", "qd-direct-revisit1", "qd-direct-window0", "qd-direct-window1", "qd-direct-readback0", "qd-direct-readback1", "qd-direct-rearm0", "qd-direct-rearm1", "qd-direct-flush0", "qd-direct-flush1", "qd-direct-renew0", "qd-direct-renew1", "qd-direct-epoch0", "qd-direct-epoch1", "qd-direct-single0", "qd-direct-single1", "qd-direct-lanes0", "qd-direct-lanes1", "qd-direct-meter0", "qd-direct-meter1", "qd-direct-noextra0", "qd-direct-noextra1", "qd-direct-miss0", "qd-direct-miss1", "qd-direct-delta0", "qd-direct-delta1", "qd-direct-allpte0", "qd-direct-allpte1", "qd-direct-sample0", "qd-direct-sample1", "qd-direct-tries0", "qd-direct-tries1", "qd-direct-reserve0", "qd-direct-reserve1", "qd-direct-plain0", "qd-direct-plain1", "qd-direct-cool0", "qd-direct-cool1", "qd-direct-retain0", "qd-direct-retain1", "qd-direct-cycle0", "qd-direct-cycle1", "qd-direct-observe0", "qd-direct-observe1", "qd-proactive-retry0", "qd-proactive-retry1", "qd-proactive-lock0", "qd-proactive-lock1", "qd-proactive-timed0", "qd-proactive-timed1", "qd-proactive-concurrent0", "qd-proactive-concurrent1", "qd-peer-guard", "qd-burst-tri-light", "qd-burst-tri-full", "qd-burst-tri-half", "qd-burst-wide-file", "qd-burst-wide-anon", "qd-burst-wide-balanced", "qd-burst-plan-file", "qd-burst-plan-anon", "qd-burst-plan-balanced", "qd-burst-plan-only", "file", "age", "age-anon", "follow", "mixed", "pressure", "bulk", "charge", "kswapd", "kswapd-handoff", "kswapd-tail-half", "kswapd-bg-wide", "kswapd-bg-deep", "kswapd-bg-stop", "kswapd-bg-reserve", "kswapd-bg-alt", "kswapd-bg-compact", "kswapd-bg-continue", "kswapd-bg-trim", "kswapd-bg-file", "kswapd-bg-pairguard", "kswapd-bg-reuseguard", "kswapd-bg-orderguard", "kswapd-bg-mapguard", "kswapd-bg-log", "kswapd-bg-reuse", "kswapd-bg-reuse-zero", "kswapd-bg-reuse-new", "kswapd-bg-order-cache", "kswapd-bg-order-write", "kswapd-bg-watch-write", "kswapd-bg-watch-split", "kswapd-bg-keep-low", "kswapd-bg-keep-low-one", "kswapd-bg-probe-low", "kswapd-bg-lfu", "kswapd-bg-lfu-two-mirror", "kswapd-bg-lru-two-mirror", "kswapd-bg-lfu-two-pair", "kswapd-bg-lru-two-pair", "kswapd-bg-lfu-two-time", "kswapd-bg-lru-two-time", "kswapd-bg-lfu-two-auto", "kswapd-bg-lru-two-auto", "kswapd-bg-lfu-two-warm", "kswapd-bg-lru-two-warm", "kswapd-bg-lfu-two", "kswapd-bg-lru-two", "kswapd-bg-historyguard", "kswapd-bg-lfu-live", "kswapd-bg-lru-live", "kswapd-bg-lfu-flip", "kswapd-bg-lru-flip", "kswapd-bg-lru", "kswapd-bg-probe-high", "kswapd-bg-keep-high-one", "kswapd-bg-keep-high", "kswapd-bg-watch-cache", "kswapd-bg-reuse-expire", "kswapd-bg-reuse-remap", "kswapd-bg-reuse-audit", "kswapd-bg-reuse-audit-map", "kswapd-bg-long", "kswapd-bg-pair", "kswapd-bg-span", "kswapd-bg-span-first", "kswapd-bg-span-last", "kswapd-bg-endguard", "kswapd-bg-offsetguard", "kswapd-bg-span-half", "kswapd-bg-span-cap", "kswapd-bg-trim-guard", "kswapd-bg-refresh", "kswapd-direct-guard", "kswapd-native", "kswapd-empty", "kswapd-expire", "kswapd-wide", "kswapd-cross", "kswapd-limit", "kswapd-daemon", "kswapd-stall", "kswapd-repeat", "kswapd-pcp", "kswapd-pair", "kswapd-pair-fixed", "controls", "hot-expire", "hot-fault", "hot-paired", "hot-chain", "hot-half", "hot-zero", "hot-daemon", "hot-policy", "hot-native", "hot-empty", "hot-even", "hot-odd", "swap-pipe", "swap-cascade", "swap-hot", "swap-warm", "swap-recycle", "swap-native", "swap-policy", "swap-drain", "stream", "stream-stall", "hint", "busy", "handoff", "service", "policyd", "policyd-random", "policyd-even", "policyd-odd", "policyd-dual-even", "policyd-dual-odd", "policyd-live-even", "policyd-live-odd", "policyd-watch-even", "policyd-watch-odd", "policyd-timer-even", "policyd-timer-odd", "policyd-rush-even", "policyd-rush-odd", "policyd-wake-even", "policyd-wake-odd", "policyd-lead-even", "policyd-lead-odd", "policyd-ahead-even", "policyd-ahead-odd", "policyd-cycle-even", "policyd-cycle-odd"):
        sys.exit("usage: check_batch_run.py small|large|mix-anon|mix-file|mix-noswap|quota-anon|quota-file|quota-off|qd-file|qd-anon|qd-balanced|qd-series-file|qd-series-anon|qd-series-balanced|qd-series-plan-file|qd-series-plan-anon|qd-series-plan-balanced|qd-series-plan-only|qd-blocked|qd-wide-guard|qd-tri-guard|qd-early-guard|qd-budget-guard|qd-quad-guard|qd-tail-guard|qd-burst-tail-full|qd-burst-tail-half|qd-burst-quad-full|qd-burst-quad-half|qd-burst-tri-trim|qd-burst-tri-slim|qd-burst-tri-early|qd-long-tri-light|qd-long-tail-half|qd-restart|qd-stall|qd-expire|qd-deep-guard|qd-file-guard|qd-bg-guard|qd-proactive-guard|qd-proactive-half|qd-proactive-n0|qd-proactive-n1|qd-proactive-dual0|qd-proactive-dual1|qd-proactive-pair0|qd-proactive-pair1|qd-proactive-split0|qd-proactive-split1|qd-proactive-offline0|qd-proactive-offline1|qd-proactive-survive0|qd-proactive-survive1|qd-proactive-recreate0|qd-proactive-recreate1|qd-proactive-replace0|qd-proactive-replace1|qd-proactive-rebind0|qd-proactive-rebind1|qd-proactive-rolling0|qd-proactive-rolling1|qd-proactive-scope0|qd-proactive-scope1|qd-direct-scope0|qd-direct-scope1|qd-direct-split0|qd-direct-split1|qd-direct-concurrent0|qd-direct-concurrent1|qd-direct-lock0|qd-direct-lock1|qd-direct-audit0|qd-direct-audit1|qd-direct-touch0|qd-direct-touch1|qd-direct-stride0|qd-direct-stride1|qd-direct-bitmap0|qd-direct-bitmap1|qd-direct-both0|qd-direct-both1|qd-direct-charge0|qd-direct-charge1|qd-direct-mid0|qd-direct-mid1|qd-direct-load0|qd-direct-load1|qd-direct-long0|qd-direct-long1|qd-direct-retry0|qd-direct-retry1|qd-direct-fixed0|qd-direct-fixed1|qd-direct-ratio0|qd-direct-ratio1|qd-direct-adaptive0|qd-direct-adaptive1|qd-direct-shift0|qd-direct-shift1|qd-direct-burst0|qd-direct-burst1|qd-direct-volume0|qd-direct-volume1|qd-direct-autoscan0|qd-direct-autoscan1|qd-direct-autoage0|qd-direct-autoage1|qd-direct-mapped0|qd-direct-mapped1|qd-direct-flags0|qd-direct-flags1|qd-direct-anonmap0|qd-direct-anonmap1|qd-direct-region0|qd-direct-region1|qd-direct-protect0|qd-direct-protect1|qd-direct-history0|qd-direct-history1|qd-direct-fitmid0|qd-direct-fitmid1|qd-direct-fixedhigh0|qd-direct-fixedhigh1|qd-direct-fixedlow0|qd-direct-fixedlow1|qd-direct-fithigh0|qd-direct-fithigh1|qd-direct-fitlow0|qd-direct-fitlow1|qd-direct-tune0|qd-direct-tune1|qd-direct-inherit0|qd-direct-inherit1|qd-direct-initial0|qd-direct-initial1|qd-direct-resume0|qd-direct-resume1|qd-direct-restart0|qd-direct-restart1|qd-direct-rebind0|qd-direct-rebind1|qd-direct-survive0|qd-direct-survive1|qd-direct-nodes0|qd-direct-nodes1|qd-direct-native0|qd-direct-native1|qd-direct-override0|qd-direct-override1|qd-direct-stay0|qd-direct-stay1|qd-direct-rise0|qd-direct-rise1|qd-direct-ref0|qd-direct-ref1|qd-direct-tight0|qd-direct-tight1|qd-direct-extend0|qd-direct-extend1|qd-direct-second0|qd-direct-second1|qd-direct-renewal0|qd-direct-renewal1|qd-direct-spread0|qd-direct-spread1|qd-direct-four0|qd-direct-four1|qd-direct-normal0|qd-direct-normal1|qd-direct-choice0|qd-direct-choice1|qd-direct-cap0|qd-direct-cap1|qd-direct-watch0|qd-direct-watch1|qd-direct-during0|qd-direct-during1|qd-direct-dense0|qd-direct-dense1|qd-direct-pool0|qd-direct-pool1|qd-direct-return0|qd-direct-return1|qd-direct-revisit0|qd-direct-revisit1|qd-direct-window0|qd-direct-window1|qd-direct-readback0|qd-direct-readback1|qd-direct-rearm0|qd-direct-rearm1|qd-direct-flush0|qd-direct-flush1|qd-direct-renew0|qd-direct-renew1|qd-direct-epoch0|qd-direct-epoch1|qd-direct-single0|qd-direct-single1|qd-direct-lanes0|qd-direct-lanes1|qd-direct-meter0|qd-direct-meter1|qd-direct-noextra0|qd-direct-noextra1|qd-direct-miss0|qd-direct-miss1|qd-direct-delta0|qd-direct-delta1|qd-direct-allpte0|qd-direct-allpte1|qd-direct-sample0|qd-direct-sample1|qd-direct-tries0|qd-direct-tries1|qd-direct-reserve0|qd-direct-reserve1|qd-direct-plain0|qd-direct-plain1|qd-direct-cool0|qd-direct-cool1|qd-direct-retain0|qd-direct-retain1|qd-direct-cycle0|qd-direct-cycle1|qd-direct-observe0|qd-direct-observe1|qd-proactive-retry0|qd-proactive-retry1|qd-proactive-lock0|qd-proactive-lock1|qd-proactive-timed0|qd-proactive-timed1|qd-proactive-concurrent0|qd-proactive-concurrent1|qd-peer-guard|qd-burst-tri-light|qd-burst-tri-full|qd-burst-tri-half|qd-burst-wide-file|qd-burst-wide-anon|qd-burst-wide-balanced|qd-burst-plan-file|qd-burst-plan-anon|qd-burst-plan-balanced|qd-burst-plan-only|file|age|age-anon|follow|mixed|pressure|bulk|charge|kswapd[-handoff|-tail-half|-bg-wide|-bg-deep|-bg-stop|-bg-reserve|-bg-alt|-direct-guard|-native|-empty|-expire|-daemon|-stall|-wide|-cross|-limit|-repeat|-pcp|-pair|-pair-fixed]|controls|hot-{expire,fault,paired,chain,half,zero,daemon,policy,native,empty,even,odd}|swap-{pipe,cascade,hot,warm,native,policy,drain,recycle}|stream[-stall]|hint|busy|handoff|service|policyd[-random] serial.raw")
    verify(Path(sys.argv[2]), sys.argv[1])
