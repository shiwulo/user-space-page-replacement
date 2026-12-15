"""Check application reservations against the actual submitted mask."""
import unittest

from check_stride import read_absent, read_stride


class Stride(unittest.TestCase):
    def test_permutation(self):
        lines, picks, expected = [], [], []
        for w in range(4, 8):
            ids = [512*(w-4)+(i*31+3) % 512 for i in range(512)]
            keep = [i for i, v in enumerate(ids) if v % 16][:384]
            expected.extend(ids[i] for i in keep)
            bits = sum(1 << i for i in keep)
            picks.append("".join(f"{bits >> i & (2**64-1):016x}" for i in range(0, 512, 64)))
            for j in range(0, 512, 32):
                lines.append(f"QD_STRIDE gen=2 window={w} start={j} mask={bits >> j & (2**32-1):08x} ids="
                             + "".join(f"{v+8192:016x}" for v in ids[j:j+32]))

        def replay(masks, rows):
            it = iter(rows)
            return read_stride(lambda _: next(it), 2, 1, masks)

        self.assertEqual(replay(picks, lines), expected)
        for bad in (lines[0][:-1], lines[1], lines[0].replace("gen=2", "gen=1"),
                    lines[0][:-16]+lines[0][-32:-16], lines[0][:-16]+"0"*16):
            with self.assertRaises(ValueError):
                replay(picks, [bad]+lines[1:])
        for bad in (picks[:-1], ["0"*128]+picks[1:]):
            with self.assertRaises(ValueError):
                replay(bad, lines)

    def test_absent(self):
        def replay(page):
            def take(prefix):
                start = int(prefix.split("start=")[1].split()[0])
                bits = 1 << (page-start) if start <= page < start+512 else 0
                return prefix+"".join(f"{bits >> i & (2**64-1):016x}" for i in range(0, 512, 64))
            return read_absent(take, 1)

        for page in (1, 63, 129, 513, 3071):
            self.assertEqual(replay(page), {page})
        for page in (0, 16, 512, 3073, 8191):
            with self.assertRaises(ValueError):
                replay(page)
