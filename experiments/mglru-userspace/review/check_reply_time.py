"""Single-send diagnostic. Bound the write from userspace without inferring a receive instant."""
from pathlib import Path
import re
import sys

from check_r0 import BOUND, NOMINAL, numbers, require, trace, write

MODES = ("fast", "late", "split")


def classify(submit, reply, terminal, drop, delay):
    r = reply
    require(set(r) == set("write_id req_id epoch slots slot delay_us seen start end errno".split()),
            "reply fields")
    for k, other in (("write_id", "write_id"), ("req_id", "req_id"),
                     ("epoch", "slot_epoch"), ("slots", "nr_slots")):
        require(r[k] == submit[other], k)
    deadline = submit["budget_deadline_ns"]
    full = submit["round_deadline_ns"]
    require(0 <= r["slot"] < r["slots"] and r["delay_us"] == delay and
            full - NOMINAL <= r["seen"] <= r["start"] - delay * 1000 and
            r["start"] <= r["end"], "reply interval")
    if delay in (0, 12000):
        require(r["end"] < deadline and not r["errno"] and not drop and
                terminal == (1, r["slot"], r["slots"]), "immediate acceptance")
        return deadline - r["end"]
    require(r["errno"] == 116 and r["start"] >= deadline and
            terminal == (7, -1, r["slots"]) and drop and drop["drop_reason"] == 1 and
            drop["slot"] == r["slot"] and drop["req_id"] == drop["rx_req_id"] == r["req_id"] and
            drop["slot_epoch"] == drop["rx_epoch"] == r["epoch"], "late disposition")
    if delay == 18000:
        require(r["end"] < full, "cannot distinguish cumulative and round deadlines")
    else:
        require(delay == 32000 and full == deadline, "first round")
    return r["start"] - deadline


def inspect(data):
    lines = data.decode().splitlines()
    require(not any(re.search(r"WARNING:|BUG:|Oops:|Kernel panic", l) for l in lines), "kernel")
    marks = [l for l in lines if l.startswith("R0_")]
    require(marks and re.fullmatch(r"R0_BOOT 7\.0\.14-upager-m1-schema\+ [0-9a-f-]{36} 0-1 0x0000", marks[0]),
            "boot")
    require(marks[1:] == [s for m in MODES for s in
            (f"R0_START {m}", "R0_CPU 0", "R0_CPU 1", "R0_TRACE", f"R0_END {m} 0")] + ["R0_DONE"], "modes")
    result = {}
    peak = last_write = last_req = last_epoch = count = 0
    for mode in MODES:
        part = lines[lines.index(f"R0_START {mode}")+1:lines.index(f"R0_END {mode} 0")]
        events = trace(part, timestamps=True)
        wid = events[0][1]["write_id"]
        require(wid > last_write and all(e["write_id"] == wid for _, e in events), "single write")
        last_write = wid
        drops = [e for k, e in events if k == "victim_reply_drop"]
        req = [e for k, e in events if k == "victim_req_submit"]
        replies = [numbers(l.removeprefix("E1_REPLY ")) for l in part if l.startswith("E1_REPLY ")]
        n = len(req)
        count += n
        late = int(mode != "fast")
        require(n > 0 and len(replies) == n and len(drops) == late, "one send per request")
        delays = {"fast": [0]*n, "late": [32000], "split": [12000, 18000]}[mode]
        require(len(delays) == n, mode)
        if late:
            require(events.index(("victim_reply_drop", drops[0])) >
                    max(i for i, (k, _) in enumerate(events) if k == "victim_req_complete"), "drop order")
        # The single delayed write can return after reclaim_write_end.
        stats, done, _ = write([(k, e) for k, e in events if k != "victim_reply_drop"], wid)
        margins = []
        for i, (q, r) in enumerate(zip(req, replies)):
            key = q["req_id"], q["slot_epoch"]
            require(key[0] > last_req and key[1] > last_epoch, "request order")
            last_req, last_epoch = key
            margins.append(classify(q, r, done[key], drops[0] if late and i == n-1 else None, delays[i]))

        def row(tag):
            prefix = f"{tag} mode={mode} "
            line, = [l for l in part if l.startswith(tag+" ")]
            require(line.startswith(prefix), tag)
            return numbers(line[len(prefix):])

        v = row("VERIFY")
        ns = stats["wait_ns"]
        peak = max(ns, peak)
        require(peak <= BOUND and row("WAIT") == dict(writes=1, calls=n, wait_ns=ns,
                cumulative_max_ns=peak, breaches=0), "wait")
        require(row("LEDGER") == dict(submitted=n, terminal=n, received=n, consumed=n-late,
                late=late, dup=0, wrong_epoch=0, wrong_req=0, malformed=0, invalid_slot=0,
                budget=late, gone=0, signal=0), "ledger")
        require(v["data_ok"] == 1 and v["swapped"] > 0 and v["offers"] == n and
                v["honored"] == n-late and v["invalid"] == late and v["reclaimed"] == stats["chosen"]
                and (not late or v["fallback"] > 0), "readback")
        result[mode] = dict(requests=n, wait_ns=ns, margin_ns=min(margins) if not late else margins[-1],
                            chosen=stats["chosen"])
    require(count == sum(l.startswith("E1_REPLY") for l in lines), "extra reply")
    return result


if __name__ == "__main__":
    for arg in sys.argv[1:]:
        print(inspect(Path(arg).read_bytes()))
