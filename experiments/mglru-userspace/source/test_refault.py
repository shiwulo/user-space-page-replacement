"""Only an evicted offset should cause a single 4 KiB disk read."""
import unittest

from check_bg_quota import read_probes


class Probe(unittest.TestCase):
    def test_order_and_counts(self):
        ids = [3609, 3072, 6434, 5180]
        for saved in (3072, 6434):
            start = 123
            records = []
            for idx in (3072, 6434):
                hit = int(idx == saved)
                end = start + 1 - hit
                records.append(dict(index=idx, hit=hit, ios0=start, ios1=end,
                                    sectors0=8*start, sectors1=8*end))
                start = end

            def verify(arm=saved):
                rows = iter(records)
                read_probes(lambda prefix: prefix + " ".join(f"{k}={v}" for k, v in next(rows).items()),
                            ids, {arm})

            verify()
            with self.assertRaises(ValueError):
                verify(6434 if saved == 3072 else 3072)
            for i, record in enumerate(records):
                for key in record:
                    record[key] += 1
                    with self.subTest(idx=i, field=key), self.assertRaises(ValueError):
                        verify()
                    record[key] -= 1
            records[1]["ios0"] += 1
            records[1]["ios1"] += 1
            with self.assertRaises(ValueError):
                verify()
