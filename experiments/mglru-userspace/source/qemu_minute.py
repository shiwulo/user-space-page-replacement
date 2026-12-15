#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Observe three alternating epochs. All address data stays in private pipes."""
import re
import signal
import socket
import struct
import subprocess
import sys
import time

from qemu_host_perf import (RESULT, check_layout, forward, hva_to_gpa, main,
                            read_guest, require, timeout)


def audit(machine, base, frames, window, line, result):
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
    tgid, _, _ = struct.unpack("3i", conn.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
    conn.settimeout(55)
    with conn.makefile("rwb") as peer, open("minute.log", "xb") as log:
        read_guest(peer, "OPEN 1")
        tids = [c["thread-id"] for c in machine.call("query-cpus-fast") if c["cpu-index"] == 0]
        require(len(tids) == 1 and tids[0] != tgid, "vCPU identity")
        base = check_layout(machine.hmp)
        with subprocess.Popen(helper, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
            try:
                forward(proc, peer, f"SETUP {tgid} {tids[0]} {base}", r"READY errno=0\n", log)
                registration = peer.readline(128)
                require(re.fullmatch(rb"MAP(?: [0-9a-f]{5}){16}\n", registration), "registration")
                frames = [int(x, 16) for x in registration.split()[1:]]
                require(len(set(frames)) == 16 and 256 <= min(frames) <= max(frames) < 524288,
                        "invalid page list")
                start = time.monotonic_ns()
                peer.write(b"MAPPED\n")
                peer.flush()
                for i in range(1, 10):
                    read_guest(peer, f"START {i}")
                    elapsed = time.monotonic_ns() - start
                    require(check_layout(machine.hmp) == base, "old layout")
                    forward(proc, peer, f"START {i}", f"STARTED {i}\n", log)
                    read_guest(peer, f"STOP {i}")
                    proc.stdin.write(f"STOP {i}\n".encode())
                    proc.stdin.flush()
                    timing = re.fullmatch(rb"TIMES (\d+) (\d+)\n", proc.stdout.readline(64))
                    require(timing, "missing perf timing")
                    enabled, stopping = (int(t) - start for t in timing.groups())
                    line = proc.stdout.readline(1 << 19)
                    result = proc.stdout.readline(512)
                    row = audit(machine, base, frames, i, line, result)
                    require(check_layout(machine.hmp) == base, "new layout")
                    log.write((f"{row} host_ns={elapsed} enabled_ns={enabled} "
                               f"stopping_ns={stopping}\n").encode())
                    log.flush()
                    peer.write(b"RECORDED\n")
                    peer.flush()
                require(proc.wait(3) == 0, "perf helper")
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
        main(sys.argv[1:], minute)
    except (ValueError, OSError, subprocess.SubprocessError) as exc:
        sys.exit(f"minute session failed: {exc}")
