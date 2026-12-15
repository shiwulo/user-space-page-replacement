# SPDX-License-Identifier: GPL-2.0
"""Offline only. Exercise both transport and replay using synthetic perf bytes."""
from contextlib import redirect_stdout
from hashlib import sha256
from io import BytesIO, StringIO
import json
import os
from pathlib import Path
import struct
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import MagicMock, Mock, patch
from xml.etree import ElementTree

from check_minute import NS, verify
from check_minute_raw import MASK, PERF_FILE, PROOF_FILE, RING, clock_bounds, private_directory
from plot_minute import plot
from qemu_minute import capture, minute
from test_minute import BASE, FRAMES, Monitor, records
from test_qemu_host_perf import replies

ORIGIN = 123456 * NS
TGID, TID = 1234, 4321
WIDTH = 20 * 32


def packet(i, t):
    """Eight named pages, two other RAM addresses, nine outside RAM and one zero."""
    epoch = (i - 1) // 3
    first = 8 if epoch == 1 else 0
    pages = FRAMES[first:first + 8] + [400, 401]
    addresses = [BASE + p * 4096 + 19 + 197 * (first + j) + 17 * epoch
                 for j, p in enumerate(pages)]
    addresses += [BASE + 1] * 8 + [BASE + (2 << 30), 0]
    # A negative, session-specific time_zero. TSC runs at twice the ns rate.
    zero = (-123_456_789) & MASK
    marks = b"".join(struct.pack("<8Q", t+d-1, 2*(t+d), t+d+1, 0x18, zero, 1, 1, 2)
                     for d in (12, 18, 52, 58))
    raw = b"".join(struct.pack("<IHHIIQQ", 9, 0x4002, 32, TGID, TID, (t+17+k+zero) & MASK, a)
                   for k, a in enumerate(addresses))
    attr = bytearray(144)
    struct.pack_into("<IIQQQQQ", attr, 0, 4, len(attr), 0x81d0, 8191, 14, 19, 0x110061)
    return (f"STARTED {i}\nTIMES {t+20} {t+50}\n"
            f"PERF2 {i} {TGID} {TID} {BASE} {t+10} {t+60} {len(raw)} 0 144 33\n".encode()
            + attr + struct.pack("<QQQQ", 200000, 30, 30, 0) + marks + raw
            + b"AUDIT" + b"".join(b" %016x" % addr for addr in addresses[:10]) + b"\n"
            + (f"RESULT {i} samples=20 exact=20 nonzero=19 ram=10 lost=0 overflow=0 err=0 "
               f"cycles=33 cycles_err=0 sent=10 pages=").encode()
            + b"".join(b"%05x" % p for p in pages) + b"\n")


def manifest(phase, names):
    Path("manifest." + phase).write_text("".join(
        f"{sha256(Path(n).read_bytes()).hexdigest()}  {n}\n" for n in names))


def fixture(seconds=3):
    peer = MagicMock()
    peer.getsockopt.return_value = struct.pack("3i", TGID, 1000, 1000)
    channel = peer.makefile.return_value.__enter__.return_value
    keys = b"".join(b"START %d\nSTOP %d\n" % (i, i) for i in range(1, 10))
    request = b"OPEN 1\nMAP" + b"".join(b" %05x" % p for p in FRAMES) + b"\n" + keys + b"DONE\n"
    channel.readline.side_effect = BytesIO(request).readline
    machine = Mock()
    machine.call.return_value = [{"cpu-index": 0, "thread-id": TID},
                                 {"cpu-index": 1, "thread-id": TID + 1}]
    layout = replies(BASE)
    machine.hmp.side_effect = lambda cmd: layout[cmd] if cmd in layout else Monitor(0).hmp(cmd)
    times = [ORIGIN + (2 * i + 1) * seconds * NS // 6 for i in range(9)]
    wire = b"READY errno=0\n" + b"".join(packet(i, t) for i, t in enumerate(times, 1))
    with patch("qemu_minute.subprocess.Popen") as popen, \
            patch("qemu_minute.time.monotonic_ns",
                  side_effect=[ORIGIN, *times, ORIGIN + 3 * seconds * NS]):
        proc = popen.return_value.__enter__.return_value
        proc.stdin, proc.stdout = BytesIO(), BytesIO(wire)
        proc.wait.return_value = proc.poll.return_value = 0
        minute(machine, peer, ["offline"])
    before = ["bzImage", "initrd.gz", "host-vcpu-perf", "root/init", "root/bin/access-minute",
              "root/bin/busybox"]
    Path("root/bin").mkdir(parents=True)
    for name in before:
        Path(name).touch()
    suffix = " quick" if seconds == 3 else ""
    Path("root/init").write_text(f"# UPAGER_MINUTE_RAW=1\n/bin/access-minute{suffix}\n")
    manifest("before", before)
    Path("serial.raw").write_text(records(seconds)[0])
    return b"".join(call.args[0] for call in channel.write.call_args_list)


@unittest.skipIf(os.getuid() == 0, "private recording is only available to non-root users")
class ReplayTest(unittest.TestCase):
    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.addCleanup(os.chdir, Path.cwd())
        os.chdir(temp.name)
        self.wire = fixture()
        self.raw = Path(PERF_FILE).read_bytes()
        self.rows = Path(PROOF_FILE).read_bytes()

    def replay(self):
        manifest("after", ["serial.raw", "minute.log", PERF_FILE, PROOF_FILE])
        with redirect_stdout(StringIO()) as summary:
            verify("quick", Path.cwd(), require_raw=True)
        return summary.getvalue()

    def replace(self, rows):
        Path(PROOF_FILE).write_text("".join(
            json.dumps(row, separators=(",", ":"), sort_keys=True) + "\n" for row in rows))

    def test_all_records_and_privacy(self):
        self.assertEqual(len(self.raw), 9 * WIDTH)
        summary = self.replay()
        self.assertIn("samples=180 edge_samples=9 multiplexed_windows=0", summary)
        self.assertIn("full_windows=9/9", summary)
        with redirect_stdout(StringIO()):
            verify("quick", Path.cwd(), require_all=True)
        self.assertIn("cold_hits=0 offset_errors=0 complete=1", summary)
        self.assertEqual(self.wire.count(b"RECORDED\n"), 9)
        for path in (Path(PERF_FILE), Path(PROOF_FILE)):
            self.assertEqual(path.stat().st_mode & 0o777, 0o600)
        public = summary.encode() + self.wire + Path("minute.log").read_bytes()
        for secret in (b"PERF2", b"MAP ", b" pages=", b"%05x" % FRAMES[0],
                       b"%x" % BASE, b"%d" % TID, b"%d" % TGID):
            self.assertNotIn(secret, public)

    def strict_recording(self):
        # Move the first workload sample onto the inclusive inner bound.
        # Leave one unrelated sample at the far edge of every window.
        rows = [json.loads(r) for r in self.rows.splitlines()]
        raw = bytearray(self.raw)
        for i, row in enumerate(rows[1:]):
            lo, hi = (row["clock"][j] for j in (1, 3))
            struct.pack_into("<Q", raw, i * WIDTH + 16, (lo["tsc"] // 2 + lo["time_zero"]) & MASK)
            struct.pack_into("<Q", raw, (i+1) * WIDTH - 16,
                             (hi["tsc"] // 2 + hi["time_zero"]) & MASK)
            row["sha256"] = sha256(raw[i*WIDTH:(i+1)*WIDTH]).hexdigest()
        Path(PERF_FILE).write_bytes(raw)
        self.replace(rows)
        return rows

    def test_strict_allows_only_unrelated_edge_samples(self):
        self.replay()
        # The original fixture hits all eight pages but uses the enable
        # margin for its first hit in each window.
        with self.assertRaisesRegex(ValueError, "window 1.*outside inner clock"):
            verify("quick", Path.cwd(), strict=True)
        self.strict_recording()
        self.replay()
        with redirect_stdout(StringIO()) as summary:
            verify("quick", Path.cwd(), strict=True)
        self.assertIn("edge_samples=9 multiplexed_windows=0 strict=1 edge_test_hits=0",
                      summary.getvalue())

    def test_strict_rejects_late_target(self):
        rows = self.strict_recording()
        # Set the last inner clock mark of window 6 immediately before
        # its eighth hit. Keep the records ordered and inside outer bounds.
        row = rows[6]
        row["clock"][2]["tsc"] = row["clock"][1]["tsc"] + 10
        self.replace(rows)
        self.replay()
        with self.assertRaisesRegex(ValueError, "window 6.*outside inner clock"):
            verify("quick", Path.cwd(), strict=True)

    def test_strict_rejects_multiplexed_window(self):
        rows = self.strict_recording()
        rows[9]["counters"] = struct.pack("<QQQQ", 200000, 30, 29, 0).hex()
        self.replace(rows)
        self.assertIn("multiplexed_windows=1", self.replay())
        with self.assertRaisesRegex(ValueError, "window 9.*multiplexed event"):
            verify("quick", Path.cwd(), strict=True)

    def test_minute_plot(self):
        self.replay()
        with self.assertRaisesRegex(ValueError, "launch mode"):
            plot(Path.cwd())
        with TemporaryDirectory() as tmp:
            here = Path.cwd()
            os.chdir(tmp)
            try:
                fixture(60)
                manifest("after", ["serial.raw", "minute.log", PERF_FILE, PROOF_FILE])
                svg = plot(Path.cwd())
                root = ElementTree.fromstring(svg)
                for i in range(9):
                    row = root.find(f".//*[@id='window-{i+1}']")
                    hits = [int(t.text) for t in row.findall("{*}text")]
                    expected = [1]*8 + [0]*8
                    self.assertEqual(hits, expected[::-1] if 3 <= i < 6 else expected)
                self.assertIn("九窗合計 72 筆", svg)
                self.assertNotIn(f"{BASE:x}", svg)
                Path(PERF_FILE).write_bytes(self.raw[:-32])
                manifest("after", ["serial.raw", "minute.log", PERF_FILE, PROOF_FILE])
                with self.assertRaises(ValueError):
                    plot(Path.cwd())
            finally:
                os.chdir(here)

    def test_mutated_records_with_updated_hashes(self):
        for offset, value in [(0, 2), (4, 1), (5, 0), (6, 24), (8, 77), (12, 88),
                              (16, 0), (24, 0), (32 + 16, 11)]:
            with self.subTest(offset=offset), self.assertRaises(ValueError):
                changed = bytearray(self.raw)
                changed[offset] = value
                rows = [json.loads(r) for r in self.rows.splitlines()]
                rows[1]["sha256"] = sha256(changed[:WIDTH]).hexdigest()
                self.replace(rows)
                Path(PERF_FILE).write_bytes(changed)
                self.replay()

    def test_mutated_evidence_with_updated_manifest(self):
        for key, change in [
            ("peer", lambda r: r[0].update(peer_tgid=TGID+1)),
            ("mapping", lambda r: r[0].update(registration="MAP 00001\n")),
            ("thread", lambda r: r[1]["after"]["cpus"][0].__setitem__(1, TID+3)),
            ("layout", lambda r: r[2]["before"]["layout"].pop("info ramblock")),
            ("attr", lambda r: r[1].update(attr="00" * 144)),
            ("lost", lambda r: r[1].update(counters=struct.pack("<QQQQ", 1, 1, 1, 1).hex())),
            ("reply", lambda r: r[3]["lookups"].reverse()),
            ("header", lambda r: r[4].update(header=r[3]["header"])),
            ("time", lambda r: r[6].update(enabled_ns=r[6]["stopping_ns"])),
            ("clock cap", lambda r: r[1]["clock"][0].update(capabilities=8)),
            ("clock short", lambda r: r[1]["clock"][1].update(capabilities=0x38)),
            ("clock seq", lambda r: r[1]["clock"][2].update(seq=3)),
            ("clock late", lambda r: r[1]["clock"][1].update(mono_hi=r[1]["stopping_ns"])),
            ("clock order", lambda r: r[1]["clock"][2].update(tsc=r[1]["clock"][0]["tsc"])),
            ("clock mult", lambda r: r[1]["clock"][0].update(time_mult=0)),
            ("clock shift", lambda r: r[1]["clock"][2].update(time_shift=64)),
            ("clock zero", lambda r: r[1]["clock"][0].update(time_zero=0)),
            ("audit", lambda r: r[8].update(audit_sha256="0"*64)),
            ("summary", lambda r: r[9].update(result=r[8]["result"])),
            ("missing", lambda r: r.pop()),
            ("extra", lambda r: r.append(r[-1])),
        ]:
            with self.subTest(field=key), self.assertRaises(ValueError):
                rows = [json.loads(r) for r in self.rows.splitlines()]
                change(rows)
                self.replace(rows)
                self.replay()

    def test_short_extra_or_exposed_raw(self):
        for data in (self.raw[:-1], self.raw + b"x", b"\0" * (9 * RING + 1)):
            Path(PERF_FILE).write_bytes(data)
            with self.assertRaises(ValueError):
                self.replay()
        Path(PERF_FILE).write_bytes(self.raw)
        Path(PERF_FILE).chmod(0o644)
        with self.assertRaisesRegex(ValueError, "permissions"):
            self.replay()
        with patch("os.geteuid", return_value=0), self.assertRaises(ValueError):
            private_directory(Path.cwd())

    def test_legacy_not_accepted_as_raw(self):
        for name in (PERF_FILE, PROOF_FILE):
            Path(name).unlink()
        manifest("after", ["serial.raw", "minute.log"])
        with self.assertRaises(FileNotFoundError):
            verify("quick", Path.cwd())
        Path("root/init").write_text("/bin/access-minute quick\n")
        manifest("before", ["bzImage", "initrd.gz", "host-vcpu-perf", "root/init",
                            "root/bin/access-minute", "root/bin/busybox"])
        with redirect_stdout(StringIO()) as summary:
            verify("quick", Path.cwd())
        self.assertIn("evidence=aggregate_only", summary.getvalue())
        with self.assertRaises(ValueError):
            verify("quick", Path.cwd(), require_raw=True)
        with self.assertRaises(ValueError):
            verify("quick", Path.cwd(), strict=True)


class WireTest(unittest.TestCase):
    def test_clock_wrap(self):
        points = [dict(mono_lo=d-1, tsc=d, mono_hi=d+1, capabilities=24,
                       time_zero=MASK-29, time_mult=3, time_shift=1, seq=8)
                  for d in (13, 17, 51, 57)]
        self.assertEqual(clock_bounds(points, 10, 20, 50, 60), (MASK-10, 6, 57, 66))

    def test_non_disclosing_throttle(self):
        msg = (b"PERF_ERROR window=1 stage=stop reason=throttled err=11 cycles_err=0"
               b" bytes=1440 samples=44 lost=0 overflow=0 throttle=1 unthrottle=0\n")
        with self.assertRaisesRegex(ValueError, r"throttled err=11 cycles_err=0 bytes=1440"):
            capture(BytesIO(msg), 1, TGID, TID, BASE)
        with self.assertRaisesRegex(ValueError, "^invalid perf failure$"):
            capture(BytesIO(msg.replace(b"throttled", b"untrustedtext")), 1, TGID, TID, BASE)

    def test_frame_bounds(self):
        wire = packet(1, ORIGIN).split(b"\n", 2)[2]
        for data in (wire[:120], wire.replace(b" 640 ", b" 262176 "),
                     wire.replace(b" 640 ", b" 641 "), wire.replace(b" 144 ", b" 64000 ")):
            with self.assertRaises(ValueError):
                capture(BytesIO(data), 1, TGID, TID, BASE)


if __name__ == "__main__":
    unittest.main()
