"""Build a local-only G78 source/object index. No execution or acceptance."""
import argparse
from collections import defaultdict
from inventory_scope import ROUTES, TABLES, scope
from inventory_link import annotate
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess

PIN = "711e04631b71283d889e704b2426135b4ee92218fd75aa0f871e814133e26307"
INGRESS = {
    "memory.reclaim": "memory_reclaim user_proactive_reclaim try_to_free_mem_cgroup_pages_ctx",
    "memory.max": "try_charge_memcg memory_max_write try_to_free_mem_cgroup_pages",
    "memory.high": "reclaim_high memory_high_write try_to_free_mem_cgroup_pages",
    "allocator": "__alloc_pages_direct_reclaim __alloc_pages_slowpath __perform_reclaim try_to_free_pages",
    "kswapd": "kswapd balance_pgdat kswapd_shrink_node shrink_node",
    "node": "node_reclaim __node_reclaim reclaim_store user_proactive_reclaim",
}
AXES = {
    **INGRESS,
    "common": "do_try_to_free_pages shrink_zones shrink_node shrink_node_memcgs shrink_lruvec shrink_list",
    "native": "lru_gen_shrink_node lru_gen_shrink_lruvec try_to_shrink_lruvec evict_folios "
              "kswapd_age_node lru_gen_age_node try_to_inc_max_seq",
    "debugfs": "lru_gen_rw_fops lru_gen_seq_write run_cmd run_aging run_eviction",
    "shadow": "workingset_eviction lru_gen_eviction workingset_refault lru_gen_refault",
    "rmap": "folio_referenced_one lru_gen_look_around",
    "lists": "lru_gen_add_folio lru_gen_del_folio lru_gen_change_state",
    "lifecycle": "kernel_clone __mmput begin_new_exec mem_cgroup_attach try_to_set_owner lru_gen_add_mm lru_gen_del_mm lru_gen_migrate_mm mem_cgroup_lru_gen_attach mem_cgroup_css_offline",
    "classic": "up_classic_scope up_classic_reclaim up_classic_isolate up_classic_eligible",
}
SEEDS = set(" ".join(AXES.values()).split())
TOKEN = r"\b(?:" + "|".join(sorted(SEEDS)) + r"|lru_gen_[a-zA-Z0-9_]+)\b"
CLONE = re.compile(r"(?:\.(?:isra|part|constprop|cold|llvm|clone)(?:\.[0-9a-fA-F]+)?)+$")
COMMENT = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'', re.S)
BRANCH = re.compile(r"^\s*([0-9a-f]+):\s+(callq?|jmpq?)\s+([^\t]+)(.*)$")
SYMBOL = re.compile(r"^([0-9a-f]+) <([^>]+)>:$")


def run(*args, cwd=None):
    return subprocess.run(args, cwd=cwd, check=True, stdout=subprocess.PIPE,
                          env=dict(os.environ, LC_ALL="C", GIT_OPTIONAL_LOCKS="0", GIT_NO_LAZY_FETCH="1")).stdout


def sha(p):
    h = hashlib.sha256()
    with p.open("rb") as fp:
        for chunk in iter(lambda: fp.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def require(ok, msg):
    if not ok:
        raise ValueError(msg)


def base(name):
    return CLONE.sub("", name)


def candidate(name):
    b = base(name)
    return b in SEEDS or b.startswith("lru_gen_")


def lexical(text):
    clean = COMMENT.sub(lambda m: re.sub(r"[^\n]", " ", m[0]), text)
    for i, line in enumerate(clean.splitlines(), 1):
        for match in re.finditer(TOKEN, line):
            tail = line[match.end():].lstrip()
            yield match[0], i, "paren" if tail.startswith("(") else "token"


def source(root, revision):
    tree = root / "linux"
    # HEAD-only git grep, without checking out, rewriting the index or fetching.
    def git(*cmd):
        return run("git", "-c", "grep.threads=2", "--no-optional-locks", *cmd, cwd=tree)
    require(git("rev-parse", "HEAD").decode().strip() == revision, "checkout mismatch")
    found = git("grep", "-lzE", TOKEN.replace("(?:", "("), revision, "--", "*.c", "*.h", "*.inc")
    paths = [s.partition(":")[2] for s in found.decode().split("\0") if s]
    hits, files, declared = defaultdict(list), {}, defaultdict(list)
    for path in sorted(paths):
        blob = git("cat-file", "blob", revision + ":" + path)
        require(blob == (tree / path).read_bytes(), "worktree mismatch: " + path)
        files[path] = hashlib.sha256(blob).hexdigest()
        for name, number, kind in lexical(blob.decode(errors="replace")):
            hits[name].append([path, number, kind])
        stripped = COMMENT.sub(lambda m: re.sub(r"[^\n]", " ", m[0]), blob.decode(errors="replace"))
        for decl in re.finditer(r"(?m)^\s*static\s+(?:inline|__always_inline)\s+"
                                r"[^;{}()]{1,140}?\b(" + TOKEN + r")\s*\(", stripped):
            declared[decl[1]].append([path, stripped.count("\n", 0, decl.start(1)) + 1])
    return files, hits, declared


def nm_index(build, paths):
    syms = defaultdict(list)
    selected = set()
    for start in range(0, len(paths), 150):
        rows = run("nm", "-A", "-P", "-S", *paths[start:start+150], cwd=build)
        for row in rows.decode(errors="replace").splitlines():
            obj, _, tail = row.partition(": ")
            parts = tail.split()
            if len(parts) < 2 or not candidate(parts[0]):
                continue
            name, tag = parts[:2]
            if tag not in "tTwWrRdDbBUuvV":
                continue
            syms[base(name)].append([obj, name, tag])
            if obj != "vmlinux":
                selected.add(obj)
    return syms, sorted(selected)


def branches(disasm):
    section = owner = ""
    for line in disasm.splitlines():
        if line.startswith("Disassembly of section "):
            section, owner = line.split()[-1].rstrip(":"), ""
        label = SYMBOL.match(line)
        if label:
            owner = label[2]
        op = BRANCH.match(line)
        if not op:
            continue
        # A relocatable call to the next instruction often disassembles as
        # caller+offset. Prefer the actual target relocation over that label.
        rel = re.search(r"R_X86_64_(?:PLT32|PC32)\s+([^+\s-]+)", op[4])
        local = re.search(r"<([^+>]+)>", op[3])
        if op[3].lstrip().startswith("*"):
            if candidate(owner):
                yield section, op[1], owner, op[2], None, "indirect"
            continue
        if rel:
            target, how = rel[1], "relocation"
        elif local and not op[4].strip():
            target, how = local[1], "disassembly"
        else:
            continue
        if target.startswith("__x86_indirect_thunk_") and candidate(owner):
            yield section, op[1], owner, op[2], None, "indirect-thunk"
        elif target != owner and candidate(target):
            yield section, op[1], owner, op[2], target, how


def data_refs(table, relocs):
    funcs, objects = defaultdict(list), defaultdict(list)
    for row in table.splitlines():
        x = row.split()
        if len(x) < 6 or x[-4] not in ("F", "O"):
            continue
        addr, section, size, name = int(x[0], 16), x[-3], int(x[-2], 16), x[-1]
        if x[-4] == "F":
            funcs[section, addr].append(name)
        elif size:
            objects[section].append((addr, addr + size, name))
    section = ""
    for line in relocs.splitlines():
        if line.startswith("RELOCATION RECORDS FOR ["):
            section = line.split("[", 1)[1].split("]", 1)[0]
        row = line.split()
        if len(row) != 3 or row[1] != "R_X86_64_64":
            continue
        offset = int(row[0], 16)
        name, _, delta = row[2].partition("+")
        addend = int(delta, 16) if delta.startswith("0x") else 0
        choices = funcs.get((name, addend), []) if name.startswith(".") else [name]
        if not any(candidate(c) for c in choices):
            continue
        owners = [(n, offset - a) for a, b, n in objects[section] if a <= offset < b]
        if owners:
            yield section, row[0], owners, choices, row[2]


def audit(root):
    manifest = root / "fingerprints.sha256"
    require(sha(manifest) == PIN, "not the pinned G78 manifest")
    for line in manifest.read_text().splitlines():
        digest, path = line.split()
        require(sha(root / path) == digest, "fingerprint mismatch: " + path)
    rev = (root / "git-commit.txt").read_text().strip()
    files, sources, declared = source(root, rev)
    build = root / "build"
    config = (build / ".config").read_text()
    require("CONFIG_X86_64=y" in config, "x86_64 required")
    config_keys = "NUMA LRU_GEN LRU_GEN_ENABLED MEMCG SWAP DEBUG_FS DEBUG_INFO_NONE LTO_NONE"
    cfg = {k: ("y" if f"CONFIG_{k}=y" in config.splitlines() else
               "n" if f"# CONFIG_{k} is not set" in config.splitlines() else "unknown")
           for k in config_keys.split()}
    paths = sorted(str(p.relative_to(build)) for p in build.rglob("*.o")
                   if p.is_file() and not p.is_symlink() and p.parent != build)
    members = set(run("ar", "t", "vmlinux.a", cwd=build).decode().splitlines())
    syms, selected = nm_index(build, paths + ["vmlinux"])
    require(selected and syms.get("shrink_node"), "missing known nm records")
    objects, edges, pointers = {}, [], []
    for path in selected:
        before = sha(build / path)
        def dump(flags):
            return run("objdump", *flags, path, cwd=build).decode(errors="replace")
        edges += [[path, *entry] for entry in branches(dump(["-drw", "--no-show-raw-insn"]))]
        pointers += [[path, *entry] for entry in data_refs(dump(["-t"]), dump(["-r"]))]
        require(before == sha(build / path), "object changed: " + path)
        objects[path] = dict(sha256=before, archive_member=path in members)
    reverse = defaultdict(list)
    for i, e in enumerate(edges):
        if e[5]:
            reverse[base(e[5])].append(i)
    records = {}
    for name in sorted(SEEDS | set(syms) | set(sources)):
        kinds = syms[name]
        defined = [(o, n) for o, n, t in kinds if o != "vmlinux" and t in "tTwW"]
        status = ("exact" if any(n == name for o, n in defined) else
                  "clone-only" if defined else "data" if any(t in "rRdDbB" for o, n, t in kinds)
                  else "no-function-symbol")
        records[name] = dict(source=sources[name], inline_spelling=declared[name], symbols=kinds, object_status=status,
                             incoming=reverse[name], final_text=[n for o, n, t in kinds
                             if o == "vmlinux" and t in "tTwW"])
    routes, tables = scope(ROUTES, TABLES, records, edges, pointers, objects, base)
    annotate(build, run, edges, routes)
    require(sha(manifest) == PIN, "manifest changed")
    for line in manifest.read_text().splitlines():
        digest, path = line.split()
        require(sha(root / path) == digest, "candidate changed: " + path)
    deps = {}
    for path in selected:
        obj = build / path
        cmd = obj.with_name("." + obj.name + ".cmd")
        if cmd.is_file():
            text = cmd.read_text(errors="replace")
            deps[path] = dict(sha256=sha(cmd), mentions=[h for h in files
                              if h.endswith((".h", ".inc")) and h in text])
    for sym, rec in records.items():
        origin = {p for p, _, _ in rec["source"]}
        rec["object_candidates"] = [p for p in selected if p[:-2] + ".c" in origin or
                                    origin.intersection(deps.get(p, {}).get("mentions", []))]
    return dict(routes=routes, tables=tables, command_files=deps, revision=rev, pinned_manifest=PIN, config=cfg, files=files,
                scanned_objects=len(paths), objects=objects, archive_sha256=sha(build / "vmlinux.a"),
                axes={k:v.split() for k,v in AXES.items()}, symbols=records,
                branches=edges, data_relocations=pointers,
                gaps=["no runtime proof", "names are not unique identities",
                      "no-function-symbol cannot distinguish inline/config/dead/folded code",
                      "indirect dispatch and branch-only jmp semantics unresolved",
                      "archive membership is not linked-byte or build provenance proof"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    args = parser.parse_args()
    result = audit(args.root.resolve(strict=True))
    print(json.dumps(result, indent=2, sort_keys=True))
