"""Reconstruct both FIFO prefixes and compare every mincore bit."""
import re
import sys
from pathlib import Path


def check(ok, context):
    if not ok:
        raise ValueError(context)


def fields(line, names):
    pairs = line.split()[1:]
    check([p.partition("=")[0] for p in pairs] == names.split(), line)
    check(all(re.fullmatch(r"[a-z_]+=[0-9]{1,20}", p) for p in pairs), line)
    values = {k: int(v) for k, v in (p.split("=") for p in pairs)}
    check(all(v < 2**64 for v in values.values()), line)
    return values


def verify_bg_handoff(take):
    chosen, expected = set(), set()
    for slot in (0, 1):
        line = take("BG_TICKET ")
        t = fields(line, "slot offered selected before_retire taken isolated reclaimed direct "
                         "kswapd unused expired fallback")
        count, selected, n = t["offered"], t["selected"], t["taken"]
        check(t["slot"] == slot and t["direct"] == t["expired"] == t["fallback"] == 0, line)
        check(t["before_retire"] == n == t["kswapd"] == t["isolated"] == t["reclaimed"] > 0, line)
        check(n + t["unused"] == selected, line)
        if slot == 0:
            check(count == 8192 and n == selected == 512, line)
        else:
            quota = count // 512 * 256 + min(256, count % 512)
            check(512 <= n <= selected == quota and count <= 8192 - 512, line)
        for offset in range(0, selected, 64):
            line = take("BG_FIFO ")
            size = min(64, selected - offset)
            m = re.fullmatch(rf"BG_FIFO slot={slot} start={offset} offsets=([a-f0-9]{{{size*4}}})", line)
            check(m, line)
            for j in range(size):
                page = int(m[1][4*j:4*j+4], 16)
                check(page < 8192 and page not in chosen, (slot, offset+j, page))
                chosen.add(page)
                if offset + j < n:
                    expected.add(page)
    missing = set()
    for offset in range(0, 8192, 256):
        line = take("BG_MISSING ")
        m = re.fullmatch(rf"BG_MISSING start={offset} bits=([a-f0-9]{{64}})", line)
        check(m, line)
        for j, digit in enumerate(m[1]):
            missing.update(offset + j*4 + k for k in range(4) if int(digit, 16) & (1 << k))
    check(missing == expected, ("wrong positions", len(missing ^ expected)))
    info = fields(take("BG_HANDOFF "), "absent mismatch global_scan direct direct_steal")
    check(info["mismatch"] == info["direct"] == info["direct_steal"] == 0, info)
    work = fields(take("BG_WORK "), "scan steal kscan ksteal dscan dsteal file_delta absent anon max oom data_ok")
    check(info["global_scan"] >= info["absent"] == len(expected) == work["absent"] ==
          work["file_delta"] == work["scan"] == work["kscan"] == work["steal"] == work["ksteal"] >= 1024, work)
    check(work["dscan"] == work["dsteal"] == work["anon"] == work["max"] == work["oom"] == 0, work)
    check(work["data_ok"] == 1 and take("END ") == "END kswapd-handoff 0", work)
    print(f"kswapd_handoff first=512 second={len(expected)-512} missing={len(missing)} mismatch=0")


if __name__ == "__main__":
    from check_batch_run import verify
    if len(sys.argv) != 2:
        sys.exit("usage: check_bg_handoff.py serial.raw")
    verify(Path(sys.argv[1]), "kswapd-handoff")
