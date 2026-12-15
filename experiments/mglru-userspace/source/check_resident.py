#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Verify a single owner and daemon across three pressure waves in one boot."""
import argparse
from pathlib import Path
import re
import sys

from check_access import SLOT, TAGGED, boot_records, csv, draw, host_report, host_session, require
from check_access_matrix import digest
from check_resident_path import verify_resident_dump
from check_resident_worker import MS, verify_worker
from check_rejoin import verify_rejoin


def expect(rows, line):
    require(next(rows, None) == line, "unexpected or missing " + line[:76])


def fields(line, pattern):
    m = re.fullmatch(pattern, line)
    require(m, "missing or malformed " + pattern[:48])
    return tuple(map(int, m.groups()))


def payloads(rows):
    stream = iter(rows)
    expect(stream, "START access-resident")
    logs = []
    for name in ("worker.out", "daemon.err", "daemon.out"):
        expect(stream, "RESIDENT_BEGIN " + name)
        body = []
        for line in stream:
            if line == "RESIDENT_END " + name:
                break
            body.append(line)
        else:
            raise ValueError("truncated " + name)
        logs.append(body)
    require(list(stream) == ["END access-resident 0", "BATCH_COMPLETE failed=0",
                             "reboot: Power down"], "unclean exit")
    return logs


def feed_sample(err, seq, feed, first, phase, block, window, continuous, previous, stamp):
    live = feed in TAGGED and window in (1, 2)
    valid = sent = used = 0
    source = "pte"
    reason = "disabled" if feed == "disabled" else "missing_window"
    if live:
        block.append(next(err, ""))
        sent = host_report(block[-1], window, tagged=True)["sent"]
        require(sent >= 8, "incomplete host report")
    if feed in TAGGED:
        expect(err, f"ACCESS_SCOPE epoch={seq} checked=1 continuous={int(continuous)}")
    if live:
        start, stop, reply = fields(next(err, ""),
            rf"ACCESS_TAG epoch={seq} armed_ns=(\d+) stop_ns=(\d+) reply_ns=(\d+) "
            rf"mask={255 << first:064x}")
        a, b = phase["aliases"][window - 1]
        require(previous < start <= a < b <= stop and 0 < reply <= 150 * MS and
                stop + reply <= stamp, "alias outside tagged interval or late reply")
        expect(err, f"ACCESS_GPA epoch={seq} matched=8 anon=0 file_low={0 if first else 8} "
                    f"file_high={8 if first else 0} young=0")
        valid, reason = 8, "shadow"
        if feed == "host-protect":
            used, source, reason = 8, "host_pebs", "ok"
    expect(err, f"ACCESS_FEED mode={feed} source={source} reason={reason} epoch={seq} "
                f"errno=0 samples={sent} valid={valid} invalid=0 lost=0 overflow=0 used={used} "
                f"extra={used} foreign=0 stale=0 outside={sent-valid} throttled=0 malformed=0")
    return used


def offer(err, seq, first, used, gen, seed, phase, prior, stamp):
    # The first wave's refaulted pages are in the oldest generation again
    # in wave three, but rank behind the untouched portion of that half.
    pool = set(range(first + used, first + 128))
    mask = sum(1 << v for v in pool)
    expect(err, f"PACE_POOL epoch={seq} generation={gen} tier=3 mask={mask:064x}")
    tie = pool - prior
    source = "pte_host" if used else "pte"
    expect(err, f"ACCESS_TIE source={source} epoch={seq} seed={seed} type=1 generation={gen} "
                f"scanned={len(pool)} tie={len(tie)} drawn=32 nominated=32 budget=32")
    chosen = draw(tie, seed, 32)
    require(sum(1 << v for v in chosen) == phase["mask"], "victims differ from mincore")
    armed, = fields(next(err, ""), rf"PACE_ARM epoch={seq} at_ns=(\d+)")
    require(stamp <= armed < phase["request"] and phase["end"] < armed + 3000 * MS,
            "pressure outside live preselection")
    prior.update(chosen)
    return csv(SLOT + v for v in chosen), armed, (phase["mask"] & (255 << first)).bit_count()


def verify_identity(seq, waves, refs, refaults, absent, fresh, drain):
    # A reclaimed slot regains identity only on a later eligible inventory,
    # even if its original frame is reused without a visible PA change.
    require(absent <= (0 if drain else 32) and refaults + absent == waves * 32
            and refaults >= refs and fresh == (512 if seq == 1 else refaults - refs),
            f"page identity or refault accounting at {seq}")


def check_samples(worker, diagnostics, output, period, seed, feed, drain):
    origin, frame = worker["origin"], period // 250
    err, out = iter(diagnostics), iter(output)
    expect(err, f"PACE_START pid={worker['daemon']} owner={worker['owner']} "
                f"origin_ns={origin} offer_ms={period}")
    expect(out, "READY status=ok window=4 ring_fd=3 interval_ms=250 hold_ms=3000 "
                "swappiness=0 batch=32 slots=16384")
    paced = [line for line in diagnostics if line.startswith("PACE ")]
    missing, epochs, prior, hits, delays, arms = [], [], set(), [], [], []
    blocks = [[], [], []]
    prev, previous, gen, refs = -1, origin, 0, 0
    for seq, row in enumerate(paced, 1):
        tick, stamp, low, high = fields(row,
            rf"PACE epoch={seq} tick=(\d+) at_ns=(\d+) low=(\d+) high=(\d+)")
        index, local = divmod(tick, frame)
        target = origin + (125 + tick * 250) * MS
        post = prev >= 0 and prev % frame == 14
        # The timer is stopped while a selection is outstanding. Resume
        # on a future grid point without treating that pause as a sample.
        require(index < 3 and target <= stamp <= target + 100 * MS and
                (2 <= tick - prev <= 4 if post else tick == prev + 1),
                f"unexpected tick or delay at sample {seq}")
        phase, first = worker["phases"][index], (index % 2) * 128
        if post:
            require(phase["end"] <= stamp, "sample before pressure finished")
        if local == 1:
            delays.append(stamp - phase["start"])
        used = feed_sample(err, seq, feed, first, phase, blocks[index], local - 12,
                           seq > 1 and not post, previous, stamp)
        young, absent, fresh, avail, refaults = fields(next(err, ""),
            rf"ACCESS_SAMPLE source=pte epoch={seq} young=(\d+) unknown=(\d+) fresh=(\d+) "
            r"available=(\d+) missed=0 gap=0 overflows=0 refaults=(\d+)")
        expect(err, row)
        # Init and readback touch anon and file. A boundary can contain
        # the tail of the old hot set and the start of the new one.
        both = post or local == 0
        require((low, high) == ((128, 128) if both else (first, 128 - first)) and
                young == (512 if post or seq == 1 else low + high), "PTE hot half")
        verify_identity(seq, len(epochs), refs, refaults, absent, fresh, drain)
        # Missing slots are on the just reclaimed half. At the next switch
        # that half is hot, and the cold side has full coverage again.
        gap = (missing[-1] if missing else 0) if local > 14 else 0
        require(avail == (0 if both else 128 - gap - used), f"cold eligibility at {seq}")
        missing.append(absent)
        refs = refaults
        aged = int(local % 4 == 3)
        gen += aged
        slots, status, size = "-", "observing", 0
        if local == 14:
            slots, armed, overlap = offer(err, seq, first, used, gen, seed + index,
                                          phase, prior, stamp)
            epochs.append(seq)
            hits.append(overlap)
            arms.append(armed - phase["start"])
            status, size = "ok", 32
        expect(out, f"SAMPLE status=ok errno=0 sample={seq} epoch={seq} nid=0 "
                    f"full={int(seq == 1)} anon_pages=256 file_pages=256 anon_present=256 "
                    f"file_present=256 young={young} invalidated=0 tracked={512-absent} "
                    f"gap=0 aged={aged} max_seq={gen+3} min_anon={gen} min_file={gen} "
                    f"nr_gens=4 picks={size} slots={slots} upm={status}")
        if size:
            expect(out, f"ARMED status=ok errno=0 epoch={seq} count=32 slots={slots} hold_ms=3000")
            expect(out, f"DONE status=ok code=0 epoch={seq} count=32 slots={slots} "
                        "isolated=0xffffffff pageout=0x00000000 reclaimed=0xffffffff "
                        "recent=0x00000000 confirmed=32 rejected=0 reason=charge")
        prev, previous = tick, stamp
    require(prev == 3 * frame - 1 and len(epochs) == len(delays) == 3, "incomplete phases")
    expect(out, f"EXIT status=ok reason=signal samples={len(paced)} armed=3 dones=3 canceled=0 "
                "confirmed=96 rejected=0 resets=0 resyncs=0 empty_wakeups=0")
    require(not list(out) and not list(err), "extra daemon output")
    return dict(epochs=epochs, missing=missing, blocks=blocks, hits=hits, delays=delays,
                arms=arms, total=frame * 3, refs=refs,
                pressure=[p["end"] - p["begin"] for p in worker["phases"]])


def verify_run(kind, run):
    require(kind in ("quick", "minute"), "unexpected duration")
    period = 8000 if kind == "quick" else 60000
    common = [digest(run, name) for name in (
        "bzImage", "root/init", "root/bin/access-resident", "root/bin/upager-ringd",
        "root/bin/busybox", "data.raw", "qemu-memory.txt", "root/local-drain",
        "root/rotate", "root/tie-seed")]
    digest(run, "root/access-feed")
    digest(run, "initrd.gz")
    for name in ("serial.raw", "access.dump", "qemu-cpu.txt"):
        digest(run, name, "manifest.after")
    config = [(run / "root" / name).read_text("ascii")
              for name in ("access-feed", "tie-seed", "rotate", "local-drain")]
    feed, seed, duration, drain = config
    require(feed in [x + "\n" for x in (*TAGGED, "disabled")] and
            re.fullmatch(r"(0|[1-9][0-9]{0,9})\n", seed) and duration == kind + "\n"
            and drain in ("0\n", "1\n"), "unexpected settings")
    feed, seed, drain = feed.strip(), int(seed), int(drain)
    serial = (run / "serial.raw").read_text("ascii").splitlines()
    dump = (run / "access.dump").read_text("ascii").splitlines()
    worker, err, out = payloads(boot_records(run / "serial.raw"))
    require(worker[:1] == [f"RESIDENT_CONTROL local_drain={drain}"], "wrong LRU control")
    info = verify_worker(worker[1:], period, seed, feed)
    result = check_samples(info, err, out, period, seed, feed, drain)
    mode = 0
    if (run / "lru-rejoin").exists():
        digest(run, "lru-rejoin")
        flag = (run / "lru-rejoin").read_text("ascii")
        require(flag in ("0\n", "1\n"), "invalid LRU rejoin setting")
        mode = int(flag)
    result.update(masks=[phase["mask"] for phase in info["phases"]],
                  period=period, drain=drain, rejoin=mode)
    result["work_ns"] = verify_rejoin(serial, dump, result, mode)
    boot = verify_resident_dump(serial, dump, result["epochs"], info["cgid"], result["missing"],
                                worker_stack=bool(result["work_ns"]))
    if feed in TAGGED:
        common.append(digest(run, "host-vcpu-perf"))
        common.append(digest(run, "qemu-ram.json", "manifest.after"))
        digest(run, "host-perf.log", "manifest.after")
        host_session(run, result["blocks"], tagged=True)
    else:
        require((run / "qemu-cpu.txt").read_text("ascii") == "cpu=host\n" and
                (run / "qemu-memory.txt").read_text("ascii").startswith("q35,accel=kvm,")
                and not any((run / f).exists() for f in ("host-perf.log", "qemu-ram.json")),
                "unexpected hardware evidence")
    result.update(feed=feed, boot=boot, seed=seed, common=common, elapsed=info["elapsed"])
    return result


def compare(shadow, protect):
    require(shadow["feed"] == "host-shadow" and protect["feed"] == "host-protect" and
            shadow.get("rejoin", 0) == protect.get("rejoin", 0) and
            shadow["common"] == protect["common"] and shadow["boot"] != protect["boot"],
            "expected two independent matched boots")
    require(sum(shadow["hits"]) > 0 and sum(protect["hits"]) == 0, "no victim contrast")


def describe(r):
    def ms(values):
        return csv(f"{v / MS:.3f}" for v in values)
    count = len(r["missing"])
    return (f"PASS {r['feed']} period_ms={r['period']} seed={r['seed']} local_drain={r['drain']} "
            f"elapsed_ms={ms([r['elapsed']])} samples={count}/{r['total']} epochs={csv(r['epochs'])} "
            f"hot_ms={ms(r['delays'])} arm_ms={ms(r['arms'])} pressure_ms={ms(r['pressure'])} "
            f"confirmed=96 primary_hot=0 "
            f"alias_victims={csv(r['hits'])} refaults={r['refs']} off_lru={r['missing'][-1]} "
            f"rejoin={r['rejoin']} work_ms={ms(r['work_ns']) or '-'}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kind", choices=("quick", "minute"))
    parser.add_argument("run", type=Path)
    parser.add_argument("protect", type=Path, nargs="?")
    args = parser.parse_args()
    try:
        results = [verify_run(args.kind, args.run)]
        if args.protect:
            results.append(verify_run(args.kind, args.protect))
            compare(*results)
        for result in results:
            print(describe(result))
    except (OSError, ValueError) as exc:
        print("FAIL", exc, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
