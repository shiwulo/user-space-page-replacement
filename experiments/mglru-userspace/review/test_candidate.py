"""In-memory counterexamples for the candidate inventory."""
import unittest
from check_candidate import digest, init_files, observations


def member(name, data=b"", mode=0o100644):
    def aligned(blob):
        return blob + b"\0" * (-len(blob) % 4)
    fields = [1, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name) + 1, 0]
    header = "070701" + "".join(f"{n:08x}" for n in fields)
    return aligned(header.encode() + name.encode() + b"\0") + aligned(data)


class Candidate(unittest.TestCase):
    def test_missing_not_zero(self):
        counts = observations(self.serial(), "abc")
        self.assertIsNone(counts["victim_reply_drop"])
        self.assertEqual(counts["victim_req_submit"], 6)

    @staticmethod
    def serial():
        return ("G78_GUEST_COMMIT abc\nG78_TRACE_BEGIN\nBAD 0\n"
                "EV first victim_req_submit 5\nEV second victim_req_submit 1\nG78_TRACE_END\n")

    def test_bad_summary(self):
        for before, after in (("abc", "bad"), ("BAD 0", "BAD 1"), (" 5", " -1"),
                              ("second", "first"), ("G78_TRACE_END", ""),
                              ("victim_req_submit", "unknown"), ("BAD 0", "BAD 0\nBAD 0")):
            with self.subTest(after=after), self.assertRaises(ValueError):
                observations(self.serial().replace(before, after), "abc")

    def test_archive(self):
        record, end = member("init", b"hello"), member("TRAILER!!!")
        self.assertEqual(init_files(record + end), {"init": digest(b"hello")})
        for data in (record, record + record + end, member("init", mode=0o120777) + end,
                     record[:111], record + end + b"x", b"not an archive"):
            with self.assertRaises(ValueError):
                init_files(data)


if __name__ == "__main__":
    unittest.main()
