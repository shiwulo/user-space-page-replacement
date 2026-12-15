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

    def test_bitmap(self):
        from check_stride import history, read_bitmap

        for side in (0, 1):
            image = bytearray(2048)
            for i in range(192):
                page = 8192*side + 16*i + (i*(3*i+5)+7*side+1) % 16
                image[page//8] |= 1 << (page%8)

            def parse(gen, data, who=side):
                def take(prefix):
                    j = int(prefix.split("byte=")[1].split()[0])
                    return prefix+data[j:j+256].hex()
                return read_bitmap(take, gen, who)

            self.assertEqual(parse(1, bytes(2048)), set())
            self.assertEqual(parse(2, image), history(side))
            for gen, data, who in ((1, image, side), (2, bytes(2048), side),
                                   (2, image, 1-side), (2, image[:-1], side)):
                with self.assertRaises(ValueError):
                    parse(gen, data, who)


class Demotions(unittest.TestCase):
    def test_active_flags(self):
        from check_stride import read_demotions

        def replay(pages):
            def take(prefix):
                start = int(prefix.split("start=")[1].split()[0])
                return prefix + "".join(
                    f"{sum(1 << (i-j) for i in pages if j <= i < j+64):016x}"
                    for j in range(start, start+512, 64))
            return read_demotions(take, 0)

        expected = {3072, 3135, 3136, 3583, 3584, 8191}
        self.assertEqual(replay(expected), expected)
        for hot in (3085, 8173):
            with self.assertRaises(ValueError):
                replay(expected | {hot})
