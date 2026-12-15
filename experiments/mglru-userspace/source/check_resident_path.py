# SPDX-License-Identifier: GPL-2.0
"""Join three resident daemon batches to one guest's memory.max kernel trace."""
import re

from check_access import MASK, SLOT, require
from check_access_path import PREFIX, STACKS, stack, verify_claims
from check_mglru_ringd import ARMED_RE, DONE_RE


INVENTORY_STACK = ("ub_inventory_log", "ub_mglru_sample", "ub_ring_refresh",
                   "ub_ring_ioctl", "__x64_sys_ioctl")


def inventory(serial, dump, epochs, cgid, missing):
    """Replay ub_inventory_log's initial report and change-only logging."""
    command = next(line for line in dump if line.startswith("Kernel command line:"))
    require([field for field in command.split() if field.partition("=")[0] ==
             "upager_inventory_trace"] == ["upager_inventory_trace=1"], "inventory trace not enabled")
    starts = [line for line in serial if line.startswith("RESIDENT_START ")]
    require(type(cgid) is int and 0 < cgid <= MASK and len(starts) == 1 and
            [x for x in starts[0].split() if x.startswith("cgid=")] == [f"cgid={cgid}"],
            "resident cgroup mismatch")
    samples = [line for line in serial if line.startswith("ACCESS_SAMPLE")]
    require(isinstance(missing, list) and len(missing) == len(samples) >= epochs[-1] and
            all(type(n) is int and 0 <= n <= 256 for n in missing), "invalid inventory coverage")
    changes = []
    for seq, (line, n) in enumerate(zip(samples, missing), 1):
        require(re.fullmatch(rf"ACCESS_SAMPLE source=pte epoch={seq} young=\d+ unknown={n} "
                             r"fresh=\d+ available=\d+ missed=0 gap=0 overflows=0 refaults=\d+", line),
                f"missing or inconsistent inventory sample {seq}")
        if seq == 1 or n != missing[seq - 2]:
            changes.append((seq, n))
    events = [i for i, line in enumerate(dump) if "UP_INVENTORY" in line]
    # The kernel stops emitting after event 16, including further changes.
    require(len(events) == len(changes) and len(events) <= 16 and
            (len(events) < 16 or changes[-1][0] == len(samples)),
            "missing, extra or saturated inventory trace")
    # verify_claims already checked the four ordered path records per wave.
    path = [i for i, line in enumerate(dump) if line.startswith(PREFIX)]
    for event, (pos, (seq, n)) in enumerate(zip(events, changes), 1):
        require(dump[pos] == f"vmscan: UP_INVENTORY event={event} cgid={cgid} seq={seq} "
                f"pages=256 eligible={256 - n} off_lru={n}", f"inventory transition {event}")
        # A subsequent refresh can race the outer charge return, but the
        # claim is logged before DONE. A same-epoch refresh precedes ARM.
        require(pos > path[0] and all(pos < path[1 + i * 4] if seq <= epoch else
                                       pos > path[2 + i * 4] for i, epoch in enumerate(epochs)),
                "inventory out of order with ARM or claim")
    end = min(path[1], events[1]) if len(events) > 1 else path[1]
    stack(dump[events[0] + 1:end], INVENTORY_STACK)


def verify_resident_dump(serial, dump, epochs, cgid, missing, *, worker_stack=False):
    """Check the raw daemon stdout and first stacks. Return the bare boot UUID."""
    require(isinstance(epochs, list) and len(epochs) == 3 and
            all(type(n) is int and 0 < n <= MASK for n in epochs) and
            epochs[0] < epochs[1] < epochs[2], "expected three increasing positive epochs")
    require(not any(re.search(r"BUG:|Oops:|WARNING:|Kernel panic|messages dropped", line)
                    for line in serial), "guest diagnostic")
    rows = [line for line in serial if line.startswith(
        ("ARMED", "DONE", "DRAIN ", "MGLRU_RINGD_ARMED", "MGLRU_RINGD_DONE"))]
    require(len(rows) == 2 * len(epochs), "missing or extra batch records")
    done = []
    for epoch, arm, result in zip(epochs, rows[::2], rows[1::2]):
        a = ARMED_RE.fullmatch("MGLRU_RINGD_" + arm)
        d = DONE_RE.fullmatch("MGLRU_RINGD_" + result)
        require(a and d and a[1] == d[1] == str(epoch) and a[2] == d[2],
                "ARMED and DONE order, epoch or slots")
        fields = a[2].split(",")
        require(len(fields) == 32 and all(re.fullmatch(r"[1-9][0-9]{3,4}", x) for x in fields),
                "invalid file slots")
        slots = set(map(int, fields))
        require(len(slots) == 32 and min(slots) >= SLOT and max(slots) < 2 * SLOT,
                "duplicate or non-file slot")
        done.append(d)
    if worker_stack:
        # verify_rejoin has already verified this stack on the original
        # stream. Remove only its frame block from the charge unwinder.
        # Preserve all path records, command lines and diagnostics.
        events = [i for i, row in enumerate(dump) if "UP_REJOIN" in row]
        require(len(events) == 6, "worker trace boundaries")
        start, finish = events[:2]
        require(not any(re.search(r"UP_PATH|UP_INVENTORY|BUG:|Oops:|WARNING:|Kernel panic|"
                                  r"messages dropped|Kernel command line:|Linux version |UP_ACCESS_END", row)
                        for row in dump[start+1:finish]), "interleaved worker diagnostic")
        dump = dump[:start+1] + dump[finish:]
    require(sum(line.strip() == "Call Trace:" for line in dump) == len(STACKS) + 1,
            "unexpected number of first stacks")
    boot = verify_claims(serial, dump, epochs, done)
    inventory(serial, dump, epochs, cgid, missing)
    return boot.split()[1]
