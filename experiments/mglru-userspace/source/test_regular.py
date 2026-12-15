# SPDX-License-Identifier: GPL-2.0
"""Offline checks for regular-file evidence. No guest or device access."""
import contextlib
import io
from unittest import TestCase, main
from uuid import UUID

from check_regular import matrix, volume


class RegularTest(TestCase):
    def test_volume(self):
        fs = str(UUID(int=1))
        start = f"EXT4-fs (vdb): mounted filesystem {fs} ro without journal. Quota mode: disabled."
        end = f"EXT4-fs (vdb): unmounting filesystem {fs}."
        volume([start, "other output", end])
        for lines in ([], [start], [end, start], [start, end, end],
                      [start.replace(" ro ", " rw "), end], [start.replace("vdb", "vdc"), end],
                      [start, end.replace(fs, str(UUID(int=2)))]):
            with self.subTest(lines=lines), self.assertRaises(ValueError):
                volume(lines)

    def test_matrix(self):
        def row(index, seed=10, mirror=False):
            offset = 8192 + 128 * mirror + (0 if seed == 10 else 8)
            waves = [list(range(offset + n, offset + n + 32)) for n in (0, 32)]
            return f"regular-cold{int(mirror)}", "build", index, seed, waves

        cases = [row(1), row(2), row(3, 11), row(4, mirror=True)]
        with contextlib.redirect_stdout(io.StringIO()):
            matrix(cases)
        for index, field, value in ((0, 0, "regular-cold1"), (1, 1, "other"),
                                    (1, 2, 1), (1, 3, 11), (1, 4, row(2, 11)[4]),
                                    (2, 3, 10), (2, 4, row(3)[4]), (3, 4, row(4)[4])):
            bad = list(cases)
            entry = list(bad[index])
            entry[field] = value
            bad[index] = tuple(entry)
            with self.subTest(index=index, field=field), self.assertRaises(ValueError):
                matrix(bad)


if __name__ == "__main__":
    main()
