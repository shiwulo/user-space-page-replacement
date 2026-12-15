# SPDX-License-Identifier: GPL-2.0
"""Replay private x86-64 perf records and QMP responses without a live machine.

minute.perf concatenates the unmodified perf data for nine freshly opened
events. minute-proof.jsonl contains one registration and nine ordered window
records. No address, frame or process identifier is included in the summary.
"""
from hashlib import sha256
import json
import os
import re
import stat
import struct

from qemu_host_perf import check_layout

PERF_FILE = "minute.perf"
PROOF_FILE = "minute-proof.jsonl"
RING = 256 << 10
LINE_LIMIT = 2 << 20
SAMPLE = struct.Struct("<IHHIIQQ")  # perf_event_header, pid, tid, time, addr
WINDOWS = 9
MASK = (1 << 64) - 1
CLOCK_FIELDS = ("mono_lo", "tsc", "mono_hi", "capabilities", "time_zero",
                "time_mult", "time_shift", "seq")


class EvidenceError(ValueError):
    """Only fixed diagnostics with no source bytes, addresses or thread IDs."""


def require(ok, reason):
    if not ok:
        raise EvidenceError(reason)


def private_directory(run):
    st = run.lstat()
    require(stat.S_ISDIR(st.st_mode) and os.geteuid() == os.getuid() == st.st_uid != 0
            and not st.st_mode & 0o077, "non-root private run directory required")


def private_files(run):
    private_directory(run)
    for name, limit in ((PERF_FILE, WINDOWS * RING), (PROOF_FILE, (WINDOWS + 1) * LINE_LIMIT)):
        st = (run / name).lstat()
        require(stat.S_ISREG(st.st_mode) and st.st_nlink == 1 and st.st_uid == os.getuid()
                and stat.S_IMODE(st.st_mode) == 0o600 and 0 < st.st_size <= limit,
                "invalid private evidence permissions or size")


def frame(header, index, tgid, tid, base):
    require(re.fullmatch(rb"PERF2(?: (?:0|[1-9][0-9]{0,19})){10}\n", header),
            "missing or malformed perf frame")
    fields = list(map(int, header.split()[1:]))
    require(max(fields) < 1 << 64 and fields[:4] == [index, tgid, tid, base],
            "perf window or target mismatch")
    before, after, head, tail, size, cycles = fields[4:]
    require(size in (96, 104, 112, 120, 128, 136, 144) and tail == 0 and
            0 < head <= RING and head % SAMPLE.size == 0 and before < after and cycles,
            "invalid fresh perf ring")
    return size, head, before, after, cycles


def check_attr(text, size):
    # Linux x86-64 UAPI. Compare the entire structure including unused fields.
    # RAW, MEM_INST_RETIRED.ALL_LOADS, TID|TIME|ADDR, enabled/running/lost.
    attr = bytearray(size)
    flags = (1 | 1 << 5 | 1 << 6 | 2 << 15 | 1 << 20)
    struct.pack_into("<IIQQQQQ", attr, 0, 4, size, 0x81d0, 8191, 14, 19, flags)
    require(text == attr.hex(), "unexpected PEBS event configuration")


def clock_bounds(marks, before, enabled, stopping, after):
    """Translate all four ordered RDTSC reads using the event's own metadata."""
    require(type(marks) is list and len(marks) == 4, "missing clock brackets")
    points = []
    prior = before
    for i, m in enumerate(marks):
        require(type(m) is dict and m.keys() == set(CLOCK_FIELDS) and
                all(type(x) is int and 0 <= x <= MASK for x in m.values()), "invalid clock fields")
        lo, tsc, hi, caps, zero, mult, shift, seq = (m[k] for k in CLOCK_FIELDS)
        require(caps & 0x38 == 0x18 and 0 < mult < 1 << 32 and shift < 64 and
                seq < 1 << 32 and not seq & 1, "unsupported or torn clock metadata")
        require(prior <= lo <= hi <= (enabled if i < 2 else after),
                "invalid monotonic clock bracket")
        prior = stopping if i == 1 else hi
        # Full-width multiplication is equivalent to quotient and remainder
        # expansion in perf_event.h. time_zero can encode a negative offset.
        points.append((zero + ((tsc * mult) >> shift)) & MASK)
    start = points[0]
    inner_lo, inner_hi, end = ((x - start) & MASK for x in points[1:])
    require(0 < inner_lo < inner_hi < end < 1 << 63, "invalid perf clock order")
    return start, inner_lo, inner_hi, end


def read_line(proof, fields):
    data = proof.readline(LINE_LIMIT + 1)
    require(len(data) <= LINE_LIMIT and data.endswith(b"\n"), "incomplete proof")
    row = json.loads(data.decode("ascii"))
    require(type(row) is dict and row.keys() == set(fields.split()) and
            json.dumps(row, separators=(",", ":"), sort_keys=True).encode() + b"\n" == data,
            "noncanonical proof record")
    return row


def snapshot(row, tgid):
    require(type(row) is dict and row.keys() == {"cpus", "layout"}, "missing QMP evidence")
    cpus = row["cpus"]
    require(type(cpus) is list and len(cpus) == 2 and
            all(type(cpu) is list and len(cpu) == 2 and type(cpu[0]) is int and cpu[0] == i and
                type(cpu[1]) is int and 1 < cpu[1] < 1 << 31 for i, cpu in enumerate(cpus)) and
            len({tgid, cpus[0][1], cpus[1][1]}) == 3, "invalid vCPU threads")
    replies = row["layout"].copy()
    require(type(replies) is dict and all(type(v) is str for v in replies.values()),
            "invalid HMP evidence")
    base = check_layout(replies.pop)
    require(not replies and base + (2 << 30) <= 1 << 56, "ambiguous RAM evidence")
    return base, cpus


def stamp(row, key):
    value = row[key]
    require(type(value) is int and 0 < value < 1 << 64, "invalid proof time")
    return value


def replay_window(perf, row, window, context, previous, line, *, strict=False):
    tgid, base, cpus, frames, origin = context
    tid = cpus[0][1]
    require(snapshot(row["before"], tgid) == snapshot(row["after"], tgid) == (base, cpus),
            "vCPU or layout changed")
    size, length, before, after, cycles = frame(row["header"].encode("ascii"), window,
                                               tgid, tid, base)
    check_attr(row["attr"], size)
    require(re.fullmatch(r"[0-9a-f]{64}", row["counters"]), "bad counter bytes")
    loads, enabled_time, running_time, lost = struct.unpack("<QQQQ", bytes.fromhex(row["counters"]))
    require(loads and 0 < running_time <= enabled_time and not lost, "lost or inactive event")
    if strict:
        require(running_time == enabled_time, "multiplexed event")
    request, enabled, stopping = (stamp(row, k) for k in ("request_ns", "enabled_ns", "stopping_ns"))
    require(previous < request <= before <= enabled < stopping <= after,
            "invalid enable/disable boundaries")
    start, inner_lo, inner_hi, end = clock_bounds(row["clock"], before, enabled, stopping, after)
    raw = perf.read(length)
    require(len(raw) == length and sha256(raw).hexdigest() == row["sha256"],
            "truncated or changed perf window")
    lookups = row["lookups"]
    require(type(lookups) is list and len(lookups) <= length // SAMPLE.size, "extra HMP response")
    bins = [0] * 16
    pages = {}
    audit = sha256(b"AUDIT")
    nonzero = ram = edges = 0
    prior = 0
    for kind, misc, n, pid, thread, when, addr in SAMPLE.iter_unpack(raw):
        # Accept only exact host user samples. LOST(_SAMPLES), THROTTLE,
        # UNTHROTTLE and foreign record types all disqualify the window.
        require((kind, misc, n) == (9, 0x4002, SAMPLE.size), "unexpected perf record or mode")
        require((pid, thread) == (tgid, tid), "wrong sample thread")
        relative = (when - start) & MASK
        require(prior <= relative <= end, "out-of-order or out-of-window sample")
        prior = relative
        edge = not inner_lo <= relative <= inner_hi
        edges += edge
        nonzero += addr != 0
        gpa = addr - base
        if not (1 << 20) <= gpa < (2 << 30):
            continue
        require(ram < len(lookups), "missing HMP response")
        reply = re.fullmatch(r"Host virtual address for (0x[0-9a-f]+) \(upager\.ram\) is "
                             r"(0x[0-9a-f]+)", lookups[ram])
        require(reply and int(reply[1], 16) == gpa and int(reply[2], 16) == addr,
                "incorrect reverse mapping")
        audit.update(b" %016x" % addr)
        ram += 1
        pfn, offset = divmod(gpa, 4096)
        if len(pages) < 32:
            pages[pfn] = None
        if pfn in frames:
            # Non-workload loads in the enable/disable margins cannot
            # contribute to a hot-page hit, but still count as edges.
            if strict:
                require(not edge, "test page outside inner clock bounds")
            slot = frames.index(pfn)
            require(offset == 19 + 197 * slot + 17 * ((window - 1) // 3),
                    "unexpected workload byte")
            bins[slot] += 1
    audit.update(b"\n")
    require(ram == len(lookups) and audit.hexdigest() == row["audit_sha256"],
            "address audit mismatch")
    count = length // SAMPLE.size
    prefix = (f"RESULT {window} samples={count} exact={count} nonzero={nonzero} ram={ram} "
              f"lost=0 overflow=0 err=0 cycles={cycles} cycles_err=0")
    result = prefix + f" sent={len(pages)} pages=" + "".join(f"{p:05x}" for p in pages) + "\n"
    require(row["result"] == result, "helper counters or page conversion mismatch")
    require(line == prefix + f" roundtrips={ram} bad_offset=0 bins=" + ",".join(map(str, bins))
            + f" host_ns={request-origin} enabled_ns={enabled-origin} stopping_ns={stopping-origin}",
            "raw samples disagree with minute log")
    return after, count, edges, running_time != enabled_time


def verify_raw(run, host, *, strict=False):
    """Call after the normal minute verifier has validated the guest and clock grid."""
    private_files(run)
    lines = host.splitlines()
    stage = "registration"
    try:
        with (run / PERF_FILE).open("rb") as perf, (run / PROOF_FILE).open("rb") as proof:
            header = read_line(proof, "version peer_tgid initial origin_ns registration")
            tgid = header["peer_tgid"]
            require(type(header["version"]) is int and header["version"] == 2 and
                    type(tgid) is int and 1 < tgid < 1 << 31, "invalid peer identity")
            origin = stamp(header, "origin_ns")
            base, cpus = snapshot(header["initial"], tgid)
            registration = header["registration"]
            require(re.fullmatch(r"MAP(?: [0-9a-f]{5}){16}\n", registration), "bad registration")
            frames = [int(s, 16) for s in registration.split()[1:]]
            require(len(set(frames)) == 16 and min(frames) >= 256 and max(frames) < 524288,
                    "invalid registered frames")
            context = tgid, base, cpus, frames, origin
            previous = origin
            total = edges = multiplexed = 0
            for i in range(1, WINDOWS + 1):
                stage = f"window {i}"
                row = read_line(proof, "header attr counters clock sha256 before after lookups audit_sha256 "
                                "result request_ns enabled_ns stopping_ns")
                previous, count, outside, mux = replay_window(
                    perf, row, i, context, previous, lines[2 * i], strict=strict)
                total += count
                edges += outside
                multiplexed += mux
            require(previous < origin + int(lines[-1].split("=")[-1]), "late disable")
            require(not proof.read(1) and not perf.read(1), "trailing raw evidence")
    except EvidenceError as exc:
        raise ValueError(f"private perf {stage} failed ({exc})") from None
    except (ValueError, TypeError, AttributeError, KeyError, IndexError, RecursionError):
        # Parsing errors can contain fragments of the private data.
        raise ValueError(f"private perf {stage} failed (invalid encoding or QMP data)") from None
    return total, edges, multiplexed
