# SPDX-License-Identifier: GPL-2.0
"""Check matrix requirements independently of the per-boot transcript parser."""
from contextlib import redirect_stderr, redirect_stdout
from hashlib import sha256
from io import StringIO
from pathlib import Path
from unittest import TestCase, main
from unittest.mock import call, patch

import check_rejoin_matrix as matrix


RUNS = tuple(map(Path, ("baseline", "enabled", "control")))


def manifest(values):
    return "".join(f"{sha256(data.encode()).hexdigest()}  {name}\n" for name, data in values.items())


class RejoinMatrix(TestCase):
    def setUp(self):
        self.files = {}
        self.cases = {}
        for i, run in enumerate(RUNS):
            mode, drain = int(i != 0), int(i == 2)
            common = ["bzImage", "data.raw", "root/init", "root/bin/access-resident",
                      "root/bin/upager-ringd", "root/bin/busybox", "qemu-memory.txt",
                      "host-vcpu-perf", "swap.raw", "root/tie-seed", "root/rotate", "root/access-feed"]
            if i == 1:
                common.reverse()
            before = {name: name for name in common}
            before.update({"lru-rejoin": str(mode), "root/local-drain": str(drain),
                           "initrd.gz": f"archive{i}"})
            after = {"qemu-cpu.txt": "cpu", "qemu-ram.json": "layout", "access.dump": f"dump{i}",
                     "host-perf.log": f"perf{i}", "serial.raw": f"serial{i}"}
            self.files[run / "manifest.before"] = manifest(before)
            self.files[run / "manifest.after"] = manifest(after)
            self.files[run / "lru-rejoin"] = f"{mode}\n"
            self.files[run / "access.dump"] = f"Kernel command line: root=/ upager_lru_rejoin={mode}\n"
            missing = [0] * 93
            if i == 0:
                missing[77:] = [12] * 16
            if i == 1:
                missing[15], missing[46], missing[77] = 3, 12, 8
            self.cases[run] = dict(
                feed="host-shadow", seed=13, period=8000, boot=f"guest{i}", epochs=[15, 46, 77],
                missing=missing, refs=96 - missing[-1], rejoin=mode, drain=drain,
                masks=[((1 << 32) - 1) << n for n in (0, 128, 48)],
                work_ns=[44000000, 51000000, 49000000] if i == 1 else [],
            )
        # All path data stays in memory. The matrix must work without
        # indexing the private common list returned by check_resident.
        def read(path, *args, **kwargs):
            if path not in self.files:
                raise FileNotFoundError(path)
            return self.files[path]

        reader = patch.object(Path, "read_text", autospec=True, side_effect=read)
        verifier = patch.object(matrix, "verify_run", side_effect=lambda kind, run: self.cases[run])
        reader.start()
        self.addCleanup(reader.stop)
        self.verify = verifier.start()
        self.addCleanup(verifier.stop)

    def test_modes_and_reordered_manifests(self):
        for kind, feed, period in (("quick", "host-shadow", 8000), ("minute", "host-protect", 60000)):
            for case in self.cases.values():
                case.update(feed=feed, period=period)
            self.verify.reset_mock()
            self.assertEqual(matrix.verify_matrix(kind, *RUNS), list(self.cases.values()))
            self.assertEqual(self.verify.call_args_list, [call(kind, run) for run in RUNS])
        with self.assertRaises(ValueError):
            matrix.verify_matrix("minute", *RUNS[::-1])

    def test_configuration_and_effect(self):
        for index, changes in (
            (1, dict(rejoin=0)), (2, dict(drain=0)), (0, dict(drain=1)),
            (2, dict(boot="guest1")), (1, dict(feed="disabled")), (0, dict(seed=14)),
            (2, dict(period=60000)), (0, dict(work_ns=[1])), (0, dict(refs=83)),
            (0, dict(missing=[0] * 93, refs=96)), (1, dict(work_ns=[])),
            (1, dict(work_ns=[1, 2, 0])), (1, dict(refs=95)), (1, dict(missing=[0] * 93)),
            (1, dict(epochs=[15, 45, 77])), (2, dict(work_ns=[1])),
            (2, dict(refs=95)), (2, dict(missing=[1] + [0] * 92)),
            (2, dict(masks=self.cases[RUNS[0]]["masks"][::-1])),
        ):
            with self.subTest(index=index, changes=changes), \
                    patch.dict(self.cases[RUNS[index]], changes), self.assertRaises(ValueError):
                matrix.verify_matrix("quick", *RUNS)

    def test_artifact_identity(self):
        for phase, names in (("before", ["bzImage", "data.raw", "root/init", "root/bin/busybox",
                                        "root/bin/access-resident", "root/bin/upager-ringd",
                                        "qemu-memory.txt", "host-vcpu-perf"]),
                             ("after", ["qemu-cpu.txt", "qemu-ram.json"])):
            path = RUNS[1] / ("manifest." + phase)
            for name in names:
                row = next(line for line in self.files[path].splitlines(True)
                           if line.endswith("  " + name + "\n"))
                for replacement in (manifest({name: "other"}), "", row * 2):
                    changed = self.files[path].replace(row, replacement)
                    with self.subTest(name=name, replacement=replacement), \
                            patch.dict(self.files, {path: changed}), self.assertRaises(ValueError):
                        matrix.verify_matrix("quick", *RUNS)

    def test_new_launcher_required(self):
        path = RUNS[0] / "access.dump"
        for args in ("", "upager_lru_rejoin=1", "upager_lru_rejoin=0 upager_lru_rejoin=0",
                     "upager_lru_rejoin=0 extra=1"):
            with self.subTest(args=args), \
                    patch.dict(self.files, {path: f"Kernel command line: root=/ {args}\n"}), \
                    self.assertRaises(ValueError):
                matrix.verify_matrix("quick", *RUNS)
        del self.files[RUNS[0] / "lru-rejoin"]
        with self.assertRaises(FileNotFoundError):
            matrix.verify_matrix("quick", *RUNS)

    def test_cli(self):
        args = ["quick", *map(str, RUNS)]
        output, errors = StringIO(), StringIO()
        with redirect_stdout(output):
            self.assertEqual(matrix.main(args), 0)
        self.assertIn("refaults_off_on_local=84,96,96", output.getvalue())
        self.verify.side_effect = ValueError("synthetic invalid boot")
        with redirect_stderr(errors):
            self.assertEqual(matrix.main(args), 1)
        self.assertIn("synthetic invalid boot", errors.getvalue())


if __name__ == "__main__":
    main()
