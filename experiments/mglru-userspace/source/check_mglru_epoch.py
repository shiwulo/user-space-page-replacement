#!/usr/bin/env python3
"""Verify serial output of the mglru-epoch kernel observation guest test."""
import re

ANON_PICKS_MASK = (1 << 3) | (1 << 27) | (1 << 58)
FILE_PICKS_MASK = (1 << 5) | (1 << 31) | (1 << 61)
EXPECTED_PAGES = 64

EPOCH_RE = re.compile(
    r"MGLRU_EPOCH seq=(\d+) nid=(\d+) anon_pages=(\d+) file_pages=(\d+) "
    r"anon_present=(\d+) file_present=(\d+) anon_eligible=(\d+) file_eligible=(\d+) "
    r"anon_young=([0-9a-f]{16}) file_young=([0-9a-f]{16}) "
    r"tail_zero=([01]) swapped=(\d+) unsupported=(\d+)"
)

NEG_EXPECTED = (
    "MGLRU_NEG unbound_rejected=1 bad_nid_rejected=1 "
    "pre_enable_eacces=1 dup_enable_ebusy=1 legacy_eacces=1 "
    "bad_reserved_einval=1 bad_bytes_einval=3 bad_null_rejected=1 "
    "revoke_estale=1 revoke_dup_estale=1 reenable_rejected=1 "
    "anon_remap_seq=1 anon_remap_estale=1 "
    "file_remap_seq=1 file_remap_estale=1"
)


def _check(ok, context):
    if not ok:
        raise ValueError(context)


def verify_mglru_epoch(take):
    for expected_seq in range(1, 5):
        line = take("MGLRU_EPOCH ")
        m = EPOCH_RE.fullmatch(line)
        _check(m is not None, line)
        seq = int(m[1])
        nid = int(m[2])
        anon_pages = int(m[3])
        file_pages = int(m[4])
        anon_present = int(m[5])
        file_present = int(m[6])
        anon_eligible = int(m[7])
        file_eligible = int(m[8])
        anon_young = int(m[9], 16)
        file_young = int(m[10], 16)
        tail_zero = int(m[11])
        swapped = int(m[12])
        unsupported = int(m[13])

        _check(seq == expected_seq and nid == 0, line)
        _check(anon_pages == EXPECTED_PAGES and file_pages == EXPECTED_PAGES, line)
        _check(anon_present == EXPECTED_PAGES and file_present == EXPECTED_PAGES, line)
        _check(0 < anon_eligible <= EXPECTED_PAGES and 0 < file_eligible <= EXPECTED_PAGES, line)
        _check(tail_zero == 1 and swapped == 0 and unsupported == 0, line)

        if expected_seq == 1:
            _check(anon_young != 0 and file_young != 0, line)
        elif expected_seq in (2, 4):
            _check(anon_young == 0 and file_young == 0, line)
        elif expected_seq == 3:
            _check(anon_young == ANON_PICKS_MASK and file_young == FILE_PICKS_MASK, line)

    neg = take("MGLRU_NEG ")
    _check(neg == NEG_EXPECTED, neg)
    _check(take("MGLRU_COMPLETE ") == "MGLRU_COMPLETE data_ok=1 oom=0", "complete")
    _check(take("END ") == "END mglru-epoch 0", "end")
