"""Offline G78 audit. Output contains metadata only; retain locally."""
import argparse
from functools import lru_cache
import json
from pathlib import Path
import re

import check_inventory as inv
from inventory_link import text_index

VM = "mm/vmscan.o"
WS = "mm/workingset.o"
PA = "mm/page_alloc.o"
TRACE = "__SCT__tp_func_native_semantic"
CAPS = "lru_gen_caps"
TP = "__tracepoint_native_semantic"
OWNER = {
    "workingset_eviction": (WS, "upager_native"),
    "workingset_refault": (WS, "upager_native"),
    "shrink_node": (VM, "upager_native"),
    "balance_pgdat": (VM, "upager_native"),
    "lru_gen_seq_write": (VM, "try_to_inc_max_seq", "evict_folios"),
    "do_try_to_free_pages": (VM, "shrink_node"),
    "shrink_lruvec": (VM, "up_classic_reclaim"),
    "__alloc_pages_slowpath": (PA, "try_to_free_pages"),
}
HINTS = {
    "workingset": ["workingset_eviction", "workingset_refault"],
    "kswapd": ["balance_pgdat"], "classic": ["shrink_lruvec"],
    "allocator": ["__alloc_pages_slowpath"], "common": ["do_try_to_free_pages", "shrink_node"],
}
PP = re.compile(r"^\s*#\s*(ifdef|ifndef|if|elif|else|endif)\b(.*)")
FUNC = re.compile(r"(?m)^\w[\w \t*]*?\b(\w+)\s*\([^;{}]*?\)\s*\{")
INST = re.compile(r"^\s*([0-9a-f]+):\s+(\S+)\s*(.*)$")
REL = re.compile(r"\s+[0-9a-f]+:\s+R_X86_64_(\w+)\s+(\S+)")
DEBUG = re.compile(r"\[\s*\d+\]\s+(\.(?:z?debug\w*|gnu_debug\w*|BTF(?:\.\w+)?|"
                   r"static_call_sites)|__jump_table)\s+")


def declarations(text, names):
    """Only track lexical guards, not preprocessor evaluation."""
    clean = inv.COMMENT.sub(lambda m: re.sub(r"[^\n]", " ", m[0]), text)
    defs = {clean.count("\n", 0, m.start(1)) + 1: m[1] for m in FUNC.finditer(clean)}
    stack, current = [], None
    for line_no, line in enumerate(clean.splitlines(), 1):
        pp = PP.match(line)
        if pp:
            op, cond = pp.groups()
            tokens = re.findall(r"\bCONFIG_\w+", cond)
            if op in ("if", "ifdef", "ifndef"):
                stack.append((op, tokens))
            elif stack and op == "endif":
                stack.pop()
            elif stack:
                stack[-1] = (op, tokens or stack[-1][1])
        if line_no in defs:
            current = defs[line_no]
            if current in names:
                yield dict(kind="decl", name=current, line=line_no, guards=list(stack))
        for m in re.finditer(r"\bupager_native\([^;]*?,\s*(\d+),\s*(\d+),\s*(UPCTX_\w+)\)", line):
            yield dict(kind="marker", name=current, line=line_no, event_id=int(m[1]),
                       action=int(m[2]), context=m[3])
        if line.startswith("}"):
            current = None


def immediates(rows):
    # A lexical window, deliberately not a control-flow or ABI proof.
    result = {}
    for _, op, operands in reversed(rows[-8:]):
        if op not in ("mov", "movl", "movq", "xor", "lea"):
            break
        dest = operands.split("#")[0].strip().split(",")[-1]
        if dest not in ("%esi", "%edx", "%ecx", "%rsi", "%rdx", "%rcx"):
            continue
        reg = dest[-2:]
        m = re.fullmatch(r"\$(0x[0-9a-f]+),%e(?:si|dx|cx)", operands.strip())
        result.setdefault(reg, int(m[1], 16) if m else None)
    return {k: v for k, v in result.items() if v is not None}


def instructions(text, start, size, linked):
    """GNU objdump -drw --no-show-raw-insn. Record only in-range sites."""
    rows = []
    for line in text.splitlines():
        m = INST.match(line)
        if not m or not start <= int(m[1], 16) < start + size:
            continue
        pc, op, arg = int(m[1], 16), m[2], m[3]
        reloc = REL.search(arg)
        sym = re.search(r"<([^+>]+)(?:\+0x[0-9a-f]+)?>", arg)
        if reloc:
            name = re.split(r"[+-]", reloc[2])[0]
        elif sym:
            name = sym[1]
        else:
            name = None
        branch = op in ("call", "callq", "jmp", "jmpq") and not arg.startswith("*")
        if branch and (reloc or re.fullmatch(r"[0-9a-f]+\s+<[^+>]+>", arg.strip())):
            target = int(arg.split()[0], 16) if linked else None
            yield dict(offset=pc - start, op=op, name=name, address=target,
                       constants=immediates(rows) if inv.base(name) == "upager_native" else {})
        elif name in (CAPS, TP):
            yield dict(offset=pc - start, op=op, name=name, address=None, constants={})
        rows.append((pc, op, arg))


def correlate(obj_rows, final_rows, symbols, wanted):
    for row in obj_rows:
        name = row["name"]
        if not name or inv.base(name) not in wanted:
            continue
        exact = [e for e in final_rows if all(row[k] == e[k] for k in ("name", "op", "offset"))]
        if name not in (CAPS, TP):
            targets = symbols.get(name, [])
            exact = [e for e in exact if len(targets) == 1 and e["address"] == targets[0][0]]
        yield dict(offset=row["offset"], name=name, op=row["op"], linked=len(exact) == 1,
                   immediate_hint=row["constants"] if len(exact) == 1 and
                   row["constants"] == exact[0]["constants"] else {})


def extract(root, original):
    build = root / "build"
    def run(*cmd):
        return inv.run(*cmd, cwd=build).decode(errors="replace")
    @lru_cache(None)
    def index(obj):
        return text_index(run("nm", "-P", "-S", obj))
    @lru_cache(None)
    def body(obj, fn):
        locations = index(obj).get(fn, [])
        if len(locations) != 1 or not locations[0][1]:
            return []
        start, size = locations[0]
        args = ("objdump", "-dw" if obj == "vmlinux" else "-drw", "--no-show-raw-insn",
                f"--start-address={start:#x}", f"--stop-address={start + size:#x}")
        # Restrict ET_REL to .text. Other sections can share address zero.
        if obj != "vmlinux":
            args += ("-j", ".text")
        return list(instructions(run(*args, obj), start, size, obj == "vmlinux"))

    scopes = [dict(axis=axis, caller=p["caller"], target=p["target"], gap=p["reason"])
              for axis, group in original["routes"].items() for p in group if not p["evidence"]]
    inv.require(len(scopes) == 21, "baseline changed; re-review edge list")
    names = {s[k][1] for s in scopes for k in ("caller", "target")} | set(OWNER)
    source = []
    pins = {path: digest for digest, path in
            (line.split() for line in (root / "fingerprints.sha256").read_text().splitlines())}
    for path in ("mm/workingset.c", "mm/vmscan.c", "mm/page_alloc.c", "mm/internal.h",
                 "mm/upager_lab.inc", "mm/upager_semantic.h"):
        local = root / "linux" / path
        inv.require(inv.sha(local) == original["files"].get(path, pins.get("linux/" + path)), "source changed")
        for decl in declarations(local.read_text(), names):
            source.append(dict(path=path, **decl))
    metadata = {}
    for obj in (PA, VM, WS, "vmlinux", "vmlinux.o", "vmlinux.unstripped"):
        if not (build / obj).is_file():
            metadata[obj] = None
            continue
        digest = inv.sha(build / obj)
        if obj in original["objects"]:
            inv.require(original["objects"][obj]["sha256"] == digest, "object mismatch")
        metadata[obj] = dict(sha256=digest, sections=sorted(set(DEBUG.findall(run("readelf", "-SW", obj)))))
    evidence = {}
    for owner, (obj, *targets) in OWNER.items():
        keys = [n for n in index(obj) if inv.base(n) == owner and not n.endswith(".cold")]
        for fn in keys:
            evidence[fn] = dict(object=obj, sites=list(correlate(
                body(obj, fn), body("vmlinux", fn), index("vmlinux"), set(targets) | {CAPS})))
    for obj in (VM, WS):
        for fn in index(obj):
            if inv.base(fn) == "upager_native":
                evidence[fn] = dict(object=obj, sites=list(correlate(
                    body(obj, fn), body("vmlinux", fn), index("vmlinux"), {TP, TRACE})))
    for s in scopes:
        pair = {s[k][1] for k in ("caller", "target")}
        hints = HINTS.get(s["axis"], [])
        if s["axis"] == "native":
            hints = (["balance_pgdat"] if "lru_gen_age_node" in pair else
                     ["shrink_node"] if "lru_gen_shrink_node" in pair else ["lru_gen_seq_write"])
        if s["axis"] == "workingset":
            hints = [s["caller"][1]]
        s["context"] = [f for f in evidence if inv.base(f) in hints]
        s["declarations"] = [i for i, row in enumerate(source) if row["name"] in pair]
        s["verdict"] = "inline-not-established"
    for name, rec in metadata.items():
        if rec:
            inv.require(inv.sha(build / name) == rec["sha256"], "ELF changed during audit")
    config = (build / ".config").read_text().splitlines()
    extra = {k: ("y" if f"CONFIG_{k}=y" in config else
                 "n" if f"# CONFIG_{k} is not set" in config else "unknown")
             for k in ("SYSFS", "HAVE_STATIC_CALL", "JUMP_LABEL", "DEBUG_INFO_BTF")}
    deps = {o: original["command_files"][o] for o in (VM, WS, PA)}
    for o, rec in deps.items():
        path = build / o
        cmd = path.with_name("." + path.name + ".cmd")
        inv.require(inv.sha(cmd) == rec["sha256"], "command changed")
        cmd_text = cmd.read_text()
        rec["specific_mentions"] = [h for h in ("mm/upager_semantic.h", "include/trace/events/upager.h",
                                                  "mm/upager_lab.inc", "include/linux/mm_inline.h",
                                                  "mm/internal.h", "include/linux/swap.h")
                                  if re.search(r"(?:^|[/\s])" + re.escape(h) + r"(?=\s|$)", cmd_text)]
    helpers = {}
    for f, entry in evidence.items():
        if inv.base(f) == "upager_native":
            helpers[f] = dict(helper_object=entry["object"], clone=(f != "upager_native"),
                              has_linked_trampoline=any(e["linked"] and e["name"] == TRACE for e in entry["sites"]))
    markers = []
    for i, ref in enumerate(source):
        if ref["kind"] != "marker":
            continue
        for owner, block in evidence.items():
            if block["object"][:-2] + ".c" != ref["path"]:
                continue
            for j, event in enumerate(block["sites"]):
                helper = helpers.get(event["name"])
                hint = event["immediate_hint"]
                if (not helper or helper["helper_object"] != block["object"] or
                        not helper["has_linked_trampoline"] or not event["linked"] or
                        hint.get("si") != ref["event_id"]):
                    continue
                if helper["clone"]:
                    strength = "clone-id-hint-only"
                elif hint.get("dx") == ref["action"]:
                    strength = "id-and-action-hints"
                else:
                    continue
                markers.append(dict(source_index=i, caller=owner, site_index=j, hint=strength))
    inv.require(inv.sha(root / "fingerprints.sha256") == inv.PIN, "manifest changed")
    for path, digest in pins.items():
        inv.require(inv.sha(root / path) == digest, "candidate changed")

    return dict(manifest=original["pinned_manifest"], revision=original["revision"],
                config={**original["config"], **extra}, markers=markers, elf=metadata, dependencies=deps, source=source,
                evidence=evidence, gaps=scopes,
                limitations=["No inline conclusion, execution claim, or gate decision",
                             "Immediate hints are not interprocedural argument or dataflow proof",
                             "Lexical declarations and command mentions are not active code proof",
                             "Pointers to other compiled owners do not restore omitted source edges"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    args = parser.parse_args()
    root = args.root.resolve(strict=True)
    print(json.dumps(extract(root, inv.audit(root)), indent=2, sort_keys=True))
