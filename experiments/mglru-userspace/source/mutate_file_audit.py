#!/usr/bin/env python3
"""Exercise rejection paths using a completed PTE writer-probe log."""
import contextlib
import io
from pathlib import Path
import re
import sys

from audit_file_prefix import audit


def mutations(raw):
    probes = (("QD_EXHAUST gen=1", "tails"), ("QD_EXHAUST gen=4", "file"),
              ("QD_EXHAUST gen=4", "active")) if "QD_EXHAUST " in raw else (
              ("MIX_BUSY side=0", "pid"), ("MIX_BUSY side=1", "cpu"), ("MIX_BUSY side=0", "end_ns"))
    for prefix, key in (*probes, ("MIX_PAR_CHARGE side=1", "errno"),
                        ("MIX_SCOPE_CG point=1 side=1", "pgscan_direct"),
                        ("MIX_SCOPE_CG point=1 side=0", "pgdeactivate"),
                        ("QD_CLASS gen=4 name=file", "taken"),
                        ("MIX_TOUCH side=0", "lost"), ("MIX_ABSENT side=1", "start")):
        pattern = rf"(?m)^({prefix} .*?\b{key}=)(\d+)"
        damaged, n = re.subn(pattern, lambda m: m[1]+str(2**64-1 if key == "end_ns" else int(m[2])+1), raw, count=1)
        if not n:
            raise ValueError(prefix)
        yield prefix + " " + key, damaged
    for prefix in ("QD_STRIDE gen=4 window=4 start=0", "QD_PICK gen=4 name=file window=0",
                   "QD_EXCLUDE gen=4 byte=0", "BATCH_COMPLETE"):
        if prefix not in raw:
            raise ValueError(prefix)
        yield prefix, raw.replace(prefix, "REMOVED", 1)


def verify(raw):
    with contextlib.redirect_stdout(io.StringIO()):
        audit(raw)
        rejected = 0
        for name, damaged in mutations(raw):
            try:
                audit(damaged)
            except ValueError:
                rejected += 1
            else:
                raise ValueError("accepted mutation " + name)
    print(f"rejected {rejected} mutations")


if __name__ == "__main__":
    verify(Path(sys.argv[1]).read_text())
