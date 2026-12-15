"""Read the pinned revision once, mutate only in-memory copies."""
import os
import unittest
from pathlib import Path

from check_i1 import A0, EVENTS, HEADER, M0, ROOT, SCAN, compare, read_blobs


class StaticAudit(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.files = read_blobs(Path(os.environ.get("I1_REPO", ".")))

    def changed(self, name, before, after):
        self.assertIn(before, self.files[name])
        return compare({**self.files, name: self.files[name].replace(before, after, 1)})

    def test_revision(self):
        report = compare(self.files)
        self.assertTrue(report["expected_static_pattern"])
        self.assertEqual(report["removed_line"], [76])
        self.assertEqual(set(report["declarations"]), set(EVENTS))
        self.assertEqual(report["wait_text_lines"]["msecs_to_jiffies_30"], [113])
        self.assertIn("binary_bytes", report["unknown"])
        self.assertIn("runtime_emitters", report["unknown"])

    def test_no_blind_line_removal(self):
        result = self.changed(SCAN[0], b"upager.h>\n", b"upager.h>\n\n")
        self.assertFalse(result["expected_static_pattern"])
        with self.assertRaises(ValueError):
            self.changed(SCAN[0], b"upager.h>", b"unrelated.h>")

    def test_whitespace_changes_hash(self):
        result = self.changed(SCAN[1], b"\n", b" \n")
        self.assertFalse(result["comparisons"]["static_m0_matches"][SCAN[1]])

    def test_budget_change(self):
        result = self.changed(SCAN[1], b"msecs_to_jiffies(30)", b"msecs_to_jiffies(25)")
        self.assertFalse(result["comparisons"]["wait_lines"])

    def test_event_substitution(self):
        result = self.changed(HEADER, b"TRACE_EVENT(native_semantic,",
                              b"TRACE_EVENT(non_admin_bypass,")
        self.assertFalse(result["comparisons"]["nine_declarations"])

    def test_line_match_is_not_execution(self):
        result = self.changed(SCAN[2], b"\n", b"\n/* trace_native_semantic( */\n")
        self.assertFalse(result["expected_static_pattern"])
        self.assertEqual(result["direct_text_hits"]["native_semantic"][SCAN[2]], [2])
        self.assertIn("runtime_emitters", result["unknown"])

    def test_cross_build_config(self):
        original = compare(self.files)["schema_config_sha256"].encode()
        a0 = compare(self.files)["a0_report"]["config_sha256"].encode()
        result = self.changed(A0 + "observed.json", a0, original)
        self.assertFalse(result["comparisons"]["configs_distinct"])

    def test_mixed_image_reports(self):
        wrong = compare(self.files)["historical_m0_report"]["arch/x86/boot/bzImage"].encode()
        a0 = compare(self.files)["a0_report"]["bzImage"].encode()
        result = self.changed(A0 + "README.md", a0, wrong)
        self.assertFalse(result["comparisons"]["reported_images_distinct"])
        self.assertFalse(result["comparisons"]["root_image_report_matches_a0"])

    def test_missing_or_duplicate_metadata(self):
        with self.assertRaises(KeyError):
            compare({p: data for p, data in self.files.items() if p != ROOT + "guest.config"})
        with self.assertRaises(ValueError):
            compare({**self.files, M0: self.files[M0] * 2})
        with self.assertRaises(ValueError):
            self.changed(A0 + "observed.json", b'a9d6cbff', b'')


if __name__ == "__main__":
    unittest.main()
