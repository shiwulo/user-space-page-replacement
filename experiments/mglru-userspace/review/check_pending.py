"""Replay pending identity controls on the G78 diagnostic guest."""
from collections import Counter
import re
import sys
from pathlib import Path

from check_r0 import BOUND, TAGS, numbers, require, trace, write

CASES = ("ok", "bad", "off", "ok-epoch", "bad-epoch")


def wrong(x):
    return x - 1 if x > 1 else 2**63 - 1


def pair_records(events, pairs, field, bad):
    """Bind untrusted replies only by strict pending order and received fields."""
    pending = rejected = None
    clean = []
    count = 0
    for tag, e in events:
        if tag == "victim_req_submit":
            require(pending is None and count < len(pairs), "unexpected request")
            pending = e
        if tag == "victim_reply_drop":
            require(pending and not rejected and field in ("req", "epoch"), "drop order")
            w, q, t = (pending[k] for k in ("write_id", "req_id", "slot_epoch"))
            req = field == "req"
            expected = dict(abi_version=1, ctx_class=int(not req), write_id=0 if req else w,
                            req_id=0 if req else q, slot_epoch=0 if req else t,
                            rx_req_id=wrong(q) if req else q, rx_epoch=t if req else wrong(t),
                            slot=0, drop_reason=4 if req else 3)
            require(e == expected, "drop identity")
            rejected = e
            continue
        if tag in ("classic_userspace_isolate", "victim_req_complete"):
            require(pending and rejected, "missing rejection")
        if tag == "victim_req_complete":
            n = pending["nr_slots"]
            slot = e["selected_slot"]
            require(e["terminal"] in ((2,) if bad else (1, 3)) and
                    (slot == n if bad else 0 <= slot < n), "terminal")
            require(pairs[count] == dict(write=pending["write_id"], req=pending["req_id"],
                    epoch=pending["slot_epoch"], n=n, wrong_req=rejected["rx_req_id"],
                    wrong_epoch=rejected["rx_epoch"], wrong_slot=0, first_errno=116,
                    same=1, slot=slot, second_errno=22 if bad else 0), "daemon pair")
            pending = rejected = None
            count += 1
        clean.append((tag, e))
    require(count == len(pairs) and not pending and not rejected, "unpaired")
    return clean


def inspect(data, *, timestamps=False):
    lines = data.decode().splitlines()
    require(not any(re.search(r"WARNING:|BUG:|Oops:|Kernel panic", l) for l in lines), "kernel")
    markers = [l for l in lines if l.startswith("R0_")]
    require(markers and re.fullmatch(r"R0_BOOT 7\.0\.14-upager-m1-schema\+ [0-9a-f-]{36} 0-1 0x0000",
                                     markers[0]), "boot")
    require(markers[1:] == [l for m in CASES for l in
            (f"R0_START {m}", "R0_CPU 0", "R0_CPU 1", "R0_TRACE", f"R0_END {m} 0")] + ["R0_DONE"], "cases")
    peak = last = req = epoch = 0
    totals = Counter()
    for case in CASES:
        mode = case.partition("-")[0]
        field = "none" if mode == "off" else "epoch" if "-" in case else "req"
        part = lines[lines.index(f"R0_START {case}")+1:lines.index(f"R0_END {case} 0")]

        def rows(tag):
            prefix = f"{tag} mode={mode} " + (f"field={field} " if tag == "PENDING" else "")
            found = [l for l in part if l.startswith(tag+" ")]
            require(all(l.startswith(prefix) for l in found), tag)
            return [numbers(l[len(prefix):]) for l in found]

        (wait,), (ledger,), (v,), (pending,) = (rows(t) for t in ("WAIT", "LEDGER", "VERIFY", "PENDING"))
        pairs = rows("PAIR")
        events = pair_records(trace(part, pending_controls=True, timestamps=timestamps), pairs, field, mode == "bad")
        ids = [e["write_id"] for k, e in events if k == TAGS[0]]
        require(1 <= len(ids) <= 4 and ids == list(range(last+1, last+len(ids)+1)), case)
        last = ids[-1]
        require(rows("TRIGGER") == [dict(index=i, rc=19, errno=0) for i in range(len(ids))], case)
        require([e["write_id"] for _, e in events] == sorted(e["write_id"] for _, e in events)
                and all(e["write_id"] in ids for _, e in events), case)
        chosen = elapsed = 0
        terms = Counter()
        for wid in ids:
            group = [(k, e) for k, e in events if e["write_id"] == wid]
            item, done, drops = write(group, wid, allow_stale=True)
            require(not drops and group[0][1]["target_pages"] == 32, case)
            require((not done and group[-1][1]["skip_no_daemon"]) if mode == "off" else done, case)
            for (q, t), (term, slot, n) in done.items():
                require(q > req and t > epoch, "request reuse")
                req, epoch = q, t
                terms[term] += 1
            peak = max(peak, item["wait_ns"])
            elapsed += item["wait_ns"]
            chosen += item["chosen"]
        n = len(pairs)
        require(peak <= BOUND and wait == dict(writes=len(ids) if n else 0, calls=n, wait_ns=elapsed,
                cumulative_max_ns=peak, breaches=0), case)
        require(ledger == dict(submitted=n, terminal=n, received=2*n, consumed=n, late=0, dup=0,
                wrong_epoch=n if field == "epoch" else 0, wrong_req=n if field == "req" else 0,
                malformed=0, invalid_slot=terms[2], budget=0, gone=0, signal=0), case)
        require(pending == dict(count=n, daemon_status=0, stop_ok=1, matched=terms[1],
                stale=terms[3], round_timeout=0), case)
        require(v["offers"] == n == sum(terms.values()) and v["honored"] == terms[1] and
                v["invalid"] == n + terms[2] and v["reclaimed"] == chosen and
                v["swapped"] > 0 and v["data_ok"] == 1, case)
        require((chosen and v["last_picked_swapped"] == 1) if mode == "ok" else
                (not chosen and v["fallback"]), case)
        totals.update(writes=len(ids), matched=terms[1], invalid_slot=terms[2],
                      stale=terms[3], reclaimed=chosen)
        totals[field] += n
    if timestamps:
        totals["wait_pairs"] = totals["req"] + totals["epoch"]
    return dict(totals, peak_ns=peak)


if __name__ == "__main__":
    ts = sys.argv[1:2] == ["--timestamps"]
    for arg in sys.argv[1 + ts:]:
        print(inspect(Path(arg).read_bytes(), timestamps=ts))
