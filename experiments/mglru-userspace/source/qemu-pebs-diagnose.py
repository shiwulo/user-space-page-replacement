#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Locate PEBS data-address limits in local capabilities or saved access-observe runs."""
import argparse
import errno
import importlib
import json
from pathlib import Path
import re
import struct
import sys

sys.dont_write_bytecode = True
from check_access import observe, require, transcript

# Reuse the archive checks. The model-specific two-CPU experiment remains
# separate. No cpu signature or raw event is selected by this diagnostic.
archive = importlib.import_module("qemu-pebs-check")


def optional(path):
    try:
        return Path(path).read_text(encoding="ascii").strip()
    except (OSError, UnicodeError):
        return None


def local_snapshot():
    # Never combine a replay on another host with local sysfs implicitly.
    cpuinfo = optional("/proc/cpuinfo") or ""
    flags = [set(row.split()) for row in re.findall(r"^flags\s*:\s*(.*)$", cpuinfo, re.M)]
    pmus = {}
    for path in sorted(Path("/sys/bus/event_source/devices").glob("cpu*")):
        if re.fullmatch(r"cpu(?:_[a-z0-9_]+)?", path.name):
            pmus[path.name] = {"max_precise": optional(path / "caps/max_precise"),
                               "mem_loads": optional(path / "events/mem-loads")}
    return {"pebs_flag_all_cpus": all("pebs" in row for row in flags) if flags else None,
            "enable_pmu": optional("/sys/module/kvm/parameters/enable_pmu"),
            "mediated_pmu": optional("/sys/module/kvm_intel/parameters/enable_mediated_pmu"),
            "pmus": pmus}


def read_caps(text):
    # The probe may also be run where KVM does not advertise DS or PEBS.
    m = re.fullmatch(r"KVM_PEBS_CAP perf_cap=0x([0-9a-f]{1,16}) format=(\d{1,2}) "
                     r"baseline=([01]) ds_area_listed=([01]) enable_listed=([01]) "
                     r"data_cfg_listed=([01]) ldlat_listed=([01])\n", text)
    require(m, "invalid KVM capability record")
    bits = int(m[1], 16)
    values = tuple(map(int, m.groups()[1:]))
    require(values[:2] == (bits >> 8 & 15, bits >> 14 & 1), "KVM capability mismatch")
    return dict(zip(("format", "baseline", "ds_area", "enable", "data_cfg", "ldlat"), values))


def record_path(fmt, baseline):
    # guest arch/x86/events/intel/ds.c intel_ds_pebs_init()
    if fmt == 0:
        return "no_data_address_in_fmt0"
    if fmt in (1, 2, 3):
        return "legacy_event_specific"
    if fmt in (4, 5, 6):
        return "adaptive_needs_raw_meminfo" if baseline else "basic_only_no_meminfo"
    return "unknown_record_format"


def exposure(cap, fmt, baseline):
    if cap is None:
        return "kvm_not_measured"
    if not cap["format"]:
        return "kvm_no_pebs_format" if not fmt else "inconsistent_capabilities"
    if fmt is None:
        return "guest_format_not_reported"
    if fmt == 0:
        return "kvm_format_not_exposed_to_guest"
    if (fmt, baseline) != (cap["format"], cap["baseline"]):
        return "inconsistent_capabilities"
    return "kvm_guest_match"


def event_reason(result, config, cap):
    if result["reason"] != "open_failed":
        return result["reason"]
    err = int(result["err"])
    if err in (errno.EPERM, errno.EACCES):
        return "perf_permission"
    if err == errno.ENXIO and int(config["config1"]):
        return ("extra_msr_unavailable_ldlat_unlisted" if cap and not cap["ldlat"]
                else "extra_msr_unavailable")
    return errno.errorcode.get(err, "open_failed")


def describe_event(block, cap):
    config, result = archive.fields(block[0]), archive.fields(block[-1])
    exact = zero = throttle = 0
    for line in block[1:-1]:
        data = archive.fields(line)
        if line.startswith("ACCESS_PMU_WINDOW "):
            throttle += int(data["throttled"])
        elif line.startswith("ACCESS_PMU_RAW "):
            raw = bytes.fromhex(data["hex"])
            kind, misc = struct.unpack_from("<IH", raw)
            if kind == archive.PERF_RECORD_SAMPLE:
                exact += bool(misc & archive.PERF_RECORD_MISC_EXACT_IP)
                zero += struct.unpack_from("<Q", raw, 24)[0] == 0
    report = {k: int(result[k]) for k in ("samples", "valid", "lost", "overflow", "err")}
    report.update(reason=event_reason(result, config, cap), zero_addresses=zero,
                  throttle_records=throttle, exact=exact, status=result["status"])
    return report


def analyze(lines, cap):
    # Full replay of disabled, primary, optional model-specific and PTE
    # controls. Unsupported optional events cannot satisfy the primary test.
    observe(lines)
    m = re.match(r"QEMU_PEBS_CAP PEBS fmt(\d{1,2})[+-](-baseline)?(?:,|$)", lines[0])
    require(m or not lines[0].startswith("QEMU_PEBS_CAP PEBS fmt"), "bad PEBS format")
    fmt, baseline = (int(m[1]), int(bool(m[2]))) if m else (None, None)
    starts = [i for i, row in enumerate(lines) if row.startswith("ACCESS_PMU_CONFIG ")]
    stops = [i for i, row in enumerate(lines) if row.startswith("ACCESS_PMU_RESULT ")]
    configs = [archive.fields(lines[i]) for i in starts]
    require(len({(c["vendor"], c["signature"]) for c in configs}) == 1, "CPU changed within guest")
    if configs[0]["vendor"] != "GenuineIntel":
        return {"exposure": "not_intel", "address": "unverified"}
    path = record_path(fmt, baseline)
    layer = exposure(cap, fmt, baseline)
    events = {name: describe_event(lines[start:stop+1], cap)
              for name, start, stop in zip(("mem_loads", "all_loads"), starts[1:], stops[1:])}
    return {"exposure": layer, "guest_format": fmt, "baseline": baseline,
            "record_path": path, "events": events, "address": address_status(layer, path, events)}


def address_status(layer, path, events):
    # The existing replay validates workload addresses and range transitions.
    # Reject contradictory capture metadata and never count IP precision alone.
    for event in events.values():
        if event["status"] != "verified":
            continue
        require(layer != "inconsistent_capabilities" and path not in
                ("basic_only_no_meminfo", "no_data_address_in_fmt0"),
                "inconsistent raw address and saved capabilities")
        if (path != "unknown_record_format" and event["valid"] > 0 and
                event["samples"] == event["exact"] > 0):
            return "verified"
    return "unverified"


def diagnose(run, cap):
    digest, _ = archive.check_files(run, "manifest.after", ["serial.raw", "qemu-cpu.txt"])
    cpu = (run / "qemu-cpu.txt").read_text(encoding="ascii")
    require(cpu in (archive.CONTROL, archive.OPT_IN), "unknown launcher mode")
    report = analyze(transcript(run / "serial.raw", "access-observe"), cap)
    report.update(mode="default" if cpu == archive.CONTROL else "opt_in", serial_sha256=digest)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runs", type=Path, nargs="*", help="access-observe directories")
    parser.add_argument("--local", action="store_true", help="read local CPU and PMU sysfs")
    parser.add_argument("--kvm-cap", type=Path, help="saved qemu-pebs-cap output")
    args = parser.parse_args()
    if not (args.runs or args.kvm_cap or args.local):
        parser.error("supply runs, --local or --kvm-cap")
    report = {}
    if args.local:
        report["local"] = local_snapshot()
    cap = None
    if args.kvm_cap:
        cap = read_caps(args.kvm_cap.read_text(encoding="ascii"))
        report["kvm"] = {**cap, "record_path": record_path(cap["format"], cap["baseline"])}
    runs = [diagnose(run, cap) for run in args.runs]
    report["runs"] = runs
    print(json.dumps(report, indent=2))
    return 0 if any(r["address"] == "verified" for r in runs) else 3


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (ValueError, OSError) as exc:
        sys.exit(f"PEBS diagnosis failed: {exc}")
