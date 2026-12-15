"""Read one existing guest serial capture. Never issue an acceptance verdict."""
import argparse
import hashlib
import json
import re
from pathlib import Path


def require(ok, label):
    if not ok:
        raise ValueError(label)


def rows(lines, tag):
    out = []
    for line in lines:
        if line.startswith(tag + ' '):
            pairs = re.findall(r'(\w+)=([^\s]+)', line)
            require(len(pairs) == len(dict(pairs)), 'duplicate key: ' + tag)
            out.append(dict(pairs))
    return out


def one(items, label):
    require(len(items) == 1, 'expected exactly one ' + label)
    return items[0]


def ns(t):
    require(re.fullmatch(r'\d+\.\d{9}', t), 'clock precision')
    seconds, fraction = t.split('.')
    return int(seconds) * 10**9 + int(fraction)


def late(lines):
    require(not rows(lines, 'ROOT_STATUS'), 'foreign capture')
    boot = one(rows(lines, 'F1_COLLECTOR_CONFIRM'), 'boot')
    require(boot['run_id'] and boot['boot_id'], 'missing provenance')
    call = one(rows(lines, 'ESTALE_SYSCALL'), 'syscall')
    require(call['clock'] == 'monotonic' and call['before_ok'] == call['after_ok'] == '1'
            and call['errno'] == '116' and call['rc'] == '-1', 'not timed ESTALE')
    key = ('write', 'req', 'epoch')
    target = tuple(call['out_' + k] for k in key)
    require(all(int(k) > 0 for k in target), 'unattributed reply')

    def match(tag):
        return one([r for r in rows(lines, tag) if tuple(r[k] for k in key) == target], tag)

    submit, drop, end = map(match, ('ABORT_SUBMIT', 'ABORT_DROP', 'ABORT_COMPLETE'))
    require(submit['abi'] == end['abi'] == '1' and submit['phase'] == end['phase'] == '2',
            'ABI or phase mismatch')
    require(drop['ctx'] == '1' and drop['rx_req'] == target[1] and
            drop['rx_epoch'] == target[2] and drop['slot'] == call['out_slot'],
            'incoming tuple mismatch')
    require(drop['reason'] == '1' and end['terminal'] == '7' and
            end['reply_consumed'] == '0' and end['selected_slot'] == '-1',
            'not LATE with exhausted budget')
    deadline = int(submit['effective_ns'])
    require(deadline == int(submit['budget_ns']) <= int(submit['round_ns']),
            'wrong effective deadline')
    before, after = ns(call['before']), ns(call['after'])
    stamp = int(drop['ts_ns'])
    require(int(submit['ts_ns']) <= deadline <= before <= stamp <= after and
            int(end['ts_ns']) >= deadline, 'inconsistent event times')
    tail = one(rows(lines, 'ABORT_TAIL'), 'abort tail')
    require(one(rows(lines, 'F1_TIMEOUT_AFTER'), 'end')['non_acceptance'] == '1',
            'not the diagnostic format')
    return dict(tuple=target, reason='LATE', terminal='WRITE_BUDGET_EXHAUSTED',
                before_minus_deadline_ns=before-deadline, syscall_interval_ns=after-before,
                drop_minus_deadline_ns=stamp-deadline, loss=tail['loss'], s1=tail['s1'])


def root(lines):
    require(not rows(lines, 'F1_COLLECTOR_CONFIRM'), 'foreign capture')
    one(rows(lines, 'ROOT_STATUS'), 'root boot')
    boundaries = [x for x in lines if x.startswith(('ROOT_CASE_BEGIN=', 'ROOT_CASE_END='))]
    require(boundaries == ['ROOT_CASE_BEGIN=0', 'ROOT_CASE_END=0',
                           'ROOT_CASE_BEGIN=1', 'ROOT_CASE_END=1'], 'case boundaries')
    results = []
    for cpu in (0, 1):
        data = lines[lines.index(f'ROOT_CASE_BEGIN={cpu}'):lines.index(f'ROOT_CASE_END={cpu}')]
        fixture = one(rows(data, 'A1_FIXTURE'), 'fixture')
        require(fixture['cpu'] == str(cpu) and fixture['data_ok'] == '1' and
                fixture['write_errno'] == fixture['oom_kill_delta'] ==
                fixture['pgscan_kswapd_delta'] == '0' and int(fixture['swapped']) > 0 and
                int(fixture['pgsteal_anon_delta']) > 0 and 'ROOT_FIXTURE_RC=0' in data,
                'fixture outcome')
        require([x for x in data if x.startswith('ROOT_TRACE_CPU=')] ==
                ['ROOT_TRACE_CPU=0', 'ROOT_TRACE_CPU=1'], 'trace CPU stats')
        for label in ('overrun', 'commit overrun', 'dropped events'):
            require([x for x in data if x.startswith(label + ':')] == [label + ': 0'] * 2,
                    'trace loss or missing stats')
        marks = [one([i for i, x in enumerate(data) if x.endswith('tracing_mark_write: ' + m)], m)
                 for m in ('A1_ADMIN', 'A1_SWAP_REFAULT')]
        events = [x for x in data[marks[0]+1:marks[1]] if 'native_semantic:' in x]
        require(events, 'missing semantic event')
        for event in events:
            require(f'[{cpu:03d}]' in event and event.endswith(
                'native_semantic: abi_version=1 ctx_class=5 write_id=0 memcg_id=1 '
                'native_semantic_id=1 action=1'), 'unexpected CPU, context or semantic event')
        results.append(dict(cpu=cpu, direct_id1_enter=len(events), swapped=int(fixture['swapped'])))
    return results


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=['late', 'root'])
    parser.add_argument('capture', type=Path)
    args = parser.parse_args()
    raw = args.capture.read_bytes()
    try:
        result = {'late': late, 'root': root}[args.mode](raw.decode().splitlines())
    except (KeyError, ValueError) as exc:
        parser.error(f'inconclusive: {exc}')
    print(json.dumps(dict(sha256=hashlib.sha256(raw).hexdigest(), diagnostic=result,
                          formal_acceptance=False), indent=2))
