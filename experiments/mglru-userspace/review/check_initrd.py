"""Compare local guest tools with the expected SHA-256 roles, without executing them."""
import argparse
from collections import defaultdict
import gzip
import hashlib
import io
import json
from pathlib import Path
import re
import stat

MAX = 16 * 1024**2
LOADER = "upager_verify_v1"
BPF = LOADER + ".bpf.o"


def need(ok, msg):
    if not ok:
        raise ValueError(msg)


def digest(blob):
    return hashlib.sha256(blob).hexdigest()


def read_newc(raw):
    """No disk extraction, no archive path resolution or symlink traversal."""
    need(len(raw) <= MAX, "oversize newc")
    pos, result = 0, {}
    while True:
        h = raw[pos:pos+110]
        need(re.fullmatch(rb"070701[0-9a-fA-F]{104}", h), "invalid newc header")
        values = [int(h[i:i+8], 16) for i in range(6, 110, 8)]
        mode, links, size, nlen = values[1], values[4], values[6], values[11]
        pos += 110
        need(1 < nlen <= 4096 and pos + nlen <= len(raw), "bad name size")
        name = raw[pos:pos+nlen]
        need(name.endswith(b"\0") and name.count(b"\0") == 1, "invalid newc name")
        name = name[:-1].decode("utf8")
        pos = (pos + nlen + 3) & ~3
        if name == "TRAILER!!!":
            need(not size and pos <= len(raw) and not any(raw[pos:]), "trailing archive")
            for item in result:
                for parent in Path(item).parents:
                    entry = result.get(str(parent))
                    need(not entry or stat.S_ISDIR(entry[0]), "non-directory ancestor")
            return result
        need(name == "." or all(n not in ("", ".", "..") for n in name.split("/")), "path")
        need(name not in result and pos + size <= len(raw), "duplicate or truncated member")
        data = raw[pos:pos+size]
        pos = (pos + size + 3) & ~3
        if stat.S_ISDIR(mode):
            need(not size, "nonempty directory")
        else:
            need(name != "." and (stat.S_ISREG(mode) or stat.S_ISLNK(mode)) and links == 1,
                 "special file or hardlink")
        result[name] = (mode, data)


def archive(path):
    with path.open("rb") as stream:
        data = stream.read(MAX + 1)
    need(len(data) <= MAX, "oversize compressed image")
    with gzip.GzipFile(fileobj=io.BytesIO(data)) as f:
        members = read_newc(f.read(MAX + 1))
    out = {}
    refs = []
    for name, (mode, content) in members.items():
        if stat.S_ISDIR(mode):
            continue
        item = dict(mode=oct(mode), sha256=digest(content), size=len(content))
        if content.startswith(b"\x7fELF"):
            need(len(content) >= 64 and content[4:6] == b"\x02\x01", "expected ELF64 little-endian")
            item.update(machine=int.from_bytes(content[18:20], "little"),
                        elf_type=int.from_bytes(content[16:18], "little"))
        out[name] = item
        if name == "init":
            need(stat.S_ISREG(mode) and mode & 0o111, "init mode")
            for token in (LOADER, BPF, "reclaim-rpc-test", "perf-check", "early", "a1-fixture"):
                if re.search(rb"(?<![\w.-])" + re.escape(token.encode()) + rb"(?![\w.-])", content):
                    refs.append(token)
    need("init" in out, "no init")
    return dict(sha256=digest(data), members=out, init_token_hints=refs)


def bind(bundle, records, mapping):
    for filename, member in mapping.items():
        item = bundle["members"].get(member)
        need(item and filename in records and records[filename][0] == item["sha256"] and
             stat.S_ISREG(int(item["mode"], 8)), "unverified archive role " + filename)


def paired(bundle, records):
    bind(bundle, records, {LOADER: "bin/" + LOADER, BPF: "bin/" + BPF})
    loader, bpf = [bundle["members"]["bin/" + role] for role in (LOADER, BPF)]
    need(loader.get("machine") == 62 and loader.get("elf_type") in (2, 3)
         and int(loader["mode"], 8) & 0o111, "loader architecture")
    need(bpf.get("machine") == 247 and bpf.get("elf_type") == 1, "BPF architecture")
    for name, member in (("init", "init"), ("a1-fixture", "bin/a1-fixture")):
        if name in records:
            bind(bundle, records, {name: member})


def group(bundles, field):
    out = defaultdict(list)
    for name, b in bundles.items():
        key = b["sha256"] if field == "image" else b["members"].get(field, {}).get("sha256")
        if key:
            out[key].append(name)
    return dict(out)


def verify(image, roles):
    expected = {"initrd.cpio.gz", LOADER, BPF}
    need(isinstance(roles, dict) and expected <= roles.keys() <= expected | {"init", "a1-fixture"},
         "missing or unknown role")
    need(all(isinstance(v, str) and re.fullmatch("[0-9a-f]{64}", v) for v in roles.values()),
         "invalid digest")
    bundle = archive(image)
    need(bundle["sha256"] == roles["initrd.cpio.gz"], "initrd mismatch")
    paired(bundle, {k: (v, None) for k, v in roles.items()})
    return bundle


def unique_roles(pairs):
    result = dict(pairs)
    need(len(result) == len(pairs), "duplicate role")
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("roles", type=Path)
    args = parser.parse_args()
    hashes = json.loads(args.roles.read_text(), object_pairs_hook=unique_roles)
    print(json.dumps(verify(args.image, hashes), sort_keys=True, indent=2))
