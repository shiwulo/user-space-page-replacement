# SPDX-License-Identifier: GPL-2.0
"""Replay a single controlled memory.max charge after dump_boot and volume."""
import re

from check_access import MASK, require
from check_access_path import PREFIX

FULL = (1 << 32) - 1
LIMIT = 16  # Per-call-site printk cap. A saturated site cannot prove completeness.
ARM = ("ub_ring_ioctl", "__x64_sys_ioctl", "x64_sys_call", "do_syscall_64",
       "entry_SYSCALL_64_after_hwframe")
FAULT = ("try_charge_memcg", "charge_memcg", "__mem_cgroup_charge", "folio_prealloc",
         "__handle_mm_fault", "handle_mm_fault", "do_user_addr_fault", "exc_page_fault",
         "asm_exc_page_fault")
CHARGE = ("try_to_free_mem_cgroup_pages",) + FAULT
DIRECT = ("shrink_lruvec", "shrink_node", "do_try_to_free_pages") + CHARGE
CLAIM = ("ub_ring_reclaim",) + DIRECT
BRANCH = ("upager_charge_branch",) + FAULT
FRAME = re.compile(r"(\w+)(?:\.[\w.]+)?\+0x[0-9a-f]+/0x[0-9a-f]+")
REGISTERS = ("RIP:", "Code:", "RSP:", "RAX:", "RDX:", "RBP:", "R10:", "R13:")


def _stack(lines, frames=(), tid=0, *, worker="regular-live"):
    """Match reliable frames and the complete x86 guest stack at this site only."""
    tokens = []
    for line in lines:
        row = line.strip()
        if row.startswith(("CPU:", "Call Trace:", "<TASK", "</TASK") + REGISTERS):
            if row.startswith(REGISTERS):
                require(len(row.split()) > 1, "truncated register dump")
            tokens.append(row)
        elif "+0x" in row and "/0x" in row and not row.startswith("? "):
            match = FRAME.fullmatch(row)
            require(match, "malformed kernel frame")
            tokens.append(match[1])
    if not frames:
        require(not tokens, "unexpected kernel stack")
        return
    comm = "upager-ringd" if frames == ARM else re.escape(worker)
    require(tokens and re.fullmatch(rf"CPU: \d+ UID: 0 PID: {tid} Comm: {comm} Not tainted .+",
                                    tokens[0]), "wrong stack owner")
    names = [x.split()[0] if x.startswith(REGISTERS) else x for x in tokens[1:]]
    require(names == ["Call Trace:", "<TASK>", "dump_stack_lvl", "dump_stack",
                      *frames, *REGISTERS, "</TASK>"], "incomplete or misplaced charge stack")


def verify_charge(dump, mode, cold, cgid, recent, freed, scan, steal):
    """Validate one worker, one daemon, and all kernel records for one allocation."""
    require(mode in ("late", "flip", "renew", "empty") and type(cold) is int and cold in (0, 1)
            and all(type(n) is int and 0 <= n <= MASK for n in (cgid, recent, freed, scan, steal))
            and cgid > 0 and scan >= steal >= 32, "invalid charge inputs")
    require((mode == "empty" and recent == freed == 0) or
            ((recent | freed) == FULL and not (recent & freed) and
             ((mode == "late" and 0 < freed < FULL) or (mode == "flip" and not freed) or
              (mode == "renew" and freed == FULL))), "PTE recheck masks")
    # Every non-recent candidate in this read-only workload must pass isolation
    # and be reclaimed. Early PTE rejects have not reached LRU scanning.
    user = freed.bit_count()
    native_scan, native_steal = scan - user, steal - user
    require((native_scan == native_steal == 0) if mode == "renew" else native_steal > 0,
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
        require(cursor + 1 < len(events), "truncated charge diagnostics")
        a, b = events[cursor:cursor + 2]
        cursor += 1
        match = re.fullmatch(pattern, dump[a])
        require(match, f"unexpected charge event {cursor}")
        _stack(dump[a + 1:b], frames, tid)
        return match

    take(PREFIX + f"enabled=1 limit={LIMIT}")
    ring = "vmscan: UP_CHARGE ring sample="
    pid = take(ring + rf"1 tid=([1-9]\d*) cgid={cgid} op=115 seq=1 rc=0")[1]

    def ioctl(n, op, seq):
        take(ring + f"{n} tid={pid} cgid={cgid} op={op} seq={seq} rc=0")

    def arm(n):
        take(PREFIX + f"fn=ub_ring_ioctl sample={n} route=arm op=118 posted=1 rc=0",
             ARM if n == 1 else (), pid)

    ioctl(2, 115, 2)
    ioctl(3, 115, 3)
    arm(1)
    ioctl(4, 118, 3)
    worker = take(rf"UP_DECISION mode={mode} cold={cold} cgid={cgid} tid=([1-9]\d*)")[1]
    require(pid != worker and max(int(pid), int(worker)) < 1 << 31, "invalid charge participants")
    if mode in ("renew", "empty"):
        ioctl(5, 119, 3)
        ioctl(6, 115, 4)
        if mode == "renew":
            arm(2)
            ioctl(7, 118, 4)

    reclaim = PREFIX + "fn=ub_ring_reclaim sample="
    direct = PREFIX + "fn=shrink_lruvec sample="
    claimed = int(mode != "empty")
    if claimed:
        seq = 4 if mode == "renew" else 3
        take(reclaim + f"1 route=claim bg=0 anon=0 seq={seq} index=0 run=0 count=32 rc=0 "
             f"scanned={user} isolated={freed:08x} recent={recent:08x} sent=00000000 "
             f"freed={freed:08x} budget=0", CLAIM, worker)
        take(direct + f"1 route=direct prior=0 goal=32 freed={user} satisfied={int(user == 32)}",
             DIRECT, worker)
    if mode == "renew":
        misses = 0
    else:
        # Pairs for one still-unsatisfied charge. Each site numbers its own
        # observations, so a previous claim advances direct but never miss.
        misses = 0
        prior = user
        while cursor + 1 < len(events) and dump[events[cursor]].startswith(reclaim):
            misses += 1
            n = misses + claimed
            require(n < LIMIT, "saturated direct trace")
            take(reclaim + f"{misses} route=miss gate=empty take=0", CLAIM if misses == 1 else (),
                 worker)
            now = int(take(direct + rf"{n} route=direct prior=(0|[1-9]\d*) goal=32 freed=0 "
                           "satisfied=0", DIRECT if n == 1 else (), worker)[1])
            require(prior <= now < 32 and (n > 1 or now == 0), "invalid prior progress")
            prior = now
        require(misses, "missing empty-registry fallback")

    take(PREFIX + f"fn=try_to_free_mem_cgroup_pages sample=1 route=charge request=1 "
         f"goal=32 returned={steal}", CHARGE, worker)
    owner = f"tid={worker} cgid={cgid}"
    take(f"vmscan: UP_CHARGE inactive sample=1 {owner} scan={native_scan} steal={native_steal} "
         f"reclaimed={steal} returned={steal}")
    margin = int(take(f"UP_CHARGE branch sample=1 prev=0 {owner} pages=1 returned={steal} "
                      r"margin=([1-9]\d*) action=margin", BRANCH, worker)[1])
    outcome = take(f"UP_CHARGE end sample=1 {owner} result=(stock|charged)")[1]
    require(margin <= MASK and cursor + 1 == len(events), "overflow or extra charge diagnostics")
    return dict(misses=misses, outcome=outcome, native_scan=native_scan,
                native_steal=native_steal, margin=margin)
