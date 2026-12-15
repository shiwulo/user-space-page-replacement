#!/usr/bin/env python3
"""Verify serial output of the mglru-ring shared-memory CQ/SQ UAPI guest test."""
import re

ANON_MOD_MASK = (1 << 3) | (1 << 27) | (1 << 58)
FILE_MOD_MASK = (1 << 5) | (1 << 31) | (1 << 61)
COLD_EVICT_MASK = (1 << 0) | (1 << 1) | (1 << 2) | (1 << 4)

OPEN_EXPECTED = (
    "MGLRU_RING_OPEN pre_enable_eacces=1 bad_arg_einval=1 non_owner_exdev=1 "
    "dup_ring_ebusy=1 epoch_busy=1"
)

MMAP_EXPECTED = (
    "MGLRU_RING_MMAP writable_cq=1 mprotect_cq=1 private_cq=1 private_sq=1 "
    "bad_off_cq=1 bad_off_sq=1 bad_len_cq=1 bad_len_sq=1 hdr_ok=1"
)

INIT_EXPECTED = "MGLRU_RING_INIT idle_timeout=1 empty_enter_eagain=1"

R1_RE = re.compile(
    r"MGLRU_RING_R1 seq=1 full=1 anon_pages=64 file_pages=64 adds=128 mods=0 dels=0 changes=128 "
    r"anon_young=(\d+) file_young=(\d+) anon_elig=(\d+) file_elig=(\d+) "
    r"pa_aligned=1 pa_unique=1 pa_zero_nonelig=1 drained_timeout=1"
)

R2_RE = re.compile(
    r"MGLRU_RING_R2 seq=2 full=0 adds=0 mods=(\d+) dels=0 changes=(\d+) "
    r"all_young_cleared=1 pa_aligned=1"
)

R3_EXPECTED = "MGLRU_RING_R3 seq=3 full=0 adds=0 mods=0 dels=0 changes=0"

R4_RE = re.compile(
    r"MGLRU_RING_R4 seq=4 full=0 adds=0 mods=6 dels=0 changes=6 "
    r"anon_mod=([0-9a-f]{16}) file_mod=([0-9a-f]{16}) all_young_set=1"
)

SQ_RE = re.compile(
    r"MGLRU_RING_SQ stale_estale=1 dup_einval=1 evict_status=0 evict_count=4 "
    r"isolated=0x0000000f reclaimed=0x0000000f pageout=0x00000000 recent=0x00000000 "
    r"file_evicted=([0-9a-f]{16}) anon_evicted=0000000000000000 "
    r"replay_estale=1 del_seq=5 del_count=4 del_mask=([0-9a-f]{16}) "
    r"recent_status=0 recent_mask=0x00000001 recent_kept=1 "
    r"bad_sq_tail_einval=1 bad_cq_head_einval=1 empty_again_eagain=1"
)

REVOKE_EXPECTED = "MGLRU_RING_REVOKE poll_hup=1 poll_err=1 refresh_estale=1 enter_estale=1"

OVERFLOW_RE = re.compile(
    r"MGLRU_RING_OVERFLOW pages=4096 refreshes=(\d+) enospc=1 flag_set=1 overflows=(\d+) "
    r"resync_ok=1 flag_cleared=1 resync_full=1 resync_adds=8192 resync_changes=8192"
)


def _check(ok, context):
    if not ok:
        raise ValueError(context)


def verify_mglru_ring(take):
    _check(take("MGLRU_RING_OPEN ") == OPEN_EXPECTED, "ring open")
    _check(take("MGLRU_RING_MMAP ") == MMAP_EXPECTED, "ring mmap")
    _check(take("MGLRU_RING_INIT ") == INIT_EXPECTED, "ring init")

    r1_line = take("MGLRU_RING_R1 ")
    m1 = R1_RE.fullmatch(r1_line)
    _check(m1 is not None, r1_line)
    ay, fy, ae, fe = map(int, m1.groups())
    _check(0 < ay <= 64 and 0 < fy <= 64 and 0 < ae <= 64 and 0 < fe <= 64, r1_line)

    r2_line = take("MGLRU_RING_R2 ")
    m2 = R2_RE.fullmatch(r2_line)
    _check(m2 is not None, r2_line)
    mods2, chg2 = map(int, m2.groups())
    _check(mods2 == chg2 == ay + fy, (r1_line, r2_line))

    _check(take("MGLRU_RING_R3 ") == R3_EXPECTED, "ring r3")

    r4_line = take("MGLRU_RING_R4 ")
    m4 = R4_RE.fullmatch(r4_line)
    _check(m4 is not None, r4_line)
    _check(int(m4[1], 16) == ANON_MOD_MASK and int(m4[2], 16) == FILE_MOD_MASK, r4_line)

    sq_line = take("MGLRU_RING_SQ ")
    msq = SQ_RE.fullmatch(sq_line)
    _check(msq is not None, sq_line)
    _check(int(msq[1], 16) == COLD_EVICT_MASK and int(msq[2], 16) == COLD_EVICT_MASK, sq_line)

    _check(take("MGLRU_RING_REVOKE ") == REVOKE_EXPECTED, "ring revoke")

    ov_line = take("MGLRU_RING_OVERFLOW ")
    mov = OVERFLOW_RE.fullmatch(ov_line)
    _check(mov is not None, ov_line)
    refreshes, overflows = map(int, mov.groups())
    _check(1 <= refreshes <= 10 and overflows >= 1, ov_line)

    _check(take("MGLRU_RING_COMPLETE ") == "MGLRU_RING_COMPLETE data_ok=1 oom=0", "complete")
    _check(take("END ") == "END mglru-ring 0", "end")
