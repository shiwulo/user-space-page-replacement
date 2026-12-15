# SPDX-License-Identifier: GPL-2.0
"""Synthetic fragments for the resident verifier. No guest logs required."""
from unittest import TestCase, main

from check_resident import MS, compare, feed_sample, offer, payloads, verify_identity


def feed(mode, window=2):
    active = mode != "disabled" and window == 2
    used = 8 if active and mode == "host-protect" else 0
    source = "host_pebs" if used else "pte"
    reason = ("ok" if used else "shadow") if active else (
        "disabled" if mode == "disabled" else "missing_window")
    rows = []
    if active:
        rows.append("ACCESS_HOST window=2 samples=28 exact=28 nonzero=22 ram=18 lost=0 "
                    "overflow=0 err=0 cycles=1000 cycles_err=0 sent=10")
    if mode != "disabled":
        rows.append("ACCESS_SCOPE epoch=46 checked=1 continuous=1")
    if active:
        rows.extend([f"ACCESS_TAG epoch=46 armed_ns=11 stop_ns=40 reply_ns=10 mask={255 << 128:064x}",
                     "ACCESS_GPA epoch=46 matched=8 anon=0 file_low=0 file_high=8 young=0"])
    rows.append(f"ACCESS_FEED mode={mode} source={source} reason={reason} epoch=46 errno=0 "
                f"samples={10 * active} valid={8 * active} invalid=0 lost=0 overflow=0 used={used} "
                f"extra={used} foreign=0 stale=0 outside={2 * active} throttled=0 malformed=0")
    return rows


def sample(rows, mode="host-protect", window=2):
    host = []
    used = feed_sample(iter(rows), 46, mode, 128, {"aliases": [(1, 2), (20, 30)]},
                       host, window, True, 10, 50)
    return used, host


class Resident(TestCase):
    def test_refault_identity(self):
        verify_identity(1, 0, 0, 0, 0, 512, 0)
        verify_identity(16, 1, 0, 32, 0, 32, 1)
        verify_identity(16, 1, 0, 14, 18, 14, 0)
        verify_identity(254, 2, 14, 59, 5, 45, 0)
        with self.assertRaises(ValueError):
            verify_identity(16, 1, 0, 32, 0, 31, 1)
        with self.assertRaises(ValueError):
            verify_identity(16, 1, 0, 14, 18, 14, 1)
        with self.assertRaises(ValueError):
            verify_identity(254, 2, 14, 59, 6, 45, 0)

    def test_feed(self):
        for mode, window, count in (("host-shadow", 2, 0), ("host-protect", 2, 8),
                                    ("host-protect", 0, 0), ("disabled", 2, 0)):
            rows = feed(mode, window)
            used, host = sample(rows, mode, window)
            self.assertEqual(used, count)
            self.assertEqual(host, [s for s in rows if s.startswith("ACCESS_HOST ")])
            for i in range(len(rows)):
                with self.subTest(mode=mode, omitted=i), self.assertRaises(ValueError):
                    sample(rows[:i] + rows[i + 1:], mode, window)

    def test_feed_rejections(self):
        raw = "\n".join(feed("host-protect"))
        for old, new in (("sent=10", "sent=7"), ("lost=0", "lost=1"), ("exact=28", "exact=27"),
                         ("continuous=1", "continuous=0"), ("armed_ns=11", "armed_ns=10"),
                         ("armed_ns=11", "armed_ns=21"), ("stop_ns=40", "stop_ns=29"),
                         ("reply_ns=10", "reply_ns=11"), ("reply_ns=10", "reply_ns=0"),
                         ("ff00", "fe00"), ("file_high=8", "file_high=0"), ("young=0", "young=1"),
                         ("outside=2", "outside=0"), ("extra=8", "extra=0")):
            with self.subTest(old=old), self.assertRaises(ValueError):
                sample(raw.replace(old, new, 1).splitlines())
        with self.assertRaises(ValueError):
            sample(feed("host-protect"), "host-shadow")

    def test_offers(self):
        # Fixed mincore masks for seeds 777..779. The third cutoff excludes
        # the first wave's refaults even though all 128 pages are in the pool.
        prior = set()
        for i, (first, used, size, victims, head, hits) in enumerate((
                (0, 0, 128, 0x921108e0c0648400458804a590c5, 78, 4),
                (128, 8, 120, 0x400004999248d7e000b0101511600800 << 128, 150, 0),
                (0, 0, 96, 0xb26406c400080930303000c358050a, 25, 2))):
            seq, gen, seed = 15 + i * 31, 3 + i * 8, 777 + i
            pool = ((1 << 128) - (1 << used)) << first
            rows = [f"PACE_POOL epoch={seq} generation={gen} tier=3 mask={pool:064x}",
                    f"ACCESS_TIE source={'pte_host' if used else 'pte'} epoch={seq} seed={seed} "
                    f"type=1 generation={gen} scanned={128-used} tie={size} drawn=32 nominated=32 budget=32",
                    f"PACE_ARM epoch={seq} at_ns=100"]
            phase = dict(mask=victims, request=101, end=200)

            def run(lines, info):
                return offer(iter(lines), seq, first, used, gen, seed, info, prior, 99)

            for bad in (dict(mask=victims ^ 1), dict(request=100), dict(end=100 + 3000 * MS)):
                with self.subTest(phase=i, change=bad), self.assertRaises(ValueError):
                    run(rows, {**phase, **bad})
            for j, old, new in ((0, "tier=3", "tier=2"), (1, f"tie={size}", "tie=95"),
                                (1, "budget=32", "budget=31"), (2, "at_ns=100", "at_ns=98")):
                bad = rows.copy()
                bad[j] = rows[j].replace(old, new)
                with self.subTest(phase=i, field=old), self.assertRaises(ValueError):
                    run(bad, phase)
            self.assertEqual(len(prior), i * 32)
            slots, armed, overlap = run(rows, phase)
            relative = [int(s) - 8192 for s in slots.split(",")]
            self.assertEqual((relative[0], armed, overlap), (head, 100, hits))
            self.assertEqual(sum(1 << v for v in relative), victims)
            self.assertEqual(len(prior), (i + 1) * 32)

    def test_payloads(self):
        rows = ["START access-resident"]
        for name in ("worker.out", "daemon.err", "daemon.out"):
            rows.extend(["RESIDENT_BEGIN " + name, name, "RESIDENT_END " + name])
        rows.extend(["END access-resident 0", "BATCH_COMPLETE failed=0", "reboot: Power down"])
        self.assertEqual(payloads(rows), [["worker.out"], ["daemon.err"], ["daemon.out"]])
        for i, line in enumerate(rows):
            if " " in line:
                with self.subTest(missing=line), self.assertRaises(ValueError):
                    payloads(rows[:i] + rows[i + 1:])
        for bad in (rows + ["extra"], rows[:1] + rows[4:7] + rows[1:4] + rows[7:]):
            with self.assertRaises(ValueError):
                payloads(bad)

    def test_compare(self):
        shadow = dict(feed="host-shadow", common=["kernel", "seed"], boot="one", hits=[2, 0, 1])
        protect = dict(shadow, feed="host-protect", boot="two", hits=[0, 0, 0])
        compare(shadow, protect)
        for bad in (dict(boot="one"), dict(common=["kernel", "other seed"]),
                    dict(feed="host-shadow"), dict(hits=[0, 0, 1])):
            with self.subTest(change=bad), self.assertRaises(ValueError):
                compare(shadow, {**protect, **bad})
        with self.assertRaises(ValueError):
            compare(protect, shadow)
        with self.assertRaises(ValueError):
            compare(dict(shadow, hits=[0, 0, 0]), protect)


if __name__ == "__main__":
    main()
