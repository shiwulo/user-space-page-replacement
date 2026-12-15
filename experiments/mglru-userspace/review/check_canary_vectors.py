"""Replay one two-CPU canary diagnostic. No inference of formal acceptance."""
import json
from pathlib import Path
import re
import sys

STATE = "O1_STATE 0-1 0-1 0-1 1"
MODES = ("idle", "load", "early")
LINK = "tp cpu slot prog link run inv skip inv0 inv1 skip0 skip1 checked missed gone_errno"


def require(condition, why):
    if not condition:
        raise ValueError(why)


def parse(line, tag, keys):
    parts = line.split()
    require(len(parts) == len(keys.split()) + 1 and parts[0] == tag, tag)
    values = {}
    for key, item in zip(keys.split(), parts[1:]):
        name, _, value = item.partition("=")
        require(name == key and re.fullmatch(r"0|[1-9][0-9]{0,19}", value)
                and int(value) < 2**64, item)
        values[key] = int(value)
    return values


def unique(pairs):
    obj = dict(pairs)
    require(len(obj) == len(pairs), "duplicate key")
    return obj


def workload(take, cpu):
    p = parse(take(), "A1_PROVENANCE",
              "cpu global_pgsteal_anon_delta global_pgsteal_file_delta cgroup_pgsteal_delta")
    r = parse(take(), "A1_FIXTURE", "cpu dirty_pages target_pages write_errno swapped "
              "pgsteal_anon_delta pgscan_kswapd_delta oom_kill_delta data_ok")
    require(p["cpu"] == r["cpu"] == cpu and r["data_ok"] == 1 and
            not (p["global_pgsteal_file_delta"] or r["write_errno"] or
                 r["pgscan_kswapd_delta"] or r["oom_kill_delta"]), "workload state")
    require(r["target_pages"] == 1024 and r["dirty_pages"] == 4096 and
            1024 <= p["global_pgsteal_anon_delta"] == p["cgroup_pgsteal_delta"] ==
            r["pgsteal_anon_delta"] <= r["swapped"] <= 4096, "workload attribution")
    return r["pgsteal_anon_delta"]


def instance(row, slot, cpu, vector, ids):
    require((row["slot"], row["cpu"], row["tp"]) == (slot, cpu, int(slot != 11)), "identity")
    for key in ("prog", "link"):
        require(0 < row[key] < 2**32 and row[key] not in ids[key], key)
        ids[key].add(row[key])
    require(row["gone_errno"] == 2 and not row["missed"] and
            row["checked"] == int(slot == 11), "detach or missed")
    require([row["inv0"], row["inv1"]] == vector and
            row["run"] == row["inv"] == sum(vector), "invocation vector")
    require(row[f"skip{cpu}"] == 0 and row[f"skip{1-cpu}"] ==
            row["skip"] == vector[1-cpu], "skip vector")
    return row["skip"]


def segment(take, mode, ids, full):
    label = "canary-neg-test" + ("" if full else "-kprobe-only")
    require(take() == "O1_BEGIN " + label, "begin")
    early = full and mode == "early"
    if early:
        close = parse(take(), "O1_EARLY", "slot cpu link gone_errno")
        require((close["slot"], close["cpu"], close["gone_errno"]) == (23, 1, 2), "early")
    loaded = full and mode != "idle"
    stolen = [workload(take, cpu) for cpu in (0, 1)] if loaded else [0, 0]
    native = [0, 0]
    slots = list(range(16, 25)) + [11] if full else [11]
    skipped = 0
    for slot in slots:
        for cpu in (0, 1):
            row = parse(take(), "O1_LINK", LINK)
            vector = [0, 0]
            if slot == 11:
                vector = [8, 8] if cpu else [16, 16]
            elif slot == 23:
                if not cpu:
                    native = [row["inv0"], row["inv1"]]
                    # Fixture-specific observation, not a general events-per-page contract.
                    require(native == [4 * n for n in stolen], "native calibration")
                if early and cpu:
                    require(row["link"] == close["link"], "early identity")
                else:
                    vector = native
            skipped += instance(row, slot, cpu, vector, ids)
    for slot in range(8):
        require(parse(take(), "O1_HEALTH", "slot cpu0 cpu1") ==
                dict(slot=slot, cpu0=0, cpu1=0), "health")
    received = [native[0], 0 if early else native[1]]
    if loaded:
        for slot in slots:
            a, b = received if slot == 23 else (0, 0)
            require(parse(take(), "O1_RING", "slot cpu0 cpu1") ==
                    dict(slot=slot, cpu0=a, cpu1=b), "ring")
    summary = json.loads(take(), object_pairs_hook=unique)
    expected = dict(mode="canary-neg-test", attached_tp=18 if full else 0, attached_kp=2,
                    pos_hits=[8, 8], neg_cpu1_detach_deltas=[8, 0], wrong_cpu_skips=skipped,
                    kprobe_link_missed=0, kprobe_missed_checked=True, links_enoent_clean=True,
                    run_cnt_conserved=True, result="PASS")
    require(json.dumps(summary, sort_keys=True) == json.dumps(expected, sort_keys=True), "summary")
    require(take() == f"O1_END {label} 0" and take() == STATE, "end")
    return dict(stolen=stolen, native_inv=native, received=received if loaded else None, skips=skipped)


def audit(text, mode):
    require(mode in MODES and not re.search(r"BUG:|WARNING:|Oops:|Kernel panic|KASAN:|UBSAN:|\[INFRA", text),
            "mode or kernel")
    rows = text.splitlines()
    markers = [i for i, line in enumerate(rows) if line.startswith("O1_")]
    require(markers and rows[markers[-1]] == "O1_DONE", "incomplete")
    records = iter(rows[markers[0]:markers[-1]+1])

    def take():
        return next(records, "")

    boot = take()
    require(re.fullmatch(r"O1_BOOT [0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}", boot), "boot")
    require(take() == STATE and take() == "O1_BEGIN audit" and take() == "env_memfd_create=OK", "state")
    symbols = set()
    for i in range(1, 12):
        m = re.fullmatch(r"probe_id= *([0-9]+) sym=(\w+) +observable=(YES|UNOBSERVABLE)", take())
        require(m and int(m[1]) == i and m[2] not in symbols and
                (m[3] == "UNOBSERVABLE") == (i in (1, 3, 7, 8)), "audit")
        symbols.add(m[2])
    require(take() == "O1_END audit 2" and take() == STATE, "audit result")
    ids = dict(prog=set(), link=set())
    result = segment(take, mode, ids, True)
    segment(take, mode, ids, False)
    require(take() == "O1_DONE" and next(records, None) is None, "trailing records")
    return result


if __name__ == "__main__":
    print(json.dumps(audit(Path(sys.argv[2]).read_text(), sys.argv[1])))
