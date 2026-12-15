# SPDX-License-Identifier: GPL-2.0
"""Synthetic controls for four-batch file runs. No guest artifacts are needed."""
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
from subprocess import TimeoutExpired
from tempfile import TemporaryDirectory
from unittest import TestCase, main
from unittest.mock import patch
from uuid import UUID

from check_access import SLOT, csv, draw
from check_regular_series import expected_pages, matrix, replay, series_volume, verify_dump, verify_series
from test_charge_decision import ARM, CLAIM, DIRECT, FAULT, PATH, RETURN, RING, stack


def kernel(mode, cold):
    label = f"mode={mode} cold={cold}"

    def ring(n, op, rc=0):
        suffix = f" index={1 if n < 7 else 2} batches=4" if op in (130, 131) else ""
        return RING + f"{n} tid=78 cgid=80 op={op} seq={min(n, 3)} rc={rc}" + suffix

    dump = ["Kernel command line: upager_charge_trace=1 upager_reclaim_trace=1",
            "vmscan: UP_PATH enabled=1 limit=16", *(ring(i, 115) for i in (1, 2, 3)),
            PATH + "ub_ring_ioctl sample=1 route=arm op=125 posted=4 rc=0", *stack(ARM),
            ring(4, 125), f"UP_DECISION {label} cgid=80 tid=72"]
    for n in range(1, 5):
        for row, frames in (
            (PATH + f"ub_ring_reclaim sample={n} route=claim bg=0 anon=0 seq=3 index={n-1} "
             "run=4 count=32 rc=0 scanned=32 isolated=ffffffff recent=00000000 sent=00000000 "
             "freed=ffffffff budget=0", CLAIM),
            (PATH + f"shrink_lruvec sample={n} route=direct prior=0 goal=32 freed=32 satisfied=1", DIRECT),
            (PATH + f"try_to_free_mem_cgroup_pages sample={n} route=charge request=1 "
             "goal=32 returned=32", RETURN),
            (f"vmscan: UP_CHARGE inactive sample={n} tid=72 cgid=80 scan=0 steal=0 "
             "reclaimed=32 returned=32", None),
            (f"UP_CHARGE branch sample={n} prev=0 tid=72 cgid=80 pages=1 returned=32 margin=7 "
             "action=margin", "upager_charge_branch " + FAULT),
            (f"UP_CHARGE end sample={n} tid=72 cgid=80 result=stock", None),
        ):
            dump.append(row)
            if n == 1 and frames:
                dump.extend(stack(frames))
        if n == 1:
            dump.append(f"UP_SERIES {label} step=late tid=72")
            if mode != "plain":
                dump.append(ring(5, 130))
            if mode in ("series", "follow"):
                dump.append(ring(6, 131))
            dump.append(f"UP_SERIES {label} step=second tid=72")
        if n == 2:
            if mode == "sprint":
                dump.append(ring(6, 131, -116))
            if mode == "follow":
                dump.extend([f"UP_SERIES {label} step=again tid=72", ring(7, 130), ring(8, 131)])
            dump.append(f"UP_SERIES {label} step=burst tid=72")
    return dump


def fixture(mode="series", cold=0, seed=12345):
    first = SLOT + cold * 256
    left = set(range(first, first + 256))
    old = []
    log = []
    follow = mode == "follow"
    output = ["READY status=ok window=4 ring_fd=3 interval_ms=250 hold_ms=3000 swappiness=0 "
              "batch=32 slots=16384 file_batches=4" + ("" if mode == "plain" else " replace_ms=500")
              + (" replace_rounds=2" if follow else "")]
    for i in range(4):
        row = draw(left, seed + i, 32)
        left -= set(row)
        old.append(row)
    for n in (1, 2, 3):
        young = 512 if n == 1 else 256
        log.append(f"ACCESS_SAMPLE source=pte epoch={n} young={young} unknown=0 "
                   f"fresh={512 if n == 1 else 0} available={512-young} missed=0 "
                   "gap=0 overflows=0 refaults=0")
        picks = f"128 slots={csv(sum(old, []))} upm=ok" if n == 3 else "0 slots=- upm=warmup"
        output.append(f"SAMPLE status=ok errno=0 sample={n} epoch={n} nid=0 full={int(n == 1)} "
                      f"anon_pages=0 file_pages=512 anon_present=0 file_present=512 young={young} "
                      "invalidated=0 tracked=512 gap=0 aged=0 max_seq=3 min_anon=0 min_file=0 nr_gens=4 "
                      f"picks={picks}")
    for i, size in enumerate((256, 224, 192, 160)):
        log.append(f"ACCESS_TIE source=pte epoch=3 seed={seed+i} type=1 generation=0 scanned={size} "
                   f"tie={size} drawn=32 nominated=32 budget=32")
        output.append(f"ARMED status=ok errno=0 epoch=3 count=32 slots={csv(old[i])} "
                      f"hold_ms=3000 run_index={i} run_count=4")

    offset = 128 if mode in ("series", "follow") else 0
    left = set(range(first + offset, first + 256)) - set(old[0])
    size = len(left)
    new = []
    for i in range(3):
        new.append(draw(left, seed + 4 + i, 32))
        left -= set(new[-1])
    waves = [old[0], *new] if offset else old
    more = 0
    if follow:
        left = set(range(first + 144, first + 256)).difference(*waves[:2])
        more = size - 32 - len(left)
        for i in (2, 3):
            waves[i] = sorted(left) if len(left) == 32 else draw(left, seed + 5 + i, 32)
            left -= set(waves[i])
    label = f"mode={mode} cold={cold}"
    steps = [f"REGULAR_SERIES_SETUP {label} seed={seed} pages=512 offset=4096 interval_ms=10 "
             "headroom=16 capacity=256"]
    mask = 0
    for i, start in enumerate((751, 1201, 1651, 1657)):
        if i == 1 and mode != "plain":
            status = "rc=0 adopted=1" if offset else "rc=-116 adopted=0"
            output.append(f"HANDOFF seq=3 cold={size} pool={size} seed={seed+4} {status} "
                          f"slots={csv(sum(new, []))} index=1 batches=4")
        if i == 2 and follow:
            count = size - 32 - more
            output.append(f"HANDOFF seq=3 cold={count} pool={count} seed={seed+7} rc=0 adopted=1 "
                          f"slots={csv(waves[2] + waves[3])} index=2 batches=4")
        output.append(f"DONE status=ok code=0 epoch=3 count=32 slots={csv(waves[i])} "
                      "isolated=0xffffffff pageout=0x00000000 reclaimed=0xffffffff "
                      "recent=0x00000000 confirmed=32 rejected=0 reason=charge "
                      f"run_index={i} run_count=4")
        mask += sum(1 << (slot - SLOT) for slot in waves[i])
        steps.append(f"REGULAR_SERIES_STEP index={i} begin_ns={start}000000 pressure_ns=4000000 "
                     f"written={63+i*32} missing={32*(i+1)} mask={mask:0128x}")
    again = f" again_ns=1300010000 more={more} more_touches=35" if follow else ""
    steps.extend([f"REGULAR_SERIES_RESULT {label} touches=165 late_ns=900010000 extra={224-size} "
                  f"extra_touches={75 if offset else 0} cgid=80 before=512 after=384 data_ok=1 "
                  "pressure_ok=1 post=512 daemon_rc=0" + again,
                  "REGULAR_LIVE_MEMCG current=65536 limit=131072 setup_max=0 setup_steal=0 max=4 "
                  "oom=0 oom_kill=0 pgscan=128 pgsteal=128 pgscan_direct=128 pgsteal_direct=128 "
                  "first_direct=96 reads=2"])
    output.extend(["EXIT status=ok reason=max_dones samples=3 armed=4 dones=4 canceled=0 "
                   "confirmed=128 rejected=0 resets=0 resyncs=0 empty_wakeups=0 runs=1",
                   f"END regular-{mode}{cold} 0"])
    return steps + log + output, kernel(mode, cold), mode, cold, seed


class SeriesTest(TestCase):
    @patch("check_regular_series.subprocess.run")
    def test_series_volume(self, reader):
        uid = UUID("02d30621-86ea-4b96-b556-3393a284c2ef")
        dump = [f"EXT4-fs (vdb): mounted filesystem {uid} ro without journal.",
                f"EXT4-fs (vdb): unmounting filesystem {uid}."]
        with TemporaryDirectory() as tmp:
            run = Path(tmp)
            (run / "volume").mkdir()
            source = run / "volume/pages.bin"
            good = expected_pages()
            source.write_bytes(good)
            with (run / "data.raw").open("wb") as f:
                f.truncate(16 * 1024 * 1024)
                f.seek(1024 + 104)
                f.write(uid.bytes)
            reader.return_value.returncode = 0
            reader.return_value.stdout = good
            series_volume(run, dump)
            with self.assertRaisesRegex(ValueError, "UUID"):
                series_volume(run, [line.replace(str(uid), str(UUID(int=1))) for line in dump])
            for pos in (0, 4096, len(good)-1):
                bad = bytearray(good)
                bad[pos] ^= 255
                source.write_bytes(bad)
                with self.assertRaisesRegex(ValueError, "pattern"):
                    series_volume(run, dump)
                source.write_bytes(good)
                reader.return_value.stdout = bad
                with self.assertRaisesRegex(ValueError, "contents"):
                    series_volume(run, dump)
            reader.side_effect = TimeoutExpired("debugfs", 10)
            with self.assertRaisesRegex(ValueError, "timed out"):
                series_volume(run, dump)

    def test_fifo(self):
        for mode in ("plain", "series", "sprint", "follow"):
            for cold, seed in ((0, 12345), (1, 67890)):
                data = fixture(mode, cold, seed)
                waves, extra, more, outcomes, _, _ = verify_series(*data)
                self.assertEqual(len(set(sum(waves, []))), 128)
                self.assertEqual(outcomes, ["stock"] * 4)
                if mode in ("series", "follow"):
                    self.assertTrue(all(x >= SLOT + 256*cold + 128 for x in sum(waves[1:], [])))
                    self.assertEqual(extra, 128 - sum(x < SLOT + 256*cold + 128 for x in waves[0]))
                else:
                    self.assertEqual(extra, 0)
                if mode == "follow":
                    self.assertEqual(more, 11 if seed == 12345 else 7)
                    self.assertTrue(all(x >= SLOT + 256*cold + 144 for x in sum(waves[2:], [])))

    def test_lost_or_foreign_events(self):
        for mode in ("series", "sprint", "plain", "follow"):
            dump = kernel(mode, 0)
            for i, row in enumerate(dump):
                if " ? " not in row:
                    with self.subTest(mode=mode, removed=i), self.assertRaises(ValueError):
                        verify_dump(dump[:i] + dump[i+1:], mode, 0, 80)
            for bad in (dump + dump[-1:], stack(CLAIM) + dump, dump + stack(ARM)):
                with self.assertRaises(ValueError):
                    verify_dump(bad, mode, 0, 80)

    def test_handoff_order(self):
        for mode in ("series", "sprint"):
            lines, dump, *args = fixture(mode)
            for src, anchor in (("op=130", "op=131"), ("op=130", "step=second"),
                                ("op=131", "step=burst"),
                                ("op=131", "step=second" if mode == "series" else "op=130")):
                bad = dump.copy()
                row = bad.pop(next(i for i, s in enumerate(bad) if src in s))
                bad.insert(1 + next(i for i, s in enumerate(bad) if anchor in s), row)
                with self.subTest(mode=mode, src=src, after=anchor), self.assertRaises(ValueError):
                    verify_dump(bad, mode, 0, 80)
            i = next(i for i, s in enumerate(lines) if s.startswith("HANDOFF "))
            for j in (i-1, i+1):
                bad = lines.copy()
                bad[i], bad[j] = bad[j], bad[i]
                with self.assertRaises(ValueError):
                    verify_series(bad, dump, *args)

    def test_second_handoff(self):
        lines, dump, *args = fixture("follow")
        for a, b in (("rounds=2", "rounds=1"), ("more=11", "more=16"),
                     ("more_touches=35", "more_touches=34"), ("again_ns=1300010000", "again_ns=1299999999"),
                     ("again_ns=1300010000", "again_ns=1500000000"), ("cold=69 pool=69", "cold=80 pool=80"),
                     ("seed=12352", "seed=12349"), ("index=2 batches=4", "index=1 batches=4")):
            bad = [s.replace(a, b) for s in lines]
            with self.subTest(a=a, b=b), self.assertRaises(ValueError):
                verify_series(bad, dump, *args)
        k = next(i for i, s in enumerate(dump) if "step=again" in s)
        for i in (k, k+1, k+2):
            bad = dump.copy()
            bad[i], bad[i+1] = bad[i+1], bad[i]
            with self.assertRaises(ValueError):
                verify_series(lines, bad, *args)
        for i in (k+1, k+2):
            for suffix in ("", " index=1 batches=4", " index=2 batches=3"):
                bad = dump.copy()
                bad[i] = bad[i].replace(" index=2 batches=4", suffix)
                with self.assertRaises(ValueError):
                    verify_series(lines, bad, *args)
        # A final full tie group requires no draw. A smaller pool cannot
        # establish two successful replacements in this experiment.
        exact = verify_series(*fixture("follow", seed=80))[0]
        self.assertEqual(exact[3], sorted(exact[3]))
        with self.assertRaisesRegex(ValueError, "insufficient"):
            replay("follow", 0, 15)

    def test_intermediate_residency(self):
        # Keep every count, the monotone cumulative masks and the exact final
        # resident set. Swap one victim between two adjacent pressure steps.
        for mode in ("series", "sprint", "plain", "follow"):
            lines, *args = fixture(mode, 1)
            masks = [0] + [int(row.split("mask=")[1], 16) for row in lines[1:5]]
            for i in (1, 2, 3):
                here = masks[i] ^ masks[i-1]
                later = masks[i+1] ^ masks[i]
                altered = masks[i] ^ (here & -here) ^ (later & -later)
                bad = lines.copy()
                bad[i] = bad[i][:-128] + f"{altered:0128x}"
                with self.subTest(mode=mode, step=i), self.assertRaises(ValueError):
                    verify_series(bad, *args)

    def test_kernel_mutations(self):
        for a, b in (("posted=4", "posted=3"), ("op=125", "op=118"), ("op=130", "op=128"),
                     ("op=131", "op=129"), ("rc=-116", "rc=0"), ("step=late", "step=burst"),
                     ("tid=78", "tid=72"), ("PID: 72", "PID: 78"), ("seq=3", "seq=4"),
                     ("cgid=80 op=131", "cgid=81 op=131"), ("cgid=80 pages", "cgid=81 pages"),
                     ("op=131 seq=3", "op=131 seq=2"), ("seq=3 index=2", "seq=4 index=2"),
                     ("count=32", "count=31"), ("scanned=32", "scanned=33"),
                     ("rc=-116 index=1", "rc=-116 index=2"), (" index=1 batches=4", ""),
                     ("index=3", "index=2"), ("run=4", "run=3"), ("action=margin", "action=retry"),
                     ("margin=7", "margin=0"), ("end sample=3", "end sample=4"),
                     ("scan=0 steal=0", "scan=1 steal=1"), ("prior=0", "prior=1"),
                     ("freed=ffffffff", "freed=fffffffe"), ("recent=00000000", "recent=00000001")):
            dump = kernel("sprint", 1)
            i = next(i for i, row in enumerate(dump) if a in row)
            dump[i] = dump[i].replace(a, b, 1)
            with self.subTest(a=a), self.assertRaises(ValueError):
                verify_dump(dump, "sprint", 1, 80)

    def test_observations(self):
        lines, *args = fixture()
        for i in range(len(lines)):
            with self.assertRaises(ValueError):
                verify_series(lines[:i] + lines[i+1:], *args)
        for a, b in (("seed=12349", "seed=12348"), ("pool=112", "pool=224"),
                     ("index=1 batches=4", "index=2 batches=4"), ("adopted=1", "adopted=0"),
                     ("run_index=3", "run_index=2"), ("armed=4", "armed=1"), ("runs=1", "runs=2"),
                     ("reclaimed=0xffffffff", "reclaimed=0x00000000"), ("extra=112", "extra=128"),
                     ("tie=224", "tie=256"), ("replace_ms=500", "replace_ms=750"),
                     ("1657000000", "1652000000"), ("751000000", "749000000"),
                     ("late_ns=900010000", "late_ns=1000000000"), ("cgid=80", "cgid=81"),
                     ("HANDOFF seq=3", "HANDOFF seq=2"), ("count=32", "count=31"),
                     ("missing=96", "missing=95"), ("written=127", "written=94"),
                     ("extra_touches=75", "extra_touches=74"), ("first_direct=96", "first_direct=128"),
                     ("max=4", "max=5"), ("pgscan=128", "pgscan=129")):
            i = next(i for i, row in enumerate(lines) if a in row)
            bad = lines.copy()
            bad[i] = bad[i].replace(a, b, 1)
            with self.subTest(a=a), self.assertRaises(ValueError):
                verify_series(bad, *args)
        for i in range(1, 5):
            bad = lines.copy()
            bad[i] = bad[i][:-1] + ("1" if bad[i][-1] == "0" else "0")
            with self.assertRaises(ValueError):
                verify_series(bad, *args)

    def test_matrix(self):
        cases = []
        for i, name in enumerate(("series0", "sprint0", "plain0", "series1", "sprint1", "plain1",
                                  "series0", "series0", "follow0", "follow1")):
            builds = ("init", "kernel", "busybox", "live", "slow" if i in (1, 4) else "fast", "data")
            seed = 55 if i == 7 else 71
            waves = replay(name[:-1], int(name[-1]), seed)[2]
            cases.append(("regular-" + name, builds, i, seed, waves))
        with redirect_stdout(StringIO()):
            matrix(cases)
            matrix(cases[:6])
            matrix(cases[:8])
        for i, col, value in ((0, 0, "regular-plain0"), (4, 1, cases[0][1]), (2, 2, 1), (4, 3, 92),
                              (1, 4, cases[0][4]), (3, 4, cases[0][4]), (7, 4, cases[0][4]),
                              (8, 3, 55), (9, 4, cases[3][4])):
            bad = list(cases)
            row = list(bad[i])
            row[col] = value
            bad[i] = tuple(row)
            with self.assertRaises(ValueError):
                matrix(bad)


if __name__ == "__main__":
    main()
