#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Verify a second PEEK with only 63 eligible pages for two pending commands."""
from pathlib import Path
import re
import sys
from typing import NamedTuple

from check_access import MASK, SLOT, csv, draw, require, transcript
from check_access_matrix import digest
from check_access_path import PREFIX, dump_boot
from check_charge_decision import ARM, BRANCH, CHARGE, CLAIM, DIRECT, LIMIT, _stack
from check_regular_live import pressure_ledger
from check_regular_series import MS, joined, replay, series_volume

COOLING = ("cool", "reheat", "steady", "rest")
WITH_SPARE = ("spare", "partial", "double")
SPARE_CASES = ("single",) + WITH_SPARE
RESUMED = {"single": 7, "partial": 7, "reheat": 15, "double": 15}
FILLED = ("cool", "reheat") + SPARE_CASES
POLICY = FILLED + ("steady",)
PAUSE = FILLED + ("rest",)
OBSERVED = COOLING + SPARE_CASES


class Spare(NamedTuple):
    primary: int
    slot: int
    used: bool

    def fields(self):
        return f"primary={self.primary} spare={self.slot} used={int(self.used)}"


def nominations(cold, trim):
    # Before the second heating both runs use exactly the same first update.
    old, proposals, pending, extra, _ = replay("series", cold, 15)
    base = SLOT + 256 * cold
    remaining = set(range(base+128, base+256)).difference(*pending[:2])
    more = remaining.intersection(range(base+128, base+144))
    require(extra == 116 and proposals[1][1] == 108 and len(more) == 13
            and len(remaining - more) == 63, "wrong short-pool fixture")
    if trim:
        pool = remaining - more
        pending[2] = draw(pool, 22, 32)
        pending[3] = sorted(pool.difference(pending[2]))
    recent, masks = [], []
    mask = 0
    for picks in pending:
        # DONE uses bits in command order. mincore uses file offsets; the
        # third pressure consumes both pending commands only without trim.
        rejected = sum(1 << i for i, slot in enumerate(picks) if slot in more)
        recent.append(rejected)
        mask |= sum(1 << (slot - SLOT) for slot in picks if slot not in more)
        masks.append(mask)
    if trim:
        require(not any(recent) and mask.bit_count() == 127, "incomplete trimmed commands")
    else:
        require([m.bit_count() for m in recent] == [0, 0, 4, 7] and mask.bit_count() == 117,
                "expected two partial command completions")
        del masks[2]
    return old, proposals[1][2], pending, recent, tuple(masks)


def cooling_groups(cold, old, mode):
    """Only the unconsumed members of the paused prefix can cool down."""
    if mode not in POLICY:
        return set(), set()
    base = SLOT + 256 * cold
    first_heat = set(range(base, base + 128)).difference(old[0])
    paused = first_heat.intersection(range(base, base + 16))
    require(len(first_heat) == 116 and len(paused) == 15, "wrong cooling population")
    return first_heat, paused if mode in FILLED else set()


def file_mask(slots):
    """Bit zero is the first file slot, even when the second half is cold."""
    return sum(1 << (slot - SLOT) for slot in slots)


def last_slot(cold, mode, cooled):
    """Replay both draws and the owner's resumed reads before examining DONE."""
    primary = draw(cooled, 23, 1)[0]
    base = SLOT + 256 * cold
    resumed = set()
    if mode in RESUMED:
        span = 8 if mode in ("single", "partial") else 16
        resumed = cooled.intersection(range(base, base + span))
        require(len(resumed) == RESUMED[mode], "unexpected resumed population")
    spare = None
    if mode in WITH_SPARE:
        # A new seeded draw on the remaining 14, not a second pick with seed 23.
        spare = Spare(primary, draw(cooled - {primary}, 24, 1)[0], primary in resumed)
    effective = spare.slot if spare and spare.used else primary
    return primary, spare, None if effective in resumed else effective


def daemon(lines, old, first, pending, recent, mode, window, marked, cooled, spare):
    trim_enabled = mode != "short"
    log = []
    stdout = ["READY status=ok window=4 ring_fd=3 interval_ms=250 hold_ms=3000 swappiness=0 "
              "batch=32 slots=16384 file_batches=4 replace_ms=500 replace_rounds=2" +
              (" trim_last=1" if trim_enabled else "") + (" cool_ms=500" if mode in POLICY else "") +
              (" spare_last=1" if spare else "")]
    for n, young in enumerate((512, 256, 256), 1):
        log.append(f"ACCESS_SAMPLE source=pte epoch={n} young={young} unknown=0 "
                   f"fresh={512 if n == 1 else 0} available={512-young} missed=0 gap=0 "
                   "overflows=0 refaults=0")
        result = f"128 slots={joined(old)} upm=ok" if n == 3 else "0 slots=- upm=warmup"
        stdout.append(f"SAMPLE status=ok errno=0 sample={n} epoch={n} nid=0 full={int(n == 1)} "
                      f"anon_pages=0 file_pages=512 anon_present=0 file_present=512 young={young} "
                      "invalidated=0 tracked=512 gap=0 aged=0 max_seq=3 min_anon=0 min_file=0 "
                      f"nr_gens=4 picks={result}")
    for i, picks in enumerate(old):
        size = 256 - 32*i
        log.append(f"ACCESS_TIE source=pte epoch=3 seed={15+i} type=1 generation=0 "
                   f"scanned={size} tie={size} drawn=32 nominated=32 budget=32")
        stdout.append(f"ARMED status=ok errno=0 epoch=3 count=32 slots={csv(picks)} "
                      f"hold_ms=3000 run_index={i} run_count=4")
    for i, picks in enumerate(pending):
        if i == 1:
            stdout.append("HANDOFF seq=3 cold=108 pool=108 seed=19 rc=0 adopted=1 "
                          f"slots={joined(first)} index=1 batches=4")
            if mode in POLICY:
                stdout.append(f"COOL seq=3 index=1 rc=0 marked={len(marked)} "
                              f"mask={file_mask(marked):0128x}")
        if i == 2:
            result = ("rc=0 adopted=1 slots=" + joined(pending[2:]) if trim_enabled else
                      "rc=-61 adopted=0 slots=-")
            suffix = (f" window_ns={window} cooled={len(cooled)} added={int(mode in FILLED)} "
                      f"mask={file_mask(cooled):0128x}"
                      if mode in POLICY else "")
            if spare:
                suffix += f" spare={spare.slot} spare_seed=24"
            stdout.append(f"HANDOFF seq=3 cold={63+len(cooled)} pool=63 seed=22 {result} index=2 batches=4"
                          + suffix)
        if i == 3 and spare:
            stdout.append("SPARE " + spare.fields())
            if spare.used:
                # HANDOFF names the primary. Only bit 31 of this DONE changes owner.
                picks = picks[:-1] + [spare.slot]
        freed = ((1 << len(picks)) - 1) ^ recent[i]
        count = freed.bit_count()
        stdout.append(f"DONE status=ok code=0 epoch=3 count={len(picks)} slots={csv(picks)} "
                      f"isolated=0x{freed:08x} pageout=0x00000000 reclaimed=0x{freed:08x} "
                      f"recent=0x{recent[i]:08x} confirmed={count} rejected={len(picks)-count} "
                      f"reason=charge run_index={i} run_count=4")
    require(lines[:-1] == log + stdout, "short-pool trace or FIFO mismatch")
    submitted = sum(map(len, pending))
    rejected = sum(bits.bit_count() for bits in recent)
    # A switched primary is rejected separately from the 32 effective slots.
    # Withdrawing an unused spare does not count as a rejection.
    switched = int(spare.used) if spare else 0
    totals = f"confirmed={submitted-rejected} rejected={rejected+switched}"
    require(re.fullmatch(r"EXIT status=ok reason=max_dones samples=3 armed=4 dones=4 canceled=0 "
                         rf"{totals} resets=0 resyncs=0 empty_wakeups=\d+ runs=1" +
                         (f" trimmed={128-submitted}" if trim_enabled else ""),
                         lines[-1]), "short-pool settlement")


def verify_dump(dump, cold, cgid, recent, native_scan, mode, spare):
    trim = mode in ("trim", "rest", "steady")
    commands = [i for i, s in enumerate(dump) if s.startswith("Kernel command line:")]
    events = [i for i, s in enumerate(dump) if re.search(r"UP_(?:PATH|CHARGE|DECISION|SERIES)", s)
              and not s.startswith("UP_PATH_BOOT ")]
    require(len(commands) == 1 and events and commands[0] < events[0], "missing short diagnostics")
    for flag in ("upager_reclaim_trace", "upager_charge_trace"):
        require([x for x in dump[commands[0]].split() if x.partition("=")[0] == flag]
                == [flag + "=1"], "missing or duplicate trace flag")
    _stack(dump[:events[0]])
    events.append(len(dump))
    pos = 0

    def take(pattern, frames=(), tid=0):
        nonlocal pos
        require(pos < len(events) - 1, "truncated short trace")
        a, b = events[pos:pos+2]
        pos += 1
        match = re.fullmatch(pattern, dump[a])
        require(match, f"unexpected kernel event on line {a+1}")
        _stack(dump[a+1:b], frames, tid)
        return match

    take(PREFIX + f"enabled=1 limit={LIMIT}")
    ring = "vmscan: UP_CHARGE ring sample="
    issuer = take(ring + rf"1 tid=([1-9]\d*) cgid={cgid} op=115 seq=1 rc=0")[1]
    subject = f"tid={issuer} cgid={cgid}"
    for n in (2, 3):
        take(ring + f"{n} {subject} op=115 seq={n} rc=0")
    take(PREFIX + "fn=ub_ring_ioctl sample=1 route=arm op=125 posted=4 rc=0", ARM, issuer)
    take(ring + f"4 {subject} op=125 seq=3 rc=0")
    worker = take(rf"UP_DECISION mode={mode} cold={cold} cgid={cgid} tid=([1-9]\d*)")[1]
    require(worker != issuer and max(int(worker), int(issuer)) < 1 << 31, "worker or daemon tid")
    owner = f"tid={worker} cgid={cgid}"
    reclaim = PREFIX + "fn=ub_ring_reclaim sample="
    direct = PREFIX + "fn=shrink_lruvec sample="
    outcomes = []

    def claim(n, prior=0):
        hot = recent[n-1]
        size = 31 if trim and n == 4 else 32
        freed = ((1 << size) - 1) ^ hot
        count = freed.bit_count()
        if n == 4 and spare:
            take("vmscan: UP_CHARGE spare seq=3 index=3 " + spare.fields(), CLAIM, worker)
        take(reclaim + f"{n} route=claim bg=0 anon=0 seq=3 index={n-1} run=4 count={size} "
             f"rc=0 scanned={count} isolated={freed:08x} recent={hot:08x} sent=00000000 "
             f"freed={freed:08x} budget=0", CLAIM if n == 1 else (), worker)
        take(direct + f"{n} route=direct prior={prior} goal=32 freed={count} "
             f"satisfied={int(prior + count >= 32)}", DIRECT if n == 1 else (), worker)
        return prior + count

    def charge(n, user, scan=0, steal=0):
        total = user + steal
        take(PREFIX + f"fn=try_to_free_mem_cgroup_pages sample={n} route=charge request=1 "
             f"goal=32 returned={total}", CHARGE if n == 1 else (), worker)
        take(f"vmscan: UP_CHARGE inactive sample={n} {owner} scan={scan} steal={steal} "
             f"reclaimed={total} returned={total}")
        margin = take(f"UP_CHARGE branch sample={n} prev=0 {owner} pages=1 returned={total} "
                      r"margin=([1-9]\d*) action=margin", BRANCH if n == 1 else (), worker)
        require(int(margin[1]) <= MASK, "charge margin overflow")
        outcomes.append(take(f"UP_CHARGE end sample={n} {owner} result=(stock|charged)")[1])

    marker = f"UP_SERIES mode={mode} cold={cold} step="
    charge(1, claim(1))
    take(marker + f"late tid={worker}")
    if mode in OBSERVED:
        take(marker + f"rest tid={worker}")
    take(ring + f"5 {subject} op=130 seq=3 rc=0 index=1 batches=4")
    take(ring + f"6 {subject} op=131 seq=3 rc=0 index=1 batches=4")
    if mode in POLICY:
        take(ring + f"7 {subject} op=133 seq=3 rc=0 index=1 batches=4 marked=116")
    take(marker + f"second tid={worker}")
    charge(2, claim(2))
    take(marker + f"again tid={worker}")
    n = 8 if mode in POLICY else 7
    take(ring + f"{n} {subject} op=130 seq=3 rc=0 index=2 batches=4")
    if trim or mode in FILLED:
        op = 134 if spare else 132 if trim else 131
        take(ring + f"{n+1} {subject} op={op} seq=3 rc=0 index=2 batches=4")
    if mode in RESUMED:
        take(marker + f"resume tid={worker}")
    take(marker + f"burst tid={worker}")
    if mode in FILLED and not recent[3]:
        charge(3, claim(3))
        charge(4, claim(4))
        require(not native_scan and pos == len(events) - 1, "unexpected native cooling fallback")
        return outcomes, 0
    if trim or mode in FILLED:
        charge(3, claim(3))
        user = claim(4)
    else:
        partial = claim(3)
        charge(3, claim(4, partial))
        user = 0
    # Both a shorter command and a rejected final slot leave 31 pages of
    # user progress. Only the latter has a nonzero recent mask.
    misses, prior = 0, user
    while pos < len(events) - 1 and dump[events[pos]].startswith(reclaim):
        misses += 1
        require(4 + misses < LIMIT, "saturated direct trace")
        take(reclaim + f"{misses} route=miss gate=empty take=0", CLAIM if misses == 1 else (),
             worker)
        now = int(take(direct + rf"{4+misses} route=direct prior=(0|[1-9]\d*) goal=32 "
                       "freed=0 satisfied=0")[1])
        require(prior <= now < 32 and (misses > 1 or now == user), "invalid native progress")
        prior = now
    require(misses, "missing empty registry observation")
    charge(4, user, native_scan, 45 if mode == "short" else 1)
    require(pos == len(events) - 1, "extra short events")
    return outcomes, misses


def verify_short(lines, dump, cold, mode="short"):
    require(mode in ("short", "trim") + OBSERVED, "wrong short control")
    trim_enabled = mode != "short"
    old, first, pending, recent, masks = nominations(cold, trim_enabled)
    marked, cooled = cooling_groups(cold, old, mode)
    label = f"mode={mode} cold={cold}"
    user, native = (127, 1) if trim_enabled else (117, 45)
    spare = None
    if mode in FILLED:
        # Never interleave the lower-priority cohort with the original
        # 63 picks. The second draw fills just the one remaining slot.
        extra, spare, freed = last_slot(cold, mode, cooled)
        pending[3].append(extra)
        if freed is None:
            # A valid selection can become young before the claim. Exclude
            # it from user credit even if native later reclaims that page.
            recent[3] = 1 << 31
        else:
            masks = (*masks[:3], masks[3] | (1 << (freed - SLOT)))
            user, native = 128, 0
    total = user + native
    require(len(lines) > 7 and lines[0] == f"REGULAR_SERIES_SETUP {label} seed=15 pages=512 "
            "offset=4096 interval_ms=10 headroom=16 capacity=256"
            and lines[-1] == f"END regular-{mode}{cold} 0", "incomplete short transcript")
    suffix = ""
    if mode in OBSERVED:
        stopped = mode in PAUSE
        suffix = rf" rest_ns=(\d+) rested={15 if stopped else 0} rest_passes={5 if stopped else 75}"
        if mode in RESUMED:
            suffix += rf" resume_ns=(\d+) resumed={RESUMED[mode]} resume_passes=7"
    result = re.fullmatch(f"REGULAR_SERIES_RESULT {label} touches=165 " + r"late_ns=(\d+) "
                          rf"extra=116 extra_touches=75 cgid=([1-9]\d*) before=512 after={512-total} "
                          r"data_ok=1 pressure_ok=1 post=512 daemon_rc=0 again_ns=(\d+) "
                          "more=13 more_touches=35" + suffix, lines[5])
    require(result, "short heating or readback")
    late, cgid, again = map(int, result.groups()[:3])
    require(900*MS <= late < 1000*MS and 1300*MS <= again < 1500*MS and 1 < cgid <= MASK,
            "invalid short timing or cgroup")
    end = written = 0
    times = []
    for i, at in enumerate((750, 1200, 1650, 1650)):
        row = re.fullmatch(f"REGULAR_SERIES_STEP index={i} " +
                           r"begin_ns=(\d+) pressure_ns=(\d+) written=(\d+) missing=(\d+) "
                           "mask=([0-9a-f]{128})", lines[i+1])
        require(row, f"missing pressure step {i}")
        begin, duration, pages, missing = map(int, row.groups()[:4])
        require(begin >= max(at*MS, end) and duration > 0 and written < pages <= 256,
                "pressure order or capacity")
        end, written = begin + duration, pages
        times.append((begin, duration))
        mask = int(row[5], 16)
        require(mask.bit_count() == missing == (32, 64, 96 if trim_enabled else 117, total)[i],
                "wrong missing count")
        if i < 3:
            require(mask == masks[i], "wrong user losses")
        else:
            require(mask & masks[-1] == masks[-1] and (mask ^ masks[-1]).bit_count() == native,
                    "native losses do not extend user losses")
    require(sum(times[0]) <= late and sum(times[1]) <= again and end < times[0][0] + 3000*MS,
            "pressure crossed a deadline")
    window = None
    if mode in OBSERVED:
        rest = int(result[4])
        require(max(late, 950*MS) <= rest < 1000*MS, "rest outside first heating")
        if mode in POLICY:
            deadline = times[2][0]
            if mode in RESUMED:
                deadline = int(result[5])
                require(1580*MS <= deadline < 1650*MS, "resume outside last heating")
            windows = [int(s) for row in lines[7:-1] for s in re.findall(r" window_ns=(\d+)", row)]
            require(len(windows) == 1 and 500*MS <= windows[0] <= deadline - rest,
                    "missing or impossible cooling window")
            window = windows[0]
    events, scan, steal, reads = pressure_ledger(lines[6], total, require_readback=True)
    require(events == 4 and steal == total and scan <= MASK, "wrong short charge totals")
    daemon(lines[7:-1], old, first, pending, recent, mode, window, marked, cooled, spare)
    outcomes, misses = verify_dump(dump, cold, cgid, recent, scan - user, mode, spare)
    return masks, misses, outcomes, reads, [duration for _, duration in times], scan - user


def native_regions(cold, missing, confirmed):
    """Classify the residual losses by workload region, independent of PTE state."""
    native = missing & ~confirmed
    require(cold in (0, 1) and 0 <= missing < 1 << 512 and missing & confirmed == confirmed,
            "invalid native loss mask")
    base = 256 * cold
    # Previously absent pages skipped during heating are already in confirmed.
    spans = ((256-base, 256), (base, 128), (base+128, 16), (base+144, 112))
    return tuple(((native >> start) & ((1 << size) - 1)).bit_count() for start, size in spans)


def page_result(page, missing, confirmed):
    require(0 <= page < 512, "unexpected supplemental page")
    bit = 1 << page
    return "user" if confirmed & bit else "native" if missing & bit else "resident"


def supplemental_loss(lines, missing, confirmed):
    """Report the last nomination separately, including possible native fallback."""
    last = next(row for row in lines if row.startswith("DONE ") and " run_index=3 " in row)
    page = int(last.split(" slots=")[1].split()[0].split(",")[-1]) - SLOT
    return page, page_result(page, missing, confirmed)


def spare_detail(lines, mode, missing, confirmed):
    """Distinguish the submitted primary from DONE's effective final nomination."""
    handoff = next(s for s in lines if s.startswith("HANDOFF ") and " index=2 " in s)
    primary = int(handoff.split(" slots=")[1].split()[0].split(",")[-1]) - SLOT

    def report(label, page):
        return (f" {label}_page={page} {label}_offset={(page+1)*4096} "
                f"{label}_result={page_result(page, missing, confirmed)}")

    detail = report("primary", primary)
    if mode in WITH_SPARE:
        row = next(s for s in lines if s.startswith("SPARE "))
        spare = int(row.split(" spare=")[1].split()[0]) - SLOT
        detail += report("spare", spare) + " " + row.split()[-1]
    return detail


def check(run, *, cooling=False, spare=False):
    for name in ("root/run-case", "initrd.gz", "data.raw"):
        digest(run, name)
    build = tuple(digest(run, name) for name in ("root/init", "bzImage", "root/bin/busybox",
                  "root/bin/regular-live", "root/bin/upager-ringd", "volume/pages.bin"))
    require((run / "volume/pages.bin").stat().st_size == 514 * 4096, "wrong volume length")
    case = re.fullmatch(r"regular-([a-z]+)([01]) 15\n", (run / "root/run-case").read_text("ascii"))
    modes = SPARE_CASES if spare else COOLING if cooling else ("short", "trim")
    require(case and case[1] in modes, "wrong pressure control or seed")
    mode, cold = case[1], int(case[2])
    name = f"regular-{mode}{cold}"
    sha = digest(run, "serial.raw", "manifest.after")
    digest(run, "kernel.dump", "manifest.after")
    serial = (run / "serial.raw").read_text("ascii").splitlines()
    dump = (run / "kernel.dump").read_text("ascii").splitlines()
    boot = dump_boot(serial, dump)
    series_volume(run, dump)
    lines = transcript(run / "serial.raw", name)
    start = next(i for i, row in enumerate(serial) if row.startswith("BATCH_BOOT "))
    records = ("REGULAR_", "READY ", "SAMPLE ", "ARMED ", "HANDOFF ", "COOL ", "SPARE ",
               "DONE ", "EXIT ", "START ", "END ")
    require(not any(row.startswith(records) for row in serial[:start]), "unexpected records before boot")
    masks, misses, retry, reads, times, scan = verify_short(lines, dump, cold, mode)
    rc = -61 if mode == "short" else 0
    user = masks[-1].bit_count()
    rejected = int(lines[-2].split(" rejected=")[1].split()[0])
    native = (162 if mode == "short" else 128) - user
    missing = int(lines[4].split("mask=")[1], 16)
    regions = native_regions(cold, missing, masks[-1])
    require(sum(regions) == native, "inconsistent native region counts")
    detail = ""
    if mode in POLICY:
        detail = " window_ns=" + next(row.split(" window_ns=")[1].split(" mask=")[0]
                                      for row in lines if " window_ns=" in row)
    if mode in SPARE_CASES:
        detail += spare_detail(lines, mode, missing, masks[-1])
    elif mode in FILLED:
        page, source = supplemental_loss(lines, missing, masks[-1])
        detail += f" added_page={page} added_result={source}"
    print(f"{name} seed=15 pool=63{detail} second_rc={rc} claims=4 user={user} rejected={rejected} "
          f"native_scan={scan} native={native} misses={misses} retry={csv(retry)} "
          f"native_initial={regions[0]} native_late={regions[1]} native_again={regions[2]} "
          f"native_cold={regions[3]} native_mask={missing & ~masks[-1]:0128x} "
          f"pressure_ns={csv(times)}{reads} sha256={sha}")
    return cold, build, boot, masks, mode


def pair(a, b):
    require((a[0], b[0]) == (0, 1) and a[1] == b[1] and a[2] != b[2] and a[4] == b[4]
            and tuple(mask << 256 for mask in a[3]) == b[3], "short boot, build or reversal")


def matrix(cases):
    require(len(cases) == 4 and [c[4] for c in cases] == ["short", "trim"] * 2
            and len({c[2] for c in cases}) == 4, "wrong short matrix or duplicate boot")
    pair(cases[0], cases[2])
    pair(cases[1], cases[3])
    for a, b in (cases[:2], cases[2:]):
        require(a[1] == b[1] and a[3][:2] == b[3][:2] and a[3][-1] & b[3][-1] == a[3][-1],
                "unmatched short and trim runs")


if __name__ == "__main__":
    try:
        require(len(sys.argv) in (2, 3, 5), "expected one run, a pair or short0 trim0 short1 trim1")
        cases = [check(Path(d)) for d in sys.argv[1:]]
        if len(cases) == 2:
            pair(*cases)
            print(f"{cases[0][4]}=verified paired_boots=2")
        if len(cases) == 4:
            matrix(cases)
            print("short_trim=verified paired_boots=4")
    except (ValueError, OSError) as exc:
        sys.exit(f"short verification failed: {exc}")
