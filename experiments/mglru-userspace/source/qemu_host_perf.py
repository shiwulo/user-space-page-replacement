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
        raw = hmp(f"gpa2hva 0x{point:x}").strip()
        m = re.fullmatch(r"Host virtual address for (0x[0-9a-f]+) \(upager\.ram\) is "
                         r"(0x[0-9a-f]+)", raw)
        require(m and int(m[1], 16) == point and hva_to_gpa(base, int(m[2], 16)) == point,
                "RAM offset round trip")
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


def read_guest(peer, expected):
    require(peer.readline(64) == expected.encode() + b"\n", "unexpected guest perf request")


def forward(proc, peer, command, pattern, log):
    proc.stdin.write(command.encode() + b"\n")
    proc.stdin.flush()
    reply = proc.stdout.readline(512)
    require(re.fullmatch(pattern, reply.decode("ascii")), "invalid host perf response")
    log.write(reply.split(b" pages=", 1)[0].rstrip(b"\n") + b"\n")
    log.flush()
    peer.write(reply)
    peer.flush()
    return reply


def session(machine, conn, helper):
    tgid, _, _ = struct.unpack("3i", conn.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
    conn.settimeout(40)
    with conn.makefile("rwb") as peer, open("host-perf.log", "xb") as log:
        read_guest(peer, "OPEN 1")
        # The guest supplies no TID, event, addresses, file paths or QMP commands.
        vcpu = [c["thread-id"] for c in machine.call("query-cpus-fast") if c["cpu-index"] == 0]
        require(len(vcpu) == 1 and vcpu[0] != tgid, "vCPU identity")
        base = check_layout(machine.hmp)
        with subprocess.Popen(helper, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as monitor:
            try:
                ready = forward(monitor, peer, f"SETUP {tgid} {vcpu[0]} {base}", r"READY errno=\d+\n", log)
                if ready != b"READY errno=0\n":
                    return  # let the guest finish the PTE control
                for i in (1, 2):
                    for op in ("START", "STOP"):
                        cmd = f"{op} {i}"
                        read_guest(peer, cmd)
                        pattern = f"STARTED {i}\n" if op == "START" else RESULT.format(i=i)
                        forward(monitor, peer, cmd, pattern, log)
                require(monitor.wait(3) == 0, "host perf helper failed")
            finally:
                if monitor.poll() is None:
                    monitor.terminate()
        require(check_layout(machine.hmp) == base, "RAM layout changed")
        Path("qemu-ram.json").write_text(json.dumps(
            dict(bytes=SIZE, backend="upager.ram", excluded_low_bytes=LOW, checks_per_pass=len(CHECKS),
                 passes=2, stable=True, linear=True, vcpu=0), sort_keys=True) + "\n", encoding="ascii")


def main(argv, run_session=session):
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
                    require(p.wait(25) == 0, "guest failed")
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
    signal.alarm(85)
    try:
        main(sys.argv[1:])
    except (ValueError, OSError, subprocess.SubprocessError) as exc:
        sys.exit(f"host perf session failed: {exc}")
