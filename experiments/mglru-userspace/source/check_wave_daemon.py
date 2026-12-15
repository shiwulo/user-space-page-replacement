# SPDX-License-Identifier: GPL-2.0
"""Replay consecutive anonymous/file offers and ordered receipts in one daemon."""
import re

from check_access import MASK, SLOT, csv, draw, require

# Paired offers and DRAIN delay in milliseconds.
CASES = {"burst": (2, 300), "early": (2, 25), "paced": (2, 300),
         "four": (4, 25), "steady": (4, 300)}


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

    The caller establishes native file losses separately from the snapshots.
    Each offer returns anonymous then file masks relative to the 256-page mappings.
    """
    require(isinstance(mode, str) and mode in CASES and type(cold) is int and cold in (0, 1),
            "invalid wave case")
    waves, delay = CASES[mode]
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
              f"batch=32 slots=16384 mode=anon drain=1 drain_ms={delay} swap_file=32"]
    masks = []
    anon_pool, file_pool = pool.copy(), pool.copy()
    states = ("warmup", "warmup", "need_aging") + ("ok",)*waves
    for epoch, status in enumerate(states, 1):
        first = epoch == 1
        removed = 128 - len(anon_pool)
        invalidated = lost if epoch == 5 else 0
        young = 512 if first else 256 - (lost_hot if epoch == 5 else 0)
        unknown = 2*removed + invalidated
        # ACCESS_SAMPLE.available counts only the anonymous target type.
        stderr.append(f"ACCESS_SAMPLE source=pte epoch={epoch} young={young} unknown={unknown} "
                      f"fresh={512 if first else 0} available={0 if first else len(anon_pool)} "
                      "missed=0 gap=0 overflows=0 refaults=0")
        # Only epochs 4 and 5 age the window. The last full selection
        # advances both minima past the exhausted generations after nomination.
        aged = int(epoch in (4, 5))
        max_seq = min(5, max(3, epoch))
        min_anon = 2 if epoch >= 3 else 0
        min_file = max_seq-3
        picks = "-"
        if status == "ok":
            ordered = []
            for kind, candidates in enumerate((anon_pool, file_pool)):
                seed = 159 + 2*(epoch-4) + kind
                n = len(candidates)
                if epoch == 7:
                    # order_candidates sorts by score then cookie. With no
                    # split at the cutoff, rd_log_tie still records its seed.
                    require(n == 32, "incomplete final cold group")
                    chosen = sorted(candidates)
                    tie = drawn = 0
                else:
                    chosen = draw(candidates, seed, 32)
                    tie, drawn = n, 32
                stderr.append(f"ACCESS_TIE source=pte epoch={epoch} seed={seed} type={kind} "
                              f"generation={min_file if kind else min_anon} scanned={n} tie={tie} "
                              f"drawn={drawn} nominated=32 budget=32")
                masks.append(sum(1 << i for i in chosen))
                ordered.append(csv(kind*SLOT + i for i in chosen))
                candidates.difference_update(chosen)
            if epoch == 4:
                require(native_cold <= file_pool, "native losses overlap first file DONE")
                file_pool.difference_update(native_cold)
            if epoch == 7:
                min_anon = min_file = max_seq-1
            picks = ",".join(ordered)
        stdout.append(f"SAMPLE status=ok errno=0 sample={epoch} epoch={epoch} nid=0 full={int(first)} "
                      f"anon_pages=256 file_pages=256 anon_present={256-removed} "
                      f"file_present={256-removed-invalidated} young={young} "
                      f"invalidated={invalidated} tracked={512-unknown} gap=0 "
                      f"aged={aged} max_seq={max_seq} min_anon={min_anon} "
                      f"min_file={min_file} nr_gens={max_seq-min_anon+1} "
                      f"picks={64 if status == 'ok' else 0} slots={picks} upm={status}")
        if status == "ok":
            stdout.extend(_receipts(epoch, *ordered, canceled=epoch == 5 and burst))

    expected = stderr + stdout
    require(len(lines) == len(expected) + 1, "missing or extra wave daemon record")
    for i, row in enumerate(expected):
        require(lines[i] == row, f"incorrect {row.split()[0]} at wave daemon line {i+1}")
    runs = waves - int(burst)
    # Empty polling wakeups are scheduling-dependent. All settlement counts are exact.
    end = re.fullmatch(rf"EXIT status=ok reason=max_dones samples={len(states)} "
                       rf"armed={2*waves} dones={2*waves} canceled={2*int(burst)} "
                       rf"confirmed={64*runs} rejected={64*int(burst)} "
                       r"resets=0 resyncs=0 empty_wakeups=(0|[1-9][0-9]{0,19}) "
                       rf"charge_confirmed={32*runs} drain_runs={runs} drain_confirmed={32*runs} "
                       r"drain_unreclaimed=0", lines[-1])
    require(end and int(end[1]) <= MASK, "incorrect wave daemon settlement")
    return tuple(masks)
