#!/usr/bin/env python3
"""Replay a passing dual-lock stream and require contradictory records to fail."""
import contextlib
import io
from pathlib import Path
import re
import sys

from check_batch_run import verify


class Stream:
    def __init__(self, raw):
        self.raw = raw

    def read_text(self, errors=None):
        return self.raw


def damaged(raw):
    if "START qd-proactive-rollpair" in raw:
        for key in ("old", "fresh", "busy"):
            yield re.sub(rf"(?m)^(MIX_ROLL .*?\b{key}=)\d+", r"\g<1>0", raw, count=1)
        gone = int(re.search(r"MIX_ROLL removed=([01])", raw)[1])
        yield raw.replace(f"MIX_ROLL removed={gone}", f"MIX_ROLL removed={1-gone}", 1)
        yield raw.replace("MIX_ORIGINAL data_ok=1", "MIX_ORIGINAL data_ok=0", 1)
        yield re.sub(rf"(?m)^(MIX_PAR_WRITE side={gone} .*?cgroup=)\d+", r"\g<1>999999", raw, count=1)
        head, body = raw.split(f"MIX_SCOPE_LOG side={gone}")
        yield head + f"MIX_SCOPE_LOG side={gone}" + re.sub(
            r"(QD_LANE gen=1 slot=)([01])", lambda m: m[1]+str(1-int(m[2])), body, count=1)
    if "START qd-proactive-lane" in raw or "START qd-proactive-rollpair" in raw:
        slots = re.findall(r"^QD_LANE gen=2 slot=([01])$", raw, re.M)
        if sorted(slots) != ["0", "1"]:
            raise ValueError("expected two live proactive slots")
        for slot in slots:
            line = f"QD_LANE gen=2 slot={slot}"
            for replacement in ("", line+"\n"+line, "QD_LANE gen=2 slot=2",
                                f"QD_LANE gen=2 slot={1-int(slot)}", f"QD_LANE gen=1 slot={slot}"):
                yield raw.replace(line, replacement, 1)
        for key in ("passes", "tails", "file", "anon", "active", "active_anon"):
            yield re.sub(rf"(?m)^(MIX_BUSY .*?\b{key}=)0\b", r"\g<1>1", raw, count=1)
        return
    slots = re.findall(r"^QD_LANE gen=4 slot=([01])$", raw, re.M)
    if sorted(slots) != ["0", "1"]:
        raise ValueError("expected two live slots")
    line = f"QD_LANE gen=4 slot={slots[0]}"
    for replacement in ("", line + "\n" + line, "QD_LANE gen=4 slot=2",
                        f"QD_LANE gen=4 slot={slots[1]}", f"QD_LANE gen=3 slot={slots[0]}"):
        yield raw.replace(line, replacement, 1)
    if re.search(r"START qd-direct-(inherit|filemap|mapctl|tune|fitlow|fithigh|fitmid|fixedlow|fixedhigh)", raw):
        before, after = raw.split("MIX_RESTART_LOG ")
        yield before + "MIX_RESTART_LOG " + after.replace("QD_EXTEND gen=1 extra=1", "QD_EXTEND gen=1 extra=0", 1)
        yield before + "MIX_RESTART_LOG " + re.sub(r"QD_VOLUME gen=1 percent=\d+", "QD_VOLUME gen=1 percent=100", after, count=1)
    if "QD_FILE_MAP " in raw:
        yield raw.replace("QD_FILE_MAP gen=3", "QD_FILE_MAP gen=2", 1)
        yield re.sub(r"(QD_FILE_MAP gen=3 first=)\d+", r"\g<1>1", raw, count=1)
        yield re.sub(r"(QD_FILE_MAP gen=3 first=\d+ byte=0 bits=)[0-9a-f]+",
                     lambda m: m[1]+"0"*512, raw, count=1)
    if "MIX_THIRD " in raw:
        for key in ("limit", "before", "after", "start_ns", "end_ns"):
            yield re.sub(rf"(?m)^(MIX_THIRD .*?\b{key}=)\d+", r"\g<1>0", raw, count=1)
        head, tail = raw.split("MIX_THIRD ")
        for kind in ("ANON", "DEMOTED", "ABSENT"):
            yield head + "MIX_THIRD " + re.sub(
                rf"(?m)^(MIX_{kind} .*?mask=)([0-9a-f])",
                lambda m: m[1]+format(int(m[2], 16)^1, "x"), tail, count=1)
        yield head + "MIX_THIRD " + re.sub(r"(lost=)\d+", r"\g<1>49", tail, count=1)
    if "MIX_RESTART " in raw:
        for key in ("old", "new", "staged_ns", "exit_ns"):
            yield re.sub(rf"(?m)^(MIX_RESTART .*?\b{key}=)\d+", r"\g<1>0", raw, count=1)
        before, after = raw.split("MIX_RESTART_LOG ")
        yield before + "MIX_RESTART_LOG " + after.replace("young_file=0", "young_file=1", 1)
        yield before + "MIX_RESTART_LOG " + after.replace("QD_STAGED gen=1", "QD_STAGED gen=2", 1)
    if "MIX_REBIND " in raw:
        for key in ("stale", "fresh", "commit_ns", "close_ns", "queued", "rejected"):
            yield re.sub(rf"(?m)^(MIX_REBIND .*?\b{key}=)\d+", r"\g<1>0", raw, count=1)
        for key in ("slot", "taken"):
            yield re.sub(rf"(?m)^(MIX_REBIND .*?\b{key}=)([01])",
                         lambda m: m[1]+str(1-int(m[2])), raw, count=1)
    if "MIX_HANDOFF " in raw:
        for key in ("exit_ns", "resume_ns"):
            yield re.sub(rf"(?m)^(MIX_HANDOFF .*?\b{key}=)\d+", r"\g<1>0", raw, count=1)
        yield raw.replace("MIX_SCOPE_VM point=3", "MIX_SCOPE_VM point=2", 1)
        yield re.sub(r"(?m)^(MIX_HANDOFF first=)[01]", r"\g<1>2", raw, count=1)
    if "MIX_NODE " in raw:
        yield raw.replace("nodes=2 guards=7", "nodes=2 guards=6", 1)
        yield raw.replace("QD_SCOPE nid=1", "QD_SCOPE nid=0", 1)
        for point in range(3):
            for nid in range(2):
                yield re.sub(rf"(?m)^(MIX_NODE point={point} side=1 nid={nid} ia=)(\d+)",
                             lambda m: m[1]+str(int(m[2])+4096), raw, count=1)
    if "QD_ACTIONS " in raw:
        for key in ("eligible", "promoted"):
            yield re.sub(rf"(?m)^(QD_ACTIONS gen=5 .*?\b{key}=)([01])",
                         lambda m: m[1]+str(1-int(m[2])), raw, count=1)
        yield raw.replace("QD_ACTIONS gen=4", "QD_ACTIONS gen=5", 1)
    if "MIX_TARGET " in raw:
        yield raw.replace(" same=1", " same=0", 1)
        yield raw.replace(" before=0 after=", " before=1 after=", 1)
    if "QD_PROMOTE " in raw:
        yield raw.replace("QD_PROMOTE gen=5 enabled=1", "QD_PROMOTE gen=5 enabled=0", 1)
        yield re.sub(r"QD_PROMOTE gen=1 enabled=0 rejected=[02]",
                     "QD_PROMOTE gen=1 enabled=0 rejected=1", raw, count=1)
    if "MIX_LATE " in raw:
        yield raw.replace("offset=1024", "offset=1025", 1)
        for changed in ("0 0 0", "0 1 0", "1 0 0", "0 0 2"):
            a, b, c = changed.split()
            yield raw.replace("locked=0 indeterminate=0 positive=1",
                              f"locked={a} indeterminate={b} positive={c}", 1)
    if "MIX_PRIME " in raw:
        yield raw.replace("start=1024 pages=256", "start=1024 pages=255", 1)
        yield raw.replace("young_anon=448", "young_anon=447", 1)
        yield raw.replace("QD_YOUNG gen=5 window=0", "QD_YOUNG gen=5 window=1", 1)
    if "QD_EXTEND " in raw:
        yield raw.replace("QD_EXTEND gen=5 extra=1", "QD_EXTEND gen=5 extra=0", 1)
        yield raw.replace("QD_EXTEND gen=4 extra=0", "QD_EXTEND gen=4 extra=1", 1)
    if "MIX_SECOND " in raw:
        first, second = raw.split("MIX_SECOND gen=5\n")
        for key in ("prior_marked", "prior_file"):
            yield re.sub(rf"(?m)^(QD_FEEDBACK gen=5 .*?\b{key}=)(\d+)",
                         lambda m: m[1]+str(int(m[2])+1), raw, count=1)
        for prefix, key in (("MIX_PAR_MAX", "cgroup"), ("MIX_PAR_MAX", "limit"),
                            ("MIX_PAR_DELTA", "absent"), ("MIX_PAR_DELTA", "swapped"),
                            ("MIX_SCOPE_CG point=2", "pgscan_direct"),
                            ("MIX_SCOPE_CG point=2", "pgsteal_direct"),
                            ("MIX_SCOPE_VM point=2", "scan_file")):
            yield first + "MIX_SECOND gen=5\n" + re.sub(
                rf"(?m)^({prefix} .*?\b{key}=)(\d+)",
                lambda m: m[1]+str(int(m[2])+1), second, count=1)
        for kind in ("ANON", "DEMOTED", "ABSENT"):
            yield first + "MIX_SECOND gen=5\n" + re.sub(
                rf"(?m)^(MIX_{kind} side=0 start=\d+ mask=)([a-f0-9])",
                lambda m: m[1]+format(int(m[2], 16) ^ 1, "x"), second, count=1)
    if "QD_REARM gen=5 " in raw:
        yield raw.replace("QD_REARM gen=5 ", "QD_REARM gen=4 ", 1)
        yield raw.replace("QD_WINDOW gen=5 previous=4", "QD_WINDOW gen=5 previous=3", 1)
    if "QD_CHOICE " in raw:
        # Reverse the cap decision without changing the recorded assignment.
        from check_repeat import fields
        from check_direct_cap import ROW
        flipped = set()
        for line in raw.splitlines():
            if not line.startswith("QD_ROW gen=4 "):
                continue
            r = fields(line, ROW)
            b = r["before_anon"] + r["before_file"]
            preferred = b <= r["cap_file"]
            if b < 2 or not r["before_anon"] or preferred in flipped:
                continue
            flipped.add(preferred)
            altered = line.replace(f" cap_file={r['cap_file']} ", f" cap_file={b-int(preferred)} ")
            yield raw.replace(line, altered, 1)
        if len(flipped) != 2:
            raise ValueError("missing preferred or backup row")
        yield re.sub(r"(QD_CHOICE gen=1 file_first=1 rejected=)[02]", r"\g<1>1", raw, count=1)
    if "QD_BG_STOP " in raw:
        yield raw.replace("QD_BG_STOP gen=4 reason=0", "QD_BG_STOP gen=4 reason=9", 1)
    if "MIX_CPUS " in raw:
        yield raw.replace("reader0=2 reader1=3", "reader0=2 reader1=2", 1)
    if "MIX_DURING " in raw:
        for key in ("passes", "first_ns", "last_ns", "anon", "file"):
            yield re.sub(rf"(?m)^(MIX_DURING .*?{key}=)[0-9]+", r"\g<1>0", raw, count=1)
    if "QD_POOL " in raw:
        yield re.sub(r"(QD_POOL classes=4 budget=1536 rejected=)[01]", r"\g<1>2", raw, count=1)
    if "MIX_TASK " in raw:
        for key in ("phase", "side", "minor", "major"):
            yield re.sub(rf"(?m)^(MIX_TASK (?=phase=1 ).*?\b{key}=)(\d+)",
                         lambda m: m[1]+str(int(m[2])+1), raw, count=1)
    if "QD_WINDOW " in raw:
        yield raw.replace("QD_WINDOW gen=4 previous=3", "QD_WINDOW gen=4 previous=2", 1)
    if "MIX_RESTORE " in raw:
        for phase in range(4 if "MIX_RESTORE phase=3 " in raw else 3):
            for key in ("phase", "side", "present", "resident", "pgfault", "pgmajfault",
                        "workingset_refault_anon", "workingset_refault_file", "pswpin", "pgscan_direct"):
                yield re.sub(rf"(?m)^(MIX_RESTORE (?=phase={phase} ).*?\b{key}=)(\d+)",
                             lambda m: m[1]+str(int(m[2])+1), raw, count=1)
    if "QD_REARM " in raw:
        for key in ("anon", "file", "young_anon", "young_file"):
            yield re.sub(rf"(?m)^(QD_REARM gen=4 .*?\b{key}=)(\d+)",
                         lambda m: m[1]+str(int(m[2])+1), raw, count=1)
        yield raw.replace("QD_REARM gen=3", "QD_REARM gen=4", 1)
    if "QD_FLUSH " in raw:
        yield raw.replace("QD_FLUSH gen=3 ranges=2", "QD_FLUSH gen=3 ranges=1", 1)
    if "QD_EPOCH " in raw:
        yield raw.replace("QD_EPOCH gen=2 written=1", "QD_EPOCH gen=2 written=0", 1)
    for key in ("passes", "tails", "anon", "file", "active", "active_anon"):
        yield re.sub(rf"(?m)^(QD_EXHAUST gen=4 .*?\b{key}=)0\b", r"\g<1>1", raw, count=1)
    for prefix in ("QD_YOUNG gen=4 window=0 start=0 mask=",
                   "QD_EXCLUDE gen=4 byte=0 bits=", "QD_ACQUIRED gen=4 depth="):
        yield re.sub(rf"(?m)^({prefix})([a-f0-9])",
                     lambda m: m[1] + format(int(m[2], 16) ^ 1, "x"), raw, count=1)


def replay(path):
    raw = path.read_text()
    suite = re.search(r"(?m)^START (qd-proactive-(?:lane|rollpair)[01]|qd-direct-(?:lanes|single|epoch|renew|flush|rearm|readback|window|revisit|return|pool|dense|during|watch|choice|normal|four|spread|renewal|second|extend|tight|ref|stay|rise|override|native|nodes|survive|rebind|restart|resume|initial|inherit|fitlow|fithigh|fixedlow|fixedhigh|fitmid|mapctl|filemap|tune)[01])$", raw)[1]
    with contextlib.redirect_stdout(io.StringIO()):
        verify(Stream(raw), suite)
        count = 0
        for bad in damaged(raw):
            if bad == raw:
                raise ValueError("mutation failed")
            try:
                verify(Stream(bad), suite)
            except ValueError:
                count += 1
            else:
                raise ValueError("accepted contradiction")
    print(suite, "rejected", count)


if __name__ == "__main__":
    replay(Path(sys.argv[1]))
