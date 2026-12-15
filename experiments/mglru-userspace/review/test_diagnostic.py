"""Synthetic negative controls for the two diagnostic capture formats."""
import unittest

from check_diagnostic import late, root

LATE = """F1_COLLECTOR_CONFIRM run_id=r boot_id=b
ESTALE_SYSCALL clock=monotonic before_ok=1 after_ok=1 before=0.000000120 after=0.000000130 rc=-1 errno=116 out_write=1 out_req=7 out_epoch=7 out_slot=0
ABORT_SUBMIT write=1 req=7 epoch=7 abi=1 phase=2 ts_ns=80 effective_ns=100 budget_ns=100 round_ns=200
ABORT_DROP write=1 req=7 epoch=7 ctx=1 rx_req=7 rx_epoch=7 slot=0 reason=1 ts_ns=125
ABORT_COMPLETE write=1 req=7 epoch=7 abi=1 phase=2 terminal=7 reply_consumed=0 selected_slot=-1 ts_ns=150
ABORT_TAIL loss=unknown s1=not_asserted
F1_TIMEOUT_AFTER non_acceptance=1
"""
CASE = """ROOT_CASE_BEGIN={c}
A1_FIXTURE cpu={c} write_errno=0 oom_kill_delta=0 data_ok=1 swapped=1 pgsteal_anon_delta=2 pgscan_kswapd_delta=0
ROOT_FIXTURE_RC=0
tracing_mark_write: A1_ADMIN
[00{c}] native_semantic: abi_version=1 ctx_class=5 write_id=0 memcg_id=1 native_semantic_id=1 action=1
tracing_mark_write: A1_SWAP_REFAULT
ROOT_TRACE_CPU=0
overrun: 0
commit overrun: 0
dropped events: 0
ROOT_TRACE_CPU=1
overrun: 0
commit overrun: 0
dropped events: 0
ROOT_CASE_END={c}
"""
ROOT = 'ROOT_STATUS kernel=test\n' + CASE.format(c=0) + CASE.format(c=1)


class DiagnosticChecks(unittest.TestCase):
    def test_late(self):
        self.assertEqual(late(LATE.splitlines())['before_minus_deadline_ns'], 20)
        for old, new in [('rx_req=7', 'rx_req=9'), ('rx_epoch=7', 'rx_epoch=8'),
                         ('clock=monotonic', 'clock=local'), ('reason=1', 'reason=2'),
                         ('terminal=7', 'terminal=6'), ('ts_ns=125', 'ts_ns=131'),
                         ('budget_ns=100', 'budget_ns=150'), ('ABORT_DROP', 'MISSING'),
                         ('reply_consumed=0', 'reply_consumed=1')]:
            with self.subTest(old=old), self.assertRaises(ValueError):
                late(LATE.replace(old, new).splitlines())

    def test_root(self):
        self.assertEqual([r['direct_id1_enter'] for r in root(ROOT.splitlines())], [1, 1])
        for old, new in [('[001]', '[000]'), ('ctx_class=5', 'ctx_class=4'),
                         ('native_semantic_id=1', 'native_semantic_id=2'),
                         ('overrun: 0', 'overrun: 1'), ('data_ok=1', 'data_ok=0'),
                         ('ROOT_TRACE_CPU=1', 'ROOT_TRACE_CPU=0'),
                         ('pgscan_kswapd_delta=0', 'pgscan_kswapd_delta=1')]:
            with self.subTest(old=old), self.assertRaises(ValueError):
                root(ROOT.replace(old, new, 1).splitlines())

    def test_mixed_capture(self):
        for parser, data in ((root, ROOT), (late, LATE)):
            with self.assertRaises(ValueError):
                parser((data + data).splitlines())


if __name__ == '__main__':
    unittest.main()
