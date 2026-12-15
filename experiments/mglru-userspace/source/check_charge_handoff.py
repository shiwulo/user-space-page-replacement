# SPDX-License-Identifier: GPL-2.0
"""Join one live ARM, a non-destructive probe, and one memory.max charge."""
import re

from check_access import MASK, SLOT, csv, draw, require
from check_access_path import PREFIX
from check_charge_decision import ARM, BRANCH, CHARGE, CLAIM, DIRECT, FULL, LIMIT, _stack


def nominations(lines, mode, cold, seed):
    """Replay both draws, then settle only the ticket the kernel could have used."""
    require(mode in ("replace", "race", "hot") and type(cold) is int and cold in (0, 1)
            and type(seed) is int and 0 <= seed <= FULL, "invalid handoff fixture")
    first = SLOT + cold * 128
    original = draw(range(first, first + 128), seed, 32)
    pool = 0 if mode == "hot" else 64
    proposed = draw(range(first + 64, first + 128), seed + 1, 32) if pool else []
    expected = []
    output = ["READY status=ok window=4 ring_fd=3 interval_ms=250 hold_ms=3000 "
              "swappiness=0 batch=32 slots=16384 replace_ms=500"]
    for epoch in range(1, 4):
        young = 256 if epoch == 1 else 128
        expected.append(f"ACCESS_SAMPLE source=pte epoch={epoch} young={young} unknown=0 "
                        f"fresh={256 if epoch == 1 else 0} available={256-young} "
                        "missed=0 gap=0 overflows=0 refaults=0")
        selection = f"32 slots={csv(original)} upm=ok" if epoch == 3 else "0 slots=- upm=warmup"
        output.append(f"SAMPLE status=ok errno=0 sample={epoch} epoch={epoch} nid=0 "
                      f"full={int(epoch == 1)} anon_pages=0 file_pages=256 anon_present=0 "
                      f"file_present=256 young={young} invalidated=0 tracked=256 gap=0 aged=0 "
                      f"max_seq=3 min_anon=0 min_file=0 nr_gens=4 picks={selection}")
    expected.append(f"ACCESS_TIE source=pte epoch=3 seed={seed} type=1 generation=0 "
                    "scanned=128 tie=128 drawn=32 nominated=32 budget=32")
    expected.extend(output)
    expected.append(f"ARMED status=ok errno=0 epoch=3 count=32 slots={csv(original)} hold_ms=3000")
    require(len(lines) == len(expected) + 3 and lines[:-3] == expected, "unexpected ARM or samples")
    adopted = mode == "replace"
    change = re.fullmatch(f"HANDOFF seq=3 cold={pool} pool={pool} seed={seed + 1} "
                          f"rc=(0|-2|-16|-61) adopted={int(adopted)} slots={csv(proposed) or '-'}",
                          lines[-3])
    require(change, "PEEK or replacement draw mismatch")
    rc = int(change[1])
    require(rc in {"replace": (0,), "race": (-2, -16), "hot": (-61,)}[mode], "invalid handoff result")
    slots = proposed if adopted else original
    # DONE bits are indexed by position within the accepted list. mincore is
    # indexed by logical file offset, including the choice of cold half.
    recent = sum(1 << i for i, slot in enumerate(slots) if slot < first + 128 - pool)
    freed = FULL ^ recent
    user = sum(1 << (slot - SLOT) for i, slot in enumerate(slots) if freed & (1 << i))
    count = freed.bit_count()
    require(mode != "race" or 0 < count < 32, "race did not exercise partial fallback")
    require(lines[-2] == f"DONE status=ok code=0 epoch=3 count=32 slots={csv(slots)} "
            f"isolated=0x{freed:08x} pageout=0x00000000 reclaimed=0x{freed:08x} "
            f"recent=0x{recent:08x} confirmed={count} rejected={32-count} reason=charge",
            "wrong completion or ticket")
    require(re.fullmatch(rf"EXIT status=ok reason=max_dones samples=3 armed=1 dones=1 canceled=0 "
                         rf"confirmed={count} rejected={32-count} resets=0 resyncs=0 empty_wakeups=\d+",
                         lines[-1]), "unsettled handoff")
    return recent, freed, user, rc


def verify_case(lines, dump, mode, cold, seed, cgid, scan, steal):
    """Check the daemon and the kernel records from one already matched boot."""
    recent, freed, user, rc = nominations(lines, mode, cold, seed)
    count = freed.bit_count()
    require(all(type(n) is int and 0 < n <= MASK for n in (cgid, scan, steal))
            and scan >= steal >= 32, "invalid direct charge counters")
    native_scan, native_steal = scan - count, steal - count
    require((native_scan == native_steal == 0) if mode == "replace" else native_steal > 0,
            "unexpected native fallback")
    commands = [i for i, row in enumerate(dump) if row.startswith("Kernel command line:")]
    events = [i for i, row in enumerate(dump) if re.search(r"UP_(?:PATH|CHARGE|DECISION)", row)
              and not row.startswith("UP_PATH_BOOT ")]
    require(len(commands) == 1 and events and commands[0] < events[0], "missing charge diagnostics")
    for flag in ("upager_reclaim_trace", "upager_charge_trace"):
        require([x for x in dump[commands[0]].split() if x.partition("=")[0] == flag]
                == [flag + "=1"], "missing or duplicate trace flag")
    _stack(dump[:events[0]])
    events.append(len(dump))
    cursor = 0

    def take(pattern, frames=(), tid=0):
        nonlocal cursor
        require(cursor + 1 < len(events), "truncated handoff")
        a, b = events[cursor:cursor + 2]
        cursor += 1
        match = re.fullmatch(pattern, dump[a])
        require(match, f"unexpected handoff event {cursor}")
        _stack(dump[a + 1:b], frames, tid)
        return match

    take(PREFIX + f"enabled=1 limit={LIMIT}")
    ring = "vmscan: UP_CHARGE ring sample="
    daemon = take(ring + rf"1 tid=([1-9]\d*) cgid={cgid} op=115 seq=1 rc=0")[1]
    subject = f"tid={daemon} cgid={cgid}"
    for i in (2, 3):
        take(ring + f"{i} {subject} op=115 seq={i} rc=0")
    take(PREFIX + "fn=ub_ring_ioctl sample=1 route=arm op=118 posted=1 rc=0", ARM, daemon)
    take(ring + f"4 {subject} op=118 seq=3 rc=0")
    worker = take(rf"UP_DECISION mode={mode} cold={cold} cgid={cgid} tid=([1-9]\d*)")[1]
    require(worker != daemon and max(int(worker), int(daemon)) < 1 << 31, "invalid charge participants")
    take(ring + f"5 {subject} op=128 seq=3 rc=0")
    replacement = ring + f"6 {subject} op=129 seq=3 rc={rc}"
    if mode == "replace":
        take(replacement)
    if mode == "race":
        # REPLACE runs on the daemon while the worker owns the old ticket.
        # EBUSY requires a running job. ENOENT follows publication of DONE,
        # which in turn follows the entire claim stack. Neither may cancel.
        races = [i for i in events[cursor:-1] if dump[i] == replacement]
        require(len(races) == 1, "missing or repeated failed replacement")
        race = races[0]
        events.remove(race)

    claim = events[cursor]
    reclaim = PREFIX + "fn=ub_ring_reclaim sample="
    direct = PREFIX + "fn=shrink_lruvec sample="
    take(reclaim + f"1 route=claim bg=0 anon=0 seq=3 index=0 run=0 count=32 rc=0 "
         f"scanned={count} isolated={freed:08x} recent={recent:08x} sent=00000000 "
         f"freed={freed:08x} budget=0", CLAIM, worker)
    if mode == "race":
        if rc == -2:
            require(any(row.strip() == "</TASK>" for row in dump[claim + 1:race]),
                    "ENOENT before old claim completed")
        else:
            require(race < events[cursor], "EBUSY after old job completion")
    take(direct + f"1 route=direct prior=0 goal=32 freed={count} satisfied={int(count == 32)}",
         DIRECT, worker)
    misses, prior = 0, count
    while cursor + 1 < len(events) and dump[events[cursor]].startswith(reclaim):
        misses += 1
        require(misses + 1 < LIMIT and count < 32, "extra or saturated fallback")
        take(reclaim + f"{misses} route=miss gate=empty take=0", CLAIM if misses == 1 else (),
             worker)
        now = int(take(direct + rf"{misses+1} route=direct prior=(0|[1-9]\d*) goal=32 freed=0 "
                       "satisfied=0")[1])
        require(prior <= now < 32, "invalid prior progress")
        prior = now
    require(misses or count == 32, "missing fallback")
    take(PREFIX + f"fn=try_to_free_mem_cgroup_pages sample=1 route=charge request=1 "
         f"goal=32 returned={steal}", CHARGE, worker)
    owner = f"tid={worker} cgid={cgid}"
    take(f"vmscan: UP_CHARGE inactive sample=1 {owner} scan={native_scan} steal={native_steal} "
         f"reclaimed={steal} returned={steal}")
    margin = int(take(f"UP_CHARGE branch sample=1 prev=0 {owner} pages=1 returned={steal} "
                      r"margin=([1-9]\d*) action=margin", BRANCH, worker)[1])
    outcome = take(f"UP_CHARGE end sample=1 {owner} result=(stock|charged)")[1]
    require(margin <= MASK and cursor + 1 == len(events), "overflow or extra handoff diagnostics")
    return dict(misses=misses, outcome=outcome, native_scan=native_scan,
                native_steal=native_steal, margin=margin, handoff_rc=rc), user


def handoff_matrix(cases):
    """Use the same fixture throughout. Only race has the delayed PEEK wrapper."""
    require(len(cases) in (6, 8), "expected six or eight handoff runs")
    names, common, boots, seeds, masks = zip(*cases)
    order = tuple("regular-" + mode + side for side in ("0", "1")
                  for mode in ("replace", "race", "hot"))
    extras = len(cases) == 8
    require(names == order + (("regular-replace0",) * 2 if extras else ()), "handoff order")
    require(len(set(boots)) == len(cases) and all(len(build) == 6 for build in common)
            and len({build[:4] + build[5:] for build in common}) == 1, "boot or fixture mismatch")
    for i, build in enumerate(common):
        require(build[4] == common[1 if i in (1, 4) else 0][4], "mismatched handoff daemon")
    require(common[1][4] != common[0][4], "missing race wrapper")
    require(len(set(seeds[:7])) == 1 and masks[0] << 128 == masks[3], "handoff seed or reversal")
    if extras:
        require(seeds[0] != seeds[7] and masks[0] == masks[6] != masks[7], "repeat or reseed")
    print(f"handoff=verified paired_boots=6 repeat={int(extras)} reseed={int(extras)}")
