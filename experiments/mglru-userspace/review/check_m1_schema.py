"""Compare committed M1 v1.0 declarations. Run from the repository root.

Usage: python3 experiments/mglru-userspace/review/check_m1_schema.py [revision]
Static source check only. Guest tracefs offsets and runtime events need separate evidence.
"""
import re
import subprocess
import sys


def compare(doc, header):
    common = re.findall(r'(\w+):([us]\d+)', doc.split('before its own fields')[0])
    table = doc.split('```text', 1)[1].split('```', 1)[0]
    rows = re.findall(r'^(\w+): (.*)$', table, re.M)
    blocks = re.findall(r'TRACE_EVENT\((\w+),(.*?)\n\);', header, re.S)
    structs = re.findall(r'struct upager_tp_(\w+) \{(.*?)\};', header, re.S)
    if len(common) != 3 or any(len(x) != 9 for x in (rows, blocks, structs)):
        raise ValueError('expected three shared fields and nine events')
    if not (len(dict(rows)) == 9 and set(dict(rows)) == set(dict(blocks)) == set(dict(structs))):
        raise ValueError('event names differ')
    counts = {}
    for name, line in rows:
        expected = common + [tuple(x.split(':')) for x in line.split()]
        block = dict(blocks)[name]
        fields = [(n, t) for t, n in re.findall(r'__field\((\w+),\s*(\w+)\)', block)]
        payload = [(n, t) for t, n in re.findall(r'(\w+)\s+(\w+);', dict(structs)[name])]
        assigns = re.findall(r'__entry->(\w+)\s*=\s*p->(\w+);', block)
        if fields != expected or payload != expected:
            raise ValueError(f'{name}: field name, type or order differs')
        if f'TP_PROTO(const struct upager_tp_{name} *p)' not in block:
            raise ValueError(f'{name}: prototype differs')
        if assigns != [(n, n) for n, _ in expected]:
            raise ValueError(f'{name}: assignment differs')
        counts[name] = len(fields)
    return counts


def main(revision):
    sha = subprocess.check_output(
        ['git', 'rev-parse', '--verify', '--end-of-options', revision + '^{commit}'],
        text=True).strip()

    def read(path):
        return subprocess.check_output(['git', 'show', sha + ':' + path], text=True)

    doc = read('experiments/mglru-userspace/review/M1-ABI-v1.0.md')
    header = read('include/trace/events/upager.h')
    counts = compare(doc, header)
    print(sha, counts, sum(counts.values()))
    for old, new in [('__field(s32, rc)', '__field(u32, rc)'),
                     ('p->req_id;', 'p->write_id;'), ('__field(u8, reason)', '')]:
        try:
            compare(doc, header.replace(old, new, 1))
        except ValueError as exc:
            print('Rejected in-memory mutation:', exc)
        else:
            raise RuntimeError(f'negative control failed for {old}')


if __name__ == '__main__':
    main(sys.argv[1] if len(sys.argv) > 1 else 'HEAD')
