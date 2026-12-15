#!/usr/bin/env python3
"""Verify serial output of mglru-ringd-cold0 / mglru-ringd-cold1 guest runs."""
import re

PAGE = 4096
UP_MGLRU_PAGES = 8192
TEST_PAGES = 256
HALF_PAGES = 128
WAVES = 2
BATCH = 32
WAVE_PRESSURE_BUDGET = 512
TRIGGER_TIMEOUT_MS = 8000
MAX_SAMPLES_PER_WAVE = 16

COLD0_MASK = (1 << HALF_PAGES) - 1
COLD1_MASK = COLD0_MASK << HALF_PAGES

READY_EXPECTED = (
    "MGLRU_RINGD_READY status=ok window=4 ring_fd=3 interval_ms=250 "
    "hold_ms=3000 swappiness=0 batch=32 slots=16384"
)

SAMPLE_RE = re.compile(
    r"MGLRU_RINGD_SAMPLE status=ok errno=0 sample=(\d+) epoch=(\d+) nid=0 "
    r"full=([01]) anon_pages=(?:256|0) file_pages=256 anon_present=(?:256|0) "
    r"file_present=(\d+) young=(\d+) invalidated=0 tracked=(\d+) gap=0 "
    r"aged=([01]) max_seq=(\d+) min_anon=(\d+) min_file=(\d+) nr_gens=(\d+) "
    r"picks=(\d+) slots=([0-9,-]+) upm=([a-z_]+)"
)

ARMED_RE = re.compile(
    r"MGLRU_RINGD_ARMED status=ok errno=0 epoch=(\d+) count=32 "
    r"slots=([0-9,]+) hold_ms=3000"
)

DONE_RE = re.compile(
    r"MGLRU_RINGD_DONE status=ok code=0 epoch=(\d+) count=32 slots=([0-9,]+) "
    r"isolated=0x([0-9a-f]{8}) pageout=0x([0-9a-f]{8}) "
    r"reclaimed=0x([0-9a-f]{8}) recent=0x([0-9a-f]{8}) "
    r"confirmed=(\d+) rejected=(\d+) reason=charge"
)

WAVE_RE = re.compile(
    r"MGLRU_RINGD_WAVE wave=([12]) epoch=(\d+) samples_seen=(\d+) "
    r"hot_touches=(\d+) pre_arm_evicted=0 pre_write_evicted=0 triggered=1 "
    r"pages_written=(\d+) elapsed_ms=(\d+) iso_cnt=32 rec_cnt=32 "
    r"exact_match=1 evicted_cnt=32 cold_evicted=32 hot_evicted=0 "
    r"anon_evicted=0 extra_evicted=0 missed_reclaimed=0 "
    r"nominated=([0-9a-f]{64}) reclaimed_bm=([0-9a-f]{64}) "
    r"file_evicted=([0-9a-f]{64})"
)

MEMCG_RE = re.compile(
    r"MGLRU_RINGD_MEMCG wave=([12]) cur_before=(\d+) limit=(\d+) "
    r"cur_after=(\d+) setup_max=0 setup_steal=0 max_events=(\d+) "
    r"oom=0 oom_kill=0 pgscan=(\d+) pgsteal=(\d+) "
    r"pgscan_direct=(\d+) pgsteal_direct=(\d+) "
    r"bg_scan=(-?\d+) bg_steal=(-?\d+) "
    r"scan_extra=(-?\d+) steal_extra=(-?\d+)"
)

EXIT_RE = re.compile(
    r"MGLRU_RINGD_EXIT status=ok reason=max_dones samples=(\d+) "
    r"armed=2 dones=2 canceled=0 confirmed=64 rejected=0 "
    r"resets=0 resyncs=0 empty_wakeups=(\d+)"
)

SUMMARY_RE = re.compile(
    r"MGLRU_RINGD_SUMMARY mode=(mglru-ringd-cold[01]) waves=2 daemon_rc=0 "
    r"eof_clean=1 max_nr_gens=(\d+) samples=(\d+) hot_touches=(\d+) "
    r"total_confirmed=64 total_evicted=64 total_cold_evicted=64 "
    r"total_hot_evicted=0 total_anon_evicted=0 waves_disjoint=1 "
    r"total_pgscan=(\d+) total_pgsteal=64 total_scan_extra=(-?\d+) "
    r"total_steal_extra=0 cold_mask=([0-9a-f]{64}) hot_mask=([0-9a-f]{64}) "
    r"total_evicted_bm=([0-9a-f]{64}) data_ok=1 pressure_ok=1 "
    r"post_resident=1 oom=0 oom_kill=0"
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


def _parse_cold_file_slots(slots_str, expected_count, cold_start, prior_evicted):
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
            ("slot escaped cold half", slot, cold_start),
        )
        idx = slot - UP_MGLRU_PAGES
        bit = 1 << idx
        _check((mask & bit) == 0, ("duplicate slot in batch", slot))
        _check((prior_evicted & bit) == 0, ("re-nominated already evicted slot", slot))
        indices.append(idx)
        mask |= bit
    return indices, mask


def verify_mglru_ringd(take, mode, *, regular=False):
    _check(mode in ("mglru-ringd-cold0", "mglru-ringd-cold1"), mode)
    cold1 = mode == "mglru-ringd-cold1"
    cold_start = HALF_PAGES if cold1 else 0
    expected_cold_mask = COLD1_MASK if cold1 else COLD0_MASK
    expected_hot_mask = COLD0_MASK if cold1 else COLD1_MASK
    anon = 0 if regular else TEST_PAGES
    suffix = " regular_file=1 file_bytes=1056768 offset=4096 dontfork=1" if regular else ""

    ready_line = take("MGLRU_RINGD_READY ")
    _check_no_addr_leak(ready_line)
    _check(ready_line == READY_EXPECTED, ready_line)

    setup_line = take("MGLRU_RINGD_SETUP ")
    _check_no_addr_leak(setup_line)
    _check(
        setup_line
        == (
            f"MGLRU_RINGD_SETUP mode={mode} pages=256 half=128 waves=2 batch=32 "
            "owner_cg=pagerlab daemon_cg=root stdin_devnull=1 owner_ring_closed=1" + suffix
        ),
        setup_line,
    )

    total_samples = 0
    last_epoch = 0
    hot_young_rounds = 0
    max_nr_gens = 0
    total_evicted = 0
    sum_pgscan = 0
    sum_scan_extra = 0

    for wave in range(1, WAVES + 1):
        wave_samples = 0
        expected_file_present = TEST_PAGES - total_evicted.bit_count()
        pending_epoch = None
        pending_slots = None
        pending_indices = []
        pending_nom_mask = 0

        while True:
            line = take(("MGLRU_RINGD_SAMPLE ", "MGLRU_RINGD_ARMED "))
            _check_no_addr_leak(line)
            if line.startswith("MGLRU_RINGD_SAMPLE "):
                _check(pending_epoch is None, ("extra SAMPLE after picking batch", line))
                ms = SAMPLE_RE.fullmatch(line)
                _check(ms is not None, line)
                sample_idx = int(ms[1])
                epoch = int(ms[2])
                full = int(ms[3])
                file_present = int(ms[4])
                young = int(ms[5])
                tracked = int(ms[6])
                aged = int(ms[7])
                max_seq = int(ms[8])
                min_anon = int(ms[9])
                min_file = int(ms[10])
                nr_gens = int(ms[11])
                picks = int(ms[12])
                slots_str = ms[13]
                upm = ms[14]

                total_samples += 1
                wave_samples += 1
                _check(wave_samples <= MAX_SAMPLES_PER_WAVE, line)
                _check(sample_idx == total_samples and epoch == last_epoch + 1, line)
                last_epoch = epoch

                _check(full == (1 if total_samples == 1 else 0), line)
                _check(
                    f" anon_pages={anon} file_pages=256 anon_present={anon} " in line
                    and file_present == expected_file_present
                    and tracked == anon + expected_file_present,
                    line,
                )
                _check(
                    2 <= nr_gens <= 4
                    and max_seq - min_file + 1 == nr_gens
                    and min_anon <= max_seq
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
                        and young == HALF_PAGES,
                        line,
                    )
                    hot_young_rounds += 1
                else:
                    _check(young == HALF_PAGES, line)
                    hot_young_rounds += 1
                    if picks > 0:
                        _check(picks == BATCH and upm == "ok", line)
                        pending_indices, pending_nom_mask = _parse_cold_file_slots(
                            slots_str, BATCH, cold_start, total_evicted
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
            arm_epoch = int(ma[1])
            arm_slots = ma[2]
            _check(
                pending_epoch is not None
                and arm_epoch == pending_epoch
                and arm_slots == pending_slots,
                line,
            )
            if wave == 1:
                _check(total_samples >= 3 and hot_young_rounds >= 2, line)
            break

        done_line = take("MGLRU_RINGD_DONE ")
        _check_no_addr_leak(done_line)
        md = DONE_RE.fullmatch(done_line)
        _check(md is not None, done_line)
        done_epoch = int(md[1])
        done_slots = md[2]
        iso = int(md[3], 16)
        po = int(md[4], 16)
        rec = int(md[5], 16)
        recent = int(md[6], 16)
        confirmed = int(md[7])
        rejected = int(md[8])

        _check(done_epoch == pending_epoch and done_slots == pending_slots, done_line)
        _check(
            iso == 0xFFFFFFFF
            and rec == 0xFFFFFFFF
            and po == 0
            and recent == 0
            and confirmed == BATCH
            and rejected == 0,
            done_line,
        )

        reclaimed_mask = 0
        for bit_pos, fidx in enumerate(pending_indices):
            if rec & (1 << bit_pos):
                reclaimed_mask |= 1 << fidx
        _check(reclaimed_mask == pending_nom_mask, done_line)

        wave_line = take("MGLRU_RINGD_WAVE ")
        _check_no_addr_leak(wave_line)
        mw = WAVE_RE.fullmatch(wave_line)
        _check(mw is not None and int(mw[1]) == wave, wave_line)
        w_epoch = int(mw[2])
        w_samples = int(mw[3])
        w_touches = int(mw[4])
        pages_written = int(mw[5])
        elapsed_ms = int(mw[6])
        w_nom = int(mw[7], 16)
        w_rec = int(mw[8], 16)
        w_ev = int(mw[9], 16)

        _check(
            w_epoch == pending_epoch
            and w_samples == total_samples
            and w_touches == total_samples
            and 1 <= pages_written <= WAVE_PRESSURE_BUDGET
            and 0 <= elapsed_ms < TRIGGER_TIMEOUT_MS,
            wave_line,
        )
        _check(
            w_nom == pending_nom_mask
            and w_rec == reclaimed_mask
            and w_ev == reclaimed_mask
            and w_ev.bit_count() == BATCH
            and (w_ev & expected_cold_mask) == w_ev
            and (w_ev & expected_hot_mask) == 0
            and (w_ev & total_evicted) == 0,
            wave_line,
        )

        cg_line = take("MGLRU_RINGD_MEMCG ")
        _check_no_addr_leak(cg_line)
        mc = MEMCG_RE.fullmatch(cg_line)
        _check(mc is not None and int(mc[1]) == wave, cg_line)
        cur_before, limit, cur_after = int(mc[2]), int(mc[3]), int(mc[4])
        max_events = int(mc[5])
        pgscan, pgsteal = int(mc[6]), int(mc[7])
        pgscan_direct, pgsteal_direct = int(mc[8]), int(mc[9])
        bg_scan, bg_steal = int(mc[10]), int(mc[11])
        scan_extra, steal_extra = int(mc[12]), int(mc[13])

        _check(
            cur_before > 0
            and limit > cur_before
            and limit % PAGE == 0
            and cur_after > 0
            and max_events >= 1
            and pgsteal == BATCH
            and pgsteal_direct == BATCH
            and bg_steal == pgsteal - pgsteal_direct == 0
            and steal_extra == pgsteal - BATCH == 0
            and pgscan >= pgsteal
            and pgscan_direct == pgscan
            and bg_scan == pgscan - pgscan_direct == 0
            and scan_extra == pgscan - BATCH >= 0,
            cg_line,
        )

        total_evicted |= w_ev
        sum_pgscan += pgscan
        sum_scan_extra += scan_extra

    exit_line = take("MGLRU_RINGD_EXIT ")
    _check_no_addr_leak(exit_line)
    me = EXIT_RE.fullmatch(exit_line)
    _check(me is not None, exit_line)
    exit_samples = int(me[1])
    empty_wakeups = int(me[2])
    _check(
        exit_samples == total_samples and total_samples >= 4 and empty_wakeups <= 64,
        exit_line,
    )

    sum_line = take("MGLRU_RINGD_SUMMARY ")
    _check_no_addr_leak(sum_line)
    msum = SUMMARY_RE.fullmatch(sum_line)
    _check(msum is not None and msum[1] == mode, sum_line)
    s_max_gens = int(msum[2])
    s_samples = int(msum[3])
    s_touches = int(msum[4])
    s_pgscan = int(msum[5])
    s_scan_extra = int(msum[6])
    s_cold_mask = int(msum[7], 16)
    s_hot_mask = int(msum[8], 16)
    s_tot_ev = int(msum[9], 16)

    _check(
        s_max_gens == 4
        and max_nr_gens == 4
        and s_samples == total_samples
        and s_touches == total_samples
        and s_pgscan == sum_pgscan
        and s_scan_extra == sum_scan_extra >= 0
        and s_cold_mask == expected_cold_mask
        and s_hot_mask == expected_hot_mask
        and s_tot_ev == total_evicted
        and total_evicted.bit_count() == WAVES * BATCH
        and (total_evicted & expected_cold_mask) == total_evicted
        and (total_evicted & expected_hot_mask) == 0,
        sum_line,
    )

    _check(take("END ") == f"END {mode} 0", mode)
