"""Offline fixture triage only. No runtime or B acceptance."""
import argparse
import json
from collections import Counter

# Positive workload markers required independently in A1, B and A2.
TRIGGERS = {
    "F-ROOT": ("root_direct", "direct_progress"),
    "F1": ("memcg_begin", "admin_write"),
    "F1m": ("memcg_begin", "small_write", "readback_ok"),
    "F-RMAP": ("rmap_scan", "partial_access"),
    "F-SHADOW": ("shadow", "swap_pte", "refault_read", "readback_ok"),
    "F-DEBUGFS": ("age_command", "evict_command", "age_valid", "evict_valid"),
    "F4-MAX": ("max_events", "direct_reclaimed", "readback_ok"),
    "F4-KSWAPD": ("unlimited_max_high", "pressure", "kswapd_scan", "kswapd_reclaimed"),
    "F-LIFECYCLE": ("mm_migrate", "css_offline"),
}
# Names denote context-filtered observations, never shared caller counts.
PROBES = {
    "F-ROOT": ("native_1",),
    "F1": ("entry_2", "native_2", "entry_4", "native_4"),
    "F1m": ("entry_2", "native_2"),
    "F-RMAP": ("entry_6", "enter_6", "effect_6"),
    "F-SHADOW": ("native_7", "native_8"),
    "F-DEBUGFS": ("entry_5", "enter_5", "effect_5", "entry_4", "native_4"),
    "F4-MAX": (),
    "F4-KSWAPD": ("native_3",),
    "F-LIFECYCLE": ("entry_9", "effect_9", "entry_10", "effect_10"),
}
ZERO_ALL = {
    "F-ROOT": ("kswapd_scan",),
    "F1": ("kswapd_scan",),
    "F4-MAX": ("admin_write", "oom"),
    "F4-KSWAPD": ("admin_write", "oom"),
}
BYPASS = {"F-ROOT": "direct_bypass", "F4-MAX": "max_bypass",
          "F4-KSWAPD": "kswapd_bypass"}
IDENTITY = ("build", "boot", "cpus", "tools", "tracefs", "workload")
PHASES = ("A1", "B", "A2")


def background(m):
    """Classify one observed pressure window independently of its controls."""
    direct = (m.get("global_direct"), m.get("memcg_direct"))
    cap = m.get("capped")
    flags = {"capped": cap, "triggered": m.get("triggered")}
    if any(x is not None and x > 0 for x in direct):
        kind = "mixed"
    elif None in (*direct, cap, m.get("triggered"), m.get("kswapd_scan")):
        kind = "unknown"
    elif cap:
        kind = "capped"
    elif not m["triggered"] or not m["kswapd_scan"]:
        kind = "untriggered"
    else:
        kind = "pure"
    return dict(flags, kind=kind)


def validate(row):
    if not isinstance(row, dict) or row.get("phase") not in PHASES:
        raise ValueError("invalid phase")
    m = row.get("metrics")
    if not isinstance(m, dict):
        raise ValueError("expected metrics object")
    for k, n in m.items():
        if n is None:
            continue
        if type(n) is not int or n < 0:
            raise ValueError(f"invalid count: {k}")
        if k in ("triggered", "capped", "observable", "host_affected", "readback_ok",
                 "unlimited_max_high", "age_valid", "evict_valid", "same_page") and n > 1:
            raise ValueError(f"invalid flag: {k}")


def triage(name, rows, aging):
    gaps, conflicts, review, windows = [], [], [], []
    if [r["phase"] for r in rows] != list(PHASES):
        gaps.append("need ordered A1 B A2")
    for field in IDENTITY:
        value = rows[0].get(field)
        if (not isinstance(value, str) or not value.strip() or
                any(r.get(field) != value for r in rows)):
            gaps.append("unknown or mismatched " + field)
    if any(r.get("probe_table") != "M1-probes-v1.0" for r in rows):
        gaps.append("missing or incompatible native semantic IDs")
    probes = PROBES[name]
    if aging:
        probes += ("entry_5", "enter_5", "effect_5")
    for row in rows:
        m, phase = row["metrics"], row["phase"]
        if m.get("oom") or m.get("host_affected") or m.get("readback_ok") == 0:
            gaps.append(f"{phase}: stop and preserve evidence")
        positive = ["triggered", "observable", *TRIGGERS[name]]
        zero = list(ZERO_ALL.get(name, ()))
        observe = []
        if name == "F4-KSWAPD":
            win = background(m)
            windows.append(dict(win, window=row["window"], phase=phase))
            if win["kind"] != "pure":
                gaps.append(f"{phase}: {win['kind']}")
            observe.append("background_1")
        if phase != "B":
            positive.extend(probes)
        else:
            if name in ("F4-KSWAPD", "F-LIFECYCLE"):
                observe.extend(probes)
                review.append("background contrast" if name == "F4-KSWAPD"
                              else "RETAIN_GUARD")
            else:
                zero.extend(probes)
            if name in BYPASS:
                positive.append(BYPASS[name])
                zero.extend(("rpc_submit", "wait_ns"))
            if name == "F-LIFECYCLE":
                zero.append("wait_ns")
            if name == "F1m":
                positive.append("same_page")
        for k in positive:
            if not m.get(k):
                gaps.append(f"{phase}: need positive {k}")
        for k in zero + observe:
            if m.get(k) is None:
                gaps.append(f"{phase}: unknown {k}")
            elif k in zero and m[k]:
                conflicts.append(f"{phase}: expected zero {k}")
    status = ("INCONCLUSIVE" if gaps else "ZERO_CONFLICT" if conflicts
              else "REVIEW" if review else "CONTROLS_PRESENT")
    return dict(status=status, gaps=gaps, conflicts=conflicts, review=review,
                background=windows)


def check(groups):
    if not isinstance(groups, list) or not groups:
        raise ValueError("expected nonempty group array")
    seen, results, counts = set(), [], Counter()
    for group in groups:
        if not isinstance(group, dict) or group.get("fixture") not in tuple(TRIGGERS):
            raise ValueError("invalid fixture")
        name, rows = group["fixture"], group.get("rows")
        aging = group.get("aging", False)
        if type(aging) is not bool or (aging and name != "F1"):
            raise ValueError("aging applies only to F1")
        if not isinstance(rows, list) or not rows:
            raise ValueError("expected nonempty rows")
        phases = set()
        for row in rows:
            validate(row)
            key = row.get("window")
            if not isinstance(key, str) or not key.strip() or key in seen:
                raise ValueError("missing or duplicate window")
            if row["phase"] in phases:
                raise ValueError("duplicate phase")
            seen.add(key)
            phases.add(row["phase"])
        report = triage(name, rows, aging)
        results.append(dict(report, fixture=name, windows=[r["window"] for r in rows]))
        counts.update(w["kind"] for w in report["background"])
    return dict(scope="offline F0 only", groups=results,
                background_total=sum(counts.values()), background_counts=dict(counts),
                absent=sorted(set(TRIGGERS) - {r["fixture"] for r in results}))


def unique(pairs):
    obj = dict(pairs)
    if len(obj) != len(pairs):
        raise ValueError("duplicate JSON key")
    return obj


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file", type=argparse.FileType("r", encoding="utf-8"))
    args = parser.parse_args()
    try:
        print(json.dumps(check(json.load(args.file, object_pairs_hook=unique)), indent=2))
    except ValueError as exc:
        parser.error(str(exc))
