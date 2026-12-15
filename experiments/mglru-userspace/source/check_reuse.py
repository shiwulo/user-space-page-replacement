"""Replay original IA ordinals before accepting any second-pass credit."""
import re

from check_mix import CLASS
from check_repeat import check, fields


def read_masks(take, label, gen, keys):
    names = keys.split()
    bits = {k: set() for k in names}
    for w in range(7):
        prefix = f"{label} gen={gen} window={w}"
        line = take(prefix + " ")
        match = re.fullmatch(prefix + "".join(" " + k + "=([0-9a-f]{128})" for k in names), line)
        check(match, line)
        for k, mask in zip(names, match.groups()):
            for j in range(8):
                word = int(mask[16*j:16*j+16], 16)
                bits[k].update(512*w + 64*j + i for i in range(64) if word >> i & 1)
    return bits


def read_misses(take, g):
    bits = read_masks(take, "QD_MISS", g["gen"], "busy mapped writeback dirty stale other")
    skipped = g.pop("skipped")
    check(set.union(*bits.values()) == skipped and
          sum(map(len, bits.values())) == len(skipped) == g["reuse"]["taken"] - g["reuse"]["isolated"],
          "isolation slot partition")
    g["misses"] = {k: len(v) for k, v in bits.items()}


def read_audit(take, g):
    bits = read_masks(take, "QD_AUDIT", g["gen"], "mapped ready busy other")
    expired = g.pop("expired_slots")
    check(set.union(*bits.values()) == expired and
          sum(map(len, bits.values())) == len(expired) == g["reuse"]["dropped"],
          "expiry slot partition")
    g["audit"] = {k: len(v) for k, v in bits.items()}


def read_order(take, gen, policy, flags):
    order = []
    for i in range(0, 3584, 128):
        prefix = f"QD_ORDER gen={gen} start={i} slots="
        line = take(prefix)
        slots = line[len(prefix):]
        check(re.fullmatch("[0-9a-f]{512}", slots), line)
        order.extend(int(slots[j:j+4], 16) for j in range(0, 512, 4))
    clean = [i for i, f in enumerate(flags) if f & 12 == 8]
    writes = [i for i, f in enumerate(flags) if f & 12 != 8]
    if policy in ("bg-watch-split", "bg-keep-low", "bg-keep-high", "bg-lfu", "bg-lru", "bg-lfu-live", "bg-lru-live", "bg-lfu-two", "bg-lru-two"):
        expected = writes[:1024] + clean + writes[1024:]
    else:
        expected = clean + writes if policy.endswith("-cache") else writes + clean
    check(order == expected, "daemon IA order")
    return order


def read_reuse(take, g, policy):
    gen = g["gen"]
    bits = read_masks(take, "QD_REUSE", gen, "allow sent saved consumed isolated reclaimed")
    t = fields(take("QD_RETRY "), "gen " + CLASS)
    check(t.pop("gen") == gen, t)
    a = g["anon"]
    flags = g["anon_fifo"]
    first = min(a["taken"], 3584)
    check(len(flags) == 3584, "IA width")
    order = g.get("order", range(3584))
    eligible = [i for i, f in enumerate(flags) if f & 12 != 8]
    expected = set(range(1024)) if policy == "bg-reuse" else set()
    if "order" in g or policy in ("bg-reuse-new", "bg-reuse-audit"):
        expected = set(eligible[:1024])
    check(bits["allow"] == expected, "authorization")
    check(bits["sent"] == {i for i in order[:first] if flags[i] & 12 != 8}
          and len(bits["sent"]) == g["pageout"], "first pass")
    check(bits["reclaimed"] <= bits["isolated"] <= bits["consumed"] <= bits["saved"]
          <= bits["sent"] & bits["allow"], "reuse ancestry")
    saved = [i for i in order if i in bits["saved"]]
    check(bits["consumed"] == set(saved[:t["taken"]]), "reuse FIFO")
    check(t["selected"] == len(saved) == a["selected"] - 3584 and
          t["taken"] == len(bits["consumed"]) == a["taken"] - first == t["kswapd"] and
          t["queued"] + t["dropped"] == len(saved) - t["taken"] and
          t["isolated"] == len(bits["isolated"]) and t["reclaimed"] == len(bits["reclaimed"]) and
          not t["direct"] and not t["fallback"] and all(t[k] <= a[k] for k in t), t)
    pos = 0
    for row in g["rows"]:
        end = pos + row["taken_anon"]
        new = bits["sent"].intersection(order[pos:end])
        second = saved[max(0, pos - 3584):max(0, end - 3584)]
        initial = min(end, 3584) - min(pos, 3584)
        check(row["assigned_anon"] <= max(0, 3584-pos) +
              len(bits["saved"].intersection(order[:pos])) - max(0, pos-3584), row)
        check(row["pageout"] == len(new) and
              row["isolated_anon"] == initial + len(bits["isolated"].intersection(second)) and
              row["reclaimed_anon"] == initial - len(new) + len(bits["reclaimed"].intersection(second)), row)
        pos = end
    if policy.startswith("bg-watch-") or policy in ("bg-keep-low", "bg-keep-high", "bg-lfu", "bg-lru", "bg-lfu-live", "bg-lru-live", "bg-lfu-two", "bg-lru-two"):
        g["skipped"] = bits["consumed"] - bits["isolated"]
    if policy == "bg-reuse-audit":
        g["expired_slots"] = bits["saved"] - bits["consumed"] if t["dropped"] else set()
    g["reuse"] = t
    # The guest's strict totals check also requires every retry to succeed.
    g["anon_fifo"] = [flags[i] for i in order] + [8] * len(saved)
