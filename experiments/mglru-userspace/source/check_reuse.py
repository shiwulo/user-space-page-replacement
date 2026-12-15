"""Replay original IA ordinals before accepting any second-pass credit."""
import re

from check_mix import CLASS
from check_repeat import check, fields


def read_reuse(take, g, policy):
    gen = g["gen"]
    names = "allow sent saved consumed isolated reclaimed".split()
    bits = {k: set() for k in names}
    for w in range(7):
        prefix = f"QD_REUSE gen={gen} window={w}"
        line = take(prefix + " ")
        match = re.fullmatch(prefix + "".join(" " + k + "=([0-9a-f]{128})" for k in names), line)
        check(match, line)
        for k, mask in zip(names, match.groups()):
            for j in range(8):
                word = int(mask[16*j:16*j+16], 16)
                bits[k].update(512*w + 64*j + i for i in range(64) if word >> i & 1)
    t = fields(take("QD_RETRY "), "gen " + CLASS)
    check(t.pop("gen") == gen, t)
    a = g["anon"]
    flags = g["anon_fifo"]
    first = min(a["taken"], 3584)
    check(len(flags) == 3584, "IA width")
    eligible = [i for i, f in enumerate(flags) if f & 12 != 8]
    expected = set(range(1024)) if policy == "bg-reuse" else set()
    if policy == "bg-reuse-new":
        expected = set(eligible[:1024])
    check(bits["allow"] == expected, "authorization")
    check(bits["sent"] == {i for i in range(first) if flags[i] & 12 != 8}
          and len(bits["sent"]) == g["pageout"], "first pass")
    check(bits["reclaimed"] <= bits["isolated"] <= bits["consumed"] <= bits["saved"]
          <= bits["sent"] & bits["allow"], "reuse ancestry")
    saved = sorted(bits["saved"])
    check(bits["consumed"] == set(saved[:t["taken"]]), "reuse FIFO")
    check(t["selected"] == len(saved) == a["selected"] - 3584 and
          t["taken"] == len(bits["consumed"]) == a["taken"] - first == t["kswapd"] and
          t["queued"] + t["dropped"] == len(saved) - t["taken"] and
          t["isolated"] == len(bits["isolated"]) and t["reclaimed"] == len(bits["reclaimed"]) and
          not t["direct"] and not t["fallback"] and all(t[k] <= a[k] for k in t), t)
    pos = 0
    for row in g["rows"]:
        end = pos + row["taken_anon"]
        new = bits["sent"].intersection(range(pos, min(3584, end)))
        second = saved[max(0, pos - 3584):max(0, end - 3584)]
        initial = min(end, 3584) - min(pos, 3584)
        check(row["assigned_anon"] <= max(0, 3584-pos) +
              sum(i < pos for i in saved) - max(0, pos-3584), row)
        check(row["pageout"] == len(new) and
              row["isolated_anon"] == initial + len(bits["isolated"].intersection(second)) and
              row["reclaimed_anon"] == initial - len(new) + len(bits["reclaimed"].intersection(second)), row)
        pos = end
    g["reuse"] = t
    # The guest's strict totals check also requires every retry to succeed.
    flags.extend([8] * len(saved))
