# SPDX-License-Identifier: GPL-2.0
"""Verify one anonymous request, its direct return and a later daemon DRAIN."""
import re

from check_access import MASK, require
from check_access_path import PREFIX
from check_charge_decision import ARM, BRANCH, CHARGE, CLAIM, DIRECT, FULL, LIMIT, _stack


def verify_trace(dump, mode, cold, cgid):
    require(mode in ("single", "idle", "late", "both"), "invalid swap mode")
    return _replay(dump, mode, cold, cgid, 0)


def verify_pair_trace(dump, mode, cold, cgid):
    sizes = dict(base=0, full=32, half=16, touch=32, idlefile=32, rescue=32, dual=32)
    require(mode in sizes, "invalid paired mode")
    return _replay(dump, mode, cold, cgid, sizes[mode])


def _replay(dump, mode, cold, cgid, files):
    require(type(cold) is int and cold in (0, 1)
            and type(cgid) is int and 1 < cgid <= MASK, "invalid swap setup")
    commands = [i for i, row in enumerate(dump) if row.startswith("Kernel command line:")]
    events = [i for i, row in enumerate(dump) if re.search(r"UP_(?:PATH|CHARGE|CHOICE|DECISION)", row)
              and not row.startswith("UP_PATH_BOOT ")]
    require(len(commands) == 1 and events and commands[0] < events[0], "missing swap diagnostics")
    for flag in ("upager_reclaim_trace", "upager_charge_trace"):
        require([x for x in dump[commands[0]].split() if x.partition("=")[0] == flag]
                == [flag + "=1"], "missing or duplicate trace flag")
    _stack(dump[:events[0]])
    events.append(len(dump))
    cursor = 0

    def take(pattern, frames=(), tid=0):
        nonlocal cursor
        require(cursor + 1 < len(events), "truncated swap trace")
        a, b = events[cursor:cursor+2]
        cursor += 1
        match = re.fullmatch(pattern, dump[a])
        require(match, f"unexpected swap trace event {cursor}")
        _stack(dump[a+1:b], frames, tid, worker="swap-choice")
        return match

    take(PREFIX + f"enabled=1 limit={LIMIT}")
    ring = "vmscan: UP_CHARGE ring sample="
    daemon = take(ring + rf"1 tid=([1-9]\d*) cgid={cgid} op=115 seq=1 rc=0")[1]

    def ioctl(n, op, seq):
        take(ring + f"{n} tid={daemon} cgid={cgid} op={op} seq={seq} rc=0")

    for i in range(2, 5):
        ioctl(i, 115, i)
    op = 136 if files else 120 if mode == "single" else 135
    take(PREFIX + f"fn=ub_ring_ioctl sample=1 route=arm op={op} posted={2 if files else 1} rc=0",
         ARM, daemon)
    ioctl(5, op, 4)
    worker = take(rf"UP_CHOICE mode={mode} cold={cold} cgid={cgid} tid=([1-9]\d*)")[1]
    require(daemon != worker and max(int(daemon), int(worker)) < 1 << 31, "swap participants")
    if mode != "single":
        base = cold * 128
        take(f"vmscan: UP_CHARGE spare seq=4 index=0 primary={base+101} spare={base} "
             f"used={int(mode != 'idle')}", CLAIM, worker)

    count = 31 if mode in ("single", "both") else 32
    sent = (1 << count) - 1
    reclaim = PREFIX + "fn=ub_ring_reclaim sample="
    direct = PREFIX + "fn=shrink_lruvec sample="
    take(reclaim + "1 route=claim bg=0 anon=1 seq=4 index=0 run=0 count=32 rc=0 "
         f"scanned={count} isolated={sent:08x} recent={FULL ^ sent:08x} sent={sent:08x} "
         "freed=00000000 budget=0", CLAIM, worker)
    freed = files - int(mode in ("touch", "dual"))
    if files:
        mask = (1 << freed) - 1
        recent = (1 << files) - 1 - mask
        take(reclaim + f"1 route=pair seq=4 need=32 anon_freed=0 offered={files} prefix={files} rc=0",
             CLAIM, worker)
        if mode in ("idlefile", "rescue", "dual"):
            page = 8192 + 128 * cold
            take(f"vmscan: UP_CHARGE spare seq=4 index=0 primary={page+112} spare={page+1} "
                 f"used={int(mode != 'idlefile')}")
        take(reclaim + f"2 route=claim bg=0 anon=0 seq=4 index=0 run=0 count={files} rc=0 "
             f"scanned={freed} isolated={mask:08x} recent={recent:08x} sent=00000000 "
             f"freed={mask:08x} budget=0")
    take(direct + f"1 route=direct prior=0 goal=32 freed={freed} satisfied={int(freed == 32)}",
         DIRECT, worker)
    misses, prior = 0, freed
    while cursor + 1 < len(events) and dump[events[cursor]].startswith(reclaim):
        misses += 1
        require(misses + 1 < LIMIT, "saturated direct trace")
        take(reclaim + f"{misses} route=miss gate=empty take=0", CLAIM if misses == 1 else (), worker)
        progress = int(take(direct + rf"{misses+1} route=direct prior=(0|[1-9]\d*) "
                            "goal=32 freed=0 satisfied=0")[1])
        require(prior <= progress < 32, "invalid direct progress")
        prior = progress

    returned = int(take(PREFIX + "fn=try_to_free_mem_cgroup_pages sample=1 route=charge "
                        r"request=1 goal=32 returned=([1-9]\d*)", CHARGE, worker)[1])
    owner = f"tid={worker} cgid={cgid}"
    stolen = returned - freed
    scan = int(take(rf"vmscan: UP_CHARGE inactive sample=1 {owner} scan=(0|[1-9]\d*) "
                    f"steal={stolen} reclaimed={returned} returned={returned}")[1])
    require(prior <= returned <= MASK and 0 <= stolen <= scan <= MASK, "invalid native progress")
    if freed == 32:
        require(not (misses or scan or stolen), "native reclaim after satisfied charge")
    else:
        require(stolen, "missing native progress")
    margin = int(take(f"UP_CHARGE branch sample=1 prev=0 {owner} pages=1 returned={returned} "
                      r"margin=([1-9]\d*) action=margin", BRANCH, worker)[1])
    take(f"UP_CHARGE end sample=1 {owner} result=(stock|charged)")
    take(PREFIX + f"fn=ub_ring_enter sample=1 route=drain seq=4 count={count} rc=0 "
         f"isolated={sent:08x} freed={sent:08x}", ARM, daemon)
    ioctl(6, 122, 4)
    require(margin <= MASK and cursor + 1 == len(events), "overflow or extra swap diagnostics")
    return scan, stolen, returned
