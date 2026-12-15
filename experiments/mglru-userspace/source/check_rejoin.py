# SPDX-License-Identifier: GPL-2.0
"""Join successful resident inventories with their asynchronous LRU work."""
import re

from check_access import MASK, require
from check_access_path import stack

FRAMES = ("upager_lru_rejoin_local", "ub_rejoin_cpu", "process_scheduled_works", "worker_thread")
WORKQUEUE = "Workqueue: mm_percpu_wq ub_rejoin_cpu"
FLAG = "upager_lru_rejoin"
PREFIX = "vmscan: UP_REJOIN "


def _recovery(samples, pace, wave, epoch, gap, period):
    """One complete interval must separate a new identity from a cold vote."""
    frame = period // 250
    base = (wave - 1) * frame
    total = wave * 32
    expected = (
        # young, unknown, fresh, available, cumulative refault hits
        (512, gap, 32 - gap, 0, total - gap),
        (128, 0, gap, 128 - gap, total),
        (128, 0, 0, 128, total),
    )
    prior_tick = None
    for offset, (young, unknown, fresh, available, refs) in enumerate(expected):
        seq = epoch + offset + 1
        require(samples[seq - 1] ==
                f"ACCESS_SAMPLE source=pte epoch={seq} young={young} unknown={unknown} "
                f"fresh={fresh} available={available} missed=0 gap=0 overflows=0 refaults={refs}",
                f"incorrect LRU recovery at epoch {seq}")
        row = re.fullmatch(rf"PACE epoch={seq} tick=([0-9]+) at_ns=[0-9]+ low=[0-9]+ high=[0-9]+",
                           pace[seq - 1])
        require(row, f"missing recovery tick at epoch {seq}")
        tick = int(row[1]) - base
        require(16 <= tick <= 18 if prior_tick is None else tick == prior_tick + 1,
                f"late or skipped LRU recovery at epoch {seq}")
        prior_tick = tick


def _work(dump, start, finish, wave, cgid, seq, gap, mask):
    key = f"id={wave} cgid={cgid} seq={seq}"
    task = re.fullmatch(rf"{PREFIX}start {key} missing={gap} slots=([0-9,]+)", dump[start])
    require(task, "wrong LRU work request")
    slots = task[1].split(",")
    require(len(slots) == gap and all(re.fullmatch(r"0|[1-9][0-9]{0,2}", x) for x in slots),
            "invalid LRU slot list")
    slots = list(map(int, slots))
    require(slots == sorted(set(slots)) and slots[-1] < 256 and
            all(mask & (1 << slot) for slot in slots), "LRU slots differ from the reclaimed batch")
    completed = re.fullmatch(
        rf"{PREFIX}finish {key} moved={gap} batches=1 last_cpu=0 kept=(0|[1-9][0-9]?) "
        rf"elapsed_ns=([1-9][0-9]{{0,19}}) slots={task[1]}",
        dump[finish])
    require(completed and gap + int(completed[1]) < 31 and int(completed[2]) <= MASK,
            "incomplete or mismatched LRU work")
    trace = dump[start + 1:finish]
    queues = [line for line in trace if "Workqueue:" in line]
    if wave == 1:
        # The guest inlines process_one_work. The shared unwinder ignores
        # guessed '?' entries, including a later copy of process_scheduled_works.
        stack(trace, FRAMES)
        require(queues == [WORKQUEUE] and trace.index(WORKQUEUE) <
                next(i for i, line in enumerate(trace) if line.strip() == "Call Trace:"),
                "wrong LRU workqueue")
    else:
        require(not queues and not any("Call Trace:" in line for line in trace),
                "unexpected repeated LRU stack")
    return int(completed[2])


def verify_rejoin(serial, dump, result, mode):
    """After resident and path validation, return work durations, or [] for controls."""
    require(type(mode) is int and mode in (0, 1), "invalid LRU rejoin mode")
    commands = [x for x in dump if x.startswith("Kernel command line:")]
    require(len(commands) == 1, "missing or repeated kernel command line")
    flags = [x for x in commands[0].split() if x.partition("=")[0].replace("-", "_") == FLAG]
    require(flags == [f"{FLAG}={mode}"] or (mode == 0 and not flags), "wrong LRU rejoin flag")
    records = [i for i, line in enumerate(dump) if "UP_REJOIN" in line]
    require(not any("UP_REJOIN" in line for line in serial), "misplaced LRU record")
    if not mode:
        require(not records, "unexpected LRU work while disabled")
        return []

    missing = result.get("missing")
    require(isinstance(missing, list) and missing and
            all(type(n) is int and 0 <= n <= 32 for n in missing) and
            result.get("drain") in (0, 1) and result.get("refs") == 96,
            "incomplete resident refault accounting")
    if result["drain"] or not any(missing):
        require(not records and not any(missing), "LRU work or missing identity in control")
        return []

    epochs, masks, period = result.get("epochs"), result.get("masks"), result.get("period")
    require(period in (8000, 60000) and isinstance(epochs, list) and len(epochs) == 3 and
            all(type(e) is int and 0 < e <= len(missing) - 3 for e in epochs) and
            epochs[0] + 3 < epochs[1] and epochs[1] + 3 < epochs[2] and
            isinstance(masks, list) and len(masks) == 3 and
            all(type(m) is int and 0 < m < 1 << 256 and m.bit_count() == 32 for m in masks),
            "invalid LRU wave metadata")
    # epochs are 1-based ARM sequences, and missing[e] is the first post-DONE sample.
    require([i for i, count in enumerate(missing) if count] == epochs,
            "expected one transient LRU gap immediately after each DONE")
    starts = [line for line in serial if line.startswith("RESIDENT_START ")]
    require(len(starts) == 1, "missing resident owner")
    ids = re.findall(r"(?:^| )cgid=([1-9][0-9]*)(?= |$)", starts[0])
    require(len(ids) == 1 and int(ids[0]) <= MASK, "invalid cgroup ID")
    cgid = int(ids[0])
    samples = [line for line in serial if line.startswith("ACCESS_SAMPLE ")]
    pace = [line for line in serial if line.startswith("PACE ")]
    inventory = [i for i, line in enumerate(dump) if "UP_INVENTORY" in line]
    require(len(samples) == len(pace) == len(missing) and len(inventory) == 7 and len(records) == 6,
            "missing or extra LRU work, inventory or samples")
    durations = []
    for wave, (epoch, mask) in enumerate(zip(epochs, masks), 1):
        gap = missing[epoch]
        _recovery(samples, pace, wave, epoch, gap, period)
        start, finish = records[2 * wave - 2:2 * wave]
        before, after = inventory[2 * wave - 1:2 * wave + 1]
        require(before < start < finish < after, "LRU work outside its inventory interval")
        for offset, (pos, count) in enumerate(((before, gap), (after, 0))):
            require(dump[pos] == f"vmscan: UP_INVENTORY event={2 * wave + offset} "
                    f"cgid={cgid} seq={epoch+1+offset} pages=256 eligible={256-count} off_lru={count}",
                    "LRU work and kernel inventory disagree")
        durations.append(_work(dump, start, finish, wave, cgid, epoch + 1, gap, mask))
    return durations
