"""One precommitted mixed inactive scan under memory.max pressure."""
import re
import sys
from pathlib import Path

from check_repeat import check, fields

STATE = ("active_anon inactive_anon active_file inactive_file bytes swap cached "
         "out in present swapped resident")
VM = "scan steal scan_anon scan_file steal_anon steal_file bg refill deact"
CLASS = "selected taken queued dropped isolated reclaimed direct kswapd fallback"
MODES = ("mix-file", "mix-anon", "mix-noswap")
PAGE = 4096


def tagged(take, prefix, keys):
    line = take(prefix + " ")
    return fields("ROW " + line[len(prefix) + 1:], keys)


def baseline(take, quad=False):
    a = tagged(take, "MIX_STATE phase=before", STATE)
    v0 = tagged(take, "MIX_VM phase=before", VM)
    check(a["active_anon"] == (5120 * PAGE if quad else 0) and a["swapped"] == a["swap"] == a["cached"] == 0, a)
    check(a["inactive_anon"] == a["inactive_file"] == 3072 * PAGE and
          a["active_file"] == 5120 * PAGE and a["present"] == (8192 if quad else 3072) and
          a["resident"] == 8192 and a["bytes"] > 128 * PAGE, a)
    return a, v0


def check_pressure(take, suite, a, v0, used, pageout, noswap, aging=None, aa=None):
    z = tagged(take, "MIX_STATE phase=after", STATE)
    v1 = tagged(take, "MIX_VM phase=after", VM)
    delta = pressure_delta(a, v0, z, v1, pageout, noswap)
    if aging is not None:
        refill = delta["refill"] - aging["taken"]
        deact = delta["deact"] - aging["aged"]
        file_drop = a["active_file"] - z["active_file"]
        anon_drop = a["active_anon"] - z["active_anon"]
        if aa is not None:
            refill -= aa["taken"]
            deact -= aa["aged"]
            check(anon_drop >= aa["aged"] * PAGE and anon_drop % PAGE == 0, aa)
            print(f"{suite} active_anon={aa} other_anon={anon_drop // PAGE - aa['aged']}")
        else:
            check(not anon_drop, z)
        check(0 <= deact <= refill and file_drop >= aging["aged"] * PAGE and
              file_drop + anon_drop == delta["deact"] * PAGE, (aging, delta, z))
        if suite.startswith(("qd-burst-tail-", "qd-long-tail-", "qd-restart", "qd-stall")) or suite in ("qd-long-tri-light", "qd-burst-tri-early", "qd-burst-tri-light", "qd-burst-tri-trim", "qd-burst-tri-slim"):
            check(refill == deact == 0, (refill, deact))
        print(f"{suite} active={aging} other_refill={refill} other_deact={deact}")
    check(take("MIX_READ ") == "MIX_READ data_ok=1 oom=0 killed=0", suite)
    total = suite.startswith("qd-")
    other = fields(take("MIX_TOTAL " if total else "MIX_OTHER "), "scan_anon scan_file steal_anon steal_file")
    for name, t in used.items():
        for event, field in (("scan", "taken"), ("steal", "reclaimed")):
            key = event + "_" + name
            if total:
                check(other[key] == delta[key] >= t[field], (key, other, delta))
                other[key] -= t[field]
            check(other[key] + t[field] == delta[key], (key, other, delta))
        check(other["steal_" + name] <= other["scan_" + name], other)
    check(take("END ") == f"END {suite} 0", suite)
    if suite.startswith(("qd-burst-tail-", "qd-long-tail-", "qd-restart", "qd-stall")):
        check(not any(other.values()), other)
    return other


def verify_mix(take, suite):
    check(suite in MODES, suite)
    noswap = suite == "mix-noswap"
    fq = 24 if suite == "mix-file" else 8
    a, v0 = baseline(take)
    line = take("MIX_OFFER ")
    m = re.fullmatch(rf"MIX_OFFER seq=([1-9][0-9]{{0,19}}) anon={32-fq} file={fq} "
                     r"file_slots=([0-9a-f]{16}) mask=([0-9a-f]{16})", line)
    check(m and int(m[1]) < 2**64, line)
    slots, mask = int(m[2], 16), int(m[3], 16)
    count, expected = [0, 0], 0
    for i in range(64):
        kind = (slots >> i) & 1
        if (count[kind] * 13 + 7) % 32 < (32 - fq, fq)[kind]:
            expected |= 1 << i
        count[kind] += 1
    check(slots == 0xffffffff00000000 and count == [32, 32] and mask == expected, line)
    limit = fields(take("MIX_LIMIT "), "bytes noswap swappiness")
    check(limit == dict(bytes=(a["bytes"] // PAGE - 128) * PAGE,
                        noswap=int(noswap), swappiness=100), limit)
    b = fields(take("MIX_BUDGET "), "before_anon before_file cap_anon cap_file priority pageout current")
    check(0 < b["current"] <= limit["bytes"], b)
    before = b["before_anon"] + b["before_file"]
    if noswap:
        check(not any(b[k] for k in b if k != "current"), b)
    else:
        check(4 <= before <= 32 and min(b["before_anon"], b["before_file"]) > 0 and
              1 <= b["priority"] <= 12, b)
    file_take = (before * fq + 16) // 32
    used = {}
    for name, selected, quota in (("anon", 32 - fq, before - file_take), ("file", fq, file_take)):
        t = tagged(take, "MIX_CLASS name=" + name, CLASS)
        check(t["selected"] == selected == t["taken"] + t["queued"] and
              t["dropped"] == t["kswapd"] == t["fallback"] == 0 and
              t["reclaimed"] <= t["isolated"] == t["taken"] == t["direct"], t)
        if noswap:
            check(t["taken"] == 0, t)
        else:
            check(0 < t["taken"] == quota <= b["cap_" + name] and
                  b["before_" + name] <= b["cap_" + name], t)
        used[name] = t
    check(b["pageout"] == used["anon"]["taken"] and
          used["file"]["reclaimed"] == used["file"]["taken"], used)
    other = check_pressure(take, suite, a, v0, used, b["pageout"], noswap)
    print(f"{suite} before={before} taken_anon={used['anon']['taken']} "
          f"taken_file={used['file']['taken']} pageout={b['pageout']} other={other}")


if __name__ == "__main__":
    from check_batch_run import verify
    if len(sys.argv) != 3 or sys.argv[1] not in MODES:
        sys.exit("usage: check_mix.py mix-{file,anon,noswap} serial.raw")
    verify(Path(sys.argv[2]), sys.argv[1])


def pressure_delta(a, v0, z, v1, pageout, noswap):
    delta = {k: v1[k] - v0[k] for k in v0}
    check(min(delta.values()) >= 0 and not delta["bg"], delta)
    check(delta["scan"] == delta["scan_anon"] + delta["scan_file"] and
          delta["steal"] == delta["steal_anon"] + delta["steal_file"] > 0, delta)
    check(z["resident"] + delta["steal_file"] == 8192 and z["present"] + z["swapped"] == a["present"] and
          z["swap"] == z["swapped"] * PAGE == z["cached"] + delta["steal_anon"] * PAGE and
          z["in"] == a["in"] and z["swapped"] == z["out"] - a["out"] >= pageout, z)
    if noswap:
        check(z["swapped"] == delta["scan_anon"] == 0 and delta["steal_file"] > 0, z)
    return delta
