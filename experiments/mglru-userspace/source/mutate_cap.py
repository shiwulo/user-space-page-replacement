#!/usr/bin/env python3
"""Reject contradictory direct file-cap controls."""
import contextlib
import io
from pathlib import Path
import re
import sys

from check_direct_cap import verify_cap


def replay(path):
    lines = path.read_text().splitlines()
    suite = next(x.split()[1] for x in lines if x.startswith("START "))
    mutations = [
        ("QD_BG_STOP gen=4", key) for key in ("reason", "accepted", "before_file", "cap_file", "want_file",
                                              "want_active", "want_active_anon", "left_active", "left_file")
    ] + [("QD_ROW gen=4 idx=1", "assigned_file"), ("QD_EXHAUST gen=4", "passes"),
         ("QD_CLASS gen=4 name=file", "taken"), ("QD_LANE gen=4", "slot"),
         ("MIX_SCOPE_CG point=1 side=1", "pgscan_direct"), ("MIX_TASK phase=3", "major"),
         ("MIX_DURING side=1", "file"), ("MIX_RESTORE phase=3", "resident"), ("MIX_SCOPE_READ", "data_ok")]
    with contextlib.redirect_stdout(io.StringIO()):
        verify_cap(lines, suite)
        for prefix, key in mutations:
            damaged = lines.copy()
            i = next(i for i, x in enumerate(lines) if x.startswith(prefix + " "))
            damaged[i], n = re.subn(rf"\b{key}=(\d+)", lambda m: f"{key}={int(m[1])+1}", damaged[i])
            if n != 1:
                raise ValueError((prefix, key))
            try:
                verify_cap(damaged, suite)
            except ValueError:
                continue
            raise ValueError(("accepted", prefix, key))
    print(suite, "rejected", len(mutations))


if __name__ == "__main__":
    replay(Path(sys.argv[1]))
