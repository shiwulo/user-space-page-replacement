"""Check application reservations against the actual submitted mask."""
import unittest

from check_stride import read_absent, read_stride, verify_history_queue


class Stride(unittest.TestCase):
    def test_history_capacity(self):
        # Offer order is intentionally unrelated to offset order.
        offer = [(31*i + 7) % 2048 for i in range(2048)]
        for excess in (0, 1, 36, 64, 512, 1536):
            older = set(offer[:512+excess])
            expected = offer[512:]
            self.assertEqual(verify_history_queue(offer, older, expected), excess)
            for bad in (offer[:1536], expected[::-1], expected[:-1]):
                with self.assertRaises(ValueError):
                    verify_history_queue(offer, older, bad)
        with self.assertRaises(ValueError):
            verify_history_queue(offer[:1535], set(), offer[:1535])

    def test_interleaved_history(self):
        offer = list(range(2048))
        older = set(offer[::2])
        expected = [p for p in offer if p % 2 or p >= 1024]
        self.assertEqual(verify_history_queue(offer, older, expected), 512)
        with self.assertRaises(ValueError):
            verify_history_queue(offer, older, offer[1::2]+offer[1024::2])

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


class Region(unittest.TestCase):
    def test_relative_indices(self):
        from check_stride import read_region

        def replay(change=None):
            lines, masks = [], {}
            for k, w in enumerate((*range(4), *range(12, 16))):
                masks[w] = "f"*96 + "0"*32
                for j in range(0, 512, 64):
                    base = 512*k + (1024 if w >= 12 else 0) + j
                    ids = list(range(base, base+64))
                    if change is not None and (w, j) == (12, 0):
                        ids[0] = change
                    lines.append(f"QD_REGION gen=3 window={w} start={j} ids=" +
                                 "".join(f"{i:04x}" for i in ids))
            return read_region(lambda _: lines.pop(0), 3, masks)

        inactive, active = replay()
        self.assertEqual(inactive[383:385], [383, 512])
        self.assertEqual(active[383:385], [3455, 3584])
        for page in (3071, 3073, 8192):
            with self.assertRaises(ValueError):
                replay(page)
