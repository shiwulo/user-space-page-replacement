#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Check fixed-time file pressure without using daemon output to pace the workload."""
from pathlib import Path
import re
import sys

from check_access import SLOT, csv, draw, require, transcript
from check_access_matrix import digest
from check_access_path import PREFIX, DIRECT, RETURN, dump_boot, stack, verify_dump
from check_regular import volume


def fallback(dump):
    """Only empty registry observations followed by direct native reclaim."""
    events = [i for i, row in enumerate(dump) if "UP_PATH " in row]
    require(len(events) >= 4 and dump[events[0]] == PREFIX + "enabled=1 limit=16",
            "missing fallback diagnostics")
    # Each site can publish at most 16 samples. A saturated log cannot
    # establish how many passes the kernel needed, so don't accept it.
    require(len(events) % 2 == 0 and len(events) < 34, "incomplete or saturated fallback")
    attempts = (len(events) - 2) // 2
    prior = 0
    for n in range(1, attempts + 1):
        miss, direct, end = events[2 * n - 1:2 * n + 2]
        require(dump[miss] == PREFIX +
                f"fn=ub_ring_reclaim sample={n} route=miss gate=empty take=0", "registry gate")
        progress = re.fullmatch(re.escape(PREFIX) +
            rf"fn=shrink_lruvec sample={n} route=direct prior=(\d+) goal=32 freed=0 satisfied=0",
            dump[direct])
        require(progress and prior <= int(progress[1]) < 32, "unexpected ring progress")
        prior = int(progress[1])
        if n == 1:
            require(int(progress[1]) == 0, "preexisting progress")
            stack(dump[miss + 1:direct], ("ub_ring_reclaim",) + DIRECT)
            stack(dump[direct + 1:end], DIRECT)
    last = events[-1]
    charge = re.fullmatch(re.escape(PREFIX) +
        r"fn=try_to_free_mem_cgroup_pages sample=1 route=charge request=1 goal=32 returned=(\d+)",
        dump[last])
    require(charge and int(charge[1]) > 0 and int(charge[1]) >= prior,
            "missing or inconsistent native charge return")
    stack(dump[last + 1:], RETURN)
    return attempts, int(charge[1])


def nominations(lines, mode, cold, seed):
    """Reproduce the two draws from observations, including the canceled batch."""
    renew = mode in ("renew", "empty")
    all_hot = mode in ("flip", "empty")
    hold = 500 if renew else 3000
    first = SLOT + 128 * cold
    initial = draw(range(first, first + 128), seed, 32)
    selected = initial
    samples, output = [], []
    recent = freed = mask = 0
    confirmed = rejected = batches = 0
    output.append("READY status=ok window=4 ring_fd=3 interval_ms=250 "
                  f"hold_ms={hold} swappiness=0 batch=32 slots=16384" +
                  (" renew_on_timeout=1" if renew else ""))
    for epoch in range(1, 5 if renew else 4):
        young = 256 if epoch == 1 else 128
        if epoch == 4:
            young = 256 if all_hot else 192
            selected = [] if all_hot else draw(range(first+64, first+128), seed+1, 32)
        available = 256 - young
        samples.append(f"ACCESS_SAMPLE source=pte epoch={epoch} young={young} unknown=0 "
                       f"fresh={256 if epoch == 1 else 0} available={available} missed=0 "
                       "gap=0 overflows=0 refaults=0")
        empty = epoch == 4 and all_hot
        picks = selected if epoch >= 3 else []
        ids = csv(picks) if picks else "-"
        state = "warmup" if epoch < 3 else "need_aging" if empty else "ok"
        output.append(f"SAMPLE status=ok errno=0 sample={epoch} epoch={epoch} nid=0 "
                      f"full={int(epoch == 1)} anon_pages=0 file_pages=256 anon_present=0 "
                      f"file_present=256 young={young} invalidated=0 tracked=256 gap=0 aged=0 "
                      f"max_seq=3 min_anon=0 min_file={2 if empty else 0} nr_gens={2 if empty else 4} "
                      f"picks={len(picks)} slots={ids} upm={state}")
        if not picks:
            continue
        samples.append(f"ACCESS_TIE source=pte epoch={epoch} seed={seed+batches} type=1 generation=0 "
                       f"scanned={available} tie={available} drawn=32 nominated=32 budget=32")
        batches += 1
        output.append(f"ARMED status=ok errno=0 epoch={epoch} count=32 slots={ids} hold_ms={hold}")
        if renew and epoch == 3:
            output.append(f"DONE status=canceled code=-125 epoch=3 count=32 slots={ids} "
                          "isolated=0x00000000 pageout=0x00000000 reclaimed=0x00000000 "
                          "recent=0x00000000 confirmed=0 rejected=32 reason=timeout_cancel")
            rejected += 32
            continue
        # recency is indexed by nomination position, residency by logical file page.
        width = 128 if all_hot else 64 if mode == "late" else 0
        recent = sum(1 << i for i, slot in enumerate(picks) if slot < first + width)
        freed = 0xffffffff ^ recent
        confirmed = freed.bit_count()
        rejected += 32 - confirmed
        mask = sum(1 << (slot-SLOT) for i, slot in enumerate(picks) if freed >> i & 1)
        output.append(f"DONE status=ok code=0 epoch={epoch} count=32 slots={ids} "
                      f"isolated=0x{freed:08x} pageout=0x00000000 reclaimed=0x{freed:08x} "
                      f"recent=0x{recent:08x} confirmed={confirmed} rejected={32-confirmed} reason=charge")
    require(lines[:-1] == samples + output, "PTE windows, tie replay or completion")
    reason = "max_samples" if renew else "max_dones"
    require(re.fullmatch(rf"EXIT status=ok reason={reason} samples={4 if renew else 3} "
                         rf"armed={batches} dones={batches} canceled={int(renew)} "
                         rf"confirmed={confirmed} rejected={rejected} resets=0 resyncs=0 empty_wakeups=\d+",
                         lines[-1]), "daemon did not settle")
    return recent, freed, mask


def late_access(lines, dump, mode, cold, seed, scan, steal, mask, delay):
    from check_charge_decision import verify_charge

    width = 128 if mode in ("flip", "empty", "hot") else 64
    touch = re.fullmatch(rf"REGULAR_LIVE_TOUCH mode={mode} cold={cold} offset={128*cold} "
                         rf"pages={width} touches=30 start_ns=(\d+) cgid=([1-9]\d*)", lines[2])
    require(touch and 900_000_000 <= int(touch[1]) < min(delay, 1_000_000_000) and
            1 < int(touch[2]) < 1 << 64, "late access timing or cgroup")
    if mode in ("replace", "race", "hot"):
        from check_charge_handoff import verify_case
        detail, user = verify_case(lines[4:-1], dump, mode, cold, seed, int(touch[2]), scan, steal)
    else:
        recent, freed, user = nominations(lines[4:-1], mode, cold, seed)
        detail = verify_charge(dump, mode, cold, int(touch[2]), recent, freed, scan, steal)
    require(user & mask == user and user.bit_count() == steal - detail["native_steal"]
            and (mask ^ user).bit_count() == detail["native_steal"], "victim identities or ledger")
    hot = ((1 << width) - 1) << (128 * cold)
    hot |= ((1 << 128) - 1) << (128 * (1 - cold))
    require(not user & hot, "user reclaimed late access")
    if mode in ("renew", "replace"):
        require(mask == user and not detail["native_scan"], "renew failed to cover pressure")
    return detail, (hot & mask).bit_count()


def pressure_ledger(line, missing, *, require_readback=False):
    """The first observation may precede a memcg rstat flush. Always verify final totals."""
    ledger = re.fullmatch(r"REGULAR_LIVE_MEMCG current=(\d+) limit=(\d+) setup_max=0 setup_steal=0 "
        r"max=(\d+) oom=0 oom_kill=0 pgscan=(\d+) pgsteal=(\d+) pgscan_direct=(\d+) "
        r"pgsteal_direct=(\d+)"
        r"(?: first_direct=(0|[1-9]\d*) reads=([1-9]\d*))?", line)
    require(ledger, "missing memory controller record")
    current, limit, events, scan, steal, direct, reclaimed = map(int, ledger.groups()[:7])
    require(limit == current + 16 * 4096 and current and events > 0 and scan == direct
            and scan >= steal == reclaimed >= missing, "inconsistent pressure totals")
    readback = ""
    require(not require_readback or ledger[8] is not None, "missing initial direct read")
    if ledger[8] is not None:
        first, reads = int(ledger[8]), int(ledger[9])
        require((reads == 1 and first == reclaimed) or (2 <= reads <= 301 and first < missing),
                "inconsistent direct reclaim observations")
        readback = f" first_direct={first} reads={reads}"
    return events, scan, steal, readback


def check(run):
    for name in ("root/run-case", "initrd.gz", "data.raw"):
        digest(run, name)
    common = tuple(digest(run, name) for name in ("root/init", "bzImage", "root/bin/busybox",
                   "root/bin/regular-live", "root/bin/upager-ringd", "volume/pages.bin"))
    case = re.fullmatch(r"regular-(live|off|late|flip|renew|empty|replace|race|hot)([01]) (0|[1-9][0-9]{0,9})\n",
                        (run / "root/run-case").read_text("ascii"))
    require(case and int(case[3]) < 2**32, "invalid case")
    mode, cold, seed = case[1], int(case[2]), int(case[3])
    change = mode not in ("live", "off")
    name = f"regular-{mode}{cold}"
    serial_hash = digest(run, "serial.raw", "manifest.after")
    digest(run, "kernel.dump", "manifest.after")
    serial = (run / "serial.raw").read_text("ascii").splitlines()
    dump = (run / "kernel.dump").read_text("ascii").splitlines()
    lines = transcript(run / "serial.raw", name)
    volume(dump)
    boot = dump_boot(serial, dump)
    require(len(lines) >= 4 and lines[-1] == f"END {name} 0", "missing workload output")
    require(lines[0] == f"REGULAR_LIVE_SETUP mode={mode} cold={cold} seed={seed} pages=256 "
            "offset=4096 interval_ms=10 delay_ms=1200 headroom=16 capacity=128", "workload setup")
    result = re.fullmatch(rf"REGULAR_LIVE_RESULT mode={mode} cold={cold} touches=120 "
        r"delay_ns=(\d+) begin_ns=(\d+) pressure_ns=(\d+) pages_written=(\d+) before=256 missing=(\d+) "
        r"mask=([0-9a-f]{64}) after=(\d+) data_ok=1 pressure_ok=1 post=256 daemon_rc=(-?\d+)", lines[1])
    require(result, "incomplete workload result")
    delay, begin, pressure, written, missing = map(int, result.groups()[:5])
    mask = int(result[6], 16)
    require(1_200_000_000 <= delay <= begin < 1_400_000_000 and 0 < pressure < 3_000_000_000
            and 0 < written <= 128 and 0 < missing == mask.bit_count() == 256 - int(result[7]),
            "timing or residency mismatch")
    events, scan, steal, readback = pressure_ledger(
        lines[3 if change else 2], missing, require_readback=mode in ("replace", "race", "hot"))
    hot = (mask & (((1 << 128) - 1) << (128 * (1 - cold)))).bit_count()
    extra = ""
    if change:
        require(result[8] == "0" and missing == steal and events == 1, "not a single file charge")
        detail, hot = late_access(lines, dump, mode, cold, seed, scan, steal, mask, delay)
        attempts, returned = detail["misses"], steal
        extra = (f" user={steal-detail['native_steal']} native={detail['native_steal']} "
                 f"native_scan={detail['native_scan']} margin={detail['margin']} "
                 f"retry={detail['outcome']}")
        if "handoff_rc" in detail:
            extra += f" handoff_rc={detail['handoff_rc']}"
    elif mode == "live":
        require(result[8] == "0" and missing == steal == 32, "user batch incomplete")
        _, _, expected = nominations(lines[3:-1], mode, cold, seed)
        require(mask == expected, "observed eviction differs from daemon victims")
        verify_dump(["MGLRU_RINGD_" + x if x.startswith("DONE ") else x
                     for x in serial], dump, waves=1)
        attempts, returned = 0, 32
    else:
        require(result[8] == "-1" and len(lines) == 4, "unexpected daemon in control")
        attempts, returned = fallback(dump)
        require(returned >= steal, "native progress does not cover observed steals")
    print(f"{name} seed={seed} begin_ns={begin} missing={missing} hot={hot}{extra} empty_checks={attempts} "
          f"charge_returned={returned} direct_steals={steal} pressure_ns={pressure}{readback} sha256={serial_hash}")
    return name, common, boot, seed, mask


def matrix(cases):
    names, common, boots, seeds, masks = zip(*cases)
    require(names == ("regular-off0", "regular-live0", "regular-live0", "regular-live0",
                      "regular-off1", "regular-live1"), "expected off, on, repeat, reseed, off1, on1")
    require(len(set(boots)) == 6 and len(set(common)) == 1, "reused boot or mismatched build")
    require(seeds[0] == seeds[1] == seeds[2] == seeds[4] == seeds[5] != seeds[3], "seed controls")
    require(masks[1] == masks[2] and masks[1] != masks[3] and masks[1] << 128 == masks[5],
            "replay, reseed or reversal")
    print("fixed_time=verified native_fallback=verified userspace_victims=128 hot=0")


def decision_matrix(cases):
    names, common, boots, seeds, masks = zip(*cases)
    order = tuple("regular-" + case + side for side in ("0", "1")
                  for case in ("late", "renew", "flip", "empty"))
    require(names == order + ("regular-renew0", "regular-renew0"), "decision case order")
    require(len(set(boots)) == 10 and len(set(common)) == 1, "boot or build mismatch")
    require(len(set(seeds[:9])) == 1 and seeds[9] != seeds[0], "expected repeat and reseed")
    require(masks[1] == masks[8] != masks[9] and masks[1] << 128 == masks[5],
            "renewed masks did not replay, reverse or change seed")
    print("decision=verified paired_boots=8 repeat=1 reseed=1 renewed_cold_victims=128")


if __name__ == "__main__":
    try:
        require(len(sys.argv) in (2, 7, 9, 11),
                "expected one run, six live, six/eight handoff, or ten decision runs")
        cases = [check(Path(d)) for d in sys.argv[1:]]
        if len(cases) == 8 or (len(cases) == 6 and cases[0][0] == "regular-replace0"):
            from check_charge_handoff import handoff_matrix
            handoff_matrix(cases)
        elif len(cases) == 6:
            matrix(cases)
        elif len(cases) == 10:
            decision_matrix(cases)
    except (ValueError, OSError) as exc:
        sys.exit(f"live verification failed: {exc}")
