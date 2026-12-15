#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Replay the two KVM CPU modes for the Granite Rapids PEBS experiment."""
import argparse
import hashlib
from pathlib import Path
import re
import struct
import sys

from check_access import observe, require, transcript

OPT_IN = "cpu=host,migratable=off,pmu=on\n"
CONTROL = "cpu=host\n"
PERF_RECORD_SAMPLE = 9
PERF_RECORD_MISC_EXACT_IP = 1 << 14
PERF_RECORD_MISC_USER = 2


def check_files(run, manifest, names):
    rows = (run / manifest).read_text(encoding="ascii").splitlines()
    hashes = []
    for name in names:
        digest = hashlib.sha256((run / name).read_bytes()).hexdigest()
        matching = [r for r in rows if r.endswith("  " + name)]
        require(matching == [digest + "  " + name], f"{manifest} mismatch for {name}")
        hashes.append(digest)
    return hashes


def fields(line):
    return dict(token.split("=", 1) for token in line.split()[1:])


def kvm_cap(path):
    # KVM_GET_MSR_INDEX_LIST membership alone does not guarantee MSR
    # accessibility. Compare the PEBS bits returned by KVM_GET_MSRS.
    text = path.read_text(encoding="ascii")
    match = re.fullmatch(r"KVM_PEBS_CAP perf_cap=0x([0-9a-f]+) format=(\d+) baseline=([01]) "
                         r"ds_area_listed=1 enable_listed=1 data_cfg_listed=[01] ldlat_listed=[01]\n", text)
    require(match, "missing KVM PEBS capability record")
    perf = int(match[1], 16)
    caps = (perf >> 8 & 15, perf >> 14 & 1)
    require(caps == (int(match[2]), int(match[3])), "KVM format decoding")
    return caps


def replay(lines, expected=None):
    # Full independent perf stream, loss, timestamps, PID/TID, VM range,
    # hot half and PTE readback checks. This includes the disabled control.
    observe(lines)
    cap = re.fullmatch(r"QEMU_PEBS_CAP PEBS fmt([0-9]+)[+-](-baseline)?, "
                       r"Granite Rapids events, *", lines[0])
    require(cap, "missing guest Granite Rapids PEBS format")
    starts = [i for i, line in enumerate(lines) if line.startswith("ACCESS_PMU_CONFIG ")]
    require(len(starts) == 3, "missing probe")
    configs = [fields(lines[i]) for i in starts]
    require(all(c["vendor"] == "GenuineIntel" and c["signature"] == "a06d1"
                and c["precise"] == "2" and c["pmu"] == "cpu" for c in configs),
            "unexpected PMU or model")
    require([int(c["config"]) for c in configs] == [0x1cd, 0x1cd, 0x81d0],
            "unexpected memory events")
    latency = fields(lines[starts[2] - 1])
    counts = [0, 0]
    exact = 0
    throttled = 0
    for line in lines[starts[2] + 1:]:
        info = fields(line)
        if line.startswith("ACCESS_PMU_RAW "):
            raw = bytes.fromhex(info["hex"])
            if struct.unpack_from("<I", raw)[0] == PERF_RECORD_SAMPLE:
                misc = struct.unpack_from("<H", raw, 4)[0]
                require((misc & 7) == PERF_RECORD_MISC_USER and
                        (misc & PERF_RECORD_MISC_EXACT_IP), "imprecise or foreign sample")
                counts[int(info["window"])] += 1
                exact += 1
        elif line.startswith("ACCESS_PMU_WINDOW "):
            require(not int(info["stale"]) and not int(info["foreign"]),
                    "samples outside the live interval")
            throttled += int(info["throttled"])
        elif line.startswith("ACCESS_PMU_RESULT "):
            result = info
            break
    require(exact == int(result["samples"]), "missing exact samples")
    fmt = int(cap[1])
    baseline = int(bool(cap[2]))
    if expected is not None:
        require((fmt, baseline) == expected, "guest and KVM PEBS format differ")
    supported = fmt in (5, 6) and exact > 0
    return supported, (
        f"format={fmt} baseline={baseline} precise={'verified' if supported else 'unverified'} "
        f"ldlat_errno={latency['err']} all_loads_errno={result['err']} "
        f"exact={exact} windows={counts[0]},{counts[1]} valid={result['valid']} "
        f"lost={result['lost']} overflow={result['overflow']} throttle_records={throttled} "
        f"data_address={result['status']} reason={result['reason']}"
    )


def verify(run, expected=None):
    check_files(run, "manifest.after", ["serial.raw", "qemu-cpu.txt"])
    identity = check_files(run, "manifest.before",
                           ["bzImage", "root/init", "root/bin/access-pmu", "root/bin/access-pte"])
    cpu = (run / "qemu-cpu.txt").read_text(encoding="ascii")
    require(cpu in (CONTROL, OPT_IN), "unrecognized CPU option")
    supported, details = replay(transcript(run / "serial.raw", "access-observe"), expected)
    return cpu, identity, supported, details


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path, help="directory containing serial.raw")
    parser.add_argument("--control", type=Path, help="matched default CPU guest")
    parser.add_argument("--kvm-cap", type=Path, help="host qemu-pebs-cap output for opt-in run")
    args = parser.parse_args()
    caps = kvm_cap(args.kvm_cap) if args.kvm_cap else None
    cpu, identity, success, details = verify(args.run, caps)
    if caps:
        require(cpu == OPT_IN, "expected opt-in CPU mode")
    if args.control:
        other, baseline, _, control = verify(args.control)
        require(cpu == OPT_IN and other == CONTROL, "expected opt-in and default CPU modes")
        require(identity == baseline, "different kernel, init or workload binaries")
        print("QEMU_PEBS_CONTROL", other.strip(), control)
    print("QEMU_PEBS", cpu.strip(), details)
    # A successful precision test does not imply usable data addresses.
    return 0 if success else 3


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (ValueError, OSError) as exc:
        sys.exit(f"PEBS replay failed: {exc}")
