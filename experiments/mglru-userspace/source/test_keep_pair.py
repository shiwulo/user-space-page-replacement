import unittest

from check_keep_pair import compare


class PairedRetention(unittest.TestCase):
    def test_only_selected_page_changes(self):
        start, ids = {1, 3, 4, 8}, [3, 1, 4]
        first = (start, {3, 8}, ids)
        last = (start, {4, 8}, ids)
        self.assertEqual(compare(first, last), (3, 3, 4))
        for bad in ((start, {1, 8}, ids), (start, {4}, ids),
                    (start, {4, 8}, [1, 3, 4]), (start | {6}, {4, 8}, ids)):
            with self.assertRaises(ValueError):
                compare(first, bad)
