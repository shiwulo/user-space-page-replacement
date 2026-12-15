# SPDX-License-Identifier: GPL-2.0
"""Synthetic debugfs and printk transcripts only. No guest or perf activity."""
from pathlib import Path
from unittest import TestCase, main
from unittest.mock import patch

from check_native_path import MODE, verify


def fixture(pages=8192, zero=False, count=16, flow=0):
    scans, paths = [], []
    for seq in range(1, count + 1 + zero):
        head = (f"UP_SCAN seq={seq} cgid=14 nid=0 proactive=1 max_charge=0 "
                "kswapd=0 root=0 ")
        path = f"UP_SCAN_PATH seq={seq} caller=lru_gen_shrink_lruvec "
        if seq == 1 and zero:
            scans.append(head + "priority=12 generation=3 budget=0 progress=0 scanned=0 "
                         "reclaimed=0 stop=nonpositive")
            paths.append(path + "reason=shift swappiness=0 get_nr_to_scan=0 evict_folios=-1 "
                         "should_abort_scan=-1 try_to_shrink_lruvec=0 up_choose=-1 "
                         "get_type_to_scan=-1 get_tier_idx=-1 tier2=-1 sort_folio=0 sorted=0 "
                         "isolate_folio=0 isolated=0 skipped=0 raw=-1 advanced=-1 forced=-1")
        else:
            scans.append(head + "priority=5 generation=3 budget=32 progress=32 scanned=32 "
                         "reclaimed=32 stop=budget")
            paths.append(path + "reason=shift swappiness=0 get_nr_to_scan=32 evict_folios=32 "
                         "should_abort_scan=-1 try_to_shrink_lruvec=0 up_choose=0 "
                         "get_type_to_scan=1 get_tier_idx=3 tier2=-1 sort_folio=32 sorted=0 "
                         "isolate_folio=32 isolated=32 skipped=0 raw=32 advanced=0 forced=0")
    n = len(scans)
    freed = count * 32
    scanned = freed
    layout, reports = [], []
    if flow:
        # Half of the 64 examined pages in the first pass survive.
        scans[0] = scans[0].replace("=32", "=64").replace("reclaimed=64", "reclaimed=32")
        paths[0] = paths[0].replace("=32", "=64")
        scanned += 32
        resident = pages - freed
        vmas = 1 if flow == 1 else pages
        branch = "single=0 walk=32 adjacent=14" if flow == 1 else "single=32 walk=0 adjacent=0"
        layout = [f"NATIVE_FLOW mode={flow} vmas={vmas} resident={resident} disabled=1 restored=1"]
        reports = [f"UP_LRU_FLOW cgid=14 fill_add={resident} drain_del={resident} "
                   f"isolate_del={scanned} failed=0 cold={freed} contended=0 special=0 "
                   f"{branch} foreign=0 large=0"] * 2
    return "\r\n".join([
        "BATCH_BOOT guest", f"START {MODE}",
        f"NATIVE_SCAN_SETUP cgid=14 pages={pages} waves=4 request_pages=128 swappiness=0",
        *(f"NATIVE_SCAN_WAVE wave={i} requested=128 latency_ns=500 rc=0" for i in range(1, 5)),
        f"NATIVE_SCAN_RESULT pgscan={scanned} pgsteal={freed} pgscan_proactive={scanned} "
        f"pgsteal_proactive={freed} pgscan_direct=0 pgsteal_direct=0 pgscan_kswapd=0 "
        f"pgsteal_kswapd=0 oom=0 oom_kill=0 missing={freed} checked_bytes={pages * 4096} "
        f"data_ok=1 post={pages}", *layout, *scans,
        f"UP_SCAN_TOTAL capacity=256 attempted={n} records={n} dropped=0 pending=0", *paths,
        f"UP_SCAN_PATH_TOTAL records={n} omitted=0", *reports, f"END {MODE} 0",
        "BATCH_COMPLETE failed=0", "reboot: Power down", ""])


def check(raw, flow=0):
    with patch.object(Path, "read_bytes", return_value=raw.encode("ascii")):
        return verify(MODE, "serial.raw", flow)


class NativePath(TestCase):
    def reject_changes(self, raw, changes, flow=0, copies=1):
        for before, after in changes:
            with self.subTest(change=(before, after)):
                self.assertIn(before, raw)
                with self.assertRaises(ValueError):
                    check(raw.replace(before, after, copies), flow)

    def test_flow_layouts(self):
        for mode, vmas in [(1, 1), (2, 8192)]:
            raw = fixture(flow=mode)
            self.assertIn(f"flow={mode} vmas={vmas} resident=7680", check(raw, mode))
            self.assertIn("records=128", check(fixture(count=128, flow=mode), mode))
            self.assertIn("records=193", check(fixture(count=193, flow=mode), mode))
            with self.assertRaises(ValueError):
                check(fixture(count=257, flow=mode), mode)
            self.reject_changes(raw, [
                (f"vmas={vmas}", "vmas=2"), ("resident=7680", "resident=7681"),
                ("disabled=1", "disabled=0"), ("restored=1", "restored=0"),
                ("cold=512", "cold=513"), ("pending=0", "pending=1"),
                ("isolated=32", "isolated=31"), ("omitted=0", "omitted=1")], mode)
            for invalid in (0, 3 - mode, -1, 3, True):
                with self.subTest(mode=mode, invalid=invalid), self.assertRaises(ValueError):
                    check(raw, invalid)
            for wrong in (fixture(), fixture(2048, zero=True, flow=mode)):
                with self.assertRaises(ValueError):
                    check(wrong, mode)

    def test_flow_repeated_errors(self):
        # Mutate both snapshots identically so equality alone cannot pass.
        self.reject_changes(fixture(flow=1), [
            ("UP_LRU_FLOW cgid=14", "UP_LRU_FLOW cgid=15"),
            ("fill_add=7680", "fill_add=7679"), ("drain_del=7680", "drain_del=7679"),
            ("isolate_del=544", "isolate_del=511"), ("failed=0 cold", "failed=1 cold"),
            ("foreign=0", "foreign=1"), ("large=0", "large=1"), ("walk=32", "walk=31"),
            ("adjacent=14", "adjacent=0"), ("cold=512", "cold=18446744073709551616"),
            ("adjacent=14", "adjacent=2017"), ("cold=512", "cold=511"),
            ("contended=0", "contended=-1"), ("special=0", "special=01")], 1, 2)
        self.reject_changes(fixture(flow=2), [
            ("single=32", "single=0"), ("walk=0", "walk=1"), ("adjacent=0", "adjacent=1")],
            2, 2)

    def test_flow_record_order(self):
        raw = fixture(flow=1)
        rows = raw.split("\r\n")
        for marker in ("NATIVE_FLOW ", "UP_LRU_FLOW "):
            i = next(i for i, row in enumerate(rows) if row.startswith(marker))
            line = rows[i] + "\r\n"
            prev = rows[i - 1] + "\r\n"
            self.reject_changes(raw, [(line, ""), (line, line * 2), (prev + line, line + prev)], 1)

    def test_flow_scan_and_steal_differ(self):
        # One more isolated page survives. It stays resident through both switches.
        raw = (fixture(flow=1).replace("reclaimed=32", "reclaimed=31", 1)
               .replace("pgsteal=512", "pgsteal=511")
               .replace("pgsteal_proactive=512", "pgsteal_proactive=511")
               .replace("missing=512", "missing=511").replace("=7680", "=7681")
               .replace("cold=512", "cold=511").replace("walk=32", "walk=33"))
        self.assertIn("resident=7681", check(raw, 1))
        self.reject_changes(raw, [("isolate_del=544", "isolate_del=511"),
                                  ("=7681", "=7680")], 1, 3)

    def test_full_and_capped(self):
        result = check(fixture())
        for field in ("evict_folios_calls=16", "sort_folio_calls=512", "isolate_folio_calls=512",
                      "should_abort_scan_calls=0", "try_to_shrink_lruvec_returns=16"):
            self.assertIn(field, result.split())
        self.assertIn("records=128", check(fixture(count=128)))
        with self.assertRaises(ValueError):
            check(fixture(count=129))

    def test_small_working_set(self):
        raw = fixture(2048, zero=True)
        self.assertIn("shift_zero=1", check(raw))
        with self.assertRaises(ValueError):
            check(fixture(2048))
        self.reject_changes(raw, [
            ("evict_folios=-1", "evict_folios=0"), ("get_type_to_scan=-1", "get_type_to_scan=1"),
            ("sort_folio=0", "sort_folio=1"), ("raw=-1", "raw=0"),
            ("reason=shift", "reason=stalled"), ("post=2048", "post=8192"),
            ("checked_bytes=8388608", "checked_bytes=33554432")])

    def test_aging(self):
        raw = (fixture(zero=True).replace("priority=12", "priority=11")
               .replace("generation=3", "generation=4").replace("budget=0", "budget=-1")
               .replace("reason=shift", "reason=aged", 1).replace("get_nr_to_scan=0", "get_nr_to_scan=-1")
               .replace("try_to_shrink_lruvec=0", "try_to_shrink_lruvec=1", 1))
        self.assertIn("rotate_true=1", check(raw))
        self.reject_changes(raw, [
            ("reason=aged", "reason=min"), ("priority=11", "priority=12"),
            ("generation=4", "generation=3"), ("try_to_shrink_lruvec=1", "try_to_shrink_lruvec=0")])

    def test_continue_and_no_progress(self):
        raw = (fixture().replace("budget=32 progress=32 scanned=32", "budget=64 progress=32 scanned=32", 1)
               .replace("budget=32 progress=32 scanned=32", "budget=32 progress=32 scanned=64", 1)
               .replace("stop=budget", "stop=continue", 1).replace("get_nr_to_scan=32", "get_nr_to_scan=64", 1)
               .replace("should_abort_scan=-1 try_to_shrink_lruvec=0",
                        "should_abort_scan=0 try_to_shrink_lruvec=-1", 1))
        self.assertIn("should_abort_scan_calls=1", check(raw))
        self.reject_changes(raw, [("should_abort_scan=0", "should_abort_scan=-1"),
                                  ("try_to_shrink_lruvec=-1", "try_to_shrink_lruvec=0")])
        forced = (fixture().replace("progress=32 scanned=32", "progress=0 scanned=0", 1)
                  .replace("stop=budget", "stop=no_progress", 1)
                  .replace("evict_folios=32", "evict_folios=0", 1).replace("forced=0", "forced=1", 1))
        self.assertIn("stop_no_progress=1", check(forced))
        advanced = (fixture().replace("progress=32 scanned=32", "progress=33 scanned=33", 1)
                    .replace("evict_folios=32", "evict_folios=33", 1)
                    .replace("advanced=0", "advanced=1", 1))
        self.assertIn("stop_budget=16", check(advanced))

    def test_scope_and_calls(self):
        self.reject_changes(fixture(), [
            ("cgid=14 nid=0", "cgid=15 nid=0"), ("proactive=1", "proactive=0"),
            ("caller=lru_gen_shrink_lruvec", "caller=shrink_one"),
            ("reason=shift", "reason=offline"), ("get_nr_to_scan=32", "get_nr_to_scan=31"),
            ("evict_folios=32", "evict_folios=31"), ("should_abort_scan=-1", "should_abort_scan=0"),
            ("try_to_shrink_lruvec=0", "try_to_shrink_lruvec=1"), ("up_choose=0", "up_choose=1"),
            ("get_type_to_scan=1", "get_type_to_scan=0"), ("get_tier_idx=3", "get_tier_idx=4"),
            ("tier2=-1", "tier2=0"), ("stop=budget", "stop=abort")])

    def test_counts_and_loss(self):
        # A sorted two-page folio consumes one unit of quota. The remaining
        # 31 folios are isolated, while raw progress includes both sorted pages.
        large = (fixture().replace("progress=32 scanned=32 reclaimed=32",
                                   "progress=33 scanned=33 reclaimed=31", 1)
                 .replace("evict_folios=32", "evict_folios=33", 1)
                 .replace("sorted=0 isolate_folio=32 isolated=32 skipped=0 raw=32",
                          "sorted=2 isolate_folio=31 isolated=31 skipped=0 raw=33", 1)
                 .replace("=512 ", "=511 "))
        self.assertIn("isolate_folio_calls=511", check(large))
        self.reject_changes(fixture(), [
            ("sort_folio=32", "sort_folio=33"), ("sorted=0", "sorted=1"),
            ("isolate_folio=32", "isolate_folio=31"), ("isolated=32", "isolated=31"),
            ("skipped=0", "skipped=1"), ("raw=32", "raw=31"), ("advanced=0", "advanced=1"),
            ("forced=0", "forced=1"), ("UP_SCAN_PATH seq=2", "UP_SCAN_PATH seq=1"),
            ("dropped=0", "dropped=1"), ("pending=0", "pending=1"), ("omitted=0", "omitted=1"),
            ("UP_SCAN_PATH_TOTAL records=16", "UP_SCAN_PATH_TOTAL records=15"),
            ("UP_SCAN_PATH_TOTAL", "unexpected\r\nUP_SCAN_PATH_TOTAL"), ("oom=0", "oom=1")])
        with self.assertRaisesRegex(ValueError, "pgscan"):
            check(fixture().replace("pgscan=512", "pgscan=513")
                  .replace("pgscan_proactive=512", "pgscan_proactive=513"))


if __name__ == "__main__":
    main()
