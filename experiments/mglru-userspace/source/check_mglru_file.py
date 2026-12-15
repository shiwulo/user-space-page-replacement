#!/usr/bin/env python3
"""Verify serial output of mglru-file-cold0 / mglru-file-cold1 end-to-end guest runs."""
import re

UP_MGLRU_PAGES = 8192
TEST_PAGES = 64
HALF_PAGES = 32
SAMPLE_ROUNDS = 5
EVICT_BATCH = 8

SAMPLE_RE = re.compile(
    r"MGLRU_SAMPLE status=ok errno=0 epoch=(\d+) nid=0 anon_pages=64 file_pages=64 "
    r"anon_present=64 file_present=64 young=(\d+) invalidated=0 tracked=(\d+) "
    r"gap=0 aged=([01]) max_seq=(\d+) min_anon=(\d+) min_file=(\d+) nr_gens=(\d+) "
    r"picks=(\d+) slots=([0-9,-]+) upm=([a-z_]+)"
)

EVICT_RE = re.compile(
    r"MGLRU_EVICT status=ok errno=0 epoch=(\d+) count=(\d+) slots=([0-9,]+) "
    r"isolated=0x([0-9a-f]{8}) pageout=0x([0-9a-f]{8}) reclaimed=0x([0-9a-f]{8}) "
    r"recent=0x([0-9a-f]{8}) confirmed=(\d+) rejected=(\d+) rereads=(\d+)"
)

CHECK_RE = re.compile(
    r"MGLRU_CHECK mode=(mglru-file-cold[01]) cold_mask=([0-9a-f]{16}) hot_mask=([0-9a-f]{16}) "
    r"nominated=([0-9a-f]{16}) file_before=([0-9a-f]{16}) file_after=([0-9a-f]{16}) "
    r"file_evicted=([0-9a-f]{16}) anon_evicted=([0-9a-f]{16}) evicted_count=(\d+)"
)

QUIT_RE = re.compile(
    r"MGLRU_QUIT status=ok resets=0 released=(\d+) invalidated=0 add_errors=0 confirm_errors=0"
)

APPLY_NEG_EXPECTED = (
    "MGLRU_APPLY_NEG result_pre_enable=1 apply_pre_enable=1 result_pre_epoch=1 "
    "result_pre_apply=1 count_zero=1 count_over=1 bad_reserved=1 oob_anon=1 "
    "oob_file=1 oob_max=1 dup_slot=1 trailing_nonzero=1 bad_seq_zero=1 "
    "bad_seq_future=1 result_still_eagain=1 apply_ok=1 result_repeat=1 "
    "evicted_one=1 replay_estale=1 recent_blocked=1 revoke_estale=1"
)


def _check(ok, context):
    if not ok:
        raise ValueError(context)


def _parse_cold_file_slots(slots_str, expected_count, cold_start):
    if slots_str == "-":
        _check(expected_count == 0, ("empty slots with positive count", expected_count))
        return 0
    parts = slots_str.split(",")
    _check(len(parts) == expected_count, (slots_str, expected_count))
    mask = 0
    for item in parts:
        _check(item.isascii() and item.isdigit(), item)
        slot = int(item)
        _check(UP_MGLRU_PAGES + cold_start <= slot < UP_MGLRU_PAGES + cold_start + HALF_PAGES,
               ("slot escaped cold half", slot, cold_start))
        idx = slot - UP_MGLRU_PAGES
        bit = 1 << idx
        _check((mask & bit) == 0, ("duplicate slot", slot))
        mask |= bit
    return mask


def verify_mglru_file(take, mode):
    _check(mode in ("mglru-file-cold0", "mglru-file-cold1"), mode)
    cold1 = mode == "mglru-file-cold1"
    cold_start = HALF_PAGES if cold1 else 0
    expected_cold_mask = 0xFFFFFFFF00000000 if cold1 else 0x00000000FFFFFFFF
    expected_hot_mask = (~expected_cold_mask) & 0xFFFFFFFFFFFFFFFF

    _check(
        take("MGLRU_READY ") == "MGLRU_READY status=ok window=4 swappiness=0 batch=8 slots=16384",
        mode,
    )

    last_slots = "-"
    last_picks = 0
    prior_picks = 0
    for expected_epoch in range(1, SAMPLE_ROUNDS + 1):
        line = take("MGLRU_SAMPLE ")
        m = SAMPLE_RE.fullmatch(line)
        _check(m is not None, line)
        epoch = int(m[1])
        young = int(m[2])
        tracked = int(m[3])
        aged = int(m[4])
        max_seq = int(m[5])
        min_anon = int(m[6])
        min_file = int(m[7])
        nr_gens = int(m[8])
        picks = int(m[9])
        slots_str = m[10]
        upm = m[11]

        _check(epoch == expected_epoch and tracked == 2 * TEST_PAGES, line)
        _check(2 <= nr_gens <= 4 and max_seq - min_file + 1 == nr_gens and min_anon <= max_seq, line)
        _check(aged in (0, 1), line)

        if expected_epoch == 1:
            _check(upm == "warmup" and picks == 0 and slots_str == "-" and young > 0, line)
        else:
            # Hot half (32 file pages) was touched before samples 2..5.
            _check(young == HALF_PAGES, line)
            _check(0 <= picks <= EVICT_BATCH, line)
            if picks > 0:
                _check(upm == "ok", line)
                _parse_cold_file_slots(slots_str, picks, cold_start)
            else:
                _check(slots_str == "-" and upm in ("need_aging", "no_candidate"), line)
            if expected_epoch < SAMPLE_ROUNDS:
                prior_picks += picks
        last_picks = picks
        last_slots = slots_str

    # Final sample before evict must have made positive cold-half nominations.
    _check(0 < last_picks <= EVICT_BATCH and last_slots != "-", (last_picks, last_slots))
    sample_mask = _parse_cold_file_slots(last_slots, last_picks, cold_start)

    ev_line = take("MGLRU_EVICT ")
    em = EVICT_RE.fullmatch(ev_line)
    _check(em is not None, ev_line)
    ev_epoch = int(em[1])
    ev_count = int(em[2])
    ev_slots = em[3]
    iso = int(em[4], 16)
    po = int(em[5], 16)
    rec = int(em[6], 16)
    recent = int(em[7], 16)
    confirmed = int(em[8])
    rejected = int(em[9])
    rereads = int(em[10])

    full_mask = (1 << ev_count) - 1
    _check(ev_epoch == SAMPLE_ROUNDS and ev_count == last_picks and ev_slots == last_slots, ev_line)
    _check(iso == full_mask and rec == full_mask and po == 0 and recent == 0, ev_line)
    _check(confirmed == ev_count and rejected == 0 and rereads == 0, ev_line)
    ev_mask = _parse_cold_file_slots(ev_slots, ev_count, cold_start)
    _check(ev_mask == sample_mask, (ev_mask, sample_mask))

    chk_line = take("MGLRU_CHECK ")
    cm = CHECK_RE.fullmatch(chk_line)
    _check(cm is not None, chk_line)
    _check(cm[1] == mode, chk_line)
    cold_mask = int(cm[2], 16)
    hot_mask = int(cm[3], 16)
    nominated = int(cm[4], 16)
    file_before = int(cm[5], 16)
    file_after = int(cm[6], 16)
    file_evicted = int(cm[7], 16)
    anon_evicted = int(cm[8], 16)
    evicted_count = int(cm[9])

    _check(cold_mask == expected_cold_mask and hot_mask == expected_hot_mask, chk_line)
    _check(file_before == 0xFFFFFFFFFFFFFFFF and anon_evicted == 0, chk_line)
    _check(file_evicted == (file_before & ~file_after), chk_line)
    _check(nominated == ev_mask == file_evicted and evicted_count == ev_count, chk_line)
    _check((file_evicted & hot_mask) == 0 and (file_evicted & cold_mask) == file_evicted, chk_line)

    quit_line = take("MGLRU_QUIT ")
    qm = QUIT_RE.fullmatch(quit_line)
    _check(qm is not None and int(qm[1]) == prior_picks, quit_line)

    neg_line = take("MGLRU_APPLY_NEG ")
    _check(neg_line == APPLY_NEG_EXPECTED, neg_line)

    _check(take("MGLRU_COMPLETE ") == f"MGLRU_COMPLETE mode={mode} data_ok=1 oom=0", mode)
    _check(take("END ") == f"END {mode} 0", mode)
