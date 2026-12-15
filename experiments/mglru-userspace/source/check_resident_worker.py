# SPDX-License-Identifier: GPL-2.0
"""Validate the resident owner's three timed phases and the root supervisor."""
import re

from check_access import MASK, TAGGED, require

MS = 1_000_000
POS = r"([1-9][0-9]{0,19})"
PAGE = 4096


def _row(line, pattern):
    match = re.fullmatch(pattern, line)
    require(match, "missing or malformed " + pattern.split()[0])
    values = tuple(int(value) for value in match.groups())
    require(all(value <= MASK for value in values), "worker counter overflow")
    return values


def _pressure(line, phase, first, base, cumulative):
    pattern = (rf"RESIDENT_PRESSURE phase={phase} request_ns={POS} begin_ns={POS} "
               rf"end_ns={POS} written={POS} cumulative={POS} before=256 after=224 "
               r"mask=([0-9a-f]{64}) post=256 anon=256 data_ok=1")
    match = re.fullmatch(pattern, line)
    require(match, "missing or invalid pressure report")
    request, begin, end, written, total = map(int, match.groups()[:5])
    mask = int(match[6], 16)
    require(base + 4100 * MS <= request < begin <= base + 4300 * MS and begin < end,
            "pressure start or duration")
    require(written <= 128 and total == cumulative + written, "pressure page accounting")
    cold = ((1 << 128) - 1) << first
    require(mask.bit_count() == 32 and not mask & ~cold, "missing pages outside cold batch")
    return request, begin, end, mask, total


def verify_worker(lines, period_ms, seed, feed):
    """Read only the worker.out payload. All times except elapsed are absolute."""
    require(type(period_ms) is int and period_ms in (8000, 60000) and
            type(seed) is int and 0 <= seed < 2**32 and feed in (*TAGGED, "disabled"),
            "invalid resident configuration")
    require(isinstance(lines, list) and len(lines) == 20 and all(isinstance(s, str) for s in lines),
            "expected a complete worker log")
    origin, cgid, owner, daemon = _row(
        lines[0], rf"RESIDENT_START period_ms={period_ms} seed={seed} feed={feed} "
        rf"origin_ns={POS} cgid={POS} owner_pid={POS} daemon_pid={POS}")
    require(cgid > 1 and 1 < owner < 2**31 and 1 < daemon < 2**31 and owner != daemon,
            "invalid resident identities")

    period = period_ms * MS
    slack = 100 * MS
    phases, cumulative, done = [], 0, origin
    for phase, first in enumerate((0, 128, 0), 1):
        pos = 1 + (phase - 1) * 6
        base = origin + (phase - 1) * period
        start, = _row(lines[pos], rf"RESIDENT_PHASE phase={phase} first={first} start_ns={POS}")
        require(base <= done <= start <= base + slack, "phase boundary")
        aliases = []
        for window, target_ms in enumerate((3250, 3500), 1):
            begin, end = _row(
                lines[pos + window], rf"ACCESS_ALIAS phase={phase} window={window} first={first} "
                rf"mapped=128 repeated=8 loads=524288 begin_ns={POS} end_ns={POS}")
            target = base + target_ms * MS
            require(target <= begin <= target + slack and begin < end and
                    (not aliases or aliases[-1][1] < begin), "alias timing")
            aliases.append((begin, end))

        # Both writers use line buffering. V follows PRESSURE, and M follows
        # MEMCG, so the owner cannot emit DONE before the supervisor's line.
        request, begin, end, mask, cumulative = _pressure(
            lines[pos + 3], phase, first, base, cumulative)
        require(aliases[-1][1] < request and end < base + period, "pressure outside phase")
        current, limit, _ = _row(
            lines[pos + 4], rf"RESIDENT_MEMCG phase={phase} current={POS} limit={POS} "
            rf"setup_max=0 setup_steal=0 max={POS} oom=0 oom_kill=0 pgscan=32 pgsteal=32 "
            r"pgscan_direct=32 pgsteal_direct=32")
        require(current % PAGE == 0 and limit == current + 16 * PAGE, "invalid memory.max")
        ticks, done = _row(lines[pos + 5], rf"RESIDENT_DONE phase={phase} ticks={POS} end_ns={POS}")
        require(ticks == period_ms // 50 and base + period <= done <= base + period + slack,
                "incomplete or late phase")
        phases.append(dict(start=start, aliases=aliases, request=request, begin=begin,
                           end=end, mask=mask, ticks=ticks))

    elapsed, = _row(lines[-1], rf"RESIDENT_END elapsed_ns={POS} daemon_rc=0")
    require(done <= origin + elapsed <= min(MASK, origin + 3 * period + slack),
            "invalid worker elapsed time")
    return dict(origin=origin, owner=owner, daemon=daemon, cgid=cgid,
                elapsed=elapsed, phases=phases)
