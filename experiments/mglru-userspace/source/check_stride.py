"""Reconstruct a direct file FIFO from the live offer and application stride."""
import re

from check_repeat import check


def read_stride(take, gen, side, picks):
    check(len(picks) == 4, "file mask count")
    seen, fifo = set(), []
    for w in range(4, 8):
        chosen = bits = 0
        for j in range(0, 512, 32):
            prefix = f"QD_STRIDE gen={gen} window={w} start={j} mask="
            line = take(prefix)
            m = re.fullmatch(prefix+r"([0-9a-f]{8}) ids=([0-9a-f]{512})", line)
            check(m, line)
            mask = 0
            for b in range(32):
                page = int(m[2][16*b:16*b+16], 16) - 8192*side
                check(0 <= page < 3072 and page not in seen, page)
                seen.add(page)
                if chosen < 384 and page % 16:
                    mask |= 1 << b
                    fifo.append(page)
                    chosen += 1
            check(mask == int(m[1], 16), line)
            bits |= mask << j
        expected = "".join(f"{bits >> i & (2**64-1):016x}" for i in range(0, 512, 64))
        check(picks[w-4] == expected, "submitted file mask")
        check(chosen == 384, w)
    return fifo


def read_absent(take, side):
    missing = set()
    for start in range(0, 8192, 512):
        prefix = f"MIX_ABSENT side={side} start={start} mask="
        line = take(prefix)
        m = re.fullmatch(prefix+r"([0-9a-f]{128})", line)
        check(m, line)
        for k in range(8):
            mask = int(m[1][16*k:16*k+16], 16)
            missing.update(start+64*k+b for b in range(64) if mask >> b & 1)
    check(all(i < 3072 and i % 16 for i in missing), "hot or active loss")
    return missing
