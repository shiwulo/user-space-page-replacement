"""Synthetic accounting transcripts only. No kernel or guest access."""
import unittest

from check_quota import MODES, WORDS, split
from test_mix import run_log, sample

HASH = {"quota-anon": "51d734728732e3c6", "quota-file": "4054690d04f1aede",
        "quota-off": "ebff0c419574b3f5"}


def transcript(mode="quota-anon", rounds=None):
    if rounds is None:
        rounds = () if mode == "quota-off" else ((6, 5, 1), (192, 96, 48))
    lines = sample().splitlines()[:4]
    lines[1] = f"START {mode}"
    limit = (11264 - 128) * 4096
    if mode == "quota-off":
        lines += ["MIX_GUARD zero=0 unused=0 dropped=768", "MIX_GUARD zero=1 unused=768 dropped=0"]
    lines += [f"MIX_QUOTA seq_anon=7 seq_file=8 hash={HASH[mode]} anon={WORDS} file={WORDS}",
              f"MIX_LIMIT bytes={limit} noswap=0 swappiness=100",
              f"MIX_LEDGER count={len(rounds)} overflow=0 current={limit}"]
    a = f = 0
    for idx, (b, high, low) in enumerate(rounds):
        h = min(b-1, (3*b+2)//4)
        x, y, ta, tf = (h, b-h, high, low) if mode == "quota-anon" else (b-h, h, low, high)
        a += ta
        f += tf
        lines.append(f"MIX_ROW idx={idx} before_anon={b//2} before_file={b-b//2} cap_anon={b} "
                     f"cap_file={b} priority=9 assigned_anon={x} assigned_file={y} "
                     f"taken_anon={ta} taken_file={tf} isolated_anon={ta} isolated_file={tf} "
                     f"reclaimed_anon=0 reclaimed_file={tf} pageout={ta}")
    for k, n, freed in (("anon", a, 0), ("file", f, f)):
        lines.append(f"MIX_CLASS name={k} selected=384 taken={n} queued={384-n} dropped=0 "
                     f"isolated={n} reclaimed={freed} direct={n} kswapd=0 fallback=0")
    # Include native anonymous swapout even in the all-zero-table control.
    s = a + 3
    d = f + 128
    lines += [
        f"MIX_STATE phase=after active_anon=0 inactive_anon=12582912 active_file=20971520 "
        f"inactive_file={(3072-d)*4096} bytes={limit} swap={4096*s} cached={4096*s} out={s} "
        f"in=0 present={3072-s} swapped={s} resident={8192-d}",
        f"MIX_VM phase=after scan={s+d} steal={d} scan_anon={s+1} scan_file={d+3} "
        f"steal_anon=1 steal_file={d+3} bg=1 refill=0 deact=0",
        "MIX_READ data_ok=1 oom=0 killed=0",
        "MIX_OTHER scan_anon=3 scan_file=128 steal_anon=0 steal_file=128",
        f"END {mode} 0", "BATCH_COMPLETE failed=0"]
    return "\n".join(lines) + "\n"


class TestQuota(unittest.TestCase):
    def test_tables(self):
        self.assertEqual(int(WORDS, 16).bit_count(), 384)
        for b in range(2, 513):
            heavy = min(b - 1, (3*b + 2)//4)
            self.assertEqual(split("quota-anon", b), (heavy, b-heavy))
            self.assertEqual(split("quota-file", b), (b-heavy, heavy))
            self.assertEqual(split("quota-off", b), (0, 0))

    def test_modes(self):
        for mode in MODES:
            run_log(transcript(mode), mode)

    def test_unused_tail_return(self):
        for mode in MODES[:2]:
            run_log(transcript(mode, ((512, 352, 128), (42, 32, 10))), mode)
            run_log(transcript(mode, ((2, 1, 1),) * 64), mode)

    def test_supply_before_take(self):
        # Second assignment wants 32 with only 31 left, despite taking just 1.
        for mode in MODES[:2]:
            with self.assertRaises(ValueError):
                run_log(transcript(mode, ((512, 353, 128), (42, 1, 1))), mode)

    def test_coverage(self):
        for rows in ((), ((6, 5, 1),), ((6, 5, 1), (6, 0, 0)), ((6, 5, 0), (6, 5, 0)),
                     ((6, 6, 0), (6, 4, 2)), ((2, 1, 1),) * 65):
            with self.subTest(rows=len(rows)), self.assertRaises(ValueError):
                run_log(transcript(rounds=rows), "quota-anon")
        with self.assertRaises(ValueError):
            run_log(transcript("quota-off", ((2, 0, 0),)), "quota-off")

    def test_corruption(self):
        for old, new in (
            ("seq_file=8", "seq_file=7"), ("hash=51", "hash=52"),
            ("anon=def6", "anon=def7"), ("file=def6", "file=def7"),
            ("noswap=0", "noswap=1"), ("overflow=0", "overflow=1"), ("count=2", "count=1"),
            ("idx=1", "idx=0"), ("before_anon=3", "before_anon=0"), ("priority=9", "priority=0"),
            ("cap_anon=6", "cap_anon=4"), ("cap_file=6", "cap_file=2"),
            ("assigned_anon=5 assigned_file=1", "assigned_anon=4 assigned_file=2"),
            ("isolated_anon=5", "isolated_anon=4"), ("pageout=5", "pageout=4"),
            ("reclaimed_file=1", "reclaimed_file=0"), ("queued=283", "queued=282"),
            ("fallback=0", "fallback=1"), ("dropped=0", "dropped=1"), ("kswapd=0", "kswapd=1"),
            ("direct=101", "direct=100"), ("bg=1", "bg=0"), ("data_ok=1", "data_ok=0"),
            ("oom=0", "oom=1"), ("scan_anon=3 ", "scan_anon=4 "),
            ("BATCH_COMPLETE", "MIX_ROW idx=2\nBATCH_COMPLETE"),
        ):
            text = transcript()
            with self.subTest(old=old):
                self.assertIn(old, text)
                with self.assertRaises(ValueError):
                    run_log(text.replace(old, new, 1), "quota-anon")


if __name__ == "__main__":
    unittest.main()
