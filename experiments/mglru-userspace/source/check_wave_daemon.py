# SPDX-License-Identifier: GPL-2.0
"""Replay both anonymous/file offers and their ordered receipts in one daemon."""
import re

from check_access import MASK, SLOT, csv, draw, require


def _receipts(epoch, anon, files, canceled):
    """Both commands are armed before either DONE. Only pageout needs DRAIN."""
    for index, slots in enumerate((anon, files)):
        yield (f"ARMED status=ok errno=0 epoch={epoch} count=32 slots={slots} "
               f"hold_ms=3000 run_index={index} run_count=2")
    if canceled:
        for index, slots in enumerate((anon, files)):
            pending = "" if index else " pending=0 pageout_unreclaimed=0"
            withdrawn = " withdrawn=0" if index else ""
            yield (f"DONE status=canceled code=-125 epoch={epoch} count=32 slots={slots} "
                   "isolated=0x00000000 pageout=0x00000000 reclaimed=0x00000000 recent=0x00000000 "
                   f"confirmed=0 rejected=32 reason=timeout_cancel{pending} "
                   f"run_index={index} run_count=2{withdrawn}")
        return
    yield (f"DONE status=ok code=0 epoch={epoch} count=32 slots={anon} "
           "isolated=0xffffffff pageout=0xffffffff reclaimed=0x00000000 recent=0x00000000 "
           "confirmed=0 rejected=0 reason=charge pending=32 pageout_unreclaimed=32 "
           "run_index=0 run_count=2")
    yield (f"DONE status=ok code=0 epoch={epoch} count=32 slots={files} "
           "isolated=0xffffffff pageout=0x00000000 reclaimed=0xffffffff recent=0x00000000 "
           "confirmed=32 rejected=0 reason=charge run_index=1 run_count=2 withdrawn=0")
    yield (f"DRAIN status=ok code=0 epoch={epoch} count=32 slots={anon} "
           "isolated=0xffffffff pageout=0x00000000 reclaimed=0xffffffff recent=0x00000000 "
           "charge_confirmed=32 drain_confirmed=32 unreclaimed=0 rejected=0 reason=drain")


def verify_wave_daemon(lines, mode, cold, native_file_mask):
    """Check stderr followed by stdout. Return offered masks, including canceled ones.

    The caller establishes native file losses separately from the two snapshots.
    All four return masks use page numbers within their respective 256-page mapping.
    """
    require(mode in ("burst", "early", "paced") and type(cold) is int and cold in (0, 1),
            "invalid wave case")
    burst = mode == "burst"
    require(type(native_file_mask) is int and 0 <= native_file_mask < 1 << 256
            and bool(native_file_mask) == burst, "unexpected native file losses")
    base = 128 * cold
    pool = set(range(base, base+128))
    native_cold = {i for i in pool if native_file_mask & (1 << i)}
    lost = native_file_mask.bit_count()
    lost_hot = lost - len(native_cold)
    stderr = []
    stdout = ["READY status=ok window=4 ring_fd=3 interval_ms=250 hold_ms=3000 swappiness=201 "
              f"batch=32 slots=16384 mode=anon drain=1 drain_ms={25 if mode == 'early' else 300} "
              "swap_file=32"]
    masks = []
    anon_pool, file_pool = pool.copy(), pool.copy()
    for epoch, status in enumerate(("warmup", "warmup", "need_aging", "ok", "ok"), 1):
        first, last = epoch == 1, epoch == 5
        young = 512 if first else 256 - (lost_hot if last else 0)
        unknown = 64 + lost if last else 0
        # ACCESS_SAMPLE.available counts only the anonymous target type.
        stderr.append(f"ACCESS_SAMPLE source=pte epoch={epoch} young={young} unknown={unknown} "
                      f"fresh={512 if first else 0} available={0 if first else len(anon_pool)} "
                      "missed=0 gap=0 overflows=0 refaults=0")
        generation = max(0, epoch-3)
        minimum = 2 if epoch >= 3 else 0
        picks = "-"
        if generation:
            ordered = []
            for kind, candidates in enumerate((anon_pool, file_pool)):
                seed = 159 + 2*(epoch-4) + kind
                n = len(candidates)
                chosen = draw(candidates, seed, 32)
                stderr.append(f"ACCESS_TIE source=pte epoch={epoch} seed={seed} type={kind} "
                              f"generation={generation if kind else 2} scanned={n} tie={n} "
                              "drawn=32 nominated=32 budget=32")
                masks.append(sum(1 << i for i in chosen))
                ordered.append(csv(kind*SLOT + i for i in chosen))
                candidates.difference_update(chosen)
            if not last:
                require(native_cold <= file_pool, "native losses overlap first file DONE")
                file_pool.difference_update(native_cold)
            picks = ",".join(ordered)
        stdout.append(f"SAMPLE status=ok errno=0 sample={epoch} epoch={epoch} nid=0 full={int(first)} "
                      f"anon_pages=256 file_pages=256 anon_present={224 if last else 256} "
                      f"file_present={224-lost if last else 256} young={young} "
                      f"invalidated={lost if last else 0} tracked={512-unknown} gap=0 "
                      f"aged={int(bool(generation))} max_seq={3+generation} min_anon={minimum} "
                      f"min_file={generation} nr_gens={4+generation-minimum} "
                      f"picks={64 if generation else 0} slots={picks} upm={status}")
        if generation:
            stdout.extend(_receipts(epoch, *ordered, canceled=last and burst))

    expected = stderr + stdout
    require(len(lines) == len(expected) + 1, "missing or extra wave daemon record")
    for i, row in enumerate(expected):
        require(lines[i] == row, f"incorrect {row.split()[0]} at wave daemon line {i+1}")
    runs = 1 if burst else 2
    # Empty polling wakeups are scheduling-dependent. All settlement counts are exact.
    end = re.fullmatch(r"EXIT status=ok reason=max_dones samples=5 armed=4 dones=4 "
                       rf"canceled={4-2*runs} confirmed={64*runs} rejected={128-64*runs} "
                       r"resets=0 resyncs=0 empty_wakeups=(0|[1-9][0-9]{0,19}) "
                       rf"charge_confirmed={32*runs} drain_runs={runs} drain_confirmed={32*runs} "
                       r"drain_unreclaimed=0", lines[-1])
    require(end and int(end[1]) <= MASK, "incorrect wave daemon settlement")
    return tuple(masks)
