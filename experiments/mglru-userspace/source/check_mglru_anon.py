#!/usr/bin/env python3
"""Verify serial output of the mglru-anon guest test (UP_PRE_MGLRU_ENABLE_ANON)."""
import re
import sys

TEST_PAGES = 64
NOM_PICK_LIMIT = 56
NOM_COUNT = 4
CLEAR_START = 60
CLEAR_COUNT = 2

ANON_TOUCH_MASK = (1 << 3) | (1 << 27) | (1 << 58)
CLEAR_MASK = (1 << 60) | (1 << 61)
NOM_ALLOWED_MASK = (1 << NOM_PICK_LIMIT) - 1

ENABLE_EXPECTED = (
    "MGLRU_ANON_ENABLE root_cg_rej=1 unbound_rej=1 bad_vma_rej=1 dual_range_rej=1 "
    "pre_ring_eacces=1 legacy_enable_rej=1 bad_nid_rej=1 non_owner_exdev=1 "
    "null_arg_efault=1 enable_ok=1 dup_anon_ebusy=1 dup_dual_rej=1 file_set_ebusy=1"
)

EPOCH_EXPECTED = (
    "MGLRU_ANON_EPOCH seq=1 anon_pages=64 file_pages=0 anon_present=64 "
    "file_row_zero=1 tail_zero=1 apply_file_einval=1 post_revoke_file_rej=1"
)

R1_RE = re.compile(
    r"MGLRU_ANON_R1 ring_open_ok=1 bad_arg_einval=1 non_owner_exdev=1 "
    r"dup_ring_ebusy=1 epoch_ebusy=1 seq=1 full=1 anon_pages=64 file_pages=0 "
    r"adds=64 mods=0 dels=0 changes=64 file_events=0 "
    r"anon_young=(\d+) anon_elig=(\d+) drained_timeout=1"
)

YOUNG_RE = re.compile(
    r"MGLRU_ANON_YOUNG r2_seq=2 r2_mods=(\d+) r2_cleared=1 r3_seq=3 r3_changes=0 "
    r"r4_seq=4 r4_mods=3 r4_mask=([0-9a-f]{16}) r4_young=1 "
    r"r5_seq=5 r5_mods=3 r5_mask=([0-9a-f]{16}) r5_cleared=1"
)

GUARD_EXPECTED = (
    "MGLRU_ANON_GUARD arm_swap_bad_arg_einval=1 arm_swap_file_einval=1 "
    "arm_swap_mixed_einval=1 arm_file_only_rej=1 arm_bg_file_only_rej=1 "
    "enter_file_rej=1 empty_cancel_enoent=1 ready_seq=6"
)

ARM_RE = re.compile(
    r"MGLRU_ANON_ARM seq=6 count=4 nom_mask=([0-9a-f]{16}) "
    r"sq_head_adv=1 busy_ebusy=1 idle_quiet=1 out_zapped=2 out_select_rc=0 "
    r"out_read=0 out_except=0 out_poll_revents=0x0 out_no_done=1"
)

CLEAR_RE = re.compile(
    r"MGLRU_ANON_CLEAR clear_mask=([0-9a-f]{16}) clear_zapped=2 nom_resident=4 "
    r"sel_rc=1 except_ready=1 read_ready=0 poll_rc=1 only_pollpri=1 "
    r"no_hup_err=1 no_done=1 still_armed_ebusy=1"
)

CANCEL_EXPECTED = (
    "MGLRU_ANON_CANCEL cancel_ok=1 cq_avail=1 done_seq=6 status_ecanceled=1 "
    "zero_work=1 second_cancel_enoent=1 extra_done=0 evicted=0"
)

REARM_RE = re.compile(
    r"MGLRU_ANON_REARM seq=(\d+) full=([01]) anon_pages=64 file_pages=0 "
    r"adds=(\d+) mods=(\d+) dels=(\d+) changes=(\d+) present=62 "
    r"cleared_absent=1 nom_elig=4 cleared_slot_einval=1 rearm_ok=1 "
    r"rearm_quiet=1 rearm_cancel_ecanceled=1"
)

REVOKE_EXPECTED = (
    "MGLRU_ANON_REVOKE poll_hup=1 poll_err=1 no_pollpri=1 refresh_estale=1 "
    "resync_estale=1 arm_swap_estale=1 enter_estale=1 post_revoke_file_rej=1"
)

COMPLETE_EXPECTED = (
    "MGLRU_ANON_COMPLETE data_ok=1 resident=62 nom_evicted=0 reclaimed=0 "
    "max_events=0 oom=0 oom_kill=0"
)


def _check(ok, context):
    if not ok:
        raise ValueError(context)


def verify_mglru_anon(take, mode="mglru-anon"):
    _check(mode == "mglru-anon", mode)

    _check(take("MGLRU_ANON_ENABLE ") == ENABLE_EXPECTED, "anon enable")
    _check(take("MGLRU_ANON_EPOCH ") == EPOCH_EXPECTED, "anon epoch")

    r1_line = take("MGLRU_ANON_R1 ")
    m1 = R1_RE.fullmatch(r1_line)
    _check(m1 is not None, r1_line)
    anon_young, anon_elig = int(m1[1]), int(m1[2])
    _check(
        0 < anon_young <= TEST_PAGES and 2 * NOM_COUNT <= anon_elig <= TEST_PAGES,
        r1_line,
    )

    y_line = take("MGLRU_ANON_YOUNG ")
    my = YOUNG_RE.fullmatch(y_line)
    _check(my is not None, y_line)
    r2_mods = int(my[1])
    r4_mask = int(my[2], 16)
    r5_mask = int(my[3], 16)
    _check(
        r2_mods == anon_young and r4_mask == ANON_TOUCH_MASK and r5_mask == ANON_TOUCH_MASK,
        (r1_line, y_line),
    )

    _check(take("MGLRU_ANON_GUARD ") == GUARD_EXPECTED, "anon guard")

    arm_line = take("MGLRU_ANON_ARM ")
    ma = ARM_RE.fullmatch(arm_line)
    _check(ma is not None, arm_line)
    nom_mask = int(ma[1], 16)
    _check(
        nom_mask.bit_count() == NOM_COUNT
        and (nom_mask & NOM_ALLOWED_MASK) == nom_mask
        and (nom_mask & CLEAR_MASK) == 0,
        arm_line,
    )

    clear_line = take("MGLRU_ANON_CLEAR ")
    if clear_line.startswith("MGLRU_ANON_CLEAR madvise_diff=1 "):
        raise ValueError(f"madvise DONTNEED semantics differed: {clear_line}")
    mc = CLEAR_RE.fullmatch(clear_line)
    _check(mc is not None, clear_line)
    clear_mask = int(mc[1], 16)
    _check(clear_mask == CLEAR_MASK and (clear_mask & nom_mask) == 0, clear_line)

    _check(take("MGLRU_ANON_CANCEL ") == CANCEL_EXPECTED, "anon cancel")

    rearm_line = take("MGLRU_ANON_REARM ")
    mr = REARM_RE.fullmatch(rearm_line)
    _check(mr is not None, rearm_line)
    re_seq, re_full, adds, mods, dels, changes = map(int, mr.groups())
    _check(re_seq >= 7 and changes == adds + mods + dels, rearm_line)
    if re_full == 1:
        _check(
            adds == TEST_PAGES - CLEAR_COUNT and mods == 0 and dels == 0,
            rearm_line,
        )
    else:
        _check(adds == 0 and dels == CLEAR_COUNT, rearm_line)

    _check(take("MGLRU_ANON_REVOKE ") == REVOKE_EXPECTED, "anon revoke")
    _check(take("MGLRU_ANON_COMPLETE ") == COMPLETE_EXPECTED, "anon complete")
    _check(take("END ") == f"END {mode} 0", mode)


def _run_cli(stream, mode="mglru-anon"):
    _check(mode == "mglru-anon", mode)
    lines = [ln.rstrip("\r\n") for ln in stream]
    for ln in lines:
        _check(not re.search(r"BUG:|WARNING:|Oops:|Kernel panic", ln), ln)

    records = iter(
        ln
        for ln in lines
        if ln in ("START", "END")
        or ln.startswith(("START ", "START\t", "MGLRU_", "END ", "END\t", "BATCH_COMPLETE"))
    )

    def take(prefix):
        ln = next(records, None)
        _check(ln is not None and ln.startswith(prefix), (prefix, ln))
        return ln

    _check(take("START ") == f"START {mode}", mode)
    verify_mglru_anon(take, mode)
    _check(take("BATCH_COMPLETE ") == "BATCH_COMPLETE failed=0", "batch complete")
    extra = next(records, None)
    _check(extra is None, ("unexpected extra record", extra))


if __name__ == "__main__":
    if len(sys.argv) > 2:
        raise SystemExit(f"usage: {sys.argv[0]} [serial.log]")
    if len(sys.argv) == 2:
        with open(sys.argv[1], "r", encoding="utf-8", errors="replace") as fh:
            _run_cli(fh)
    else:
        _run_cli(sys.stdin)
