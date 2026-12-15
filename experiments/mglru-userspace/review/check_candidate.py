"""Offline I1 inventory for an existing G7/G8 candidate. Never executes guest code."""
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess

from check_m1_schema import compare
from check_i1 import EVENTS, HEADER, SCAN, digest, locations

MANIFEST = "711e04631b71283d889e704b2426135b4ee92218fd75aa0f871e814133e26307"
FILES = (*SCAN, HEADER, "mm/upager_semantic.h", "include/linux/swap.h")
CONFIG = "experiments/mglru-userspace/guest-g78-proof.config"
INIT = ("init", "git-commit.txt", "trace-summarize.awk", "bin/busybox",
        "bin/a1-semantic-fixture", "bin/kswapd-fixture", "bin/reclaim-rpc-test")
TOOLS = ("run-g78-fast.sh", "verify-g78-compact.py", "g78-rpc-test.c",
         "a1-semantic-fixture.c", "kswapd-fixture.c", "guest-initrd-fast.cpio.gz")


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def sha(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def init_files(data):
    """Read newc in memory only. Never extract archive paths."""
    found = {}
    pos = 0
    while True:
        header = data[pos:pos + 110]
        require(len(header) == 110 and header[:6] == b"070701", "newc header")
        mode = int(header[14:22], 16)
        size = int(header[54:62], 16)
        length = int(header[94:102], 16)
        pos += 110
        raw = data[pos:pos + length]
        require(len(raw) == length and raw.endswith(b"\0") and raw.count(b"\0") == 1, "name")
        name = raw[:-1].decode("utf8")
        pos = (pos + length + 3) & ~3
        require(pos + size <= len(data), "truncated member")
        if name == "TRAILER!!!":
            require(size == 0 and not any(data[pos:]), "trailing archive")
            return found
        if name in INIT:
            require(name not in found and mode & 0o170000 == 0o100000, "duplicate or nonregular member")
            found[name] = digest(data[pos:pos + size])
        pos = (pos + size + 3) & ~3


def observations(text, revision):
    require(text.splitlines().count("G78_GUEST_COMMIT " + revision) == 1, "guest revision label")
    require(text.count("G78_TRACE_BEGIN") == text.count("G78_TRACE_END") == 1, "trace boundary")
    body = text.split("G78_TRACE_BEGIN")[1].split("G78_TRACE_END")
    require(len(body) == 2, "trace order")
    require(body[0].splitlines().count("BAD 0") == 1 and
            sum(line.startswith("BAD ") for line in body[0].splitlines()) == 1, "invalid summary")
    result = {}
    cases = {}
    for line in body[0].splitlines():
        if line.startswith("EV "):
            _, case, name, n = line.split()
            require(n.isascii() and n.isdigit() and name in EVENTS, "event count")
            require(name not in cases.setdefault(case, {}), "duplicate event count")
            cases[case][name] = int(n)
            result[name] = result.get(name, 0) + int(n)
    require(bool(result), "no event counts")
    return {event: result.get(event) for event in EVENTS}


def audit(root, serial):
    def git(*args):
        return subprocess.check_output(["git", "-C", str(root / "linux"), *args],
                                       env=dict(os.environ, GIT_NO_REPLACE_OBJECTS="1",
                                                GIT_NO_LAZY_FETCH="1", GIT_ALLOW_PROTOCOL=""))

    listing = (root / "fingerprints.sha256").read_bytes()
    require(digest(listing) == MANIFEST, "unexpected candidate manifest")
    records = dict()
    for line in listing.decode().splitlines():
        expected, path = line.split("  ")
        require(path not in records and sha(root / path) == expected, path)
        records[path] = expected
    require(len(records) == 12, "manifest length")
    rev = (root / "git-commit.txt").read_text().strip()
    require(git("rev-parse", "HEAD").decode().strip() == rev, "checkout")
    patch = git("diff", "--no-ext-diff", "--no-textconv", "--abbrev=7", "HEAD~2", "HEAD")
    require(digest(patch) == records["g1-g8.diff"], "two-commit patch")
    for path in (*FILES, CONFIG):
        actual = digest(git("show", "--no-ext-diff", "--no-textconv", rev + ":" + path))
        require(actual == sha(root / "linux" / path), path)
        require(actual == records["build/.config" if path == CONFIG else "linux/" + path], path)
    with gzip.open(root / "guest-initrd-fast.cpio.gz", "rb") as archive:
        data = archive.read(16 * 1024**2 + 1)
    require(len(data) <= 16 * 1024**2, "unexpected initrd size")
    members = init_files(data)
    require(members == {k: sha(root / "guestroot-fast" / k) for k in INIT}, "guest payload")
    require(members["git-commit.txt"] == records["git-commit.txt"], "initrd label")
    counts = observations(serial.read_text(errors="replace"), rev)
    symbols = subprocess.check_output(["nm", "--defined-only", str(root / "build/vmlinux")]).splitlines()
    names = {line.split()[-1] for line in symbols if line.strip()}
    sources = {p: (root / "linux" / p).read_text() for p in FILES}
    review = Path(__file__).resolve().parent
    abi = compare((review / "M1-ABI-v1.0.md").read_text(), sources[HEADER])
    events = {}
    for event in EVENTS:
        hits = {p: locations(text, rf"\btrace_{event}\s*\(") for p, text in sources.items()}
        events[event] = dict(text_lines={p: v for p, v in hits.items() if v},
                             symbol=("__tracepoint_" + event).encode() in names,
                             reported_count=counts[event])
    return dict(revision=rev, base=git("rev-parse", "HEAD~2").decode().strip(),
                abi_fields=abi, file_sha256=records, observed_tool_sha256={k: sha(root / k) for k in TOOLS},
                initrd_members=members, serial_sha256=sha(serial), events=events,
                unknown=["binary reproducibility", "boot identity", "raw event coverage",
                         "loader and verifier equivalence", "formal B"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    parser.add_argument("serial", type=Path)
    args = parser.parse_args()
    try:
        print(json.dumps(audit(args.root.resolve(), args.serial), indent=2))
    except (ValueError, KeyError, OSError, EOFError, subprocess.CalledProcessError) as exc:
        parser.error(str(exc))
