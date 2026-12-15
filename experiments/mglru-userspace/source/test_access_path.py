# SPDX-License-Identifier: GPL-2.0
"""Synthetic guest and printk lines. No raw dumps or machine identifiers."""
from unittest import TestCase, main
from uuid import UUID

from check_access_path import verify_dump


VERSION = "7.0.14-upager-m1-schema"
BOOT = f"UP_PATH_BOOT {UUID(int=1, version=4)}"
CHARGE = ("try_to_free_mem_cgroup_pages", "try_charge_memcg", "charge_memcg",
          "__mem_cgroup_charge", "folio_prealloc", "__handle_mm_fault",
          "handle_mm_fault", "do_user_addr_fault", "exc_page_fault", "asm_exc_page_fault")
DIRECT = ("shrink_lruvec", "shrink_node", "do_try_to_free_pages", *CHARGE)
STACKS = {
    "arm": ("ub_ring_ioctl", "__x64_sys_ioctl", "x64_sys_call", "do_syscall_64",
            "entry_SYSCALL_64_after_hwframe"),
    "claim": ("ub_ring_reclaim", *DIRECT),
    "direct": DIRECT,
    "charge": CHARGE,
}


def fixture():
    serial = [BOOT, f"BATCH_BOOT {VERSION}", "START access-tie-cold0"]
    dump = [BOOT, f"Linux version {VERSION} (synthetic)",
            "Kernel command line: console=ttyS0 upager_reclaim_trace=1",
            "vmscan: UP_PATH enabled=1 limit=16"]
    for sample in (1, 2):
        epoch = sample + 2
        first = 8192 + (sample - 1) * 32
        slots = ",".join(str(first + i) for i in range(32))
        serial.append(f"MGLRU_RINGD_DONE status=ok code=0 epoch={epoch} count=32 slots={slots} "
                      "isolated=0xffffffff pageout=0x00000000 reclaimed=0xffffffff "
                      "recent=0x00000000 confirmed=32 rejected=0 reason=charge")
        events = {
            "arm": "op=118 posted=1 rc=0",
            "claim": (f"bg=0 anon=0 seq={epoch} index=0 run=0 count=32 rc=0 scanned=32 "
                      "isolated=ffffffff recent=00000000 sent=00000000 freed=ffffffff budget=0"),
            "direct": "prior=0 goal=32 freed=32 satisfied=1",
            "charge": "request=1 goal=32 returned=32",
        }
        for route, fields in events.items():
            frames = STACKS[route]
            dump.append(f"vmscan: UP_PATH fn={frames[0]} sample={sample} route={route} {fields}")
            if sample == 1:
                dump.extend(["Call Trace:", " <TASK>", " dump_stack_lvl+0x1/0x10",
                             " dump_stack+0x1/0x10", " ? unrelated+0x1/0x10"])
                dump.extend(f" {fn}+0x1/0x10" for fn in frames)
                dump.append(" </TASK>")
    serial.extend(["END access-tie-cold0 0", "BATCH_COMPLETE failed=0", "reboot: Power down"])
    dump.append("UP_ACCESS_END")
    return serial, dump


class AccessPath(TestCase):
    def reject(self, changes, *, guest=False):
        for before, after in changes:
            with self.subTest(change=(before, after)):
                serial, dump = fixture()
                lines = serial if guest else dump
                index = next(i for i, line in enumerate(lines) if before in line)
                lines[index] = lines[index].replace(before, after, 1)
                with self.assertRaises(ValueError):
                    verify_dump(serial, dump)

    def test_two_claims(self):
        self.assertEqual(verify_dump(*fixture()), BOOT)

    def test_arm_during_charge_stack(self):
        serial, dump = fixture()
        pos = next(i for i, row in enumerate(dump) if "sample=2 route=arm" in row)
        dump[pos - 1], dump[pos] = dump[pos], dump[pos - 1]
        self.assertEqual(verify_dump(serial, dump), BOOT)
        for bad in (dump[:pos] + dump[pos + 1:], dump[:pos] + ["Call Trace:"] + dump[pos:],
                    dump[:pos] + [dump[pos + 1], dump[pos]] + dump[pos + 2:],
                    dump[:pos - 1] + [dump[pos - 1].replace("posted=1", "posted=0")] + dump[pos:]):
            with self.assertRaises(ValueError):
                verify_dump(serial, bad)

    def test_boot_identity(self):
        serial, dump = fixture()
        for a, b in [(serial[1:], dump), (serial, dump[1:]),
                     ([BOOT, *serial], dump), (serial, [BOOT, *dump])]:
            with self.assertRaises(ValueError):
                verify_dump(a, b)
        self.reject([(BOOT, f"UP_PATH_BOOT {UUID(int=2, version=4)}"),
                     ("upager_reclaim_trace=1", "upager_reclaim_trace=0"),
                     ("upager_reclaim_trace=1", "upager_reclaim_trace=1 upager_reclaim_trace=0"),
                     ("enabled=1", "enabled=0"), (VERSION, "other-kernel")])

    def test_truncated_or_repeated(self):
        serial, dump = fixture()
        for bad in (dump[:-1], dump[:-2] + dump[-1:], dump + dump[-1:],
                    dump[:-1] + dump[-2:], dump[:-1] + dump,
                    dump[:-1] + ["Call Trace:", " <TASK>", " </TASK>", dump[-1]],
                    dump[:-1] + ["messages dropped", dump[-1]]):
            with self.assertRaises(ValueError):
                verify_dump(serial, bad)
        with self.assertRaises(ValueError):
            verify_dump(serial[:4] + serial[3:], dump)

    def test_claim_identity_and_sample(self):
        self.reject([("seq=3", "seq=4"), ("seq=4", "seq=5"),
                     ("sample=2 route=claim", "sample=1 route=claim"),
                     ("sample=2 route=arm", "sample=3 route=arm"),
                     ("posted=1", "posted=0"), ("scanned=32", "scanned=31"),
                     ("bg=0", "bg=1"), ("anon=0", "anon=1")])
        self.reject([("epoch=4", "epoch=3"), ("code=0", "code=1")], guest=True)

    def test_masks(self):
        self.reject([("isolated=ffffffff", "isolated=fffffffe"),
                     ("freed=ffffffff", "freed=7fffffff"),
                     ("recent=00000000", "recent=00000001"),
                     ("sent=00000000", "sent=00000001")])
        self.reject([("reclaimed=0xffffffff", "reclaimed=0xfffffffe"),
                     ("pageout=0x00000000", "pageout=0x00000001")], guest=True)

    def test_direct_and_charge(self):
        self.reject([("prior=0", "prior=1"), ("goal=32 freed=32", "goal=32 freed=31"),
                     ("satisfied=1", "satisfied=0"), ("returned=32", "returned=31"),
                     ("request=1", "request=2"), ("goal=32 returned", "goal=64 returned")])
        for left in ("arm", "claim", "direct"):
            serial, dump = fixture()
            i = next(n for n, line in enumerate(dump) if f"sample=2 route={left} " in line)
            dump[i], dump[i + 1] = dump[i + 1], dump[i]
            with self.subTest(left=left), self.assertRaises(ValueError):
                verify_dump(serial, dump)

    def test_unreliable_stack(self):
        # A guessed frame or an adjacent trace cannot supply the required caller.
        self.reject([(" ub_ring_reclaim+", " ? ub_ring_reclaim+"),
                     (" handle_mm_fault+", " ? handle_mm_fault+"),
                     (" try_charge_memcg+", " ? try_charge_memcg+"),
                     (" shrink_lruvec+", " seq_read_iter+"),
                     (" </TASK>", "")])


if __name__ == "__main__":
    main()
