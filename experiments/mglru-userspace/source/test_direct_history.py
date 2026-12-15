"""Direct file replay with two tickets and a known set of missing pages."""
from contextlib import redirect_stdout
import io
import unittest

from check_direct_history import verify_direct


def sample(live=False, phases=3):
    # 320 from the first ticket and the first 192 of the next.
    choices = []
    for phase in range(phases):
        stripe = phase % 2 if live else 0
        ids = [i for i in range(8192) if i % 4 != stripe][:640]
        choices.append(ids)
        absent = set(ids[:512])
        for start in range(0, 8192, 512):
            bits = "".join(str(int(i in absent)) for i in range(start, start + 512))
            yield f"COLD phase={phase} start={start} absent={bits}"
        yield f"WAVE phase={phase} generation={2*phase+2} absent=512"
    for gen in range(1, phases*2, 2):
        phase = gen // 2
        ids = choices[phase]
        for k in range(2):
            ticket = ids[k*320:k*320+320]
            seq = (gen+k)*4
            if live:
                bits = ("22" if phase % 2 == 1 else "11") * 1024
                yield f"COLD seq={seq} bitmap={bits}"
            for start in range(0, 320, 32):
                chunk = ",".join(map(str, ticket[start:start+32]))
                yield f"COLD seq={seq} start={start} ids={chunk}"
            yield f"STAGED generation={gen+k} seq={seq} selected=320"
        for k, n in enumerate((320, 192)):
            yield (f"RETIRED generation={gen+k} taken={n} isolated={n} reclaimed={n} "
                   f"unused={320-n} expired=0 fallback=0")
    total = phases * 512
    yield f"STOP generations={phases*2} taken={total} reclaimed={total} error=0"
    yield f"POLICY scan={total} steal={total} bg=0 data_ok=1 oom=0"
    yield "END live-even 0" if live else "END dual-even 0"


class TestDirectHistory(unittest.TestCase):
    def replay(self, text, mode="dual-even"):
        lines = iter(text.splitlines())

        def take(prefix):
            line = next(lines, "")
            if not line.startswith(prefix):
                raise ValueError(line)
            return line

        with redirect_stdout(io.StringIO()):
            verify_direct(take, mode)
        self.assertIsNone(next(lines, None))

    def test_pair(self):
        self.replay("\n".join(sample()))

    def test_rotating_bitmap(self):
        text = "\n".join(sample(True))
        self.replay(text, "live-even")
        for original, bad in (("bitmap=" + "22"*1024, "bitmap=" + "11"*1024),
                              ("seq=16 bitmap=", "seq=12 bitmap="),
                              ("bitmap=22", "bitmap=11"),
                              ("bitmap=11", "bitmap=1")):
            with self.subTest(original=original[:12]):
                self.assertIn(original, text)
                with self.assertRaises(ValueError):
                    self.replay(text.replace(original, bad, 1), "live-even")

    def test_immediate_pressure(self):
        lines = []
        for line in sample(True):
            if line.startswith(("COLD phase=1 start=0 ", "COLD phase=2 start=0 ")):
                phase = int(line.split()[1][-1])
                lines.append(f"COLD pressure={phase} elapsed_ns=3344556")
            if line.startswith(("WAVE phase=1 ", "WAVE phase=2 ")):
                line = line.replace("generation=4", "generation=0").replace("generation=6", "generation=0")
            lines.append(line)
        text = "\n".join(lines).replace("END live-even", "END rush-even")
        self.replay(text, "rush-even")
        for mode in ("wake-even", "lead-even"):
            updated = text.replace("END rush-even", "END " + mode)
            if mode == "lead-even":
                updated = updated.replace("elapsed_ns=3344556", "elapsed_ns=3344556 lead_ns=531000")
            pulses = "COLD pulses=2 wakes=2"
            updated = updated.replace("STOP generations=", pulses + "\nSTOP generations=")
            self.replay(updated, mode)
            for bad in ("COLD pulses=1 wakes=1", "COLD pulses=2 wakes=0", "COLD pulses=2 wakes=3"):
                with self.subTest(mode=mode, bad=bad), self.assertRaises(ValueError):
                    self.replay(updated.replace(pulses, bad), mode)
            with self.assertRaises(ValueError):
                self.replay(updated.replace(pulses + "\n", ""), mode)
        for old, new in (("generation=0", "generation=4"),
                         ("pressure=1", "pressure=2"),
                         ("elapsed_ns=3344556", "elapsed_ns=0"),
                         ("absent=0111", "absent=1011")):
            with self.subTest(old=old), self.assertRaises(ValueError):
                self.replay(text.replace(old, new, 1), "rush-even")

    def test_refresh_latency(self):
        lines = []
        for line in sample(True):
            if line.startswith(("COLD phase=1 start=0 ", "COLD phase=2 start=0 ")):
                phase = int(line.split()[1][-1])
                lines.append(f"COLD update={phase} generation={2*phase+2} duration_ns=10240000")
            lines.append(line)
        for mode in ("timer-even", "watch-even"):
            text = "\n".join(lines).replace("END live-even", "END " + mode)
            self.replay(text, mode)
            for old, new in (("duration_ns=10240000", "duration_ns=0"),
                             ("update=1 generation=4", "update=1 generation=5"),
                             ("update=1 ", "update=2 ")):
                with self.subTest(mode=mode, old=old), self.assertRaises(ValueError):
                    self.replay(text.replace(old, new, 1), mode)

    def test_cycle(self):
        import re

        lines = []
        for line in sample(True, 12):
            phase = re.match(r"COLD phase=([1-9]\d*) start=0 ", line)
            if phase:
                lines.append(f"COLD pressure={phase[1]} elapsed_ns=2244611 lead_ns=99999999")
            if line.startswith("WAVE ") and not line.startswith("WAVE phase=0 "):
                line = re.sub(r"generation=\d+", "generation=0", line)
            if line.startswith("STOP "):
                lines.append("COLD pulses=11 wakes=11")
            lines.append(line)
        text = "\n".join(lines).replace("END live-even", "END cycle-even")
        self.replay(text, "cycle-even")
        for old, new in (("wakes=11", "wakes=12"), ("pulses=11", "pulses=10"),
                         ("pressure=11", "pressure=10"), ("lead_ns=99999999", "lead_ns=0")):
            with self.subTest(old=old), self.assertRaises(ValueError):
                self.replay(text.replace(old, new, 1), "cycle-even")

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
