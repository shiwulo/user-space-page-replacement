# SPDX-License-Identifier: GPL-2.0
"""Mixed pending additions, close ordering and no-trace controls."""
from unittest import TestCase, main

from check_regular_rejoin import check_file


def frames(*names):
    return ["Call Trace:", " <TASK>", *(f" {name}+0x1/0x10" for name in names), " </TASK>"]


def fixture(suffix=""):
    mode = "regular-rejoin" + suffix
    early, enabled, trace = int(suffix == "-close"), int(suffix != "-off"), int(suffix != "-quiet")
    serial = ["REJOIN_FILE cgid=14 first=16 count=8 outside=4 resync=0 refresh=2 "
              f"early={early} issue_ns=32000 lru={8 * enabled} other_lru=0 stable=12 post_drain=12",
              f"END {mode} 0"]
    dump = [f"Kernel command line: upager_lru_rejoin={enabled} upager_inventory_trace={trace}",
            "vmscan: UP_PATH enabled=1 limit=16"]
    if trace:
        dump += ["vmscan: UP_INVENTORY event=1 cgid=14 seq=1 pages=8 eligible=0 off_lru=8"]
        dump += frames("ub_inventory_log", "ub_mglru_sample", "ub_ring_refresh",
                       "ub_ring_ioctl", "__x64_sys_ioctl")
    if enabled and trace:
        dump += ["vmscan: UP_REJOIN start id=1 cgid=14 seq=2 missing=8 slots=0,1,2,3,4,5,6,7"]
    dump += [f"UP_REJOIN_TEST ready early={early}"]
    if enabled and trace:
        dump += ["Workqueue: mm_percpu_wq ub_rejoin_cpu"]
        dump += frames("upager_lru_rejoin_local", "ub_rejoin_cpu", "process_scheduled_works", "worker_thread")
        dump += ["vmscan: UP_REJOIN finish id=1 cgid=14 seq=2 moved=8 batches=1 last_cpu=0 kept=4 "
                 "elapsed_ns=51000000 slots=0,1,2,3,4,5,6,7"]
        if not early:
            dump += ["vmscan: UP_INVENTORY event=2 cgid=14 seq=4 pages=8 eligible=8 off_lru=0"]
    return mode, serial, dump


class MixedBatchTests(TestCase):
    def test_modes(self):
        for suffix in ("", "-close", "-off", "-quiet"):
            with self.subTest(suffix=suffix):
                self.assertTrue(check_file(*fixture(suffix)))

    def test_probe(self):
        mode, serial, dump = fixture()
        for old, new in (("first=16", "first=0"), ("other_lru=0", "other_lru=1"),
                         ("stable=12", "stable=11"), ("lru=8", "lru=7"), ("post_drain=12", "post_drain=11"),
                         ("issue_ns=32000", "issue_ns=40000000"), ("resync=0", "resync=1")):
            with self.subTest(new=new), self.assertRaises(ValueError):
                check_file(mode, [x.replace(old, new) for x in serial], dump)

    def test_worker(self):
        mode, serial, dump = fixture()
        for old, new in (("kept=4", "kept=3"), ("last_cpu=0", "last_cpu=1"),
                         ("seq=2", "seq=3"), ("moved=8", "moved=7"),
                         ("6,7", "6,8"), ("seq=4", "seq=5"),
                         (" worker_thread+", " ? worker_thread+"), ("mm_percpu_wq", "other")):
            with self.subTest(new=new), self.assertRaises(ValueError):
                check_file(mode, serial, [x.replace(old, new) for x in dump])

    def test_close(self):
        mode, serial, dump = fixture("-close")
        row = next(x for x in dump if "UP_REJOIN_TEST" in x)
        dump.remove(row)
        for bad in (dump, [row, *dump], [*dump, row], [*dump[:-1], row, dump[-1]]):
            with self.assertRaises(ValueError):
                check_file(mode, serial, bad)

    def test_no_extra_events(self):
        for suffix in ("", "-off", "-close", "-quiet"):
            mode, serial, dump = fixture(suffix)
            for line in ("vmscan: UP_PATH fn=ub_ring_reclaim", "Call Trace:",
                         "vmscan: UP_INVENTORY event=3", "vmscan: UP_REJOIN start id=2"):
                with self.subTest(suffix=suffix, line=line), self.assertRaises(ValueError):
                    check_file(mode, serial, dump + [line])


if __name__ == "__main__":
    main()
