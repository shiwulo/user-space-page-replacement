"""Reconstruct a direct file FIFO from the live offer and application stride."""
import re

from check_repeat import check


def verify_history_queue(eligible, older, submitted):
    """Rank by age and offer position, then restore the original FIFO order."""
    check(len(eligible) >= 1536, "insufficient eligible pages")
    ranked = sorted(enumerate(eligible),
                    key=lambda pair: (pair[1] in older, -pair[0] if pair[1] in older else pair[0]))
    selected = [p for _, p in sorted(ranked[:1536])]
    check(selected == submitted, "history queue mismatch")
    return len(older.intersection(selected))


def history(side, count=192):
    return {16*i + (3*i*i + 5*i + 7*side + 1) % 16 for i in range(count)}


def delta_reads(side, gen, high):
    touched = set()
    for g in range(2, gen+1):
        count = 192 if (side == high) == ((gen-g) % 2 == 0) else 48
        touched.update(p//16*16 + (p + 4*(g-2)) % 16 for p in history(side, count))
    return touched


def anon_history(side, gen):
    return set() if gen == 1 else set(range({2: 3, 3: 19, 4: 11}[gen]+5*side, 8192, 32))


def read_bitmap(take, gen, side, both=False, high=None, mapped=False, protect=False, sample_file=False, delta_file=False):
    buf = bytearray()
    for i in range(0, 4096 if protect else 2048, 256):
        prefix = f"QD_EXCLUDE gen={gen} byte={i} bits="
        line = take(prefix)
        m = re.fullmatch(prefix+r"([0-9a-f]{512})", line)
        check(m, "bitmap chunk")
        buf.extend(bytes.fromhex(m[1]))
    if protect:
        for bank in range(2):
            actual = {i for i in range(8192) if buf[2048+bank*1024+i//8] >> (i%8) & 1}
            check(actual == anon_history(bank, gen), "anonymous history")
    marked = {i-8192*side for i in range(16384) if buf[i//8] >> (i%8) & 1}
    def reads(i):
        pages = history(i, 192 if high is None or high == i else 48)
        if delta_file:
            pages = delta_reads(i, gen, high)
        if mapped:
            pages.update(range(3072+13, 8192, 32))
        return pages

    expected = set() if gen == 1 else reads(side)
    if sample_file:
        return marked, expected
    if both and gen != 1:
        expected.update(i+8192*(1-2*side) for i in reads(1-side))
    check(marked == expected, "application reads")
    return {v for v in marked if 0 <= v < 8192}


def read_stride(take, gen, side, picks, bitmap=False, high=None, mapped=False, protect=False, sample_file=False, delta_file=False, previous_file=None, window=None, dense=False, renewed=None, older=None):
    check(len(picks) == (8 if mapped else 4), "file mask count")
    avoid = read_bitmap(take, gen, side, bitmap == "both", high, mapped, protect, sample_file, delta_file) if bitmap else set(range(0, 3072, 16))
    if sample_file:
        avoid, expected_reads = avoid
        if renewed and gen == 5:
            expected_reads = set(range(3136, 3328))
        if dense and gen == 4:
            expected_reads.update(range(3136, 3328))
            if side == high:
                expected_reads.update(range(192))
    seen, fifo, active_fifo = set(), [], []
    eligible = ([], [])
    for w in range(4, 12 if mapped else 8):
        chosen = bits = 0
        for j in range(0, 512, 32):
            prefix = f"QD_STRIDE gen={gen} window={w} start={j} mask="
            line = take(prefix)
            m = re.fullmatch(prefix+r"([0-9a-f]{8}) ids=([0-9a-f]{512})", line)
            check(m, line)
            mask = 0
            for b in range(32):
                page = int(m[2][16*b:16*b+16], 16) - 8192*side
                is_active = page >= 3072 and (not renewed or page not in renewed[3])
                check(0 <= page < 8192 and is_active == (w >= 8) and page not in seen and
                      (not renewed or page not in renewed[2]), page)
                seen.add(page)
                room = len(fifo if w < 8 else active_fifo) < 1536 if dense else chosen < 384
                allowed = (page not in avoid and (window is None or page not in window)
                           and (w != 8 or j+b >= 64))
                if older is not None and allowed:
                    eligible[w >= 8].append(page)
                select = room and allowed if older is None else int(m[1], 16) >> b & 1
                if select:
                    mask |= 1 << b
                    (fifo if w < 8 else active_fifo).append(page)
                    chosen += 1
            check(mask == int(m[1], 16), line)
            bits |= mask << j
        expected = "".join(f"{bits >> i & (2**64-1):016x}" for i in range(0, 512, 64))
        check(picks[w-4] == expected, "submitted file mask")
        if not dense:
            check(chosen == 384, w)
        elif gen == 4 and (w == 8 or (side == high and w == 4)):
            check(chosen < 384, "dense file capacity")
            print("dense file window", side, w, chosen)
    if older is not None:
        for candidates, actual in zip(eligible, (fifo, active_fifo)):
            print("file history fills", side, verify_history_queue(candidates, older, actual))
    if dense:
        check(len(fifo) == len(active_fifo) == 1536, "dense file quota")
    if sample_file:
        check(avoid == seen & expected_reads, (gen, len(avoid), len(seen & expected_reads), 'file accessed'))
    if window is not None:
        window.clear()
        window.update(avoid)
    inactive = {i for i in seen & avoid if i < 3072}
    fresh = inactive
    if delta_file and previous_file is not None:
        fresh = inactive - previous_file
        previous_file.clear()
        previous_file.update(inactive)
        print("new inactive file", side, gen, len(fresh), "of", len(inactive))
    if mapped:
        active = (seen & avoid) - inactive
        check(bool(active) == (gen > 1), "active intersection")
        print(f"side={side} gen={gen} active excluded={len(active)}")
    if mapped:
        return fifo, len(fresh), active_fifo
    return fifo if high is None else (fifo, len(inactive))


def read_transitions(take, side, kind, first):
    pages = set()
    for start in range(first, 8192, 512):
        prefix = f"MIX_{kind} side={side} start={start} mask="
        line = take(prefix)
        m = re.fullmatch(prefix+r"([0-9a-f]{128})", line)
        check(m, kind)
        for k in range(8):
            bits = int(m[1][16*k:16*k+16], 16)
            pages.update(start+64*k+j for j in range(64) if bits >> j & 1)
    return pages


def read_demotions(take, side):
    pages = read_transitions(take, side, "DEMOTED", 3072)
    check(pages.isdisjoint(range(3072+13, 8192, 32)), "marked active file demoted")
    return pages


def read_absent(take, side, bitmap=False, count=192, delta_file=False):
    missing = set()
    for start in range(0, 8192, 512):
        prefix = f"MIX_ABSENT side={side} start={start} mask="
        line = take(prefix)
        m = re.fullmatch(prefix+r"([0-9a-f]{128})", line)
        check(m, line)
        for k in range(8):
            mask = int(m[1][16*k:16*k+16], 16)
            missing.update(start+64*k+b for b in range(64) if mask >> b & 1)
    avoid = history(side, count) if bitmap else set(range(0, 3072, 16))
    if delta_file:
        avoid = delta_reads(side, 4, side if count == 192 else 1-side)
    check(all(i < 3072 and i not in avoid for i in missing), "hot or active loss")
    return missing


def read_region(take, gen, masks, bank=None, recent=False, observe=False, sample=False, reset_refs=False, window=None, pooled=False, dense=False, renewed=None, older=None, tight=False):
    """Resolve the two anonymous queues without exporting guest frame numbers."""
    seen = set()
    current = set()
    queues = ([], [])
    eligible = ([], [])
    for w in (*range(4), *range(12, 16)):
        active = int(w >= 12)
        picked = 0
        avoid = (set(range(192)) if renewed and gen == 5 else
                 anon_history(bank, gen) if bank is not None and not observe else set())
        if tight and renewed:
            avoid.update(range(1024, 1280))
        if pooled and gen == 4:
            avoid.update(range(192))
            if dense:
                avoid.update(range(7936, 8128))
        for prior in range(gen if reset_refs else 1 if sample else max(1, gen-recent), gen):
            avoid |= anon_history(bank, prior)
        for j in range(0, 512, 64):
            if sample:
                prefix = f"QD_YOUNG gen={gen} window={w} start={j} mask="
                m = re.fullmatch(prefix+r"([0-9a-f]{16})", take(prefix))
                check(m, "anonymous accessed bits")
                young = int(m[1], 16)
            prefix = f"QD_REGION gen={gen} window={w} start={j} ids="
            line = take(prefix)
            m = re.fullmatch(prefix+r"([0-9a-f]{256})", line)
            check(m, "anonymous offsets")
            mask = int(masks[w][j//4:j//4+16], 16)
            for k in range(64):
                page = int(m[1][4*k:4*k+4], 16)
                changed = renewed and page in renewed[1]
                check(0 <= page < 8192 and bool(active) == (page >= 3072 and not changed)
                      and not (page < 3072 and changed) and page not in seen, page)
                if sample:
                    if young >> k & 1:
                        current.add(page)
                    check(bool(young >> k & 1) == (page in avoid), (gen, w, page, "young mismatch"))
                seen.add(page)
                marked = bool(mask >> k & 1)
                if bank is not None:
                    room = len(queues[active]) < 1536 if pooled else picked < 384
                    allowed = (page not in avoid and (window is None or page not in window)
                               and (w != 12 or j+k >= 64))
                    if older is None:
                        check(marked == (room and allowed), "anonymous mask mismatch")
                    elif allowed:
                        eligible[active].append(page)
                if marked:
                    queues[active].append(page)
                    picked += 1
        if not pooled:
            check(picked == 384, w)
        elif gen == 4 and (w == 0 or (dense and w == 12)):
            check(picked < 384, "dense offer did not constrain selection")
            print("dense first window", bank, picked)
    if older is not None:
        fills = [verify_history_queue(candidates, older, actual)
                 for candidates, actual in zip(eligible, queues)]
        if tight and renewed:
            check(fills[0] > 0 and not fills[1], ("missing inactive shortfall", fills))
        print("anonymous history fills", bank, fills)
    check(all(len(q) == 1536 for q in queues), "anonymous selection size")
    if window is not None:
        window.clear()
        window.update(current)
    return queues
