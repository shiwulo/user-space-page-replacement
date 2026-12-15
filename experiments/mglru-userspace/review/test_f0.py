"""Synthetic counterexamples. No guest data."""
import unittest

from check_f0 import check, unique


def sample(name="F1"):
    positive, probes, zeros, b = {
        "F-ROOT": ("root_direct direct_progress", "native_1", "kswapd_scan", "direct_bypass"),
        "F1": ("memcg_begin admin_write", "entry_2 native_2 entry_4 native_4", "kswapd_scan", ""),
        "F1m": ("memcg_begin small_write readback_ok", "entry_2 native_2", "", "same_page"),
        "F-RMAP": ("rmap_scan partial_access", "entry_6 enter_6 effect_6", "", ""),
        "F-SHADOW": ("shadow swap_pte refault_read readback_ok", "native_7 native_8", "", ""),
        "F-DEBUGFS": ("age_command evict_command age_valid evict_valid",
                      "entry_5 enter_5 effect_5 entry_4 native_4", "", ""),
        "F4-MAX": ("max_events direct_reclaimed readback_ok", "", "admin_write oom", "max_bypass"),
        "F4-KSWAPD": ("unlimited_max_high pressure kswapd_scan kswapd_reclaimed",
                      "native_3", "admin_write oom background_1 global_direct memcg_direct capped",
                      "kswapd_bypass"),
        "F-LIFECYCLE": ("mm_migrate css_offline", "entry_9 effect_9 entry_10 effect_10", "", ""),
    }[name]
    rows = []
    for phase in ("A1", "B", "A2"):
        m = dict.fromkeys(positive.split(), 1)
        m.update(dict.fromkeys(zeros.split(), 0))
        m.update(dict.fromkeys(probes.split(), int(phase != "B")))
        m.update(triggered=1, observable=1)
        if phase == "B":
            m.update(dict.fromkeys(b.split(), 1))
            m.update(wait_ns=0, rpc_submit=0)
        rows.append(dict(window=name + phase, phase=phase, probe_table="M1-probes-v1.0", build="a", boot="b",
                         cpus="0,1", tools="c", tracefs="d", workload="e", metrics=m))
    return dict(fixture=name, rows=rows)


def result(group):
    return check([group])["groups"][0]


class TestF0(unittest.TestCase):
    def test_all(self):
        groups = [sample(x) for x in ("F-ROOT", "F1", "F1m", "F-RMAP", "F-SHADOW",
                                      "F-DEBUGFS", "F4-MAX", "F4-KSWAPD", "F-LIFECYCLE")]
        report = check(groups)
        self.assertEqual(report["absent"], [])
        self.assertEqual([x["status"] for x in report["groups"]],
                         ["CONTROLS_PRESENT"] * 7 + ["REVIEW"] * 2)

    def test_missing_controls(self):
        for i in range(3):
            group = sample()
            group["rows"].pop(i)
            self.assertEqual(result(group)["status"], "INCONCLUSIVE")

    def test_incompatible_ids(self):
        for version in (None, "legacy", "M1-probes-v0.9"):
            group = sample()
            for row in group["rows"]:
                row["probe_table"] = version
            self.assertEqual(result(group)["status"], "INCONCLUSIVE")

    def test_stop(self):
        for key, value in (("oom", 1), ("readback_ok", 0), ("host_affected", 1)):
            group = sample()
            group["rows"][1]["metrics"][key] = value
            self.assertEqual(result(group)["status"], "INCONCLUSIVE")

    def test_identity(self):
        for key in ("build", "boot", "cpus", "tools", "tracefs", "workload"):
            group = sample()
            group["rows"][2][key] = "other"
            self.assertEqual(result(group)["status"], "INCONCLUSIVE")

    def test_counterexamples(self):
        for name, index, key in (
            ("F-ROOT", 0, "root_direct"), ("F1", 1, "triggered"), ("F1", 2, "entry_2"),
            ("F1m", 1, "same_page"), ("F-RMAP", 0, "effect_6"), ("F-SHADOW", 0, "native_7"),
            ("F-DEBUGFS", 1, "age_valid"), ("F4-MAX", 2, "max_events"),
            ("F4-KSWAPD", 0, "native_3"), ("F-LIFECYCLE", 1, "effect_10"),
        ):
            group = sample(name)
            m = group["rows"][index]["metrics"]
            m.update(native_4=1, effect_5=1)
            del m[key]
            self.assertEqual(result(group)["status"], "INCONCLUSIVE", key)

    def test_retained_entries(self):
        group = sample("F-LIFECYCLE")
        group["rows"][1]["metrics"].update(entry_9=7, entry_10=2)
        self.assertEqual(result(group)["status"], "REVIEW")

    def test_aging(self):
        group = sample()
        group["aging"] = True
        self.assertEqual(result(group)["status"], "INCONCLUSIVE")
        for row in group["rows"]:
            n = int(row["phase"] != "B")
            row["metrics"].update(entry_5=n, enter_5=n, effect_5=n)
        self.assertEqual(result(group)["status"], "CONTROLS_PRESENT")

    def test_conflicts_preserved(self):
        for name, key in (("F1", "entry_4"), ("F4-MAX", "wait_ns"),
                          ("F4-KSWAPD", "rpc_submit"), ("F-RMAP", "enter_6")):
            group = sample(name)
            group["rows"][1]["metrics"][key] = 1
            self.assertEqual(result(group)["status"], "ZERO_CONFLICT")
            group["rows"][0]["metrics"]["observable"] = 0
            self.assertEqual(result(group)["status"], "INCONCLUSIVE")
            self.assertTrue(result(group)["conflicts"])

    def test_denominator(self):
        group = sample("F4-KSWAPD")
        a, b, c = (r["metrics"] for r in group["rows"])
        a.update(capped=1, global_direct=8)
        b.update(memcg_direct=None)
        c.update(triggered=0)
        report = check([group])
        self.assertEqual(report["background_total"], 3)
        self.assertEqual(report["background_counts"], dict(mixed=1, unknown=1, untriggered=1))
        self.assertEqual(report["groups"][0]["background"][0]["capped"], 1)
        a["global_direct"] = 0
        b["memcg_direct"] = 1
        c["triggered"] = 1
        self.assertEqual(check([group])["background_counts"], dict(capped=1, mixed=1, pure=1))

    def test_invalid(self):
        for n in (-1, True, 1.0, "0", 2):
            group = sample()
            group["rows"][0]["metrics"]["observable"] = n
            with self.assertRaises(ValueError):
                result(group)
        with self.assertRaises(ValueError):
            check([sample(), sample()])
        with self.assertRaises(ValueError):
            unique([("a", 1), ("a", 2)])


if __name__ == "__main__":
    unittest.main()
