#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Replay a four-command file run, its optional replacement and four charges."""
from functools import lru_cache
from pathlib import Path
import re
import subprocess
import sys
from uuid import UUID

from check_access import MASK, SLOT, csv, draw, require, transcript
from check_access_matrix import digest
from check_access_path import PREFIX, dump_boot
from check_charge_decision import ARM, BRANCH, CHARGE, CLAIM, DIRECT, LIMIT, _stack
from check_regular import volume
from check_regular_live import pressure_ledger

MODES = ("series", "sprint", "plain", "follow")
HEATED = ("series", "follow")
MS = 1_000_000


@lru_cache(maxsize=1)
def expected_pages():
    # Include both guard pages outside the 512-page guest mapping.
    return bytes(1 + (off // 4096 * 13 + off // 251) % 251 for off in range(514 * 4096))


def series_volume(run, dump):
    """Bind the observed mount to the archived ext4 image and the readback pattern."""
    mounted = volume(dump)
    disk = run / "data.raw"
    require(disk.stat().st_size == 16 * 1024 * 1024, "wrong ext4 image size")
    with disk.open("rb") as f:
        f.seek(1024 + 104)  # s_uuid in the primary ext4 superblock
        require(str(UUID(bytes=f.read(16))) == mounted, "wrong ext4 image UUID")
    require((run / "volume/pages.bin").read_bytes() == expected_pages(), "wrong file pattern")
    try:
        image = subprocess.run(["debugfs", "-R", "cat /pages.bin", str(disk.resolve())],
                               stdin=subprocess.DEVNULL, capture_output=True, timeout=10)
    except subprocess.TimeoutExpired as exc:
        raise ValueError("ext4 file read timed out") from exc
    # Some debugfs failures have a zero exit code. Compare the actual bytes.
    require(image.returncode == 0 and image.stdout == expected_pages(), "wrong ext4 file contents")


def batches(candidates, seed, count):
    """Remove each draw from the next batch's sorted tie group."""
    pool = set(candidates)
    result = []
    for n in range(count):
        require(len(pool) >= 32, "insufficient cold candidates")
        picks = sorted(pool) if len(pool) == 32 else draw(pool, seed + n, 32)
        result.append(picks)
        pool.difference_update(picks)
    return result


def replay(mode, cold, seed):
    require(mode in MODES and type(cold) is int and cold in (0, 1)
            and type(seed) is int and 0 <= seed < 1 << 32, "invalid series parameters")
    base = SLOT + 256 * cold
    initial = set(range(base, base + 256))
    old = batches(initial, seed, 4)
    remaining = initial.difference(old[0])
    touched = remaining.intersection(range(base, base + 128)) if mode in HEATED else set()
    pool = remaining - touched
    proposed = {}
    accepted = old.copy()
    more = set()
    if mode != "plain":
        first = batches(pool, seed + 4, 3)
        proposed[1] = (seed + 4, len(pool), first)
        if mode in HEATED:
            accepted[1:] = first
    if mode == "follow":
        # The first replacement's first batch was consumed. Return the
        # remaining two nominations to the pool before filtering the new heat.
        pool.difference_update(accepted[1])
        more = pool.intersection(range(base + 128, base + 144))
        pool -= more
        accepted[2:] = batches(pool, seed + 7, 2)
        proposed[2] = (seed + 7, len(pool), accepted[2:])
    return old, proposed, accepted, len(touched), len(more)


def joined(commands):
    return csv(slot for picks in commands for slot in picks)


def daemon(lines, mode, seed, old, proposed, accepted):
    expected = []
    ready = ("READY status=ok window=4 ring_fd=3 interval_ms=250 hold_ms=3000 "
             "swappiness=0 batch=32 slots=16384 file_batches=4")
    output = [ready + (" replace_ms=500" if proposed else "") +
              (" replace_rounds=2" if mode == "follow" else "")]
    for epoch, young in enumerate((512, 256, 256), 1):
        expected.append(f"ACCESS_SAMPLE source=pte epoch={epoch} young={young} unknown=0 "
                        f"fresh={512 if epoch == 1 else 0} available={512-young} "
                        "missed=0 gap=0 overflows=0 refaults=0")
        selection = f"128 slots={joined(old)} upm=ok" if epoch == 3 else "0 slots=- upm=warmup"
        output.append(f"SAMPLE status=ok errno=0 sample={epoch} epoch={epoch} nid=0 "
                      f"full={int(epoch == 1)} anon_pages=0 file_pages=512 anon_present=0 "
                      f"file_present=512 young={young} invalidated=0 tracked=512 gap=0 aged=0 "
                      f"max_seq=3 min_anon=0 min_file=0 nr_gens=4 picks={selection}")
    for index, picks in enumerate(old):
        size = 256 - 32 * index
        expected.append(f"ACCESS_TIE source=pte epoch=3 seed={seed+index} type=1 generation=0 "
                        f"scanned={size} tie={size} drawn=32 nominated=32 budget=32")
        output.append(f"ARMED status=ok errno=0 epoch=3 count=32 slots={csv(picks)} "
                      f"hold_ms=3000 run_index={index} run_count=4")
    for index, picks in enumerate(accepted):
        if index in proposed:
            next_seed, pool, draws = proposed[index]
            adopted = mode in HEATED
            output.append(f"HANDOFF seq=3 cold={pool} pool={pool} seed={next_seed} "
                          f"rc={0 if adopted else -116} adopted={int(adopted)} "
                          f"slots={joined(draws)} index={index} batches=4")
        output.append(f"DONE status=ok code=0 epoch=3 count=32 slots={csv(picks)} "
                      "isolated=0xffffffff pageout=0x00000000 reclaimed=0xffffffff "
                      "recent=0x00000000 confirmed=32 rejected=0 reason=charge "
                      f"run_index={index} run_count=4")
    expected.extend(output)
    require(len(lines) == len(expected) + 1, "missing or extra daemon records")
    for i, row in enumerate(expected):
        require(lines[i] == row, f"daemon replay mismatch at record {i+1}")
    require(re.fullmatch(r"EXIT status=ok reason=max_dones samples=3 armed=4 dones=4 canceled=0 "
                         r"confirmed=128 rejected=0 resets=0 resyncs=0 empty_wakeups=\d+ runs=1",
                         lines[-1]), "incomplete FIFO settlement")


def verify_dump(dump, mode, cold, cgid):
    """Require the same daemon, workload and cgroup for every event in this boot."""
    require(mode in MODES and type(cold) is int and cold in (0, 1)
            and type(cgid) is int and 1 < cgid <= MASK, "invalid series subject")
    commands = [i for i, row in enumerate(dump) if row.startswith("Kernel command line:")]
    events = [i for i, row in enumerate(dump) if re.search(r"UP_(?:PATH|CHARGE|DECISION|SERIES)", row)
              and not row.startswith("UP_PATH_BOOT ")]
    require(len(commands) == 1 and events and commands[0] < events[0], "missing series diagnostics")
    for flag in ("upager_reclaim_trace", "upager_charge_trace"):
        require([x for x in dump[commands[0]].split() if x.partition("=")[0] == flag]
                == [flag + "=1"], "missing or duplicate trace flag")
    _stack(dump[:events[0]])
    blocks = iter(zip(events, events[1:] + [len(dump)]))

    def take(pattern, frames=(), tid=0):
        pos = next(blocks, None)
        require(pos, "truncated series trace")
        a, b = pos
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
    require(worker != issuer and max(int(worker), int(issuer)) < 1 << 31,
            "invalid series participants")
    owner = f"tid={worker} cgid={cgid}"

    def marker(step):
        take(f"UP_SERIES mode={mode} cold={cold} step={step} tid={worker}")

    def replace(sample, op, index, rc=0):
        take(ring + f"{sample} {subject} op={op} seq=3 rc={rc} index={index} batches=4")

    outcomes = []
    for index in range(4):
        n = index + 1
        if index == 1:
            marker("late")
            if mode != "plain":
                replace(5, 130, 1)
            if mode in HEATED:
                replace(6, 131, 1)
            marker("second")
        if index == 2:
            if mode == "sprint":
                replace(6, 131, 1, -116)
            if mode == "follow":
                marker("again")
                replace(7, 130, 2)
                replace(8, 131, 2)
            marker("burst")
        take(PREFIX + f"fn=ub_ring_reclaim sample={n} route=claim bg=0 anon=0 seq=3 "
             f"index={index} run=4 count=32 rc=0 scanned=32 isolated=ffffffff recent=00000000 "
             "sent=00000000 freed=ffffffff budget=0", CLAIM if not index else (), worker)
        take(PREFIX + f"fn=shrink_lruvec sample={n} route=direct prior=0 goal=32 freed=32 satisfied=1",
             DIRECT if not index else (), worker)
        take(PREFIX + f"fn=try_to_free_mem_cgroup_pages sample={n} route=charge request=1 "
             "goal=32 returned=32", CHARGE if not index else (), worker)
        take(f"vmscan: UP_CHARGE inactive sample={n} {owner} scan=0 steal=0 reclaimed=32 returned=32")
        margin = take(f"UP_CHARGE branch sample={n} prev=0 {owner} pages=1 returned=32 "
                      r"margin=([1-9]\d*) action=margin", BRANCH if not index else (), worker)
        require(int(margin[1]) <= MASK, "charge margin overflow")
        outcomes.append(take(f"UP_CHARGE end sample={n} {owner} result=(stock|charged)")[1])
    require(next(blocks, None) is None, "extra kernel event after run")
    return outcomes


def verify_series(lines, dump, mode, cold, seed):
    """Verify guest output after transcript(), dump_boot() and volume()."""
    old, proposed, accepted, extra, more = replay(mode, cold, seed)
    label = f"mode={mode} cold={cold}"
    require(len(lines) > 7 and lines[0] == f"REGULAR_SERIES_SETUP {label} seed={seed} pages=512 "
            "offset=4096 interval_ms=10 headroom=16 capacity=256"
            and lines[-1] == f"END regular-{mode}{cold} 0", "incomplete series transcript")
    follow = mode == "follow"
    suffix = rf" again_ns=(\d+) more={more} more_touches=35" if follow else ""
    result = re.fullmatch(f"REGULAR_SERIES_RESULT {label} touches=165 " + r"late_ns=(\d+) "
                          f"extra={extra} extra_touches={75 if mode in HEATED else 0} "
                          r"cgid=([1-9]\d*) before=512 after=384 data_ok=1 pressure_ok=1 "
                          "post=512 daemon_rc=0" + suffix, lines[5])
    require(result, "unexpected late access or readback")
    late, cgid = int(result[1]), int(result[2])
    require(900 * MS <= late < 1000 * MS and 1 < cgid <= MASK, "late access time or cgroup")
    mask = written = end = 0
    times = []
    for i, (picks, at) in enumerate(zip(accepted, (750, 1200, 1650, 1650))):
        step = re.fullmatch(f"REGULAR_SERIES_STEP index={i} " +
                            r"begin_ns=(\d+) pressure_ns=(\d+) written=(\d+) missing=(\d+) "
                            "mask=([0-9a-f]{128})", lines[i+1])
        require(step, f"missing pressure step {i}")
        begin, length, pages, missing = map(int, step.groups()[:4])
        require(begin >= max(end, at * MS) and length > 0 and written < pages <= 256,
                f"pressure timing or allocation count at {i}")
        end, written = begin + length, pages
        times.append((begin, length))
        # Compare the complete union after each step. Later steps cannot hide
        # a partial first batch, a duplicate or an out-of-order completion.
        mask |= sum(1 << (slot - SLOT) for slot in picks)
        require(mask == int(step[5], 16) and mask.bit_count() == missing == 32 * (i+1),
                f"wrong file losses after pressure step {i}")
    require(sum(times[0]) <= late and sum(times[1]) <= 1650 * MS
            and end < times[0][0] + 3000 * MS, "pressure crossed a phase or hold deadline")
    if follow:
        require(max(sum(times[1]), 1300 * MS) <= int(result[3]) < 1500 * MS,
                "second heating crossed charge or replacement")
    events, scan, steal, reads = pressure_ledger(lines[6], 128, require_readback=True)
    require(events == 4 and scan == steal == 128, "expected four exact direct charges")
    daemon(lines[7:-1], mode, seed, old, proposed, accepted)
    outcomes = verify_dump(dump, mode, cold, cgid)
    return accepted, extra, more, outcomes, reads, [length for _, length in times]


def check(run):
    for name in ("root/run-case", "initrd.gz", "data.raw"):
        digest(run, name)
    common = tuple(digest(run, name) for name in ("root/init", "bzImage", "root/bin/busybox",
                   "root/bin/regular-live", "root/bin/upager-ringd", "volume/pages.bin"))
    require((run / "volume/pages.bin").stat().st_size == 514 * 4096, "wrong series volume length")
    case = re.fullmatch(r"regular-(series|sprint|plain|follow)([01]) (0|[1-9][0-9]{0,9})\n",
                        (run / "root/run-case").read_text("ascii"))
    require(case, "invalid series run case")
    mode, cold, seed = case[1], int(case[2]), int(case[3])
    name = f"regular-{mode}{cold}"
    serial_hash = digest(run, "serial.raw", "manifest.after")
    digest(run, "kernel.dump", "manifest.after")
    serial = (run / "serial.raw").read_text("ascii").splitlines()
    dump = (run / "kernel.dump").read_text("ascii").splitlines()
    boot = dump_boot(serial, dump)
    start = serial.index(f"START {name}")
    require(not any(row.startswith(("REGULAR_", "READY ", "SAMPLE ", "ARMED ", "HANDOFF ",
                                    "DONE ", "EXIT ")) for row in serial[:start]),
            "unexpected series output before boot")
    series_volume(run, dump)
    lines = transcript(run / "serial.raw", name)
    accepted, extra, more, outcomes, reads, pressure = verify_series(lines, dump, mode, cold, seed)
    action = {"series": "adopted", "sprint": "stale", "plain": "none", "follow": "adopted_twice"}[mode]
    again = f" more={more}" if mode == "follow" else ""
    print(f"{name} seed={seed} late_pages={extra}{again} replacement={action} claims=4 user=128 native=0 "
          f"retry={csv(outcomes)} pressure_ns={csv(pressure)}{reads} sha256={serial_hash}")
    return name, common, boot, seed, accepted


def matrix(cases):
    """The only build difference allowed is the sprint daemon's PEEK delay."""
    require(len(cases) in (6, 8, 10), "expected six, eight or ten series runs")
    names, common, boots, seeds, waves = zip(*cases)
    order = tuple(f"regular-{mode}{cold}" for cold in (0, 1) for mode in MODES[:3])
    order += ("regular-series0", "regular-series0", "regular-follow0", "regular-follow1")
    extras = len(cases) >= 8
    require(names == order[:len(cases)], "series case order")
    require(len(set(boots)) == len(cases) and all(len(build) == 6 for build in common)
            and len({build[:4] + build[5:] for build in common}) == 1, "boot or fixture mismatch")
    require(common[1][4] != common[0][4] and all(
        build[4] == common[1 if i in (1, 4) else 0][4] for i, build in enumerate(common)),
        "sprint wrapper or daemon build mismatch")
    require(len(set(seeds[:7])) == 1 and waves[1] == waves[2] and waves[0][0] == waves[1][0]
            and waves[0][1:] != waves[1][1:], "first batch or stale replacement changed FIFO")
    for a, b in zip(waves[:3], waves[3:6]):
        require([[slot+256 for slot in picks] for picks in a] == b, "series reversal mismatch")
    if extras:
        require(seeds[0] != seeds[7] and waves[0] == waves[6] and all(
            set(a) != set(b) for a, b in zip(waves[0], waves[7])), "series repeat or reseed")
    follow = ""
    if len(cases) == 10:
        conflicts = []
        for cold, control in enumerate((waves[0], waves[3])):
            after = waves[8 + cold]
            base = SLOT + cold * 256
            hot = set(range(base + 128, base + 144))
            conflicts.append(len(hot.intersection(control[2] + control[3])))
            require(seeds[8 + cold] == seeds[0] and control[:2] == after[:2]
                    and conflicts[-1] and hot.isdisjoint(after[2] + after[3]),
                    "second handoff lacks a matched hot-page contrast")
        require([[slot+256 for slot in picks] for picks in waves[8]] == waves[9],
                "second handoff reversal")
        follow = f" follow=2 avoided={csv(conflicts)}"
    print(f"series=verified paired_boots=6 repeat={int(extras)} reseed={int(extras)}{follow}")


if __name__ == "__main__":
    try:
        require(len(sys.argv) in (2, 7, 9, 11), "expected one run or a six/eight/ten run matrix")
        cases = [check(Path(d)) for d in sys.argv[1:]]
        if len(cases) > 1:
            matrix(cases)
    except (ValueError, OSError) as exc:
        sys.exit(f"series verification failed: {exc}")
