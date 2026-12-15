"""Independent per-slot and reservation controls for the reuse ledger."""
import unittest

from check_reuse import read_reuse


def replay(change=None, zero=False):
    # Only three slots underwent pageout. Two saved slots straddle a
    # word boundary. Consume the lower one after the original queue.
    masks = dict(allow=set(range(1024)), sent={63, 64, 1700}, saved={63, 64},
                 consumed={63}, isolated={63}, reclaimed={63})
    stats = dict(selected=2, taken=1, queued=1, dropped=0, isolated=1,
                 reclaimed=1, direct=0, kswapd=1, fallback=0)
    a = dict(stats, selected=3586, taken=3585, isolated=3585, reclaimed=3582, kswapd=3585)
    flags = [4 if i in masks["sent"] else 8 for i in range(3584)]
    rows = [dict(assigned_anon=2048, taken_anon=2048, isolated_anon=2048,
                 reclaimed_anon=2045, pageout=3),
            dict(assigned_anon=1537, taken_anon=1537, isolated_anon=1537,
                 reclaimed_anon=1537, pageout=0)]
    if change:
        change(masks, stats, rows)

    def encode(slots, window):
        words = [0] * 8
        for slot in slots:
            if slot // 512 == window:
                words[slot % 512 // 64] |= 1 << (slot % 64)
        return "".join(f"{x:016x}" for x in words)

    lines = [f"QD_REUSE gen=1 window={w}" +
             "".join(f" {k}={encode(v, w)}" for k, v in masks.items()) for w in range(7)]
    lines.append("QD_RETRY gen=1" + "".join(f" {k}={v}" for k, v in stats.items()))
    g = dict(gen=1, anon=a, anon_fifo=flags, rows=rows, pageout=3)
    read_reuse(lambda prefix: lines.pop(0), g, "bg-reuse-zero" if zero else "bg-reuse")
    return g


class Reuse(unittest.TestCase):
    def test_cross_word(self):
        self.assertEqual(replay()["reuse"]["reclaimed"], 1)

    def test_ancestry(self):
        for key in ("allow", "sent", "saved", "consumed", "isolated", "reclaimed"):
            with self.subTest(key=key), self.assertRaises(ValueError):
                replay(lambda m, s, r: m[key].remove(63))
        with self.assertRaises(ValueError):
            replay(zero=True)

    def test_fifo(self):
        def reverse(m, s, r):
            for key in ("consumed", "isolated", "reclaimed"):
                m[key] = {64}
        with self.assertRaises(ValueError):
            replay(reverse)

    def test_totals(self):
        for key in replay()["reuse"]:
            with self.subTest(key=key), self.assertRaises(ValueError):
                replay(lambda m, s, r: s.update({key: s[key] + 1}))

    def test_borrow_from_current_round(self):
        with self.assertRaises(ValueError):
            replay(lambda m, s, r: r[1].update(assigned_anon=1539))

    def test_wrong_round(self):
        def move(m, s, r):
            r[0]["pageout"] -= 1
            r[1]["pageout"] += 1
        with self.assertRaises(ValueError):
            replay(move)
