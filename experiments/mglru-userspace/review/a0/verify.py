"""Validate a capture produced by a0/init. Print a private-address-free summary."""
import base64
import gzip
import hashlib
import io
import json
import re
import sys
import tarfile
from pathlib import Path


def require(ok, message):
    if not ok:
        raise ValueError(message)


def schema():
    doc = Path(__file__).resolve().parents[1].joinpath('M1-ABI-v1.0.md').read_text()
    common = re.findall(r'(\w+:[us]\d+)', doc.split('before its own fields')[0])
    table = doc.split('```text')[1].split('```')[0]
    events = {}
    for event, tail in re.findall(r'^(\w+): (.*)$', table, re.M):
        offset = 8  # x86-64 trace_entry common header
        fields = []
        for item in common + tail.split():
            name, kind = item.split(':')
            size = int(kind[1:]) // 8
            offset = (offset + size - 1) // size * size
            fields.append((name, kind, offset, size, int(kind[0] == 's')))
            offset += size
        events[event] = fields
    require(len(events) == 9 and sum(map(len, events.values())) == 81, 'bad ABI document')
    return events


def unpack(raw):
    data = raw.replace(b'\r', b'')
    require(data.count(b'CAPTURE_BEGIN\n') == data.count(b'CAPTURE_END\n') == 1,
            'expected a single complete capture')
    before, payload = data.split(b'CAPTURE_BEGIN\n')
    blob = base64.b64decode(payload.split(b'CAPTURE_END\n')[0].replace(b'\n', b''), validate=True)
    digest = hashlib.sha256(blob).hexdigest()
    require(before.endswith((digest + '  /capture.tar.gz\n').encode()), 'guest digest mismatch')
    result = {}
    with tarfile.open(fileobj=io.BytesIO(blob), mode='r:gz') as archive:
        for member in archive:
            if member.isdir():
                continue
            name = member.name.removeprefix('./')
            require(member.isfile() and '/' not in name and name not in result, 'bad member')
            result[name] = archive.extractfile(member).read()
    return digest, result


def verify(files):
    def text(name):
        return files[name].decode().strip()

    for name in ('online', 'possible', 'present'):
        require(text(name) == '0-1', name)
    require(text('boot_id') and text('release'), 'missing boot metadata')
    require(not files['kprobes.before'] and not files['kprobes.after'], 'unexpected kprobes')
    require(text('bpf_stats_enabled') in ('0', '1'), 'invalid sysctl')
    table = {}
    for event, expected in schema().items():
        event_id = int(text(event + '.id'))
        fmt = text(event + '.format')
        require(event_id > 0 and event_id not in table and
                fmt.startswith(f'name: {event}\nID: {event_id}\nformat:\n'), event)
        actual = []
        for line in fmt.splitlines():
            if not line.strip().startswith('field:'):
                continue
            match = re.fullmatch(r'field:(.+) (\w+);\s+offset:(\d+);\s+size:(\d+);\s+signed:([01]);',
                                 line.strip())
            require(match, event + ': malformed field')
            kind, name, offset, size, signed = match.groups()
            if not name.startswith('common_'):
                actual.append((name, kind, int(offset), int(size), int(signed)))
        require(actual == expected, event + ': layout differs')
        table[event_id] = [event, len(actual)]
    perf = {}
    for line in text('perf').splitlines():
        m = re.fullmatch(r'event=(\d+) cpu=([01]) id=(\d+)', line)
        require(m, 'malformed perf record')
        event, cpu, identity = map(int, m.groups())
        require((event, cpu) not in perf and identity > 0 and identity not in perf.values(),
                'duplicate or invalid perf identity')
        perf[event, cpu] = identity
    require(set(perf) == {(e, c) for e in table for c in (0, 1)}, 'perf coverage')
    names = {'lru_gen_shrink_lruvec', 'evict_folios', 'try_to_inc_max_seq',
             'lru_gen_look_around', 'lru_gen_migrate_mm', 'mem_cgroup_css_offline',
             'uptime_proc_show'}
    filters = {line.split()[0] for line in text('available_filter_functions').splitlines() if line}
    symbols = {line.split()[2] for line in text('kallsyms').splitlines() if len(line.split()) >= 3}
    return dict(events=table, perf_opens=len(perf), release=text('release'),
                config_sha256=hashlib.sha256(gzip.decompress(files['config.gz'])).hexdigest(),
                boot_id_sha256=hashlib.sha256(files['boot_id']).hexdigest(),
                sysctl=text('bpf_stats_enabled'), missing_symbols=sorted(names - (symbols & filters)))


if __name__ == '__main__':
    digest, files = unpack(Path(sys.argv[1]).read_bytes())
    print(json.dumps(dict(capture_sha256=digest, **verify(files)), indent=2))
