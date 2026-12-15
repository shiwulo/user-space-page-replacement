#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Verify the local KVM transcript. Never print raw perf samples."""
from pathlib import Path
import re
import sys

from check_access_pmu import verify_pmu
from check_mglru_ringd import verify_mglru_ringd

MASK = (1 << 64) - 1
SLOT = 8192


def require(condition, why):
    if not condition:
        raise ValueError(why)


def draw(candidates, seed, count):
    """Independent SplitMix64 and partial Fisher-Yates replay."""
    a = sorted(candidates)
    require(0 < count < len(a), "partial tie group")
    for i in range(count):
        bound = len(a) - i
        while True:
            seed = (seed + 0x9E3779B97F4A7C15) & MASK
            x = ((seed ^ (seed >> 30)) * 0xBF58476D1CE4E5B9) & MASK
            x = ((x ^ (x >> 27)) * 0x94D049BB133111EB) & MASK
            x ^= x >> 31
            if x >= (1 << 64) % bound:
                break
        j = i + x % bound
        a[i], a[j] = a[j], a[i]
    return a[:count]


def csv(values):
    return ",".join(map(str, values))


def transcript(path, mode):
    lines = Path(path).read_bytes().decode("ascii", errors="replace").splitlines()
    require(not any(re.search(r"BUG:|Oops:|WARNING:|Kernel panic", line)
                    for line in lines), "kernel diagnostic")
    start = [i for i, line in enumerate(lines) if line.startswith("BATCH_BOOT ")]
    require(len(start) == 1, "missing or repeated boot")
    require(not any("ACCESS_" in line for line in lines[:start[0]]), "foreign records")
    lines = lines[start[0] + 1:]
    require(lines[:1] == [f"START {mode}"] and lines[-3:] == [
        f"END {mode} 0", "BATCH_COMPLETE failed=0", "reboot: Power down"
    ], "incomplete or failed guest")
    return lines[1:-3] if mode == "access-observe" else lines[1:-2]


def pte(lines):
    low = (1 << 32) - 1
    last = 0
    it = iter(lines)
    for seq, mask in enumerate([MASK, 0, low, MASK ^ low, MASK, low], 1):
        match = re.fullmatch(
            rf"ACCESS_PTE_WINDOW source=pte seq={seq} ticks=1 tick_ns=([0-9]+)"
            rf" anon_young={mask:016x} file_young={mask:016x}", next(it, ""))
        require(match is not None, f"PTE window {seq}")
        tick = int(match[1])
        require(tick > last and (not last or tick - last < 100_000_000), "PTE time")
        if not last:
            first = tick
        last = tick
        if seq not in (4, 6):
            continue
        stale = seq == 6
        seed = 67890 if stale else 12345
        base = SLOT + (32 if stale else 0)
        slots = draw(range(base, base + 32), seed, 8)
        recent, freed = ("00", "00") if stale else ("01", "fe")
        evicted = 0 if stale else sum(1 << (s - SLOT) for s in slots[1:])
        case = "remap" if stale else "recent"
        expect = (
            rf"ACCESS_PTE_BATCH mode={case} seq={seq} seed={seed} tie=32 nominated=8 "
            rf"slots={csv(slots)} recent={recent} isolated={freed} pageout=00 "
            rf"reclaimed={freed} evicted={evicted:016x} refault={evicted.bit_count()} "
            rf"latency_ns=[1-9][0-9]* data_ok=1 rc={-116 if stale else 0}")
        require(re.fullmatch(expect, next(it, "")), f"PTE {case}")
    require(200_000_000 < last - first < 300_000_000, "PTE period")
    require(list(it) == ["ACCESS_PTE_RESULT status=verified source=pte windows=6 "
                         "period_ms=50 overflows=0 revoked=1"], "PTE completion")


def observe(lines):
    results = []
    if lines and lines[0].startswith("QEMU_PEBS_CAP "):
        lines = lines[1:]
    for disabled, alt in [(True, False), (False, False), (False, True)]:
        stop = next((i for i, line in enumerate(lines)
                     if line.startswith("ACCESS_PMU_RESULT ")), None)
        require(stop is not None, "missing PMU result")
        status = verify_pmu(lines[:stop + 1], disabled=disabled, all_loads=alt)
        reason = re.search(r" reason=(\w+)", lines[stop])[1]
        results.append(f"{status}({reason})")
        lines = lines[stop + 1:]
    pte(lines)
    return f"timer_pte=verified disabled={results[0]} pmu={results[1]} all_loads={results[2]}"


def feed_record(line, mode, epoch):
    """Cross-check the bounded counters. Hardware verification needs the raw probe."""
    require(mode in ("disabled", "auto", "all-loads"), "unknown feed mode")
    fields = ("errno samples valid invalid lost overflow used extra foreign stale outside "
              "throttled malformed").split()
    match = re.fullmatch(rf"ACCESS_FEED mode={mode} source=(pte|pebs|ibs) reason=([a-z_]+) "
                         rf"epoch={epoch}" + "".join(rf" {k}=(\d+)" for k in fields), line)
    require(match, "feed record format or epoch")
    source, reason, *values = match.groups()
    f = dict(zip(fields, map(int, values)))
    require(f["samples"] == sum(f[k] for k in ("valid", "invalid", "foreign", "stale", "outside")),
            "feed attribution")
    require(f["extra"] <= f["used"] <= min(f["valid"], 512), "feed protection")
    if mode == "disabled":
        require(source == "pte" and reason == "disabled" and not any(f.values()), "disabled feed")
    elif reason == "open_failed":
        require(source == "pte" and 0 < f["errno"] < 4096 and sum(f.values()) == f["errno"],
                "failed event open")
    elif reason in ("unsupported_vendor", "unsupported_model", "no_cpu_pmu", "no_pmu",
                    "no_mem_loads", "bad_format", "no_ibs_op", "no_ibs_swfilt"):
        require(source == "pte" and not any(f.values()), "unavailable feed")
    elif epoch in (1, 4):  # first timer and first timer after ARM
        require(source == "pte" and reason == "missing_window" and not any(f.values()),
                "uncovered interval")
    else:
        require(not any(f[k] for k in ("errno", "lost", "overflow", "foreign", "stale",
                                       "malformed", "throttled")), "incomplete feed")
        if f["valid"]:
            require(source in ("pebs", "ibs") and reason == "ok" and not f["extra"] and
                    (mode == "auto" or source == "pebs"), "unexpected hardware protection")
        else:
            expected = "no_valid_addr" if f["samples"] else "no_samples"
            require(source == "pte" and reason == expected, "missing PTE fallback")
    return reason, f


def ties(lines, mode, seed, feed=""):
    require(mode in ("access-tie-cold0", "access-tie-cold1"), "invalid tie direction")
    require(0 <= seed < 1 << 32, "seed range")
    start = SLOT + (128 if mode.endswith("1") else 0)
    candidates = set(range(start, start + 128))
    # stderr is archived before stdout. Both streams have strict ordering.
    ordered = []
    waves = []
    setup = []
    for seq in range(1, 5):
        if feed:
            require(len(lines) > len(ordered), "missing feed")
            row = lines[len(ordered)]
            reason, data = feed_record(row, feed, seq)
            setup.append((reason, data["errno"]))
            ordered.append(row)
        fresh, young = (512, 512) if seq == 1 else (0, 128)
        available = 0 if seq == 1 else len(candidates)
        ordered.append(f"ACCESS_SAMPLE source=pte epoch={seq} young={young} "
                       f"unknown={128-len(candidates)} fresh={fresh} available={available} "
                       "missed=0 gap=0 overflows=0 refaults=0")
        if seq < 3:
            continue
        n = len(candidates)
        ordered.append(f"ACCESS_TIE source=pte epoch={seq} seed={seed} type=1 "
                       f"generation=0 scanned={n} tie={n} drawn=32 nominated=32 budget=32")
        slots = draw(candidates, seed, 32)
        waves.append(slots)
        candidates.difference_update(slots)
        seed += 1
    if feed and setup[0][0] != "missing_window":
        require(len(set(setup)) == 1, "feed initialization changed")
    elif feed:
        require(all(r in ("no_samples", "no_valid_addr", "ok") for r, _ in setup[1:3])
                and setup[3] == setup[0], "feed interval changed")
    require(lines[:len(ordered)] == ordered, "timer coverage or cutoff group")
    inner = "mglru-ringd-" + mode.rsplit("-", 1)[1]
    it = iter(lines[len(ordered):])
    current = 0
    pressure = 0

    def take(prefix):
        nonlocal current, pressure
        line = next(it, "")
        if prefix == "MGLRU_RINGD_DONE ":
            current += 1
            match = re.fullmatch(rf"ACCESS_PRESSURE wave={current} pressure_ns=([1-9]\d*)", line)
            require(match, "pressure interval")
            pressure = int(match[1])
            line = next(it, "")
            require(f" slots={csv(waves[current - 1])} " in line, "seeded slot replay")
        if prefix == "MGLRU_RINGD_WAVE ":
            require(f" elapsed_ms={pressure // 1_000_000} " in line, "pressure units")
        if prefix == "MGLRU_RINGD_SUMMARY ":
            for wave, slots in enumerate(waves, 1):
                mask = sum(1 << (s - SLOT) for s in slots)
                expect = rf"ACCESS_REFAULT wave={wave} refault=32 mask={mask:064x} readback_ns=[1-9]\d*"
                require(re.fullmatch(expect, line), "readback delta")
                line = next(it, "")
        require(line.startswith(prefix), "unexpected ring record")
        if prefix == "END ":
            # The wrapper names the suite, the supervisor names the workload.
            require(line == f"END {mode} 0", "guest exit")
            return line.replace(mode, inner)
        return line

    verify_mglru_ringd(take, inner)
    require(current == 2 and next(it, None) is None, "trailing/missing records")
    return waves


def verify(mode, path, seed, feed=""):
    lines = transcript(path, mode)
    if mode == "access-observe":
        require(not feed, "unexpected feed")
        return observe(lines)
    ties(lines, mode, int(seed), feed)
    detail = ""
    if feed:
        reasons = [line.split(" reason=")[1].split()[0] for line in lines
                   if line.startswith("ACCESS_FEED ")]
        detail = f" feed={feed} epochs={','.join(reasons)}"
    return f"timer_pte=verified random_tie=verified seed={seed} confirmed=64 readback_refault=64{detail}"


if __name__ == "__main__":
    if len(sys.argv) not in (4, 5):
        raise SystemExit("usage: check_access.py MODE SERIAL SEED-OR-EMPTY [FEED]")
    try:
        print(verify(*sys.argv[1:]))
    except ValueError as exc:
        raise SystemExit(f"access verification failed: {exc}")
