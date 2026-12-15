# SPDX-License-Identifier: GPL-2.0
"""Last-slot handoff and attribution controls for the four-command file run."""
from unittest import TestCase, main

from check_access import SLOT
from check_regular_short import spare_detail, verify_short
from check_regular_spare import matrix
from test_charge_decision import CLAIM, stack
from test_regular_cool import fixture as cooling_fixture


def fixture(mode="partial", cold=0):
    """Construct records with fixed locations independent of verifier draws."""
    previous = "reheat" if mode in ("single", "double") else "cool"
    lines, dump, *_ = cooling_fixture(previous, cold)
    lines = [s.replace("mode="+previous, "mode="+mode)
             .replace("regular-"+previous, "regular-"+mode) for s in lines]
    dump = [s.replace("mode="+previous, "mode="+mode) for s in dump]
    if mode == "single":
        lines[5] = lines[5].replace("resumed=15", "resumed=7")
        return lines, dump, cold, mode

    base = cold * 256
    primary, spare = SLOT + base + 1, SLOT + base + 12
    if mode == "partial":
        lines[5] += " resume_ns=1580010000 resumed=7 resume_passes=7"
        k = next(i for i, s in enumerate(dump) if "step=burst" in s)
        dump.insert(k, dump[k].replace("step=burst", "step=resume"))
        mask = int(lines[4][-128:], 16) ^ (1 << (base+1)) ^ (1 << (base+12))
        lines[4] = lines[4][:-128] + f"{mask:0128x}"
    used = mode != "spare"
    fields = f"primary={primary} spare={spare} used={int(used)}"
    k = next(i for i, s in enumerate(lines) if s.startswith("READY "))
    lines[k] += " spare_last=1"
    k = next(i for i, s in enumerate(lines) if "index=2 batches=4" in s)
    lines[k] += f" spare={spare} spare_seed=24"
    k = next(i for i, s in enumerate(lines) if s.startswith("DONE ") and "run_index=3" in s)
    if used:
        lines[k] = lines[k].replace(f",{primary} isolated", f",{spare} isolated")
        before = int(mode == "double")
        lines[-2] = lines[-2].replace(f"rejected={before}", f"rejected={before+1}")
    lines.insert(k, "SPARE " + fields)
    k = next(i for i, s in enumerate(dump) if "op=131" in s and "index=2" in s)
    dump[k] = dump[k].replace("op=131", "op=134")
    k = next(i for i, s in enumerate(dump) if "index=3 run=4" in s)
    dump[k:k] = ["vmscan: UP_CHARGE spare seq=3 index=3 " + fields, *stack(CLAIM)]
    return lines, dump, cold, mode


class SpareTest(TestCase):
    def test_matrix(self):
        cases = []
        for cold in (0, 1):
            for mode in ("single", "spare", "partial", "double"):
                lines, dump, *_ = fixture(mode, cold)
                masks, misses, _, _, _, scan = verify_short(lines, dump, cold, mode)
                native = mode in ("single", "double")
                self.assertEqual((misses, scan), (2, 1) if native else (0, 0))
                self.assertEqual([m.bit_count() for m in masks], [32, 64, 96, 128-int(native)])
                detail = spare_detail(lines, mode, int(lines[4][-128:], 16), masks[-1])
                first = 256*cold
                source = "user" if mode == "spare" else "resident"
                self.assertIn(f"primary_page={first+1} primary_offset={(first+2)*4096} "
                              f"primary_result={source}", detail)
                if mode == "single":
                    self.assertNotIn("spare_", detail)
                else:
                    source = "user" if mode == "partial" else "resident"
                    self.assertIn(f"spare_page={first+12} spare_offset={(first+13)*4096} "
                                  f"spare_result={source} used={int(mode != 'spare')}", detail)
                cases.append((cold, "common", len(cases), masks, mode))
        matrix(cases)
        cases.append((0, "common", 8, cases[2][3], "partial"))
        matrix(cases)
        for bad in (cases[::-1], cases[:7], cases + cases[:1]):
            with self.assertRaises(ValueError):
                matrix(bad)
        for row, col, value in ((2, 0, 1), (5, 1, "new"), (8, 2, 2), (8, 3, cases[1][3]),
                                (2, 4, "double")):
            bad = cases.copy()
            bad[row] = tuple(value if i == col else x for i, x in enumerate(bad[row]))
            with self.subTest(row=row, col=col), self.assertRaises(ValueError):
                matrix(bad)
        # Keep both directions symmetric but switch the primary and spare.
        bad = cases[:8]
        for a, b in ((1, 2), (5, 6)):
            bad[a] = (*cases[a][:3], cases[b][3], cases[a][4])
            bad[b] = (*cases[b][:3], cases[a][3], cases[b][4])
        with self.assertRaises(ValueError):
            matrix(bad)

    def test_native_reclaim_of_rejected_candidate(self):
        for cold in (0, 1):
            for mode, label, page in (("single", "primary", 1), ("double", "primary", 1),
                                      ("double", "spare", 12)):
                lines, dump, *_ = fixture(mode, cold)
                confirmed = verify_short(lines, dump, cold, mode)[0]
                mask = confirmed[-1] | (1 << (cold*256 + page))
                lines[4] = lines[4][:-128] + f"{mask:0128x}"
                self.assertEqual(verify_short(lines, dump, cold, mode)[0], confirmed)
                self.assertIn(f"{label}_result=native", spare_detail(lines, mode, mask, confirmed[-1]))

    def test_serial_controls(self):
        for mode, a, b in (
                ("partial", " spare_last=1", ""), ("single", "resumed=7", "resumed=15"),
                ("partial", "resumed=7", "resumed=8"), ("double", "resumed=15", "resumed=7"),
                ("partial", "spare_seed=24", "spare_seed=23"), ("spare", "used=0", "used=1"),
                ("double", "used=1", "used=0"), ("partial", "primary=8193", "primary=8204"),
                ("partial", ",8193 index=2", ",8204 index=2"),
                ("partial", ",8204 isolated=", ",8193 isolated="),
                ("spare", ",8193 isolated=", ",8204 isolated="),
                ("double", "recent=0x80000000", "recent=0x40000000"),
                ("partial", "confirmed=128 rejected=1", "confirmed=128 rejected=0"),
                ("spare", "confirmed=128 rejected=0", "confirmed=128 rejected=1"),
                ("double", "confirmed=127 rejected=2", "confirmed=127 rejected=1"),
                ("double", "confirmed=31 rejected=1", "confirmed=31 rejected=2"),
                ("partial", "data_ok=1", "data_ok=0"), ("partial", "pressure_ok=1", "pressure_ok=0"),
                ("partial", "post=512", "post=511"), ("partial", "pgscan_direct=128", "pgscan_direct=129")):
            lines, *args = fixture(mode)
            bad = [row.replace(a, b) for row in lines]
            self.assertNotEqual(bad, lines)
            with self.subTest(mode=mode, key=a), self.assertRaises(ValueError):
                verify_short(bad, *args)

    def test_kernel_and_order(self):
        for mode, a, b in (
                ("single", "op=131 seq=3 rc=0 index=2", "op=134 seq=3 rc=0 index=2"),
                ("partial", "op=134", "op=131"), ("partial", "op=131", "op=134"),
                ("spare", "used=0", "used=1"), ("partial", "used=1", "used=0"),
                ("double", "index=3 primary=", "index=2 primary="),
                ("partial", "spare=8204", "spare=8205"), ("spare", "primary=8193", "primary=8204"),
                ("partial", "step=resume", "step=again"),
                ("double", "recent=80000000", "recent=00000000"),
                ("double", "scan=1 steal=1", "scan=0 steal=0")):
            lines, dump, *args = fixture(mode)
            bad = [row.replace(a, b) for row in dump]
            self.assertNotEqual(bad, dump)
            with self.subTest(mode=mode, key=a), self.assertRaises(ValueError):
                verify_short(lines, bad, *args)
        lines, dump, *args = fixture()
        for rows, token in ((lines, "SPARE "), (dump, "vmscan: UP_CHARGE spare ")):
            i = next(i for i, s in enumerate(rows) if s.startswith(token))
            for bad in (rows[:i] + rows[i+1:], rows[:i+1] + rows[i:],
                        rows[:i] + [rows[i+1], rows[i]] + rows[i+2:]):
                with self.assertRaises(ValueError):
                    verify_short(bad if rows is lines else lines, bad if rows is dump else dump, *args)

    def test_switch_requires_own_charge_stack(self):
        lines, dump, *args = fixture()
        start = next(i for i, s in enumerate(dump) if "UP_CHARGE spare " in s) + 1
        end = next(i for i, s in enumerate(dump) if "index=3 run=4" in s)
        self.assertEqual(dump[start:end], stack(CLAIM))
        for replacement in ([], stack(CLAIM.replace("shrink_lruvec ", "")),
                            [row.replace("PID: 72", "PID: 78") for row in stack(CLAIM)]):
            with self.assertRaises(ValueError):
                verify_short(lines, dump[:start] + replacement + dump[end:], *args)

    def test_consistent_but_wrong_spare(self):
        for cold in (0, 1):
            lines, dump, *_ = fixture("partial", cold)
            page = cold*256+12
            # Preserve all counts and replace the spare everywhere, including
            # the actual missing bit. Only the independent draw exposes this.
            mask = int(lines[4][-128:], 16) ^ (3 << page)
            lines[4] = lines[4][:-128] + f"{mask:0128x}"
            for rows in (lines, dump):
                for i, row in enumerate(rows):
                    rows[i] = (row.replace(f" spare={SLOT+page} ", f" spare={SLOT+page+1} ")
                               .replace(f",{SLOT+page} isolated=", f",{SLOT+page+1} isolated="))
            with self.assertRaises(ValueError):
                verify_short(lines, dump, cold, "partial")
            lines, *args = fixture("partial", cold)
            # Same mincore count, but the primary was lost instead.
            lines[4] = fixture("spare", cold)[0][4]
            with self.assertRaises(ValueError):
                verify_short(lines, *args)


if __name__ == "__main__":
    main()
