#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Replay an anonymous swap request followed by a bounded file command."""
from pathlib import Path
import re
import sys
from typing import NamedTuple

from check_access import MASK, SLOT, csv, draw, require, transcript
from check_access_matrix import digest
from check_access_path import dump_boot
from check_regular_series import expected_pages
from check_swap_choice import (MS, PAGE, native, replay, result, setup, stage,
                               verify_daemon, verify_memory)

ORIGINAL = ("base", "full", "half", "touch")
SPARES = ("idlefile", "rescue", "dual")
BUDGET = {"base": 0, "full": 32, "half": 16, "touch": 32, **dict.fromkeys(SPARES, 32)}
REHEAT = {"touch": (112,), "rescue": (112,), "dual": (112, 1)}


class FileBatch(NamedTuple):
    armed: list
    spare: int | None
    used: bool
    done: list
    mask: int


def nominations(mode, cold):
    """Use the same anonymous draws in all arms. File slots start at 8192."""
    require(mode in BUDGET, "invalid swap-file mode")
    anon = replay("late", cold)
    start = SLOT + cold * 128
    size = BUDGET[mode]
    pool = set(range(start, start+128))
    files = draw(pool, 161, size) if size else []
    hot = {start+i for i in REHEAT.get(mode, ())}
    spare = None
    if size == 32:
        require(files[-1] == start+112, "unexpected file primary")
    if mode in SPARES:
        spare = draw(pool.difference(files), 162, 1)[0]
        require(spare == start+1, "unexpected file spare")
    used = spare is not None and files[-1] in hot
    done = files[:-1] + [spare] if used else files
    mask = sum(1 << (slot-SLOT) for slot in done if slot not in hot)
    return anon, FileBatch(files, spare, used, done, mask)


def replace_field(line, expected, simpler):
    require(line.count(expected) == 1, "wrong file-run field " + expected)
    return line.replace(expected, simpler)


def verify_commands(lines, anon, files):
    """Check every added field before replaying the remaining anonymous protocol."""
    rows = lines.copy()
    n = len(files.armed)
    freed = files.mask.bit_count()
    has_spare = files.spare is not None
    require(len(rows) == 16 + 3*bool(n) + 2*has_spare, "wrong swap-file record count")
    if n:
        require(rows.pop(6) == "ACCESS_TIE source=pte epoch=4 seed=161 type=1 generation=1 "
                f"scanned=128 tie=128 drawn={n} nominated={n} budget={n}", "wrong file tie or generation")
        flags = f" swap_spare=1 swap_file={n}"
        offer = ""
        if has_spare:
            require(rows.pop(6) == "ACCESS_TIE source=pte epoch=4 seed=162 type=1 generation=1 "
                    "scanned=96 tie=96 drawn=1 nominated=1 budget=1", "wrong file spare tie")
            flags += " swap_file_spare=1"
            offer = f" spare={files.spare} spare_seed=162"
        rows[6] = replace_field(rows[6], flags, " swap_spare=1")
        picks = csv(files.armed)
        rows[10] = replace_field(rows[10], f" picks={32+n} slots={csv(anon.armed)},{picks} ",
                                 f" picks=32 slots={csv(anon.armed)} ")
        first = " run_index=0 run_count=2"
        second = " run_index=1 run_count=2"
        require(rows.pop(12) == f"ARMED status=ok errno=0 epoch=4 count={n} "
                f"slots={picks} hold_ms=3000{offer}{second}", "file ARM order or slots")
        for i in (11, 13):
            require(rows[i].endswith(first), "wrong anonymous run index")
            rows[i] = rows[i][:-len(first)]
        mask = (1 << freed) - 1
        recent = ((1 << n) - 1) ^ mask
        if has_spare:
            require(rows.pop(14) == f"SPARE primary={files.armed[-1]} spare={files.spare} "
                    f"used={int(files.used)}", "wrong file spare decision or order")
        require(rows.pop(14) ==
                f"DONE status=ok code=0 epoch=4 count={n} slots={csv(files.done)} "
                f"isolated=0x{mask:08x} pageout=0x00000000 reclaimed=0x{mask:08x} "
                f"recent=0x{recent:08x} confirmed={freed} rejected={n-freed} reason=charge"
                f"{second} withdrawn=0", "file DONE order, effects or withdrawal")
        for i in (14, 15):
            rows[i] = replace_field(rows[i], f" charge_confirmed={freed} ", " charge_confirmed=0 ")
        rows[15] = replace_field(rows[15], " armed=2 dones=2 ", " armed=1 dones=1 ")
        rejected = 1 + int(files.used) + n - freed
        rows[15] = replace_field(rows[15], f" confirmed={32+freed} rejected={rejected} ",
                                 " confirmed=32 rejected=1 ")
    # The original anonymous control heated the whole file. Check the new
    # young counts on both streams before sharing its remaining assertions.
    for i in (1, 2, 3, 8, 9, 10):
        rows[i] = replace_field(rows[i], " young=256 ", " young=384 ")
    verify_daemon(rows, anon)


def extra(snap, anon_mask, file_mask):
    """Subtract only confirmed file positions, never all submitted slots."""
    swapped, evicted, unmapped, missing = native(snap, anon_mask)
    require(missing & file_mask == file_mask, "file DONE still in cache")
    return swapped, evicted, unmapped & ~file_mask, missing & ~file_mask


def hot_masks(mode, cold):
    """Mapping coordinates include the initial hot half and the fixed resumed reads."""
    base = cold * 128
    initial = ((1 << 128) - 1) << (128-base)
    return initial | (1 << (base+101)), initial | sum(1 << (base+i) for i in REHEAT.get(mode, ()))


def verify(lines, mode, cold, trace):
    anon, files = nominations(mode, cold)
    file_mask = files.mask
    setup(lines, mode, cold)
    freed = file_mask.bit_count()
    verify_commands(lines[11:-1], anon, files)
    resumed = 1 + len(REHEAT.get(mode, ()))
    timing = re.fullmatch(r"SWAP_PRESSURE late_ns=(\d+) " +
                          rf"resumed={resumed} begin_ns=(\d+) "
                          r"pressure_ns=(\d+) written=(\d+)", lines[2])
    require(timing, "wrong swap-file reads or timing")
    late, begin, elapsed, written = map(int, timing.groups())
    require(1100*MS <= late < begin and 1200*MS <= begin < 1500*MS
            and 0 < elapsed <= MASK - begin and 0 < written <= 512, "invalid pressure bounds")
    stage(lines[1], "before", anon.mask)
    charge = stage(lines[3], "charge", anon.mask)
    drain = stage(lines[4], "drain", anon.mask)
    stage(lines[5], "readback", anon.mask)
    require(lines[6] == "SWAP_READBACK data_ok=1 pressure_ok=1 daemon_rc=0", "swap-file readback")
    require(charge.swapped == drain.swapped and charge.file_present == drain.file_present and
            not (drain.cached & ~charge.cached or drain.file_cached & ~charge.file_cached),
            "unexpected mapping change during DRAIN")
    scanned, stolen, returned = trace
    require(0 <= stolen <= scanned and returned == stolen + freed >= 32, "wrong native/direct split")
    anon_hot, file_hot = hot_masks(mode, cold)
    require(not (anon.mask & anon_hot or file_mask & file_hot), "selected a reheated victim")
    for snap in (charge, drain):
        losses = extra(snap, anon.mask, file_mask)
        # For this experiment accept only runs in which the two measured
        # mappings account for every native steal. Unseen losses elsewhere
        # would leave an attribution gap even if the memcg ledger balanced.
        require(losses[1].bit_count() + losses[3].bit_count() == stolen, "unmatched native steal")
        if mode in ("full", "idlefile", "rescue"):
            require(not any(losses) and trace == (0, 0, 32), "native fallback in full run")
            require(not (snap.swapped & anon_hot or ~snap.file_present & file_hot),
                    "hot loss despite full file progress")
    # This helper accounts for every direct scan except the asynchronous
    # anonymous command. A file slot rejected by lookup was never scanned.
    combined = (scanned + freed, stolen + freed, returned)
    settled = verify_memory(lines[7:11], combined, charge, drain, anon.mask)
    return anon, file_mask, charge, drain, settled, elapsed


def file_result(snap, page, confirmed):
    bit = 1 << page
    if bit & confirmed:
        return "user"
    if snap.file_present & bit:
        return "present"
    return "unmapped_cached" if snap.file_cached & bit else "native_evicted"


def touch_result(snap, cold):
    """Classify the last file position only after verifying its rejection."""
    return file_result(snap, 128*cold+112, 0)


def spare_detail(mode, cold, anon, files, snap):
    anon_hot, file_hot = hot_masks(mode, cold)
    swapped, evicted, _, missing = extra(snap, anon.mask, files)
    primary, spare = 128*cold+112, 128*cold+1
    return (f" file_primary={primary} file_primary_result={file_result(snap, primary, files)} "
            f"file_spare={spare} file_spare_result={file_result(snap, spare, files)} "
            f"file_used={int(mode != 'idlefile')} "
            f"native_file_hot_mask={missing & file_hot:064x} "
            f"native_anon_hot_mask={evicted & anon_hot:064x} "
            f"native_anon_hot_swapped_mask={swapped & anon_hot:064x}")


def read_swap_run(run, modes):
    common = ("bzImage", "root/init", "root/bin/busybox", "root/bin/swap-choice",
              "root/bin/upager-ringd", "data.raw")
    build = tuple(digest(run, name) for name in common)
    digest(run, "root/run-case")
    digest(run, "initrd.gz")
    sha = digest(run, "serial.raw", "manifest.after")
    digest(run, "kernel.dump", "manifest.after")
    disk = run / "data.raw"
    require(disk.stat().st_size == 256*PAGE and disk.read_bytes() == expected_pages()[:256*PAGE],
            "wrong swap-file data image")
    case = re.fullmatch(r"swap-([a-z]+)([01]) 159\n",
                        (run / "root/run-case").read_text("ascii"))
    require(case and case[1] in modes, "wrong swap-file mode or seed")
    mode, cold = case[1], int(case[2])
    name = f"swap-{mode}{cold}"
    serial = (run / "serial.raw").read_text("ascii").splitlines()
    dump = (run / "kernel.dump").read_text("ascii").splitlines()
    boot = dump_boot(serial, dump)
    lines = transcript(run / "serial.raw", name)
    start = next(i for i, row in enumerate(serial) if row.startswith("BATCH_BOOT "))
    records = ("SWAP_", "READY ", "SAMPLE ", "ARMED ", "SPARE ", "DONE ", "DRAIN ",
               "EXIT ", "START ", "END ")
    require(not any(row.startswith(records) for row in serial[:start]), "records before boot")
    return mode, cold, build, boot, sha, lines, dump


def check(run):
    from check_swap_trace import verify_pair_trace

    mode, cold, build, boot, sha, lines, dump = read_swap_run(run, BUDGET)
    name = f"swap-{mode}{cold}"
    trace = verify_pair_trace(dump, mode, cold, setup(lines, mode, cold))
    anon, files, charge, drain, settled, elapsed = verify(lines, mode, cold, trace)
    detail = ""
    for prefix, snap in (("charge", charge), ("drain", drain)):
        detail += f" {prefix}_cached_swap={(snap.swapped & snap.cached).bit_count()}"
        for key, bits in zip(("anon_swapped", "anon_evicted", "file_unmapped", "file_evicted"),
                             extra(snap, anon.mask, files)):
            detail += f" {prefix}_native_{key}={bits.bit_count()}"
    native_files = extra(charge, anon.mask, files)[3]
    hot_half = ((1 << 128) - 1) << (128 * (1 - cold))
    detail += (f" native_file_mask={native_files:064x} "
               f"native_file_hot={(native_files & hot_half).bit_count()}")
    if mode == "touch":
        detail += (f" rejected_file_page={cold*128+112} charge_touch={touch_result(charge, cold)} "
                   f"drain_touch={touch_result(drain, cold)}")
    if mode in SPARES:
        detail += spare_detail(mode, cold, anon, files, drain)
    print(f"{name} seed=159 primary={anon.armed[-1]} "
          f"primary_result={result(anon.armed[-1], anon.mask, drain)} "
          f"spare={anon.spare} used=1 anon_pageout=32 anon_charge_freed=0 anon_drain_freed=32 "
          f"file_armed={BUDGET[mode]} file_freed={files.bit_count()} "
          f"anon_mask={anon.mask:064x} file_mask={files:064x} "
          f"native_scan={trace[0]} native_steal={trace[1]} returned={trace[2]}{detail} "
          f"pswpout={settled.pswpout} pswpin={settled.pswpin} pressure_ns={elapsed} sha256={sha}")
    return mode, cold, build, boot, anon.mask, files


def matrix(runs):
    modes = ORIGINAL + SPARES if len(runs) == 15 else ORIGINAL
    order = [(mode, cold) for cold in (0, 1) for mode in modes]
    if len(runs) == 9:
        order.append(("full", 0))
    if len(runs) == 15:
        order.append(("rescue", 1))
    require([row[:2] for row in runs] == order, "wrong swap-file matrix order")
    require(len({r[3] for r in runs}) == len(runs) and all(r[2] == runs[0][2] for r in runs),
            "duplicate boot or mixed builds")
    n = len(modes)
    for a, b in zip(runs[:n], runs[n:2*n]):
        require(a[4] << 128 == b[4] and a[5] << 128 == b[5], "wrong reversal")
    require(all(row[4] == runs[0][4] for row in runs[:n]), "changed anonymous selection")
    # Independently reconstruct the file prefix in page coordinates.
    slots = draw(range(128), 161, 32)
    for row, count in zip(runs[:4], (0, 32, 16, 31)):
        require(row[5] == sum(1 << i for i in slots[:count]), "wrong file prefix")
    if len(runs) == 9:
        require(runs[-1][4:] == runs[1][4:], "full repeat changed victims")
    if len(runs) == 15:
        spare = draw(set(range(128)).difference(slots), 162, 1)[0]
        require(runs[4][5] == runs[1][5] and runs[6][5] == runs[3][5] and
                runs[5][5] == runs[3][5] | (1 << spare), "wrong file replacement")
        require(runs[-1][4:] == runs[n+5][4:], "rescue repeat changed victims")


if __name__ == "__main__":
    try:
        require(len(sys.argv) in (2, 9, 10, 16),
                "expected one run or base full half touch [idlefile rescue dual] "
                "in directions 0 then 1, with optional full0 or required rescue1 repeat")
        reports = [check(Path(path)) for path in sys.argv[1:]]
        if len(reports) > 1:
            matrix(reports)
            print(f"swap_file=verified paired_boots={len(reports)//2*2} repeat={len(reports)%2}")
    except (ValueError, OSError) as exc:
        sys.exit(f"swap-file verification failed: {exc}")
