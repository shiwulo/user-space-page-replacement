"""Synthetic transcripts only. No guest access."""
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import tempfile
import unittest

from check_batch_run import verify


def sample(mode="mix-file", wrong_split=False):
    fq = 24 if mode == "mix-file" else 8
    off = mode == "mix-noswap"
    # For B=6 both quarter ratios hit an exact .5 tie, rounded toward file.
    f = 0 if off else (5 if fq == 24 else 2) - int(wrong_split)
    a = 0 if off else 6 - f
    total = 11264 * 4096
    limit = total - 128 * 4096
    mask = sum(1 << i for i in range(64) if (i * 13 + 7) % 32 < (32 - fq if i < 32 else fq))
    lines = ["BATCH_BOOT synthetic", f"START {mode}",
             f"MIX_STATE phase=before active_anon=0 inactive_anon=12582912 active_file=20971520 "
             f"inactive_file=12582912 bytes={total} swap=0 cached=0 out=0 in=0 present=3072 swapped=0 resident=8192",
             "MIX_VM phase=before scan=0 steal=0 scan_anon=1 scan_file=3 steal_anon=1 steal_file=3 bg=1 refill=0 deact=0",
             f"MIX_OFFER seq=1 anon={32-fq} file={fq} file_slots=ffffffff00000000 mask={mask:016x}",
             f"MIX_LIMIT bytes={limit} noswap={int(off)} swappiness=100",
             "MIX_BUDGET " + ("before_anon=0 before_file=0 cap_anon=0 cap_file=0 priority=0" if off else
                              "before_anon=3 before_file=3 cap_anon=6 cap_file=6 priority=9") +
             f" pageout={a} current={limit}"]
    for kind, selected, taken, got in (("anon", 32 - fq, a, 0), ("file", fq, f, f)):
        lines.append(f"MIX_CLASS name={kind} selected={selected} taken={taken} queued={selected-taken} "
                     f"dropped=0 isolated={taken} reclaimed={got} direct={taken} kswapd=0 fallback=0")
    lines.extend([
        f"MIX_STATE phase=after active_anon=0 inactive_anon=12582912 active_file=20971520 "
        f"inactive_file=12058624 bytes={limit} swap={4096*a} cached={4096*a} out={a} in=0 "
        f"present={3072-a} swapped={a} resident=8064",
        f"MIX_VM phase=after scan={128+a} steal=128 scan_anon={a+1} scan_file=131 steal_anon=1 "
        "steal_file=131 bg=1 refill=0 deact=0",
        "MIX_READ data_ok=1 oom=0 killed=0",
        f"MIX_OTHER scan_anon=0 scan_file={128-f} steal_anon=0 steal_file={128-f}",
        f"END {mode} 0", "BATCH_COMPLETE failed=0"])
    return "\n".join(lines) + "\n"


def run_log(text, mode="mix-file"):
    with tempfile.TemporaryDirectory() as root, redirect_stdout(StringIO()):
        path = Path(root) / "serial.raw"
        path.write_text(text)
        verify(path, mode)


class TestMix(unittest.TestCase):
    def test_modes(self):
        for mode in ("mix-file", "mix-anon", "mix-noswap"):
            run_log(sample(mode), mode)

    def test_wrong_split_at_tie(self):
        # Direction, overall budget and all other accounting remain consistent.
        with self.assertRaises(ValueError):
            run_log(sample(wrong_split=True))

    def test_tampering(self):
        for old, new in (
            ("phase=before", "phase=after"), ("fallback=0", "fallback=1"), ("file_slots=ffff", "file_slots=fffe"),
            ("mask=", "mask=0"), ("cap_file=6", "cap_file=4"), ("priority=9", "priority=0"),
            ("pageout=1", "pageout=0"), ("queued=7", "queued=6"), ("dropped=0", "dropped=1"),
            ("direct=5", "direct=4"), ("kswapd=0", "kswapd=1"), ("bg=1", "bg=0"),
            ("cached=4096", "cached=0"), ("resident=8064", "resident=8063"),
            ("data_ok=1", "data_ok=0"), ("oom=0", "oom=1"), ("steal_file=123", "steal_file=124"),
            ("END mix-file 0", "END mix-file 1"), ("BATCH_COMPLETE", "MIX_EXTRA\nBATCH_COMPLETE"),
        ):
            with self.subTest(field=old):
                text = sample()
                self.assertIn(old, text)
                with self.assertRaises(ValueError):
                    run_log(text.replace(old, new, 1))

    def test_no_swap(self):
        mode = "mix-noswap"
        for old, new in (("cap_anon=0", "cap_anon=1"), ("noswap=1", "noswap=0"), ("taken=0", "taken=1"),
                         ("out=0 in=0 present=3072 swapped=0 resident=8064",
                          "out=1 in=0 present=3071 swapped=1 resident=8064")):
            text = sample(mode)
            self.assertIn(old, text)
            with self.assertRaises(ValueError):
                run_log(text.replace(old, new, 1), mode)


if __name__ == "__main__":
    unittest.main()
