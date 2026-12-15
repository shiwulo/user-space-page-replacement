#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Cross-check the three-minute PEBS trial against guest and host clocks."""
import argparse
from hashlib import sha256
from pathlib import Path
import re
import sys

from check_minute_raw import PERF_FILE, PROOF_FILE, private_files, verify_raw

NS = 1_000_000_000


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def attest(run, filename, names):
    rows = (run / filename).read_text("ascii").splitlines()
    expected = [f"{sha256((run / name).read_bytes()).hexdigest()}  {name}" for name in names]
    require(sorted(rows) == sorted(expected), f"bad {filename}")


def parse(mode, guest, host):
    results, duration, _ = parse_windows(mode, guest, host)
    return results, duration


def parse_windows(mode, guest, host):
    require(mode in ("quick", "minute"), "specify quick or minute")
    seconds = 3 if mode == "quick" else 60
    require(guest.count("MINUTE_BOOT ") == 1 and not re.search(
        r"BUG:|Oops:|WARNING:|Kernel panic|MINUTE_FAIL", guest), "guest diagnostic")
    rows = guest.split("MINUTE_BOOT ")[1].splitlines()
    require(len(rows) == 15 and rows[-1] == "reboot: Power down", "incomplete guest")
    lines = host.splitlines()
    require(len(lines) == 20 and lines[0] == "READY errno=0", "incomplete host")
    results = []
    windows = []
    previous = 0
    for epoch, group in enumerate("ABA"):
        idx = 1 + 4 * epoch
        switch = re.fullmatch(rf"MINUTE_SWITCH epoch={epoch} group={group} elapsed_ns=(\d+) "
                              rf"seconds={seconds}", rows[idx])
        require(switch and 0 <= int(switch[1]) - epoch * seconds * NS <= NS // 10,
                "late or wrong hot-set change")
        bins = [0] * 16
        samples = roundtrips = 0
        for j in range(3):
            window = 3 * epoch + j + 1
            guest_row = re.fullmatch(
                rf"MINUTE_WINDOW window={window} group={group} elapsed_ns=(\d+) stable=1 loads=196608",
                rows[idx + 1 + j])
            require(guest_row and lines[2 * window - 1] == f"STARTED {window}", "window order")
            target_ns = (6 * epoch + 2 * j + 1) * seconds * NS // 6
            require(0 <= int(guest_row[1]) - target_ns <= NS // 10, "guest sample time")
            m = re.fullmatch(
                rf"RESULT {window} samples=(\d+) exact=(\d+) nonzero=(\d+) ram=(\d+) "
                r"lost=0 overflow=0 err=0 cycles=([1-9]\d*) cycles_err=0 roundtrips=(\d+) "
                r"bad_offset=0 bins=(\d+(?:,\d+){15}) host_ns=(\d+) enabled_ns=(\d+) "
                r"stopping_ns=(\d+)", lines[2 * window])
            require(m, "bad window, address, loss or timing fields")
            n, exact, nonzero, ram, cycles, checked = map(int, m.groups()[:6])
            require(0 < checked == ram <= nonzero <= exact == n <= 262144 // 24
                    and cycles < 1 << 64, "perf accounting")
            request, enabled, stopping = map(int, m.groups()[7:])
            require(previous < request <= enabled < stopping < (epoch + 1) * seconds * NS,
                    "host window order")
            require(abs(request - int(guest_row[1])) <= NS // 2 and
                    abs(stopping - int(guest_row[1])) <= NS // 2, "host/guest timing mismatch")
            previous = stopping
            hits = list(map(int, m[7].split(",")))
            hot, cold = (hits[:8], hits[8:]) if group == "A" else (hits[8:], hits[:8])
            require(sum(hits) <= ram and not any(cold), "hit in the cold set or excess samples")
            require(sum(hot) >= 8 and sum(bool(x) for x in hot) >= 4, "insufficient hot samples")
            windows.append((int(guest_row[1]), group, tuple(hits)))
            bins = [a + b for a, b in zip(bins, hits)]
            samples += n
            roundtrips += checked
        require(sum(bool(x) for x in bins) == 8, "not all eight hot pages sampled")
        results.append((group, int(switch[1]), samples, roundtrips, bins))
    end = re.fullmatch(r"MINUTE_DONE elapsed_ns=(\d+) stable=1", rows[-2])
    require(end and 0 <= int(end[1]) - 3 * seconds * NS <= NS // 10, "duration")
    finished = re.fullmatch(r"FINISHED host_ns=(\d+)", lines[-1])
    require(finished and previous < int(finished[1]) and
            abs(int(finished[1]) - int(end[1])) <= NS // 2, "host completion time")
    return results, int(end[1]), windows


def read_verified(mode, run, require_raw=False, *, strict=False):
    attest(run, "manifest.before", ["bzImage", "initrd.gz", "host-vcpu-perf", "root/init",
                                    "root/bin/access-minute", "root/bin/busybox"])
    init = (run / "root/init").read_text("ascii").splitlines()
    names = ["serial.raw", "minute.log"]
    raw = "# UPAGER_MINUTE_RAW=1" in init
    if raw:
        private_files(run)
        names.extend((PERF_FILE, PROOF_FILE))
    else:
        require(not (require_raw or strict) and
                not any((run / name).exists() for name in (PERF_FILE, PROOF_FILE)),
                "raw evidence required or inconsistent run format")
    attest(run, "manifest.after", names)
    command = "/bin/access-minute" + (" quick" if mode == "quick" else "")
    require(init[-1:] == [command], "guest launch mode")
    host = (run / "minute.log").read_text("ascii")
    guest = (run / "serial.raw").read_text("ascii", errors="replace")
    results, duration, windows = parse_windows(mode, guest, host)
    if raw:
        count, edges, multiplexed = verify_raw(run, host, strict=strict)
        evidence = (f"evidence=raw source=host_tcg perf_clock=default_tsc samples={count} "
                    f"edge_samples={edges} multiplexed_windows={multiplexed}")
    else:
        evidence = "evidence=aggregate_only"
    return results, duration, windows, evidence


def coverage(windows, require_all=False):
    """Bit i identifies a hit on test page i, independent of the guest label."""
    masks = [sum(1 << i for i, n in enumerate(hits) if n) for _, _, hits in windows]
    expected = [0x00ff] * 3 + [0xff00] * 3 + [0x00ff] * 3
    if require_all:
        require(masks == expected, "incomplete hot-page coverage in a sample window")
    return (f"full_windows={sum(m == e for m, e in zip(masks, expected))}/9 "
            "hit_masks=" + ",".join(f"{m:04x}" for m in masks))


def verify(mode, run, require_raw=False, require_all=False, *, strict=False):
    results, duration, windows, evidence = read_verified(
        mode, run, require_raw or require_all, strict=strict)
    summary = coverage(windows, require_all or strict)
    if strict:
        evidence += " strict=1 edge_test_hits=0"
    print(evidence)
    for group, when, n, checked, bins in results:
        print(f"group={group} switch_ns={when} samples={n} roundtrips={checked} "
              f"A={sum(bins[:8])} B={sum(bins[8:])} matched={sum(bins)}")
    print(summary)
    print(f"mode={mode} duration_ns={duration} hot_sets=ABA windows=9 "
          "cold_hits=0 offset_errors=0 complete=1")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--require-raw", action="store_true")
    parser.add_argument("--require-all-hot", action="store_true",
                        help="require raw replay and all eight hot pages in each of nine windows")
    parser.add_argument("--strict", action="store_true",
                        help="require all hot pages and reject multiplexing or any test-page "
                             "sample outside the inner clock bounds")
    parser.add_argument("mode", choices=("minute", "quick"))
    parser.add_argument("run", type=Path)
    args = parser.parse_args()
    try:
        verify(args.mode, args.run, require_raw=args.require_raw,
               require_all=args.require_all_hot, strict=args.strict)
    except (ValueError, OSError) as exc:
        sys.exit(f"minute verification failed: {exc}")
