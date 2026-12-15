# SPDX-License-Identifier: GPL-2.0
"""Synthetic rotation envelopes. Exercise the real tagged join and tie replay.
Only the separately tested ring supervisor details are stubbed in these tests.
"""
from hashlib import sha256
import json
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest import TestCase, main
from unittest.mock import patch

from check_access import SLOT, csv, draw
from check_rotate import BUILD, DURATIONS, SECOND, verify


def take_ring(take, mode, **kwargs):
    """Consume a reduced ring trace while keeping ties()'s DONE slot checks."""
    for wave in (1, 2):
        take("MGLRU_RINGD_SAMPLE ")
        take("MGLRU_RINGD_SAMPLE ")
        take("MGLRU_RINGD_DONE ")
    take("END ")


def phase(i, first, start, seed, feed, host):
    protect = feed == "host-protect"
    pool = set(range(SLOT + first + 8 * protect, SLOT + first + 128))
    host.append("READY errno=0")
    waves = []
    for seq in range(1, 5):
        active = seq in (2, 3)
        source, reason = "pte", "missing_window"
        used = 8 if active and protect else 0
        if active:
            w = seq - 1
            t = start + w * 250_000_000
            yield (f"ACCESS_ALIAS window={w} first={first} mapped=128 repeated=8 loads=524288 "
                   f"begin_ns={t + 10} end_ns={t + 20}")
            counts = ("samples=22 exact=22 nonzero=21 ram=16 lost=0 overflow=0 err=0 "
                      f"cycles={i * 100 + w} cycles_err=0 sent=9")
            host.extend([f"STARTED {w}", f"RESULT {w} {counts}"])
            yield f"ACCESS_HOST window={w} {counts}"
        yield f"ACCESS_SCOPE epoch={seq} checked=1 continuous={int(active)}"
        if active:
            yield (f"ACCESS_TAG epoch={seq} armed_ns={t} stop_ns={t + 30} "
                   f"reply_ns=10000 mask={255 << first:064x}")
            yield (f"ACCESS_GPA epoch={seq} matched=8 anon=0 file_low={0 if first else 8} "
                   f"file_high={8 if first else 0} young=0")
            source, reason = ("host_pebs", "ok") if protect else ("pte", "shadow")
        yield (f"ACCESS_FEED mode={feed} source={source} reason={reason} epoch={seq} "
               f"errno=0 samples={9 * active} valid={8 * active} invalid=0 lost=0 overflow=0 "
               f"used={used} extra={used} foreign=0 stale=0 outside={int(active)} "
               "throttled=0 malformed=0")
        available = [0, 128 - used, 128 - used, 96][seq - 1]
        yield (f"ACCESS_SAMPLE source=pte epoch={seq} young={512 if seq == 1 else 128} "
               f"unknown={32 if seq == 4 else 0} fresh={512 if seq == 1 else 0} "
               f"available={available} missed=0 gap=0 overflows=0 refaults=0")
        if seq >= 3:
            n = len(pool)
            yield (f"ACCESS_TIE source={'pte_host' if protect else 'pte'} epoch={seq} seed={seed} "
                   f"type=1 generation=0 scanned={n} tie={n} drawn=32 nominated=32 budget=32")
            waves.append(draw(pool, seed, 32))
            pool.difference_update(waves[-1])
            seed += 1
    yield "ROTATE_STATS before=0 first=0 retries=2 after=32"
    yield "ROTATE_STATS before=32 first=64 retries=0 after=64"
    host.append("ACK 2")
    for wave, slots in enumerate(waves, 1):
        yield "MGLRU_RINGD_SAMPLE synthetic"
        yield "MGLRU_RINGD_SAMPLE synthetic"
        yield f"ACCESS_PRESSURE wave={wave} pressure_ns=3000000"
        yield f"MGLRU_RINGD_DONE slots={csv(slots)} confirmed=32"


def save(root, name, text):
    (root / name).write_text(text, encoding="ascii")


def seal(root):
    for when, names in (("before", (*BUILD, "root/tie-seed", "root/access-feed", "initrd.gz")),
                        ("after", ("serial.raw", "host-perf.log", "qemu-cpu.txt", "qemu-ram.json"))):
        save(root, "manifest." + when,
             "".join(f"{sha256((root / f).read_bytes()).hexdigest()}  {f}\n" for f in names))


def fixture(root, kind="quick", feed="host-shadow", seed=12345):
    (root / "root/bin").mkdir(parents=True, exist_ok=True)
    for name in BUILD:
        save(root, name, name)
    save(root, "root/tie-seed", f"{seed}\n")
    save(root, "root/access-feed", feed + "\n")
    save(root, "root/rotate", kind + "\n")
    save(root, "initrd.gz", feed)
    save(root, "qemu-ram.json", json.dumps(dict(
        bytes=2 << 30, backend="upager.ram", excluded_low_bytes=1 << 20,
        checks_per_pass=6, passes=6, stable=True, linear=True, vcpu=0)))
    save(root, "qemu-memory.txt",
         "q35,accel=tcg,memory-backend=upager.ram,max-ram-below-4g=2G\n-m\n2G\n-object\n"
         "memory-backend-memfd,id=upager.ram,size=2G,share=off,seal=on,merge=off,dump=off\n")
    save(root, "qemu-cpu.txt", "cpu=max\n")
    seconds = DURATIONS[kind]
    rows = ["BATCH_BOOT guest", f"ROTATE_START seconds={seconds} origin_ns={SECOND}"]
    host = []
    for i, first in enumerate((0, 128, 0), 1):
        start = SECOND + (i - 1) * seconds * SECOND
        mode = f"access-tie-cold{first // 128}"
        rows.extend([f"ROTATE_PHASE phase={i} first={first} cgid={i + 10} start_ns={start}",
                     "START " + mode])
        rows.extend(phase(i, first, start, seed, feed, host))
        rows.extend([f"END {mode} 0", f"ROTATE_DONE phase={i} ticks={seconds * 10 - 20} "
                                     f"end_ns={start + seconds * SECOND}"])
    rows.extend([f"ROTATE_END elapsed_ns={3 * seconds * SECOND}", "BATCH_COMPLETE failed=0",
                 "reboot: Power down"])
    save(root, "serial.raw", "\r\n".join(rows) + "\r\n")
    save(root, "host-perf.log", "\n".join(host) + "\n")
    seal(root)
    return root


class Rotation(TestCase):
    def setUp(self):
        directory = TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        stub = patch("check_access.verify_mglru_ringd", take_ring)
        stub.start()
        self.addCleanup(stub.stop)

    def test_success(self):
        for kind in ("quick", "minute"):
            a = fixture(self.root / "a", kind)
            b = fixture(self.root / "b", kind, "host-protect")
            self.assertIn("reclaimed=192", verify(kind, a))
            self.assertIn("alias_hits=0,0,0,0,0,0", verify(kind, b))
            self.assertIn("rotate_pair=verified", verify(kind, a, b))
            with self.assertRaises(ValueError):
                verify(kind, b, a)

    def reject(self, name, changes):
        run = fixture(self.root)
        original = (run / name).read_text("ascii")
        for old, new in changes:
            with self.subTest(name=name, change=old, replacement=new):
                self.assertIn(old, original)
                save(run, name, original.replace(old, new, 1))
                # Refresh the hash so this exercises the actual row checks.
                seal(run)
                with self.assertRaises(ValueError):
                    verify("quick", run)

    def test_time_and_ticks(self):
        self.reject("serial.raw", [
            ("seconds=5", "seconds=60"), ("origin_ns=1000000000", "origin_ns=0"),
            ("start_ns=1000000000", "start_ns=999999999"),
            ("start_ns=1000000000", "start_ns=1200000001"),
            ("end_ns=6000000000", "end_ns=5999999999"),
            ("end_ns=6000000000", "end_ns=6000000001"),  # overlaps phase 2
            ("end_ns=16000000000", "end_ns=16200000001"),
            ("elapsed_ns=15000000000", "elapsed_ns=14999999999"),
            ("elapsed_ns=15000000000", "elapsed_ns=15200000001"),
            ("ticks=30", "ticks=9"), ("ticks=30", "ticks=51"),
            ("armed_ns=1250000000", "armed_ns=999999999"),
            ("stop_ns=1500000030", "stop_ns=5999999999"),
            ("end_ns=1250000020", "end_ns=7000000000")])

    def test_scope_and_victims(self):
        self.reject("serial.raw", [
            ("cgid=12", "cgid=11"), ("cgid=13", "cgid=0"), ("phase=3", "phase=1"),
            ("first=128", "first=0"), ("START access-tie-cold1", "START access-tie-cold0"),
            ("END access-tie-cold0 0", "END access-tie-cold0 1"),
            ("continuous=1", "continuous=0"), ("matched=8", "matched=7"),
            ("before=0 first=0 retries=2", "before=0 first=0 retries=0"),
            ("retries=2", "retries=97"), ("after=32", "after=33"),
            ("ROTATE_STATS before=32", "ROTATE_STATS before=0"),
            ("seed=12345", "seed=12346"), ("slots=", "slots=8192,"),
            ("ROTATE_END", "BATCH_BOOT guest\nROTATE_END"),
            ("BATCH_COMPLETE", "WARNING: failed\nBATCH_COMPLETE")])

    def test_host(self):
        self.reject("host-perf.log", [
            ("cycles=201", "cycles=101"), ("ACK 2\n", ""),
            ("READY errno=0", "READY errno=0\nREADY errno=0")])
        self.reject("qemu-ram.json", [('"passes": 6', '"passes": 2'), ('"vcpu": 0', '"vcpu": 1')])
        self.reject("qemu-memory.txt", [("accel=tcg", "accel=kvm")])
        self.reject("qemu-cpu.txt", [("cpu=max", "cpu=host")])
        self.reject("root/rotate", [("quick", "minute")])
        self.reject("root/access-feed", [("host-shadow", "host-linux")])

    def test_hashes_and_pair(self):
        a = fixture(self.root / "a")
        b = fixture(self.root / "b", feed="host-protect", seed=54321)
        with self.assertRaisesRegex(ValueError, "different seeds"):
            verify("quick", a, b)
        b = fixture(b, feed="host-protect")
        save(b, "root/bin/access-rotate", "different")
        with self.assertRaisesRegex(ValueError, "manifest mismatch"):
            verify("quick", a, b)
        seal(b)
        with self.assertRaisesRegex(ValueError, "different builds"):
            verify("quick", a, b)
        save(a, "serial.raw", "different")
        with self.assertRaisesRegex(ValueError, "manifest mismatch"):
            verify("quick", a)


if __name__ == "__main__":
    main()
