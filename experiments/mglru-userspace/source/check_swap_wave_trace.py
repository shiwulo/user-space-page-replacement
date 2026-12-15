# SPDX-License-Identifier: GPL-2.0
"""Verify two or four direct charges and deferred swap completions after dump_boot()."""
import re

from check_access import MASK, require
from check_access_path import PREFIX
from check_charge_decision import ARM, BRANCH, CHARGE, CLAIM, DIRECT, LIMIT, _stack


def verify_wave_trace(dump, mode, cold, cgid):
    """Return (native scans, native steals, direct return) for each fault."""
    require(mode in ("paced", "early", "burst", "four", "steady")
            and type(cold) is int and cold in (0, 1)
            and type(cgid) is int and 1 < cgid <= MASK, "invalid wave inputs")
    waves = 4 if mode in ("four", "steady") else 2
    commands = [i for i, row in enumerate(dump) if row.startswith("Kernel command line:")]
    events = [i for i, row in enumerate(dump) if re.search(r"UP_[A-Z]", row)
              and not row.startswith("UP_PATH_BOOT ") and row != "UP_ACCESS_END"]
    require(len(commands) == 1 and events and commands[0] < events[0], "missing wave diagnostics")
    for flag in ("upager_reclaim_trace", "upager_charge_trace"):
        require([s for s in dump[commands[0]].split() if s.partition("=")[0] == flag]
                == [flag+"=1"], "missing or duplicate trace flag")
    _stack(dump[:events[0]])
    events.append(len(dump))
    pos = 0

    def take(pattern, frames=(), tid=0):
        nonlocal pos
        require(pos + 1 < len(events), "truncated wave trace")
        a, b = events[pos:pos+2]
        pos += 1
        match = re.fullmatch(pattern, dump[a])
        require(match, f"unexpected wave trace event {pos}")
        _stack(dump[a+1:b], frames, tid, worker="swap-choice")
        return match

    take(PREFIX + f"enabled=1 limit={LIMIT}")
    ring = "vmscan: UP_CHARGE ring sample="
    daemon = take(ring + rf"1 tid=([1-9]\d*) cgid={cgid} op=115 seq=1 rc=0")[1]
    operations = 1

    def ioctl(op, seq):
        nonlocal operations
        operations += 1
        # Four waves consume 15 of the 16 printk slots. At saturation
        # an unobserved operation could follow the last visible record.
        require(operations < LIMIT, "saturated ring trace")
        take(ring + f"{operations} tid={daemon} cgid={cgid} op={op} seq={seq} rc=0")

    def arm(n):
        take(PREFIX + f"fn=ub_ring_ioctl sample={n} route=arm op=136 posted=2 rc=0",
             ARM if n == 1 else (), daemon)
        ioctl(136, n+3)

    def drain(n):
        take(PREFIX + f"fn=ub_ring_enter sample={n} route=drain seq={n+3} count=32 rc=0 "
             "isolated=ffffffff freed=ffffffff", ARM if n == 1 else (), daemon)
        ioctl(122, n+3)

    for seq in range(2, 5):
        ioctl(115, seq)
    arm(1)
    worker = take(rf"UP_CHOICE mode={mode} cold={cold} cgid={cgid} tid=([1-9]\d*)")[1]
    require(worker != daemon and max(int(worker), int(daemon)) < 1 << 31, "invalid wave threads")
    owner = f"tid={worker} cgid={cgid}"
    reclaim = PREFIX + "fn=ub_ring_reclaim sample="
    direct = PREFIX + "fn=shrink_lruvec sample="

    def claim(n):
        # The two claims share a direct call. Only the file command advances
        # immediate reclaim. The anonymous command leaves 32 writes to drain.
        seq = n+3
        stack = CLAIM if n == 1 else ()
        take(reclaim + f"{2*n-1} route=claim bg=0 anon=1 seq={seq} index=0 run=0 count=32 rc=0 "
             "scanned=32 isolated=ffffffff recent=00000000 sent=ffffffff freed=00000000 budget=0",
             stack, worker)
        take(reclaim + f"{n} route=pair seq={seq} need=32 anon_freed=0 offered=32 prefix=32 rc=0",
             stack, worker)
        take(reclaim + f"{2*n} route=claim bg=0 anon=0 seq={seq} index=0 run=0 count=32 rc=0 "
             "scanned=32 isolated=ffffffff recent=00000000 sent=00000000 freed=ffffffff budget=0")
        take(direct + f"{n} route=direct prior=0 goal=32 freed=32 satisfied=1",
             DIRECT if n == 1 else (), worker)

    def misses():
        # The empty gate has its own sample counter. The direct counter
        # includes the first charge and must remain below the printk cap.
        count = prior = 0
        while pos + 1 < len(events) and dump[events[pos]].startswith(reclaim):
            count += 1
            require(count + 1 < LIMIT, "saturated wave trace")
            take(reclaim + f"{count} route=miss gate=empty take=0",
                 CLAIM if count == 1 else (), worker)
            progress = int(take(direct + rf"{count+1} route=direct prior=(0|[1-9]\d*) "
                                "goal=32 freed=0 satisfied=0")[1])
            require(prior <= progress < 32 and (count > 1 or progress == 0),
                    "invalid second-fault progress")
            prior = progress
        require(count, "missing empty registry evidence")
        return prior

    def charge(n, paired, prior=0):
        returned = int(take(PREFIX + f"fn=try_to_free_mem_cgroup_pages sample={n} route=charge "
                            r"request=1 goal=32 returned=([1-9]\d*)",
                            CHARGE if n == 1 else (), worker)[1])
        stolen = returned - (32 if paired else 0)
        scan = int(take(f"vmscan: UP_CHARGE inactive sample={n} {owner} " +
                        rf"scan=(0|[1-9]\d*) steal={stolen} reclaimed={returned} returned={returned}")[1])
        require(prior <= returned <= MASK and 0 <= stolen <= scan <= MASK, "invalid wave totals")
        require(not paired or scan == 0, "native reclaim after satisfied wave")
        margin = int(take(f"UP_CHARGE branch sample={n} prev=0 {owner} pages=1 returned={returned} "
                          r"margin=([1-9]\d*) action=margin", BRANCH if n == 1 else (), worker)[1])
        require(margin <= MASK, "overflowed margin")
        take(f"UP_CHARGE end sample={n} {owner} result=(stock|charged)")
        return scan, stolen, returned

    results = []
    for n in range(1, waves+1):
        if n > 1:
            ioctl(115, n+3)
            arm(n)
            if mode == "burst":
                # The second offer arrived after the fault and was canceled unused.
                ioctl(119, n+3)
                break
            take(f"UP_CHOICE wave={n}")
        claim(n)
        results.append(charge(n, True))
        if mode == "burst":
            take("UP_CHOICE wave=2")
            results.append(charge(2, False, misses()))
        drain(n)
    require(operations == 3 + 3*waves and pos + 1 == len(events), "unexpected wave trace length")
    return tuple(results)
