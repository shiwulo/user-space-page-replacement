#!/usr/bin/env python3
"""Validate mglru-pair-bench guest logs ending in a successful PAIR_EXIT.

Validates single-guest runs or paired native vs userspace runs (single direction
or bidirectional cold0 + cold1):
- Rejects kernel BUG/WARNING/Oops/panic and any PA/VA/PFN/swap-offset leaks.
- Verifies workload invariants (>= 256 anon & file pages, seed/config parity,
  identical binary hash, 2-CPU / 768MiB guest class, 32MiB data disk, system
  swap active with cgroup swap disabled, owner/daemon cgroup isolation, fixed
  upager-ringd file-path contract, full byte-by-byte readback, zero OOM).
- Recomputes accounting from settled memcg counters. native_fallback_pages
  measures additional group steals beyond daemon confirmations. The aggregate
  does not identify which path reclaimed an individual page.
- Enforces NO performance pass/fail threshold and makes NO claim of native
  performance equivalence.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path
from typing import Any, Dict, Iterable, List, Optional, Sequence, Tuple

PAGE_BYTES = 4096
EXPECTED_DISK_BYTES = 33554432
EXPECTED_CPUS = 2
MEM_768M_MIN_KB = 640000
MEM_768M_MAX_KB = 820000
MEM_PAIR_MAX_DELTA_KB = 32768
PROBES_PER_OP = 12
PROBE_STRIDE_BYTES = 64

RECORD_ORDER = (
    "MGLRU_PAIR_ENV",
    "MGLRU_PAIR_CONFIG",
    "MGLRU_PAIR_COLDSTART",
    "MGLRU_PAIR_WORK",
    "MGLRU_PAIR_RUSAGE",
    "MGLRU_PAIR_MEMCG",
    "MGLRU_PAIR_RESIDENCY",
    "MGLRU_PAIR_DAEMON",
    "MGLRU_PAIR_READBACK",
    "MGLRU_PAIR_VERDICT",
)

KERNEL_ERR_RE = re.compile(r"BUG:|WARNING:|Kernel panic|Oops:")
ALLOWED_LRU_GEN_RE = re.compile(r"^0x[0-9a-f]{4}$")
ALLOWED_DONE_MASK_PREFIXES = ("isolated=", "pageout=", "reclaimed=", "recent=")
FORBIDDEN_KEY_SUBSTRINGS = (
    "phys_addr",
    "paddr",
    "vaddr",
    "pfn",
    "swp_entry",
    "swap_offset",
)

SCHEMA: Dict[str, Tuple[Tuple[str, type], ...]] = {
    "MGLRU_PAIR_ENV": (
        ("mode", str),
        ("dir", str),
        ("kernel", str),
        ("cpus_online", int),
        ("mem_total_kb", int),
        ("swap_total_kb", int),
        ("disk_bytes", int),
        ("lru_gen", str),
        ("cg_swap_max", str),
        ("supervisor_cg", str),
        ("owner_cg", str),
        ("daemon_cg", str),
        ("upager_fds_opened", int),
        ("daemon_spawned", int),
        ("owner_ring_closed", int),
        ("exe_bytes", int),
        ("exe_fnv64", int),
    ),
    "MGLRU_PAIR_CONFIG": (
        ("mode", str),
        ("dir", str),
        ("seed", int),
        ("pages", int),
        ("half_pages", int),
        ("waves", int),
        ("wave_pages", int),
        ("headroom_pages", int),
        ("pressure_pages", int),
        ("target_reclaim_pages", int),
        ("ops_per_wave", int),
        ("total_ops", int),
        ("wave_interval_ms", int),
        ("warmup_ticks", int),
        ("warmup_step_ms", int),
        ("ready_timeout_ms", int),
        ("settle_ms", int),
    ),
    "MGLRU_PAIR_COLDSTART": (
        ("mode", str),
        ("cold_start_us", int),
        ("warmup_rereads", int),
        ("daemon_ready_us", int),
        ("time_to_ready_us", int),
        ("extra_ready_wait_us", int),
        ("ready_armed", int),
        ("pre_timed_evicted", int),
    ),
    "MGLRU_PAIR_WORK": (
        ("mode", str),
        ("ops_completed", int),
        ("probes_per_op", int),
        ("work_bytes", int),
        ("pressure_faulted", int),
        ("timed_elapsed_us", int),
        ("paced_sleep_us", int),
        ("active_work_us", int),
        ("total_wall_us", int),
        ("ops_per_sec", float),
        ("active_ops_per_sec", float),
        ("lat_min_ns", int),
        ("lat_median_ns", int),
        ("lat_p95_ns", int),
        ("lat_p99_ns", int),
        ("lat_max_ns", int),
        ("lat_mean_ns", int),
        ("work_digest", int),
    ),
    "MGLRU_PAIR_RUSAGE": (
        ("mode", str),
        ("owner_user_us", int),
        ("owner_sys_us", int),
        ("owner_cpu_us", int),
        ("owner_minflt", int),
        ("owner_majflt", int),
        ("owner_nvcsw", int),
        ("owner_nivcsw", int),
        ("owner_vmrss_kb", int),
        ("owner_maxrss_kb", int),
        ("daemon_user_us", int),
        ("daemon_sys_us", int),
        ("daemon_cpu_us", int),
        ("daemon_minflt", int),
        ("daemon_majflt", int),
        ("daemon_vmrss_kb", int),
        ("daemon_maxrss_kb", int),
    ),
    "MGLRU_PAIR_MEMCG": (
        ("mode", str),
        ("cur_before", int),
        ("limit", int),
        ("cur_after", int),
        ("swap_after", int),
        ("settle_wait_us", int),
        ("max_events", int),
        ("high_events", int),
        ("oom", int),
        ("oom_kill", int),
        ("pgfault", int),
        ("pgmajfault", int),
        ("pgscan_imm", int),
        ("pgsteal_imm", int),
        ("pgscan_direct_imm", int),
        ("pgsteal_direct_imm", int),
        ("pgscan", int),
        ("pgsteal", int),
        ("pgscan_direct", int),
        ("pgsteal_direct", int),
        ("pgscan_kswapd", int),
        ("pgsteal_kswapd", int),
        ("workingset_refault_file", int),
        ("workingset_refault_anon", int),
        ("workingset_activate_file", int),
        ("workingset_activate_anon", int),
        ("pswpout", int),
        ("pswpin", int),
    ),
    "MGLRU_PAIR_RESIDENCY": (
        ("mode", str),
        ("anon_before", int),
        ("file_before", int),
        ("anon_after", int),
        ("file_after", int),
        ("file_evicted", int),
        ("cold_evicted", int),
        ("hot_evicted", int),
        ("anon_evicted", int),
    ),
    "MGLRU_PAIR_DAEMON": (
        ("mode", str),
        ("daemon_rc", int),
        ("eof_clean", int),
        ("ready_valid", int),
        ("exit_status", str),
        ("exit_reason", str),
        ("samples_total", int),
        ("samples_timed", int),
        ("samples_err", int),
        ("max_nr_gens", int),
        ("aged_total", int),
        ("gaps", int),
        ("picks_total", int),
        ("cold_picks", int),
        ("hot_picks", int),
        ("armed_ok", int),
        ("armed_err", int),
        ("dones_total", int),
        ("dones_charge", int),
        ("dones_canceled", int),
        ("dones_err", int),
        ("isolated_pages", int),
        ("pageout_pages", int),
        ("reclaimed_pages", int),
        ("recent_pages", int),
        ("confirmed_pages", int),
        ("rejected_pages", int),
        ("cold_confirmed", int),
        ("hot_confirmed", int),
        ("resets", int),
        ("resyncs", int),
        ("empty_wakeups", int),
        ("unsettled", int),
        ("proto_err", int),
    ),
    "MGLRU_PAIR_READBACK": (
        ("mode", str),
        ("data_ok", int),
        ("pressure_ok", int),
        ("post_anon_resident", int),
        ("post_file_resident", int),
        ("post_resident", int),
        ("readback_minflt", int),
        ("readback_majflt", int),
    ),
    "MGLRU_PAIR_VERDICT": (
        ("mode", str),
        ("dir", str),
        ("zero_consumption", int),
        ("fallback_indeterminate", int),
        ("native_fallback", int),
        ("native_fallback_pages", int),
        ("insufficient_pressure", int),
        ("shortfall_pages", int),
        ("comparable", int),
        ("reasons", str),
    ),
}

CONFIG_PARITY_KEYS = tuple(k for k, _ in SCHEMA["MGLRU_PAIR_CONFIG"] if k != "mode")


class PairCheckError(ValueError):
    """Raised when a log violates functional integrity, schema, or leak rules."""


def _check(ok: bool, msg: Any) -> None:
    if not ok:
        raise PairCheckError(str(msg))


def check_no_addr_leak(line: str, source: str = "<log>") -> None:
    """Reject any raw 0x hex values except whitelisted 4-digit lru_gen or 32-bit DONE masks."""
    lower = line.lower()
    pos = 0
    while True:
        idx = lower.find("0x", pos)
        if idx < 0:
            break
        prefix = line[:idx]
        rest = lower[idx:]
        if prefix.endswith("lru_gen="):
            tok = rest.split()[0]
            _check(
                ALLOWED_LRU_GEN_RE.fullmatch(tok) is not None,
                f"{source}: invalid lru_gen hex token in line: {line}",
            )
        elif any(prefix.endswith(p) for p in ALLOWED_DONE_MASK_PREFIXES):
            tok = rest.split()[0]
            _check(
                re.fullmatch(r"0x[0-9a-f]{8}", tok) is not None,
                f"{source}: unexpected hex mask width in line: {line}",
            )
        else:
            raise PairCheckError(f"{source}: unexpected 0x address leak in line: {line}")
        pos = idx + 2

    if line.startswith("MGLRU_PAIR_"):
        for tok in line.split()[1:]:
            key = tok.split("=", 1)[0].lower()
            _check(
                key not in ("va", "pa", "pfn")
                and not any(sub in key for sub in FORBIDDEN_KEY_SUBSTRINGS),
                f"{source}: forbidden address/swap key '{key}' in line: {line}",
            )


def _parse_record_line(line: str, expected_tag: str, source: str) -> Dict[str, Any]:
    parts = line.strip().split()
    _check(len(parts) >= 2 and parts[0] == expected_tag, f"{source}: expected {expected_tag}, got: {line}")
    schema = SCHEMA[expected_tag]
    expected_keys = [k for k, _ in schema]
    _check(
        len(parts) - 1 == len(schema),
        f"{source}: {expected_tag} field count {len(parts) - 1} != {len(schema)}: {line}",
    )
    out: Dict[str, Any] = {}
    for tok, (exp_key, typ) in zip(parts[1:], schema):
        _check("=" in tok, f"{source}: malformed token '{tok}' in {expected_tag}")
        k, raw_v = tok.split("=", 1)
        _check(k == exp_key, f"{source}: {expected_tag} expected key '{exp_key}', got '{k}'")
        _check(k not in out, f"{source}: duplicate key '{k}' in {expected_tag}")
        try:
            if typ is int:
                _check(re.fullmatch(r"0|-?[1-9][0-9]*", raw_v) is not None, "invalid decimal")
                out[k] = int(raw_v)
                if k in ("daemon_rc", "native_fallback", "native_fallback_pages"):
                    _check(-1 <= out[k] < 1 << 63, "invalid signed result")
                else:
                    _check(0 <= out[k] < 1 << 64, "unsigned counter out of range")
            elif typ is float:
                _check(re.fullmatch(r"[0-9]+\.[0-9]{2}", raw_v) is not None, "invalid rate")
                out[k] = float(raw_v)
            else:
                _check(len(raw_v) > 0, "empty string value")
                out[k] = raw_v
        except Exception as exc:
            raise PairCheckError(f"{source}: {expected_tag} bad value for {k}='{raw_v}': {exc}") from exc
    _check(list(out.keys()) == expected_keys, f"{source}: key order mismatch in {expected_tag}")
    return out


def parse_run_lines(lines: Iterable[str], source: str = "<lines>") -> Dict[str, Any]:
    raw_lines = [s.rstrip("\r\n") for s in lines]
    pair_lines = []
    last_record = -1
    exits = []
    for i, s in enumerate(raw_lines):
        _check(KERNEL_ERR_RE.search(s) is None, f"{source}: kernel error detected: {s}")
        if "PAIR_EXIT" in s:
            exits.append(i)
        if "MGLRU_PAIR_" in s:
            _check(s.startswith("MGLRU_PAIR_"), f"{source}: malformed record at line {i + 1}")
            check_no_addr_leak(s, source)
            pair_lines.append(s)
            last_record = i

    _check(
        len(pair_lines) == len(RECORD_ORDER),
        f"{source}: expected {len(RECORD_ORDER)} MGLRU_PAIR_* lines, found {len(pair_lines)}",
    )
    _check(
        len(exits) == 1 and exits[0] > last_record and raw_lines[exits[0]] == "PAIR_EXIT 0",
        f"{source}: expected exactly one PAIR_EXIT 0 after the verdict",
    )

    parsed: Dict[str, Any] = {"source": source}
    for line, tag in zip(pair_lines, RECORD_ORDER):
        section_name = tag[len("MGLRU_PAIR_"):].lower()
        parsed[section_name] = _parse_record_line(line, tag, source)

    verify_single_run(parsed)
    return parsed


def parse_run_file(path: Path | str) -> Dict[str, Any]:
    p = Path(path)
    _check(p.is_file(), f"log file does not exist: {p}")
    text = p.read_text(encoding="utf-8", errors="replace")
    return parse_run_lines(text.splitlines(), source=str(p))


def verify_single_run(run: Dict[str, Any]) -> Dict[str, Any]:
    """Verify internal consistency, integrity, and comparability flags of one run."""
    src = run.get("source", "<run>")
    env = run["env"]
    cfg = run["config"]
    cs = run["coldstart"]
    work = run["work"]
    ru = run["rusage"]
    cg = run["memcg"]
    res = run["residency"]
    dm = run["daemon"]
    rb = run["readback"]
    vd = run["verdict"]

    mode = env["mode"]
    direction = env["dir"]
    _check(mode in ("native", "userspace"), f"{src}: invalid mode {mode}")
    _check(direction in ("cold0", "cold1"), f"{src}: invalid dir {direction}")

    for sec_name in ("config", "coldstart", "work", "rusage", "memcg", "residency", "daemon", "readback", "verdict"):
        _check(run[sec_name]["mode"] == mode, f"{src}: mode mismatch in {sec_name}")
    _check(cfg["dir"] == direction and vd["dir"] == direction, f"{src}: dir mismatch")

    # Workload configuration checks (>= 256 anon & file pages, predetermined pressure).
    pages = cfg["pages"]
    half_pages = cfg["half_pages"]
    _check(256 <= pages <= 4096 and pages % 2 == 0, f"{src}: invalid pages={pages}")
    _check(half_pages == pages // 2, f"{src}: half_pages={half_pages} != {pages // 2}")
    _check(1 <= cfg["seed"] <= (1 << 63) - 1, f"{src}: invalid seed={cfg['seed']}")
    _check(1 <= cfg["waves"] <= 64, f"{src}: invalid waves={cfg['waves']}")
    _check(1 <= cfg["wave_pages"] <= 256, f"{src}: invalid wave_pages={cfg['wave_pages']}")
    _check(4 <= cfg["headroom_pages"] <= 256, f"{src}: invalid headroom_pages={cfg['headroom_pages']}")
    _check(
        cfg["target_reclaim_pages"] == cfg["waves"] * cfg["wave_pages"] <= half_pages,
        f"{src}: target_reclaim_pages out of bounds",
    )
    _check(
        cfg["pressure_pages"] == cfg["headroom_pages"] + cfg["target_reclaim_pages"] <= 8192,
        f"{src}: pressure_pages mismatch",
    )
    _check(
        32 <= cfg["ops_per_wave"] <= 16384
        and cfg["ops_per_wave"] % 2 == 0
        and cfg["total_ops"] == cfg["waves"] * cfg["ops_per_wave"],
        f"{src}: ops_per_wave / total_ops mismatch",
    )
    for key, low, high in (
        ("wave_interval_ms", 0, 5000),
        ("warmup_ticks", 0, 32),
        ("warmup_step_ms", 0, 2000),
        ("ready_timeout_ms", 100, 15000),
        ("settle_ms", 2300, 15000),
    ):
        _check(low <= cfg[key] <= high, f"{src}: invalid {key}={cfg[key]}")

    # Cold-start invariants.
    _check(cs["warmup_rereads"] == cfg["warmup_ticks"], f"{src}: warmup_rereads != warmup_ticks")
    _check(cs["ready_armed"] in (0, 1), f"{src}: bad ready_armed={cs['ready_armed']}")
    if mode == "native":
        _check(
            cs["daemon_ready_us"] == 0
            and cs["time_to_ready_us"] == 0
            and cs["extra_ready_wait_us"] == 0
            and cs["ready_armed"] == 0,
            f"{src}: native coldstart has non-zero daemon fields",
        )
    elif cs["ready_armed"] == 1:
        _check(
            cs["time_to_ready_us"] >= cs["daemon_ready_us"],
            f"{src}: time_to_ready_us < daemon_ready_us",
        )

    # Timed work & latency distribution checks.
    _check(work["ops_completed"] == cfg["total_ops"], f"{src}: ops_completed != total_ops")
    _check(work["probes_per_op"] == PROBES_PER_OP, f"{src}: probes_per_op mismatch")
    _check(
        work["work_bytes"] == work["ops_completed"] * PROBES_PER_OP * PROBE_STRIDE_BYTES,
        f"{src}: work_bytes mismatch",
    )
    _check(work["pressure_faulted"] == cfg["pressure_pages"], f"{src}: pressure_faulted != pressure_pages")
    _check(work["timed_elapsed_us"] >= 1 and work["active_work_us"] >= 1, f"{src}: zero elapsed time")
    _check(
        work["paced_sleep_us"] <= work["timed_elapsed_us"]
        and work["active_work_us"] == max(1, work["timed_elapsed_us"] - work["paced_sleep_us"]),
        f"{src}: active time does not account for paced sleep",
    )
    if cfg["waves"] == 1 or not cfg["wave_interval_ms"]:
        _check(work["paced_sleep_us"] == 0, f"{src}: unexpected paced sleep")
    for key, elapsed in (("ops_per_sec", "timed_elapsed_us"), ("active_ops_per_sec", "active_work_us")):
        expected = work["ops_completed"] * 1_000_000.0 / work[elapsed]
        _check(work[key] == round(expected, 2), f"{src}: {key} inconsistent with {elapsed}")
    _check(
        work["total_wall_us"] == cs["cold_start_us"] + work["timed_elapsed_us"],
        f"{src}: total_wall_us != cold_start_us + timed_elapsed_us",
    )
    _check(
        0 <= work["lat_min_ns"] <= work["lat_median_ns"] <= work["lat_p95_ns"] <= work["lat_p99_ns"] <= work["lat_max_ns"],
        f"{src}: non-monotonic latency percentiles",
    )
    _check(
        work["lat_min_ns"] <= work["lat_mean_ns"] <= work["lat_max_ns"],
        f"{src}: lat_mean_ns outside [min, max]",
    )
    _check(0 <= work["work_digest"] < (1 << 64), f"{src}: invalid work_digest")

    # Resource usage invariants.
    _check(
        ru["owner_cpu_us"] == ru["owner_user_us"] + ru["owner_sys_us"],
        f"{src}: owner_cpu_us != user + sys",
    )
    _check(
        ru["daemon_cpu_us"] == ru["daemon_user_us"] + ru["daemon_sys_us"],
        f"{src}: daemon_cpu_us != user + sys",
    )
    if mode == "native":
        _check(
            ru["daemon_user_us"] == 0
            and ru["daemon_sys_us"] == 0
            and ru["daemon_cpu_us"] == 0
            and ru["daemon_minflt"] == 0
            and ru["daemon_majflt"] == 0
            and ru["daemon_vmrss_kb"] == 0
            and ru["daemon_maxrss_kb"] == 0,
            f"{src}: native mode reported non-zero daemon rusage/RSS",
        )

    # Memcg, residency, and readback integrity checks.
    _check(cg["oom"] == 0 and cg["oom_kill"] == 0, f"{src}: OOM event recorded in memcg")
    before_pages = (cg["cur_before"] + PAGE_BYTES - 1) // PAGE_BYTES
    _check(cg["limit"] == (before_pages + cfg["headroom_pages"]) * PAGE_BYTES,
           f"{src}: invalid memcg limit")
    _check(cg["settle_wait_us"] >= cfg["settle_ms"] * 1000,
           f"{src}: memcg settlement shorter than configured")
    # The first sample can lag by an entire batch. Each cumulative
    # counter must catch up or stay unchanged before the final sample.
    for key in ("pgscan", "pgsteal", "pgscan_direct", "pgsteal_direct"):
        _check(cg[key + "_imm"] <= cg[key], f"{src}: {key} decreased after settlement")
    _check(cg["pgscan"] >= cg["pgsteal"], f"{src}: pgscan < pgsteal")
    for path in ("direct", "kswapd"):
        _check(cg["pgsteal_" + path] <= cg["pgscan_" + path],
               f"{src}: {path} steals exceed scans")
    for key in ("pgscan", "pgsteal"):
        _check(cg[key + "_direct"] + cg[key + "_kswapd"] <= cg[key],
               f"{src}: direct and kswapd exceed total {key}")

    _check(
        0 <= res["anon_before"] <= pages
        and 0 <= res["file_before"] <= pages
        and 0 <= res["anon_after"] <= pages
        and 0 <= res["file_after"] <= pages,
        f"{src}: residency counts exceed pages",
    )
    _check(cs["pre_timed_evicted"] == 2 * pages - res["anon_before"] - res["file_before"],
           f"{src}: pre-timed residency mismatch")
    # Evicted is the set difference pre & ~post. A page missing at
    # baseline may become resident, so the raw count delta is a lower bound.
    for kind in ("anon", "file"):
        before, after = res[kind + "_before"], res[kind + "_after"]
        _check(before - after <= res[kind + "_evicted"] <= min(before, pages - after),
               f"{src}: impossible {kind} eviction count")
    _check(
        max(res["cold_evicted"], res["hot_evicted"]) <= half_pages
        and res["cold_evicted"] + res["hot_evicted"] == res["file_evicted"],
        f"{src}: cold_evicted + hot_evicted != file_evicted",
    )

    _check(rb["data_ok"] == 1 and rb["pressure_ok"] == 1, f"{src}: readback data verification failed")
    _check(
        rb["post_anon_resident"] == pages
        and rb["post_file_resident"] == pages
        and rb["post_resident"] == 1,
        f"{src}: post-readback working set not fully resident",
    )

    # Mode isolation and daemon accounting checks.
    below_evicted = cg["pgsteal"] < res["file_evicted"] + res["anon_evicted"]
    below_confirmed = mode == "userspace" and cg["pgsteal"] < dm["confirmed_pages"]
    indeterminate = mode == "userspace" and (below_evicted or below_confirmed)
    if mode == "native":
        _check(
            env["upager_fds_opened"] == 0
            and env["daemon_spawned"] == 0
            and env["owner_ring_closed"] == 0
            and env["daemon_cg"] == "none",
            f"{src}: native mode violated zero-upager/zero-daemon contract",
        )
        _check(
            dm["daemon_rc"] == -1
            and dm["exit_status"] == "none"
            and dm["exit_reason"] == "none"
            and all(dm[k] == 0 for k, t in SCHEMA["MGLRU_PAIR_DAEMON"] if t is int and k != "daemon_rc"),
            f"{src}: native mode has non-empty daemon stats",
        )
        exp_zero_cons = 0
        exp_fb_pages = 0
        exp_fb = 0
    else:
        _check(
            env["upager_fds_opened"] == 3 and env["daemon_spawned"] == 1,
            f"{src}: userspace mode did not open upager ring + daemon",
        )
        _check(
            dm["daemon_rc"] == 0
            and dm["eof_clean"] == 1
            and dm["ready_valid"] == 1
            and dm["exit_status"] == "ok"
            and dm["exit_reason"] == "signal"
            and dm["samples_err"] == 0
            and dm["armed_err"] == 0
            and dm["dones_err"] == 0
            and dm["proto_err"] == 0
            and dm["unsettled"] == 0,
            f"{src}: userspace daemon did not exit cleanly on SIGTERM",
        )
        # The single-command file daemon can arm 1..32 slots per sample.
        # Canceled commands reject all their slots without isolating any.
        picks, armed = dm["picks_total"], dm["armed_ok"]
        _check(
            max(dm["samples_timed"], dm["aged_total"], dm["gaps"], armed) <= dm["samples_total"]
            and cs["ready_armed"] <= armed == dm["dones_total"] == dm["dones_charge"] + dm["dones_canceled"]
            and armed <= picks <= 32 * armed,
            f"{src}: inconsistent sample, arm and DONE counts",
        )
        charge_capacity = min(32 * dm["dones_charge"], picks - dm["dones_canceled"])
        _check(
            dm["cold_picks"] + dm["hot_picks"] == picks == dm["confirmed_pages"] + dm["rejected_pages"]
            and dm["cold_confirmed"] <= dm["cold_picks"] and dm["hot_confirmed"] <= dm["hot_picks"]
            and dm["cold_confirmed"] + dm["hot_confirmed"] == dm["reclaimed_pages"] == dm["confirmed_pages"]
            and dm["reclaimed_pages"] <= dm["isolated_pages"] <= charge_capacity
            and dm["recent_pages"] + dm["reclaimed_pages"] <= charge_capacity
            and dm["pageout_pages"] == 0,
            f"{src}: userspace daemon slot/confirmation accounting mismatch",
        )
        _check(ru["daemon_maxrss_kb"] > 0, f"{src}: userspace daemon_maxrss_kb must be > 0")
        exp_zero_cons = 1 if dm["confirmed_pages"] == 0 else 0
        if indeterminate:
            exp_fb = exp_fb_pages = -1
        else:
            exp_fb_pages = min(cg["pgsteal"] - dm["confirmed_pages"], (1 << 63) - 1)
            exp_fb = int(exp_fb_pages > 0)

    target_rec = cfg["target_reclaim_pages"]
    min_expected_steal = (target_rec * 3) // 4 if target_rec >= 4 else 1
    min_expected_steal = max(min_expected_steal, cfg["wave_pages"])
    min_expected_steal = min(min_expected_steal, target_rec)
    exp_insuff = 1 if (cg["max_events"] == 0 or cg["pgsteal"] < min_expected_steal) else 0
    exp_shortfall = max(0, target_rec - cg["pgsteal"])

    _check(vd["zero_consumption"] == exp_zero_cons, f"{src}: zero_consumption mismatch")
    _check(vd["fallback_indeterminate"] == int(indeterminate), f"{src}: fallback_indeterminate mismatch")
    _check(vd["native_fallback_pages"] == exp_fb_pages, f"{src}: native_fallback_pages mismatch")
    _check(vd["native_fallback"] == exp_fb, f"{src}: native_fallback mismatch")
    _check(vd["insufficient_pressure"] == exp_insuff, f"{src}: insufficient_pressure mismatch")
    _check(vd["shortfall_pages"] == exp_shortfall, f"{src}: shortfall_pages mismatch")

    # Recompute single-run comparability preconditions independently.
    expected_reasons: List[str] = []
    if env["cpus_online"] != EXPECTED_CPUS:
        expected_reasons.append("bad_cpus")
    if not (MEM_768M_MIN_KB <= env["mem_total_kb"] <= MEM_768M_MAX_KB):
        expected_reasons.append("bad_mem_total")
    if env["disk_bytes"] != EXPECTED_DISK_BYTES:
        expected_reasons.append("bad_disk")
    if env["swap_total_kb"] <= 0:
        expected_reasons.append("no_system_swap")
    if env["cg_swap_max"] != "0" or cg["swap_after"] > 0 or cg["pswpout"] > 0:
        expected_reasons.append("cg_swap_not_disabled")
    if env["supervisor_cg"] != "root":
        expected_reasons.append("bad_supervisor_cg")
    if env["owner_cg"] in ("bad", "root", ""):
        expected_reasons.append("bad_owner_cg")
    if mode == "native":
        if not env["kernel"].startswith("7.0.14"):
            expected_reasons.append("native_kernel_not_7_0_14")
        if env["lru_gen"] != "0x0007":
            expected_reasons.append("bad_lru_gen")
    else:
        if env["lru_gen"] != "0x0000":
            expected_reasons.append("bad_lru_gen")
        if env["daemon_cg"] != "root" or env["owner_ring_closed"] != 1:
            expected_reasons.append("bad_daemon_isolation")
        if cs["ready_armed"] == 0:
            expected_reasons.append("not_ready")
        if exp_zero_cons:
            expected_reasons.append("zero_consumption")
    if cs["pre_timed_evicted"] > 0:
        expected_reasons.append("pre_timed_eviction")
    if below_evicted:
        expected_reasons.append("pgsteal_lt_evicted")
    if below_confirmed:
        expected_reasons.append("pgsteal_lt_confirmed")
    if indeterminate:
        expected_reasons.append("fallback_indeterminate")
    if exp_insuff:
        expected_reasons.append("insufficient_pressure")

    exp_comp = 1 if not expected_reasons else 0
    exp_reason_str = "none" if not expected_reasons else ",".join(expected_reasons)
    _check(
        vd["comparable"] == exp_comp and vd["reasons"] == exp_reason_str,
        f"{src}: verdict comparable={vd['comparable']} reasons={vd['reasons']} "
        f"!= expected comparable={exp_comp} reasons={exp_reason_str}",
    )
    return run


def format_single_summary(run: Dict[str, Any]) -> str:
    env = run["env"]
    cfg = run["config"]
    cs = run["coldstart"]
    work = run["work"]
    ru = run["rusage"]
    cg = run["memcg"]
    res = run["residency"]
    dm = run["daemon"]
    vd = run["verdict"]
    return (
        f"PAIR_CHECK_SINGLE mode={env['mode']} dir={env['dir']} kernel={env['kernel']} "
        f"lru_gen={env['lru_gen']} pages={cfg['pages']} pressure_pages={cfg['pressure_pages']} "
        f"ops={work['ops_completed']} ops_per_sec={work['ops_per_sec']:.2f} "
        f"timed_us={work['timed_elapsed_us']} time_to_ready_us={cs['time_to_ready_us']} "
        f"lat_med_ns={work['lat_median_ns']} lat_p95_ns={work['lat_p95_ns']} "
        f"lat_p99_ns={work['lat_p99_ns']} owner_cpu_us={ru['owner_cpu_us']} "
        f"daemon_cpu_us={ru['daemon_cpu_us']} daemon_maxrss_kb={ru['daemon_maxrss_kb']} "
        f"minflt={ru['owner_minflt']} majflt={ru['owner_majflt']} "
        f"ws_refault_file={cg['workingset_refault_file']} "
        f"settle_wait_us={cg['settle_wait_us']} pgsteal_imm={cg['pgsteal_imm']} "
        f"pgscan={cg['pgscan']} pgsteal={cg['pgsteal']} "
        f"samples={dm['samples_total']} confirmed={dm['confirmed_pages']} "
        f"cold_evicted={res['cold_evicted']} hot_evicted={res['hot_evicted']} "
        f"zero_consumption={vd['zero_consumption']} "
        f"fallback_indeterminate={vd['fallback_indeterminate']} "
        f"native_fallback_pages={vd['native_fallback_pages']} "
        f"insufficient_pressure={vd['insufficient_pressure']} "
        f"comparable={vd['comparable']} reasons={vd['reasons']}"
    )


def _ratio(num: float, den: float, comparable: int) -> Optional[float]:
    return round(num / den, 4) if comparable and den > 0 else None


def compare_pair(run_a: Dict[str, Any], run_b: Dict[str, Any]) -> Dict[str, Any]:
    """Compare one native run and one userspace run without performance thresholds."""
    modes = {run_a["env"]["mode"]: run_a, run_b["env"]["mode"]: run_b}
    _check(
        set(modes.keys()) == {"native", "userspace"},
        f"paired comparison requires one native and one userspace log, got: "
        f"{run_a['env']['mode']} and {run_b['env']['mode']}",
    )
    nat = modes["native"]
    usr = modes["userspace"]

    pair_reasons: List[str] = []

    if nat["verdict"]["comparable"] == 0:
        for r in nat["verdict"]["reasons"].split(","):
            if r and r != "none":
                pair_reasons.append(f"native_{r}")
    if usr["verdict"]["comparable"] == 0:
        for r in usr["verdict"]["reasons"].split(","):
            if r and r != "none":
                pair_reasons.append(f"userspace_{r}")

    # Native mode must run on Linux 7.0.14.
    if not nat["env"]["kernel"].startswith("7.0.14") and "native_native_kernel_not_7_0_14" not in pair_reasons:
        pair_reasons.append("native_kernel_not_7_0_14")

    # Same static binary verification.
    if (
        nat["env"]["exe_bytes"] <= 0
        or nat["env"]["exe_bytes"] != usr["env"]["exe_bytes"]
        or nat["env"]["exe_fnv64"] == 0
        or nat["env"]["exe_fnv64"] != usr["env"]["exe_fnv64"]
    ):
        pair_reasons.append("binary_mismatch")

    # Isolated guest hardware parity.
    if nat["env"]["cpus_online"] != usr["env"]["cpus_online"]:
        pair_reasons.append("cpu_count_mismatch")
    if abs(nat["env"]["mem_total_kb"] - usr["env"]["mem_total_kb"]) > MEM_PAIR_MAX_DELTA_KB:
        pair_reasons.append("mem_total_mismatch")
    if nat["env"]["disk_bytes"] != usr["env"]["disk_bytes"]:
        pair_reasons.append("disk_bytes_mismatch")
    if nat["env"]["owner_cg"] != usr["env"]["owner_cg"]:
        pair_reasons.append("owner_cg_mismatch")

    # Identical workload config, pressure schedule, and reread schedule.
    cfg_mismatch = [k for k in CONFIG_PARITY_KEYS if nat["config"][k] != usr["config"][k]]
    if cfg_mismatch:
        pair_reasons.append("config_mismatch")
    if nat["coldstart"]["warmup_rereads"] != usr["coldstart"]["warmup_rereads"]:
        pair_reasons.append("reread_mismatch")

    if not cfg_mismatch:
        _check(
            nat["work"]["ops_completed"] == usr["work"]["ops_completed"]
            and nat["work"]["pressure_faulted"] == usr["work"]["pressure_faulted"]
            and nat["work"]["work_digest"] == usr["work"]["work_digest"],
            "identical seed/config produced different work_digest across native and userspace",
        )
    elif nat["work"]["work_digest"] != usr["work"]["work_digest"]:
        pair_reasons.append("work_digest_mismatch")

    comparable = 1 if not pair_reasons else 0
    reason_str = "none" if not pair_reasons else ",".join(pair_reasons)

    nw = nat["work"]
    uw = usr["work"]
    nr = nat["rusage"]
    ur = usr["rusage"]
    nc = nat["memcg"]
    uc = usr["memcg"]
    nres = nat["residency"]
    ures = usr["residency"]
    ud = usr["daemon"]
    ucs = usr["coldstart"]
    uvd = usr["verdict"]

    usr_total_cpu_us = ur["owner_cpu_us"] + ur["daemon_cpu_us"]
    summary = {
        "dir": nat["config"]["dir"] if "dir" not in cfg_mismatch else f"{nat['config']['dir']}_vs_{usr['config']['dir']}",
        "seed": nat["config"]["seed"],
        "pages": nat["config"]["pages"],
        "pressure_pages": nat["config"]["pressure_pages"],
        "ops": nw["ops_completed"],
        "work_digest": nw["work_digest"],
        "native_kernel": nat["env"]["kernel"],
        "userspace_kernel": usr["env"]["kernel"],
        "native_ops_per_sec": nw["ops_per_sec"],
        "userspace_ops_per_sec": uw["ops_per_sec"],
        "ops_ratio_u_vs_n": _ratio(uw["ops_per_sec"], nw["ops_per_sec"], comparable),
        "native_active_ops_per_sec": nw["active_ops_per_sec"],
        "userspace_active_ops_per_sec": uw["active_ops_per_sec"],
        "active_ops_ratio_u_vs_n": _ratio(uw["active_ops_per_sec"], nw["active_ops_per_sec"], comparable),
        "native_timed_us": nw["timed_elapsed_us"],
        "userspace_timed_us": uw["timed_elapsed_us"],
        "userspace_time_to_ready_us": ucs["time_to_ready_us"],
        "userspace_cold_start_us": ucs["cold_start_us"],
        "native_lat_median_ns": nw["lat_median_ns"],
        "userspace_lat_median_ns": uw["lat_median_ns"],
        "native_lat_p95_ns": nw["lat_p95_ns"],
        "userspace_lat_p95_ns": uw["lat_p95_ns"],
        "native_lat_p99_ns": nw["lat_p99_ns"],
        "userspace_lat_p99_ns": uw["lat_p99_ns"],
        "native_owner_cpu_us": nr["owner_cpu_us"],
        "userspace_owner_cpu_us": ur["owner_cpu_us"],
        "userspace_daemon_cpu_us": ur["daemon_cpu_us"],
        "userspace_total_cpu_us": usr_total_cpu_us,
        "native_owner_maxrss_kb": nr["owner_maxrss_kb"],
        "userspace_owner_maxrss_kb": ur["owner_maxrss_kb"],
        "userspace_daemon_maxrss_kb": ur["daemon_maxrss_kb"],
        "native_minflt": nr["owner_minflt"],
        "userspace_minflt": ur["owner_minflt"],
        "native_majflt": nr["owner_majflt"],
        "userspace_majflt": ur["owner_majflt"],
        "native_ws_refault_file": nc["workingset_refault_file"],
        "userspace_ws_refault_file": uc["workingset_refault_file"],
        "native_pgscan": nc["pgscan"],
        "userspace_pgscan": uc["pgscan"],
        "native_pgsteal": nc["pgsteal"],
        "userspace_pgsteal": uc["pgsteal"],
        "userspace_samples": ud["samples_total"],
        "userspace_confirmed": ud["confirmed_pages"],
        "userspace_zero_consumption": uvd["zero_consumption"],
        "userspace_fallback_indeterminate": uvd["fallback_indeterminate"],
        "userspace_native_fallback": uvd["native_fallback"],
        "userspace_native_fallback_pages": uvd["native_fallback_pages"],
        "native_cold_evicted": nres["cold_evicted"],
        "userspace_cold_evicted": ures["cold_evicted"],
        "native_hot_evicted": nres["hot_evicted"],
        "userspace_hot_evicted": ures["hot_evicted"],
        "comparable": comparable,
        "reasons": reason_str,
    }
    return summary


def format_pair_summary(s: Dict[str, Any]) -> str:
    def ratio(key: str) -> str:
        return "NA" if s[key] is None else f"{s[key]:.4f}"

    return (
        f"PAIR_CHECK_COMPARE dir={s['dir']} seed={s['seed']} pages={s['pages']} "
        f"pressure_pages={s['pressure_pages']} ops={s['ops']} work_digest={s['work_digest']} "
        f"native_ops_per_sec={s['native_ops_per_sec']:.2f} "
        f"userspace_ops_per_sec={s['userspace_ops_per_sec']:.2f} "
        f"ops_ratio_u_vs_n={ratio('ops_ratio_u_vs_n')} "
        f"native_active_ops_per_sec={s['native_active_ops_per_sec']:.2f} "
        f"userspace_active_ops_per_sec={s['userspace_active_ops_per_sec']:.2f} "
        f"active_ops_ratio_u_vs_n={ratio('active_ops_ratio_u_vs_n')} "
        f"native_timed_us={s['native_timed_us']} userspace_timed_us={s['userspace_timed_us']} "
        f"userspace_time_to_ready_us={s['userspace_time_to_ready_us']} "
        f"userspace_cold_start_us={s['userspace_cold_start_us']} "
        f"native_lat_median_ns={s['native_lat_median_ns']} "
        f"userspace_lat_median_ns={s['userspace_lat_median_ns']} "
        f"native_lat_p95_ns={s['native_lat_p95_ns']} "
        f"userspace_lat_p95_ns={s['userspace_lat_p95_ns']} "
        f"native_lat_p99_ns={s['native_lat_p99_ns']} "
        f"userspace_lat_p99_ns={s['userspace_lat_p99_ns']} "
        f"native_owner_cpu_us={s['native_owner_cpu_us']} "
        f"userspace_owner_cpu_us={s['userspace_owner_cpu_us']} "
        f"userspace_daemon_cpu_us={s['userspace_daemon_cpu_us']} "
        f"userspace_total_cpu_us={s['userspace_total_cpu_us']} "
        f"native_owner_maxrss_kb={s['native_owner_maxrss_kb']} "
        f"userspace_owner_maxrss_kb={s['userspace_owner_maxrss_kb']} "
        f"userspace_daemon_maxrss_kb={s['userspace_daemon_maxrss_kb']} "
        f"native_minflt={s['native_minflt']} userspace_minflt={s['userspace_minflt']} "
        f"native_majflt={s['native_majflt']} userspace_majflt={s['userspace_majflt']} "
        f"native_ws_refault_file={s['native_ws_refault_file']} "
        f"userspace_ws_refault_file={s['userspace_ws_refault_file']} "
        f"native_pgscan={s['native_pgscan']} userspace_pgscan={s['userspace_pgscan']} "
        f"native_pgsteal={s['native_pgsteal']} userspace_pgsteal={s['userspace_pgsteal']} "
        f"userspace_samples={s['userspace_samples']} "
        f"userspace_confirmed={s['userspace_confirmed']} "
        f"userspace_zero_consumption={s['userspace_zero_consumption']} "
        f"userspace_fallback_indeterminate={s['userspace_fallback_indeterminate']} "
        f"userspace_native_fallback={s['userspace_native_fallback']} "
        f"userspace_native_fallback_pages={s['userspace_native_fallback_pages']} "
        f"native_cold_evicted={s['native_cold_evicted']} "
        f"userspace_cold_evicted={s['userspace_cold_evicted']} "
        f"native_hot_evicted={s['native_hot_evicted']} "
        f"userspace_hot_evicted={s['userspace_hot_evicted']} "
        f"comparable={s['comparable']} reasons={s['reasons']}"
    )


def compare_bidirectional(
    c0_a: Dict[str, Any],
    c0_b: Dict[str, Any],
    c1_a: Dict[str, Any],
    c1_b: Dict[str, Any],
) -> Dict[str, Any]:
    s0 = compare_pair(c0_a, c0_b)
    s1 = compare_pair(c1_a, c1_b)
    reasons: List[str] = []
    if s0["dir"] != "cold0":
        reasons.append("first_pair_not_cold0")
    if s1["dir"] != "cold1":
        reasons.append("second_pair_not_cold1")
    if s0["comparable"] == 0:
        reasons.append(f"cold0({s0['reasons']})")
    if s1["comparable"] == 0:
        reasons.append(f"cold1({s1['reasons']})")
    if any(c0_a["config"][k] != c1_a["config"][k] for k in CONFIG_PARITY_KEYS if k != "dir"):
        reasons.append("cross_dir_config_mismatch")
    if any(c0_a["env"][k] != c1_a["env"][k] for k in ("exe_fnv64", "exe_bytes")):
        reasons.append("cross_dir_binary_mismatch")

    comparable = 1 if not reasons else 0
    return {
        "cold0": s0,
        "cold1": s1,
        "comparable": comparable,
        "reasons": "none" if not reasons else ",".join(reasons),
    }


def _make_synthetic_lines(
    mode: str,
    direction: str = "cold0",
    kernel: str = "7.0.14",
    lru_gen: Optional[str] = None,
    confirmed: int = 128,
    pgsteal: int = 128,
    exe_fnv64: int = 9876543210123456789,
    digest: int = 1234567890123456789,
    immediate: Optional[int] = None,
    evicted: Optional[int] = None,
) -> List[str]:
    is_usr = mode == "userspace"
    if immediate is None:
        immediate = pgsteal
    if evicted is None:
        evicted = min(pgsteal, 256)
    charges = (confirmed + 31) // 32 if is_usr else 0
    armed = charges + int(is_usr)  # One additional canceled batch.
    lg = lru_gen if lru_gen is not None else ("0x0000" if is_usr else "0x0007")
    zero_cons = 1 if (is_usr and confirmed == 0) else 0
    unknown = is_usr and pgsteal < max(confirmed, evicted)
    fb_pages = pgsteal - confirmed if is_usr else 0
    fb = int(fb_pages > 0)
    if unknown:
        fb_pages = fb = -1
    insuff = 1 if pgsteal < 96 else 0
    shortfall = max(0, 128 - pgsteal)

    reasons: List[str] = []
    if mode == "native" and not kernel.startswith("7.0.14"):
        reasons.append("native_kernel_not_7_0_14")
    if mode == "native" and lg != "0x0007":
        reasons.append("bad_lru_gen")
    if mode == "userspace" and lg != "0x0000":
        reasons.append("bad_lru_gen")
    if zero_cons:
        reasons.append("zero_consumption")
    if pgsteal < evicted:
        reasons.append("pgsteal_lt_evicted")
    if is_usr and pgsteal < confirmed:
        reasons.append("pgsteal_lt_confirmed")
    if unknown:
        reasons.append("fallback_indeterminate")
    if insuff:
        reasons.append("insufficient_pressure")
    comp = 1 if not reasons else 0
    rstr = "none" if not reasons else ",".join(reasons)

    return [
        (
            f"MGLRU_PAIR_ENV mode={mode} dir={direction} kernel={kernel} cpus_online=2 "
            f"mem_total_kb=754200 swap_total_kb=262140 disk_bytes=33554432 lru_gen={lg} "
            f"cg_swap_max=0 supervisor_cg=root owner_cg=pagerlab "
            f"daemon_cg={'root' if is_usr else 'none'} "
            f"upager_fds_opened={3 if is_usr else 0} "
            f"daemon_spawned={1 if is_usr else 0} "
            f"owner_ring_closed={1 if is_usr else 0} "
            f"exe_bytes=912384 exe_fnv64={exe_fnv64}"
        ),
        (
            f"MGLRU_PAIR_CONFIG mode={mode} dir={direction} seed=20261215 pages=512 "
            f"half_pages=256 waves=4 wave_pages=32 headroom_pages=16 pressure_pages=144 "
            f"target_reclaim_pages=128 ops_per_wave=512 total_ops=2048 "
            f"wave_interval_ms=300 warmup_ticks=4 warmup_step_ms=180 ready_timeout_ms=3000 settle_ms=2400"
        ),
        (
            f"MGLRU_PAIR_COLDSTART mode={mode} cold_start_us={725000 if is_usr else 721000} "
            f"warmup_rereads=4 daemon_ready_us={1800 if is_usr else 0} "
            f"time_to_ready_us={503200 if is_usr else 0} "
            f"extra_ready_wait_us=0 ready_armed={1 if is_usr else 0} pre_timed_evicted=0"
        ),
        (
            f"MGLRU_PAIR_WORK mode={mode} ops_completed=2048 probes_per_op=12 "
            f"work_bytes=1572864 pressure_faulted=144 timed_elapsed_us=912000 "
            f"paced_sleep_us=900400 active_work_us=11600 "
            f"total_wall_us={(725000 if is_usr else 721000) + 912000} "
            f"ops_per_sec=2245.61 active_ops_per_sec=176551.72 "
            f"lat_min_ns=180 lat_median_ns=310 lat_p95_ns=620 lat_p99_ns=1400 "
            f"lat_max_ns=18500 lat_mean_ns=390 work_digest={digest}"
        ),
        (
            f"MGLRU_PAIR_RUSAGE mode={mode} owner_user_us=4200 owner_sys_us=6800 "
            f"owner_cpu_us=11000 owner_minflt=144 owner_majflt=0 owner_nvcsw=4 "
            f"owner_nivcsw=1 owner_vmrss_kb=4800 owner_maxrss_kb=5312 "
            f"daemon_user_us={1500 if is_usr else 0} daemon_sys_us={2100 if is_usr else 0} "
            f"daemon_cpu_us={3600 if is_usr else 0} daemon_minflt={92 if is_usr else 0} "
            f"daemon_majflt=0 daemon_vmrss_kb={2100 if is_usr else 0} "
            f"daemon_maxrss_kb={2240 if is_usr else 0}"
        ),
        (
            f"MGLRU_PAIR_MEMCG mode={mode} cur_before=4325376 limit=4390912 "
            f"cur_after=4386816 swap_after=0 settle_wait_us=2400010 max_events={4 if pgsteal > 0 else 0} "
            f"high_events=0 oom=0 oom_kill=0 pgfault=144 pgmajfault=0 "
            f"pgscan_imm={immediate} pgsteal_imm={immediate} "
            f"pgscan_direct_imm={immediate} pgsteal_direct_imm={immediate} "
            f"pgscan={max(pgsteal, 128) if pgsteal > 0 else 0} pgsteal={pgsteal} "
            f"pgscan_direct={max(pgsteal, 128) if pgsteal > 0 else 0} "
            f"pgsteal_direct={pgsteal} pgscan_kswapd=0 pgsteal_kswapd=0 "
            f"workingset_refault_file=0 workingset_refault_anon=0 "
            f"workingset_activate_file=0 workingset_activate_anon=0 pswpout=0 pswpin=0"
        ),
        (
            f"MGLRU_PAIR_RESIDENCY mode={mode} anon_before=512 file_before=512 "
            f"anon_after=512 file_after={512 - evicted} file_evicted={evicted} "
            f"cold_evicted={evicted} hot_evicted=0 anon_evicted=0"
        ),
        (
            f"MGLRU_PAIR_DAEMON mode={mode} daemon_rc={0 if is_usr else -1} "
            f"eof_clean={int(is_usr)} ready_valid={int(is_usr)} "
            f"exit_status={'ok' if is_usr else 'none'} "
            f"exit_reason={'signal' if is_usr else 'none'} "
            f"samples_total={7 if is_usr else 0} samples_timed={4 if is_usr else 0} "
            f"samples_err=0 max_nr_gens={4 if is_usr else 0} "
            f"aged_total={1 if is_usr else 0} gaps=0 "
            f"picks_total={(confirmed + 32) if is_usr else 0} "
            f"cold_picks={(confirmed + 32) if is_usr else 0} hot_picks=0 "
            f"armed_ok={armed} armed_err=0 dones_total={armed} dones_charge={charges} "
            f"dones_canceled={1 if is_usr else 0} dones_err=0 "
            f"isolated_pages={confirmed if is_usr else 0} pageout_pages=0 "
            f"reclaimed_pages={confirmed if is_usr else 0} recent_pages=0 "
            f"confirmed_pages={confirmed if is_usr else 0} "
            f"rejected_pages={32 if is_usr else 0} "
            f"cold_confirmed={confirmed if is_usr else 0} hot_confirmed=0 "
            f"resets=0 resyncs=0 empty_wakeups=0 unsettled=0 proto_err=0"
        ),
        (
            f"MGLRU_PAIR_READBACK mode={mode} data_ok=1 pressure_ok=1 "
            f"post_anon_resident=512 post_file_resident=512 post_resident=1 "
            f"readback_minflt={pgsteal} readback_majflt=0"
        ),
        (
            f"MGLRU_PAIR_VERDICT mode={mode} dir={direction} "
            f"zero_consumption={zero_cons} fallback_indeterminate={int(unknown)} native_fallback={fb} "
            f"native_fallback_pages={fb_pages} insufficient_pressure={insuff} "
            f"shortfall_pages={shortfall} comparable={comp} reasons={rstr}"
        ),
        "PAIR_EXIT 0",
    ]


def run_self_test() -> None:
    """Offline unit test verifying schema, leak rejection, and comparability logic."""
    n0 = parse_run_lines(_make_synthetic_lines("native", "cold0", kernel="7.0.14"), "nat0")
    u0 = parse_run_lines(_make_synthetic_lines("userspace", "cold0", kernel="7.0.14-upager"), "usr0")
    s0 = compare_pair(n0, u0)
    _check(s0["comparable"] == 1 and s0["reasons"] == "none", s0)

    n1 = parse_run_lines(_make_synthetic_lines("native", "cold1", kernel="7.0.14", digest=777), "nat1")
    u1 = parse_run_lines(_make_synthetic_lines("userspace", "cold1", kernel="7.0.14-upager", digest=777), "usr1")
    bi = compare_bidirectional(n0, u0, n1, u1)
    _check(bi["comparable"] == 1 and bi["reasons"] == "none", bi)

    # Zero consumption + native fallback detection -> comparable=0.
    u_zero = parse_run_lines(
        _make_synthetic_lines("userspace", "cold0", confirmed=0, pgsteal=128),
        "usr_zero",
    )
    _check(
        u_zero["verdict"]["zero_consumption"] == 1
        and u_zero["verdict"]["native_fallback"] == 1
        and u_zero["verdict"]["native_fallback_pages"] == 128
        and u_zero["verdict"]["comparable"] == 0,
        u_zero["verdict"],
    )
    s_incomp = compare_pair(n0, u_zero)
    _check(
        s_incomp["comparable"] == 0 and "userspace_zero_consumption" in s_incomp["reasons"],
        s_incomp,
    )

    # Binary mismatch -> comparable=0.
    u_diff_bin = parse_run_lines(
        _make_synthetic_lines("userspace", "cold0", exe_fnv64=111111111),
        "usr_diff_bin",
    )
    s_bin = compare_pair(n0, u_diff_bin)
    _check(s_bin["comparable"] == 0 and "binary_mismatch" in s_bin["reasons"], s_bin)

    # Wrong native kernel & insufficient pressure -> comparable=0.
    n_bad_k = parse_run_lines(
        _make_synthetic_lines("native", "cold0", kernel="6.12.0", pgsteal=32),
        "nat_bad_k",
    )
    _check(
        n_bad_k["verdict"]["comparable"] == 0
        and "native_kernel_not_7_0_14" in n_bad_k["verdict"]["reasons"]
        and "insufficient_pressure" in n_bad_k["verdict"]["reasons"],
        n_bad_k["verdict"],
    )

    # Realistic rstat lag. Only the settled count determines whether
    # the group accounted for the daemon's confirmations and evictions.
    caught_up = parse_run_lines(_make_synthetic_lines("userspace", immediate=96))
    _check(caught_up["verdict"] == u0["verdict"], caught_up["verdict"])
    extra = parse_run_lines(_make_synthetic_lines("userspace", confirmed=32, pgsteal=133))
    _check(extra["verdict"]["native_fallback_pages"] == 101 and
           extra["verdict"]["comparable"] == 1, extra["verdict"])
    for evicted, confirmed, reason in (
        (128, 96, "pgsteal_lt_evicted"),
        (96, 128, "pgsteal_lt_confirmed"),
        (128, 128, "pgsteal_lt_evicted,pgsteal_lt_confirmed"),
    ):
        lagging = _make_synthetic_lines("userspace", pgsteal=96, evicted=evicted, confirmed=confirmed)
        lag = parse_run_lines(lagging)
        vd = lag["verdict"]
        _check(vd["comparable"] == 0 and vd["fallback_indeterminate"] == 1
               and vd["native_fallback"] == vd["native_fallback_pages"] == -1
               and vd["reasons"] == reason + ",fallback_indeterminate", vd)
        pair = compare_pair(n0, lag)
        _check(pair["ops_ratio_u_vs_n"] is None and pair["active_ops_ratio_u_vs_n"] is None, pair)
    native_lag = parse_run_lines(_make_synthetic_lines("native", pgsteal=96, evicted=128))
    _check(native_lag["verdict"]["reasons"] == "pgsteal_lt_evicted" and
           native_lag["verdict"]["fallback_indeterminate"] == 0, native_lag["verdict"])

    def change(lines: List[str], old: str, new: str) -> List[str]:
        _check(sum(s.count(old) for s in lines) == 1, f"ambiguous test mutation: {old}")
        return [s.replace(old, new) for s in lines]

    def reject(lines: List[str], case: str) -> None:
        try:
            parse_run_lines(lines, case)
        except PairCheckError:
            return
        raise PairCheckError(f"accepted invalid log: {case}")

    good = _make_synthetic_lines("userspace")
    parse_run_lines(["guest boot", *good, "reboot: Power down"])
    reject(good[:-1], "no guest exit")
    reject(good + ["PAIR_EXIT 0"], "duplicate guest exit")
    reject(["PAIR_EXIT 1", *good], "forged successful exit")
    reject([*good[:-2], good[-1], good[-2]], "early guest exit")
    reject([*good[:-1], good[-2], good[-1]], "duplicate verdict")
    reject([good[1], good[0], *good[2:]], "wrong record order")
    reject([*good, "WARNING: kernel failure"], "warning after exit")
    for old, new in (
        ("PAIR_EXIT 0", "PAIR_EXIT 1"),
        ("PAIR_EXIT 0", "PAIR_EXIT 00"),
        ("PAIR_EXIT 0", "PAIR_EXIT 0 extra"),
        ("kernel=7.0.14", "kernel=0xffff888000001000"),
        ("settle_ms=2400", "settle_ms=2299"),
        ("settle_wait_us=2400010", "settle_wait_us=2399999"),
        ("pgsteal_direct=128", "pgsteal_direct=129"),
        ("pgscan=128", "pgscan=127"),
        ("ready_valid=1", "ready_valid=0"),
        ("proto_err=0", "proto_err=1"),
        ("armed_err=0", "armed_err=1"),
        ("dones_charge=4", "dones_charge=3"),
        ("dones_total=5", "dones_total=6"),
        ("isolated_pages=128", "isolated_pages=127"),
        ("recent_pages=0", "recent_pages=1"),
        ("rejected_pages=32", "rejected_pages=31"),
        ("hot_picks=0", "hot_picks=-1"),
        ("file_after=384", "file_after=385"),
        ("data_ok=1", "data_ok=0"),
        ("active_work_us=11600", "active_work_us=11601"),
        ("ops_per_sec=2245.61", "ops_per_sec=2245.62"),
        ("native_fallback_pages=0", "native_fallback_pages=1"),
        ("comparable=1", "comparable=0"),
    ):
        reject(change(good, old, new), new)
    for key in ("pgscan_imm", "pgsteal_imm", "pgscan_direct_imm", "pgsteal_direct_imm"):
        reject(change(good, key + "=128", key + "=129"), key + " regression")
    for key in ("settle_ms", "settle_wait_us", "pgscan_imm", "pgsteal_imm", "pgscan_direct_imm",
                "pgsteal_direct_imm", "ready_valid", "proto_err", "fallback_indeterminate"):
        reject([re.sub(rf" {key}=[^ ]+", "", s) for s in good], "missing " + key)
    for key in ("native_fallback", "native_fallback_pages", "fallback_indeterminate"):
        old = key + ("=1" if key == "fallback_indeterminate" else "=-1")
        reject(change(lagging, old, key + "=0"), "false certainty for " + key)
    reject(change(_make_synthetic_lines("native"), "ready_valid=0", "ready_valid=1"), "native daemon")

    for old, new in (("ready_timeout_ms=3000", "ready_timeout_ms=3001"),
                     ("settle_ms=2400", "settle_ms=2300"), ("seed=20261215", "seed=1")):
        mismatch = compare_pair(n0, parse_run_lines(change(good, old, new)))
        _check(mismatch["comparable"] == 0 and "config_mismatch" in mismatch["reasons"], mismatch)
    c1_changed = [
        parse_run_lines(change(_make_synthetic_lines(mode, "cold1"), "settle_ms=2400", "settle_ms=2300"))
        for mode in ("native", "userspace")
    ]
    cross = compare_bidirectional(n0, u0, *c1_changed)
    _check(cross["reasons"] == "cross_dir_config_mismatch", cross)
    try:
        compare_pair(n0, parse_run_lines(_make_synthetic_lines("userspace", digest=999)))
    except PairCheckError:
        pass
    else:
        raise PairCheckError("accepted a mismatched work digest")


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description="Validate mglru-pair-bench output and compare paired native vs userspace runs."
    )
    p.add_argument("logs", nargs="*", help="1 log (single check) or 2 logs (native + userspace pair)")
    p.add_argument("--single", metavar="LOG", help="Validate a single mglru-pair-bench log")
    p.add_argument("--native", metavar="LOG", help="Native mode log path for paired comparison")
    p.add_argument("--userspace", metavar="LOG", help="Userspace mode log path for paired comparison")
    p.add_argument(
        "--cold0",
        nargs=2,
        metavar=("LOG_A", "LOG_B"),
        help="Two logs (native and userspace) for cold0 direction",
    )
    p.add_argument(
        "--cold1",
        nargs=2,
        metavar=("LOG_A", "LOG_B"),
        help="Two logs (native and userspace) for cold1 direction",
    )
    p.add_argument(
        "--allow-incomparable",
        action="store_true",
        help="Return exit code 0 even when comparable=0 (still checks integrity and no leaks)",
    )
    p.add_argument("--json", metavar="OUT_JSON", help="Optional path to write structured JSON report")
    p.add_argument("--self-test", action="store_true", help="Run built-in offline validator self-test")
    return p


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    try:
        if args.self_test:
            run_self_test()
            print("PAIR_CHECK_SELFTEST status=ok")
            return 0

        report_obj: Dict[str, Any]
        overall_comparable: int

        if args.cold0 or args.cold1:
            if not (args.cold0 and args.cold1) or args.logs or args.single or args.native or args.userspace:
                parser.error("bidirectional mode requires both --cold0 A B and --cold1 C D without extra positional logs")
            r0a = parse_run_file(args.cold0[0])
            r0b = parse_run_file(args.cold0[1])
            r1a = parse_run_file(args.cold1[0])
            r1b = parse_run_file(args.cold1[1])
            for r in (r0a, r0b, r1a, r1b):
                print(format_single_summary(r))
            bi = compare_bidirectional(r0a, r0b, r1a, r1b)
            print(format_pair_summary(bi["cold0"]))
            print(format_pair_summary(bi["cold1"]))
            print(f"PAIR_CHECK_BIDIR comparable={bi['comparable']} reasons={bi['reasons']}")
            report_obj = {"type": "bidirectional", "result": bi}
            overall_comparable = bi["comparable"]
        elif args.single or len(args.logs) == 1:
            if args.native or args.userspace or (args.single and args.logs):
                parser.error("conflicting single-log arguments")
            log_path = args.single if args.single else args.logs[0]
            run = parse_run_file(log_path)
            print(format_single_summary(run))
            report_obj = {"type": "single", "run": run}
            overall_comparable = run["verdict"]["comparable"]
        elif (args.native and args.userspace) or len(args.logs) == 2:
            if (args.native or args.userspace) and args.logs:
                parser.error("do not mix --native/--userspace with positional logs")
            path_a = args.native if args.native else args.logs[0]
            path_b = args.userspace if args.userspace else args.logs[1]
            ra = parse_run_file(path_a)
            rb = parse_run_file(path_b)
            if args.native and ra["env"]["mode"] != "native":
                raise PairCheckError(f"--native log has mode={ra['env']['mode']}")
            if args.userspace and rb["env"]["mode"] != "userspace":
                raise PairCheckError(f"--userspace log has mode={rb['env']['mode']}")
            print(format_single_summary(ra))
            print(format_single_summary(rb))
            comp = compare_pair(ra, rb)
            print(format_pair_summary(comp))
            report_obj = {"type": "pair", "result": comp}
            overall_comparable = comp["comparable"]
        else:
            parser.print_usage(sys.stderr)
            return 2

        if args.json:
            Path(args.json).write_text(
                json.dumps(report_obj, indent=2, sort_keys=True) + "\n",
                encoding="utf-8",
            )

        if overall_comparable == 0 and not args.allow_incomparable:
            return 3
        return 0
    except PairCheckError as exc:
        print(f"PAIR_CHECK_ERROR msg={exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
