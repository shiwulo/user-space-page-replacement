"""Offline M0 wait-budget model. Inputs are synthetic, never a guest verdict."""
import json
import sys
from pathlib import Path

BUDGET = 25_000_000
LIMIT = 30_000_000


class Unknown(ValueError):
    pass


def require(ok, reason):
    if not ok:
        raise Unknown(reason)


def number(value, name, minimum=0):
    require(type(value) is int and minimum <= value < 2**64, name)
    return value


def read(row, field, minimum=0):
    require(type(row) is dict, "expected object")
    return number(row.get(field), field, minimum)


def one_write(rows):
    """Check ordered submit/enter/leave triples for a single write."""
    require(len(rows) >= 2 and rows[0].get("event") == "begin"
            and rows[-1].get("event") == "end", "write boundary")
    begin, end = rows[0], rows[-1]
    count = read(end, "submitted")
    require(len(rows) == 2 + 3 * count, "event count")
    previous = read(begin, "ts_ns")
    issues = []
    seen = set()
    timed_out = False
    total = 0
    for offset in range(1, len(rows) - 1, 3):
        offer, enter, leave = rows[offset:offset + 3]
        require([r.get("event") for r in (offer, enter, leave)] ==
                ["submit", "enter", "leave"], "request boundary")
        req = read(offer, "req_id", 1)
        require(req not in seen and req == read(enter, "req_id", 1) ==
                read(leave, "req_id", 1), "request identity")
        seen.add(req)
        submit, start, stop = (read(r, "ts_ns") for r in (offer, enter, leave))
        decision = read(leave, "decision_ns")
        require(previous <= submit <= start <= stop and submit <= decision <= stop,
                "nonmonotonic or overlapping waits")
        previous = stop
        round_end = read(offer, "round_deadline_ns")
        budget_end = read(offer, "budget_deadline_ns")
        deadline = min(round_end, budget_end)
        armed = read(enter, "arm_ns")
        result = leave.get("result")
        require(result in ("reply", "round_timeout", "budget_timeout"), "outcome")
        remaining = max(0, BUDGET - total)
        if timed_out or not remaining:
            issues.append([req, "submitted_after_stop"])
        if round_end <= submit or not submit < budget_end <= submit + remaining:
            issues.append([req, "bad_deadline"])
        if armed > min(remaining, max(0, deadline - start)) or (armed and decision < start):
            issues.append([req, "overarmed"])
        if not armed and start < min(decision, deadline):
            issues.append([req, "missing_arm"])
        if result == "reply":
            if decision >= deadline:
                issues.append([req, "late_reply"])
        else:
            expected = "round_timeout" if round_end < budget_end else "budget_timeout"
            if result != expected or decision < deadline:
                issues.append([req, "wrong_timeout"])
            timed_out = True
        total += stop - start
    require(previous <= read(end, "ts_ns"), "write ended before wait")
    if total != read(end, "pure_wait_ns"):
        issues.append([None, "sum_mismatch"])
    if total > LIMIT:
        issues.append([None, "elapsed_overrun"])
    return dict(state="violation" if issues else "consistent" if count else "unexercised",
                pure_wait_ns=total, submitted=count, issues=issues)


def check(data):
    require(type(data) is dict and data.get("model") == "synthetic-wait-v1", "model")
    require(read(data, "lost") == 0, "event loss")
    ids = data.get("write_ids")
    require(type(ids) is list and ids, "write manifest")
    groups = {number(i, "write_id", 1): [] for i in ids}
    require(len(groups) == len(ids), "duplicate write")
    events = data.get("events")
    require(type(events) is list, "events")
    for row in events:
        key = read(row, "write_id", 1)
        require(key in groups, "unlisted write")
        groups[key].append(row)
    writes = []
    maximum = None
    for key, rows in groups.items():
        try:
            result = one_write(rows)
            total = result["pure_wait_ns"]
            maximum = total if maximum is None else max(total, maximum)
        except Unknown as err:
            result = dict(state="unknown", reason=str(err))
        writes.append(dict(write_id=key, **result))
    return dict(model=data["model"], max_complete_wait_ns=maximum, writes=writes,
                failing_ids=[w["write_id"] for w in writes if w["state"] == "violation"])


def unique(pairs):
    out = dict(pairs)
    require(len(out) == len(pairs), "duplicate JSON key")
    return out


def main(path):
    try:
        result = check(json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=unique))
    except (OSError, ValueError) as err:
        print(json.dumps(dict(state="unknown", reason=str(err))))
        return 2
    print(json.dumps(result, indent=2))
    if any(w["state"] in ("unknown", "unexercised") for w in result["writes"]):
        return 2
    return int(bool(result["failing_ids"]))


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("usage: python3 check_wait_budget.py MODEL.json")
    sys.exit(main(Path(sys.argv[1])))
