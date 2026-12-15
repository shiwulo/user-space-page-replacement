"""Launcher and verifier use one closed set of disposable guest layouts."""
from pathlib import Path
import subprocess
import sys
import unittest

from batch_suites import SUITES, CONCURRENT


class Layout(unittest.TestCase):
    def test_mirrors(self):
        for suite in CONCURRENT:
            self.assertIn(suite[-1], "01")
            peer = suite[:-1]+str(1-int(suite[-1]))
            self.assertIn(peer, CONCURRENT)
            self.assertEqual(SUITES[suite], SUITES[peer])

    def test_profiles(self):
        for suite, (disk, cpus, nodes) in SUITES.items():
            self.assertRegex(suite, r"^[a-z0-9-]+$")
            self.assertIn(disk, ("none", "single", "dual", "third"))
            self.assertIn(cpus, (2, 4))
            self.assertIn(nodes, (1, 2))
            if suite in CONCURRENT:
                self.assertEqual(disk, "third" if suite.startswith("qd-proactive-rollpair") else "dual")
            if cpus == 4:
                self.assertIn(suite, CONCURRENT)
        self.assertEqual(SUITES["qd-direct-tune0"], ("dual", 4, 2))
        self.assertEqual(SUITES["qd-direct-four0"], ("dual", 4, 1))
        self.assertEqual(SUITES["qd-proactive-rebind1"], ("third", 2, 1))
        self.assertEqual(SUITES["qd-proactive-n1"], ("single", 2, 2))
        self.assertEqual(SUITES["small"], ("none", 2, 1))

    def test_invalid(self):
        path = Path(__file__).with_name("batch_suites.py")
        for arg in ("", "../small", "qd-direct-tune2", "qd-direct-tune@", "small\n"):
            result = subprocess.run([sys.executable, "-B", path, arg], capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertFalse(result.stdout)
