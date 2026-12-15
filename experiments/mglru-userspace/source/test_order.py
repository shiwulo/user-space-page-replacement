"""Independent global stable order controls."""
import unittest

from check_reuse import read_order


class Order(unittest.TestCase):
    def test_groups_and_sequence(self):
        flags = [8, 4, 12, 9] * 896
        clean = [i for i in range(3584) if i % 4 in (0, 3)]
        dirty = [i for i in range(3584) if i % 4 in (1, 2)]

        def run(order, policy):
            records = [f"QD_ORDER gen=1 start={i} slots=" +
                       "".join(f"{x:04x}" for x in order[i:i+128])
                       for i in range(0, 3584, 128)]
            return read_order(lambda prefix: records.pop(0), 1, policy, flags)

        for name, seq in (("bg-order-cache", clean+dirty), ("bg-order-write", dirty+clean),
                          ("bg-watch-split", dirty[:1024]+clean+dirty[1024:])):
            self.assertEqual(run(seq, name), seq)
            for left, right in ((0, 1), (127, 128), (511, 512), (0, 3583)):
                bad = seq.copy()
                bad[left], bad[right] = bad[right], bad[left]
                with self.subTest(policy=name, left=left), self.assertRaises(ValueError):
                    run(bad, name)
            for wrong in (3584, 65535, seq[0]):
                with self.assertRaises(ValueError):
                    run(seq[:-1]+[wrong], name)
