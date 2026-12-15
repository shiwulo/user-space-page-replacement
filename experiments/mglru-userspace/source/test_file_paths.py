"""Offline accounting of isolated file pages, independent of success gates."""
import unittest

from check_quota_daemon import file_paths


class Paths(unittest.TestCase):
    def test_partition(self):
        ticket = dict(isolated=571, reclaimed=570)
        data = dict(gen=2, freed=570, kept=1, busy=0, referenced=0, unmap=0, missing=0, remove_failed=0)

        def replay(**changes):
            fields = " ".join(f"{k}={v}" for k, v in {**data, **changes}.items())
            return file_paths("QD_PATHS " + fields, 2, ticket)

        self.assertEqual(replay()["other"], 1)
        for key in list(data)[3:]:
            self.assertEqual(replay(**{key: 1})["other"], 0)
        for changes in (dict(gen=1), dict(freed=571, kept=0), dict(kept=2), dict(busy=1, referenced=1),
                        dict(missing=2), dict(unmap=1, remove_failed=1)):
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                replay(**changes)
