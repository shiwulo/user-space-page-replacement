"""Replay ordered direct file tickets against independent residency snapshots."""
import re

from check_repeat import check


def verify_direct(take, mode):
    waves = {}
    missing = {}
    timed = mode.startswith(("watch-", "timer-"))
    cycle = mode.startswith("cycle-")
    phases = 12 if cycle else 3
    ahead = cycle or mode.startswith("ahead-")
    lead = ahead or mode.startswith("lead-")
    wake = lead or mode.startswith("wake-")
    rush = wake or mode.startswith("rush-")
    rotate = rush or timed or mode.startswith("live-")
    dual = rotate or mode.startswith("dual-")
    expected = {}
    observed = {}
    traced = dual or mode in ("even", "odd")
    stripe = int(mode.endswith("odd"))
    for i in range(phases):
        if timed and i:
            line = take("COLD ")
            update = re.fullmatch(rf"COLD update={i} generation=(\d+) duration_ns=([1-9]\d*)(?: sync_ns=([1-9]\d*))?", line)
            check(update, line)
            print("update", i, int(update[2]), "ns", "sync", update[3] or "included")
        if rush and i:
            line = take("COLD ")
            extra = r" lead_ns=[1-9]\d*" if lead else ""
            check(re.fullmatch(rf"COLD pressure={i} elapsed_ns=[1-9]\d*" + extra, line), line)
        lost = set()
        if traced:
            for start in range(0, 8192, 512):
                line = take("COLD ")
                m = re.fullmatch(rf"COLD phase={i} start={start} absent=([01]{{512}})", line)
                check(m, line)
                lost.update(start+j for j, bit in enumerate(m[1]) if bit == "1")
        line = take("WAVE ")
        m = re.fullmatch(rf"WAVE phase={i} generation=(\d+) absent=(\d+)", line)
        check(m, line)
        gen, absent = map(int, m.groups())
        if rush:
            check(gen == (0 if i else 2) and 512 <= absent <= 1024 and len(lost) == absent, line)
            waves[i] = absent
            missing[i] = lost
            continue
        check(gen >= max(waves, default=0 if dual else 1) + (2 if dual else 1) and 512 <= absent <= 1024, line)
        if timed and i:
            check(int(update[1]) == gen, line)
        waves[gen] = absent
        if traced:
            expected[gen] = (stripe + i) % 2 if rotate else stripe
            check(len(lost) == absent and all(index % 4 != expected[gen] for index in lost), line)
            missing[gen] = lost
    seq = total = 0
    gen = 0
    pending = {}
    pairs = set()
    consumed = {}
    capacity = {}
    records = ("STAGED ", "STOP ") + (("COLD ",) if traced else ()) + (("RETIRED ",) if dual else ())
    while True:
        line = take(records)
        if wake and line.startswith("COLD pulses="):
            match = re.fullmatch(rf"COLD pulses={phases-1} wakes=([1-9]\d*)", line)
            check(match and int(match[1]) < phases, line)
            print(line)
            line = take("STOP ")
            break
        if line.startswith("STOP "):
            check(not wake, line)
            break
        if dual and line.startswith("RETIRED "):
            check(pending, line)
            retired = min(pending)
            ids = pending.pop(retired)
            m = re.fullmatch(rf"RETIRED generation={retired} taken=(\d+) isolated=(\d+) "
                             r"reclaimed=(\d+) unused=(\d+) expired=0 fallback=0", line)
            check(m, line)
            n, isolated, reclaimed, unused = map(int, m.groups())
            check(n == isolated == reclaimed and n + unused == len(ids), line)
            consumed[retired] = ids[:n]
            capacity[retired] = len(ids)
            total += n
            continue
        ids = []
        ticket = None
        active = stripe
        if rotate:
            match = re.fullmatch(r"COLD seq=(\d+) bitmap=([0-9a-f]{2048})", line)
            check(match and match[2] in ("11"*1024, "22"*1024), line)
            ticket = int(match[1])
            active = int(match[2].startswith("22"))
            observed[gen+1] = active
            line = take("COLD ")
        while line.startswith("COLD "):
            match = re.fullmatch(rf"COLD seq=(\d+) start={len(ids)} ids=([0-9]+(?:,[0-9]+){{0,31}})", line)
            check(match and len(ids) < 1024 and len(ids) % 32 == 0, line)
            check(ticket is None or ticket == int(match[1]), line)
            ticket = int(match[1])
            ids.extend(map(int, match[2].split(",")))
            line = take(("COLD ", "STAGED "))
        gen += 1
        m = re.fullmatch(rf"STAGED generation={gen} seq=(\d+) selected=(\d+)", line)
        check(m, line)
        nxt, selected = map(int, m.groups())
        check(nxt >= seq + 4 and 0 < selected <= 1024, line)
        seq = nxt
        n = waves.get(gen, 0)
        check(dual or not n or selected == 1024, line)
        if traced:
            check(ticket == nxt and len(ids) == len(set(ids)) == selected, line)
            check(all(index < 8192 and index % 4 != active for index in ids), line)
            if dual:
                check(len(pending) < 2 and all(set(ids).isdisjoint(prev) for prev in pending.values()), line)
                if pending:
                    check(min(pending) == gen - 1, line)
                    pairs.add(gen)
                pending[gen] = ids
                continue
            check(set(ids[:n]) == missing.get(gen, set()), (gen, n, "direct FIFO"))
        total += n
        result = take("RETIRED ")
        check(result == f"RETIRED generation={gen} taken={n} isolated={n} reclaimed={n} "
              f"unused={selected-n} expired=0 fallback=0", result)
    if rush:
        check(not pending and 2 in pairs and observed[1] == observed[2] == stripe, mode)
        # Every taken page must have been reclaimed and the cgroup totals
        # must close. Split the resulting FIFO at the mincore boundaries.
        fifo = [(index, observed[k]) for k in sorted(consumed) for index in consumed[k]]
        for phase, lost in missing.items():
            active = (stripe + phase) % 2
            part, fifo = fifo[:len(lost)], fifo[len(lost):]
            check({index for index, _ in part} == lost, phase)
            stale = sum(bitmap != active for _, bitmap in part)
            hot = sum(index % 4 == active for index in lost)
            check(hot <= stale and (phase or not stale), phase)
            if ahead:
                check(not stale and not hot, (phase, stale, hot))
            print("immediate", phase, "total", len(lost), "old selection", stale, "hot lost", hot)
        check(not fifo, "unmatched pages")
    elif dual:
        check(not pending and missing.keys() <= pairs, "missing pair or unretired tickets")
        for end, lost in missing.items():
            first, second = consumed[end-1], consumed[end]
            if rotate:
                check(observed[end-1] == observed[end] == expected[end], end)
                check(any(index % 4 == 1 - expected[end] for index in lost), end)
            check(len(first) + len(second) == len(lost) and set(first + second) == lost, end)
            check(first and (not second or len(first) == capacity[end-1]), end)
            print("direct", end, len(first), len(second))
    check(gen >= max(waves) and total == sum(waves.values()), waves)
    check(line == f"STOP generations={gen} taken={total} reclaimed={total} error=0", line)
    check(take("POLICY ") == f"POLICY scan={total} steal={total} bg=0 data_ok=1 oom=0", total)
    check(take("END ") == f"END {mode} 0", mode)
