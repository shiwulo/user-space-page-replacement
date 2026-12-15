# SPDX-License-Identifier: GPL-2.0
"""Offline decision tests only. No simulated records count as hardware evidence."""
import importlib
import unittest

diag = importlib.import_module("qemu-pebs-diagnose")
CAP = ("KVM_PEBS_CAP perf_cap=0x225c0 format=5 baseline=0 ds_area_listed=1 "
       "enable_listed=1 data_cfg_listed=1 ldlat_listed=0\n")


class Diagnosis(unittest.TestCase):
    def test_layers(self):
        cap = diag.read_caps(CAP)
        self.assertEqual(diag.exposure(cap, 5, 0), "kvm_guest_match")
        self.assertEqual(diag.exposure(cap, 0, 0), "kvm_format_not_exposed_to_guest")
        self.assertEqual(diag.exposure(cap, 6, 0), "inconsistent_capabilities")
        self.assertEqual(diag.exposure(cap, 5, 1), "inconsistent_capabilities")
        self.assertEqual(diag.exposure(cap, None, None), "guest_format_not_reported")
        self.assertEqual(diag.exposure(None, 5, 0), "kvm_not_measured")
        self.assertEqual(diag.exposure({"format": 0}, 0, 0), "kvm_no_pebs_format")

    def test_inconsistent_kvm_evidence(self):
        for line in (CAP + CAP, CAP.replace("format=5", "format=6"),
                     CAP.replace("baseline=0", "baseline=1"), CAP.rstrip()):
            with self.subTest(line=line), self.assertRaises(ValueError):
                diag.read_caps(line)

    def test_layouts(self):
        self.assertEqual(diag.record_path(None, None), "unknown_record_format")
        self.assertEqual(diag.record_path(0, 0), "no_data_address_in_fmt0")
        self.assertEqual(diag.record_path(3, 0), "legacy_event_specific")
        for fmt in (4, 5, 6):
            self.assertEqual(diag.record_path(fmt, 0), "basic_only_no_meminfo")
            self.assertEqual(diag.record_path(fmt, 1), "adaptive_needs_raw_meminfo")
        self.assertEqual(diag.record_path(15, 0), "unknown_record_format")

    def test_permissions_are_separate(self):
        config = {"config1": "3"}
        result = {"reason": "open_failed", "err": "6"}
        cap = diag.read_caps(CAP)
        self.assertEqual(diag.event_reason(result, config, cap),
                         "extra_msr_unavailable_ldlat_unlisted")
        self.assertEqual(diag.event_reason(result, config, None), "extra_msr_unavailable")
        result["err"] = "13"
        self.assertEqual(diag.event_reason(result, config, cap), "perf_permission")

    def test_precision_and_address_are_independent(self):
        event = dict(status="verified", samples=24, exact=24, valid=22)
        adaptive = diag.record_path(5, 1)
        basic = diag.record_path(5, 0)
        matched = "kvm_guest_match"
        self.assertEqual(diag.address_status(matched, adaptive, {1: event}), "verified")
        for update in (dict(status="unverified"), dict(exact=23), dict(valid=0)):
            self.assertEqual(diag.address_status(matched, adaptive, {1: event | update}),
                             "unverified")
        self.assertEqual(diag.address_status(matched, basic, {1: dict(status="unverified")}),
                         "unverified")
        for layer, layout in ((matched, basic), ("inconsistent_capabilities", adaptive)):
            with self.assertRaises(ValueError):
                diag.address_status(layer, layout, {1: event})


if __name__ == "__main__":
    unittest.main()
