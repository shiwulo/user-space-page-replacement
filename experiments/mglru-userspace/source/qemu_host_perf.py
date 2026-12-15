#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Single-boot q35 launcher for the fixed host Linux perf experiment."""
import json
import os
from pathlib import Path
import re
import signal
import socket
import struct
import subprocess
import sys

LOW, SIZE = 1 << 20, 2 << 30
CHECKS = (LOW, LOW + 4095, LOW + 4096, SIZE // 2, SIZE - 4096, SIZE - 1)
RESULT = (r"RESULT {i} samples=\d+ exact=\d+ nonzero=\d+ ram=\d+ lost=\d+ "
          r"overflow=\d+ err=\d+ cycles=\d+ cycles_err=\d+ sent=\d+ pages=[0-9a-f]*\n")
MAX_SAMPLES = (256 << 10) // 24  # host-vcpu-perf.c ring and TID + ADDR layout
MAX_PAGES = 32
TAGGED_FEEDS = ("host-shadow", "host-protect")


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def hva_to_gpa(base, address, length=1):
    """Only for a verified, stable layout, never for GVA or host PA."""
    offset = address - base
    if not (0 < base and base + SIZE <= 1 << 64 and
            LOW <= offset < SIZE and 0 < length <= SIZE - offset):
        return None
    return offset


def mapped_hva(hmp, gpa):
    raw = hmp(f"gpa2hva 0x{gpa:x}").strip()
    m = re.fullmatch(r"Host virtual address for (0x[0-9a-f]+) \(upager\.ram\) is "
                     r"(0x[0-9a-f]+)", raw)
    require(m and int(m[1], 16) == gpa, "RAM mapping identity")
    return int(m[2], 16)


def check_layout(hmp):
    blocks = [x.split() for x in hmp("info ramblock").splitlines()
              if x.split()[:1] == ["upager.ram"]]
    require(len(blocks) == 1 and blocks[0][-1] == "rw", "RAMBlock identity")
    used, total, base = (int(x, 16) for x in blocks[0][-4:-1])
    require(used == total == SIZE and base and not base % 4096, "RAMBlock geometry")
    views = re.split(r"(?m)^FlatView #\d+", hmp("info mtree -f"))
    views = [v for v in views if ' AS "memory", root: system' in v]
    require(len(views) == 1, "missing or ambiguous system view")
    spans = []
    for line in views[0].splitlines():
        if "upager.ram" not in line:
            continue
        m = re.fullmatch(r" +([0-9a-f]+)-([0-9a-f]+) \(prio 0, (ram|rom)\): "
                         r"upager\.ram(?: @([0-9a-f]+))?(?: KVM)?\s*", line)
        require(m, "unexpected memory alias")
        lo, end, off = int(m[1], 16), int(m[2], 16) + 1, int(m[4] or "0", 16)
        require(lo == off and lo < end <= SIZE, "nonlinear RAM mapping")
        if end > LOW:
            require(m[3] == "ram", "non-writable RAM")
            spans.append((max(LOW, lo), end))
    require(spans == [(LOW, SIZE)], "split RAM or mapping hole")
    for point in CHECKS:
        require(hva_to_gpa(base, mapped_hva(hmp, point)) == point, "RAM offset round trip")
    return base


class Qmp:
    def __init__(self, process):
        self.p = process
        require("QMP" in self.read(), "QMP greeting")
        self.call("qmp_capabilities")

    def read(self):
        line = self.p.stdout.readline(1 << 20)
        require(line.endswith(b"\n"), "QMP channel closed")
        return json.loads(line)

    def call(self, command, **args):
        self.p.stdin.write(json.dumps(dict(execute=command, arguments=args)).encode() + b"\n")
        self.p.stdin.flush()
        while True:
            message = self.read()
            if "event" not in message:
                require("return" in message, "QMP command failed")
                return message["return"]

    def hmp(self, line):
        return self.call("human-monitor-command", **{"command-line": line})

    def hmp_many(self, lines):
        """Queue a bounded set of independent reverse lookups in one write."""
        require(len(lines) <= MAX_PAGES, "too many lookups")
        if not lines:
            return {}
        pending = dict(enumerate(lines))
        requests = [dict(execute="human-monitor-command", id=i,
                         arguments={"command-line": line}) for i, line in pending.items()]
        self.p.stdin.write(b"".join(json.dumps(r).encode() + b"\n" for r in requests))
        self.p.stdin.flush()
        replies = {}
        while pending:
            message = self.read()
            if "event" in message:
                continue
            i = message.get("id")
            require(type(i) is int and i in pending and isinstance(message.get("return"), str),
                    "unexpected reverse lookup reply")
            replies[pending.pop(i)] = message["return"]
        return replies


def read_guest(peer, expected):
    require(peer.readline(64) == expected.encode() + b"\n", "unexpected guest perf request")


def tagged_result(stream, hmp, base, window, batch=None):
    """Turn one helper byte audit into bounded (guest PFN, slot) hints."""
    require(window in (1, 2), "invalid tag window")
    times = re.fullmatch(rb"TIMES (\d+) (\d+)\n", stream.readline(64))
    require(times and 0 < int(times[1]) < int(times[2]) < 1 << 64, "invalid perf timing")
    audit = stream.readline(6 + 17 * MAX_SAMPLES)
    require(re.fullmatch(rb"AUDIT(?: [0-9a-f]{16})*\n", audit), "invalid address audit")
    result = stream.readline(512)
    require(re.fullmatch(RESULT.format(i=window).encode(), result), "invalid perf result")
    prefix, suffix = result.split(b" sent=")
    data = {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", prefix.decode())}
    addresses = audit.split()[1:]
    require(max(data.values()) < 1 << 64 and data["exact"] <= data["samples"] and
            len(addresses) == data["ram"] <= data["nonzero"] <= data["samples"] <= MAX_SAMPLES,
            "inconsistent perf accounting")
    clean = (data["exact"] == data["samples"] and
             not any(data[k] for k in ("lost", "overflow", "err", "cycles_err")))
    first = 0xa00 + (window - 1) * 256
    pages, pairs = {}, {}
    for raw in addresses:
        hva = int(raw, 16)
        gpa = hva_to_gpa(base, hva)
        require(gpa is not None, "invalid RAM sample")
        pfn, offset = divmod(gpa, 4096)
        # The helper limits its unfiltered page list independently. A valid
        # tagged load can occur after 32 unrelated pages in the same audit.
        if clean and len(pages) < MAX_PAGES:
            pages[pfn] = None
        slot = offset - first
        if clean and data["cycles"] and 0 <= slot < 256 and len(pairs) < MAX_PAGES:
            pairs[pfn, slot] = hva
    expected = b"".join(b"%05x" % page for page in pages)
    require(suffix == b"%d pages=%s\n" % (len(pages), expected), "helper page mismatch")
    if batch is not None:
        lines = [f"gpa2hva {hva - base:#x}" for hva in pairs.values()]
        replies = batch(lines)
        require(set(replies) == set(lines), "missing reverse lookup reply")
        hmp = replies.__getitem__
    for (pfn, slot), hva in pairs.items():
        gpa = pfn * 4096 + first + slot
        require(mapped_hva(hmp, gpa) == hva, "tagged byte round trip")
    payload = b"".join(b"%05x%02x" % pair for pair in pairs)
    return prefix + b" sent=%d pages=%s\n" % (len(pairs), payload)


def forward(proc, peer, command, pattern, log, *, tagged=None):
    proc.stdin.write(command.encode() + b"\n")
    proc.stdin.flush()
    reply = tagged_result(proc.stdout, *tagged) if tagged else proc.stdout.readline(512)
    require(len(reply) <= 512, "oversized host perf response")
    require(re.fullmatch(pattern, reply.decode("ascii")), "invalid host perf response")
    log.write(reply.split(b" pages=", 1)[0].rstrip(b"\n") + b"\n")
    log.flush()
    peer.write(reply)
    peer.flush()
    return reply


def rotation_enabled(argv=None):
    mode = os.getenv("UPAGER_ROTATE", "")
    if not mode:
        return False
    require(mode in ("minute", "quick"), "unknown rotation mode")
    require(os.getenv("UPAGER_ACCESS_FEED") in TAGGED_FEEDS, "rotation requires tagged feed")
    if argv is not None:
        require(argv.count("-machine") == 1 and "-accel" not in argv and
                argv.index("-machine") + 1 < len(argv) and
                [opt for opt in argv[argv.index("-machine") + 1].split(",")
                 if opt.startswith("accel=")] == ["accel=tcg"], "rotation requires TCG")
    return True


def sample_round(machine, peer, helper, log, tgid, tagged, previous):
    read_guest(peer, "OPEN 1")
    # The guest supplies no TID, event, addresses, file paths or QMP commands.
    vcpu = [c["thread-id"] for c in machine.call("query-cpus-fast") if c["cpu-index"] == 0]
    require(len(vcpu) == 1 and vcpu[0] != tgid, "vCPU identity")
    base = check_layout(machine.hmp)
    require(previous is None or previous == base, "RAM layout changed between rounds")
    with subprocess.Popen(helper, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as monitor:
        try:
            ready = forward(monitor, peer, f"SETUP {tgid} {vcpu[0]} {base}", r"READY errno=\d+\n", log)
            if ready != b"READY errno=0\n":
                return None
            for i in (1, 2):
                for op in ("START", "STOP"):
                    cmd = f"{op} {i}"
                    read_guest(peer, cmd)
                    pattern = f"STARTED {i}\n" if op == "START" else RESULT.format(i=i)
                    audit = (machine.hmp, base, i, machine.hmp_many) if tagged and op == "STOP" else None
                    forward(monitor, peer, cmd, pattern, log, tagged=audit)
            require(monitor.wait(3) == 0, "host perf helper failed")
            if tagged:
                # The ACK confirms the guest UART drained the final response.
                read_guest(peer, "ACK 2")
                log.write(b"ACK 2\n")
                log.flush()
        finally:
            if monitor.poll() is None:
                monitor.terminate()
    require(check_layout(machine.hmp) == base, "RAM layout changed")
    return base


def session(machine, conn, helper):
    rounds = 3 if rotation_enabled() else 1
    tagged = os.getenv("UPAGER_ACCESS_FEED") in TAGGED_FEEDS
    tgid, _, _ = struct.unpack("3i", conn.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
    conn.settimeout(90 if rounds > 1 else 40)
    # Keep one buffered stream so the next OPEN cannot be lost to read-ahead.
    with conn.makefile("rwb") as peer, open("host-perf.log", "xb") as log:
        base = None
        for _ in range(rounds):
            base = sample_round(machine, peer, helper, log, tgid, tagged, base)
            if base is None:
                require(rounds == 1, "rotation helper unavailable")
                return  # let the guest finish the PTE control
        Path("qemu-ram.json").write_text(json.dumps(
            dict(bytes=SIZE, backend="upager.ram", excluded_low_bytes=LOW, checks_per_pass=len(CHECKS),
                 passes=2 * rounds, stable=True, linear=True, vcpu=0), sort_keys=True) + "\n", encoding="ascii")


def main(argv, run_session=session):
    rotating = rotation_enabled(argv)
    require(not rotating or run_session is session, "unexpected rotation handler")
    require(not Path.cwd().stat().st_mode & 0o077, "private run directory required")
    require(argv.count("-serial") == 1 and argv[argv.index("-serial") + 1] == "stdio",
            "dedicated second serial port required")
    require("-qmp" not in argv, "QMP already in use")
    helper = [str(Path.cwd() / "host-vcpu-perf")]
    if os.getenv("UPAGER_HOST_PERF_SUDO") == "1":
        helper = ["sudo", "-n", "--"] + helper
    serial = Path("guest.serial")
    serial.touch(mode=0o600, exist_ok=False)
    argv[argv.index("-serial") + 1] = "file:" + serial.name
    argv += ["-name", "guest=upager,debug-threads=on", "-qmp", "stdio",
             "-chardev", "socket,id=perf,path=perf.sock,server=off", "-serial", "chardev:perf"]
    if os.getenv("UPAGER_ACCESS_PATH") == "1":
        # The perf socket owns ttyS1. Keep the private kernel log on ttyS2.
        dump = Path("access.dump")
        dump.touch(mode=0o600, exist_ok=False)
        argv += ["-serial", "file:" + dump.name]
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as server:
        server.bind("perf.sock")
        server.listen(1)
        server.settimeout(10)
        try:
            with subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as p:
                try:
                    machine = Qmp(p)
                    with server.accept()[0] as peer:
                        run_session(machine, peer, helper)
                        require(p.wait(90 if rotating else 25) == 0, "guest failed")
                finally:
                    if p.poll() is None:
                        p.terminate()
        finally:
            Path("perf.sock").unlink(missing_ok=True)
            sys.stdout.buffer.write(serial.read_bytes())


def timeout(signum, frame):
    raise TimeoutError("host perf session deadline")


if __name__ == "__main__":
    signal.signal(signal.SIGALRM, timeout)
    signal.alarm(240 if os.getenv("UPAGER_ROTATE") else 85)
    try:
        main(sys.argv[1:])
    except (ValueError, OSError, subprocess.SubprocessError) as exc:
        sys.exit(f"host perf session failed: {exc}")
