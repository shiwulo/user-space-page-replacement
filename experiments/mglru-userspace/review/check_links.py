import re

REQUIRED_KEYS = frozenset({
    "phase",
    "kind",
    "name",
    "cpu",
    "prog_id",
    "link_id",
    "run_cnt",
    "map_inv_sum",
    "skips",
    "non_legacy",
    "detached_enoent",
    "missed",
    "missed_checked",
    "actual_inv",
    "actual_skip",
})

TP_NAMES = frozenset({
    "reclaim_write_begin",
    "reclaim_write_end",
    "victim_req_submit",
    "victim_req_complete",
    "victim_reply_drop",
    "classic_userspace_isolate",
    "classic_scan_account",
    "native_semantic",
    "non_admin_bypass",
})

KP_NAMES = frozenset({
    "lru_gen_shrink_lruvec",
    "evict_folios",
    "try_to_inc_max_seq",
    "lru_gen_look_around",
    "lru_gen_migrate_mm",
    "mem_cgroup_css_offline",
    "uptime_proc_show",
})

EXPECTED_LINKS = frozenset(
    {("tp", name, cpu) for name in TP_NAMES for cpu in ("0", "1")}
    | {("kp", name, cpu) for name in KP_NAMES for cpu in ("0", "1")}
)

_UINT_RE = re.compile(r"[0-9]+")
_PAIR_RE = re.compile(r"([0-9]+),([0-9]+)")


def _parse_uint(value: str, field: str, ctx: str, *, positive: bool = False) -> int:
    if not isinstance(value, str) or not _UINT_RE.fullmatch(value):
        raise ValueError(f"{ctx}: invalid {field}={value!r}")
    num = int(value)
    if positive and num <= 0:
        raise ValueError(f"{ctx}: {field} must be > 0, got {num}")
    return num


def _parse_pair(value: str, field: str, ctx: str) -> tuple[int, int]:
    if not isinstance(value, str):
        raise ValueError(f"{ctx}: invalid {field}={value!r}")
    match = _PAIR_RE.fullmatch(value)
    if not match:
        raise ValueError(f"{ctx}: invalid {field}={value!r}")
    return int(match.group(1)), int(match.group(2))


def check_links(records: list[dict[str, str]]) -> dict[str, dict[str, int]]:
    if not isinstance(records, list):
        raise ValueError("records must be a list of dict[str, str]")

    seen_links: set[tuple[str, str, str]] = set()
    seen_prog_ids: set[int] = set()
    seen_link_ids: set[int] = set()
    summary = {
        "tp": {"rows": 0, "selected_total": 0, "selected_zero_rows": 0},
        "kp": {"rows": 0, "selected_total": 0, "selected_zero_rows": 0},
    }

    for idx, row in enumerate(records):
        ctx = f"row[{idx}]"
        if not isinstance(row, dict):
            raise ValueError(f"{ctx}: record must be a dict")
        if set(row.keys()) != REQUIRED_KEYS:
            missing = sorted(REQUIRED_KEYS - set(row.keys()))
            extra = sorted(set(row.keys()) - REQUIRED_KEYS)
            raise ValueError(f"{ctx}: key mismatch missing={missing} extra={extra}")
        if not all(isinstance(k, str) and isinstance(v, str) for k, v in row.items()):
            raise ValueError(f"{ctx}: all keys and values must be str")

        if row["phase"] != "1":
            raise ValueError(f"{ctx}: expected phase='1', got {row['phase']!r}")

        kind = row["kind"]
        name = row["name"]
        cpu = row["cpu"]
        ctx = f"row[{idx}]({kind}:{name}:cpu{cpu})"

        if kind not in summary:
            raise ValueError(f"{ctx}: invalid kind={kind!r}")
        expected_names = TP_NAMES if kind == "tp" else KP_NAMES
        if name not in expected_names:
            raise ValueError(f"{ctx}: unexpected {kind} name={name!r}")
        if cpu not in {"0", "1"}:
            raise ValueError(f"{ctx}: invalid cpu={cpu!r}")

        key = (kind, name, cpu)
        if key in seen_links:
            raise ValueError(f"{ctx}: duplicate link entry")
        seen_links.add(key)

        prog_id = _parse_uint(row["prog_id"], "prog_id", ctx, positive=True)
        link_id = _parse_uint(row["link_id"], "link_id", ctx, positive=True)
        if prog_id in seen_prog_ids:
            raise ValueError(f"{ctx}: duplicate prog_id={prog_id}")
        if link_id in seen_link_ids:
            raise ValueError(f"{ctx}: duplicate link_id={link_id}")
        seen_prog_ids.add(prog_id)
        seen_link_ids.add(link_id)

        if row["non_legacy"] != "1":
            raise ValueError(f"{ctx}: non_legacy must be '1', got {row['non_legacy']!r}")
        if row["detached_enoent"] != "1":
            raise ValueError(
                f"{ctx}: detached_enoent must be '1', got {row['detached_enoent']!r}"
            )

        if kind == "tp":
            if row["missed"] != "NA" or row["missed_checked"] != "NA":
                raise ValueError(
                    f"{ctx}: tp requires missed='NA' and missed_checked='NA', "
                    f"got missed={row['missed']!r} missed_checked={row['missed_checked']!r}"
                )
        else:
            if row["missed"] != "0" or row["missed_checked"] != "1":
                raise ValueError(
                    f"{ctx}: kp requires missed='0' and missed_checked='1', "
                    f"got missed={row['missed']!r} missed_checked={row['missed_checked']!r}"
                )

        run_cnt = _parse_uint(row["run_cnt"], "run_cnt", ctx)
        map_inv_sum = _parse_uint(row["map_inv_sum"], "map_inv_sum", ctx)
        skips = _parse_uint(row["skips"], "skips", ctx)
        actual_inv = _parse_pair(row["actual_inv"], "actual_inv", ctx)
        actual_skip = _parse_pair(row["actual_skip"], "actual_skip", ctx)

        sel = int(cpu)
        other = 1 - sel
        if map_inv_sum != actual_inv[0] + actual_inv[1]:
            raise ValueError(
                f"{ctx}: map_inv_sum={map_inv_sum} != sum(actual_inv)={sum(actual_inv)}"
            )
        if run_cnt != map_inv_sum:
            raise ValueError(f"{ctx}: run_cnt={run_cnt} != map_inv_sum={map_inv_sum}")
        if skips != actual_skip[0] + actual_skip[1]:
            raise ValueError(
                f"{ctx}: skips={skips} != sum(actual_skip)={sum(actual_skip)}"
            )
        if actual_skip[sel] != 0:
            raise ValueError(
                f"{ctx}: selected cpu {sel} must not skip, got {actual_skip[sel]}"
            )
        if actual_skip[other] != actual_inv[other]:
            raise ValueError(
                f"{ctx}: non-selected cpu {other} must skip all invocations "
                f"(actual_skip={actual_skip[other]} != actual_inv={actual_inv[other]})"
            )

        selected = actual_inv[sel]
        bucket = summary[kind]
        bucket["rows"] += 1
        bucket["selected_total"] += selected
        if selected == 0:
            bucket["selected_zero_rows"] += 1

    if seen_links != EXPECTED_LINKS or len(records) != 32:
        missing = sorted(EXPECTED_LINKS - seen_links)
        raise ValueError(
            f"expected 32 unique links (18 tp + 14 kp), got {len(records)}; missing={missing}"
        )

    return summary


def audit(lines):
    from check_diagnostic import rows, one, require
    boot = one(rows(lines, 'PACK4_BOOT'), 'boot')
    begin = one(rows(lines, 'PACK4_BEGIN'), 'begin')
    end = one(rows(lines, 'PACK4_END'), 'end')
    require(boot['boot_id'] == begin['boot_id'] == end['boot_id'] and
            boot['online'] == '0-1' and begin['phase'] == end['phase'] == 'a1',
            'mismatched boot or phase')
    health = one(rows(lines, 'PACK4_HEALTH'), 'health')
    require(health['phase'] == '1' and health['attached_tp'] == '18' and
            health['attached_kp'] == '14' and all(health[k] == '0' for k in
            ('rb_drops', 'abi_mismatch', 'unknown_enum', 'inst_uninit')), 'health')
    return dict(counts=check_links(rows(lines, 'PACK4_LINK')),
                phase_rc=int(end['rc']), formal_acceptance=False)


if __name__ == '__main__':
    import json
    import sys
    from pathlib import Path
    print(json.dumps(audit(Path(sys.argv[1]).read_text().splitlines()), indent=2))
