"""Matching compressed cluster timestamps to saved anonymous slots."""
from contextlib import redirect_stdout
import io
import unittest

from check_reuse import read_stamps


class TestRetryTimes(unittest.TestCase):
    sample = """QD_CLOCK gen=2 pass=0 count=4
QD_STAMP gen=2 pass=0 start=0 count=2 ns=100
QD_STAMP gen=2 pass=0 start=2 count=2 ns=120
QD_CLOCK gen=2 pass=1 count=3
QD_STAMP gen=2 pass=1 start=0 count=1 ns=130
QD_STAMP gen=2 pass=1 start=1 count=2 ns=140"""

    def replay(self, text):
        rows = iter(text.splitlines())

        def take(prefix):
            line = next(rows, "")
            if not line.startswith(prefix):
                raise ValueError(line)
            return line

        output = io.StringIO()
        with redirect_stdout(output):
            read_stamps(take, {"gen": 2, "reuse": {"selected": 4, "taken": 3},
                               "saved_fifo": [57, 21, 15, 888]}, {21})
        self.assertIsNone(next(rows, None))
        return output.getvalue()

    def test_mapping(self):
        report = self.replay(self.sample)
        self.assertIn("writeback 1 40 40", report)
        self.assertIn("other 2 20 30", report)

    def test_bad_spans(self):
        for a, b in (("gen=2", "gen=1"), ("pass=1", "pass=0"), ("start=2", "start=3"),
                     ("count=2", "count=0"), ("count=2", "count=5"), ("count=4", "count=5"),
                     ("ns=100", "ns=0"), ("ns=120", "ns=100"), ("ns=130", "ns=119"),
                     ("ns=140", "ns=18446744073709551616")):
            with self.subTest(value=b), self.assertRaises(ValueError):
                self.replay(self.sample.replace(a, b, 1))
