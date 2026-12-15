# SPDX-License-Identifier: GPL-2.0
"""Offline tagged feed checks using synthetic pipes and monitor replies."""
from io import BytesIO
import json
import struct
import unittest
from unittest.mock import MagicMock, Mock, mock_open, patch

from qemu_host_perf import MAX_SAMPLES, Qmp, session, tagged_result


BASE = 0x7f2000000000


def helper(window, gpas):
    pages = list(dict.fromkeys(g >> 12 for g in gpas))[:32]
    audit = "".join(f" {BASE + g:016x}" for g in gpas)
    n = len(gpas)
    samples, nonzero = min(n + 2, MAX_SAMPLES), min(n + 1, MAX_SAMPLES)
    return (f"TIMES 10 20\nAUDIT{audit}\nRESULT {window} samples={samples} exact={samples} "
            f"nonzero={nonzero} ram={n} lost=0 overflow=0 err=0 cycles=500 cycles_err=0 "
            f"sent={len(pages)} pages=" + "".join(f"{p:05x}" for p in pages) + "\n").encode()


def hmp(command):
    op, value = command.split()
    if op != "gpa2hva":
        raise AssertionError("unexpected HMP command")
    return f"Host virtual address for {value} (upager.ram) is {BASE + int(value, 16):#x}\r\n"


class TaggedFeed(unittest.TestCase):
    def test_batched_reverse_lookup(self):
        machine = object.__new__(Qmp)
        machine.p = Mock()
        lines = ["gpa2hva 0x100a00", "gpa2hva 0x101a01"]
        messages = [{"id": i, "return": hmp(lines[i])} for i in (1, 0)]
        machine.read = Mock(side_effect=[{"event": "READY"}] + messages)
        self.assertEqual(machine.hmp_many(lines), {s: hmp(s) for s in lines})
        machine.p.stdin.write.assert_called_once()
        for extra in (messages[0], {"id": 3, "return": ""}, {"id": 0, "error": "oops"}):
            machine.read = Mock(side_effect=[messages[0], extra])
            with self.assertRaises(ValueError):
                machine.hmp_many(lines)

    def test_boundaries_and_pair_dedup(self):
        gpas = [0x1009ff, 0x100a00, 0x100aff, 0x100a00, 0x7ffffa00,
                0x100b00, 0x100bff, 0x100c00]
        for window, payload, points in (
                (1, b"3 pages=001000000100ff7ffff00", [0x100a00, 0x100aff, 0x7ffffa00]),
                (2, b"2 pages=001000000100ff", [0x100b00, 0x100bff])):
            monitor = Mock(side_effect=hmp)
            row = helper(window, gpas)
            reply = tagged_result(BytesIO(row), monitor, BASE, window)
            prefix = row.split(b"RESULT ")[1].split(b" sent=")[0]
            self.assertEqual(reply, b"RESULT " + prefix + b" sent=" + payload + b"\n")
            self.assertEqual([c.args[0] for c in monitor.call_args_list],
                             [f"gpa2hva {p:#x}" for p in points])

    def test_full_ring_filter_before_limit(self):
        gpas = [p << 12 for p in range(256, 300)]
        gpas += [0x200a00 + i for i in range(40)]
        gpas += [0x200a00] * (MAX_SAMPLES - len(gpas))
        monitor = Mock(side_effect=hmp)
        reply = tagged_result(BytesIO(helper(1, gpas)), monitor, BASE, 1)
        self.assertEqual(monitor.call_count, 32)
        self.assertTrue(reply.endswith(b" sent=32 pages=" +
                                       b"".join(b"00200%02x" % i for i in range(32)) + b"\n"))
        self.assertLess(len(reply), 512)
        with self.assertRaisesRegex(ValueError, "invalid address audit"):
            tagged_result(BytesIO(helper(1, gpas + [0x200a00])), monitor, BASE, 1)
        with self.assertRaisesRegex(ValueError, "invalid RAM sample"):
            tagged_result(BytesIO(helper(1, gpas[:-1] + [0xfffff])), monitor, BASE, 1)

    def test_no_match_and_incomplete_windows(self):
        monitor = Mock()
        row = helper(1, [0x100a00])
        empty = row.replace(b"sent=1 pages=00100", b"sent=0 pages=")
        rows = [helper(1, []), helper(1, [0x100b00]), row.replace(b"cycles=500", b"cycles=0")]
        for key in (b"lost", b"overflow", b"err", b"cycles_err"):
            rows.append(empty.replace(key + b"=0", key + b"=1", 1))
        rows.append(empty.replace(b"exact=3", b"exact=2"))
        for data in rows:
            reply = tagged_result(BytesIO(data), monitor, BASE, 1)
            self.assertTrue(reply.endswith(b" sent=0 pages=\n"))
            self.assertIn(reply.split(b" sent=")[0], data)
        monitor.assert_not_called()

    def test_reject_bad_stream(self):
        row = helper(1, [0x100a00])
        for old, new in ((b"10 20", b"20 10"), (b"TIMES", b""), (b"AUDIT ", b"AUDIT 2"),
                         (b"RESULT 1", b"RESULT 2"), (b"ram=1", b"ram=0"),
                         (b"nonzero=2", b"nonzero=0"), (b"exact=3", b"exact=4"),
                         (b"pages=00100", b"pages=00101"), (b"sent=1", b"sent=0")):
            with self.subTest(field=old), self.assertRaises(ValueError):
                tagged_result(BytesIO(row.replace(old, new)), hmp, BASE, 1)
        for gpa in (0xfffff, 0x80000000):
            with self.assertRaisesRegex(ValueError, "invalid RAM sample"):
                tagged_result(BytesIO(helper(1, [gpa])), hmp, BASE, 1)

    def test_verify_returned_byte_and_ramblock(self):
        reply = hmp("gpa2hva 0x100a00")
        for bad in (reply.replace("upager.ram", "other.ram"), reply.replace("0x100a00", "0x100a01"),
                    reply.replace(f"{BASE+0x100a00:#x}", f"{BASE+0x100a01:#x}"), "unmapped"):
            with self.assertRaises(ValueError):
                tagged_result(BytesIO(helper(1, [0x100a00])), Mock(return_value=bad), BASE, 1)

    def test_two_window_transport(self):
        for feed in ("host-shadow", "host-protect", "host-linux"):
            with self.subTest(feed=feed):
                self.check_session(feed)

    def check_session(self, feed):
        tagged = feed != "host-linux"
        conn = MagicMock()
        conn.getsockopt.return_value = struct.pack("3i", 12, 0, 0)
        peer = conn.makefile.return_value.__enter__.return_value
        requests = [b"OPEN 1\n", b"START 1\n", b"STOP 1\n", b"START 2\n", b"STOP 2\n"]
        peer.readline.side_effect = requests + ([b"ACK 2\n"] if tagged else [])
        machine = Mock()
        machine.call.return_value = [{"cpu-index": 0, "thread-id": 13}]
        machine.hmp.side_effect = hmp
        machine.hmp_many.side_effect = lambda lines: {s: machine.hmp(s) for s in lines}
        wire = b"READY errno=0\n"
        for i in (1, 2):
            data = helper(i, [0x100a10, 0x101a10])
            wire += b"STARTED %d\n" % i + (data if tagged else data.splitlines(True)[-1])
        with patch.dict("os.environ", {"UPAGER_ACCESS_FEED": feed}), \
                patch("qemu_host_perf.check_layout", return_value=BASE), \
                patch("qemu_host_perf.subprocess.Popen") as popen, \
                patch("builtins.open", mock_open()) as files, \
                patch("qemu_host_perf.Path.write_text") as write:
            proc = popen.return_value.__enter__.return_value
            proc.stdin, proc.stdout = BytesIO(), BytesIO(wire)
            proc.wait.return_value = proc.poll.return_value = 0
            session(machine, conn, ["offline"])
            self.assertEqual(proc.stdout.read(), b"")
            sent = [c.args[0] for c in peer.write.call_args_list]
            self.assertEqual(len(sent), 5)
            self.assertTrue(sent[2].endswith(b" sent=2 pages=00100100010110\n" if tagged
                                             else b" sent=2 pages=0010000101\n"))
            self.assertTrue(sent[4].endswith(b" sent=0 pages=\n" if tagged
                                             else b" sent=2 pages=0010000101\n"))
            logged = [c.args[0] for c in files().write.call_args_list]
            expected = [line.strip().split(b" pages=")[0] + b"\n" for line in sent]
            self.assertEqual(logged, expected + ([b"ACK 2\n"] if tagged else []))
            self.assertEqual(machine.hmp.call_count, 2 if tagged else 0)
            self.assertEqual(json.loads(write.call_args.args[0]),
                             dict(bytes=2 << 30, backend="upager.ram", excluded_low_bytes=1 << 20,
                                  checks_per_pass=6, passes=2, stable=True, linear=True, vcpu=0))


if __name__ == "__main__":
    unittest.main()
