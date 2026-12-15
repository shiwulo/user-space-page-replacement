"""Compare two independent boots of the same file-only workload."""
from pathlib import Path
import sys

from check_batch_run import verify
from check_bg_quota import resident
from check_repeat import check


def capture(path, side):
    verify(path, "kswapd-bg-span-" + side)
    lines = path.read_text(errors="replace").splitlines()
    vectors = iter(s for s in lines if s.startswith("MIX_RESIDENT "))

    def take(prefix):
        line = next(vectors, "")
        check(line.startswith(prefix), prefix)
        return line

    before = resident(take, 0)
    after = resident(take, 1)
    indices = [int(x) for line in lines if line.startswith("QD_INDEX gen=2 ")
               for x in line.split(" ids=")[1].split(",")]
    return before, after, indices


def compare(first, last):
    before, a, pages = first
    other, b, ids = last
    check(before == other and ids == pages and len(pages) > 1, "different initial workload")
    check(a - b == {pages[0]} and b - a == {pages[-1]}, "wrong retained pages")
    check(a & b == before - set(pages), "other residency changed")
    return len(pages), pages[0], pages[-1]


if __name__ == "__main__":
    first, last = map(Path, sys.argv[1:])
    print("paired count, first, last", compare(capture(first, "first"), capture(last, "last")))
