#!/usr/bin/env python3
"""Verify serial output of mglru-swap-cold0 / mglru-swap-cold1 / mglru-swap-noswap."""
import copy
import re
import sys

PAGE = 4096
UP_MGLRU_PAGES = 8192
TEST_PAGES = 256
HALF_PAGES = 128
PRESSURE_PAGES = 512
BATCH = 32
INTERVAL_MS = 250
SWAPPINESS = 201
HOLD_MS = 2000
DRAIN_MS = 300
READBACK_SETTLE_MS = 2400
TRIGGER_TIMEOUT_MS = 8000
MAX_SAMPLES_PER_WAVE = 16
EXPECTED_HOT_YOUNG = HALF_PAGES + TEST_PAGES

FULL_MASK = (1 << TEST_PAGES) - 1
COLD0_MASK = (1 << HALF_PAGES) - 1
COLD1_MASK = COLD0_MASK << HALF_PAGES

READY_EXPECTED = (
    "MGLRU_SWAP_READY status=ok window=4 ring_fd=3 interval_ms=250 "
    "hold_ms=2000 swappiness=201 batch=32 slots=16384 mode=anon drain=1 drain_ms=300"
)

ALLOWED_0X_PREFIXES = ("isolated=", "pageout=", "reclaimed=", "recent=")

SAMPLE_RE = re.compile(
    r"MGLRU_SWAP_SAMPLE status=ok errno=0 sample=(\d+) epoch=(\d+) nid=0 "
    r"full=([01]) anon_pages=256 file_pages=256 anon_present=256 "
    r"file_present=256 young=(\d+) invalidated=0 tracked=512 gap=0 "
    r"aged=([01]) max_seq=(\d+) min_anon=(\d+) min_file=(\d+) nr_gens=(\d+) "
    r"picks=(\d+) slots=([0-9,-]+) upm=([a-z_]+)"
)

ARMED_RE = re.compile(
    r"MGLRU_SWAP_ARMED status=(ok|arm_error) errno=(\d+) epoch=(\d+) count=32 "
    r"slots=([0-9,]+) hold_ms=2000"
)

DONE_RE = re.compile(
    r"MGLRU_SWAP_DONE status=([a-z_]+) code=(-?\d+) epoch=(\d+) count=32 "
    r"slots=([0-9,]+) isolated=0x([0-9a-f]{8}) pageout=0x([0-9a-f]{8}) "
    r"reclaimed=0x([0-9a-f]{8}) recent=0x([0-9a-f]{8}) "
    r"confirmed=(\d+) rejected=(\d+) reason=([a-z_]+) "
    r"pending=(\d+) pageout_unreclaimed=(\d+)"
)

DRAIN_RE = re.compile(
    r"MGLRU_SWAP_DRAIN status=([a-z_]+) code=(-?\d+) epoch=(\d+) count=(\d+) "
    r"slots=([0-9,-]+) isolated=0x([0-9a-f]{8}) pageout=0x([0-9a-f]{8}) "
    r"reclaimed=0x([0-9a-f]{8}) recent=0x([0-9a-f]{8}) "
    r"charge_confirmed=(\d+) drain_confirmed=(\d+) unreclaimed=(\d+) "
    r"rejected=(\d+) reason=([a-z_]+)"
)

STAGE_RE = re.compile(
    r"MGLRU_SWAP_STAGE stage=(baseline|unarmed|armed|charge_done|drain_done|readback) "
    r"skipped=([01]) anon_present=(\d+) anon_swapped=(\d+) anon_unmapped=(\d+) "
    r"anon_mincore=(\d+) file_present=(\d+) file_swapped=(\d+) file_unmapped=(\d+) "
    r"file_mincore=(\d+) mem_cur=(\d+) swap_cur=(\d+) swapcached=(\d+) "
    r"pswpout=(\d+) pswpin=(\d+) swpout_zero=(\d+) pgscan=(\d+) pgsteal=(\d+) "
    r"pgscan_direct=(\d+) pgsteal_direct=(\d+) max_events=(\d+) oom=(\d+) "
    r"oom_kill=(\d+) anon_pres_bm=([0-9a-f]{64}) anon_swap_bm=([0-9a-f]{64}) "
    r"anon_unmap_bm=([0-9a-f]{64}) anon_cache_bm=([0-9a-f]{64}) "
    r"file_pres_bm=([0-9a-f]{64}) file_cache_bm=([0-9a-f]{64})"
)

EXIT_RE = re.compile(
    r"MGLRU_SWAP_EXIT status=([a-z_]+) reason=([a-z_]+) samples=(\d+) "
    r"armed=(\d+) dones=(\d+) canceled=(\d+) confirmed=(\d+) rejected=(\d+) "
    r"resets=(\d+) resyncs=(\d+) empty_wakeups=(\d+)(?: unsettled=(\d+))? "
    r"charge_confirmed=(\d+) drain_runs=(\d+) drain_confirmed=(\d+) "
    r"drain_unreclaimed=(\d+)"
)

ATTRIB_RE = re.compile(
    r"MGLRU_SWAP_ATTRIB mode=(mglru-swap-(?:cold0|cold1|noswap)) epoch=(\d+) "
    r"arm_ok=([01]) arm_errno=(\d+) done_code=(-?\d+) drain_ran=([01]) "
    r"drain_status=([a-z_]+) drain_code=(-?\d+) drain_achieved=([01]) "
    r"nom_cnt=(\d+) charge_iso=(\d+) charge_pageout=(\d+) charge_reclaimed=(\d+) "
    r"charge_pending=(\d+) charge_recent=(\d+) drain_candidates=(\d+) "
    r"drain_iso=(\d+) drain_reclaimed=(\d+) drain_unreclaimed=(\d+) "
    r"policy_confirmed=(\d+) policy_cached_charge=(\d+) policy_cached_final=(\d+) "
    r"native_freed_pending=(\d+) native_anon_swapped=(\d+) "
    r"native_anon_evicted=(\d+) native_anon_cached=(\d+) "
    r"native_file_evicted=(\d+) cold_anon_swapped=(\d+) hot_anon_swapped=(\d+) "
    r"cold_anon_evicted=(\d+) hot_anon_evicted=(\d+) "
    r"nominated_bm=([0-9a-f]{64}) charge_po_bm=([0-9a-f]{64}) "
    r"charge_rec_bm=([0-9a-f]{64}) drain_rec_bm=([0-9a-f]{64}) "
    r"policy_cached_bm=([0-9a-f]{64}) native_anon_swap_bm=([0-9a-f]{64}) "
    r"native_file_ev_bm=([0-9a-f]{64})"
)

MEMCG_RE = re.compile(
    r"MGLRU_SWAP_MEMCG mode=(mglru-swap-(?:cold0|cold1|noswap)) "
    r"swap_enabled=([01]) triggered=([01]) pages_written=(\d+) elapsed_ms=(\d+) "
    r"cur_before=(\d+) limit=(\d+) cur_charge=(\d+) cur_drain=(\d+) "
    r"swap_charge=(\d+) swap_drain=(\d+) swapcached_charge=(\d+) "
    r"swapcached_drain=(\d+) pswpout_charge=(\d+) pswpout_drain=(\d+) "
    r"pswpin_drain=(\d+) swpout_zero_drain=(\d+) setup_max=(\d+) "
    r"setup_steal=(\d+) max_events=(\d+) oom=(\d+) oom_kill=(\d+) "
    r"pgscan=(\d+) pgsteal=(\d+) pgscan_direct=(\d+) pgsteal_direct=(\d+) "
    r"bg_scan=(-?\d+) bg_steal=(-?\d+) native_steal_extra=(-?\d+)"
)

SUMMARY_RE = re.compile(
    r"MGLRU_SWAP_SUMMARY mode=(mglru-swap-(?:cold0|cold1|noswap)) "
    r"swap_enabled=([01]) daemon_rc=(-?\d+) eof_clean=([01]) unsettled=(\d+) "
    r"samples=(\d+) hot_touches=(\d+) max_nr_gens=(\d+) policy_confirmed=(\d+) "
    r"charge_confirmed=(\d+) drain_confirmed=(\d+) drain_unreclaimed=(\d+) "
    r"drain_achieved=([01]) policy_cached_final=(\d+) native_freed_pending=(\d+) "
    r"native_anon_swapped=(\d+) native_file_evicted=(\d+) "
    r"cold_anon_swapped=(\d+) hot_anon_swapped=(\d+) "
    r"cold_mask=([0-9a-f]{64}) hot_mask=([0-9a-f]{64}) "
    r"data_ok=([01]) pressure_ok=([01]) post_resident=([01]) "
    r"oom=(\d+) oom_kill=(\d+) settle_ms=(?P<settle_ms>\d+) "
    r"settle_wait_us=(?P<wait_us>\d+) pswpin_settled=(?P<pswpin>\d+)"
)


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


def _parse_cold_anon_slots(slots_str, expected_count, cold_start):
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
            cold_start <= slot < cold_start + HALF_PAGES and slot < TEST_PAGES,
            ("anon slot escaped cold half", slot, cold_start),
        )
        bit = 1 << slot
        _check((mask & bit) == 0, ("duplicate slot in batch", slot))
        indices.append(slot)
        mask |= bit
    return indices, mask


def _parse_stage(line, expected_stage):
    _check_no_addr_leak(line)
    m = STAGE_RE.fullmatch(line)
    _check(m is not None and m[1] == expected_stage, (expected_stage, line))
    st = {
        "stage": m[1],
        "skipped": int(m[2]),
        "anon_present": int(m[3]),
        "anon_swapped": int(m[4]),
        "anon_unmapped": int(m[5]),
        "anon_mincore": int(m[6]),
        "file_present": int(m[7]),
        "file_swapped": int(m[8]),
        "file_unmapped": int(m[9]),
        "file_mincore": int(m[10]),
        "mem_cur": int(m[11]),
        "swap_cur": int(m[12]),
        "swapcached": int(m[13]),
        "pswpout": int(m[14]),
        "pswpin": int(m[15]),
        "swpout_zero": int(m[16]),
        "pgscan": int(m[17]),
        "pgsteal": int(m[18]),
        "pgscan_direct": int(m[19]),
        "pgsteal_direct": int(m[20]),
        "max_events": int(m[21]),
        "oom": int(m[22]),
        "oom_kill": int(m[23]),
        "anon_pres_bm": int(m[24], 16),
        "anon_swap_bm": int(m[25], 16),
        "anon_unmap_bm": int(m[26], 16),
        "anon_cache_bm": int(m[27], 16),
        "file_pres_bm": int(m[28], 16),
        "file_cache_bm": int(m[29], 16),
    }

    # Universal per-page PTE partition and mincore consistency invariants.
    _check(
        st["anon_pres_bm"].bit_count() == st["anon_present"]
        and st["anon_swap_bm"].bit_count() == st["anon_swapped"]
        and st["anon_unmap_bm"].bit_count() == st["anon_unmapped"]
        and st["anon_cache_bm"].bit_count() == st["anon_mincore"]
        and st["file_pres_bm"].bit_count() == st["file_present"]
        and st["file_cache_bm"].bit_count() == st["file_mincore"],
        ("stage popcount mismatch", line),
    )
    _check(
        (st["anon_pres_bm"] & st["anon_swap_bm"]) == 0
        and (st["anon_pres_bm"] & st["anon_unmap_bm"]) == 0
        and (st["anon_swap_bm"] & st["anon_unmap_bm"]) == 0
        and (st["anon_pres_bm"] | st["anon_swap_bm"] | st["anon_unmap_bm"]) == FULL_MASK
        and st["anon_unmap_bm"] == 0
        and (st["anon_pres_bm"] & ~st["anon_cache_bm"]) == 0,
        ("anon PTE partition or mincore invariant violated", line),
    )
    _check(
        st["file_swapped"] == 0
        and st["file_present"] + st["file_unmapped"] == TEST_PAGES
        and (st["file_pres_bm"] & ~st["file_cache_bm"]) == 0,
        ("file PTE/mincore invariant violated", line),
    )
    _check(
        st["mem_cur"] > 0
        and st["swap_cur"] % PAGE == 0
        and st["swapcached"] % PAGE == 0
        and st["oom"] == 0
        and st["oom_kill"] == 0,
        ("stage memcg basic invariant violated", line),
    )
    return st


def _check_pre_pressure_stage(st, line):
    _check(
        st["skipped"] == 0
        and st["anon_pres_bm"] == FULL_MASK
        and st["anon_swap_bm"] == 0
        and st["anon_unmap_bm"] == 0
        and st["anon_cache_bm"] == FULL_MASK
        and st["file_pres_bm"] == FULL_MASK
        and st["file_unmapped"] == 0
        and st["file_cache_bm"] == FULL_MASK
        and st["swap_cur"] == 0
        and st["swapcached"] == 0
        and st["pswpout"] == 0
        and st["pswpin"] == 0
        and st["swpout_zero"] == 0
        and st["pgsteal_direct"] == 0
        and st["max_events"] == 0,
        ("pre-pressure stage mutated", line),
    )


def verify_mglru_swap(take, mode):
    _check(
        mode in ("mglru-swap-cold0", "mglru-swap-cold1", "mglru-swap-noswap"),
        mode,
    )
    cold1 = mode == "mglru-swap-cold1"
    swap_enabled = 0 if mode == "mglru-swap-noswap" else 1
    cold_start = HALF_PAGES if cold1 else 0
    hot_start = 0 if cold1 else HALF_PAGES
    expected_cold_mask = COLD1_MASK if cold1 else COLD0_MASK
    expected_hot_mask = COLD0_MASK if cold1 else COLD1_MASK

    ready_line = take("MGLRU_SWAP_READY ")
    _check_no_addr_leak(ready_line)
    _check(ready_line == READY_EXPECTED, ready_line)

    setup_line = take("MGLRU_SWAP_SETUP ")
    _check_no_addr_leak(setup_line)
    expected_setup = (
        f"MGLRU_SWAP_SETUP mode={mode} swap_enabled={swap_enabled} pages=256 "
        f"half=128 waves=1 batch=32 interval_ms=250 hold_ms=2000 drain_ms=300 "
        f"anon_slots=0..255 cold_slots={cold_start}..{cold_start + HALF_PAGES - 1} "
        f"hot_slots={hot_start}..{hot_start + HALF_PAGES - 1} "
        f"file_slots=8192..8447 owner_cg=pagerlab daemon_cg=root "
        f"stdin_devnull=1 owner_ring_closed=1 nonzero_init=1"
    )
    _check(setup_line == expected_setup, setup_line)

    base_line = take("MGLRU_SWAP_STAGE ")
    st_base = _parse_stage(base_line, "baseline")
    _check_pre_pressure_stage(st_base, base_line)

    total_samples = 0
    last_epoch = 0
    hot_young_rounds = 0
    max_nr_gens = 0
    st_unarmed = None
    pending_epoch = None
    pending_slots = None
    nom_indices = []
    nominated_bm = 0
    arm_ok = 0
    arm_errno = 0

    while True:
        line = take(("MGLRU_SWAP_SAMPLE ", "MGLRU_SWAP_ARMED "))
        _check_no_addr_leak(line)
        if line.startswith("MGLRU_SWAP_SAMPLE "):
            _check(pending_epoch is None, ("extra SAMPLE after picking batch", line))
            ms = SAMPLE_RE.fullmatch(line)
            _check(ms is not None, line)
            sample_idx = int(ms[1])
            epoch = int(ms[2])
            full = int(ms[3])
            young = int(ms[4])
            aged = int(ms[5])
            max_seq = int(ms[6])
            min_anon = int(ms[7])
            min_file = int(ms[8])
            nr_gens = int(ms[9])
            picks = int(ms[10])
            slots_str = ms[11]
            upm = ms[12]

            total_samples += 1
            _check(total_samples <= MAX_SAMPLES_PER_WAVE, line)
            _check(sample_idx == total_samples and epoch == last_epoch + 1, line)
            last_epoch = epoch

            _check(full == (1 if total_samples == 1 else 0), line)
            _check(
                2 <= nr_gens <= 4
                and max_seq >= min_anon
                and max_seq - min_anon + 1 == nr_gens
                and min_file <= max_seq
                and aged in (0, 1),
                line,
            )
            max_nr_gens = max(max_nr_gens, nr_gens)

            if total_samples == 1:
                _check(
                    upm == "warmup" and picks == 0 and slots_str == "-" and young > 0,
                    line,
                )
            elif total_samples == 2:
                _check(
                    upm == "warmup"
                    and picks == 0
                    and slots_str == "-"
                    and young == EXPECTED_HOT_YOUNG,
                    line,
                )
                hot_young_rounds += 1
                unarmed_line = take("MGLRU_SWAP_STAGE ")
                st_unarmed = _parse_stage(unarmed_line, "unarmed")
                _check_pre_pressure_stage(st_unarmed, unarmed_line)
            else:
                _check(young == EXPECTED_HOT_YOUNG, line)
                hot_young_rounds += 1
                if picks > 0:
                    _check(picks == BATCH and upm == "ok", line)
                    nom_indices, nominated_bm = _parse_cold_anon_slots(
                        slots_str, BATCH, cold_start
                    )
                    pending_epoch = epoch
                    pending_slots = slots_str
                else:
                    _check(
                        slots_str == "-" and upm in ("need_aging", "no_candidate"),
                        line,
                    )
            continue

        ma = ARMED_RE.fullmatch(line)
        _check(ma is not None, line)
        arm_status = ma[1]
        arm_errno = int(ma[2])
        arm_epoch = int(ma[3])
        arm_slots = ma[4]
        _check(
            st_unarmed is not None
            and pending_epoch is not None
            and arm_epoch == pending_epoch
            and arm_slots == pending_slots
            and total_samples >= 4
            and hot_young_rounds >= 3,
            line,
        )
        if arm_status == "ok":
            _check(arm_errno == 0, line)
            arm_ok = 1
        else:
            _check(not swap_enabled and arm_errno > 0, line)
            arm_ok = 0
        break

    armed_stage_line = take("MGLRU_SWAP_STAGE ")
    st_armed = _parse_stage(armed_stage_line, "armed")
    _check_pre_pressure_stage(st_armed, armed_stage_line)

    done_code = -1
    done_status = "none"
    done_reason = "none"
    done_iso = done_po = done_rec = done_recent = 0
    done_confirmed = done_rejected = done_pending = done_po_unrec = 0
    charge_iso_bm = charge_po_bm = charge_rec_bm = charge_pend_bm = 0
    charge_recent_bm = 0

    if arm_ok:
        done_line = take("MGLRU_SWAP_DONE ")
        _check_no_addr_leak(done_line)
        md = DONE_RE.fullmatch(done_line)
        _check(md is not None, done_line)
        done_status = md[1]
        done_code = int(md[2])
        done_epoch = int(md[3])
        done_slots = md[4]
        done_iso = int(md[5], 16)
        done_po = int(md[6], 16)
        done_rec = int(md[7], 16)
        done_recent = int(md[8], 16)
        done_confirmed = int(md[9])
        done_rejected = int(md[10])
        done_reason = md[11]
        done_pending = int(md[12])
        done_po_unrec = int(md[13])

        _check(done_epoch == pending_epoch and done_slots == pending_slots, done_line)
        if done_code == 0:
            _check(
                done_status == "ok"
                and (done_rec & ~done_iso) == 0
                and (done_po & ~done_iso) == 0
                and done_confirmed == done_rec.bit_count()
                and done_po_unrec == (done_po & ~done_rec).bit_count()
                and done_pending == done_po_unrec
                and done_rejected == BATCH - done_confirmed - done_pending,
                done_line,
            )
            for bit_pos, aidx in enumerate(nom_indices):
                bit = 1 << bit_pos
                if done_iso & bit:
                    charge_iso_bm |= 1 << aidx
                if done_po & bit:
                    charge_po_bm |= 1 << aidx
                if done_rec & bit:
                    charge_rec_bm |= 1 << aidx
                if (done_po & ~done_rec) & bit:
                    charge_pend_bm |= 1 << aidx
                if done_recent & bit:
                    charge_recent_bm |= 1 << aidx
        else:
            _check(
                done_status != "ok"
                and done_iso == 0
                and done_po == 0
                and done_rec == 0
                and done_recent == 0
                and done_confirmed == 0
                and done_pending == 0
                and done_po_unrec == 0
                and done_rejected == BATCH,
                done_line,
            )

    charge_stage_line = take("MGLRU_SWAP_STAGE ")
    st_charge = _parse_stage(charge_stage_line, "charge_done")
    _check(st_charge["skipped"] == 0, charge_stage_line)

    drain_ran = 0
    drain_status = "skipped"
    drain_code = 0
    drain_count = 0
    drain_iso_bm = 0
    drain_rec_bm = 0
    drain_conf = 0
    drain_unrec = 0
    drain_rej = 0

    if arm_ok and done_code == 0:
        drain_line = take("MGLRU_SWAP_DRAIN ")
        _check_no_addr_leak(drain_line)
        mdr = DRAIN_RE.fullmatch(drain_line)
        _check(mdr is not None, drain_line)
        drain_ran = 1
        drain_status = mdr[1]
        drain_code = int(mdr[2])
        drain_epoch = int(mdr[3])
        drain_count = int(mdr[4])
        drain_slots_str = mdr[5]
        drain_iso = int(mdr[6], 16)
        drain_po = int(mdr[7], 16)
        drain_rec = int(mdr[8], 16)
        drain_recent = int(mdr[9], 16)
        drain_charge_conf = int(mdr[10])
        drain_conf = int(mdr[11])
        drain_unrec = int(mdr[12])
        drain_rej = int(mdr[13])
        drain_reason = mdr[14]

        _check(
            drain_epoch == pending_epoch
            and drain_charge_conf == done_confirmed
            and drain_count == done_pending,
            drain_line,
        )
        if drain_count == 0:
            _check(
                drain_status == "none"
                and drain_code == 0
                and drain_slots_str == "-"
                and drain_iso == 0
                and drain_po == 0
                and drain_rec == 0
                and drain_recent == 0
                and drain_conf == 0
                and drain_unrec == 0
                and drain_rej == 0
                and drain_reason == "no_candidates",
                drain_line,
            )
        else:
            # Masks in DRAIN strictly correspond to DRAIN's own slots[0..d_cnt-1].
            drain_indices, drain_cand_bm = _parse_cold_anon_slots(
                drain_slots_str, drain_count, cold_start
            )
            _check(drain_cand_bm == charge_pend_bm, drain_line)
            valid_bits = (1 << drain_count) - 1
            if drain_code == 0:
                _check(
                    drain_status == "ok"
                    and drain_reason == "drain"
                    and drain_po == 0
                    and (drain_iso & ~valid_bits) == 0
                    and (drain_rec & ~valid_bits) == 0
                    and (drain_recent & ~valid_bits) == 0
                    and (drain_rec & ~drain_iso) == 0
                    and drain_conf == drain_rec.bit_count()
                    and drain_unrec == drain_count - drain_conf
                    and drain_rej == drain_count - drain_conf,
                    drain_line,
                )
                for bit_pos, didx in enumerate(drain_indices):
                    if drain_iso & (1 << bit_pos):
                        drain_iso_bm |= 1 << didx
                    if drain_rec & (1 << bit_pos):
                        drain_rec_bm |= 1 << didx
            else:
                _check(
                    drain_status not in ("ok", "none")
                    and drain_iso == 0
                    and drain_po == 0
                    and drain_rec == 0
                    and drain_recent == 0
                    and drain_conf == 0
                    and drain_unrec == drain_count
                    and drain_rej == drain_count,
                    drain_line,
                )

    drain_stage_line = take("MGLRU_SWAP_STAGE ")
    st_drain = _parse_stage(drain_stage_line, "drain_done")
    _check(st_drain["skipped"] == (0 if drain_ran else 1), drain_stage_line)

    extra_noswap_arm_attempts = 0
    if not arm_ok:
        while True:
            nxt = take(("MGLRU_SWAP_SAMPLE ", "MGLRU_SWAP_ARMED ", "MGLRU_SWAP_EXIT "))
            _check_no_addr_leak(nxt)
            if nxt.startswith("MGLRU_SWAP_EXIT "):
                exit_line = nxt
                break
            if nxt.startswith("MGLRU_SWAP_ARMED "):
                ma2 = ARMED_RE.fullmatch(nxt)
                _check(ma2 is not None and ma2[1] == "arm_error" and int(ma2[2]) > 0, nxt)
                extra_noswap_arm_attempts += 1
    else:
        exit_line = take("MGLRU_SWAP_EXIT ")
        _check_no_addr_leak(exit_line)

    mex = EXIT_RE.fullmatch(exit_line)
    _check(mex is not None, exit_line)
    ex_status = mex[1]
    ex_reason = mex[2]
    ex_samples = int(mex[3])
    ex_armed = int(mex[4])
    ex_dones = int(mex[5])
    ex_canceled = int(mex[6])
    ex_confirmed = int(mex[7])
    ex_rejected = int(mex[8])
    ex_resets = int(mex[9])
    ex_resyncs = int(mex[10])
    ex_empty_wakeups = int(mex[11])
    ex_unsettled_opt = mex[12]
    ex_charge_conf = int(mex[13])
    ex_drain_runs = int(mex[14])
    ex_drain_conf = int(mex[15])
    ex_drain_unrec = int(mex[16])
    _check(ex_unsettled_opt is None, ("daemon reported unsettled batch", exit_line))

    # Recompute exact per-page attribution directly from bitmaps.
    policy_touched_bm = charge_po_bm | charge_rec_bm
    unresolved_pend_bm = charge_pend_bm & ~drain_rec_bm
    policy_cached_charge_bm = charge_pend_bm & st_charge["anon_cache_bm"]
    policy_cached_final_bm = unresolved_pend_bm & st_drain["anon_cache_bm"]
    native_freed_pend_bm = unresolved_pend_bm & ~st_drain["anon_cache_bm"]
    native_anon_swap_bm = st_drain["anon_swap_bm"] & ~policy_touched_bm
    native_anon_ev_bm = native_anon_swap_bm & ~st_drain["anon_cache_bm"]
    native_anon_cache_bm = native_anon_swap_bm & st_drain["anon_cache_bm"]
    native_file_ev_bm = FULL_MASK & ~st_drain["file_cache_bm"]

    anon_evicted_drain_bm = FULL_MASK & ~st_drain["anon_cache_bm"]
    cold_anon_swap_bm = st_drain["anon_swap_bm"] & expected_cold_mask
    hot_anon_swap_bm = st_drain["anon_swap_bm"] & expected_hot_mask
    cold_anon_ev_bm = anon_evicted_drain_bm & expected_cold_mask
    hot_anon_ev_bm = anon_evicted_drain_bm & expected_hot_mask

    expected_drain_achieved = 1 if (drain_ran and drain_code == 0 and drain_conf > 0) else 0
    expected_policy_confirmed = charge_rec_bm.bit_count() + drain_rec_bm.bit_count()

    attrib_line = take("MGLRU_SWAP_ATTRIB ")
    _check_no_addr_leak(attrib_line)
    mat = ATTRIB_RE.fullmatch(attrib_line)
    _check(mat is not None and mat[1] == mode, attrib_line)
    _check(
        int(mat[2]) == pending_epoch
        and int(mat[3]) == arm_ok
        and int(mat[4]) == (0 if arm_ok else arm_errno)
        and int(mat[5]) == done_code
        and int(mat[6]) == drain_ran
        and mat[7] == drain_status
        and int(mat[8]) == drain_code
        and int(mat[9]) == expected_drain_achieved
        and int(mat[10]) == nominated_bm.bit_count() == BATCH
        and int(mat[11]) == charge_iso_bm.bit_count()
        and int(mat[12]) == charge_po_bm.bit_count()
        and int(mat[13]) == charge_rec_bm.bit_count()
        and int(mat[14]) == charge_pend_bm.bit_count()
        and int(mat[15]) == charge_recent_bm.bit_count()
        and int(mat[16]) == drain_count
        and int(mat[17]) == drain_iso_bm.bit_count()
        and int(mat[18]) == drain_rec_bm.bit_count()
        and int(mat[19]) == (drain_unrec if drain_ran else 0)
        and int(mat[20]) == expected_policy_confirmed
        and int(mat[21]) == policy_cached_charge_bm.bit_count()
        and int(mat[22]) == policy_cached_final_bm.bit_count()
        and int(mat[23]) == native_freed_pend_bm.bit_count()
        and int(mat[24]) == native_anon_swap_bm.bit_count()
        and int(mat[25]) == native_anon_ev_bm.bit_count()
        and int(mat[26]) == native_anon_cache_bm.bit_count()
        and int(mat[27]) == native_file_ev_bm.bit_count()
        and int(mat[28]) == cold_anon_swap_bm.bit_count()
        and int(mat[29]) == hot_anon_swap_bm.bit_count()
        and int(mat[30]) == cold_anon_ev_bm.bit_count()
        and int(mat[31]) == hot_anon_ev_bm.bit_count()
        and int(mat[32], 16) == nominated_bm
        and int(mat[33], 16) == charge_po_bm
        and int(mat[34], 16) == charge_rec_bm
        and int(mat[35], 16) == drain_rec_bm
        and int(mat[36], 16) == policy_cached_final_bm
        and int(mat[37], 16) == native_anon_swap_bm
        and int(mat[38], 16) == native_file_ev_bm,
        ("per-page attribution mismatch", attrib_line),
    )

    memcg_line = take("MGLRU_SWAP_MEMCG ")
    _check_no_addr_leak(memcg_line)
    mmc = MEMCG_RE.fullmatch(memcg_line)
    _check(mmc is not None and mmc[1] == mode, memcg_line)
    mc_swap_en = int(mmc[2])
    mc_triggered = int(mmc[3])
    mc_written = int(mmc[4])
    mc_elapsed = int(mmc[5])
    mc_cur_before = int(mmc[6])
    mc_limit = int(mmc[7])
    mc_cur_charge = int(mmc[8])
    mc_cur_drain = int(mmc[9])
    mc_swap_charge = int(mmc[10])
    mc_swap_drain = int(mmc[11])
    mc_sc_charge = int(mmc[12])
    mc_sc_drain = int(mmc[13])
    mc_po_charge = int(mmc[14])
    mc_po_drain = int(mmc[15])
    mc_pin_drain = int(mmc[16])
    mc_zero_drain = int(mmc[17])
    mc_setup_max = int(mmc[18])
    mc_setup_steal = int(mmc[19])
    mc_max_ev = int(mmc[20])
    mc_oom = int(mmc[21])
    mc_oom_kill = int(mmc[22])
    mc_pgscan = int(mmc[23])
    mc_pgsteal = int(mmc[24])
    mc_dscan = int(mmc[25])
    mc_dsteal = int(mmc[26])
    mc_bg_scan = int(mmc[27])
    mc_bg_steal = int(mmc[28])
    mc_native_extra = int(mmc[29])

    _check(
        mc_swap_en == swap_enabled
        and mc_triggered == 1
        and 1 <= mc_written <= PRESSURE_PAGES
        and 0 <= mc_elapsed < TRIGGER_TIMEOUT_MS
        and mc_cur_before > 0
        and mc_limit > mc_cur_before
        and mc_limit % PAGE == 0
        and mc_cur_charge == st_charge["mem_cur"]
        and mc_cur_drain == st_drain["mem_cur"]
        and mc_swap_charge == st_charge["swap_cur"]
        and mc_swap_drain == st_drain["swap_cur"]
        and mc_sc_charge == st_charge["swapcached"]
        and mc_sc_drain == st_drain["swapcached"]
        and mc_po_charge == st_charge["pswpout"]
        and mc_po_drain == st_drain["pswpout"]
        and mc_pin_drain == st_drain["pswpin"]
        and mc_zero_drain == st_drain["swpout_zero"]
        and mc_setup_max == 0
        and mc_setup_steal == 0
        and mc_max_ev >= 1
        and mc_oom == 0
        and mc_oom_kill == 0
        and mc_pgsteal >= 1
        and mc_dsteal == mc_pgsteal
        and mc_pgscan >= mc_pgsteal
        and mc_dscan == mc_pgscan
        and mc_bg_scan == 0
        and mc_bg_steal == 0
        and mc_native_extra == mc_dsteal - charge_rec_bm.bit_count(),
        ("memcg accounting mismatch", memcg_line),
    )

    rb_line = take("MGLRU_SWAP_STAGE ")
    st_rb = _parse_stage(rb_line, "readback")
    _check(
        st_rb["skipped"] == 0
        and st_rb["anon_pres_bm"] == FULL_MASK
        and st_rb["anon_swap_bm"] == 0
        and st_rb["anon_unmap_bm"] == 0
        and st_rb["anon_cache_bm"] == FULL_MASK
        and st_rb["file_pres_bm"] == FULL_MASK
        and st_rb["file_unmapped"] == 0
        and st_rb["file_cache_bm"] == FULL_MASK,
        ("readback residency mismatch", rb_line),
    )

    sum_line = take("MGLRU_SWAP_SUMMARY ")
    _check_no_addr_leak(sum_line)
    msum = SUMMARY_RE.fullmatch(sum_line)
    _check(msum is not None and msum[1] == mode, sum_line)
    pswpin_settled = int(msum["pswpin"])
    _check(
        int(msum["settle_ms"]) == READBACK_SETTLE_MS
        and int(msum["wait_us"]) >= READBACK_SETTLE_MS * 1000
        and st_charge["pswpin"] <= st_drain["pswpin"] <= st_rb["pswpin"] <= pswpin_settled,
        ("invalid readback wait or decreasing pswpin", rb_line, sum_line),
    )
    _check(
        int(msum[2]) == swap_enabled
        and int(msum[3]) == 0
        and int(msum[4]) == 1
        and int(msum[5]) == 0
        and int(msum[6]) == total_samples
        and int(msum[7]) == total_samples
        and 3 <= int(msum[8]) == max_nr_gens <= 4
        and int(msum[9]) == expected_policy_confirmed
        and int(msum[10]) == charge_rec_bm.bit_count()
        and int(msum[11]) == drain_rec_bm.bit_count()
        and int(msum[12]) == (drain_unrec if drain_ran else 0)
        and int(msum[13]) == expected_drain_achieved
        and int(msum[14]) == policy_cached_final_bm.bit_count()
        and int(msum[15]) == native_freed_pend_bm.bit_count()
        and int(msum[16]) == native_anon_swap_bm.bit_count()
        and int(msum[17]) == native_file_ev_bm.bit_count()
        and int(msum[18]) == cold_anon_swap_bm.bit_count()
        and int(msum[19]) == hot_anon_swap_bm.bit_count()
        and int(msum[20], 16) == expected_cold_mask
        and int(msum[21], 16) == expected_hot_mask
        and int(msum[22]) == 1
        and int(msum[23]) == 1
        and int(msum[24]) == 1
        and int(msum[25]) == 0
        and int(msum[26]) == 0,
        ("summary mismatch", sum_line),
    )

    # Mode-specific efficacy and negative-control checks.
    _check((nominated_bm & expected_cold_mask) == nominated_bm, "nominated outside cold half")
    _check((nominated_bm & expected_hot_mask) == 0, "nominated in hot half")

    if swap_enabled:
        total_cached_anon_drain = (
            policy_cached_final_bm.bit_count() + native_anon_cache_bm.bit_count()
        )
        total_anon_evicted_pre_rb = TEST_PAGES - st_drain["anon_mincore"]

        _check(
            arm_ok == 1
            and done_status == "ok"
            and done_code == 0
            and done_reason == "charge"
            and done_iso == 0xFFFFFFFF
            and (done_po | done_rec) == 0xFFFFFFFF
            and done_recent == 0
            and done_rejected == 0
            and policy_touched_bm == nominated_bm,
            "ARM_SWAP failed to swap/reclaim full cold nomination batch",
        )
        _check(
            (policy_touched_bm & ~st_charge["anon_swap_bm"]) == 0
            and (policy_touched_bm & ~st_drain["anon_swap_bm"]) == 0
            and (charge_rec_bm & st_charge["anon_cache_bm"]) == 0
            and (drain_rec_bm & st_drain["anon_cache_bm"]) == 0,
            "PTE swap state or mincore contradicts DONE/DRAIN bitmaps",
        )
        _check(
            hot_anon_swap_bm == 0
            and hot_anon_ev_bm == 0
            and cold_anon_swap_bm.bit_count() >= BATCH,
            "cold/hot anonymous swap isolation violated",
        )
        _check(
            policy_cached_final_bm.bit_count() + native_freed_pend_bm.bit_count()
            == drain_unrec
            and expected_policy_confirmed + drain_unrec == BATCH,
            "pending/unreclaimed partition mismatch",
        )
        _check(drain_ran == 1, "missing DRAIN record after DONE code=0")
        if drain_count == 0:
            _check(
                charge_rec_bm.bit_count() == BATCH
                and drain_conf == 0
                and drain_unrec == 0
                and expected_drain_achieved == 0,
                "empty DRAIN inconsistent with charge reclaim",
            )
        elif drain_code == 0:
            _check(
                (drain_rec_bm & ~st_drain["anon_swap_bm"]) == 0
                and (
                    drain_count == native_freed_pend_bm.bit_count()
                    or drain_rec_bm.bit_count() > 0
                ),
                "DRAIN code=0 failed to reclaim available clean swapcache",
            )
        else:
            # DRAIN failure (e.g. -ESTALE) is only valid when an external mapping
            # change / native fallback or swapin occurred, and must claim 0 efficacy.
            _check(
                drain_conf == 0
                and drain_unrec == drain_count
                and expected_drain_achieved == 0
                and (
                    native_anon_swap_bm != 0
                    or native_file_ev_bm != 0
                    or st_drain["pswpin"] > 0
                ),
                "unexplained DRAIN failure or falsely claimed DRAIN efficacy",
            )

        _check(
            st_drain["swap_cur"] >= st_drain["anon_swapped"] * PAGE
            and st_drain["swapcached"] >= total_cached_anon_drain * PAGE
            and st_drain["pswpout"] >= BATCH
            and st_drain["pswpin"] == 0
            and pswpin_settled >= total_anon_evicted_pre_rb,
            "swap/swapcached/pswpout/pswpin counter reconciliation failed",
        )
        _check(
            ex_status == "ok"
            and ex_reason == "max_dones"
            and ex_samples == total_samples
            and ex_armed == 1
            and ex_dones == 1
            and ex_canceled == 0
            and ex_charge_conf == charge_rec_bm.bit_count()
            and ex_drain_runs == (1 if charge_pend_bm != 0 else 0)
            and ex_drain_conf == drain_rec_bm.bit_count()
            and ex_confirmed == expected_policy_confirmed
            and ex_drain_unrec == drain_unrec
            and ex_rejected == BATCH - expected_policy_confirmed
            and ex_resets == 0
            and ex_resyncs == 0
            and ex_empty_wakeups <= 64,
            ("EXIT accounting mismatch", exit_line),
        )
    else:
        # Swap-disabled negative control (memory.swap.max=0).
        _check(
            charge_po_bm == 0
            and charge_rec_bm == 0
            and drain_rec_bm == 0
            and expected_policy_confirmed == 0
            and expected_drain_achieved == 0
            and st_charge["anon_pres_bm"] == FULL_MASK
            and st_charge["anon_swap_bm"] == 0
            and st_charge["anon_cache_bm"] == FULL_MASK
            and st_drain["anon_pres_bm"] == FULL_MASK
            and st_drain["anon_swap_bm"] == 0
            and st_drain["anon_cache_bm"] == FULL_MASK
            and st_charge["swap_cur"] == 0
            and st_drain["swap_cur"] == 0
            and st_rb["swap_cur"] == 0
            and st_charge["swapcached"] == 0
            and st_drain["swapcached"] == 0
            and st_rb["swapcached"] == 0
            and st_charge["pswpout"] == 0
            and st_drain["pswpout"] == 0
            and st_rb["pswpout"] == 0
            and st_charge["swpout_zero"] == st_drain["swpout_zero"] == st_rb["swpout_zero"] == 0
            and pswpin_settled == 0
            and native_file_ev_bm.bit_count() > 0,
            "noswap negative control permitted swap activity or skipped file fallback",
        )
        if arm_ok:
            if done_code == 0:
                _check(
                    done_po == 0
                    and done_rec == 0
                    and done_confirmed == 0
                    and done_pending == 0
                    and done_rejected == BATCH
                    and drain_ran == 1
                    and drain_status == "none"
                    and drain_count == 0,
                    "noswap DONE code=0 must have zero pageout/reclaimed",
                )
            else:
                _check(
                    drain_ran == 0 and st_drain["skipped"] == 1,
                    "noswap negative DONE must skip DRAIN",
                )
            _check(
                ex_status == "ok"
                and ex_reason == "max_dones"
                and ex_samples == total_samples
                and ex_armed == 1
                and ex_dones == 1
                and ex_canceled == (1 if done_code == -125 else 0)
                and ex_confirmed == 0
                and ex_rejected == BATCH
                and ex_charge_conf == 0
                and ex_drain_runs == 0
                and ex_drain_conf == 0
                and ex_drain_unrec == 0
                and ex_resets == 0
                and ex_resyncs == 0,
                ("noswap EXIT mismatch", exit_line),
            )
        else:
            total_attempts = 1 + extra_noswap_arm_attempts
            _check(
                ex_status == "ok"
                and ex_reason == "signal"
                and ex_samples >= total_samples
                and ex_armed == 0
                and ex_dones == 0
                and ex_canceled == 0
                and ex_confirmed == 0
                and ex_rejected == BATCH * total_attempts
                and ex_charge_conf == 0
                and ex_drain_runs == 0
                and ex_drain_conf == 0
                and ex_drain_unrec == 0
                and ex_resets == 0
                and ex_resyncs == total_attempts,
                ("noswap arm_error EXIT mismatch", exit_line),
            )

    _check(take("END ") == f"END {mode} 0", mode)


def _run_stream(lines, mode):
    it = iter(lines)

    def take(prefix):
        line = next(it, "")
        _check(line.startswith(prefix), (prefix, line))
        return line

    verify_mglru_swap(take, mode)
    _check(next(it, None) is None, "unconsumed trailing lines")


def _fmt_bm(mask):
    return f"{mask:064x}"


def _stage_line(
    stage,
    skipped=0,
    anon_pres=FULL_MASK,
    anon_swap=0,
    anon_unmap=0,
    anon_cache=FULL_MASK,
    file_pres=FULL_MASK,
    file_swap=0,
    file_cache=FULL_MASK,
    mem_cur=2359296,
    swap_cur=0,
    swapcached=0,
    pswpout=0,
    pswpin=0,
    swpout_zero=0,
    pgscan=0,
    pgsteal=0,
    dscan=0,
    dsteal=0,
    max_ev=0,
    oom=0,
    oom_kill=0,
):
    file_unmap = TEST_PAGES - file_pres.bit_count() - file_swap
    return (
        f"MGLRU_SWAP_STAGE stage={stage} skipped={skipped} "
        f"anon_present={anon_pres.bit_count()} anon_swapped={anon_swap.bit_count()} "
        f"anon_unmapped={anon_unmap.bit_count()} anon_mincore={anon_cache.bit_count()} "
        f"file_present={file_pres.bit_count()} file_swapped={file_swap} "
        f"file_unmapped={file_unmap} file_mincore={file_cache.bit_count()} "
        f"mem_cur={mem_cur} swap_cur={swap_cur} swapcached={swapcached} "
        f"pswpout={pswpout} pswpin={pswpin} swpout_zero={swpout_zero} "
        f"pgscan={pgscan} pgsteal={pgsteal} pgscan_direct={dscan} "
        f"pgsteal_direct={dsteal} max_events={max_ev} oom={oom} oom_kill={oom_kill} "
        f"anon_pres_bm={_fmt_bm(anon_pres)} anon_swap_bm={_fmt_bm(anon_swap)} "
        f"anon_unmap_bm={_fmt_bm(anon_unmap)} anon_cache_bm={_fmt_bm(anon_cache)} "
        f"file_pres_bm={_fmt_bm(file_pres)} file_cache_bm={_fmt_bm(file_cache)}"
    )


def _build_valid_transcript(mode, drain_stale=False):
    cold1 = mode == "mglru-swap-cold1"
    swap_en = 0 if mode == "mglru-swap-noswap" else 1
    c0 = HALF_PAGES if cold1 else 0
    h0 = 0 if cold1 else HALF_PAGES
    cold_mask = COLD1_MASK if cold1 else COLD0_MASK
    hot_mask = COLD0_MASK if cold1 else COLD1_MASK

    nom_list = list(range(c0, c0 + BATCH))
    slots_s = ",".join(str(x) for x in nom_list)
    nom_bm = 0
    for idx in nom_list:
        nom_bm |= 1 << idx

    lines = [
        READY_EXPECTED,
        (
            f"MGLRU_SWAP_SETUP mode={mode} swap_enabled={swap_en} pages=256 half=128 "
            f"waves=1 batch=32 interval_ms=250 hold_ms=2000 drain_ms=300 "
            f"anon_slots=0..255 cold_slots={c0}..{c0 + 127} hot_slots={h0}..{h0 + 127} "
            f"file_slots=8192..8447 owner_cg=pagerlab daemon_cg=root "
            f"stdin_devnull=1 owner_ring_closed=1 nonzero_init=1"
        ),
        _stage_line("baseline"),
        (
            "MGLRU_SWAP_SAMPLE status=ok errno=0 sample=1 epoch=1 nid=0 full=1 "
            "anon_pages=256 file_pages=256 anon_present=256 file_present=256 "
            "young=512 invalidated=0 tracked=512 gap=0 aged=0 max_seq=3 "
            "min_anon=0 min_file=0 nr_gens=4 picks=0 slots=- upm=warmup"
        ),
        (
            "MGLRU_SWAP_SAMPLE status=ok errno=0 sample=2 epoch=2 nid=0 full=0 "
            "anon_pages=256 file_pages=256 anon_present=256 file_present=256 "
            "young=384 invalidated=0 tracked=512 gap=0 aged=0 max_seq=3 "
            "min_anon=0 min_file=0 nr_gens=4 picks=0 slots=- upm=warmup"
        ),
        _stage_line("unarmed"),
        (
            "MGLRU_SWAP_SAMPLE status=ok errno=0 sample=3 epoch=3 nid=0 full=0 "
            "anon_pages=256 file_pages=256 anon_present=256 file_present=256 "
            "young=384 invalidated=0 tracked=512 gap=0 aged=0 max_seq=3 "
            "min_anon=2 min_file=0 nr_gens=2 picks=0 slots=- upm=need_aging"
        ),
        (
            f"MGLRU_SWAP_SAMPLE status=ok errno=0 sample=4 epoch=4 nid=0 full=0 "
            f"anon_pages=256 file_pages=256 anon_present=256 file_present=256 "
            f"young=384 invalidated=0 tracked=512 gap=0 aged=1 max_seq=4 "
            f"min_anon=2 min_file=1 nr_gens=3 picks=32 slots={slots_s} upm=ok"
        ),
        f"MGLRU_SWAP_ARMED status=ok errno=0 epoch=4 count=32 slots={slots_s} hold_ms=2000",
        _stage_line("armed"),
    ]

    if swap_en and not drain_stale:
        # 4 reclaimed on charge, 28 pending -> 24 reclaimed on DRAIN (reversed slot order),
        # 2 left in swapcache, 2 freed by native fallback + 4 extra cold anon swapped natively.
        c_rec_slots = nom_list[:4]
        pend_slots = list(reversed(nom_list[4:]))  # reversed to exercise DRAIN slot-order bitmap!
        d_rec_slots = pend_slots[:24]
        cached_slots = pend_slots[24:26]
        nat_pend_slots = pend_slots[26:28]
        nat_extra_slots = list(range(c0 + BATCH, c0 + BATCH + 4))

        c_rec_bm = sum(1 << s for s in c_rec_slots)
        pend_bm = sum(1 << s for s in pend_slots)
        d_rec_bm = sum(1 << s for s in d_rec_slots)
        cached_bm = sum(1 << s for s in cached_slots)
        nat_pend_bm = sum(1 << s for s in nat_pend_slots)
        nat_extra_bm = sum(1 << s for s in nat_extra_slots)

        all_swap_bm = nom_bm | nat_extra_bm
        pres_bm = FULL_MASK & ~all_swap_bm
        # At charge_done: c_rec_bm and nat_pend_bm and nat_extra_bm freed, d_rec_bm+cached_bm cached.
        cache_charge_bm = pres_bm | d_rec_bm | cached_bm
        # At drain_done: d_rec_bm also freed from swapcache; only cached_bm stays in swapcache.
        cache_drain_bm = pres_bm | cached_bm

        done_rec_hex = 0x0000000F
        done_po_hex = 0xFFFFFFFF
        drain_slots_s = ",".join(str(x) for x in pend_slots)
        drain_rec_hex = (1 << 24) - 1
        drain_iso_hex = (1 << 26) - 1

        lines.extend([
            (
                f"MGLRU_SWAP_DONE status=ok code=0 epoch=4 count=32 slots={slots_s} "
                f"isolated=0xffffffff pageout=0x{done_po_hex:08x} "
                f"reclaimed=0x{done_rec_hex:08x} recent=0x00000000 "
                f"confirmed=4 rejected=0 reason=charge pending=28 pageout_unreclaimed=28"
            ),
            _stage_line(
                "charge_done",
                anon_pres=pres_bm,
                anon_swap=all_swap_bm,
                anon_cache=cache_charge_bm,
                mem_cur=2400256,
                swap_cur=36 * PAGE,
                swapcached=26 * PAGE,
                pswpout=36,
                pgscan=64,
                pgsteal=32,
                dscan=64,
                dsteal=32,
                max_ev=1,
            ),
            (
                f"MGLRU_SWAP_DRAIN status=ok code=0 epoch=4 count=28 slots={drain_slots_s} "
                f"isolated=0x{drain_iso_hex:08x} pageout=0x00000000 "
                f"reclaimed=0x{drain_rec_hex:08x} recent=0x00000000 "
                f"charge_confirmed=4 drain_confirmed=24 unreclaimed=4 rejected=4 reason=drain"
            ),
            _stage_line(
                "drain_done",
                anon_pres=pres_bm,
                anon_swap=all_swap_bm,
                anon_cache=cache_drain_bm,
                mem_cur=2301952,
                swap_cur=36 * PAGE,
                swapcached=2 * PAGE,
                pswpout=36,
                pgscan=64,
                pgsteal=32,
                dscan=64,
                dsteal=32,
                max_ev=1,
            ),
            (
                "MGLRU_SWAP_EXIT status=ok reason=max_dones samples=4 armed=1 dones=1 "
                "canceled=0 confirmed=28 rejected=4 resets=0 resyncs=0 empty_wakeups=1 "
                "charge_confirmed=4 drain_runs=1 drain_confirmed=24 drain_unreclaimed=4"
            ),
            (
                f"MGLRU_SWAP_ATTRIB mode={mode} epoch=4 arm_ok=1 arm_errno=0 "
                f"done_code=0 drain_ran=1 drain_status=ok drain_code=0 drain_achieved=1 "
                f"nom_cnt=32 charge_iso=32 charge_pageout=32 charge_reclaimed=4 "
                f"charge_pending=28 charge_recent=0 drain_candidates=28 drain_iso=26 "
                f"drain_reclaimed=24 drain_unreclaimed=4 policy_confirmed=28 "
                f"policy_cached_charge=26 policy_cached_final=2 native_freed_pending=2 "
                f"native_anon_swapped=4 native_anon_evicted=4 native_anon_cached=0 "
                f"native_file_evicted=0 cold_anon_swapped=36 hot_anon_swapped=0 "
                f"cold_anon_evicted=34 hot_anon_evicted=0 "
                f"nominated_bm={_fmt_bm(nom_bm)} charge_po_bm={_fmt_bm(nom_bm)} "
                f"charge_rec_bm={_fmt_bm(c_rec_bm)} drain_rec_bm={_fmt_bm(d_rec_bm)} "
                f"policy_cached_bm={_fmt_bm(cached_bm)} "
                f"native_anon_swap_bm={_fmt_bm(nat_extra_bm)} "
                f"native_file_ev_bm={_fmt_bm(0)}"
            ),
            (
                f"MGLRU_SWAP_MEMCG mode={mode} swap_enabled=1 triggered=1 "
                f"pages_written=20 elapsed_ms=12 cur_before=2359296 limit=2424832 "
                f"cur_charge=2400256 cur_drain=2301952 swap_charge={36 * PAGE} "
                f"swap_drain={36 * PAGE} swapcached_charge={26 * PAGE} "
                f"swapcached_drain={2 * PAGE} pswpout_charge=36 pswpout_drain=36 "
                f"pswpin_drain=0 swpout_zero_drain=0 setup_max=0 setup_steal=0 "
                f"max_events=1 oom=0 oom_kill=0 pgscan=64 pgsteal=32 "
                f"pgscan_direct=64 pgsteal_direct=32 bg_scan=0 bg_steal=0 "
                f"native_steal_extra=28"
            ),
            _stage_line(
                "readback",
                mem_cur=2500000,
                swap_cur=2 * PAGE,
                swapcached=2 * PAGE,
                pswpout=36,
                pswpin=34,
                pgscan=64,
                pgsteal=32,
                dscan=64,
                dsteal=32,
                max_ev=1,
            ),
            (
                f"MGLRU_SWAP_SUMMARY mode={mode} swap_enabled=1 daemon_rc=0 eof_clean=1 "
                f"unsettled=0 samples=4 hot_touches=4 max_nr_gens=4 policy_confirmed=28 "
                f"charge_confirmed=4 drain_confirmed=24 drain_unreclaimed=4 "
                f"drain_achieved=1 policy_cached_final=2 native_freed_pending=2 "
                f"native_anon_swapped=4 native_file_evicted=0 cold_anon_swapped=36 "
                f"hot_anon_swapped=0 cold_mask={_fmt_bm(cold_mask)} "
                f"hot_mask={_fmt_bm(hot_mask)} data_ok=1 pressure_ok=1 "
                f"post_resident=1 oom=0 oom_kill=0 settle_ms=2400 "
                f"settle_wait_us=2400000 pswpin_settled=34"
            ),
            f"END {mode} 0",
        ])
        assert nat_pend_bm != 0
    elif swap_en and drain_stale:
        # Legitimate -ESTALE DRAIN due to native fallback swapping extra cold anon pages;
        # must report drain_confirmed=0, drain_achieved=0, drain_unreclaimed=32.
        nat_extra_bm = sum(1 << s for s in range(c0 + BATCH, c0 + BATCH + 16))
        all_swap_bm = nom_bm | nat_extra_bm
        pres_bm = FULL_MASK & ~all_swap_bm
        cached_bm = sum(1 << s for s in nom_list[:16])
        cache_bm = pres_bm | cached_bm

        lines.extend([
            (
                f"MGLRU_SWAP_DONE status=ok code=0 epoch=4 count=32 slots={slots_s} "
                f"isolated=0xffffffff pageout=0xffffffff reclaimed=0x00000000 "
                f"recent=0x00000000 confirmed=0 rejected=0 reason=charge "
                f"pending=32 pageout_unreclaimed=32"
            ),
            _stage_line(
                "charge_done",
                anon_pres=pres_bm,
                anon_swap=all_swap_bm,
                anon_cache=cache_bm,
                mem_cur=2380000,
                swap_cur=48 * PAGE,
                swapcached=16 * PAGE,
                pswpout=48,
                pgscan=80,
                pgsteal=32,
                dscan=80,
                dsteal=32,
                max_ev=1,
            ),
            (
                f"MGLRU_SWAP_DRAIN status=stale code=-116 epoch=4 count=32 slots={slots_s} "
                f"isolated=0x00000000 pageout=0x00000000 reclaimed=0x00000000 "
                f"recent=0x00000000 charge_confirmed=0 drain_confirmed=0 "
                f"unreclaimed=32 rejected=32 reason=drain"
            ),
            _stage_line(
                "drain_done",
                anon_pres=pres_bm,
                anon_swap=all_swap_bm,
                anon_cache=cache_bm,
                mem_cur=2380000,
                swap_cur=48 * PAGE,
                swapcached=16 * PAGE,
                pswpout=48,
                pgscan=80,
                pgsteal=32,
                dscan=80,
                dsteal=32,
                max_ev=1,
            ),
            (
                "MGLRU_SWAP_EXIT status=ok reason=max_dones samples=4 armed=1 dones=1 "
                "canceled=0 confirmed=0 rejected=32 resets=0 resyncs=0 empty_wakeups=2 "
                "charge_confirmed=0 drain_runs=1 drain_confirmed=0 drain_unreclaimed=32"
            ),
            (
                f"MGLRU_SWAP_ATTRIB mode={mode} epoch=4 arm_ok=1 arm_errno=0 "
                f"done_code=0 drain_ran=1 drain_status=stale drain_code=-116 "
                f"drain_achieved=0 nom_cnt=32 charge_iso=32 charge_pageout=32 "
                f"charge_reclaimed=0 charge_pending=32 charge_recent=0 "
                f"drain_candidates=32 drain_iso=0 drain_reclaimed=0 "
                f"drain_unreclaimed=32 policy_confirmed=0 policy_cached_charge=16 "
                f"policy_cached_final=16 native_freed_pending=16 "
                f"native_anon_swapped=16 native_anon_evicted=16 native_anon_cached=0 "
                f"native_file_evicted=0 cold_anon_swapped=48 hot_anon_swapped=0 "
                f"cold_anon_evicted=32 hot_anon_evicted=0 "
                f"nominated_bm={_fmt_bm(nom_bm)} charge_po_bm={_fmt_bm(nom_bm)} "
                f"charge_rec_bm={_fmt_bm(0)} drain_rec_bm={_fmt_bm(0)} "
                f"policy_cached_bm={_fmt_bm(cached_bm)} "
                f"native_anon_swap_bm={_fmt_bm(nat_extra_bm)} "
                f"native_file_ev_bm={_fmt_bm(0)}"
            ),
            (
                f"MGLRU_SWAP_MEMCG mode={mode} swap_enabled=1 triggered=1 "
                f"pages_written=20 elapsed_ms=15 cur_before=2359296 limit=2424832 "
                f"cur_charge=2380000 cur_drain=2380000 swap_charge={48 * PAGE} "
                f"swap_drain={48 * PAGE} swapcached_charge={16 * PAGE} "
                f"swapcached_drain={16 * PAGE} pswpout_charge=48 pswpout_drain=48 "
                f"pswpin_drain=0 swpout_zero_drain=0 setup_max=0 setup_steal=0 "
                f"max_events=1 oom=0 oom_kill=0 pgscan=80 pgsteal=32 "
                f"pgscan_direct=80 pgsteal_direct=32 bg_scan=0 bg_steal=0 "
                f"native_steal_extra=32"
            ),
            _stage_line(
                "readback",
                mem_cur=2500000,
                pswpout=48,
                pswpin=32,
                pgscan=80,
                pgsteal=32,
                dscan=80,
                dsteal=32,
                max_ev=1,
            ),
            (
                f"MGLRU_SWAP_SUMMARY mode={mode} swap_enabled=1 daemon_rc=0 eof_clean=1 "
                f"unsettled=0 samples=4 hot_touches=4 max_nr_gens=4 policy_confirmed=0 "
                f"charge_confirmed=0 drain_confirmed=0 drain_unreclaimed=32 "
                f"drain_achieved=0 policy_cached_final=16 native_freed_pending=16 "
                f"native_anon_swapped=16 native_file_evicted=0 cold_anon_swapped=48 "
                f"hot_anon_swapped=0 cold_mask={_fmt_bm(cold_mask)} "
                f"hot_mask={_fmt_bm(hot_mask)} data_ok=1 pressure_ok=1 "
                f"post_resident=1 oom=0 oom_kill=0 settle_ms=2400 "
                f"settle_wait_us=2400500 pswpin_settled=32"
            ),
            f"END {mode} 0",
        ])
    else:
        # Noswap negative control: 0 anon swapped, 32 file pages evicted natively.
        ev_file_bm = (1 << 32) - 1
        rem_file_bm = FULL_MASK & ~ev_file_bm
        lines.extend([
            (
                f"MGLRU_SWAP_DONE status=ok code=0 epoch=4 count=32 slots={slots_s} "
                f"isolated=0x00000000 pageout=0x00000000 reclaimed=0x00000000 "
                f"recent=0x00000000 confirmed=0 rejected=32 reason=charge "
                f"pending=0 pageout_unreclaimed=0"
            ),
            _stage_line(
                "charge_done",
                file_pres=rem_file_bm,
                file_cache=rem_file_bm,
                mem_cur=2300000,
                pgscan=64,
                pgsteal=32,
                dscan=64,
                dsteal=32,
                max_ev=1,
            ),
            (
                "MGLRU_SWAP_DRAIN status=none code=0 epoch=4 count=0 slots=- "
                "isolated=0x00000000 pageout=0x00000000 reclaimed=0x00000000 "
                "recent=0x00000000 charge_confirmed=0 drain_confirmed=0 "
                "unreclaimed=0 rejected=0 reason=no_candidates"
            ),
            _stage_line(
                "drain_done",
                file_pres=rem_file_bm,
                file_cache=rem_file_bm,
                mem_cur=2300000,
                pgscan=64,
                pgsteal=32,
                dscan=64,
                dsteal=32,
                max_ev=1,
            ),
            (
                "MGLRU_SWAP_EXIT status=ok reason=max_dones samples=4 armed=1 dones=1 "
                "canceled=0 confirmed=0 rejected=32 resets=0 resyncs=0 empty_wakeups=0 "
                "charge_confirmed=0 drain_runs=0 drain_confirmed=0 drain_unreclaimed=0"
            ),
            (
                f"MGLRU_SWAP_ATTRIB mode={mode} epoch=4 arm_ok=1 arm_errno=0 "
                f"done_code=0 drain_ran=1 drain_status=none drain_code=0 drain_achieved=0 "
                f"nom_cnt=32 charge_iso=0 charge_pageout=0 charge_reclaimed=0 "
                f"charge_pending=0 charge_recent=0 drain_candidates=0 drain_iso=0 "
                f"drain_reclaimed=0 drain_unreclaimed=0 policy_confirmed=0 "
                f"policy_cached_charge=0 policy_cached_final=0 native_freed_pending=0 "
                f"native_anon_swapped=0 native_anon_evicted=0 native_anon_cached=0 "
                f"native_file_evicted=32 cold_anon_swapped=0 hot_anon_swapped=0 "
                f"cold_anon_evicted=0 hot_anon_evicted=0 "
                f"nominated_bm={_fmt_bm(nom_bm)} charge_po_bm={_fmt_bm(0)} "
                f"charge_rec_bm={_fmt_bm(0)} drain_rec_bm={_fmt_bm(0)} "
                f"policy_cached_bm={_fmt_bm(0)} native_anon_swap_bm={_fmt_bm(0)} "
                f"native_file_ev_bm={_fmt_bm(ev_file_bm)}"
            ),
            (
                f"MGLRU_SWAP_MEMCG mode={mode} swap_enabled=0 triggered=1 "
                f"pages_written=20 elapsed_ms=8 cur_before=2359296 limit=2424832 "
                f"cur_charge=2300000 cur_drain=2300000 swap_charge=0 swap_drain=0 "
                f"swapcached_charge=0 swapcached_drain=0 pswpout_charge=0 "
                f"pswpout_drain=0 pswpin_drain=0 swpout_zero_drain=0 setup_max=0 "
                f"setup_steal=0 max_events=1 oom=0 oom_kill=0 pgscan=64 pgsteal=32 "
                f"pgscan_direct=64 pgsteal_direct=32 bg_scan=0 bg_steal=0 "
                f"native_steal_extra=32"
            ),
            _stage_line(
                "readback",
                mem_cur=2450000,
                pgscan=64,
                pgsteal=32,
                dscan=64,
                dsteal=32,
                max_ev=1,
            ),
            (
                f"MGLRU_SWAP_SUMMARY mode={mode} swap_enabled=0 daemon_rc=0 eof_clean=1 "
                f"unsettled=0 samples=4 hot_touches=4 max_nr_gens=4 policy_confirmed=0 "
                f"charge_confirmed=0 drain_confirmed=0 drain_unreclaimed=0 "
                f"drain_achieved=0 policy_cached_final=0 native_freed_pending=0 "
                f"native_anon_swapped=0 native_file_evicted=32 cold_anon_swapped=0 "
                f"hot_anon_swapped=0 cold_mask={_fmt_bm(cold_mask)} "
                f"hot_mask={_fmt_bm(hot_mask)} data_ok=1 pressure_ok=1 "
                f"post_resident=1 oom=0 oom_kill=0 settle_ms=2400 "
                f"settle_wait_us=2400010 pswpin_settled=0"
            ),
            f"END {mode} 0",
        ])
    return lines


def _self_test():
    # 1. Valid transcripts: cold0 (DRAIN ok), cold1 (DRAIN ok), cold1 (DRAIN -ESTALE), noswap.
    t_cold0 = _build_valid_transcript("mglru-swap-cold0", drain_stale=False)
    t_cold1 = _build_valid_transcript("mglru-swap-cold1", drain_stale=False)
    t_stale = _build_valid_transcript("mglru-swap-cold1", drain_stale=True)
    t_noswap = _build_valid_transcript("mglru-swap-noswap", drain_stale=False)

    _run_stream(t_cold0, "mglru-swap-cold0")
    _run_stream(t_cold1, "mglru-swap-cold1")
    _run_stream(t_stale, "mglru-swap-cold1")
    _run_stream(t_noswap, "mglru-swap-noswap")

    # 2. Negative controls: every single mutation MUST be rejected with ValueError.
    neg_cases = []

    def add_neg(name, base, mode, mutator):
        mutated = copy.deepcopy(base)
        mutator(mutated)
        neg_cases.append((name, mutated, mode))

    # The fixture ends with the immediate readback, summary and END.
    # Both directions evict 34 pages, including pages outside policy credit.
    def replace_field(base, index, old, new):
        if base[index].count(old) != 1:
            raise AssertionError((old, base[index]))
        changed = base.copy()
        changed[index] = changed[index].replace(old, new)
        return changed

    for mode, base in (("mglru-swap-cold0", t_cold0), ("mglru-swap-cold1", t_cold1)):
        lag = replace_field(base, -3, "pswpin=34 ", "pswpin=0 ")
        _run_stream(lag, mode)
        for name, index, old, new in (
            ("still_short", -2, "pswpin_settled=34", "pswpin_settled=33"),
            ("decrease", -3, "pswpin=0 ", "pswpin=35 "),
            ("no_immediate", -3, "pswpin=0 ", ""),
            ("no_delayed", -2, " pswpin_settled=34", ""),
            ("no_wait", -2, "settle_wait_us=2400000 ", ""),
            ("wrong_delay", -2, "settle_ms=2400", "settle_ms=2300"),
            ("short_wait", -2, "settle_wait_us=2400000", "settle_wait_us=2399999"),
            ("data_corrupt", -2, "data_ok=1", "data_ok=0"),
            ("pressure_corrupt", -2, "pressure_ok=1", "pressure_ok=0"),
        ):
            neg_cases.append((f"{mode}_{name}", replace_field(lag, index, old, new), mode))

    for name, index, old, new in (
        ("noswap_immediate", -3, "pswpin=0 ", "pswpin=1 "),
        ("noswap_delayed", -2, "pswpin_settled=0", "pswpin_settled=1"),
        ("noswap_readback_cache", -3, "swapcached=0 ", "swapcached=4096 "),
        ("noswap_zero_page", -3, "swpout_zero=0 ", "swpout_zero=1 "),
    ):
        neg_cases.append((name, replace_field(t_noswap, index, old, new), "mglru-swap-noswap"))

    # Address leak checks
    add_neg(
        "addr_leak_ready",
        t_cold0,
        "mglru-swap-cold0",
        lambda s: s.__setitem__(0, s[0] + " va=0x7fff0000"),
    )
    add_neg(
        "addr_leak_stage_0x",
        t_cold0,
        "mglru-swap-cold0",
        lambda s: s.__setitem__(2, s[2].replace("anon_pres_bm=", "anon_pres_bm=0x")),
    )
    # Wrong interval / mode
    add_neg(
        "wrong_interval",
        t_cold0,
        "mglru-swap-cold0",
        lambda s: s.__setitem__(0, s[0].replace("interval_ms=250", "interval_ms=50")),
    )
    add_neg(
        "wrong_daemon_cgroup",
        t_cold0,
        "mglru-swap-cold0",
        lambda s: s.__setitem__(1, s[1].replace("daemon_cg=root", "daemon_cg=pagerlab")),
    )
    # Wrong cold/hot direction or file slot in anon mode
    add_neg(
        "cold0_transcript_under_cold1_mode",
        t_cold0,
        "mglru-swap-cold1",
        lambda s: None,
    )
    add_neg(
        "hot_slot_nominated_in_cold0",
        t_cold0,
        "mglru-swap-cold0",
        lambda s: s.__setitem__(7, s[7].replace("slots=0,", "slots=128,")),
    )
    add_neg(
        "file_slot_nominated_in_anon_mode",
        t_cold0,
        "mglru-swap-cold0",
        lambda s: s.__setitem__(7, s[7].replace("slots=0,", "slots=8192,")),
    )
    # Pre-pressure stages dirty
    add_neg(
        "armed_stage_premature_swap",
        t_cold0,
        "mglru-swap-cold0",
        lambda s: s.__setitem__(9, s[9].replace("pswpout=0", "pswpout=1")),
    )
    add_neg(
        "missing_unarmed_stage",
        t_cold0,
        "mglru-swap-cold0",
        lambda s: s.pop(5),
    )
    # Hot anon half swapped
    add_neg(
        "hot_anon_swapped_in_drain_stage",
        t_cold0,
        "mglru-swap-cold0",
        lambda s: s.__setitem__(
            13,
            _stage_line(
                "drain_done",
                anon_pres=FULL_MASK & ~(1 << 200),
                anon_swap=(1 << 200),
                anon_cache=FULL_MASK,
                mem_cur=2301952,
                swap_cur=36 * PAGE,
                swapcached=2 * PAGE,
                pswpout=36,
                pgscan=64,
                pgsteal=32,
                dscan=64,
                dsteal=32,
                max_ev=1,
            ),
        ),
    )
    # Unachieved DRAIN / pageout falsely counted as confirmed or passed
    add_neg(
        "stale_drain_falsely_claims_drain_achieved",
        t_stale,
        "mglru-swap-cold1",
        lambda s: s.__setitem__(15, s[15].replace("drain_achieved=0", "drain_achieved=1")),
    )
    add_neg(
        "stale_drain_falsely_claims_confirmed",
        t_stale,
        "mglru-swap-cold1",
        lambda s: s.__setitem__(14, s[14].replace("confirmed=0", "confirmed=32")),
    )
    add_neg(
        "stale_drain_without_any_external_clear_or_native_reclaim",
        t_stale,
        "mglru-swap-cold1",
        lambda s: (
            s.__setitem__(
                11,
                _stage_line(
                    "charge_done",
                    anon_pres=FULL_MASK & ~(((1 << 32) - 1) << 128),
                    anon_swap=((1 << 32) - 1) << 128,
                    anon_cache=FULL_MASK,
                    mem_cur=2380000,
                    swap_cur=32 * PAGE,
                    swapcached=32 * PAGE,
                    pswpout=32,
                    pgscan=64,
                    pgsteal=32,
                    dscan=64,
                    dsteal=32,
                    max_ev=1,
                ),
            ),
            s.__setitem__(
                13,
                _stage_line(
                    "drain_done",
                    anon_pres=FULL_MASK & ~(((1 << 32) - 1) << 128),
                    anon_swap=((1 << 32) - 1) << 128,
                    anon_cache=FULL_MASK,
                    mem_cur=2380000,
                    swap_cur=32 * PAGE,
                    swapcached=32 * PAGE,
                    pswpout=32,
                    pgscan=64,
                    pgsteal=32,
                    dscan=64,
                    dsteal=32,
                    max_ev=1,
                ),
            ),
            s.__setitem__(
                15,
                s[15]
                .replace("policy_cached_charge=16", "policy_cached_charge=32")
                .replace("policy_cached_final=16", "policy_cached_final=32")
                .replace("native_freed_pending=16", "native_freed_pending=0")
                .replace("native_anon_swapped=16", "native_anon_swapped=0")
                .replace("native_anon_evicted=16", "native_anon_evicted=0")
                .replace("cold_anon_swapped=48", "cold_anon_swapped=32")
                .replace("cold_anon_evicted=32", "cold_anon_evicted=0")
                .replace(
                    f"policy_cached_bm={_fmt_bm(sum(1 << x for x in range(128, 144)))}",
                    f"policy_cached_bm={_fmt_bm(((1 << 32) - 1) << 128)}",
                )
                .replace(
                    f"native_anon_swap_bm={_fmt_bm(sum(1 << x for x in range(160, 176)))}",
                    f"native_anon_swap_bm={_fmt_bm(0)}",
                ),
            ),
            s.__setitem__(
                16,
                s[16]
                .replace(f"swap_charge={48 * PAGE}", f"swap_charge={32 * PAGE}")
                .replace(f"swap_drain={48 * PAGE}", f"swap_drain={32 * PAGE}")
                .replace(f"swapcached_charge={16 * PAGE}", f"swapcached_charge={32 * PAGE}")
                .replace(f"swapcached_drain={16 * PAGE}", f"swapcached_drain={32 * PAGE}")
                .replace("pswpout_charge=48", "pswpout_charge=32")
                .replace("pswpout_drain=48", "pswpout_drain=32"),
            ),
            s.__setitem__(
                18,
                s[18]
                .replace("policy_cached_final=16", "policy_cached_final=32")
                .replace("native_freed_pending=16", "native_freed_pending=0")
                .replace("native_anon_swapped=16", "native_anon_swapped=0")
                .replace("cold_anon_swapped=48", "cold_anon_swapped=32"),
            ),
        ),
    )
    # DRAIN bitmap settled by wrong (DONE) slot order instead of DRAIN slot order
    add_neg(
        "drain_bitmap_wrong_slot_order",
        t_cold0,
        "mglru-swap-cold0",
        lambda s: s.__setitem__(
            12,
            s[12].replace(
                "slots=" + ",".join(str(x) for x in reversed(range(4, 32))),
                "slots=" + ",".join(str(x) for x in range(4, 32)),
            ),
        ),
    )
    # DRAIN claims reclaimed bit on a page still in mincore swapcache
    add_neg(
        "drain_reclaimed_still_resident_in_mincore",
        t_cold0,
        "mglru-swap-cold0",
        lambda s: s.__setitem__(
            13,
            s[13].replace("anon_mincore=222", "anon_mincore=256"),
        ),
    )
    # UNSETTLED field in EXIT
    add_neg(
        "exit_unsettled_present",
        t_cold0,
        "mglru-swap-cold0",
        lambda s: s.__setitem__(
            14,
            s[14].replace("empty_wakeups=1 ", "empty_wakeups=1 unsettled=4 "),
        ),
    )
    # Readback failure / post_resident failure / OOM
    add_neg(
        "readback_data_corrupt",
        t_cold0,
        "mglru-swap-cold0",
        lambda s: s.__setitem__(18, s[18].replace("data_ok=1", "data_ok=0")),
    )
    add_neg(
        "readback_not_resident",
        t_cold0,
        "mglru-swap-cold0",
        lambda s: s.__setitem__(18, s[18].replace("post_resident=1", "post_resident=0")),
    )
    add_neg(
        "oom_event_nonzero",
        t_cold0,
        "mglru-swap-cold0",
        lambda s: s.__setitem__(16, s[16].replace("oom=0", "oom=1")),
    )
    # Noswap negative-control violations
    add_neg(
        "noswap_has_pswpout",
        t_noswap,
        "mglru-swap-noswap",
        lambda s: s.__setitem__(11, s[11].replace("pswpout=0", "pswpout=1")),
    )
    add_neg(
        "noswap_has_swap_cur",
        t_noswap,
        "mglru-swap-noswap",
        lambda s: s.__setitem__(13, s[13].replace("swap_cur=0", "swap_cur=4096")),
    )
    add_neg(
        "noswap_claims_policy_confirmed",
        t_noswap,
        "mglru-swap-noswap",
        lambda s: s.__setitem__(18, s[18].replace("policy_confirmed=0", "policy_confirmed=1")),
    )
    add_neg(
        "end_nonzero_rc",
        t_cold0,
        "mglru-swap-cold0",
        lambda s: s.__setitem__(19, "END mglru-swap-cold0 1"),
    )

    for name, bad_lines, mode in neg_cases:
        rejected = False
        try:
            _run_stream(bad_lines, mode)
        except ValueError:
            rejected = True
        if not rejected:
            raise AssertionError(f"negative control {name} was NOT rejected")

    print(
        f"check_mglru_swap self-test: 6 positive transcripts passed, "
        f"{len(neg_cases)} negative controls rejected"
    )


if __name__ == "__main__":
    if len(sys.argv) == 1 or sys.argv[1] == "--self-test":
        _self_test()
    else:
        sys.exit("usage: check_mglru_swap.py [--self-test]")
