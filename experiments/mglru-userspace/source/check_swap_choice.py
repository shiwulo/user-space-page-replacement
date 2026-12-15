#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Replay one anonymous ARM, asynchronous swap writes and ordered DRAIN."""
from pathlib import Path
import re
import sys
from typing import NamedTuple

from check_access import MASK, csv, draw, require, transcript
from check_access_matrix import digest
from check_access_path import dump_boot
from check_regular_series import expected_pages

MODES = ("single", "idle", "late", "both")
FULL = (1 << 256) - 1
PAGE = 4096
MS = 1_000_000


class Choice(NamedTuple):
    armed: tuple
    spare: int | None
    used: bool
    resumed: int
    done: tuple
    drain: tuple

    @property
    def mask(self):
        return sum(1 << slot for slot in self.drain)


def replay(mode, cold):
    """The workload touches fixed offsets without reading the daemon's choices."""
    require(mode in MODES and type(cold) is int and cold in (0, 1), "invalid swap case")
    base = 128 * cold
    pool = set(range(base, base+128))
    armed = tuple(draw(pool, 159, 32))
    candidate = draw(pool.difference(armed), 160, 1)[0]
    require(armed[-1] == base+101 and candidate == base, "workload and draw disagree")
    resumed = set() if mode == "idle" else {base+101}
    if mode == "both":
        resumed.add(base)
    # Anonymous slot zero is a valid spare. Only the single control lacks one.
    spare = None if mode == "single" else candidate
    used = spare is not None and armed[-1] in resumed
    done = armed[:-1] + (spare,) if used else armed
    drain = tuple(slot for slot in done if slot not in resumed)
    return Choice(armed, spare, used, len(resumed), done, drain)


def verify_daemon(lines, choice):
    """Check stderr and stdout independently of the mincore observations."""
    spare = choice.spare
    armed = csv(choice.armed)
    err = []
    out = ["READY status=ok window=4 ring_fd=3 interval_ms=250 hold_ms=3000 swappiness=201 "
           "batch=32 slots=16384 mode=anon drain=1 drain_ms=300" +
           (" swap_spare=1" if spare is not None else "")]
    for n, status in enumerate(("warmup", "warmup", "need_aging", "ok"), 1):
        young = 512 if n == 1 else 384
        err.append(f"ACCESS_SAMPLE source=pte epoch={n} young={young} unknown=0 "
                   f"fresh={512 if n == 1 else 0} available={512-young} missed=0 gap=0 "
                   "overflows=0 refaults=0")
        aged = int(n == 4)
        minimum = 0 if n < 3 else 2
        out.append(f"SAMPLE status=ok errno=0 sample={n} epoch={n} nid=0 full={int(n == 1)} "
                   "anon_pages=256 file_pages=256 anon_present=256 file_present=256 "
                   f"young={young} invalidated=0 tracked=512 gap=0 aged={aged} max_seq={3+aged} "
                   f"min_anon={minimum} min_file={aged} nr_gens={4+aged-minimum} "
                   f"picks={32 if aged else 0} slots={armed if aged else '-'} upm={status}")
    err.append("ACCESS_TIE source=pte epoch=4 seed=159 type=0 generation=2 scanned=128 "
               "tie=128 drawn=32 nominated=32 budget=32")
    arm = f"ARMED status=ok errno=0 epoch=4 count=32 slots={armed} hold_ms=3000"
    if spare is not None:
        err.append("ACCESS_TIE source=pte epoch=4 seed=160 type=0 generation=2 scanned=96 "
                   "tie=96 drawn=1 nominated=1 budget=1")
        arm += f" spare={spare} spare_seed=160"
    out.append(arm)
    if spare is not None:
        out.append(f"SPARE primary={choice.armed[-1]} spare={spare} used={int(choice.used)}")
    n = len(choice.drain)
    sent = (1 << n) - 1
    recent = 0xffffffff ^ sent
    out.append(f"DONE status=ok code=0 epoch=4 count=32 slots={csv(choice.done)} "
               f"isolated=0x{sent:08x} pageout=0x{sent:08x} reclaimed=0x00000000 recent=0x{recent:08x} "
               f"confirmed=0 rejected={32-n} reason=charge pending={n} pageout_unreclaimed={n}")
    out.append(f"DRAIN status=ok code=0 epoch=4 count={n} slots={csv(choice.drain)} "
               f"isolated=0x{sent:08x} pageout=0x00000000 reclaimed=0x{sent:08x} recent=0x00000000 "
               f"charge_confirmed=0 drain_confirmed={n} unreclaimed=0 rejected=0 reason=drain")
    expect = err + out
    require(len(lines) == len(expect)+1, "missing or extra daemon record")
    for i, row in enumerate(expect):
        require(row == lines[i], f"wrong {row.split()[0]} record at daemon line {i+1}")
    require(re.fullmatch(r"EXIT status=ok reason=max_dones samples=4 armed=1 dones=1 canceled=0 "
                         rf"confirmed={n} rejected={32-n+int(choice.used)} resets=0 resyncs=0 "
                         r"empty_wakeups=(0|[1-9]\d*) charge_confirmed=0 drain_runs=1 "
                         rf"drain_confirmed={n} drain_unreclaimed=0", lines[-1]), "swap settlement")


class Stage(NamedTuple):
    present: int
    swapped: int
    cached: int
    file_present: int
    file_cached: int


def stage(line, name, policy):
    pattern = "".join(f" {key}=([0-9a-f]{{64}})" for key in Stage._fields)
    rec = re.fullmatch(f"SWAP_STAGE stage={name}" + pattern, line)
    require(rec, f"missing {name} page arrays")
    s = Stage(*(int(x, 16) for x in rec.groups()))
    require(s.present ^ s.swapped == FULL and not (s.present & ~s.cached)
            and not (s.file_present & ~s.file_cached), f"{name} PTE/cache inconsistency")
    if name in ("before", "readback"):
        require(s.present == s.file_present == FULL, f"{name} missing pages")
    else:
        require(s.swapped & policy == policy, f"{name} missing user swap PTE")
        require(s.cached & policy == (policy if name == "charge" else 0),
                f"{name} swapcache contradicts DONE/DRAIN")
    return s


class Memory(NamedTuple):
    current: int
    swap: int
    swapcached: int
    pswpout: int
    pswpin: int
    pgscan_direct: int
    pgsteal_direct: int
    max: int
    oom: int
    oom_kill: int


def memory(line, name):
    pattern = "".join(f" {key}=(0|[1-9]\\d*)" for key in Memory._fields)
    rec = re.fullmatch(f"SWAP_MEM stage={name}" + pattern, line)
    require(rec, f"missing {name} memory ledger")
    mem = Memory(*map(int, rec.groups()))
    require(max(mem) <= MASK and not mem.oom and not mem.oom_kill, "counter overflow or OOM")
    require(mem.current and all(x % PAGE == 0 for x in (mem.current, mem.swap, mem.swapcached)),
            "invalid memory or swap units")
    return mem


def verify_memory(lines, trace, charge, drain, policy):
    before, charged, drained, settled = (
        memory(row, stage) for row, stage in zip(lines, ("before", "charge", "drain", "settled"))
    )
    require(not any(before[1:]), "swap or reclaim before pressure")
    scanned, stolen, returned = trace
    require(0 < stolen == returned <= scanned <= MASK, "invalid native direct progress")
    # The first scan submits writes, but only the native path contributes
    # to the direct return. The later DRAIN does not count as direct reclaim.
    require(settled.pgscan_direct == scanned + policy.bit_count()
            and settled.pgsteal_direct == stolen, "direct reclaim ledger")
    # Bounds, not equality: direct reclaim may also touch pages outside the
    # two mappings. A still-cached native swap PTE consumed a scan without
    # freeing its page. DRAIN's later frees are excluded from these bounds.
    for snap in (charge, drain):
        swapped, evicted, _, files = native(snap, policy)
        require(evicted.bit_count() + files.bit_count() <= stolen and
                (swapped & snap.cached).bit_count() <= scanned - stolen,
                "mapped native losses exceed direct reclaim")
    # The read-only file losses cannot also account for anonymous I/O.
    max_out = settled.pgscan_direct - (FULL ^ drain.file_cached).bit_count()
    for m in (charged, drained, settled):
        require(m.max == 1, "not a single pressure charge")
        # swapcached is an rstat counter. It may retain the charge snapshot
        # through DRAIN. Only mincore identifies which swap PTEs lost cache.
        require(max(m.swap, m.swapcached) <= max_out * PAGE, "impossible swap usage")
    for a, b in ((charged, drained), (drained, settled)):
        require(a.pswpout <= b.pswpout and a.pgscan_direct <= b.pgscan_direct and
                a.pgsteal_direct <= b.pgsteal_direct, "decreasing memcg events")
    # First rstat reads may lag behind the PTE snapshots.
    for m, snap in ((charged, charge), (drained, drain)):
        require(m.pswpin == 0 and m.swap >= snap.swapped.bit_count() * PAGE,
                "swap usage contradicts PTEs before readback")
    require(drain.swapped.bit_count() <= settled.pswpout <= max_out and
            (FULL ^ drain.cached).bit_count() <= settled.pswpin <= settled.pswpout,
            "inconsistent swap I/O")
    return settled


def setup(lines, mode, cold):
    require(len(lines) > 11 and lines[-1] == f"END swap-{mode}{cold} 0", "incomplete swap run")
    row = re.fullmatch(f"SWAP_SETUP mode={mode} cold={cold} seed=159 " +
                       r"cgid=([1-9]\d*) pages=256", lines[0])
    require(row and 1 < int(row[1]) <= MASK, "wrong swap setup")
    return int(row[1])


def verify(lines, mode, cold, trace):
    choice = replay(mode, cold)
    setup(lines, mode, cold)
    verify_daemon(lines[11:-1], choice)
    stage(lines[1], "before", choice.mask)
    timing = re.fullmatch(r"SWAP_PRESSURE late_ns=(\d+) " +
                          rf"resumed={choice.resumed} begin_ns=(\d+) pressure_ns=(\d+) written=(\d+)",
                          lines[2])
    require(timing, "wrong resumed read set or pressure record")
    late, begin, duration, written = map(int, timing.groups())
    require(1100*MS <= late < begin and 1200*MS <= begin < 1500*MS and
            0 < duration <= MASK - begin and 0 < written <= 512, "invalid pressure bounds")
    charge = stage(lines[3], "charge", choice.mask)
    drain = stage(lines[4], "drain", choice.mask)
    # No part of the mapping is read between the two snapshots.
    require(charge.swapped == drain.swapped and charge.file_present == drain.file_present and
            not (drain.cached & ~charge.cached or drain.file_cached & ~charge.file_cached),
            "unexpected PTE change or refault during DRAIN")
    stage(lines[5], "readback", choice.mask)
    require(lines[6] == "SWAP_READBACK data_ok=1 pressure_ok=1 daemon_rc=0", "failed readback")
    settled = verify_memory(lines[7:11], trace, charge, drain, choice.mask)
    return choice, charge, drain, settled, duration


def native(stage, policy):
    """Only count extra losses in the two measured arrays."""
    return (stage.swapped & ~policy, FULL & ~stage.cached & ~policy,
            FULL ^ stage.file_present, FULL ^ stage.file_cached)


def result(slot, policy, snap):
    if slot is None:
        return "none"
    bit = 1 << slot
    if bit & policy:
        return "drain"
    if bit & snap.swapped:
        return "native_cached" if bit & snap.cached else "native_evicted"
    return "present"


def check(run):
    from check_swap_trace import verify_trace

    build = tuple(digest(run, name) for name in ("bzImage", "root/init", "root/bin/busybox",
                  "root/bin/swap-choice", "root/bin/upager-ringd", "data.raw"))
    digest(run, "root/run-case")
    digest(run, "initrd.gz")
    sha = digest(run, "serial.raw", "manifest.after")
    digest(run, "kernel.dump", "manifest.after")
    disk = run / "data.raw"
    require(disk.stat().st_size == 256 * PAGE and disk.read_bytes() == expected_pages()[:256*PAGE],
            "incorrect data disk contents")
    case = re.fullmatch(r"swap-(single|idle|late|both)([01]) 159\n",
                        (run / "root/run-case").read_text("ascii"))
    require(case, "wrong swap mode or seed")
    mode, cold = case[1], int(case[2])
    name = f"swap-{mode}{cold}"
    serial = (run / "serial.raw").read_text("ascii").splitlines()
    dump = (run / "kernel.dump").read_text("ascii").splitlines()
    boot = dump_boot(serial, dump)
    lines = transcript(run / "serial.raw", name)
    records = ("SWAP_", "READY ", "SAMPLE ", "ARMED ", "SPARE ", "DONE ", "DRAIN ",
               "EXIT ", "START ", "END ")
    start = next(i for i, row in enumerate(serial) if row.startswith("BATCH_BOOT "))
    require(not any(row.startswith(records) for row in serial[:start]), "unexpected records before boot")
    trace = verify_trace(dump, mode, cold, setup(lines, mode, cold))
    choice, charge, drain, settled, duration = verify(lines, mode, cold, trace)
    policy = choice.mask
    primary, spare = choice.armed[-1], choice.spare
    outcomes = ""
    for prefix, snap in (("charge", charge), ("drain", drain)):
        outcomes += f" {prefix}_cached_swap={(snap.swapped & snap.cached).bit_count()}"
        for key, bits in zip(("anon_swapped", "anon_evicted", "file_unmapped", "file_evicted"),
                             native(snap, policy)):
            outcomes += f" {prefix}_native_{key}={bits.bit_count()}"
    n = len(choice.drain)
    print(f"{name} seed=159 primary={primary} primary_result={result(primary, policy, drain)} "
          f"spare={spare if spare is not None else '-'} spare_result={result(spare, policy, drain)} "
          f"used={int(choice.used)} pageout={n} charge_freed=0 drain_freed={n} "
          f"rejected={32-n+int(choice.used)} policy_mask={policy:064x} "
          f"native_scan={trace[0]} native_steal={trace[1]} returned={trace[2]}{outcomes} "
          f"pswpout={settled.pswpout} pswpin={settled.pswpin} pressure_ns={duration} sha256={sha}")
    return mode, cold, build, boot, policy


def matrix(runs):
    order = [(m, c) for c in (0, 1) for m in MODES]
    if len(runs) == 9:
        order.append(("late", 0))
    require([r[:2] for r in runs] == order, "unexpected swap case order")
    require(len(set(r[3] for r in runs)) == len(runs) and all(r[2] == runs[0][2] for r in runs),
            "repeated boot or mixed builds")
    for i in range(4):
        require(runs[i][4] << 128 == runs[i+4][4], "swap reversal mismatch")
    single, idle, late, both = (row[4] for row in runs[:4])
    require(single == both and single.bit_count() == 31 and idle.bit_count() == late.bit_count() == 32
            and idle ^ single == 1 << 101 and late ^ single == 1, "incorrect last-slot attribution")
    if len(runs) == 9:
        require(runs[-1][4] == late, "late replay mismatch")


if __name__ == "__main__":
    try:
        require(len(sys.argv) in (2, 9, 10),
                "expected one run or single0 idle0 late0 both0 single1 idle1 late1 both1 [late0]")
        runs = [check(Path(path)) for path in sys.argv[1:]]
        if len(runs) > 1:
            matrix(runs)
            print(f"swap_choice=verified paired_boots=8 repeat={len(runs)-8}")
    except (OSError, ValueError) as exc:
        sys.exit(f"swap verification failed: {exc}")
