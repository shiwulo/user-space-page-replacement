#!/usr/bin/env python3
"""Verify serial output of mglru-max-cold0 / mglru-max-cold1 guest runs."""
import re

PAGE = 4096
TEST_PAGES = 256
HALF_PAGES = 128
PRESSURE_PAGES = 512
BATCH = 32
TRIGGER_TIMEOUT_MS = 10000

COLD0_MASK = (1 << HALF_PAGES) - 1
COLD1_MASK = COLD0_MASK << HALF_PAGES

PREP_RE = re.compile(
    r"MGLRU_MAX_PREP mode=(mglru-max-cold[01]) pages=256 half=128 rounds=4 "
    r"tracked=512 hot_young=128 max_seq=(\d+) min_file=(\d+) nr_gens=(\d+)"
)

CANCEL_EXPECTED = (
    "MGLRU_MAX_CANCEL empty_enoent=1 arm_ok=1 sq_head_adv=1 refresh_ebusy=1 "
    "enter_ebusy=1 arm_ebusy=1 resync_ebusy=1 cancel_ecanceled=1 "
    "post_cancel_enoent=1 evicted=0"
)

ARM_RE = re.compile(
    r"MGLRU_MAX_ARM seq=5 picks=32 sq_poisoned=1 no_immediate_done=1 "
    r"pre_evicted=0 nominated=([0-9a-f]{64})"
)

DONE_RE = re.compile(
    r"MGLRU_MAX_DONE pre_write_no_done=1 triggered=1 cq_avail=1 got_done=1 "
    r"pages_written=(\d+) elapsed_ms=(\d+) seq=5 status=0 count=32 "
    r"isolated=0xffffffff reclaimed=0xffffffff pageout=0x00000000 recent=0x00000000 "
    r"iso_cnt=32 rec_cnt=32 confirmed=32 rejected=0 upm_ok=1"
)

MEMCG_RE = re.compile(
    r"MGLRU_MAX_MEMCG cur_before=(\d+) limit=(\d+) cur_after=(\d+) "
    r"setup_max=0 setup_steal=0 max_events=(\d+) oom=0 oom_kill=0 "
    r"pgscan_direct=(\d+) pgsteal_direct=(\d+) scan_extra=(-?\d+) steal_extra=(-?\d+)"
)

CHECK_RE = re.compile(
    r"MGLRU_MAX_CHECK mode=(mglru-max-cold[01]) exact_match=1 evicted_cnt=32 "
    r"cold_evicted=32 hot_evicted=0 anon_evicted=0 "
    r"cold_mask=([0-9a-f]{64}) hot_mask=([0-9a-f]{64}) "
    r"nominated=([0-9a-f]{64}) file_evicted=([0-9a-f]{64})"
)


def _check(ok, context):
    if not ok:
        raise ValueError(context)


def verify_mglru_max(take, mode):
    _check(mode in ("mglru-max-cold0", "mglru-max-cold1"), mode)
    cold1 = mode == "mglru-max-cold1"
    expected_cold_mask = COLD1_MASK if cold1 else COLD0_MASK
    expected_hot_mask = COLD0_MASK if cold1 else COLD1_MASK

    prep_line = take("MGLRU_MAX_PREP ")
    mp = PREP_RE.fullmatch(prep_line)
    _check(mp is not None and mp[1] == mode, prep_line)
    max_seq, min_file, nr_gens = int(mp[2]), int(mp[3]), int(mp[4])
    _check(2 <= nr_gens <= 4 and max_seq - min_file + 1 == nr_gens, prep_line)

    _check(take("MGLRU_MAX_CANCEL ") == CANCEL_EXPECTED, "cancel")

    arm_line = take("MGLRU_MAX_ARM ")
    ma = ARM_RE.fullmatch(arm_line)
    _check(ma is not None, arm_line)
    nominated = int(ma[1], 16)
    _check(
        nominated.bit_count() == BATCH
        and (nominated & expected_cold_mask) == nominated
        and (nominated & expected_hot_mask) == 0,
        arm_line,
    )

    done_line = take("MGLRU_MAX_DONE ")
    md = DONE_RE.fullmatch(done_line)
    _check(md is not None, done_line)
    pages_written, elapsed_ms = int(md[1]), int(md[2])
    _check(
        1 <= pages_written <= PRESSURE_PAGES and 0 <= elapsed_ms < TRIGGER_TIMEOUT_MS,
        done_line,
    )

    cg_line = take("MGLRU_MAX_MEMCG ")
    mc = MEMCG_RE.fullmatch(cg_line)
    _check(mc is not None, cg_line)
    cur_before, limit, cur_after = int(mc[1]), int(mc[2]), int(mc[3])
    max_events, pgscan_direct, pgsteal_direct = int(mc[4]), int(mc[5]), int(mc[6])
    scan_extra, steal_extra = int(mc[7]), int(mc[8])
    _check(
        cur_before > 0
        and limit > cur_before
        and limit % PAGE == 0
        and cur_after > 0
        and max_events >= 1
        and pgsteal_direct == BATCH
        and steal_extra == pgsteal_direct - BATCH == 0
        and pgscan_direct >= pgsteal_direct
        and scan_extra == pgscan_direct - BATCH >= 0,
        cg_line,
    )

    chk_line = take("MGLRU_MAX_CHECK ")
    mk = CHECK_RE.fullmatch(chk_line)
    _check(mk is not None and mk[1] == mode, chk_line)
    cold_mask = int(mk[2], 16)
    hot_mask = int(mk[3], 16)
    chk_nominated = int(mk[4], 16)
    file_evicted = int(mk[5], 16)
    _check(
        cold_mask == expected_cold_mask
        and hot_mask == expected_hot_mask
        and chk_nominated == nominated
        and file_evicted == nominated
        and (file_evicted & expected_hot_mask) == 0
        and (file_evicted & expected_cold_mask) == file_evicted,
        chk_line,
    )

    _check(
        take("MGLRU_MAX_COMPLETE ")
        == f"MGLRU_MAX_COMPLETE mode={mode} data_ok=1 pressure_ok=1 post_resident=1 oom=0 oom_kill=0",
        mode,
    )
    _check(take("END ") == f"END {mode} 0", mode)
