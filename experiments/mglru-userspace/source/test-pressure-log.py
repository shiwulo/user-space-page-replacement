#!/usr/bin/env python3
"""Mutation checks against a verified guest pressure capture."""
from pathlib import Path
import re
import sys
import tempfile

from check_batch_run import verify


def test(raw):
    verify(raw, "pressure")
    original = raw.read_text()
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / "serial"
        for mode, key in [
            ("native", "pre"), ("empty", "taken"), ("expire", "dropped"),
            ("staged", "queued"), ("staged", "direct"), ("staged", "kswapd"),
            ("staged", "other"), ("staged", "absent"), ("staged", "selected"),
            ("staged", "isolated"), ("staged", "oom"), ("staged", "bg"),
            ("staged", "data_ok"), ("staged", "fallback_calls"),
        ]:
            pattern = rf"(^PRESS mode={mode} .*?\b{key}=)\d+"
            altered, n = re.subn(pattern, lambda m: m[1] + ("0" if key == "fallback_calls" else "999"),
                                 original, flags=re.M)
            if n != 1 or altered == original:
                raise RuntimeError((mode, key, n))
            path.write_text(altered)
            try:
                verify(path, "pressure")
            except ValueError:
                continue
            raise RuntimeError(f"accepted mutation {mode} {key}")
    print("14 pressure mutations rejected")


if __name__ == "__main__":
    test(Path(sys.argv[1]))
