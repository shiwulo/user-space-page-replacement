# SPDX-License-Identifier: GPL-2.0
"""Synthetic three-claim printk and resident daemon transcripts."""
from unittest import TestCase, main

from check_resident_path import verify_resident_dump
from test_access_path import BOOT, STACKS, VERSION

EPOCHS = [5, 19, 107]
MISSING = [0] * 110


def check(serial, dump, epochs=EPOCHS, cgid=14, missing=MISSING):
    return verify_resident_dump(serial, dump, epochs, cgid, missing)


def fixture(epochs=EPOCHS, missing=MISSING):
    serial = [BOOT, f"BATCH_BOOT {VERSION}", "RESIDENT_START cgid=14"]
    serial.extend(f"ACCESS_SAMPLE source=pte epoch={seq} young=128 unknown={n} fresh=0 "
                  "available=128 missed=0 gap=0 overflows=0 refaults=0"
                  for seq, n in enumerate(missing, 1))
    dump = [BOOT, f"Linux version {VERSION} (synthetic)",
            "Kernel command line: console=ttyS0 upager_reclaim_trace=1 upager_inventory_trace=1",
            "vmscan: UP_PATH enabled=1 limit=16",
            "vmscan: UP_INVENTORY event=1 cgid=14 seq=1 pages=256 eligible=256 off_lru=0",
            "Call Trace:", " <TASK>", " ub_inventory_log+0x1/0x10", " ub_mglru_sample+0x1/0x10",
            " ub_ring_refresh+0x1/0x10", " ub_ring_ioctl+0x1/0x10", " __x64_sys_ioctl+0x1/0x10",
            " </TASK>"]
    for n, epoch in enumerate(epochs, 1):
        slots = ",".join(str(8192 + 32 * (n - 1) + i) for i in range(32))
        batch = f"epoch={epoch} count=32 slots={slots}"
        serial.extend([f"ARMED status=ok errno=0 {batch} hold_ms=3000",
                       f"DONE status=ok code=0 {batch} isolated=0xffffffff pageout=0x00000000 "
                       "reclaimed=0xffffffff recent=0x00000000 confirmed=32 rejected=0 reason=charge"])
        for route, fields in (
                ("arm", "op=118 posted=1 rc=0"),
                ("claim", f"bg=0 anon=0 seq={epoch} index=0 run=0 count=32 rc=0 scanned=32 "
                          "isolated=ffffffff recent=00000000 sent=00000000 freed=ffffffff budget=0"),
                ("direct", "prior=0 goal=32 freed=32 satisfied=1"),
                ("charge", "request=1 goal=32 returned=32")):
            frames = STACKS[route]
            dump.append(f"vmscan: UP_PATH fn={frames[0]} sample={n} route={route} {fields}")
            if n == 1:
                dump.extend(["Call Trace:", " <TASK>", " ? unrelated+0x1/0x10"])
                dump.extend(f" {fn}+0x1/0x10" for fn in frames)
                dump.append(" </TASK>")
    event = 1
    for seq in range(2, len(missing) + 1):
        n = missing[seq - 1]
        if n != missing[seq - 2]:
            event += 1
            wave = 1 + sum(epoch < seq for epoch in epochs)
            pos = next((i for i, row in enumerate(dump) if f"sample={wave} route=arm" in row),
                       len(dump))
            dump.insert(pos, f"vmscan: UP_INVENTORY event={event} cgid=14 seq={seq} pages=256 "
                             f"eligible={256 - n} off_lru={n}")
    return serial, dump + ["UP_ACCESS_END"]


class ResidentPath(TestCase):
    def reject(self, changes, *, guest=False):
        for before, after in changes:
            with self.subTest(change=(before, after)):
                serial, dump = fixture()
                lines = serial if guest else dump
                index = next(i for i, row in enumerate(lines) if before in row)
                lines[index] = lines[index].replace(before, after, 1)
                with self.assertRaises(ValueError):
                    check(serial, dump)

    def test_epochs(self):
        for epochs in (EPOCHS, [1, 2, 3], [3, 4, len(MISSING)]):
            self.assertEqual(check(*fixture(epochs), epochs), BOOT.split()[1])
        for epochs in ([], [1, 2], [1, 2, 3, 4], [0, 1, 2], [-1, 2, 3], [True, 2, 3],
                       [5, "19", 107], [5, 5, 107], [5, 108, 107], [5, 19, 111], [5, 19, 1 << 64]):
            with self.subTest(epochs=epochs), self.assertRaises(ValueError):
                check(*fixture(epochs), epochs)
        with self.assertRaises(ValueError):
            check(*fixture(), [5, 19, 108])

    def test_daemon(self):
        self.reject([("epoch=107", "epoch=108"), ("errno=0", "errno=22"), ("code=0", "code=1"),
                     ("isolated=0xffffffff", "isolated=0xfffffffe"), ("reason=charge", "reason=bg"),
                     ("pageout=0x00000000", "pageout=0x00000001"), ("confirmed=32", "confirmed=31"),
                     ("reclaimed=0xffffffff", "reclaimed=0x7fffffff"), ("rejected=0", "rejected=1"),
                     ("hold_ms=3000", "hold_ms=300"), ("slots=8192,8193", "slots=8193,8192")],
                    guest=True)
        serial, dump = fixture()
        for bad in (serial[:-1], serial + serial[-2:], serial[:-6] + serial[-5:],
                    serial[:-6] + serial[-6:-4][::-1] + serial[-4:],
                    [line.replace("8192,8193", "8192,8192") for line in serial],
                    [line.replace("8192,8193", "0,8193") for line in serial]):
            with self.assertRaises(ValueError):
                check(bad, dump)

    def test_boot_and_return_values(self):
        self.reject([(BOOT, BOOT + "0"), (VERSION, "different-kernel"),
                     ("upager_reclaim_trace=1", "upager_reclaim_trace=0"),
                     ("enabled=1", "enabled=0"), ("op=118", "op=124"), ("posted=1", "posted=2"),
                     ("seq=107", "seq=19"), ("scanned=32", "scanned=33"), ("run=0", "run=1"),
                     ("sample=3 route=direct", "sample=2 route=direct"), ("anon=0", "anon=1"),
                     ("sent=00000000", "sent=00000001"), ("freed=ffffffff", "freed=7fffffff"),
                     ("recent=00000000", "recent=00000001"), ("satisfied=1", "satisfied=0"),
                     ("request=1", "request=2"), ("returned=32", "returned=31")])

    def test_order_and_missing_records(self):
        serial, dump = fixture()
        for bad in (dump[:-1], dump + dump[-1:], dump[:-1] + ["messages dropped", dump[-1]],
                    dump[:-1] + ["Call Trace:", " <TASK>", " </TASK>", dump[-1]]):
            with self.assertRaises(ValueError):
                check(serial, bad)
        events = [i for i, line in enumerate(dump) if " route=" in line]
        for i in events:
            for replacement in ([], [dump[i], dump[i]]):
                with self.subTest(index=i), self.assertRaises(ValueError):
                    check(serial, dump[:i] + replacement + dump[i + 1:])
        for i, j in zip(events, events[1:]):
            reordered = list(dump)
            reordered[i], reordered[j] = reordered[j], reordered[i]
            with self.subTest(index=i), self.assertRaises(ValueError):
                check(serial, reordered)

    def test_first_stacks(self):
        self.reject([(" ub_ring_reclaim+", " ? ub_ring_reclaim+"),
                     (" handle_mm_fault+", " ? handle_mm_fault+"), (" </TASK>", ""),
                     (" __x64_sys_ioctl+", " unrelated+"), (" shrink_lruvec+", " other+")])
        serial, dump = fixture()
        i = next(i for i, line in enumerate(dump) if "sample=2 route=arm" in line)
        dump[i - 1], dump[i] = dump[i], dump[i - 1]
        self.assertEqual(check(serial, dump), BOOT.split()[1])

    def test_inventory_trace(self):
        self.reject([("upager_inventory_trace=1", ""), ("upager_inventory_trace=1",
                     "upager_inventory_trace=1 upager_inventory_trace=0"),
                     ("upager_inventory_trace=1", "upager_inventory_trace=0"),
                     ("event=1", "event=2"), ("cgid=14", "cgid=15"), ("pages=256", "pages=255"),
                     ("eligible=256", "eligible=255"), ("off_lru=0", "off_lru=1"),
                     (" ub_inventory_log+", " ? ub_inventory_log+"),
                     (" ub_mglru_sample+", " ? ub_mglru_sample+"),
                     (" ub_ring_refresh+", " other+"), (" ub_ring_ioctl+", " unrelated+")])
        self.reject([("epoch=2 ", "epoch=3 "), ("unknown=0", "unknown=1"), ("gap=0", "gap=1"),
                     ("missed=0", "missed=1"), ("overflows=0", "overflows=1"),
                     ("cgid=14", "cgid=15")], guest=True)
        serial, dump = fixture()
        for missing in ([], MISSING[:-1], MISSING + [0], MISSING[:-1] + [True],
                        MISSING[:-1] + [-1], MISSING[:-1] + [257], MISSING[:-1] + [1]):
            with self.assertRaises(ValueError):
                check(serial, dump, missing=missing)
        for cgid in (0, 15, True, "14", 1 << 64):
            with self.assertRaises(ValueError):
                check(serial, dump, cgid=cgid)

    def test_inventory_changes(self):
        missing = [0] * 5 + [17] * 14 + [4] * 88 + [22] * 3
        serial, dump = fixture(missing=missing)
        self.assertEqual(check(serial, dump, missing=missing), BOOT.split()[1])
        positions = [i for i, line in enumerate(dump) if "UP_INVENTORY" in line]
        self.assertEqual(len(positions), 4)
        for pos in positions:
            for bad in (dump[:pos] + dump[pos + 1:], dump[:pos] + dump[pos:pos + 1] + dump[pos:]):
                with self.assertRaises(ValueError):
                    check(serial, bad, missing=missing)
        pos = positions[1]
        for before, after in (("seq=6", "seq=7"), ("eligible=239", "eligible=240"),
                              ("off_lru=17", "off_lru=16"), ("event=2", "event=1")):
            bad = list(dump)
            bad[pos] = bad[pos].replace(before, after)
            with self.assertRaises(ValueError):
                check(serial, bad, missing=missing)
        # A real transition cannot move before its preceding claim or past
        # the next ARM, even if the event's sequence is left intact.
        for marker in ("sample=1 route=claim", "sample=2 route=claim"):
            bad = list(dump)
            moved = bad.pop(pos)
            bad.insert(next(i for i, row in enumerate(bad) if marker in row), moved)
            with self.assertRaises(ValueError):
                check(serial, bad, missing=missing)

    def test_inventory_limit(self):
        missing = [0] * 95 + [1, 0] * 7 + [1]
        self.assertEqual(check(*fixture(missing=missing), missing=missing), BOOT.split()[1])
        for extra in (0, 1):
            more = missing + [extra]
            with self.assertRaises(ValueError):
                check(*fixture(missing=more), missing=more)


if __name__ == "__main__":
    main()
