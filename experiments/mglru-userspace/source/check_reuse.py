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


def read_misses(take, g, clocked=False):
    bits = read_masks(take, "QD_MISS", g["gen"], "busy mapped writeback dirty stale other")
    skipped = g.pop("skipped")
    check(set.union(*bits.values()) == skipped and
          sum(map(len, bits.values())) == len(skipped) == g["reuse"]["taken"] - g["reuse"]["isolated"],
          "isolation slot partition")
    g["misses"] = {k: len(v) for k, v in bits.items()}
    if clocked:
        read_stamps(take, g, bits["writeback"])


def read_stamps(take, g, writeback):
    vectors = []
    for k, count in enumerate((g["reuse"]["selected"], g["reuse"]["taken"])):
        line = take("QD_CLOCK ")
        check(line == f"QD_CLOCK gen={g['gen']} pass={k} count={count}" and count <= 1024, line)
        times = []
        while len(times) < count:
            rec = fields(take("QD_STAMP "), "gen pass start count ns")
            check(rec["gen"] == g["gen"] and rec["pass"] == k and rec["start"] == len(times)
                  and 0 < rec["count"] <= count - len(times)
                  and 0 < rec["ns"] < 2**64 and (not times or times[-1] < rec["ns"]), rec)
            times.extend([rec["ns"]] * rec["count"])
        vectors.append(times)
    saved, attempted = vectors
    check(not attempted or (saved and saved[-1] <= attempted[0]), "retry chronology")
    origin = g.pop("saved_fifo")
    check(len(origin) == len(saved) and len(attempted) <= len(saved), "retry dimensions")
    if "retry_order" in g:
        saved = [saved[i] for i in g["retry_order"]]
    for label, test in (("writeback", True), ("other", False)):
        gaps = [ns - saved[i] for i, ns in enumerate(attempted) if (origin[i] in writeback) == test]
        if gaps:
            print("retry interval ns", label, len(gaps), min(gaps), max(gaps))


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


def read_pairs(take, gen):
    line = take("QD_PAIRS ")
    names = ("checked", "blocked", "both", "switched")
    m = re.fullmatch(f"QD_PAIRS gen={gen}" + "".join(f" {k}=([a-f0-9]{{128}})" for k in names), line)
    check(m, line)
    return {k: {64*j+i for j in range(8) for i in range(64)
                if int(mask[16*j:16*j+16], 16) >> i & 1}
            for k, mask in zip(names, m.groups())}


def read_map(take, gen):
    mapping = []
    for i in range(0, 512, 128):
        prefix = f"QD_MAP gen={gen} start={i} slots="
        line = take(prefix)
        slots = line[len(prefix):]
        check(line.startswith(prefix) and re.fullmatch("[0-9a-f]{512}", slots), line)
        mapping.extend(int(slots[j:j+4], 16) for j in range(0, 512, 4))
    check(mapping == list(range(1023, 511, -1)), "daemon mirror")
    return mapping


def pair_order(pairs, count, taken, mapping=None):
    checked, blocked = pairs["checked"], pairs["blocked"]
    both, switched = pairs["both"], pairs["switched"]
    check(0 <= taken <= count <= 1024, "pair bounds")
    if mapping is None:
        mapping = range(512, 1024)
    check(sorted(mapping) == list(range(512, 1024)), "partner permutation")
    expected = {i for i, j in enumerate(mapping) if i < taken and j < count}
    check(checked == expected and blocked <= checked and
          both | switched == blocked and both.isdisjoint(switched), "pair decisions")
    order = list(range(count))
    for i in switched:
        j = mapping[i]
        order[i], order[j] = order[j], order[i]
    return order


def read_reuse(take, g, policy, pairs=None, mapping=None):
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
    if pairs is not None:
        permutation = pair_order(pairs, len(saved), t["taken"], mapping)
        outside = set(saved[t["taken"]:])
        saved = [saved[i] for i in permutation]
        g["retry_order"] = permutation
        promoted = {saved[i] for i in pairs["switched"]}
        print("partner", {k: len(v) for k, v in pairs.items()},
              "promoted reclaimed", len(promoted & bits["reclaimed"]),
              "from outside FIFO prefix", len(promoted & outside & bits["reclaimed"]))
    g["saved_fifo"] = saved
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
