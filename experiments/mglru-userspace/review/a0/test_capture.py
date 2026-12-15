"""Negative controls using a local guest capture as the baseline."""
import sys
from pathlib import Path
from verify import unpack, verify

raw = Path(sys.argv[1]).read_bytes()
_, files = unpack(raw)
verify(files)
event = 'native_semantic.format'
perf = files['perf'].splitlines(keepends=True)
cases = [
    (event, files[event].replace(b'offset:8;', b'offset:9;', 1)),
    (event, files[event].replace(b'u16 abi_version', b's16 abi_version')),
    (event, files[event].replace(b'size:2;', b'size:3;')),
    (event, files[event].replace(b'signed:0;', b'signed:1;')),
    ('perf', b''.join(perf[:-1])),
    ('perf', b''.join(perf[:-1] + perf[:1])),
    ('online', b'0'),
    ('kprobes.before', b'unexpected'),
]
for key, replacement in cases:
    try:
        verify({**files, key: replacement})
    except ValueError:
        continue
    raise RuntimeError(f'unexpectedly accepted mutation: {key}')
for invalid in (raw + raw, raw.split(b'CAPTURE_END')[0],
                raw.replace(b'  /capture.tar.gz', b'  /wrong-name')):
    try:
        unpack(invalid)
    except ValueError:
        continue
    raise RuntimeError('unexpectedly accepted invalid envelope')
print('Rejected eight content mutations and three invalid envelopes')
