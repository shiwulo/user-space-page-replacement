import unittest
from check_links import EXPECTED_LINKS, check_links


def sample():
    for i, (kind, name, cpu) in enumerate(sorted(EXPECTED_LINKS), start=1):
        yield dict(phase='1', kind=kind, name=name, cpu=cpu, prog_id=str(i),
                   link_id=str(i), run_cnt='2', map_inv_sum='2', skips='1',
                   non_legacy='1', detached_enoent='1', actual_inv='1,1',
                   actual_skip='1,0' if cpu == '1' else '0,1',
                   missed='0' if kind == 'kp' else 'NA',
                   missed_checked='1' if kind == 'kp' else 'NA')


class TestLinks(unittest.TestCase):
    def test_controls(self):
        rows = list(sample())
        self.assertEqual(check_links(rows)['tp']['selected_total'], 18)
        for key, value in [('run_cnt', '0'), ('link_id', '2'), ('prog_id', '2'),
                           ('skips', '0'), ('actual_skip', '1,0'), ('missed', '1'),
                           ('non_legacy', '0'), ('detached_enoent', '0')]:
            with self.subTest(key=key), self.assertRaises(ValueError):
                check_links([{**rows[0], key: value}, *rows[1:]])
        with self.assertRaises(ValueError):
            check_links(rows[:-1])
        with self.assertRaises(ValueError):
            check_links([*rows[:-1], {**rows[-1], 'missed': '0'}])


if __name__ == '__main__':
    unittest.main()
