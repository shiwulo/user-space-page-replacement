#!/usr/bin/env python3
"""Verify serial output of the mglru-perf-probe KVM guest PMU/PEBS probe."""
import re

PMU_RE = re.compile(
    r"MGLRU_PERF_PMU pmu=([A-Za-z0-9_.-]+) type=(-?\d+) pmu_name=([A-Za-z0-9_.-]+) "
    r"mem_loads=([01]) event=0x([0-9a-f]+) umask=0x([0-9a-f]+) ldlat=(\d+) "
    r"max_precise=(-?\d+) pebs_format=(-?\d+) num_counters=(-?\d+) version=(-?\d+)"
)

HW_RE = re.compile(
    r"MGLRU_PERF_HW usable=([01]) reason=(ok|no_pmu|no_mem_loads|bad_format|open_failed|mmap_failed|no_samples|no_valid_addr) "
    r"errno=(\d+) precise=([023]) period=(\d+) loads=(\d+) samples=(\d+) "
    r"lost_records=(\d+) lost_samples=(\d+) addr_nonzero=(\d+) in_buf=(\d+) "
    r"pa_nonzero=(\d+) valid_both=(\d+) bad_offset=(\d+)"
)

SW_RE = re.compile(
    r"MGLRU_PERF_SW status=(ok|open_failed|mmap_failed|no_samples) errno=(\d+) period=(\d+) "
    r"loads=(\d+) samples=(\d+) lost_records=(\d+) lost_samples=(\d+) "
    r"addr_nonzero=(\d+) in_buf=(\d+) pa_nonzero=(\d+) valid_both=(\d+) bad_offset=(\d+)"
)

DONE_RE = re.compile(
    r"MGLRU_PERF_DONE buf_pages=1024 pebs_usable=([01]) sw_samples=(\d+) "
    r"sw_data_valid=(\d+) hw_valid=(\d+)"
)


def _check(ok, context):
    if not ok:
        raise ValueError(context)


def _check_counts(samples, lost_rec, lost_smp, addr_nz, in_buf, pa_nz, valid, bad_off, ctx):
    _check(bad_off == 0, ("page offset mismatch", ctx))
    _check(0 <= valid <= in_buf <= addr_nz <= samples, ("addr hierarchy", ctx))
    _check(0 <= valid <= pa_nz <= samples, ("pa hierarchy", ctx))
    _check((lost_rec == 0) == (lost_smp == 0) or lost_smp >= lost_rec, ("lost counts", ctx))


def verify_mglru_perf(take):
    pmu_line = take("MGLRU_PERF_PMU ")
    pm = PMU_RE.fullmatch(pmu_line)
    _check(pm is not None, pmu_line)
    pmu_dir = pm[1]
    pmu_type = int(pm[2])
    mem_loads = int(pm[4])
    event_hex = int(pm[5], 16)
    umask_hex = int(pm[6], 16)
    ldlat = int(pm[7])
    if pmu_type < 0:
        _check(pmu_dir == "none" and mem_loads == 0 and event_hex == 0 and umask_hex == 0 and ldlat == 0,
               pmu_line)
    else:
        _check(pmu_dir != "none", pmu_line)

    hw_line = take("MGLRU_PERF_HW ")
    hm = HW_RE.fullmatch(hw_line)
    _check(hm is not None, hw_line)
    hw_usable = int(hm[1])
    hw_reason = hm[2]
    hw_errno = int(hm[3])
    hw_precise = int(hm[4])
    hw_period = int(hm[5])
    hw_loads = int(hm[6])
    hw_samples = int(hm[7])
    hw_lost_rec = int(hm[8])
    hw_lost_smp = int(hm[9])
    hw_addr_nz = int(hm[10])
    hw_in_buf = int(hm[11])
    hw_pa_nz = int(hm[12])
    hw_valid = int(hm[13])
    hw_bad_off = int(hm[14])

    _check(hw_period > 0, hw_line)
    _check_counts(hw_samples, hw_lost_rec, hw_lost_smp, hw_addr_nz,
                  hw_in_buf, hw_pa_nz, hw_valid, hw_bad_off, hw_line)

    if hw_usable == 1:
        _check(pmu_type >= 0 and mem_loads == 1 and hw_reason == "ok" and hw_errno == 0, hw_line)
        _check(hw_precise >= 2 and hw_loads > 0 and hw_valid > 0, hw_line)
    else:
        _check(hw_reason != "ok", hw_line)
        if hw_reason == "no_pmu":
            _check(pmu_type < 0 and hw_errno == 0 and hw_loads == 0 and hw_samples == 0 and hw_precise == 0,
                   hw_line)
        elif hw_reason == "no_mem_loads":
            _check(pmu_type >= 0 and mem_loads == 0 and hw_errno == 0 and hw_loads == 0 and hw_samples == 0 and hw_precise == 0,
                   hw_line)
        elif hw_reason == "bad_format":
            _check(pmu_type >= 0 and mem_loads == 1 and hw_errno == 0 and hw_loads == 0 and hw_samples == 0 and hw_precise == 0,
                   hw_line)
        elif hw_reason == "open_failed":
            _check(pmu_type >= 0 and mem_loads == 1 and hw_errno > 0 and hw_loads == 0 and hw_samples == 0 and hw_precise == 0,
                   hw_line)
        elif hw_reason == "mmap_failed":
            _check(hw_errno > 0 and hw_precise >= 2 and hw_loads == 0 and hw_samples == 0, hw_line)
        elif hw_reason == "no_samples":
            _check(hw_errno == 0 and hw_precise >= 2 and hw_loads > 0 and hw_samples == 0, hw_line)
        elif hw_reason == "no_valid_addr":
            _check(hw_errno == 0 and hw_precise >= 2 and hw_loads > 0 and hw_samples > 0 and hw_valid == 0,
                   hw_line)

    sw_line = take("MGLRU_PERF_SW ")
    sm = SW_RE.fullmatch(sw_line)
    _check(sm is not None, sw_line)
    sw_status = sm[1]
    sw_errno = int(sm[2])
    sw_period = int(sm[3])
    sw_loads = int(sm[4])
    sw_samples = int(sm[5])
    sw_lost_rec = int(sm[6])
    sw_lost_smp = int(sm[7])
    sw_addr_nz = int(sm[8])
    sw_in_buf = int(sm[9])
    sw_pa_nz = int(sm[10])
    sw_valid = int(sm[11])
    sw_bad_off = int(sm[12])

    _check(sw_status == "ok" and sw_errno == 0 and sw_period > 0 and sw_loads > 0 and sw_samples > 0,
           sw_line)
    _check_counts(sw_samples, sw_lost_rec, sw_lost_smp, sw_addr_nz,
                  sw_in_buf, sw_pa_nz, sw_valid, sw_bad_off, sw_line)

    done_line = take("MGLRU_PERF_DONE ")
    dm = DONE_RE.fullmatch(done_line)
    _check(dm is not None, done_line)
    _check(int(dm[1]) == hw_usable and int(dm[2]) == sw_samples and
           int(dm[3]) == sw_valid and int(dm[4]) == hw_valid, done_line)
    _check(take("END ") == "END mglru-perf-probe 0", "end")
    print(f"perf_probe pmu={pmu_dir} pebs_usable={hw_usable} hw_reason={hw_reason} "
          f"hw_errno={hw_errno} hw_valid={hw_valid} sw_samples={sw_samples} sw_data_valid={sw_valid}")
