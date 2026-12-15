# SPDX-License-Identifier: GPL-2.0
"""Synthetic records only. Exercise the minute verifier independently of QEMU."""
from hashlib import sha256
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

from check_minute import NS, coverage, parse, parse_windows, verify
from qemu_minute import audit


def records(seconds=60):
    guest = ["MINUTE_BOOT test"]
    host = ["READY errno=0"]
    for epoch, group in enumerate("ABA"):
        guest.append(f"MINUTE_SWITCH epoch={epoch} group={group} "
                     f"elapsed_ns={epoch * seconds * NS} seconds={seconds}")
        for j in range(3):
            win = 3 * epoch + j + 1
            when = (2 * win - 1) * seconds * NS // 6
            bins = ",".join(["1"] * 8 + ["0"] * 8)
            if group == "B":
                bins = bins[::-1]
            guest.append(f"MINUTE_WINDOW window={win} group={group} elapsed_ns={when} "
                         "stable=1 loads=196608")
            host.extend([f"STARTED {win}",
                         f"RESULT {win} samples=20 exact=20 nonzero=19 ram=10 lost=0 "
                         f"overflow=0 err=0 cycles=33 cycles_err=0 roundtrips=10 bad_offset=0 "
                         f"bins={bins} host_ns={when} enabled_ns={when + 1} stopping_ns={when + 2}"])
    guest.extend([f"MINUTE_DONE elapsed_ns={3 * seconds * NS} stable=1", "reboot: Power down"])
    host.append(f"FINISHED host_ns={3 * seconds * NS}")
    return "\n".join(guest), "\n".join(host)


class MinuteTest(unittest.TestCase):
    def test_all_hot_per_window(self):
        guest, host = records()
        windows = parse_windows("minute", guest, host)[2]
        self.assertEqual(coverage(windows, True), "full_windows=9/9 hit_masks="
                         "00ff,00ff,00ff,ff00,ff00,ff00,00ff,00ff,00ff")
        # The total and the minute's union stay intact when one sample
        # moves to its neighbor in one window.
        sparse = host.replace("bins=1,1", "bins=2,0", 1)
        windows = parse_windows("minute", guest, sparse)[2]
        self.assertTrue(coverage(windows).startswith("full_windows=8/9 hit_masks=00fd,"))
        with self.assertRaisesRegex(ValueError, "coverage"):
            coverage(windows, True)

    def test_switching(self):
        rows, duration = parse("minute", *records())
        self.assertEqual(duration, 180 * NS)
        self.assertEqual([(sum(x[:8]), sum(x[8:])) for *_, x in rows], [(24, 0), (0, 24), (24, 0)])
        self.assertEqual(parse("quick", *records(3))[1], 9 * NS)
        with self.assertRaises(ValueError):
            parse("minute", *records(3))

    def test_quick_init_with_retimed_logs(self):
        with TemporaryDirectory() as tmp:
            run = Path(tmp)
            guest, host = records()
            for phase, inputs in [
                ("before", {"bzImage": "", "initrd.gz": "", "host-vcpu-perf": "",
                            "root/init": "/bin/access-minute quick\n",
                            "root/bin/access-minute": "", "root/bin/busybox": ""}),
                ("after", {"serial.raw": guest, "minute.log": host})
            ]:
                hashes = []
                for name, content in inputs.items():
                    (run / name).parent.mkdir(parents=True, exist_ok=True)
                    (run / name).write_text(content)
                    hashes.append(f"{sha256(content.encode()).hexdigest()}  {name}\n")
                (run / f"manifest.{phase}").write_text("".join(hashes))
            with self.assertRaisesRegex(ValueError, "launch mode"):
                verify("minute", run)
            (run / "minute.log").write_text(host + "\n")
            with self.assertRaisesRegex(ValueError, "manifest.after"):
                verify("minute", run)

    def test_guest_controls(self):
        guest, host = records()
        for old, new in [("epoch=1 group=B", "epoch=1 group=A"), ("stable=1", "stable=0"),
                         ("window=8", "window=7"), ("loads=196608", "loads=1"),
                         ("180000000000", "170000000000"), ("60000000000", "61000000000"),
                         ("reboot: Power down", "Oops:")]:
            with self.subTest(field=old), self.assertRaises(ValueError):
                parse("minute", guest.replace(old, new, 1), host)

    def test_host_controls(self):
        guest, host = records()
        for old, new in [("bad_offset=0", "bad_offset=1"), ("lost=0", "lost=1"),
                         ("overflow=0", "overflow=1"), ("STARTED 2", "STARTED 1"),
                         ("roundtrips=10", "roundtrips=9"), ("exact=20", "exact=19"),
                         ("cycles_err=0", "cycles_err=1"), ("bins=1,1", "bins=0,1"),
                         ("0,0 host_ns", "1,0 host_ns"), ("host_ns=30000000000", "host_ns=1"),
                         ("stopping_ns=10000000002", "stopping_ns=10000000001"),
                         ("stopping_ns=10000000002", "stopping_ns=11000000002"),
                         ("FINISHED host_ns=180000000000", "FINISHED host_ns=171000000000")]:
            with self.subTest(field=old), self.assertRaises(ValueError):
                parse("minute", guest, host.replace(old, new, 1))
        with self.assertRaisesRegex(ValueError, "all eight"):
            parse("minute", guest, host.replace("bins=1,1", "bins=2,0"))

    def test_interleaved_quick_windows(self):
        guest, host = records(3)
        host = host.replace("stopping_ns=500000002", "stopping_ns=1000000000")
        host = host.replace("host_ns=1500000000", "host_ns=1000000000")
        with self.assertRaisesRegex(ValueError, "order"):
            parse("quick", guest, host)


BASE = 0x7f2000000000
FRAMES = list(reversed(range(300, 316)))


class Monitor:
    def __init__(self, shift):
        self.shift = shift

    def hmp(self, command):
        gpa = int(command.split()[1], 16)
        return f"Host virtual address for {gpa:#x} (upager.ram) is {BASE + gpa + self.shift:#x}"


def sample(window, addrs, shift=0, pages=None):
    n = len(addrs)
    if pages is None:
        pages = list(dict.fromkeys((a - BASE) // 4096 for a in addrs))[:32]
    line = "AUDIT" + "".join(f" {a:016x}" for a in addrs) + "\n"
    row = (f"RESULT {window} samples={n} exact={n} nonzero={n} ram={n} lost=0 overflow=0 "
           f"err=0 cycles=9 cycles_err=0 sent={len(pages)} pages=" +
           "".join(f"{p:05x}" for p in pages) + "\n")
    return audit(Monitor(shift), BASE, FRAMES, window, line.encode(), row.encode())


class ByteTest(unittest.TestCase):
    def test_counts_before_page_limit_and_dedup(self):
        target = BASE + FRAMES[0] * 4096 + 19
        row = sample(1, [BASE + 4096 * i for i in range(400, 435)] + [target, target])
        self.assertIn("roundtrips=37 bad_offset=0 bins=2,0,", row)
        self.assertNotIn("pages=", row)
        self.assertNotIn(f"{target:x}", row)

    def test_epoch_and_byte_identity(self):
        target = BASE + FRAMES[15] * 4096 + 2991
        self.assertTrue(sample(4, [target]).endswith("0,1"))
        self.assertIn("bad_offset=0", sample(4, [target]))
        self.assertIn("bad_offset=1", sample(4, [target + 1]))
        self.assertIn("bad_offset=1", sample(7, [BASE + FRAMES[0] * 4096 + 19]))
        with self.assertRaisesRegex(ValueError, "byte round trip"):
            sample(4, [target], shift=1)
        with self.assertRaisesRegex(ValueError, "page conversion"):
            sample(4, [target], pages=[FRAMES[14]])
        with self.assertRaisesRegex(ValueError, "invalid RAM"):
            sample(4, [target - BASE], pages=[])


if __name__ == "__main__":
    unittest.main()
