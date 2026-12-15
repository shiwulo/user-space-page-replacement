#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Replay three timed alias workloads from one boot, optionally as a matched pair."""
from dataclasses import dataclass
from pathlib import Path
import re
import sys

from check_access import MASK, SLOT, TAGGED, boot_records, host_session, require, ties
from check_access_matrix import check_effect, digest

DURATIONS = {"minute": 60, "quick": 5}
FIRST = (0, 128, 0)
SECOND = 1_000_000_000
SLACK = 200_000_000
UINT = r"(0|[1-9][0-9]{0,19})"
BUILD = ("bzImage", "root/init", "root/bin/access-rotate", "root/bin/mglru-ringd-fixture",
         "root/bin/upager-ringd", "root/bin/busybox", "data.raw", "host-vcpu-perf",
         "qemu-memory.txt", "root/rotate")


@dataclass
class Run:
    common: tuple
    serial: str
    seed: int
    feed: str
    phases: list
    elapsed: int
    ticks: list


def record(line, pattern):
    match = re.fullmatch(pattern, line)
    require(match, "missing or invalid " + pattern.split()[0])
    values = tuple(map(int, match.groups()))
    require(all(v <= MASK for v in values), "rotation counter overflow")
    return values


def replay(lines, seconds, seed, feed):
    require(len(lines) >= 4 and lines[-2:] == ["BATCH_COMPLETE failed=0", "reboot: Power down"],
            "incomplete rotation")
    origin, = record(lines[0], rf"ROTATE_START seconds={seconds} origin_ns={UINT}")
    require(origin > 0, "invalid monotonic origin")
    pos, last = 1, origin
    phases, blocks, ticks = [], [], []
    groups = set()
    for i, first in enumerate(FIRST, 1):
        mode = f"access-tie-cold{first // 128}"
        begin = origin + (i - 1) * seconds * SECOND
        deadline = begin + seconds * SECOND
        require(pos + 1 < len(lines), "truncated phase")
        group, start = record(lines[pos], rf"ROTATE_PHASE phase={i} first={first} "
                              rf"cgid={UINT} start_ns={UINT}")
        require(group and group not in groups, "missing or reused cgroup")
        groups.add(group)
        require(max(begin, last) <= start <= begin + SLACK, "early, late or overlapping phase")
        require(lines[pos + 1] == f"START {mode}", "phase direction")
        stop = lines.index(f"END {mode} 0", pos + 2)
        block = lines[pos + 2:stop + 1]
        stats = [(j, row) for j, row in enumerate(block) if row.startswith("ROTATE_STATS ")]
        require(len(stats) == 2, "missing or duplicate charge counters")
        require(stats[1][0] == stats[0][0] + 1 and stats[1][0] + 1 < len(block) and
                block[stats[1][0] + 1].startswith("MGLRU_RINGD_"), "split charge report")
        for wave, (idx, row) in enumerate(stats):
            before = 32 * wave
            observed, retries = record(row, rf"ROTATE_STATS before={before} first={UINT} "
                                       rf"retries={UINT} after={before + 32}")
            require(before <= observed <= before + 32 and retries <= 96 and
                    (retries or observed == before + 32), "charge counter refresh")
            require(any(r.startswith("ACCESS_TIE ") and f" epoch={3 + wave} " in r
                        for r in block[:idx]) and
                    not any(r.startswith("MGLRU_RINGD_") for r in block[:idx]),
                    "counter snapshot order")
        block = [row for row in block if not row.startswith("ROTATE_STATS ")]
        require(stop + 1 < len(lines), "missing phase completion")
        n, last = record(lines[stop + 1], rf"ROTATE_DONE phase={i} ticks={UINT} end_ns={UINT}")
        require(deadline <= last <= deadline + SLACK, "early or late phase completion")
        require((seconds - 4) * 10 <= n <= seconds * 10, "tick coverage")
        ticks.append(n)
        # The supervisor can wake late. Sampling itself must fit inside the
        # planned interval, including the final hardware reply.
        waves = ties(block, mode, seed, feed, sample_window=(start, deadline))
        require(sum(row.startswith("MGLRU_RINGD_SAMPLE ") for row in block) == 4,
                "unexpected ring epochs")
        blocks.append(block)
        phases.append(waves)
        pos = stop + 2
    require(pos + 3 == len(lines), "trailing or missing rotation records")
    elapsed, = record(lines[pos], rf"ROTATE_END elapsed_ns={UINT}")
    require(last <= origin + elapsed <= min(MASK, origin + 3 * seconds * SECOND + SLACK),
            "rotation elapsed time")
    require(phases[0] == phases[2], "return to first cold half changed the victim order")
    require([[s + 128 for s in wave] for wave in phases[0]] == phases[1],
            "victim order did not follow the mirrored workload")
    return phases, blocks, elapsed, ticks


def check_run(kind, path):
    require(kind in DURATIONS, "expected minute or quick")
    run = Path(path)
    common = tuple(digest(run, name) for name in BUILD)
    common += tuple(digest(run, name, "manifest.after") for name in ("qemu-cpu.txt", "qemu-ram.json"))
    for name in ("initrd.gz", "root/tie-seed", "root/access-feed"):
        digest(run, name)
    digest(run, "host-perf.log", "manifest.after")
    serial = digest(run, "serial.raw", "manifest.after")
    require((run / "root/rotate").read_text("ascii") == kind + "\n", "rotation duration file")
    seed = (run / "root/tie-seed").read_text("ascii")
    require(re.fullmatch(r"(0|[1-9][0-9]{0,9})\n", seed) and int(seed) < 1 << 32, "seed file")
    feed = (run / "root/access-feed").read_text("ascii").removesuffix("\n")
    require(feed in TAGGED, "expected tagged host feed")
    phases, blocks, elapsed, ticks = replay(boot_records(run / "serial.raw"), DURATIONS[kind],
                                             int(seed), feed)
    host_session(run, blocks, tagged=True)
    return Run(common, serial, int(seed), feed, phases, elapsed, ticks)


def summary(run, kind):
    hits = []
    for first, waves in zip(FIRST, run.phases):
        aliases = set(range(SLOT + first, SLOT + first + 8))
        hits.extend(len(aliases.intersection(wave)) for wave in waves)
    require(run.feed != "host-protect" or not any(hits), "protected alias reclaimed")
    return (f"rotate=verified duration={kind} seconds={DURATIONS[kind]} feed={run.feed} "
            f"seed={run.seed} phases=3 cgroups=3 elapsed_ns={run.elapsed} "
            f"ticks={','.join(map(str, run.ticks))} mirrored=exact replay=identical "
            f"reclaimed=192 refault=192 alias_hits={','.join(map(str, hits))} sha256={run.serial}")


def verify(kind, path, protect_path=None):
    first = check_run(kind, path)
    if protect_path is None:
        return summary(first, kind)
    second = check_run(kind, protect_path)
    require((first.feed, second.feed) == TAGGED, "expected shadow then protect")
    require(first.common == second.common and first.serial != second.serial, "different builds or reused boot")
    require(first.seed == second.seed, "different seeds")
    hits = [check_effect(before, after, SLOT + offset) for offset, before, after in
            zip(FIRST, first.phases, second.phases)]
    return "\n".join((summary(first, kind), summary(second, kind),
                      f"rotate_pair=verified seed={first.seed} shadow_hot={sum(map(sum, hits))} "
                      "protected_hot=0 reclaimed_per_arm=192"))


if __name__ == "__main__":
    if len(sys.argv) not in (3, 4):
        sys.exit("usage: check_rotate.py minute|quick RUN [PROTECT_RUN]")
    try:
        print(verify(*sys.argv[1:]))
    except (ValueError, OSError) as exc:
        sys.exit(f"rotation verification failed: {exc}")
