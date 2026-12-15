"""Negative control for a file-only allocation exceeding the live file cap."""
import re

from check_bg_stop import NAMES, keys
from check_proactive import CG
from check_quota_daemon import age_budget
from check_repeat import check, fields
from check_scope import STATE

ROW = ("gen idx before_anon before_file cap_anon cap_file priority assigned_anon assigned_file "
       "taken_anon taken_file isolated_anon isolated_file reclaimed_anon reclaimed_file pageout")
STOP = ("gen reason accepted priority age_mask " + keys("before") + " cap_anon cap_file " +
        keys("want") + " " + keys("left"))
READ = ("phase side present resident pgfault pgmajfault workingset_refault_anon "
        "workingset_refault_file pswpin pgscan_direct")


def tagged(lines, prefix):
    return [line for line in lines if line.startswith(prefix)]


def one(lines, prefix):
    records = tagged(lines, prefix)
    check(len(records) == 1, (prefix, len(records)))
    return records[0]


def file_hash():
    h = 0xcbf29ce484222325
    for b in range(513):
        for byte in (b << 16).to_bytes(4, "little"):
            h = ((h ^ byte) * 0x100000001b3) & (2**64 - 1)
    return f"{h:016x}"


def refusal(log, hot):
    check(tagged(log, "QD_CAP ") == ["QD_CAP gen=4 file_only=1"], "file control")
    check(" hash=" + file_hash() + " " in one(log, "QD_STAGED gen=4 "), "file table")
    check(re.fullmatch(r"QD_STOP staged=4 retired=4 retries=\d+", one(log, "QD_STOP ")), "retirement")
    stops = [fields(s, STOP) for s in tagged(log, "QD_BG_STOP ")]
    check([r["gen"] for r in stops] == [1, 2, 3, 4] and
          all(sum(r.values()) == r["gen"] for r in stops[:3]), "idle refusal")
    r = stops[-1]
    b = r["before_anon"] + r["before_file"]
    check(r["reason"] == 9 and r["age_mask"] == 3 and 0 < r["cap_file"] < b <= 512 and
          r["cap_anon"] and r["want_file"] == b and not r["want_anon"] and r["priority"] <= 12, r)
    for name, boost in (("active", not hot), ("active_anon", hot)):
        n = r["before_" + name]
        check(n <= 512 and r["want_" + name] == age_budget("boost" if boost else "tail-half", n), r)
    n = r["accepted"]
    check(0 < n <= 128 and re.fullmatch(rf"QD_RETIRE gen=4 reason=pri waits=\d+ count={n} overflow=0",
                                      one(log, "QD_RETIRE gen=4 ")), r)
    rows = [fields(line, ROW) for line in tagged(log, "QD_ROW gen=4 ")]
    check([row["idx"] for row in rows] == list(range(n)), "accepted rows")
    for row in rows:
        check(row["assigned_anon"] == row["taken_anon"] == row["isolated_anon"] ==
              row["reclaimed_anon"] == row["pageout"] == 0 and
              row["before_anon"] + row["before_file"] == row["assigned_file"] ==
              row["taken_file"] == row["isolated_file"] == row["reclaimed_file"] <= row["cap_file"], row)
    totals = {}
    for name in NAMES:
        line = one(log, f"QD_CLASS gen=4 name={name} ").replace(f" name={name} ", " ")
        c = fields(line, "gen selected taken queued dropped isolated reclaimed direct kswapd fallback")
        check(c["selected"] == 1536 == c["queued"] + c["taken"] and
              c["taken"] == c["isolated"] == c["direct"] and c["queued"] == r["left_" + name] and
              c["kswapd"] == c["fallback"] == c["dropped"] == 0, c)
        totals[name] = c["taken"]
    check(totals["anon"] == 0 and totals["file"] == sum(x["taken_file"] for x in rows) > 0, totals)
    check(one(log, "QD_EXHAUST gen=4 ") ==
          "QD_EXHAUST gen=4 passes=0 tails=0 anon=0 file=0 active=0 active_anon=0", "lock miss")
    return fields(one(log, "QD_LANE gen=4 "), "gen slot")["slot"], totals["file"], r


def verify_cap(lines, suite):
    check(tagged(lines, "START ") == ["START " + suite] and tagged(lines, "END ") == [f"END {suite} 0"]
          and tagged(lines, "BATCH_COMPLETE ") == ["BATCH_COMPLETE failed=0"], suite)
    check(tagged(lines, "MIX_SCOPE_LOG ") == [f"MIX_SCOPE_LOG side={i}" for i in range(2)], "log order")
    from check_concurrent import overlap
    records = iter(line for line in lines if line.startswith(("MIX_PAR_GATE ", "MIX_ALLOC ", "MIX_PAR_CHARGE ")))
    def take(prefix):
        line = next(records, "")
        check(line.startswith(prefix), prefix)
        return line
    writers = []
    states = [fields(one(lines, f"MIX_SCOPE_STATE point=1 side={side} "), "point side " + STATE)
              for side in range(2)]
    overlap(take, writers, True, 896, True, [s["swap"] for s in states])
    check(next(records, None) is None, "extra writer")
    slots = []
    for side in range(2):
        live = fields(one(lines, f"MIX_DURING side={side} "), "side passes anon file first_ns last_ns")
        check(live["passes"] and live["anon"] == live["file"] == 192 and
              writers[side]["start_ns"] <= live["first_ns"] < live["last_ns"] <= writers[side]["end_ns"], live)
        start = lines.index(f"MIX_SCOPE_LOG side={side}")
        end = lines.index(f"MIX_SCOPE_LOG side=1") if not side else len(lines)
        slot, selected, stop = refusal(lines[start:end], side == int(suite[-1]))
        slots.append(slot)
        base = fields(one(lines, f"MIX_SCOPE_CG point=0 side={side} "), "point side " + CG)
        check(base["pgscan"] == base["pgsteal"] == base["pgscan_direct"] == base["pgsteal_direct"] == 0, base)
        c = fields(one(lines, f"MIX_SCOPE_CG point=1 side={side} "), "point side " + CG)
        state = states[side]
        alloc = fields(one(lines, f"MIX_ALLOC side={side} "), "side anon cached bytes verified")
        check(alloc["cached"] == state["cached"] <= state["swap"] == state["swapped"] * 4096, state)
        check(c["max"] > 0 and c["pgscan"] == c["pgscan_direct"] >= c["pgsteal"] ==
              c["pgsteal_direct"] > selected and not any(c[k] for k in
              ("oom", "oom_kill", "pgscan_proactive", "pgscan_kswapd", "pgsteal_proactive", "pgsteal_kswapd")), c)
        before, after = [fields(one(lines, f"MIX_RESTORE phase={phase} side={side} "), READ)
                         for phase in (0, 3)]
        check(state["present"] + state["swapped"] == 8192 and state["resident"] < 8192, state)
        check(before["present"] == state["present"] and before["resident"] == state["resident"] and
              after["present"] == after["resident"] == 8192 and
              before["pgscan_direct"] == after["pgscan_direct"] == c["pgscan_direct"], after)
        check(after["pgfault"] - before["pgfault"] == state["swapped"] + 8192 - state["resident"], after)
        first, last = [fields(one(lines, f"MIX_TASK phase={phase} side={side} "), "phase side minor major")
                       for phase in (0, 3)]
        major = last["major"] - first["major"]
        check(major == after["pgmajfault"] - before["pgmajfault"] >= 8192 - state["resident"] and
              last["minor"] - first["minor"] + major == after["pgfault"] - before["pgfault"], last)
        print(suite, side, "negative control file cap", stop["want_file"], ">", stop["cap_file"],
              "outside ticket scans", c["pgscan_direct"] - selected)
    check(sorted(slots) == [0, 1], slots)
    check(tagged(lines, "MIX_SCOPE_READ ") == [f"MIX_SCOPE_READ side={i} data_ok=1" for i in range(2)], "readback")
