"""Synthetic two-slot snapshots and failure cases. No guest or daemon needed."""
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import tempfile
import unittest

from check_batch_run import verify
from test_repeat import example as serial_example


def example(fixed=False, depths=(2, 2), first=(2048, 1408, 0), second=(1878, 0, 0),
            observed=None, fallback=None, expired=None, outside=0):
    """Opening pairs are (2,3) and (5,6). Tickets 1 and 8 are outside."""
    suite = "kswapd-pair-fixed" if fixed else "kswapd-pair"
    n1, n2 = observed or (sum(first), sum(second))
    summary = serial_example(n1, n2).replace("kswapd-repeat", suite)
    lines = []
    for line in summary.splitlines():
        if line.startswith("STAGED "):
            break
        if line.startswith("PRE "):
            wave = 2 if any(r.startswith("BG_READ ") for r in lines) else 1
            if fixed:
                lines.append(f"ZONE_PCP wave={wave} fraction=512")
        if line.startswith("ZONE_VM "):
            point = int("point=1 " in line)
            generation = 3 * wave + point
            depth = depths[wave-1] if point else 2
            lines.append(f"ZONE_QUEUE wave={wave} point={point} retired={generation-depth}")
            line = line.replace(f"generation={wave+1} ", f"generation={generation} ")
        lines.append(line)
    selected = (4096, 2048, 3072, 1024, 2560, 3072, 2048, 1)
    consumed = (0, *first, *second, outside)

    def stage(g):
        lines.append(f"STAGED generation={g} seq={g*16} selected={selected[g-1]}")

    def retire(g):
        n = consumed[g-1]
        drop = int(expired == g)
        calls = (fallback or {}).get(g, 0)
        lines.extend([f"BG_ROUTE generation={g} direct=0 kswapd={n}",
                      f"RETIRED generation={g} taken={n} isolated={n} reclaimed={n} "
                      f"unused={selected[g-1]-n-drop} expired={drop} fallback={calls}"])

    stage(1)
    stage(2)
    retire(1)
    stage(3)
    retire(2)
    stage(4)
    retire(3)
    if depths[0]:
        stage(5)
    retire(4)
    if not depths[0]:
        stage(5)
    stage(6)
    retire(5)
    stage(7)
    retire(6)
    retire(7)
    stage(8)
    retire(8)
    total = sum(consumed)
    lines += [f"STOP generations=8 taken={total} reclaimed={total} error=0",
              f"BG_GLOBAL scan={n1+n2} direct=0 direct_steal=0",
              f"BG_READ wave=2 absent={n2} data_ok=1", f"END {suite} 0",
              "BATCH_COMPLETE failed=0"]
    return "\n".join(lines) + "\n"


class Pair(unittest.TestCase):
    def replay(self, raw, fixed=False):
        suite = "kswapd-pair-fixed" if fixed else "kswapd-pair"
        with tempfile.TemporaryDirectory() as tmp, redirect_stdout(StringIO()) as out:
            path = Path(tmp) / "serial.raw"
            path.write_text(raw)
            verify(path, suite)
            return out.getvalue()

    def test_formats_and_end_depths(self):
        for fixed in (False, True):
            for x in range(3):
                for y in range(3):
                    output = self.replay(example(fixed, (x, y)), fixed)
                    self.assertIn("first_taken=2048 second_taken=1408 both_taken=1", output)
                    self.assertIn("first_taken=1878 second_taken=0 both_taken=0", output)

    def test_extra_ticket_and_boundary(self):
        output = self.replay(example(first=(1024, 0, 0), second=(2560, 3072, 192)))
        self.assertIn("both_taken=1 later_taken=192 native_scan=0 other_steal=0", output)

    def test_progress_and_real_shortfall(self):
        for n1, n2 in ((976, 1878), (1878, 1023)):
            with self.assertRaisesRegex(ValueError, "per-wave progress"):
                self.replay(example(first=(n1, 0, 0), second=(n2, 0, 0)))
        # Keep all three problems visible in the same report.
        with self.assertRaises(ValueError) as result:
            self.replay(example(first=(976, 0, 0), second=(2560, 1536, 0),
                                observed=(976, 5824), fallback={6: 54}))
        for reason in ("per-wave progress", "wave accounting", "fallback"):
            self.assertIn(reason, str(result.exception))

    def test_outside_and_expiry(self):
        with self.assertRaisesRegex(ValueError, "ticket"):
            self.replay(example(outside=1))
        with self.assertRaisesRegex(ValueError, "ticket"):
            self.replay(example(expired=1))

    def test_correct_sum_wrong_wave(self):
        with self.assertRaisesRegex(ValueError, "wave accounting"):
            self.replay(example(observed=(3455, 1879)))

    def test_bad_depth_and_overlap(self):
        text = example()
        mutations = [
            ("point=0 retired=1", "point=0 retired=2"),
            ("point=1 retired=2", "point=1 retired=1"),
            ("point=1 retired=2", "point=1 retired=4"),  # (4,4) never appeared
            ("point=1 retired=5", "point=1 retired=8"),
            ("point=0 retired=4\nZONE_VM wave=2 point=0 generation=6",
             "point=0 retired=3\nZONE_VM wave=2 point=0 generation=5"),
            ("ZONE_QUEUE wave=1 point=0", "ZONE_QUEUE wave=2 point=0"),
        ]
        for old, new in mutations:
            self.assertIn(old, text)
            with self.subTest(new=new), self.assertRaises(ValueError):
                self.replay(text.replace(old, new, 1))

    def test_three_live_or_out_of_order(self):
        lines = example().splitlines()
        idx = next(i for i, r in enumerate(lines) if r.startswith("BG_ROUTE generation=1 "))
        stage3 = lines.pop(idx+2)
        lines.insert(idx, stage3)
        with self.assertRaisesRegex(ValueError, "queue depth"):
            self.replay("\n".join(lines))
        entries = example().splitlines()
        i = next(j for j, r in enumerate(entries) if r.startswith("BG_ROUTE generation=1 "))
        entries[i:i+2], entries[i+3:i+5] = entries[i+3:i+5], entries[i:i+2]
        with self.assertRaises(ValueError):
            self.replay("\n".join(entries))

    def test_counter_and_ticket_mutations(self):
        text = example(True)
        for old, new in [
            ("fraction=512", "fraction=511"), ("seq=32", "seq=64"),
            ("selected=1\n", "selected=0\n"), ("selected=4096", "selected=4097"),
            ("generation=2 direct=0", "generation=2 direct=1"),
            ("kswapd=1408", "kswapd=0"), ("unused=1664", "unused=1663"),
            ("pgscan_direct=0", "pgscan_direct=1"), ("data_ok=1", "data_ok=0"),
            ("generations=8", "generations=9"), ("error=0", "error=1"),
        ]:
            self.assertIn(old, text)
            with self.subTest(old=old), self.assertRaises(ValueError):
                self.replay(text.replace(old, new, 1), True)

    def test_missing_duplicate(self):
        lines = example(True).splitlines()
        for i in range(len(lines)):
            for copies in (0, 2):
                with self.subTest(i=i, copies=copies), self.assertRaises(ValueError):
                    self.replay("\n".join(lines[:i] + [lines[i]]*copies + lines[i+1:]), True)


if __name__ == "__main__":
    unittest.main()
