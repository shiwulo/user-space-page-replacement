"""Synthetic inputs only. No guest activity."""
import json
import unittest

from check_wait_budget import BUDGET, LIMIT, Unknown, check, unique

MS = 1_000_000


def sample(*groups):
    return dict(model="synthetic-wait-v1", lost=0,
                write_ids=[g[0]["write_id"] for g in groups],
                events=[row for g in groups for row in g])


def write(key, *rounds):
    # Each round supplies actual elapsed ns, nominal round limit ns and outcome.
    rows = []

    def put(kind, ts, **fields):
        rows.append(dict(write_id=key, event=kind, ts_ns=ts, **fields))

    t = pure = 0
    put("begin", t)
    for req, (elapsed, nominal, result) in enumerate(rounds, 1):
        t += 50 * MS  # dispatch or reclaim outside the measured window
        budget = BUDGET - pure
        put("submit", t, req_id=req, round_deadline_ns=t + nominal,
            budget_deadline_ns=t + budget)
        put("enter", t, req_id=req, arm_ns=min(budget, nominal))
        decision = t + (elapsed if result == "reply" else min(budget, nominal))
        t += elapsed
        pure += elapsed
        put("leave", t, req_id=req, result=result, decision_ns=decision)
    put("end", t + 100 * MS, submitted=len(rounds), pure_wait_ns=pure)
    return rows


def silence(key=1, elapsed=LIMIT):
    return write(key, (elapsed, BUDGET, "budget_timeout"))


def early():
    return write(1, (6 * MS, 10 * MS, "reply"), (10 * MS, 13 * MS, "reply"),
                 (12 * MS, 12 * MS, "budget_timeout"))


class Budget(unittest.TestCase):
    def first(self, rows):
        return check(sample(rows))["writes"][0]

    def issue(self, rows, expected):
        result = self.first(rows)
        self.assertEqual(result["state"], "violation")
        self.assertIn(expected, [i[1] for i in result["issues"]])

    def test_repeated_replies_then_silence(self):
        rows = early()
        self.assertEqual(rows[-3]["arm_ns"], 9 * MS)
        result = self.first(rows)
        self.assertEqual(result["state"], "consistent")
        self.assertEqual(result["pure_wait_ns"], 28 * MS)

    def test_nominal_reset_even_if_elapsed_under_limit(self):
        rows = early()
        rows[-4]["budget_deadline_ns"] = rows[-4]["ts_ns"] + BUDGET
        rows[-3]["arm_ns"] = 12 * MS
        self.issue(rows, "bad_deadline")
        self.issue(rows, "overarmed")

    def test_all_silent_boundary(self):
        self.assertEqual(self.first(silence())["state"], "consistent")
        self.issue(silence(elapsed=LIMIT + 1), "elapsed_overrun")

    def test_unarmed_silent_wait(self):
        rows = silence()
        rows[2]["arm_ns"] = 0
        self.issue(rows, "missing_arm")

    def test_tie(self):
        rows = silence()
        rows[3]["result"] = "round_timeout"
        self.issue(rows, "wrong_timeout")

    def test_timeout_before_deadline(self):
        rows = silence()
        rows[3]["decision_ns"] -= 1
        self.issue(rows, "wrong_timeout")

    def test_first_timeout_stops_write(self):
        rows = write(1, (5 * MS, 5 * MS, "round_timeout"), (MS, 5 * MS, "reply"))
        self.issue(rows, "submitted_after_stop")

    def test_wakeup_lag_exhausts_budget(self):
        rows = early()
        rows[3]["decision_ns"] -= 1
        rows[3]["ts_ns"] += 19 * MS
        rows[-1]["pure_wait_ns"] += 19 * MS
        self.issue(rows, "submitted_after_stop")

    def test_reply_on_deadline(self):
        rows = write(1, (10 * MS, 10 * MS, "reply"))
        self.issue(rows, "late_reply")
        rows[3]["decision_ns"] -= 1
        self.assertEqual(self.first(rows)["state"], "consistent")

    def test_decided_before_entry(self):
        rows = write(1, (MS, 10 * MS, "reply"))
        rows[2].update(ts_ns=rows[2]["ts_ns"] + 100, arm_ns=0)
        rows[3]["decision_ns"] -= MS
        rows[-1]["pure_wait_ns"] -= 100
        self.assertEqual(self.first(rows)["state"], "consistent")

    def test_dispatch_delay_reduces_arm(self):
        rows = silence()
        rows[2]["ts_ns"] += 1
        rows[-1]["pure_wait_ns"] -= 1
        self.issue(rows, "overarmed")

    def test_interleaving_and_all_failures(self):
        a, b, c = silence(1, LIMIT + 1), silence(2, LIMIT + 2), silence(3)
        data = sample(a, b, c)
        data["events"] = [r for group in zip(a, b, c) for r in group]
        report = check(data)
        self.assertEqual(report["failing_ids"], [1, 2])
        self.assertEqual(report["max_complete_wait_ns"], LIMIT + 2)

    def test_missing_events(self):
        for i in range(1, len(early())):
            rows = early()
            del rows[i]
            self.assertEqual(self.first(rows)["state"], "unknown")
        data = sample(silence())
        data["events"] = []
        self.assertIsNone(check(data)["max_complete_wait_ns"])

    def test_missing_write_keeps_other_violation(self):
        data = sample(silence(1, LIMIT + 1))
        data["write_ids"].append(2)
        report = check(data)
        self.assertEqual(report["writes"][1]["state"], "unknown")
        self.assertEqual(report["failing_ids"], [1])

    def test_zero_submitted(self):
        self.assertEqual(self.first(write(1))["state"], "unexercised")

    def test_bad_identity_timestamp_and_report(self):
        for i, key, value in [(1, "req_id", 2), (3, "ts_ns", 1), (2, "arm_ns", True)]:
            rows = silence()
            rows[i][key] = value
            self.assertEqual(self.first(rows)["state"], "unknown")
        rows = silence()
        rows[-1]["pure_wait_ns"] -= 1
        self.issue(rows, "sum_mismatch")

    def test_loss_and_duplicate_keys(self):
        data = sample(silence())
        data["lost"] = 1
        with self.assertRaises(Unknown):
            check(data)
        with self.assertRaises(Unknown):
            json.loads('{"lost":1,"lost":0}', object_pairs_hook=unique)


if __name__ == "__main__":
    unittest.main()
