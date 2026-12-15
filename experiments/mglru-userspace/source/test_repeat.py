"""Synthetic tests only. Never drive the guest or the daemon."""
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import tempfile
import unittest

from check_batch_run import verify
from check_repeat import VM, CG


def example(first=1878, second=3456):
    lines = ["BATCH_BOOT synthetic", "START kswapd-repeat"]

    def point(prefix, keys, **values):
        lines.append(prefix + " " + " ".join(f"{k}={values.get(k, 0)}" for k in keys.split()))

    for wave, pages in ((1, first), (2, second)):
        lines += [
            "PRE free=3076 min=1024 low=1280 high=1536 managed=187373 bg=0 direct=0 used=685768704",
            "ZONE start=3076 min=1024 low=3740 high=6456 managed=187373 scale=145",
            "ZONE_END free=6508 high=6456 stable=1",
        ]
        for s in (0, 1):
            used = (first if wave == 2 else 0) + s * pages
            size = (8192 - s * pages) * 4096
            zone = 6508 if s else 3076
            point("ZONE_VM", VM, wave=wave, point=s, generation=wave+1, dma32=zone, free=zone+500,
                  pgscan_kswapd=used, pgsteal_kswapd=used, pgsteal_file=used, pcp=8, pcp0=2, pcp1=2,
                  alloc=wave*170000 + s*64, pgalloc_dma32=wave*170000 + s*64,
                  pgfree=wave*170000 + s*3496, nr_free_pages=zone+500, threshold0=5, threshold1=5)
            point("ZONE_CG", CG, wave=wave, point=s, file=size, inactive_file=size,
                  pgscan=used, pgsteal=used, pgscan_kswapd=used, pgsteal_kswapd=used)
        if wave == 1:
            lines.append(f"BG_READ wave=1 absent={first} data_ok=1")
    for gen, pages in enumerate((0, first, second), 1):
        lines += [
            f"STAGED generation={gen} seq={gen*16} selected=4096",
            f"BG_ROUTE generation={gen} direct=0 kswapd={pages}",
            f"RETIRED generation={gen} taken={pages} isolated={pages} reclaimed={pages} "
            f"unused={4096-pages} expired=0 fallback=0",
        ]
    lines += [
        f"STOP generations=3 taken={first+second} reclaimed={first+second} error=0",
        f"BG_GLOBAL scan={first+second} direct=0 direct_steal=0",
        f"BG_READ wave=2 absent={second} data_ok=1",
        "END kswapd-repeat 0",
        "BATCH_COMPLETE failed=0",
    ]
    return "\n".join(lines) + "\n"


class Repeat(unittest.TestCase):
    def replay(self, text, suite="kswapd-repeat"):
        with tempfile.TemporaryDirectory() as tmp, redirect_stdout(StringIO()):
            path = Path(tmp) / "serial.raw"
            path.write_text(text)
            verify(path, suite)

    def test_two_complete(self):
        self.replay(example())
        self.replay(example(1024, 1024))

    def test_pcp(self):
        raw = example().replace("kswapd-repeat", "kswapd-pcp")
        for wave in (1, 2):
            pos = raw.find("PRE free=", raw.find("BG_READ") if wave == 2 else 0)
            raw = raw[:pos] + f"ZONE_PCP wave={wave} fraction=512\n" + raw[pos:]
        self.replay(raw, "kswapd-pcp")
        for mutation in ("fraction=0", "fraction=511"):
            with self.assertRaises(ValueError):
                self.replay(raw.replace("fraction=512", mutation, 1), "kswapd-pcp")

    def test_no_pooling(self):
        for a, b in ((976, 3456), (3456, 976), (1023, 1024)):
            with self.assertRaisesRegex(ValueError, "per-wave progress"):
                self.replay(example(a, b))

    def test_mutations(self):
        raw = example()
        for before, after in [
            ("pgscan_direct=0", "pgscan_direct=1"),
            ("pgsteal_direct=0", "pgsteal_direct=3"),
            ("pcp1=2", "pcp1=8"),
            ("pgfree=170000 ", ""),
            ("scale=145", "scale=130"),
            ("stable=1", "stable=0"),
            ("wave=2 point=0 generation=3", "wave=2 point=0 generation=2"),
            ("seq=32", "seq=16"),
            ("kswapd=3456", "kswapd=3455"),
            ("pgsteal=1878", "pgsteal=1879"),
            ("data_ok=1", "data_ok=0"),
            ("absent=3456", "absent=1878"),
            ("unused=2218", "unused=2219"),
            ("fallback=0", "fallback=1"),
            ("error=0", "error=1"),
            ("BG_GLOBAL scan=5334", "BG_GLOBAL scan=5300"),
            ("ZONE_VM wave=1", "ZONE_VM wave=2"),
            ("BG_READ wave=2", "BG_READ wave=1"),
        ]:
            self.assertIn(before, raw)
            with self.subTest(before=before), self.assertRaises(ValueError):
                self.replay(raw.replace(before, after, 1))

    def test_missing_or_duplicate(self):
        lines = example().splitlines()
        for i in range(len(lines)):
            for n in (0, 2):
                with self.subTest(i=i, n=n), self.assertRaises(ValueError):
                    self.replay("\n".join(lines[:i] + [lines[i]] * n + lines[i+1:]))


if __name__ == "__main__":
    unittest.main()
