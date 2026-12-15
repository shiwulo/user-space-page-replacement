# SPDX-License-Identifier: GPL-2.0
"""Synthetic HMP replies only. These checks do not measure hardware events."""
import re
import unittest

from qemu_host_perf import check_layout, hva_to_gpa


BASE = 0x7F2000000000
LOW, END = 0x100000, 0x80000000
POINTS = (LOW, LOW + 4095, LOW + 4096, 0x40000000, END - 4096, END - 1)
HIGH_RAM = "  00100000-7fffffff (prio 0, ram): upager.ram @00100000 KVM\n"
SYSTEM = ('FlatView #0\n AS "memory", root: system\n'
          '  00000000-0009ffff (prio 0, ram): upager.ram\n'
          '  000f0000-000fffff (prio 0, rom): upager.ram @000f0000\n') + HIGH_RAM
SMM = ('FlatView #1\n AS "cpu-smm-0", root: smm\n'
       '  00100000-7fffffff (prio 0, ram): upager.ram @00000000\n')


def replies(base=BASE):
    data = {
        "info ramblock": f"upager.ram 4 KiB 0x80000000 0x80000000 {base:#x} rw\n",
        "info mtree -f": SYSTEM + SMM,
    }
    for gpa in POINTS:
        data[f"gpa2hva {gpa:#x}"] = (
            f"Host virtual address for {gpa:#x} (upager.ram) is {base + gpa:#x}\r\n")
    return data


class HostAddress(unittest.TestCase):
    def test_half_open_ranges(self):
        for gpa in POINTS:
            self.assertEqual(hva_to_gpa(BASE, BASE + gpa), gpa)
        for offset, length in [(LOW, END - LOW), (LOW + 4095, 2), (END - 4096, 4096)]:
            self.assertEqual(hva_to_gpa(BASE, BASE + offset, length), offset)
        for offset, length in [(-1, 1), (0, 1), (LOW - 1, 2), (LOW, 0), (LOW, -1),
                               (LOW, END - LOW + 1), (END - 4096, 4097), (END, 1)]:
            with self.subTest(offset=offset, length=length):
                self.assertIsNone(hva_to_gpa(BASE, BASE + offset, length))

    def test_address_ceiling(self):
        top = 1 << 64
        self.assertEqual(hva_to_gpa(top - END, top - 1), END - 1)
        self.assertIsNone(hva_to_gpa(top - END, top - 1, 2))
        for base in (0, -4096, top - END + 1, top):
            self.assertIsNone(hva_to_gpa(base, base + LOW))


class MonitorLayout(unittest.TestCase):
    def test_system_view_and_all_round_trips(self):
        for base in (BASE, (1 << 64) - END):
            data = replies(base)
            self.assertEqual(check_layout(data.pop), base)
            self.assertEqual(data, {})

    def test_ramblock_identity_and_geometry(self):
        data = replies()
        block = data["info ramblock"]
        for invalid in ("", block * 2, block.replace("rw", "ro"),
                        block.replace("upager.ram", "other.ram"),
                        block.replace("0x80000000", "0x40000000", 1),
                        block.replace("0x80000000", "0x40000000"),
                        block.replace("0x80000000", "0x90000000")):
            with self.subTest(block=invalid), self.assertRaises(ValueError):
                data["info ramblock"] = invalid
                check_layout(data.__getitem__)
        for base in (0, BASE + 1, (1 << 64) - END + 4096):
            with self.subTest(base=base), self.assertRaises(ValueError):
                check_layout(replies(base).__getitem__)

    def test_smm_cannot_supply_the_system_view(self):
        data = replies()
        for invalid in (SMM.replace("@00000000", "@00100000"), SYSTEM * 2,
                        SYSTEM.replace(HIGH_RAM, "") + SMM.replace("@00000000", "@00100000")):
            with self.subTest(view=invalid), self.assertRaises(ValueError):
                data["info mtree -f"] = invalid
                check_layout(data.__getitem__)

    def test_hole_alias_and_offset(self):
        data = replies()
        hole = ("  00100000-3fffffff (prio 0, ram): upager.ram @00100000\n"
                "  40001000-7fffffff (prio 0, ram): upager.ram @40001000\n")
        alias = "  80000000-80000fff (prio 0, ram): upager.ram @00100000\n"
        for invalid in (hole, HIGH_RAM + alias, HIGH_RAM * 2,
                        HIGH_RAM.replace("@00100000", "@00101000"),
                        HIGH_RAM.replace("7fffffff", "7ffffffe"),
                        HIGH_RAM.replace("7fffffff", "80000000"),
                        HIGH_RAM.replace(", ram)", ", rom)")):
            with self.subTest(span=invalid), self.assertRaises(ValueError):
                data["info mtree -f"] = SYSTEM.replace(HIGH_RAM, invalid) + SMM
                check_layout(data.__getitem__)

    def test_inconsistent_monitor_replies(self):
        for gpa in POINTS:
            data = replies()
            command = f"gpa2hva {gpa:#x}"
            good = data[command]
            for invalid in (good.replace(f"{gpa:#x}", f"{gpa + 1:#x}", 1),
                            good.replace(f"{BASE + gpa:#x}", f"{BASE + gpa + 1:#x}"),
                            good.replace("upager.ram", "other.ram"), "unmapped\n"):
                with self.subTest(reply=invalid), self.assertRaises(ValueError):
                    data[command] = invalid
                    check_layout(data.__getitem__)


class WindowAccounting(unittest.TestCase):
    def test_raw_pages_stay_on_private_channel(self):
        from io import BytesIO
        from types import SimpleNamespace
        from qemu_host_perf import forward, RESULT
        row = (b"RESULT 1 samples=4 exact=4 nonzero=3 ram=1 lost=0 overflow=0 err=0 "
               b"cycles=8000 cycles_err=0 sent=1 pages=00100\n")
        proc = SimpleNamespace(stdin=BytesIO(), stdout=BytesIO(row))
        peer, log = BytesIO(), BytesIO()
        forward(proc, peer, "STOP 1", RESULT.format(i=1), log)
        self.assertEqual(peer.getvalue(), row)
        self.assertEqual(log.getvalue(), row.split(b" pages=")[0] + b"\n")

    def test_reject_partial_or_misattributed_data(self):
        from check_access import host_report, gpa_report
        row = ("ACCESS_HOST window=1 samples=9 exact=9 nonzero=8 ram=7 lost=0 "
               "overflow=0 err=0 cycles=500 cycles_err=0 sent=6")
        self.assertEqual(host_report(row, 1)["sent"], 6)
        for edit in ("lost=1", "overflow=1", "exact=2", "ram=9", "cycles=0",
                     "err=6", "cycles_err=2", "sent=8", "window=2", "nonzero=10"):
            k = edit.split("=")[0]
            with self.subTest(field=k), self.assertRaises(ValueError):
                host_report(re.sub(k + r"=\d+", edit, row), 1)
        gpa = "ACCESS_GPA epoch=2 matched=4 anon=0 file_low=0 file_high=4 young=4"
        self.assertEqual(gpa_report(gpa, 2, 6, "access-tie-cold0"), 4)
        for epoch, sent, side in [(2, 3, 0), (3, 6, 0), (2, 6, 1)]:
            with self.assertRaises(ValueError):
                gpa_report(gpa, epoch, sent, f"access-tie-cold{side}")
        with self.assertRaises(ValueError):
            gpa_report(gpa.replace("young=4", "young=3"), 2, 6, "access-tie-cold0")


if __name__ == "__main__":
    unittest.main()
