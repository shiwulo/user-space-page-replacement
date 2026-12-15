"""Synthetic gate checks only. The real transcript must pass verify_daemon first."""
from contextlib import redirect_stdout
from io import StringIO
import unittest

from check_quota_guest import long_coverage


def samples(first, second, age_only=0):
    def gen(n, reason, early=0):
        return dict(count=n+early, overflow=0, gen=1, reason=reason, waits=0,
                    rows=[dict(taken_anon=0, taken_file=0)] * early +
                         [dict(taken_anon=1, taken_file=2)] * n)
    return [gen(0, "timer"), gen(first, "timer", age_only), gen(second, "stop")]


class TestQuotaLong(unittest.TestCase):
    def test_crossing(self):
        with redirect_stdout(StringIO()):
            long_coverage(samples(32, 33, 8))
            long_coverage(samples(64, 1))

    def test_rejected(self):
        overflow = samples(32, 33)
        overflow[1]["overflow"] = 1
        missing_stop = samples(32, 33)
        missing_stop[-1]["reason"] = "pri"
        no_refresh = samples(32, 33)
        no_refresh[1]["reason"] = "pri"
        for log in (samples(32, 32, 3), samples(65, 1), overflow, missing_stop, no_refresh):
            with self.assertRaises(ValueError), redirect_stdout(StringIO()):
                long_coverage(log)


if __name__ == "__main__":
    unittest.main()
