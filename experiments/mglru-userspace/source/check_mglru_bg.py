#!/usr/bin/env python3
"""Verify serial output of mglru-bg-cold0 / mglru-bg-cold1 guest runs (AGY-62)."""
import re
import sys

PAGE = 4096
UP_MGLRU_PAGES = 8192
VDB_TOTAL_PAGES = 8192
TEST_PAGES = 256
HALF_PAGES = 128
TAIL_CACHE_PAGES = VDB_TOTAL_PAGES - TEST_PAGES
BATCH_MAX = 32
MAX_SAMPLES_PER_PHASE = 20

COLD0_MASK = (1 << HALF_PAGES) - 1
COLD1_MASK = COLD0_MASK << HALF_PAGES

READY_EXPECTED = (
    "MGLRU_BG_READY status=ok window=4 ring_fd=3 interval_ms=200 "
    "hold_ms=1800 swappiness=0 batch=32 slots=16384 mode=bg drain=0 drain_ms=0"
)

SETUP_RE = re.compile(
    r"MGLRU_BG_SETUP mode=(mglru-bg-cold[01]) pages=256 half=128 "
    r"tail_cache_pages=7936 batch=32 owner_cg=pagerlab daemon_cg=root "
    r"stdin_devnull=1 owner_ring_closed=1 "
    r"inactive_file_bytes=(\d+) active_file_bytes=(\d+)"
)

SAMPLE_RE = re.compile(
    r"MGLRU_BG_SAMPLE status=ok errno=0 sample=(\d+) epoch=(\d+) nid=0 "
    r"full=([01]) anon_pages=256 file_pages=256 anon_present=256 "
    r"file_present=(\d+) young=(\d+) invalidated=(\d+) tracked=(\d+) gap=0 "
    r"aged=([01]) max_seq=(\d+) min_anon=(\d+) min_file=(\d+) nr_gens=(\d+) "
    r"picks=(\d+) slots=([0-9,-]+) upm=([a-z_]+)"
)

ARMED_RE = re.compile(
    r"MGLRU_BG_ARMED status=ok errno=0 epoch=(\d+) count=(\d+) "
    r"slots=([0-9,]+) hold_ms=1800"
)

DONE_RE = re.compile(
    r"MGLRU_BG_DONE status=([a-z_]+) code=(-?\d+) epoch=(\d+) count=(\d+) "
    r"slots=([0-9,]+) isolated=0x([0-9a-f]{8}) pageout=0x([0-9a-f]{8}) "
    r"reclaimed=0x([0-9a-f]{8}) recent=0x([0-9a-f]{8}) "
    r"confirmed=(\d+) rejected=(\d+) reason=([a-z_]+)"
)

NEGCTRL_RE = re.compile(
    r"MGLRU_BG_NEGCTRL epoch=(\d+) max_events=(\d+) direct_scan=(\d+) "
    r"direct_steal=(\d+) bg_consumed=(\d+) done_status=([a-z_]+) "
    r"done_code=(-?\d+) confirmed=(\d+) rejected=(\d+) reason=([a-z_]+)"
)

ZONE_PRE_RE = re.compile(
    r"MGLRU_BG_ZONE_PRE free=(\d+) min=(\d+) low=(\d+) high=(\d+) "
    r"managed=(\d+) pre_bg_scan=(\d+) pre_direct_scan=(\d+) filler_bytes=(\d+)"
)

ZONE_RUN_RE = re.compile(
    r"MGLRU_BG_ZONE_RUN start_free=(\d+) min=(\d+) low=(\d+) high=(\d+) "
    r"end_free=(\d+) stable=([01]) scale=145"
)

KSWAPD_RE = re.compile(
    r"MGLRU_BG_KSWAPD epoch=(\d+) samples_seen=(\d+) hot_touches=(\d+) "
    r"pre_trigger_missing=(\d+) nom_cnt=(\d+) iso_cnt=(\d+) po_cnt=(\d+) "
    r"rec_cnt=(\d+) recent_cnt=(\d+) mapped_absent=(\d+) cold_absent=(\d+) "
    r"hot_absent=(\d+) anon_absent=(\d+) extra_mapped_absent=(\d+) "
    r"missed_reclaimed=(\d+) nominated=([0-9a-f]{64}) "
    r"reclaimed_bm=([0-9a-f]{64}) file_evicted=([0-9a-f]{64})"
)

MEMCG_RE = re.compile(
    r"MGLRU_BG_MEMCG cur_before=(\d+) cur_after=(\d+) max_events=(\d+) "
    r"oom=(\d+) oom_kill=(\d+) cg_pgscan=(\d+) cg_pgsteal=(\d+) "
    r"cg_pgscan_direct=(\d+) cg_pgsteal_direct=(\d+) "
    r"cg_kswapd_scan=(-?\d+) cg_kswapd_steal=(-?\d+) "
    r"native_extra_scan=(-?\d+) native_extra_steal=(-?\d+) "
    r"global_kswapd_scan=(\d+) global_direct_scan=(\d+) global_direct_steal=(\d+)"
)

EXIT_RE = re.compile(
    r"MGLRU_BG_EXIT status=ok reason=max_dones samples=(\d+) "
    r"armed=2 dones=2 canceled=1 confirmed=(\d+) rejected=(\d+) "
    r"resets=0 resyncs=0 empty_wakeups=(\d+) "
    r"charge_confirmed=(\d+) drain_runs=0 drain_confirmed=0 drain_unreclaimed=0"
)

READBACK_RE = re.compile(
    r"MGLRU_BG_READBACK file_pages_checked=256 anon_pages_checked=256 "
    r"file_resident_after=256 anon_resident_after=256 corrupt=0"
)

SUMMARY_RE = re.compile(
    r"MGLRU_BG_SUMMARY mode=(mglru-bg-cold[01]) daemon_rc=0 eof_clean=1 "
    r"max_nr_gens=(\d+) samples=(\d+) neg_direct_steal=(\d+) neg_bg_consumed=0 "
    r"kswapd_confirmed=(\d+) cg_kswapd_steal=(\d+) native_extra_steal=(\d+) "
    r"direct_scan=0 direct_steal=0 oom=0 cold_mask=([0-9a-f]{64}) "
    r"hot_mask=([0-9a-f]{64}) reclaimed_bm=([0-9a-f]{64}) "
    r"file_evicted=([0-9a-f]{64})"
)

ALLOWED_0X_PREFIXES = ("isolated=", "pageout=", "reclaimed=", "recent=")


def _check(ok, context):
    if not ok:
        raise ValueError(context)


def _check_no_addr_leak(line):
    pos = 0
    while True:
        idx = line.find("0x", pos)
        if idx < 0:
            return
        _check(
            any(line[:idx].endswith(p) for p in ALLOWED_0X_PREFIXES),
            ("unexpected 0x address leak", line),
        )
        pos = idx + 2


def _parse_cold_file_slots(slots_str, expected_count, cold_start):
    if slots_str == "-":
        _check(expected_count == 0, ("empty slots with positive count", expected_count))
        return [], 0
    parts = slots_str.split(",")
    _check(len(parts) == expected_count, (slots_str, expected_count))
    indices = []
    mask = 0
    for item in parts:
        _check(item.isascii() and item.isdigit(), item)
        slot = int(item)
        _check(
            UP_MGLRU_PAGES + cold_start <= slot < UP_MGLRU_PAGES + cold_start + HALF_PAGES,
            ("slot outside cold file half", slot, cold_start),
        )
        idx = slot - UP_MGLRU_PAGES
        bit = 1 << idx
        _check((mask & bit) == 0, ("duplicate slot in batch", slot))
        indices.append(idx)
        mask |= bit
    return indices, mask


def _consume_until_armed(take, cold_start, state):
    phase_samples = 0
    pending = None

    while True:
        line = take(("MGLRU_BG_SAMPLE ", "MGLRU_BG_ARMED "))
        _check_no_addr_leak(line)
        if line.startswith("MGLRU_BG_SAMPLE "):
            _check(pending is None, ("extra SAMPLE after picking batch", line))
            ms = SAMPLE_RE.fullmatch(line)
            _check(ms is not None, line)
            sample_idx = int(ms[1])
            epoch = int(ms[2])
            full = int(ms[3])
            file_present = int(ms[4])
            young = int(ms[5])
            invalidated = int(ms[6])
            tracked = int(ms[7])
            aged = int(ms[8])
            max_seq = int(ms[9])
            min_anon = int(ms[10])
            min_file = int(ms[11])
            nr_gens = int(ms[12])
            picks = int(ms[13])
            slots_str = ms[14]
            upm = ms[15]

            state["total_samples"] += 1
            phase_samples += 1
            _check(phase_samples <= MAX_SAMPLES_PER_PHASE, line)
            _check(
                sample_idx == state["total_samples"]
                and epoch == state["last_epoch"] + 1,
                line,
            )
            state["last_epoch"] = epoch
            _check(full == (1 if state["total_samples"] == 1 else 0), line)
            if state["total_samples"] == 1:
                _check(file_present == TEST_PAGES and invalidated == 0, line)
            _check(
                0 < file_present <= TEST_PAGES
                and tracked == TEST_PAGES + file_present
                and 2 <= nr_gens <= 4
                and max_seq - min_file + 1 == nr_gens
                and min_anon <= max_seq
                and aged in (0, 1),
                line,
            )
            if young >= HALF_PAGES:
                state["hot_young_rounds"] += 1
            state["max_nr_gens"] = max(state["max_nr_gens"], nr_gens)

            if picks == 0:
                _check(
                    slots_str == "-"
                    and upm in ("warmup", "need_aging", "no_candidate"),
                    line,
                )
            else:
                _check(1 <= picks <= BATCH_MAX and upm == "ok", line)
                indices, nom_mask = _parse_cold_file_slots(slots_str, picks, cold_start)
                pending = (epoch, picks, slots_str, indices, nom_mask)
            continue

        ma = ARMED_RE.fullmatch(line)
        _check(ma is not None and pending is not None, line)
        arm_epoch = int(ma[1])
        arm_count = int(ma[2])
        arm_slots = ma[3]
        p_epoch, p_picks, p_slots, p_indices, p_mask = pending
        _check(
            arm_epoch == p_epoch and arm_count == p_picks and arm_slots == p_slots,
            line,
        )
        return p_epoch, p_picks, p_slots, p_indices, p_mask


def verify_mglru_bg(take, mode):
    _check(mode in ("mglru-bg-cold0", "mglru-bg-cold1"), mode)
    cold1 = mode == "mglru-bg-cold1"
    cold_start = HALF_PAGES if cold1 else 0
    expected_cold_mask = COLD1_MASK if cold1 else COLD0_MASK
    expected_hot_mask = COLD0_MASK if cold1 else COLD1_MASK

    ready_line = take("MGLRU_BG_READY ")
    _check_no_addr_leak(ready_line)
    _check(ready_line == READY_EXPECTED, ready_line)

    setup_line = take("MGLRU_BG_SETUP ")
    _check_no_addr_leak(setup_line)
    mset = SETUP_RE.fullmatch(setup_line)
    _check(mset is not None and mset[1] == mode, setup_line)
    inact_bytes = int(mset[2])
    act_bytes = int(mset[3])
    _check(
        inact_bytes >= (VDB_TOTAL_PAGES - 64) * PAGE and act_bytes <= 64 * PAGE,
        setup_line,
    )

    state = {
        "total_samples": 0,
        "last_epoch": 0,
        "hot_young_rounds": 0,
        "max_nr_gens": 0,
    }

    # Wave 1: negative control (memory.max direct charge does not consume ARM_BG).
    w1_epoch, w1_picks, w1_slots, _, _ = _consume_until_armed(take, cold_start, state)
    _check(state["total_samples"] >= 3 and state["hot_young_rounds"] >= 2, "w1 warmup")

    d1_line = take("MGLRU_BG_DONE ")
    _check_no_addr_leak(d1_line)
    md1 = DONE_RE.fullmatch(d1_line)
    _check(md1 is not None, d1_line)
    _check(
        md1[1] == "canceled"
        and int(md1[2]) == -125
        and int(md1[3]) == w1_epoch
        and int(md1[4]) == w1_picks
        and md1[5] == w1_slots
        and int(md1[6], 16) == 0
        and int(md1[7], 16) == 0
        and int(md1[8], 16) == 0
        and int(md1[9], 16) == 0
        and int(md1[10]) == 0
        and int(md1[11]) == w1_picks
        and md1[12] == "timeout_cancel",
        d1_line,
    )

    neg_line = take("MGLRU_BG_NEGCTRL ")
    _check_no_addr_leak(neg_line)
    mneg = NEGCTRL_RE.fullmatch(neg_line)
    _check(mneg is not None, neg_line)
    neg_direct_steal = int(mneg[4])
    _check(
        int(mneg[1]) == w1_epoch
        and int(mneg[2]) >= 1
        and int(mneg[3]) >= neg_direct_steal >= 16
        and int(mneg[5]) == 0
        and mneg[6] == "canceled"
        and int(mneg[7]) == -125
        and int(mneg[8]) == 0
        and int(mneg[9]) == w1_picks
        and mneg[10] == "timeout_cancel",
        neg_line,
    )

    # Wave 2: attributable kswapd background reclaim consumes ARM_BG.
    w2_epoch, w2_picks, w2_slots, w2_indices, w2_nom_mask = _consume_until_armed(
        take, cold_start, state
    )

    d2_line = take("MGLRU_BG_DONE ")
    _check_no_addr_leak(d2_line)
    md2 = DONE_RE.fullmatch(d2_line)
    _check(md2 is not None, d2_line)
    d2_iso = int(md2[6], 16)
    d2_po = int(md2[7], 16)
    d2_rec = int(md2[8], 16)
    d2_recent = int(md2[9], 16)
    d2_conf = int(md2[10])
    d2_rej = int(md2[11])
    valid_mask = (1 << w2_picks) - 1
    _check(
        md2[1] == "ok"
        and int(md2[2]) == 0
        and int(md2[3]) == w2_epoch
        and int(md2[4]) == w2_picks
        and md2[5] == w2_slots
        and ((d2_iso | d2_po | d2_rec | d2_recent) & ~valid_mask) == 0
        and d2_po == 0
        and (d2_rec & ~d2_iso) == 0
        and (d2_recent & d2_rec) == 0
        and d2_conf == d2_rec.bit_count() > 0
        and d2_conf + d2_rej == w2_picks
        and md2[12] == "kswapd",
        d2_line,
    )

    expected_rec_bm = 0
    for bit_i, fidx in enumerate(w2_indices):
        if d2_rec & (1 << bit_i):
            expected_rec_bm |= 1 << fidx

    zp_line = take("MGLRU_BG_ZONE_PRE ")
    _check_no_addr_leak(zp_line)
    mzp = ZONE_PRE_RE.fullmatch(zp_line)
    _check(mzp is not None, zp_line)
    zp_free, zp_min, zp_low, zp_high, zp_managed = (int(mzp[i]) for i in range(1, 6))
    _check(
        100000 < zp_managed < 250000
        and zp_min > 0
        and zp_low > zp_min
        and zp_high > zp_low
        and zp_free > zp_min + 1024
        and int(mzp[6]) == 0
        and int(mzp[7]) == 0
        and int(mzp[8]) > 0,
        zp_line,
    )

    zr_line = take("MGLRU_BG_ZONE_RUN ")
    _check_no_addr_leak(zr_line)
    mzr = ZONE_RUN_RE.fullmatch(zr_line)
    _check(mzr is not None, zr_line)
    zr_start, zr_min, zr_low, zr_high, zr_end, zr_stable = (
        int(mzr[i]) for i in range(1, 7)
    )
    _check(
        zr_min > 0
        and zr_start > zr_min + 1024
        and zr_start < zr_low
        and zr_end >= zr_high > zr_low
        and zr_stable == 1,
        zr_line,
    )

    ks_line = take("MGLRU_BG_KSWAPD ")
    _check_no_addr_leak(ks_line)
    mks = KSWAPD_RE.fullmatch(ks_line)
    _check(mks is not None, ks_line)
    ks_nom_bm = int(mks[16], 16)
    ks_rec_bm = int(mks[17], 16)
    ks_ev_bm = int(mks[18], 16)
    _check(
        int(mks[1]) == w2_epoch
        and int(mks[2]) == state["total_samples"]
        and int(mks[3]) == state["total_samples"] + 1
        and int(mks[4]) == 0
        and int(mks[5]) == w2_picks
        and int(mks[6]) == d2_iso.bit_count()
        and int(mks[7]) == 0
        and int(mks[8]) == d2_conf
        and int(mks[9]) == d2_recent.bit_count()
        and ks_nom_bm == w2_nom_mask
        and ks_rec_bm == expected_rec_bm
        and (ks_rec_bm & ~ks_ev_bm) == 0
        and int(mks[15]) == 0
        and int(mks[10]) == ks_ev_bm.bit_count()
        and int(mks[11]) == (ks_ev_bm & expected_cold_mask).bit_count()
        and int(mks[12]) == (ks_ev_bm & expected_hot_mask).bit_count() == 0
        and int(mks[13]) == 0
        and int(mks[14]) == (ks_ev_bm & ~ks_rec_bm).bit_count(),
        ks_line,
    )

    mc_line = take("MGLRU_BG_MEMCG ")
    _check_no_addr_leak(mc_line)
    mmc = MEMCG_RE.fullmatch(mc_line)
    _check(mmc is not None, mc_line)
    cur_before = int(mmc[1])
    cur_after = int(mmc[2])
    max_ev = int(mmc[3])
    oom = int(mmc[4])
    oom_kill = int(mmc[5])
    cg_pgscan = int(mmc[6])
    cg_pgsteal = int(mmc[7])
    cg_dscan = int(mmc[8])
    cg_dsteal = int(mmc[9])
    cg_kscan = int(mmc[10])
    cg_ksteal = int(mmc[11])
    extra_scan = int(mmc[12])
    extra_steal = int(mmc[13])
    g_kscan = int(mmc[14])
    g_dscan = int(mmc[15])
    g_dsteal = int(mmc[16])
    _check(
        cur_before > cur_after > 0
        and max_ev == 0
        and oom == 0
        and oom_kill == 0
        and cg_dscan == 0
        and cg_dsteal == 0
        and g_dscan == 0
        and g_dsteal == 0
        and cg_kscan == cg_pgscan >= d2_iso.bit_count()
        and cg_ksteal == cg_pgsteal >= d2_conf
        and extra_scan == cg_kscan - d2_iso.bit_count() >= 0
        and extra_steal == cg_ksteal - d2_conf >= 0
        and g_kscan >= d2_conf,
        mc_line,
    )

    ex_line = take("MGLRU_BG_EXIT ")
    _check_no_addr_leak(ex_line)
    mex = EXIT_RE.fullmatch(ex_line)
    _check(mex is not None, ex_line)
    _check(
        int(mex[1]) == state["total_samples"]
        and int(mex[2]) == d2_conf
        and int(mex[3]) == w1_picks + d2_rej
        and int(mex[4]) <= 64
        and int(mex[5]) == d2_conf,
        ex_line,
    )

    rb_line = take("MGLRU_BG_READBACK ")
    _check_no_addr_leak(rb_line)
    _check(READBACK_RE.fullmatch(rb_line) is not None, rb_line)

    sum_line = take("MGLRU_BG_SUMMARY ")
    _check_no_addr_leak(sum_line)
    msum = SUMMARY_RE.fullmatch(sum_line)
    _check(msum is not None and msum[1] == mode, sum_line)
    _check(
        int(msum[2]) == state["max_nr_gens"] >= 3
        and int(msum[3]) == state["total_samples"]
        and int(msum[4]) == neg_direct_steal
        and int(msum[5]) == d2_conf
        and int(msum[6]) == cg_ksteal
        and int(msum[7]) == extra_steal
        and int(msum[8], 16) == expected_cold_mask
        and int(msum[9], 16) == expected_hot_mask
        and int(msum[10], 16) == ks_rec_bm
        and int(msum[11], 16) == ks_ev_bm,
        sum_line,
    )

    _check(take("END ") == f"END {mode} 0", mode)


def _run_cli(stream, mode):
    _check(mode in ("mglru-bg-cold0", "mglru-bg-cold1"), mode)
    lines = [ln.rstrip("\r\n") for ln in stream]
    for ln in lines:
        _check(not re.search(r"BUG:|WARNING:|Oops:|Kernel panic", ln), ln)

    records = iter(
        ln
        for ln in lines
        if ln in ("START", "END")
        or ln.startswith(
            ("START ", "START\t", "MGLRU_", "END ", "END\t", "BATCH_COMPLETE")
        )
    )

    def take(prefix):
        ln = next(records, None)
        _check(ln is not None and ln.startswith(prefix), (prefix, ln))
        return ln

    _check(take("START ") == f"START {mode}", mode)
    verify_mglru_bg(take, mode)
    _check(take("BATCH_COMPLETE ") == "BATCH_COMPLETE failed=0", "batch complete")
    extra = next(records, None)
    _check(extra is None, ("unexpected extra record", extra))


def _synth_valid_lines(mode, extra_cold_bit=False):
    cold1 = mode == "mglru-bg-cold1"
    c0 = HALF_PAGES if cold1 else 0
    cold_mask = COLD1_MASK if cold1 else COLD0_MASK
    hot_mask = COLD0_MASK if cold1 else COLD1_MASK

    w1_slots = [UP_MGLRU_PAGES + c0 + i for i in range(32)]
    w2_slots = [UP_MGLRU_PAGES + c0 + 32 + i for i in range(32)]
    w1_str = ",".join(str(s) for s in w1_slots)
    w2_str = ",".join(str(s) for s in w2_slots)

    nom_bm = 0
    for i in range(32):
        nom_bm |= 1 << (c0 + 32 + i)
    rec_bm = nom_bm
    ev_bm = rec_bm | ((1 << (c0 + 99)) if extra_cold_bit else 0)
    extra_mapped = 1 if extra_cold_bit else 0

    return [
        "[    0.100000] Linux version 7.0.14 (guest boot noise allowed)",
        f"START {mode}",
        READY_EXPECTED,
        (
            f"MGLRU_BG_SETUP mode={mode} pages=256 half=128 tail_cache_pages=7936 "
            "batch=32 owner_cg=pagerlab daemon_cg=root stdin_devnull=1 "
            "owner_ring_closed=1 inactive_file_bytes=33554432 active_file_bytes=0"
        ),
        (
            "MGLRU_BG_SAMPLE status=ok errno=0 sample=1 epoch=1 nid=0 full=1 "
            "anon_pages=256 file_pages=256 anon_present=256 file_present=256 "
            "young=512 invalidated=0 tracked=512 gap=0 aged=0 max_seq=3 "
            "min_anon=0 min_file=0 nr_gens=4 picks=0 slots=- upm=warmup"
        ),
        (
            "MGLRU_BG_SAMPLE status=ok errno=0 sample=2 epoch=2 nid=0 full=0 "
            "anon_pages=256 file_pages=256 anon_present=256 file_present=256 "
            "young=128 invalidated=0 tracked=512 gap=0 aged=0 max_seq=3 "
            "min_anon=0 min_file=0 nr_gens=4 picks=0 slots=- upm=warmup"
        ),
        (
            "MGLRU_BG_SAMPLE status=ok errno=0 sample=3 epoch=3 nid=0 full=0 "
            "anon_pages=256 file_pages=256 anon_present=256 file_present=256 "
            "young=128 invalidated=0 tracked=512 gap=0 aged=0 max_seq=3 "
            f"min_anon=0 min_file=0 nr_gens=4 picks=32 slots={w1_str} upm=ok"
        ),
        f"MGLRU_BG_ARMED status=ok errno=0 epoch=3 count=32 slots={w1_str} hold_ms=1800",
        (
            f"MGLRU_BG_DONE status=canceled code=-125 epoch=3 count=32 slots={w1_str} "
            "isolated=0x00000000 pageout=0x00000000 reclaimed=0x00000000 "
            "recent=0x00000000 confirmed=0 rejected=32 reason=timeout_cancel"
        ),
        (
            "MGLRU_BG_NEGCTRL epoch=3 max_events=2 direct_scan=48 direct_steal=40 "
            "bg_consumed=0 done_status=canceled done_code=-125 confirmed=0 "
            "rejected=32 reason=timeout_cancel"
        ),
        (
            "MGLRU_BG_SAMPLE status=ok errno=0 sample=4 epoch=4 nid=0 full=0 "
            "anon_pages=256 file_pages=256 anon_present=256 file_present=256 "
            "young=128 invalidated=0 tracked=512 gap=0 aged=0 max_seq=3 "
            f"min_anon=0 min_file=0 nr_gens=4 picks=32 slots={w2_str} upm=ok"
        ),
        f"MGLRU_BG_ARMED status=ok errno=0 epoch=4 count=32 slots={w2_str} hold_ms=1800",
        (
            f"MGLRU_BG_DONE status=ok code=0 epoch=4 count=32 slots={w2_str} "
            "isolated=0xffffffff pageout=0x00000000 reclaimed=0xffffffff "
            "recent=0x00000000 confirmed=32 rejected=0 reason=kswapd"
        ),
        (
            "MGLRU_BG_ZONE_PRE free=3045 min=1024 low=1209 high=1394 managed=184000 "
            "pre_bg_scan=0 pre_direct_scan=0 filler_bytes=708837376"
        ),
        (
            "MGLRU_BG_ZONE_RUN start_free=3045 min=1024 low=3692 high=6360 "
            "end_free=6520 stable=1 scale=145"
        ),
        (
            "MGLRU_BG_KSWAPD epoch=4 samples_seen=4 hot_touches=5 "
            f"pre_trigger_missing=0 nom_cnt=32 iso_cnt=32 po_cnt=0 rec_cnt=32 "
            f"recent_cnt=0 mapped_absent={32 + extra_mapped} "
            f"cold_absent={32 + extra_mapped} hot_absent=0 anon_absent=0 "
            f"extra_mapped_absent={extra_mapped} missed_reclaimed=0 "
            f"nominated={nom_bm:064x} reclaimed_bm={rec_bm:064x} "
            f"file_evicted={ev_bm:064x}"
        ),
        (
            "MGLRU_BG_MEMCG cur_before=34406400 cur_after=25395200 max_events=0 "
            "oom=0 oom_kill=0 cg_pgscan=2240 cg_pgsteal=2200 cg_pgscan_direct=0 "
            "cg_pgsteal_direct=0 cg_kswapd_scan=2240 cg_kswapd_steal=2200 "
            "native_extra_scan=2208 native_extra_steal=2168 "
            "global_kswapd_scan=2300 global_direct_scan=0 global_direct_steal=0"
        ),
        (
            "MGLRU_BG_EXIT status=ok reason=max_dones samples=4 armed=2 dones=2 "
            "canceled=1 confirmed=32 rejected=32 resets=0 resyncs=0 "
            "empty_wakeups=1 charge_confirmed=32 drain_runs=0 "
            "drain_confirmed=0 drain_unreclaimed=0"
        ),
        (
            "MGLRU_BG_READBACK file_pages_checked=256 anon_pages_checked=256 "
            "file_resident_after=256 anon_resident_after=256 corrupt=0"
        ),
        (
            f"MGLRU_BG_SUMMARY mode={mode} daemon_rc=0 eof_clean=1 max_nr_gens=4 "
            "samples=4 neg_direct_steal=40 neg_bg_consumed=0 kswapd_confirmed=32 "
            "cg_kswapd_steal=2200 native_extra_steal=2168 direct_scan=0 "
            f"direct_steal=0 oom=0 cold_mask={cold_mask:064x} "
            f"hot_mask={hot_mask:064x} reclaimed_bm={rec_bm:064x} "
            f"file_evicted={ev_bm:064x}"
        ),
        f"END {mode} 0",
        "BATCH_COMPLETE failed=0",
    ]


def _expect_cli_fail(lines, mode="mglru-bg-cold0", desc=""):
    failed = False
    try:
        _run_cli(lines, mode)
    except ValueError:
        failed = True
    _check(failed, ("expected _run_cli rejection", desc))


def _run_selftest():
    checks = 0
    for mode in ("mglru-bg-cold0", "mglru-bg-cold1"):
        for extra in (False, True):
            lines = _synth_valid_lines(mode, extra_cold_bit=extra)
            _run_cli(lines, mode)
            checks += 1

    base = _synth_valid_lines("mglru-bg-cold0")
    mutations = [
        (2, "mode=bg", "mode=file"),
        (3, "owner_cg=pagerlab", "owner_cg=bad"),
        (7, "8192,", "8350,"),  # hot slot nominated in cold0
        (8, "reason=timeout_cancel", "reason=kswapd"),
        (9, "bg_consumed=0", "bg_consumed=1"),
        (12, "reason=kswapd", "reason=charge"),
        (12, "reclaimed=0xffffffff", "reclaimed=0x00000000"),
        (13, "pre_direct_scan=0", "pre_direct_scan=4"),
        (14, "stable=1", "stable=0"),
        (15, "hot_absent=0", "hot_absent=1"),
        (15, "missed_reclaimed=0", "missed_reclaimed=1"),
        (16, "cg_pgscan_direct=0", "cg_pgscan_direct=8"),
        (16, "oom=0", "oom=1"),
        (18, "corrupt=0", "corrupt=1"),
        (19, " samples=4 ", " samples=4 leak=0xdeadbeef "),
        (20, "END mglru-bg-cold0 0", "END mglru-bg-cold0 1"),
        (21, "BATCH_COMPLETE failed=0", "BATCH_COMPLETE failed=1"),
    ]
    for line_no, old_s, new_s in mutations:
        tampered = list(base)
        _check(old_s in tampered[line_no], (line_no, old_s))
        tampered[line_no] = tampered[line_no].replace(old_s, new_s, 1)
        _expect_cli_fail(tampered, "mglru-bg-cold0", f"{line_no}:{old_s}->{new_s}")
        checks += 1

    # Structural & kernel-oops negative cases on standalone _run_cli:
    # 1. Missing START
    _expect_cli_fail([ln for ln in base if not ln.startswith("START ")], desc="no START")
    checks += 1
    # 2. Wrong START mode
    _expect_cli_fail(
        [ln.replace("START mglru-bg-cold0", "START mglru-bg-cold1") for ln in base],
        desc="wrong START mode",
    )
    checks += 1
    # 3. Duplicate START
    _expect_cli_fail([base[0], base[1]] + base[1:], desc="duplicate START")
    checks += 1
    # 4. Extra verbose / unexpected MGLRU_ line in the middle
    _expect_cli_fail(
        base[:5] + ["MGLRU_BG_DEBUG extra=1"] + base[5:], desc="extra MGLRU_ line"
    )
    checks += 1
    # 5. Fixture failure line MGLRU_BG_FAIL
    _expect_cli_fail(
        base[:10] + ["MGLRU_BG_FAIL reason=boom errno=22"] + base[10:],
        desc="MGLRU_BG_FAIL",
    )
    checks += 1
    # 6. Missing BATCH_COMPLETE
    _expect_cli_fail(base[:-1], desc="missing BATCH_COMPLETE")
    checks += 1
    # 7. Trailing extra record after BATCH_COMPLETE
    _expect_cli_fail(base + ["END mglru-bg-cold0 0"], desc="trailing extra END")
    checks += 1
    # 8. Kernel BUG: / WARNING: / Oops: / Kernel panic anywhere in stream
    for bad_kern in (
        "[    1.234567] BUG: sleeping function called from invalid context",
        "[    1.234567] WARNING: CPU: 0 PID: 42 at mm/vmscan.c:123",
        "[    1.234567] Oops: 0002 [#1] PREEMPT SMP",
        "[    1.234567] Kernel panic - not syncing: Fatal exception",
    ):
        _expect_cli_fail([bad_kern] + base, desc=bad_kern)
        checks += 1

    print(f"check_mglru_bg selftest: {checks} checks, 0 failures")


if __name__ == "__main__":
    if len(sys.argv) == 2 and sys.argv[1] == "--selftest":
        _run_selftest()
    elif len(sys.argv) == 2 and sys.argv[1] in ("mglru-bg-cold0", "mglru-bg-cold1"):
        _run_cli(sys.stdin, sys.argv[1])
        print(f"verified {sys.argv[1]} OK")
    elif len(sys.argv) == 3:
        with open(sys.argv[2], "r", encoding="utf-8", errors="replace") as fh:
            _run_cli(fh, sys.argv[1])
        print(f"verified {sys.argv[1]} OK")
    else:
        raise SystemExit(
            "usage: check_mglru_bg.py --selftest | <mglru-bg-cold0|mglru-bg-cold1> [serial.raw]"
        )
