"""Synthetic logs only. Do not run the guest fixture."""
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import tempfile
import unittest

from check_batch_run import verify


def example(taken=1366, offered=7600):
    lines = [
        "BATCH_BOOT synthetic",
        "START kswapd-handoff",
        "PRE free=3076 min=1024 low=1280 high=1536 managed=187373 bg=0 direct=0 used=685768704",
        "ZONE start=3076 min=1024 low=3740 high=6456 managed=187373 scale=145",
        "ZONE_END free=6508 high=6456 stable=1",
    ]
    total = taken + 512
    quota = offered // 512 * 256 + min(offered % 512, 256)
    for slot, count, n, selected in [(0, 8192, 512, 512), (1, offered, taken, quota)]:
        lines.append(f"BG_TICKET slot={slot} offered={count} selected={selected} before_retire={n} "
                     f"taken={n} isolated={n} reclaimed={n} direct=0 kswapd={n} "
                     f"unused={selected-n} expired=0 fallback=0")
        for i in range(0, selected, 64):
            offsets = "".join(f"{slot*512+j:04x}" for j in range(i, min(selected, i+64)))
            lines.append(f"BG_FIFO slot={slot} start={i} offsets={offsets}")
    for i in range(0, 8192, 256):
        bits = "".join(f"{(1 << max(0, min(total-j, 4))) - 1:x}" for j in range(i, i+256, 4))
        lines.append(f"BG_MISSING start={i} bits={bits}")
    lines += [
        f"BG_HANDOFF absent={total} mismatch=0 global_scan={total} direct=0 direct_steal=0",
        f"BG_WORK scan={total} steal={total} kscan={total} ksteal={total} dscan=0 dsteal=0 "
        f"file_delta={total} absent={total} anon=0 max=0 oom=0 data_ok=1",
        "END kswapd-handoff 0",
        "BATCH_COMPLETE failed=0",
    ]
    return "\n".join(lines) + "\n"


class Handoff(unittest.TestCase):
    def replay(self, text):
        with tempfile.TemporaryDirectory() as tmp, redirect_stdout(StringIO()):
            p = Path(tmp) / "serial.raw"
            p.write_text(text)
            verify(p, "kswapd-handoff")

    def test_complete(self):
        self.replay(example())
        self.replay(example(512))
        self.replay(example(3840, 7680))
        self.replay(example(1024, 7201))

    def test_threshold_and_quota(self):
        for n, offered in ((511, 7600), (0, 7680), (3200, 7681), (3841, 7680)):
            with self.assertRaises(ValueError):
                self.replay(example(n, offered))

    def test_mutations(self):
        raw = example()
        for old, new in (
            ("before_retire=1366", "before_retire=0"),
            ("kswapd=1366", "kswapd=1365"),
            ("direct=0 kswapd=1366", "direct=1 kswapd=1366"),
            ("fallback=0", "fallback=1"),
            ("expired=0", "expired=1"),
            ("selected=512", "selected=511"),
            ("unused=2474", "unused=2473"),
            ("offsets=02000201", "offsets=00000201"),
            ("offsets=02000201", "offsets=20000201"),
            ("offsets=02000201", "offsets=02010201"),
            ("offsets=02000201", "offsets=1fff0201"),
            ("offsets=00000001", "offsets=0001"),
            ("fffff30000", "fffff50000"),
            ("mismatch=0", "mismatch=1"),
            ("global_scan=1878", "global_scan=1877"),
            ("direct_steal=0", "direct_steal=1"),
            ("ksteal=1878", "ksteal=1877"),
            ("dscan=0", "dscan=1"),
            ("data_ok=1", "data_ok=0"),
            ("scale=145", "scale=130"),
        ):
            with self.subTest(old=old, new=new):
                self.assertIn(old, raw)
                with self.assertRaises(ValueError):
                    self.replay(raw.replace(old, new, 1))

    def test_deleted_and_duplicate_records(self):
        lines = example().splitlines()
        for i in range(len(lines)):
            for copies in (0, 2):
                with self.subTest(i=i, copies=copies), self.assertRaises(ValueError):
                    self.replay("\n".join(lines[:i] + [lines[i]] * copies + lines[i+1:]))


if __name__ == "__main__":
    unittest.main()
