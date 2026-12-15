# SPDX-License-Identifier: GPL-2.0
"""Offline changes to synthetic resident samples, worker slots and call traces."""
from unittest import TestCase, main

from check_rejoin import verify_rejoin
from check_resident_path import verify_resident_dump
from test_resident_path import fixture as path_fixture


def fixture(period=8000, post_tick=17, gaps=(3, 2, 1), drain=0):
    frame = period // 250
    ticks = [wave * frame + t for wave in range(3) for t in range(frame)
             if not 14 < t < post_tick]
    epochs = [ticks.index(wave * frame + 14) + 1 for wave in range(3)]
    missing = [0] * len(ticks)
    for e, n in zip(epochs, gaps):
        missing[e] = n
    serial, dump = path_fixture(epochs, missing)
    dump[2] += " upager_lru_rejoin=1"
    rows = []
    for seq, tick in enumerate(ticks, 1):
        wave, local = divmod(tick, frame)
        total = sum(e < seq for e in epochs) * 32
        n = missing[seq - 1]
        post = seq == epochs[wave] + 1
        prior = missing[seq - 2] if seq > 1 else 0
        fresh = 512 if seq == 1 else 32 - n if post else prior
        low, high = (128, 128) if post or not local else ((128, 0) if wave == 1 else (0, 128))
        young = 512 if post or seq == 1 else low + high
        available = 0 if post or not local else 128 - prior
        rows.append(f"ACCESS_SAMPLE source=pte epoch={seq} young={young} unknown={n} fresh={fresh} "
                    f"available={available} missed=0 gap=0 overflows=0 refaults={total-n}")
        rows.append(f"PACE epoch={seq} tick={tick} at_ns={1125000000 + tick * 250000000} "
                    f"low={low} high={high}")
    serial[3:3 + len(ticks)] = rows
    # The second phase reclaims the opposite half, including file slot 255.
    old = ",".join(str(8192 + x) for x in range(32, 64))
    new = ",".join(str(8192 + x) for x in range(224, 256))
    serial = [line.replace(old, new) for line in serial]
    masks = [((1 << 32) - 1) << i for i in (0, 224, 64)]
    for wave, (epoch, gap) in enumerate(zip(epochs, gaps), 1):
        if not gap:
            continue
        start = next(i for i, row in enumerate(dump)
                     if "UP_INVENTORY " in row and f" seq={epoch+1} " in row)
        key = f"id={wave} cgid=14 seq={epoch+1}"
        pages = [p for p in range(256) if masks[wave-1] >> p & 1]
        slots = ",".join(str(n) for n in (pages[-gap:] if wave == 2 else pages[:gap]))
        work = [f"vmscan: UP_REJOIN start {key} missing={gap} slots={slots}"]
        if wave == 1:
            work += ["Workqueue: mm_percpu_wq ub_rejoin_cpu", "Call Trace:", " <TASK>",
                     " upager_lru_rejoin_local+0x1/0x10", " ub_rejoin_cpu.isra.0+0x1/0x10",
                     " process_scheduled_works+0x1/0x10", " worker_thread+0x1/0x10",
                     " ? process_scheduled_works+0x1/0x10", " </TASK>"]
        work.append(f"vmscan: UP_REJOIN finish {key} moved={gap} batches=1 last_cpu=0 kept=2 "
                    f"elapsed_ns={wave * 70000} slots={slots}")
        dump[start + 1:start + 1] = work
    result = dict(epochs=epochs, masks=masks, missing=missing, period=period, refs=96, drain=drain)
    return serial, dump, result


class RejoinTests(TestCase):
    def test_positive(self):
        for period in (8000, 60000):
            for post in (16, 17, 18):
                with self.subTest(period=period, post=post):
                    self.assertEqual(verify_rejoin(*fixture(period, post), 1), [70000, 140000, 210000])
        self.assertEqual(verify_rejoin(*fixture(gaps=(28, 28, 28)), 1), [70000, 140000, 210000])

    def test_one_cpu_batch_capacity(self):
        # lru_add drains as soon as the 31st entry arrives. A worker
        # cannot take all 32 victims from this single pending batch.
        for gap in (29, 30, 31, 32):
            serial, dump, result = fixture(gaps=(gap, gap, gap))
            with self.assertRaises(ValueError):
                verify_rejoin(serial, dump, result, 1)  # two other pending pages
            empty = [x.replace("kept=2", "kept=0") for x in dump]
            if gap <= 30:
                self.assertEqual(verify_rejoin(serial, empty, result, 1), [70000, 140000, 210000])
            else:
                with self.assertRaises(ValueError):
                    verify_rejoin(serial, empty, result, 1)

    def test_controls(self):
        for drain in (0, 1):
            serial, dump, result = fixture(gaps=(0, 0, 0), drain=drain)
            self.assertEqual(verify_rejoin(serial, dump, result, 1), [])
            with self.assertRaises(ValueError):
                verify_rejoin(serial, dump + ["vmscan: UP_REJOIN start"], result, 1)
            with self.assertRaises(ValueError):
                verify_rejoin(serial, dump, dict(result, refs=95), 1)
            for flag in ("", " upager_lru_rejoin=0"):
                old = [line.replace(" upager_lru_rejoin=1", flag) for line in dump]
                self.assertEqual(verify_rejoin(serial, old, dict(result, refs=73), 0), [])
                with self.assertRaises(ValueError):
                    verify_rejoin(serial, old, result, 1)
                with self.assertRaises(ValueError):
                    verify_rejoin(serial, old + ["UP_REJOIN finish"], result, 0)
        for kw in (dict(drain=1), dict(gaps=(0, 3, 4)), dict(post_tick=19)):
            with self.assertRaises(ValueError):
                verify_rejoin(*fixture(**kw), 1)

    def test_integration(self):
        serial, dump, result = fixture()
        work = verify_rejoin(serial, dump, result, 1)
        boot = verify_resident_dump(serial, dump, result["epochs"], 14, result["missing"],
                                    worker_stack=bool(work))
        self.assertEqual(boot, serial[0].split()[1])

    def reject_changes(self, cases, *, serial_log=False):
        for old, new in cases:
            with self.subTest(old=old, new=new):
                serial, dump, result = fixture()
                lines = serial if serial_log else dump
                i = next(i for i, line in enumerate(lines) if old in line)
                lines[i] = lines[i].replace(old, new, 1)
                with self.assertRaises(ValueError):
                    verify_rejoin(serial, dump, result, 1)

    def test_work(self):
        self.reject_changes([
            ("upager_lru_rejoin=1", "upager_lru_rejoin=1 upager_lru_rejoin=1"),
            ("upager_lru_rejoin=1", "upager_lru_rejoin=0 upager_lru_rejoin=1"),
            ("start id=1", "start id=2"), ("finish id=3", "finish id=2"),
            ("start id=1 cgid=14", "start id=1 cgid=15"),
            ("finish id=1 cgid=14 seq=16", "finish id=1 cgid=14 seq=17"),
            ("missing=3", "missing=2"), ("moved=3", "moved=2"),
            ("batches=1", "batches=2"), ("last_cpu=0", "last_cpu=1"),
            ("kept=2", "kept=30"), ("elapsed_ns=70000", "elapsed_ns=0"),
            ("elapsed_ns=70000", f"elapsed_ns={2**64}"),
            ("elapsed_ns=70000 slots=0,1,2", "elapsed_ns=70000 slots=0,1,3"),
            ("seq=17 pages=256 eligible=256", "seq=17 pages=256 eligible=255"),
            ("Workqueue: mm_percpu_wq", "Workqueue: wrong_wq"),
            ("mm_percpu_wq ub_rejoin_cpu", "mm_percpu_wq other"),
            (" upager_lru_rejoin_local+", " ? upager_lru_rejoin_local+"),
            (" ub_rejoin_cpu.", " ? ub_rejoin_cpu."),
            (" process_scheduled_works+", " ? process_scheduled_works+"),
            (" process_scheduled_works+", " process_one_work+"),
            (" worker_thread+", " ? worker_thread+"),
        ])
        serial, dump, result = fixture()
        for slots in ("0,1", "0,0,1", "1,0,2", "0,1,32", "0,1,256", "00,1,2", "0,1,2,"):
            with self.subTest(slots=slots), self.assertRaises(ValueError):
                verify_rejoin(serial, [x.replace("slots=0,1,2", "slots=" + slots) for x in dump],
                              result, 1)

    def test_order_and_completeness(self):
        serial, dump, result = fixture()
        events = [i for i, row in enumerate(dump) if "UP_REJOIN " in row]
        first, last = events[:2]
        for i in events:
            for replacement in ([], [dump[i], dump[i]]):
                with self.assertRaises(ValueError):
                    verify_rejoin(serial, dump[:i] + replacement + dump[i+1:], result, 1)
        for i, j in [(first-1, first), (last, last+1), (first+4, first+5),
                     (first+1, first+2), (first, last)]:
            rows = dump.copy()
            rows[i], rows[j] = rows[j], rows[i]
            with self.assertRaises(ValueError):
                verify_rejoin(serial, rows, result, 1)
        with self.assertRaises(ValueError):
            verify_rejoin(serial, dump[:first+1] + dump[last:], result, 1)

    def test_identity_and_delayed_eligibility(self):
        self.reject_changes([
            ("unknown=3 fresh=29", "unknown=3 fresh=32"),
            ("unknown=3 fresh=29", "unknown=0 fresh=29"),
            ("fresh=3 available=125", "fresh=0 available=125"),
            ("fresh=3 available=125", "fresh=3 available=128"),
            ("epoch=18 young=128 unknown=0 fresh=0 available=128",
             "epoch=18 young=128 unknown=0 fresh=0 available=125"),
            ("refaults=29", "refaults=32"), ("refaults=32", "refaults=29"),
            ("tick=18 ", "tick=19 "), ("tick=19 ", "tick=20 "),
        ], serial_log=True)
        serial, dump, result = fixture()
        for bad in (dict(result, refs=95), dict(result, epochs=[15, 45, 73]),
                    dict(result, masks=result["masks"][::-1])):
            with self.assertRaises(ValueError):
                verify_rejoin(serial, dump, bad, 1)


if __name__ == "__main__":
    main()
