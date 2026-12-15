"""Reconcile one five-mode tracefs capture. This does not qualify an image."""
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import sys

NOMINAL = 25_000_000
BOUND = 30_000_000
MODES = ("ok", "bad", "off", "stuck", "early")
TAGS = ("reclaim_write_begin", "victim_req_submit", "classic_userspace_isolate",
        "victim_req_complete", "classic_scan_account", "victim_reply_drop", "reclaim_write_end")


def require(value, why):
    if not value:
        raise ValueError(why)


def numbers(line):
    pairs = [part.split("=") for part in line.split()]
    require(all(len(p) == 2 and re.fullmatch(r"[a-z_]+", p[0]) and
                re.fullmatch(r"-?[0-9]{1,20}", p[1]) for p in pairs), "numeric fields")
    result = {k: int(v) for k, v in pairs}
    require(len(pairs) == len(result) and all((-1 if k == "selected_slot" else 0) <= v < 2**64 for k, v in result.items()),
            "duplicate or out of range")
    return result


def reconcile_pairs(events):
    pending = pair = None
    last = 0
    result = []
    for tag, e in events:
        if tag == "up_ask_once":
            require(pending and pair is None and
                    set(e) == {"write_id", "req_id", "epoch", "pure_start_ns", "end_ns"} and
                    (e["write_id"], e["req_id"], e["epoch"]) == pending and
                    last <= e["pure_start_ns"] <= e["end_ns"], "wait endpoints")
            pair = e["end_ns"] - e["pure_start_ns"]
            last = e["end_ns"]
            continue
        if tag in ("victim_req_submit", "victim_req_complete", "classic_userspace_isolate"):
            key = e["write_id"], e["req_id"], e["slot_epoch"]
            if tag == "victim_req_submit":
                require(pending is None and last <= e["round_deadline_ns"] - NOMINAL, "wait order")
                last = e["round_deadline_ns"] - NOMINAL
                pending = key
            else:
                require(pending == key and pair is not None, "wait identity")
                if tag == "victim_req_complete":
                    require(pair == e["wait_ns"], "wait duration")
                    pending = pair = None
        result.append((tag, e))
    require(pending is None, "unterminated wait")
    return result


def trace(lines, *, pending_controls=False, timestamps=False):
    cpus = Counter()
    for c in (0, 1):
        start = lines.index(f"R0_CPU {c}") + 1
        stop = lines.index("R0_CPU 1" if not c else "R0_TRACE")
        section = lines[start:stop]
        for key in ("entries", "overrun", "commit overrun", "dropped events", "read events"):
            rows = [s for s in section if s.startswith(key + ":")]
            require(len(rows) == 1 and re.fullmatch(key + r":\s+[0-9]+", rows[0]), key)
            n = int(rows[0].split(":")[1])
            if key == "entries":
                cpus[c] = n
            else:
                require(n == 0, key)
    captured = Counter()
    events = []
    for line in lines[lines.index("R0_TRACE") + 1:]:
        if not line.strip() or line.startswith("#"):
            continue
        m = re.fullmatch(r".+\[00([01])\]\s+\S+\s+[0-9.]+: (\w+): (.+)", line)
        if timestamps and m and m[2] == "up_ask_once" and m[3].startswith("UP_WAIT_PAIR "):
            captured[int(m[1])] += 1
            events.append((m[2], numbers(m[3].removeprefix("UP_WAIT_PAIR "))))
            continue
        require(m and m[2] in TAGS, "unknown trace record")
        captured[int(m[1])] += 1
        f = numbers(m[3])
        untrusted = pending_controls and m[2] == "victim_reply_drop" and f["drop_reason"] == 4
        require(f["abi_version"] == 1 and f["ctx_class"] == int(not untrusted), "context")
        events.append((m[2], f))
    header, = (s for s in lines if s.startswith("# entries-in-buffer/"))
    require(header.split() == ["#", "entries-in-buffer/entries-written:",
            f"{len(events)}/{len(events)}", "#P:2"], "trace header")
    require(captured == cpus and events, "per-CPU count")
    return reconcile_pairs(events) if timestamps else events


def write(events, wid, *, allow_stale=False):
    begin, end = events[0][1], events[-1][1]
    require(events[0][0] == TAGS[0] and events[-1][0] == TAGS[-1] and
            begin["wait_nominal_budget_ns"] == NOMINAL and begin["memcg_id"] > 0, wid)
    total = native = chosen = 0
    pending = None
    isolated = None
    done, drops = {}, []
    stopped = False
    for tag, e in events[1:-1]:
        key = (e.get("req_id"), e.get("slot_epoch"))
        if tag == "victim_req_submit":
            require(not pending and not stopped and total < NOMINAL and
                    e["limit_ns"] == NOMINAL - total and
                    e["round_deadline_ns"] - e["budget_deadline_ns"] == total and
                    min(key) > 0 and key not in done and 0 < e["nr_slots"] <= 8, wid)
            pending = e
        elif tag == "classic_scan_account":
            require(e["memcg_id"] == begin["memcg_id"] and e["scan_class"] in (1, 2)
                    and 0 <= e["reclaimed_pages"] <= e["scanned_pages"], wid)
            native += e["reclaimed_pages"]
        elif tag == "victim_reply_drop":
            require(e["rx_req_id"] == key[0] and e["rx_epoch"] == key[1] and
                    e["drop_reason"] in (1, 2), wid)
            drops.append((key, e["drop_reason"], e["slot"]))
        elif tag in ("classic_userspace_isolate", "victim_req_complete"):
            require(pending and key == (pending["req_id"], pending["slot_epoch"]), wid)
            slot = e["selected_slot"]
            if tag == "classic_userspace_isolate":
                require(isolated is None and e["isolated_pages"] == 1 and e["scanned_pages"] > 0, wid)
                isolated = slot
                continue
            term = e["terminal"]
            require(e["wait_ns"] >= 0 and e["reply_consumed"] == int(term in (1, 2) or (allow_stale and term == 3)), wid)
            if term == 1:
                require(isolated == slot and 0 <= slot < pending["nr_slots"] and
                        e["reclaimed_pages"] in (0, 1), wid)
            else:
                require(isolated is None and e["reclaimed_pages"] == 0, wid)
                require((term == 2 and slot == pending["nr_slots"]) or
                        (allow_stale and term == 3 and 0 <= slot < pending["nr_slots"]) or
                        (term == 7 and slot == -1), wid)
            total += e["wait_ns"]
            chosen += e["reclaimed_pages"]
            stopped = term == 7 or total >= NOMINAL
            done[key] = (term, slot, pending["nr_slots"])
            pending = isolated = None
        else:
            raise ValueError("nested or extra boundary")
    require(not pending and len(done) == end["submitted"] == end["terminal_count"] == end["rounds"], wid)
    require(end["rc"] == 0 and total == end["pure_wait_ns"] <= end["total_write_ns"] and
            chosen == end["userspace_reclaimed_pages"] and
            chosen + native == end["reclaimed_pages"] >= begin["target_pages"] > 0, wid)
    require(end["hook_entries"] == len(done) + sum(end["skip_" + k] for k in
            ("no_daemon", "busy", "no_candidate", "budget", "signal")), wid)
    require(len({(k, reason) for k, reason, slot in drops}) == len(drops), wid)
    for k, reason, slot in drops:
        require(k in done and ((reason == 1 and done[k][0] == 7 and 0 <= slot < done[k][2])
                or (reason == 2 and done[k][:2] == (2, slot))), wid)
    return dict(id=wid, wait_ns=total, chosen=chosen, native=native), done, drops


def _inspect(data, timestamps):
    lines = data.decode("utf-8").splitlines()
    require(not any(re.search(r"WARNING:|BUG:|Oops:|Kernel panic", l) for l in lines), "kernel")
    markers = [l for l in lines if l.startswith("R0_")]
    require(re.fullmatch(r"R0_BOOT 7\.0\.14-upager-m1-schema\+ [0-9a-f-]{36} 0-1 0x0000", markers[0]), "boot")
    require(markers[1:] == [l for m in MODES for l in
            (f"R0_START {m}", "R0_CPU 0", "R0_CPU 1", "R0_TRACE", f"R0_END {m} 0")] + ["R0_DONE"], "modes")
    report = []
    counts = Counter()
    highest = 0
    last_req = last_epoch = 0
    for mode in MODES:
        part = lines[lines.index(f"R0_START {mode}") + 1:lines.index(f"R0_END {mode} 0")]
        def row(tag):
            prefix = tag + " mode=" + ("multi" if mode == "early" else mode) + " "
            one, = (l for l in part if l.startswith(tag + " "))
            require(one.startswith(prefix), tag)
            return numbers(one[len(prefix):])
        wait, ledger, verify = (row(k) for k in ("WAIT", "LEDGER", "VERIFY"))
        events = trace(part, timestamps=timestamps)
        if timestamps:
            counts["wait_pairs"] += sum(k == "victim_req_complete" for k, _ in events)
        counts["events"] += len(events)
        ids = [e["write_id"] for k, e in events if k == TAGS[0]]
        require(ids and [e["write_id"] for _, e in events] == sorted(e["write_id"] for _, e in events)
                and ids == list(range(len(report)+1, len(report)+1+len(ids))) and
                all(e["write_id"] in ids for k, e in events), mode)
        stats, terms, drops, replies = [], [], [], []
        for wid in ids:
            group = [(k, e) for k, e in events if e["write_id"] == wid]
            item, done, lost = write(group, wid)
            end = group[-1][1]
            if mode == "off":
                require(end["skip_no_daemon"] > 0 and not done, mode)
            if mode in ("stuck", "early"):
                require(end["skip_budget"] > 0 and group[0][1]["target_pages"] == 2048 and
                        item["wait_ns"] >= NOMINAL, mode)
            for (req, epoch), (term, slot, n) in done.items():
                require(req > last_req and epoch > last_epoch, "identity")
                last_req, last_epoch = req, epoch
                terms.append(term)
                if term == 1:
                    replies.append((wid, req, epoch, n, slot, 0))
                for key, reason, rejected in lost:
                    if key == (req, epoch) and reason == 1:
                        replies.append((wid, req, epoch, n, rejected, 116))
            drops.extend(reason for _, reason, _ in lost)
            highest = max(highest, item["wait_ns"])
            stats.append(item)
            report.append(dict(mode=mode, **item))
        actual = [numbers(l.split(" ", 1)[1]) for l in part if l.startswith("DAEMON_REPLY ")]
        require(actual == [dict(zip(("write", "req", "epoch", "n", "slot", "errno"), r))
                           for r in replies], "reply")
        require(wait["writes"] == len(ids) * (mode != "off") and
                wait["calls"] == len(terms) == ledger["submitted"] == ledger["terminal"] == verify["offers"]
                and wait["wait_ns"] == sum(s["wait_ns"] for s in stats)
                and highest == wait["cumulative_max_ns"] and
                wait["breaches"] == sum(s["wait_ns"] > BOUND for s in stats), mode)
        require(ledger["consumed"] == terms.count(1) + terms.count(2) and
                ledger["received"] == ledger["consumed"] + len(drops) and
                ledger["late"] == drops.count(1) and ledger["dup"] == drops.count(2)
                and ledger["invalid_slot"] == terms.count(2) and ledger["budget"] == terms.count(7)
                and all(ledger[k] == 0 for k in ("wrong_epoch", "wrong_req", "malformed", "gone", "signal")), mode)
        require(verify["honored"] == terms.count(1) and verify["data_ok"] == 1 and
                verify["swapped"] > 0 and verify["reclaimed"] == sum(i["chosen"] for i in stats), mode)
        counts.update(requests=len(terms), honored=terms.count(1), invalid=terms.count(2),
                      expired=terms.count(7), late=drops.count(1), duplicate=drops.count(2))
        if mode == "ok":
            require(verify["reclaimed"] > 0 and verify["last_picked_swapped"] == 1, mode)
        elif mode == "bad":
            require(terms[:2] == [2, 1] and terms.count(2) == drops.count(2) == 1, mode)
        elif mode == "off":
            require(verify["fallback"] > 0, mode)
        else:
            require(len(ids) == 1 and terms == ([7] if mode == "stuck" else [1, 1, 7]) and
                    not drops and part.count("AFTER_TWO_SILENT") == int(mode == "early"), mode)
    return dict(serial=hashlib.sha256(data).hexdigest(), writes=report, counts=counts, maximum_ns=highest,
                over_bound=[i["id"] for i in report if i["wait_ns"] > BOUND])


def inspect(data, *, timestamps=False):
    try:
        return _inspect(data, timestamps)
    except (IndexError, KeyError, TypeError) as exc:
        raise ValueError("incomplete record") from exc


if __name__ == "__main__":
    ts = sys.argv[1:2] == ["--timestamps"]
    path, = sys.argv[1 + ts:]
    result = inspect(Path(path).read_bytes(), timestamps=ts)
    print(json.dumps(result))
    sys.exit(int(bool(result["over_bound"])))
