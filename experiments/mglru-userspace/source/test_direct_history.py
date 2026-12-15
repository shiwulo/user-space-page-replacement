"""Direct file replay with two tickets and a known set of missing pages."""
from contextlib import redirect_stdout
import io
import unittest

from check_direct_history import verify_direct


def sample():
    # 320 from the first ticket and the first 192 of the next.
    ids = [i for i in range(8192) if i % 4][:640]
    absent = set(ids[:512])
    for phase in range(3):
        for start in range(0, 8192, 512):
            bits = "".join(str(int(i in absent)) for i in range(start, start + 512))
            yield f"COLD phase={phase} start={start} absent={bits}"
        yield f"WAVE phase={phase} generation={2*phase+2} absent=512"
    for gen in (1, 3, 5):
        for k in range(2):
            ticket = ids[k*320:k*320+320]
            seq = (gen+k)*4
            for start in range(0, 320, 32):
                chunk = ",".join(map(str, ticket[start:start+32]))
                yield f"COLD seq={seq} start={start} ids={chunk}"
            yield f"STAGED generation={gen+k} seq={seq} selected=320"
        for k, n in enumerate((320, 192)):
            yield (f"RETIRED generation={gen+k} taken={n} isolated={n} reclaimed={n} "
                   f"unused={320-n} expired=0 fallback=0")
    yield "STOP generations=6 taken=1536 reclaimed=1536 error=0"
    yield "POLICY scan=1536 steal=1536 bg=0 data_ok=1 oom=0"
    yield "END dual-even 0"


class TestDirectHistory(unittest.TestCase):
    def replay(self, text):
        lines = iter(text.splitlines())

        def take(prefix):
            line = next(lines, "")
            if not line.startswith(prefix):
                raise ValueError(line)
            return line

        with redirect_stdout(io.StringIO()):
            verify_direct(take, "dual-even")
        self.assertIsNone(next(lines, None))

    def test_pair(self):
        self.replay("\n".join(sample()))

    def test_corruption(self):
        text = "\n".join(sample())
        for old, new in (
            ("absent=0111", "absent=1011"),  # hot eviction
            ("absent=0111", "absent=0011"),
            ("ids=1,2,3,", "ids=5,2,3,"),  # duplicate
            ("ids=1,2,3,", "ids=8193,2,3,"),
            ("ids=1,2,3,", "ids=8001,2,3,"),  # wrong FIFO
            ("ids=1,2,3,", "ids=4,2,3,"),
            ("ids=427,429,", "ids=1,429,"),  # live overlap
            ("seq=4 start=32", "seq=4 start=31"),
            ("seq=4 start=32", "seq=8 start=32"),
            ("generation=2 absent", "generation=3 absent"),
            ("isolated=320", "isolated=319"),
            ("fallback=0", "fallback=1"),
            ("scan=1536", "scan=1537"),
        ):
            with self.subTest(old=old, new=new):
                self.assertIn(old, text)
                with self.assertRaises(ValueError):
                    self.replay(text.replace(old, new, 1))
