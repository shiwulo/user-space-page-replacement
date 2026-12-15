"""Validate the accepted rounds of a single mixed quota ticket."""
import re
import sys
from pathlib import Path

from check_mix import PAGE, CLASS, tagged, baseline, check_pressure
from check_repeat import check, fields

MODES = ("quota-anon", "quota-file", "quota-off")
NAMES = ("anon", "file")
ROW = ("idx before_anon before_file cap_anon cap_file priority assigned_anon assigned_file "
       "taken_anon taken_file isolated_anon isolated_file reclaimed_anon reclaimed_file pageout")
MASK = sum(1 << ((13 * i + 7) % 512) for i in range(384))
WORDS = "".join(f"{MASK >> i & (2**64-1):016x}" for i in range(0, 512, 64))


def split(suite, b):
    if suite == "quota-off" or b < 2:
        return (0, 0)
    light = max(1, (b + 1) // 4)
    return (b - light, light) if suite == "quota-anon" else (light, b - light)


def fingerprint(suite):
    value = 0xcbf29ce484222325
    for b in range(513):
        for n in split(suite, b):
            for byte in n.to_bytes(2, "little"):
                value = (value ^ byte) * 0x100000001b3 % 2**64
    return f"{value:016x}"


def verify_quota(take, suite):
    check(suite in MODES, suite)
    a, v0 = baseline(take)
    if suite == "quota-off":
        check(take("MIX_GUARD ") == "MIX_GUARD zero=0 unused=0 dropped=768", suite)
        check(take("MIX_GUARD ") == "MIX_GUARD zero=1 unused=768 dropped=0", suite)
    line = take("MIX_QUOTA ")
    m = re.fullmatch(r"MIX_QUOTA seq_anon=([1-9][0-9]{0,19}) seq_file=([1-9][0-9]{0,19}) "
                     rf"hash={fingerprint(suite)} anon={WORDS} file={WORDS}", line)
    check(m and int(m[1]) + 1 == int(m[2]) < 2**64, line)
    limit = fields(take("MIX_LIMIT "), "bytes noswap swappiness")
    check(limit == dict(bytes=(a["bytes"] // PAGE - 128) * PAGE, noswap=0, swappiness=100), limit)
    b = fields(take("MIX_LEDGER "), "count overflow current")
    check(b["overflow"] == 0 and b["count"] <= 64 and 0 < b["current"] <= limit["bytes"], b)
    if suite == "quota-off":
        check(b["count"] == 0, b)
    totals = {k: dict(taken=0, isolated=0, reclaimed=0) for k in NAMES}
    peak = dict(anon=0, file=0)
    pageout = active = 0
    for i in range(b["count"]):
        row = fields(take("MIX_ROW "), ROW)
        n = row["before_anon"] + row["before_file"]
        check(row["idx"] == i and max(row.values()) < 2**32 and 2 <= n <= 512 and
              1 <= row["priority"] <= 12, row)
        for name, amount in zip(NAMES, split(suite, n)):
            cap = row["cap_" + name]
            t = totals[name]
            check(0 < row["before_" + name] <= cap and row["assigned_" + name] == amount
                  <= min(cap, 384 - t["taken"]), row)
            check(row["reclaimed_" + name] <= row["isolated_" + name] ==
                  row["taken_" + name] <= amount, row)
            for key in t:
                t[key] += row[key + "_" + name]
            peak[name] = max(peak[name], row["taken_" + name])
        check(row["pageout"] == row["taken_anon"] and
              row["reclaimed_file"] == row["taken_file"], row)
        pageout += row["pageout"]
        active += row["taken_anon"] + row["taken_file"] > 0
    used = {}
    for name in NAMES:
        t = tagged(take, "MIX_CLASS name=" + name, CLASS)
        check(t["selected"] == 384 == t["taken"] + t["queued"] and
              t["dropped"] == t["kswapd"] == t["fallback"] == 0 and
              t["direct"] == t["taken"] and all(t[k] == v for k, v in totals[name].items()), t)
        used[name] = t
    other = check_pressure(take, suite, a, v0, used, pageout, False)
    print(f"{suite} accepted={b['count']} active={active} taken_anon={used['anon']['taken']} "
          f"taken_file={used['file']['taken']} peak={peak} pageout={pageout} other={other}")
    if suite != "quota-off":
        check(active >= 2 and all(t["taken"] for t in used.values()), (active, totals))


if __name__ == "__main__":
    from check_batch_run import verify
    if len(sys.argv) != 3 or sys.argv[1] not in MODES:
        sys.exit("usage: check_quota.py quota-{anon,file,off} serial.raw")
    verify(Path(sys.argv[2]), sys.argv[1])
