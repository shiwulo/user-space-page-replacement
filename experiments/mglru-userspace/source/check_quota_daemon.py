"""Strict log replay for upager-quota. Workload coverage is checked separately."""
import argparse
import re
from pathlib import Path

from check_mix import CLASS
from check_quota import ROW, NAMES, split
from check_repeat import fields, check

LIVE = ("bg-lfu-live", "bg-lru-live")
TWO = ("bg-lfu-two", "bg-lru-two")
HISTORY = ("bg-lfu", "bg-lru") + LIVE + TWO
JOINT = ("bg-keep-low", "bg-keep-high") + HISTORY
WATCH = ("bg-watch-cache", "bg-watch-write", "bg-watch-split") + JOINT
ORDER = ("bg-order-cache", "bg-order-write") + WATCH
REUSE = ("bg-reuse", "bg-reuse-zero", "bg-reuse-new", "bg-reuse-audit") + ORDER
LOG = ("bg-log",) + REUSE
LONG = ("bg-long",) + LOG
PAIRED = ("bg-pair",) + LONG
KEEP = ("bg-span-first", "bg-span-last")
SPAN = ("bg-span", "bg-span-half", "bg-span-cap") + KEEP
POLICIES = ("anon", "file", "balanced")
PLANS = ("plan-file", "plan-anon", "plan-balanced", "plan-only")
WIDE = ("wide-anon", "wide-file", "wide-balanced")
BUDGET = ("tri-trim", "tri-slim")
EARLY = ("tri-early", "tri-light") + BUDGET
FOLLOW = ("bg-follow", "bg-follow-zero", "bg-follow-even")
FOLLOW_BASE = 6 * 448
SIX = ("bg-six", "bg-six-split") + FOLLOW
ALTERNATE = ("bg-alt",) + SIX
RESERVE = ("bg-reserve",) + ALTERNATE
DEEP = ("bg-deep",) + RESERVE
TAIL = ("bg-compact", "bg-trim", "tail-full", "tail-half", "bg-half", "bg-wide", "proactive-half", "proactive-aa-full", "proactive-aa-75") + DEEP
QUAD = ("quad-full", "quad-half") + TAIL
TRI = ("tri-full", "tri-half") + EARLY + QUAD
U64 = (1 << 64) - 1
UINT = r"([0-9]{1,20})"


def max_budget(policy):
    if policy in SPAN + PAIRED + DEEP + ("bg-flex",):
        return 2048
    return {"bg-file": 2048, "bg-wide": 1024}.get(policy, 512)


def budget(policy, b):
    if policy in BUDGET:
        return b - b // (4 if policy == "tri-trim" else 2)
    return b


def scan_target(b, volume):
    return b - b * (100 - volume) // 100 if volume else b


def amounts(policy, b, percent=0, volume=0, clean=None):
    if policy == "bg-flex" and volume:
        check(not percent and 50 <= volume <= 100 and clean is not None, volume)
        # The native budget selects the tier, even when the daemon scales
        # the reservation across a tier boundary.
        v = scan_target(b, volume)
        if clean:
            f = v // 3
        elif b > 1024:
            f = (v + 1) // 2
        elif b > 512:
            f = v - v // 3
        else:
            f = v if v <= 1 else min(v - 1, (3 * v + 2) // 4)
        return v - f, f
    if volume:
        check(percent and 50 <= volume <= 100, volume)
        b = scan_target(b, volume)
    if percent:
        check(policy == "tail-half" and 1 <= percent <= 99, percent)
        whole, remainder = divmod(percent * b, 100)
        a = min(b - 1, max(1, whole + (remainder > 50))) if b > 1 else 0
        return a, b - a
    if policy in PAIRED:
        # The hash covers both identity tables, not a mixed reservation.
        return b, b
    if policy in SPAN + ("bg-file", "bg-trim"):
        return 0, 0 if policy == "bg-span-cap" and b > 512 else b
    if policy == "bg-flex":
        return b - b // 3, b // 3
    if policy in FOLLOW and b > 512:
        anon = b // (3 if b <= 1024 else 2)
        return anon, b - anon
    if policy in RESERVE and b > 1024:
        return b - 384, 384
    if policy == "bg-deep" and b > 1024:
        return b - 576, 576
    b = budget(policy, b)
    if policy == "plan-only":
        return (0, b) if b <= 384 else (0, 0)
    if policy in PLANS + WIDE + TRI:
        policy = "file" if policy in TRI else policy[5:]
        if b == 1:
            return (0, 1) if policy == "file" else (1, 0)
    if b < 2:
        return 0, 0
    if policy == "balanced":
        return (b + 1) // 2, b // 2
    return split("quota-" + policy, b)


def table_hash(policy, percent=0, volume=0, clean=None):
    h = 0xcbf29ce484222325
    for b in range(max_budget(policy) + 1):
        for n in amounts(policy, b, percent, volume, clean):
            for byte in n.to_bytes(2, "little"):
                h = ((h ^ byte) * 0x100000001b3) & U64
    return f"{h:016x}"


def shuffle(ids, seed):
    # SplitMix64 + rejection sampling for the one bucket spanning the cut.
    for n in range(len(ids), 1, -1):
        while True:
            seed = (seed + 0x9e3779b97f4a7c15) & U64
            z = ((seed ^ (seed >> 30)) * 0xbf58476d1ce4e5b9) & U64
            z = ((z ^ (z >> 27)) * 0x94d049bb133111eb) & U64
            z ^= z >> 31
            if z >= (1 << 64) % n:
                break
        j = z % n
        ids[j], ids[n - 1] = ids[n - 1], ids[j]


def cold_mask(flags, seq, start=0, limit=384):
    slots = []
    for rank in (0, 4, 1, 5):
        group = [i for i, f in enumerate(flags) if i >= start and (int(f, 16) & 5) == rank]
        if len(group) > limit - len(slots):
            shuffle(group, seq + 927351)
        slots.extend(group[:limit - len(slots)])
        if len(slots) == limit:
            break
    mask = sum(1 << i for i in slots)
    return "".join(f"{mask >> i & U64:016x}" for i in range(0, 512, 64))


def pick(line, gen, name, window=None, limit=384, size=512, omit=None, stride_masks=None):
    extra = "" if window is None else f" window={window}"
    alphabet = "014589cd" if name == "anon" else "2367abef" if name == "active_anon" else "23" if name == "active" else "01"
    m = re.fullmatch(rf"QD_PICK gen={gen} name={name}{extra} seq={UINT} flags=([{alphabet}]{{{size}}}) "
                     r"mask=([0-9a-f]{128})", line)
    start = 64 if name.startswith("active") and window == 0 and size == 512 else 0
    check(m and 0 < int(m[1]) <= U64, line)
    if stride_masks is not None:
        check(name in ("anon", "active_anon", "file", "active") and size == 512 and limit == 384 and omit is None, line)
        stride_masks.append(m[3])
    elif omit is None:
        check(m[3] == cold_mask(m[2], int(m[1]), start, limit), line)
    else:
        slots = [omit] if isinstance(omit, int) else omit
        bits = ((1 << size) - 1) ^ sum(1 << pos for pos in slots)
        check(m[3] == "".join(f"{bits >> i & U64:016x}" for i in range(0, 512, 64)), line)
    mask = sum(int(m[3][j:j+16], 16) << (4*j) for j in range(0, 128, 16))
    return int(m[1]), [int(f, 16) for i, f in enumerate(m[2]) if mask >> i & 1]


def age_budget(policy, b):
    if policy == "boost":
        return max((b+1)//2, min(32, (3*b+3)//4))
    if policy == "aa-75":
        return (3 * b + 3) // 4
    return b if policy in ("tri-full", "tri-early") else (b + 1) // 2


def alternate(b, conserve=False, policy="bg-alt"):
    if policy == "bg-flex":
        return 0
    ceiling = 1024 if policy in ("bg-six-split",) + FOLLOW else 512
    return ((b+4)//5 if conserve else (2*b + 6)//7) if 4 <= b <= ceiling else 0


def preferred(policy, b, caps, left, conserve=False):
    a, f = amounts(policy, b)
    if policy in ALTERNATE and f > left[1] and a <= min(caps[0], left[0]) and f <= caps[1]:
        other = alternate(b, conserve, policy)
        if other and other <= left[1] and b-other <= min(caps[0], left[0]):
            return b-other, other
    return a, f


def age_hash(policy, alt=False, conserve=False):
    h = 0xcbf29ce484222325
    for b in range(max_budget(policy) + 1):
        for byte in (alternate(b, conserve, policy) if alt else age_budget(policy, b)).to_bytes(2, "little"):
            h = (h ^ byte) * 0x100000001b3 & U64
    return f"{h:016x}"


def mask_words(mask, size):
    # Each word is printed MSB first, with the lowest numbered word first.
    return "".join(f"{mask >> i & U64:016x}" for i in range(0, size, 64))


def read_follow(line, gen, policy, active=FOLLOW_BASE):
    check(policy in FOLLOW + ("bg-flex",) and 0 < active <= FOLLOW_BASE, (policy, active))
    allow = (1 << active) - 1
    if policy == "bg-follow-zero":
        allow = 0
    elif policy == "bg-follow-even":
        allow &= int("5" * (FOLLOW_BASE // 4), 16)
    prefix = f"QD_FOLLOW gen={gen} allow={mask_words(allow, FOLLOW_BASE)} saved="
    bits = line[len(prefix):]
    check(line.startswith(prefix) and len(bits) == FOLLOW_BASE // 4 and
          re.fullmatch("[0-9a-f]+", bits), "follow masks")
    saved = sum(int(bits[i:i+16], 16) << (4 * i) for i in range(0, len(bits), 16))
    return allow, saved


def read_first(take, gen, selected, probe=False):
    # Every IA offer is selected. Preserve the relative order within
    # each of the two groups, including across 512-slot boundaries.
    front, rest = [], []
    for window in range(12):
        base = window * 512
        mask = 0
        for i, flag in enumerate(selected[base:base + 512]):
            first = (base + i < 1536 or 2560 <= base + i < 2576) if probe else (flag & 12) == 8
            if first:
                front.append(flag)
                mask |= 1 << i
            else:
                rest.append(flag)
        check(take("QD_FIRST ") ==
              f"QD_FIRST gen={gen} window={window} mask={mask_words(mask, 512)}", ("first", gen, window))
    return front + rest


def retained(ids, policy, history):
    if policy == "bg-keep-low":
        return min(ids)
    if policy == "bg-keep-high":
        return max(ids)
    last = {v: i for i, v in enumerate(history)}
    return max(ids, key=lambda v: (history.count(v) if policy.startswith("bg-lfu") else 0, last.get(v, -1)))


def file_paths(line, gen, ticket):
    result = fields(line, "gen freed kept busy referenced unmap missing remove_failed")
    reasons = sum(result[k] for k in ("busy", "referenced", "unmap", "missing", "remove_failed"))
    check(result["gen"] == gen and result["freed"] == ticket["reclaimed"] and
          result["freed"] + result["kept"] == ticket["isolated"] and reasons <= result["kept"], result)
    return dict(result, other=result["kept"]-reasons)


def verify_daemon(take, policy, stop=False, refresh=False, timed=False, reject=None, warm=False, clocked=False, partner=False, mirror=False, audit_file=False, stride=None, bitmap=False, long_direct=False, percent=0, high=None, shift=False, volume=0, auto_volume=False, auto_age=False, mapped=False, region=False, protect=False, recent=False, observe=False, reserve=False, trace_try=False, sample=False, sample_file=False, delta_file=False, meter=False, lanes=False, single_try=False, reset_refs=False, renew=False, flush_epoch=False, rearm=False, keep_window=False, pooled=False, dense=False, watch_pool=False, choice=False, normal=False, feedback=False, extend=False, tight=False, late_ref=False, rise=False, actions=False, restart=False, renewed=None, trim_initial=False, inherited=None, start_percent=75, full_map=False, node_pages=32, cycle=False, probe=False, service=0):
    """Consume QD_ through QD_STOP. Return per-generation outcomes in log order."""
    check(policy in POLICIES + PLANS + WIDE + TRI + SPAN + ("bg-file",) + PAIRED, policy)
    check(not probe or cycle, "probe requires cycle")
    check(not (cycle or service) or (policy == "bg-follow" and stop and refresh and node_pages == 32), policy)
    check(type(service) is int and (not service or
          (50 <= service <= 100 and not (cycle or volume or percent or auto_volume or choice))), service)
    flex = bool(service)
    if service:
        volume = service
    previous_windows = 0
    older_file, older_anon = set(), set()
    prior_marked = 0
    prior_file, prior_anon = (set(), set()) if keep_window else (None, None)
    previous_file = set()
    result = []
    span = policy in SPAN
    pair = policy in PAIRED
    files = span or policy == "bg-file" or pair
    tri = policy in TRI or files
    names = NAMES + ("active",) if tri else NAMES
    if policy in QUAD or files:
        names += ("active_anon",)
    anon_age = {
        "proactive-aa-75": "aa-75", "proactive-aa-full": "tri-full",
        "quad-full": "tri-full", "tail-full": "tri-full",
        "bg-wide": "bg-wide", **dict.fromkeys(DEEP, "bg-deep"),
    }.get(policy, "tri-half")
    width = 7 if policy in LONG else 6 if span or policy in SIX else 5 if files else 2 if policy in ("bg-compact", "bg-trim") else 4 if policy in WIDE + TRI else 1
    maximum = max_budget(policy)
    limit = 448 if files or policy in DEEP else 384
    capacity = width * limit
    check(not percent or long_direct, percent)
    if high is not None:
        check(high in (0, 1) and stride in (0, 1) and long_direct and bitmap == "both", high)
    conserve = False
    retries = 0
    if inherited:
        older_file, older_anon = inherited
    while True:
        line = take("QD_")
        if refresh:
            again = line.startswith("QD_AGAIN ")
            if again:
                check(line == f"QD_AGAIN after={len(result)}", line)
                line = take("QD_REFRESH ")
            check(line.startswith("QD_REFRESH "), line)
            retry = fields(line, "gen again busy intr")
            check(again == (retry["again"] > 0), retry)
            retries += retry["again"] + retry["busy"] + retry["intr"]
            line = take("QD_")
            check(retry["gen"] == (0 if line.startswith("QD_STOP ") else len(result) + 1), retry)
        if reject is not None and result:
            check(policy in LIVE and len(result) == 1 and
                  line == f"QD_REJECT gen=2 history_errno={reject}", line)
            return result
        if line.startswith("QD_STOP "):
            check(reject is None, line)
            end = fields(line, "staged retired retries")
            check(end["staged"] == end["retired"] == len(result), end)
            check(not refresh or retries == end["retries"], end)
            return result
        gen = len(result) + 1
        table = "bg-flex" if flex else policy
        indices = []
        history = []
        if policy in HISTORY:
            match = re.fullmatch(rf"QD_HISTORY gen={gen} ids=([0-9]{{1,20}}(?:,[0-9]{{1,20}}){{0,31}})", line)
            check(match, line)
            history = list(map(int, match[1].split(",")))
            check(max(history) <= U64, history)
            if result:
                prior = result[-1]["history"]
                if policy in LIVE and gen == 2:
                    check(len(history) > len(prior) and history[:len(prior)] == prior, history)
                else:
                    check(history == prior, history)
            line = take("QD_")
        if policy in KEEP + JOINT:
            while line.startswith("QD_INDEX "):
                item = re.fullmatch(rf"QD_INDEX gen={gen} seq={UINT} start={UINT} ids=([0-9]+(?:,[0-9]+){{0,31}})", line)
                check(item and len(indices) < 96, "file offsets")
                indices.append((int(item[1]), int(item[2]), list(map(int, item[3].split(",")))))
                line = take("QD_")
        if policy in JOINT:
            ids = [v for _, _, chunk in indices for v in chunk]
            check(ids, "missing mixed offsets")
            extreme = retained(ids, policy, history)
            skipped = {extreme}
            if policy in TWO:
                remaining = [x for x in ids if x != extreme]
                check(remaining, "second retention candidate")
                skipped.add(retained(remaining, policy, history))
            omitted = [divmod(ids.index(x), 512) for x in skipped]
            if warm and gen == 2:
                check(policy in TWO and line == f"QD_WARM gen=2 index={extreme} reads=3", line)
                line = take("QD_PICK ")
        selected = []
        region_masks = {}
        anon_masks = [] if protect else None
        stride_masks = []
        sizes = []
        if span or pair:
            capacity = 0
        offered = NAMES if pair else ("file",) if files else names
        sizes_by_name = dict.fromkeys(offered, 0)
        picked = dict.fromkeys(offered, 0)
        layout = [(kind, w) for kind in offered
                  for w in range(12 if flex and kind == "anon" else 6 if pair and kind == "file" else width)]
        for slot, (name, window) in enumerate(layout):
            if slot:
                line = take("QD_PICK ")
            size = 512
            if flex:
                size = len(line.partition(" flags=")[2].partition(" ")[0])
                check(size <= 512 and (not size or sizes_by_name[name] == window * 512),
                      ("sparse offer", name, window, size))
                limit = 448 if name == "active" else 512
            if span or pair:
                if slot == len(layout) - 1:
                    size = len(line.partition(" flags=")[2].partition(" ")[0])
                    check(1 <= size <= 512, "partial last window")
                limit = (size+1)//2 if policy == "bg-span-half" else size
                if name == "file":
                    capacity += limit
            sizes.append(size)
            omit = None
            if policy in JOINT and name == "file":
                omit = [pos for w, pos in omitted if w == window]
                check(all(pos < size for pos in omit), "file omission")
            elif (policy == KEEP[0] and slot == 0) or (pair and name == "file" and window == 0):
                omit = 0
            if policy == KEEP[1] and slot == width - 1:
                omit = size - 1
            if omit is not None:
                capacity -= 1 if isinstance(omit, int) else len(omit)
            seq, flags = pick(line, gen, name, window if width > 1 else None, limit, size, omit,
                              stride_masks if stride is not None and (name == "file" or (mapped and name == "active")) else anon_masks)
            sizes_by_name[name] += size
            picked[name] += len(flags)
            if region and name in ("anon", "active_anon"):
                region_masks[slot] = line.rsplit("mask=", 1)[1]
            if slot == 0:
                a = seq
                check(not result or (result[-1]["first_seq"] + previous_windows <= a and
                                     result[-1]["reason"] != "stop"), line)
            check(seq == a + slot, line)
            if name == "anon":
                selected.extend(flags)
        previous_windows = len(layout)
        first = a
        a, f = (0, a) if files and not pair else (a, a + (12 if flex else width))
        if flex:
            check(min(picked.values()) > 0, picked)
            capacities = picked
            capacity = capacities["file"]
        else:
            anon_capacity = len(selected) if pair else 0 if files else capacity
            capacities = {"anon": anon_capacity, "file": capacity,
                          "active": 0 if files else capacity, "active_anon": 0 if files else capacity}
        if high is not None:
            phase_high = 1 - high if (reset_refs or delta_file or not sample_file) and shift and gen > 1 and (2+shift-gen) % 2 else high
            if renewed and gen == 5:
                phase_high = 1 - stride
            prev = result[-1]["file"]["reclaimed"] if feedback and result else 0
            carry = prev and prior_marked >= 96
            percent = 25 if carry or (gen > 1 and stride == phase_high) else 12
        if auto_volume:
            check(high is not None, "missing application heat")
            volume = start_percent if trim_initial and gen == 1 else 75 if percent == 25 and not prev else 100
        file_age = policy
        if auto_age:
            check(auto_volume and policy == "tail-half", policy)
            anon_age = "boost" if percent == 25 else "tri-half"
            file_age = "tri-half" if percent == 25 else "boost"
        clean = any((flag & 12) == 8 for flag in selected) if service else None
        digest = table_hash(table, percent, volume, clean)
        line = take("QD_STAGED ")
        extra = f" seq_active={f+width} active={capacities['active']} age_hash={age_hash(file_age)}" if tri and not files else ""
        if policy in QUAD:
            extra += f" seq_active_anon={f+2*width} active_anon={capacities['active_anon']} age_anon_hash={age_hash(anon_age)}"
        if policy in ALTERNATE:
            extra += f" alt_hash={age_hash(table, True, conserve)}"
        check(line == f"QD_STAGED gen={gen} policy={table} seq_anon={a} seq_file={f} "
              f"hash={digest} anon={capacities['anon']} file={capacity}{extra}", line)
        anon_raw = selected
        if flex:
            selected = read_first(take, gen, anon_raw, probe)
        reuse = policy in REUSE
        if reuse and policy != "bg-reuse-zero":
            capacities["anon"] += 1024
        mapping = None
        if mirror:
            from check_reuse import read_map
            check(partner, policy)
            mapping = read_map(take, gen)
        if partner:
            check(clocked and policy in WATCH, policy)
            from check_reuse import read_pairs
            pairs = read_pairs(take, gen)
        if policy in ORDER:
            from check_reuse import read_order
            order = read_order(take, gen, policy, selected)
        if stride is not None:
            from check_stride import read_stride
            if rearm:
                epoch = fields(take("QD_REARM "), "gen anon file young_anon young_file")
                if restart:
                    state = renewed[0]
                    check(epoch == dict(gen=1, anon=state["present"], file=state["resident"],
                                        young_anon=0, young_file=0), epoch)
                elif renewed and gen == 5:
                    state = renewed[0]
                    check(epoch == dict(gen=5, anon=state["present"], file=state["resident"],
                                        young_anon=448 if tight else 192, young_file=192), epoch)
                else:
                    check(epoch["gen"] == gen and epoch["anon"] == epoch["file"] == 8192 and
                      epoch["young_anon"] == (628 if dense and gen == 4 else 442 if pooled and gen == 4 else 256 if gen > 1 else 0) and
                      epoch["young_file"] == ((0 if gen == 1 else 352 if phase_high == stride else 208) +
                                              (366 if phase_high == stride else 186) * (dense and gen == 4)), epoch)
            if full_map:
                from check_stride import history as read_set
                buf = bytearray()
                for index in range(0, 1024, 256):
                    prefix = f"QD_FILE_MAP gen={gen} first={8192*stride} byte={index} bits="
                    line = take(prefix)
                    check(re.fullmatch(prefix+r"[0-9a-f]{512}", line), "file map format")
                    buf.extend(bytes.fromhex(line[len(prefix):]))
                mask = int.from_bytes(buf, "little")
                full_set = {i for i in range(8192) if mask >> i & 1}
                expected = set()
                if gen in (2, 3, 4):
                    expected = read_set(stride, 192 if stride == phase_high else 48)
                    expected.update(range(3085, 8192, 32))
                if gen in (4, 5):
                    expected.update(range(3136, 3328))
                check(full_set == expected and len(full_set) == epoch["young_file"],
                      (gen, "file epoch", sorted(full_set ^ expected)[:8]))
            if renew:
                check(take("QD_EPOCH ") == f"QD_EPOCH gen={gen} written=1", "worker epoch")
            if flush_epoch:
                check(take("QD_FLUSH ") == f"QD_FLUSH gen={gen} ranges=2", "translation flush")
            if extend:
                last_file, last_anon = prior_file.copy(), prior_anon.copy()
            fifo = read_stride(take, gen, stride, stride_masks, bitmap, phase_high if high is not None else None, mapped, protect and not sample, sample_file, delta_file, previous_file, prior_file, dense, renewed if restart or gen == 5 else None,
                               older_file if extend and (prev or (inherited and gen == 1)) else None)
            if mapped:
                fifo, marked, active_fifo = fifo
            elif high is not None:
                fifo, marked = fifo
        if region:
            from check_stride import read_region
            anon_queues = read_region(take, gen, region_masks, stride if protect else None, recent, observe, sample, reset_refs, prior_anon, pooled, dense, renewed if restart or gen == 5 else None,
                                      older_anon if extend and (prev or (inherited and gen == 1)) else None, tight)
            if extend:
                older_file, older_anon = last_file, last_anon
        if pooled and gen == 1:
            check(take("QD_POOL ") == f"QD_POOL classes=4 budget=1536 rejected={int(not normal)}", "class boundary")
        if keep_window:
            check(take("QD_WINDOW ") == f"QD_WINDOW gen={gen} previous={gen-1}", "window order")
        if delta_file:
            check(take("QD_DELTA ") == f"QD_DELTA gen={gen} previous={gen-1}", "previous generation")
        if long_direct:
            check(policy in ("tail-full", "tail-half") and audit_file and bitmap, policy)
            tail_pages = 8 if policy == "tail-full" else 6 if auto_age and percent == 25 else 4
            if reserve:
                check(take("QD_TRY ") == f"QD_TRY gen={gen} extra={0 if single_try else 4}", policy)
            check(take("QD_PLAN ") == f"QD_PLAN gen={gen} tail={tail_pages}", policy)
        if high is not None:
            check(take("QD_HEAT ") == f"QD_HEAT gen={gen} marked={marked}", marked)
            if extend:
                check(take("QD_EXTEND ") == f"QD_EXTEND gen={gen} extra={int(bool(prev or (inherited and gen == 1)))}", gen)
            if feedback:
                check(take("QD_FEEDBACK ") ==
                      f"QD_FEEDBACK gen={gen} prior_marked={prior_marked} prior_file={prev}", gen)
                prior_marked = marked
            check(percent == (25 if marked >= 96 or carry else 12), marked)
        if choice:
            check(take("QD_CHOICE ") == f"QD_CHOICE gen={gen} file_first=1 rejected={2 if gen == 1 and not normal else 0}", gen)
        if rise:
            check(take("QD_PROMOTE ") ==
                  f"QD_PROMOTE gen={gen} enabled={int(bool(prev))} rejected={2 if not actions and gen == 1 else 0}", gen)
        if percent:
            check(take("QD_RATIO ") == f"QD_RATIO gen={gen} percent={percent}", percent)
        if volume:
            check(take("QD_VOLUME ") == f"QD_VOLUME gen={gen} percent={volume}", volume)
        if lanes:
            lane = fields(take("QD_LANE "), "gen slot")
            check(lane["gen"] == gen and lane["slot"] in (0, 1), lane)
        if meter:
            exhausted = fields(take("QD_EXHAUST "), "gen passes tails anon file active active_anon")
            check(exhausted.pop("gen") == gen and not any(exhausted.values()), exhausted)
        if trace_try:
            acquired = []
            for depth in range(1, 5):
                row = fields(take("QD_ACQUIRED "), "gen depth scan tail")
                check(row["gen"] == gen and row["depth"] == depth and
                      max(row["scan"], row["tail"]) < 2**64, row)
                acquired.append((row["scan"], row["tail"]))
            if single_try or gen < 2 + shift:
                check(not any(map(any, acquired)), "unexpected retry acquisition")
            else:
                print("additional lock acquisitions", stride, acquired)
        if audit_file:
            path_line = take("QD_PATHS ")
            if late_ref:
                refs = fields(take("QD_REFS "), "gen locked indeterminate positive")
                if actions:
                    decision = fields(take("QD_ACTIONS "), "gen eligible promoted")
                    check(decision == dict(gen=gen, eligible=refs["positive"],
                                           promoted=refs["positive"] if rise and prev else 0),
                          decision)
                    print("file actions", stride, decision)
        # The synthetic policy reporter has no kernel follow or stop records.
        follow = stop and policy in FOLLOW
        if follow:
            allow, saved = read_follow(take("QD_FOLLOW "), gen, table, capacities["active"])
            node = fields(take("QD_NODE_AGE "), "gen pages calls before assigned taken isolated aged")
            check(node["gen"] == gen and node["pages"] == node_pages and node["calls"] * 32 == node["before"] and
                  node["calls"] * node["pages"] == node["assigned"] == node["taken"] ==
                  node["isolated"] == node["aged"], node)
        clusters = []
        line = take("QD_") if timed else take("QD_RETIRE ")
        while timed and line.startswith("QD_CLUSTER "):
            check(len(clusters) < 64, "cluster count")
            clusters.append(fields(line, "gen idx pid cpu file pages start_ns end_ns"))
            line = take("QD_")
        m = re.fullmatch(rf"QD_RETIRE gen={gen} reason=(pri|timer|stop) waits={UINT} "
                         rf"count={UINT} overflow=0", line)
        check(m and int(m[2]) <= 2000 and int(m[3]) <= (128 if long_direct else 96 if policy in LOG else 64), line)
        entry = dict(gen=gen, reason=m[1], waits=int(m[2]), count=int(m[3]), overflow=0,
                     slot=lane['slot'] if lanes else None, first_seq=first, seq_anon=a, seq_file=f, anon_fifo=selected, rows=[], aging=[], aging_anon=[], pageout=0)
        if service:
            entry["service"] = service
        if cycle or service:
            entry["policy"] = table
            entry["anon_raw"] = anon_raw
            entry["offers"] = [sizes_by_name[k] for k in names]
        if policy in JOINT:
            entry["saved"] = extreme
            entry["retained"] = skipped
            entry["history"] = history
        if policy in ORDER:
            entry["order"] = order
        if policy in KEEP + JOINT:
            entry["offsets"] = []
            base = width if pair else 0
            for win, size in enumerate(sizes[base:], base):
                for start in range(0, size, 32):
                    check(indices, "missing indices")
                    seq, j, ids = indices.pop(0)
                    check((seq, j, len(ids)) == (first+win, start, min(32, size-start)), "offset span")
                    entry["offsets"].extend(ids)
            check(not indices and len(set(entry["offsets"])) == capacity + (2 if policy in TWO else 1) and
                  max(entry["offsets"]) <= U64, "offset identity")
        if refresh:
            entry["retry"] = retry
        totals = {k: dict(taken=0, isolated=0, reclaimed=0) for k in names}
        for idx in range(entry["count"]):
            if not pair:
                check(all(totals[k]["taken"] < (capacities[k] if follow else capacity)
                          for k in names), totals)
            row = fields(take("QD_ROW "), "gen " + ROW)
            check(row.pop("gen") == gen and row["idx"] == idx and max(row.values()) < 2**32, row)
            b = row["before_anon"] + row["before_file"]
            if policy in SPAN + ("bg-file", "bg-trim"):
                check(not row["before_anon"] and b, row)
            minimum = 0 if policy in EARLY + QUAD else 2 if policy in POLICIES else 1
            check(minimum <= b <= maximum and 1 <= row["priority"] <= 12, row)
            if pair:
                check(bool(row["before_anon"]) != bool(row["before_file"]), row)
                check(not row["before_anon"] or not row["cap_file"], row)
                assignment = (row["before_anon"], row["before_file"])
            else:
                base = amounts(table, b, percent, volume, clean)
                check(sum(base) == scan_target(budget(table, b), volume), row)
                caps = [row["cap_" + k] for k in NAMES]
                left = [capacities[k] - totals[k]["taken"] for k in NAMES]
                assignment = base if percent or service else preferred(table, b, caps, left, conserve)
                if choice and b <= min(caps[1], left[1]):
                    assignment = (0, b)
            for name, n in zip(NAMES, assignment):
                t = totals[name]
                cap = row["cap_" + name]
                check((pair or not b or cap > 0) and (0 if files or policy in PLANS + WIDE + TRI else 1) <= row["before_" + name] <= cap
                      and row["assigned_" + name] == n
                      <= min(cap, capacities[name] - t["taken"]), row)
                check(row["taken_" + name] >= min(n, 32), row)
                check(row["reclaimed_" + name] <= row["isolated_" + name]
                      <= row["taken_" + name] <= n, row)
                for key in t:
                    t[key] += row[key + "_" + name]
            check(row["pageout"] <= row["isolated_anon"], row)
            entry["rows"].append(row)
            entry["pageout"] += row["pageout"]
            if idx >= 64 and not long_direct:
                continue
            for kind in names[2:]:
                aa = kind == "active_anon"
                x = fields(take("QD_AGE_ANON " if aa else "QD_AGE "), "gen idx before assigned taken isolated aged")
                active = totals[kind]
                check(x["gen"] == gen and x["idx"] == idx and x["before"] <= maximum and
                      x["aged"] <= x["isolated"] <= x["taken"] <= x["assigned"] ==
                      age_budget(anon_age if aa else file_age, x["before"]) <= capacities[kind] - active["taken"], x)
                if not b and not aa:
                    check(0 < x["taken"] == x["assigned"], x)
                check(x["taken"] >= min(x["assigned"], 32), x)
                active["taken"] += x["taken"]
                active["isolated"] += x["isolated"]
                entry["aging_anon" if aa else "aging"].append(x)
            if follow:
                # Reservation precedes aging. Only the NEXT row may use
                # this row's authorized prefix of compacted active-file slots.
                af = entry["aging"][-1]
                check(af["aged"] == af["isolated"] == af["taken"], af)
                prefix = (1 << totals["active"]["taken"]) - 1
                capacities["file"] = capacity + (allow & prefix).bit_count()
        if follow:
            check(saved == allow & ((1 << totals["active"]["taken"]) - 1), "saved active-file slots")
            entry["follow"] = saved.bit_count()
            # Node aging shares this queue with scan rows and rebalance tails.
            # Only aggregate node counts are available at retirement.
            aa = totals["active_anon"]
            check(node["taken"] <= capacities["active_anon"] - aa["taken"], node)
            aa["taken"] += node["taken"]
            aa["isolated"] += node["isolated"]
            entry["node_age"] = node
        if files or policy in TAIL:
            x = fields(take("QD_TAIL "), "gen calls before assigned taken isolated aged reserved")
            aa = totals["active_anon"]
            check(x["gen"] == gen and x["reserved"] == 0 and x["calls"] * 32 == x["before"] and
                  x["calls"] * (tail_pages if long_direct else age_budget(anon_age, 32)) == x["assigned"] == x["taken"] and
                  x["aged"] <= x["isolated"] <= x["taken"] <= capacities["active_anon"] - aa["taken"], x)
            aa["taken"] += x["taken"]
            aa["isolated"] += x["isolated"]
            entry["tail"] = x
        for name in names:
            prefix = f"QD_CLASS gen={gen} name={name} "
            proactive = policy in ("proactive-half", "proactive-aa-full", "proactive-aa-75")
            actor = "proactive" if proactive else "kswapd" if policy.startswith("bg-") else "direct"
            t = fields("CLASS " + take(prefix)[len(prefix):], CLASS + (" proactive" if proactive else ""))
            expected = capacities[name]
            if reuse and name == "anon":
                check(3584 <= t["selected"] <= expected, t)
                expected = t["selected"]
            check(t["selected"] == expected == t["taken"] + t["queued"] + t["dropped"] and
                  t[actor] == t["taken"] == t["kswapd"] + t["direct"] + t.get("proactive", 0) and
                  not t["fallback"] and all(t[k] == v for k, v in totals[name].items()), t)
            entry[name] = t
        check(not (any(entry[k]["dropped"] for k in names) and
                   any(entry[k]["queued"] for k in names)), entry)
        if reuse:
            from check_reuse import read_reuse
            read_reuse(take, entry, policy, pairs if partner else None, mapping)
        check(take("QD_DONE ") == f"QD_DONE gen={gen} pageout={entry['pageout']}", gen)
        if watch_pool:
            from check_bg_stop import keys
            refusal = fields(take("QD_BG_STOP "), "gen reason accepted priority age_mask " +
                             keys("before") + " cap_anon cap_file " + keys("want") + " " + keys("left"))
            check(refusal.pop("gen") == gen and not any(refusal.values()), refusal)
        if stop or pair:
            from check_bg_stop import read_stop
            entry["stop"] = read_stop(take, entry, table, conserve)
            if cycle and entry["count"]:
                flex = True
            if refresh and not (cycle or service) and entry["reason"] == "pri":
                conserve = entry["stop"]["left_file"] < entry["stop"]["left_anon"]
        if policy in WATCH:
            from check_reuse import read_misses
            read_misses(take, entry, clocked)
        if policy == "bg-reuse-audit":
            from check_reuse import read_audit
            read_audit(take, entry)
        if timed:
            entry["clusters"] = clusters
        if stride is not None:
            entry["fifo"] = fifo
            if mapped:
                entry["active_fifo"] = active_fifo
                if region:
                    entry["anon_queues"] = anon_queues
        if audit_file:
            entry["paths"] = file_paths(path_line, gen, entry["file"])
            print("file paths", entry["paths"])
            if late_ref:
                expected = int(gen == 5 and stride == high)
                check(refs == dict(gen=gen, locked=0, indeterminate=0, positive=expected)
                      and entry["paths"]["referenced"] == entry["paths"]["kept"] == expected,
                      refs)
        if extend:
            entry["heat"] = (full_set if full_map else prior_file.copy()), prior_anon.copy()
        result.append(entry)


def verify_text(text, policy, scan_percent=None):
    lines = iter(text.splitlines())

    def take(prefix):
        line = next(lines, "")
        check(line.startswith(prefix), (prefix, line))
        return line

    if policy == "bg-service":
        service = 100 if scan_percent is None else scan_percent
        check(service, "service scan percent")
        result = verify_daemon(take, "bg-follow", stop=True, refresh=True, service=service)
    else:
        check(scan_percent is None, "--scan-percent requires bg-service")
        result = verify_daemon(take, policy)
    check(next(lines, None) is None, "extra log records")
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("policy", choices=POLICIES + PLANS + WIDE + TRI + SPAN + ("bg-file", "bg-service") + PAIRED,
                        metavar="POLICY")
    parser.add_argument("log", type=Path)
    parser.add_argument("--scan-percent", type=int, help="bg-service only, 50..100 (default 100)")
    args = parser.parse_args()
    if args.scan_percent is not None and (args.policy != "bg-service" or not 50 <= args.scan_percent <= 100):
        parser.error("--scan-percent requires bg-service and a value of 50..100")
    logs = verify_text(args.log.read_text(), args.policy, args.scan_percent)
    print(f"generations={len(logs)} rounds={sum(e['count'] for e in logs)}")
