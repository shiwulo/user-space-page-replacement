#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Observe three alternating epochs. Only the local controller stores raw records."""
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import signal
import socket
import struct
import subprocess
import sys
import time

from qemu_host_perf import (RESULT, check_layout, forward, hva_to_gpa, main,
                            read_guest, require, timeout)
from check_minute_raw import (CLOCK_FIELDS, LINE_LIMIT, PERF_FILE, PROOF_FILE, frame,
                              private_directory)


def private_output(name):
    fd = os.open(name, os.O_CREAT | os.O_EXCL | os.O_WRONLY | os.O_NOFOLLOW, 0o600)
    return os.fdopen(fd, "wb")


def save_line(proof, row):
    data = json.dumps(row, separators=(",", ":"), sort_keys=True).encode("ascii") + b"\n"
    require(len(data) <= LINE_LIMIT, "oversized window proof")
    proof.write(data)
    proof.flush()


def snapshot(machine):
    cpus = sorted([c["cpu-index"], c["thread-id"]] for c in machine.call("query-cpus-fast"))
    require(len(cpus) == 2 and [row[0] for row in cpus] == [0, 1] and
            cpus[0][1] != cpus[1][1], "vCPU identity")
    replies = {}

    def record(cmd):
        text = machine.hmp(cmd)
        require(len(text) <= 256 << 10, "oversized HMP layout")
        replies[cmd] = text
        return text

    base = check_layout(record)
    return base, dict(cpus=cpus, layout=replies)


def capture(stream, index, tgid, tid, base):
    header = stream.readline(256)
    if header.startswith(b"PERF_ERROR "):
        require(re.fullmatch(
            rb"PERF_ERROR window=" + str(index).encode() +
            rb" stage=(prepare|enable|stop) reason=(throttled|overflow|lost|invalid_record|perf|clock|cycles|inexact|empty)"
            rb" err=\d{1,4} cycles_err=\d{1,4} bytes=\d{1,6} samples=\d{1,5} lost=\d{1,20}"
            rb" overflow=[01] throttle=\d{1,5} unthrottle=\d{1,5}\n", header), "invalid perf failure")
        raise ValueError(header.decode("ascii").rstrip())
    size, length = frame(header, index, tgid, tid, base)[:2]
    attr = stream.read(size)
    counters = stream.read(32)
    clocks = stream.read(4 * 64)
    raw = stream.read(length)
    require(len(attr) == size and len(counters) == 32 and len(clocks) == 256 and len(raw) == length,
            "incomplete private perf window")
    return raw, dict(header=header.decode("ascii"), attr=attr.hex(), counters=counters.hex(),
                     clock=[dict(zip(CLOCK_FIELDS, mark)) for mark in struct.iter_unpack("<8Q", clocks)],
                     sha256=sha256(raw).hexdigest())


def audit(machine, base, frames, window, line, result, lookups=None):
    require(re.fullmatch(rb"AUDIT(?: [a-f0-9]{16})*\n", line), "address framing")
    require(re.fullmatch(RESULT.format(i=window).encode(), result), "result framing")
    data = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", result.split(b" pages=")[0].decode())}
    addresses = line.split()[1:]
    require(len(addresses) == data["ram"], "incomplete address audit")
    hits = [0] * 16
    pages = {}
    bad = 0
    for raw in addresses:
        hva = int(raw, 16)
        gpa = hva_to_gpa(base, hva)
        require(gpa is not None, "invalid RAM sample")
        text = machine.hmp(f"gpa2hva 0x{gpa:x}").strip()
        m = re.fullmatch(r"Host virtual address for (0x[0-9a-f]+) \(upager\.ram\) is (0x[0-9a-f]+)", text)
        require(m and int(m[1], 16) == gpa and int(m[2], 16) == hva, "byte round trip")
        if lookups is not None:
            require(len(text) <= 128, "oversized HMP lookup")
            lookups.append(text)
        pfn, offset = divmod(gpa, 4096)
        pages[pfn] = None
        if pfn in frames:
            slot = frames.index(pfn)
            hits[slot] += 1
            bad += offset != 19 + 197 * slot + 17 * ((window - 1) // 3)
    sent = list(pages)[:32]
    require(data["sent"] == len(sent) and result.endswith(
        b" pages=" + b"".join(b"%05x" % x for x in sent) + b"\n"), "page conversion mismatch")
    return (result.split(b" sent=")[0].decode() + f" roundtrips={len(addresses)} bad_offset={bad} "
            + "bins=" + ",".join(map(str, hits)))


def minute(machine, conn, helper):
    private_directory(Path.cwd())
    tgid, _, _ = struct.unpack("3i", conn.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
    conn.settimeout(55)
    with conn.makefile("rwb") as peer, open("minute.log", "xb") as log, \
            private_output(PERF_FILE) as perf, private_output(PROOF_FILE) as proof:
        read_guest(peer, "OPEN 1")
        base, initial = snapshot(machine)
        tid = initial["cpus"][0][1]
        require(tid != tgid, "vCPU identity")
        with subprocess.Popen(helper, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
            try:
                ready = forward(proc, peer, f"SETUP {tgid} {tid} {base}", r"READY errno=\d{1,4}\n", log)
                require(ready == b"READY errno=0\n", "perf setup failed " + ready.decode().strip())
                registration = peer.readline(128)
                require(re.fullmatch(rb"MAP(?: [0-9a-f]{5}){16}\n", registration), "registration")
                frames = [int(x, 16) for x in registration.split()[1:]]
                require(len(set(frames)) == 16 and 256 <= min(frames) <= max(frames) < 524288,
                        "invalid page list")
                start = time.monotonic_ns()
                save_line(proof, dict(version=2, peer_tgid=tgid, initial=initial, origin_ns=start,
                                      registration=registration.decode("ascii")))
                peer.write(b"MAPPED\n")
                peer.flush()
                for i in range(1, 10):
                    read_guest(peer, f"START {i}")
                    request = time.monotonic_ns()
                    current, before = snapshot(machine)
                    require(current == base and before["cpus"] == initial["cpus"], "old layout")
                    forward(proc, peer, f"START {i}", f"STARTED {i}\n", log)
                    read_guest(peer, f"STOP {i}")
                    proc.stdin.write(f"STOP {i}\n".encode())
                    proc.stdin.flush()
                    timing = re.fullmatch(rb"TIMES (\d+) (\d+)\n", proc.stdout.readline(64))
                    require(timing, "missing perf timing")
                    enabled, stopping = map(int, timing.groups())
                    raw, evidence = capture(proc.stdout, i, tgid, tid, base)
                    line = proc.stdout.readline(1 << 19)
                    result = proc.stdout.readline(512)
                    lookups = []
                    row = audit(machine, base, frames, i, line, result, lookups)
                    current, after = snapshot(machine)
                    require(current == base and after["cpus"] == initial["cpus"], "new layout")
                    perf.write(raw)
                    perf.flush()
                    save_line(proof, dict(evidence, before=before, after=after, lookups=lookups,
                                          audit_sha256=sha256(line).hexdigest(),
                                          result=result.decode("ascii"), request_ns=request,
                                          enabled_ns=enabled, stopping_ns=stopping))
                    log.write((f"{row} host_ns={request-start} enabled_ns={enabled-start} "
                               f"stopping_ns={stopping-start}\n").encode())
                    log.flush()
                    peer.write(b"RECORDED\n")
                    peer.flush()
                require(proc.wait(3) == 0, "perf helper")
                require(not proc.stdout.read(1), "trailing helper output")
                read_guest(peer, "DONE")
                log.write(f"FINISHED host_ns={time.monotonic_ns() - start}\n".encode())
                log.flush()
                peer.write(b"FINISHED\n")
                peer.flush()
            finally:
                if proc.poll() is None:
                    proc.terminate()


if __name__ == "__main__":
    signal.signal(signal.SIGALRM, timeout)
    signal.alarm(235)
    try:
        private_directory(Path.cwd())
        main(sys.argv[1:], minute)
    except (ValueError, OSError, subprocess.SubprocessError) as exc:
        sys.exit(f"minute session failed: {exc}")
