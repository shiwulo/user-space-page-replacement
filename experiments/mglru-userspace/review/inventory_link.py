"""Cross-check named object branches against the linked x86-64 text."""
from collections import defaultdict
import re

DIRECT = re.compile(r"^\s*([0-9a-f]+):\s+(callq?|jmpq?)\s+([0-9a-f]+)\s+<([^>]+)>\s*$")


def text_index(nm):
    symbols = defaultdict(list)
    for line in nm.splitlines():
        fields = line.split()
        if len(fields) >= 3 and fields[1] in ("t", "T", "w", "W"):
            symbols[fields[0]].append((int(fields[2], 16), int(fields[3], 16) if len(fields) > 3 else 0))
    return symbols


def linked_sites(symbols, source, target, opcode, dump):
    a, b = symbols.get(source, []), symbols.get(target, [])
    if len(a) != 1 or len(b) != 1 or not a[0][1] or not b[0][1]:
        return []
    start, size = a[0]
    sites = []
    for line in dump(start, start + size).splitlines():
        m = DIRECT.fullmatch(line)
        if (m and m[2] == opcode and int(m[3], 16) == b[0][0] and m[4] == target
                and start <= int(m[1], 16) < start + size):
            sites.append(int(m[1], 16) - start)
    return sites


def annotate(build, run, edges, routes):
    symbols = text_index(run("nm", "-P", "-S", "vmlinux", cwd=build).decode())
    cache = {}

    def dump(start, stop):
        if (start, stop) not in cache:
            cache[start, stop] = run("objdump", "-d", "--no-show-raw-insn",
                                     f"--start-address={start:#x}", f"--stop-address={stop:#x}",
                                     "vmlinux", cwd=build).decode()
        return cache[start, stop]

    for group in routes.values():
        for pair in group:
            pair["linked"] = []
            for index in pair["evidence"]:
                _, _, _, source, opcode, target, _ = edges[index]
                offsets = linked_sites(symbols, source, target, opcode, dump)
                if offsets:
                    pair["linked"].append(dict(branch=index, offsets=offsets))
