# SPDX-License-Identifier: GPL-2.0
"""Synthetic x86 charge records and invalid joins without guest log dependencies."""
from unittest import TestCase, main

from check_charge_decision import verify_charge

FAULT = ("try_charge_memcg charge_memcg __mem_cgroup_charge folio_prealloc __handle_mm_fault "
         "handle_mm_fault do_user_addr_fault exc_page_fault asm_exc_page_fault")
RETURN = "try_to_free_mem_cgroup_pages " + FAULT
DIRECT = "shrink_lruvec shrink_node do_try_to_free_pages " + RETURN
CLAIM = "ub_ring_reclaim " + DIRECT
ARM = "ub_ring_ioctl __x64_sys_ioctl x64_sys_call do_syscall_64 entry_SYSCALL_64_after_hwframe"
RING = "vmscan: UP_CHARGE ring sample="
PATH = "vmscan: UP_PATH fn="


def stack(frames):
    who = "78 Comm: upager-ringd" if frames == ARM else "72 Comm: regular-live"
    return [f"CPU: 0 UID: 0 PID: {who} Not tainted synthetic #2",
            "Call Trace:", " <TASK>", " ? uncertain+0x1/0x10",
            *(f" {name}+0x1/0x10" for name in ("dump_stack_lvl dump_stack " + frames).split()),
            *(name + ": 01" for name in "RIP Code RSP RAX RDX RBP R10 R13".split()), " </TASK>"]


def fixture(mode="late", cold=0, outcome="charged", misses=2):
    recent, freed = dict(late=(0xffffffe0, 31), flip=(0xffffffff, 0),
                         renew=(0, 0xffffffff), empty=(0, 0))[mode]
    user = freed.bit_count()
    scan, steal = (32, 32) if mode == "renew" else (49, 39)
    lines = ["Kernel command line: upager_charge_trace=1 upager_reclaim_trace=1",
             "vmscan: UP_PATH enabled=1 limit=16"]
    owner = "tid=72 cgid=80"

    def ring(n, op, seq):
        lines.append(RING + f"{n} tid=78 cgid=80 op={op} seq={seq} rc=0")

    for n in range(1, 4):
        ring(n, 115, n)
    lines.append(PATH + "ub_ring_ioctl sample=1 route=arm op=118 posted=1 rc=0")
    lines.extend(stack(ARM))
    ring(4, 118, 3)
    lines.append(f"UP_DECISION mode={mode} cold={cold} cgid=80 tid=72")
    if mode in ("renew", "empty"):
        ring(5, 119, 3)
        ring(6, 115, 4)
        if mode == "renew":
            lines.append(PATH + "ub_ring_ioctl sample=2 route=arm op=118 posted=1 rc=0")
            ring(7, 118, 4)
    if mode != "empty":
        epoch = 4 if mode == "renew" else 3
        lines.append(PATH + f"ub_ring_reclaim sample=1 route=claim bg=0 anon=0 seq={epoch} "
                     f"index=0 run=0 count=32 rc=0 scanned={user} isolated={freed:08x} "
                     f"recent={recent:08x} sent=00000000 freed={freed:08x} budget=0")
        lines.extend(stack(CLAIM))
        lines.append(PATH + f"shrink_lruvec sample=1 route=direct prior=0 goal=32 freed={user} "
                     f"satisfied={int(mode == 'renew')}")
        lines.extend(stack(DIRECT))
    if mode != "renew":
        for m in range(1, misses + 1):
            n = m if mode == "empty" else m + 1
            lines.append(PATH + f"ub_ring_reclaim sample={m} route=miss gate=empty take=0")
            if m == 1:
                lines.extend(stack(CLAIM))
            lines.append(PATH + f"shrink_lruvec sample={n} route=direct prior={user + m - 1} "
                         "goal=32 freed=0 satisfied=0")
            if n == 1:
                lines.extend(stack(DIRECT))
    lines.append(PATH + "try_to_free_mem_cgroup_pages sample=1 route=charge request=1 "
                 f"goal=32 returned={steal}")
    lines.extend(stack(RETURN))
    lines.append(f"vmscan: UP_CHARGE inactive sample=1 {owner} scan={scan-user} steal={steal-user} "
                 f"reclaimed={steal} returned={steal}")
    lines.append(f"UP_CHARGE branch sample=1 prev=0 {owner} pages=1 returned={steal} "
                 "margin=7 action=margin")
    lines.extend(stack("upager_charge_branch " + FAULT))
    lines.append(f"UP_CHARGE end sample=1 {owner} result={outcome}")
    return lines, (mode, cold, 80, recent, freed, scan, steal)


class ChargeDecision(TestCase):
    def test_modes(self):
        for mode, misses, scans, steals in (("late", 2, 44, 34), ("flip", 2, 49, 39),
                                            ("renew", 0, 0, 0), ("empty", 2, 49, 39)):
            for cold, result in ((0, "stock"), (1, "charged")):
                lines, args = fixture(mode, cold, result)
                self.assertEqual(verify_charge(lines, *args), dict(misses=misses, outcome=result,
                                 native_scan=scans, native_steal=steals, margin=7))

    def test_mutations(self):
        changes = [
            ("upager_charge_trace=1", "upager_charge_trace=0 upager_charge_trace=1"),
            ("upager_reclaim_trace=1", ""), ("limit=16", "limit=17"), ("op=115", "op=116"),
            ("seq=2 rc=0", "seq=1 rc=0"), ("op=118 seq=3", "op=118 seq=4"),
            ("mode=late", "mode=flip"), ("cold=0", "cold=1"), ("cgid=80", "cgid=81"),
            ("tid=78", "tid=72"), ("PID: 72", "PID: 78"), ("upager-ringd", "regular-live"),
            ("scanned=5", "scanned=32"), ("recent=ffffffe0", "recent=ffffffe1"),
            ("isolated=0000001f", "isolated=ffffffff"), ("sent=00000000", "sent=00000001"),
            ("freed=0000001f", "freed=0000000f"), ("satisfied=0", "satisfied=1"),
            ("prior=5", "prior=4"), ("prior=6", "prior=32"), ("gate=empty", "gate=busy"),
            ("sample=2 route=miss", "sample=1 route=miss"), ("scan=44", "scan=49"),
            ("steal=34", "steal=39"), ("reclaimed=39", "reclaimed=38"),
            ("returned=39", "returned=38"), ("prev=0", "prev=1"), ("margin=7", "margin=0"),
            ("R13: 01", "R13:"), ("op=115 seq=3 rc=0", "op=115 seq=3 rc=-11"),
            ("action=margin", "action=progress"), ("result=charged", "result=force"),
            (" upager_charge_branch+", " ? upager_charge_branch+"), ("</TASK>", "<TASK>"),
        ]
        for old, new in changes:
            lines, args = fixture()
            i = next(i for i, row in enumerate(lines) if old in row)
            lines[i] = lines[i].replace(old, new, 1)
            with self.subTest(old=old), self.assertRaises(ValueError):
                verify_charge(lines, *args)

    def test_unrelated_input(self):
        lines, args = fixture()
        for i, value in enumerate(("empty", 1, 81, 0, -1, 48, 40)):
            with self.subTest(arg=i), self.assertRaises(ValueError):
                verify_charge(lines, *args[:i], value, *args[i + 1:])
        for i, value in ((1, False), (2, 1 << 64), (3, 1 << 32), (4, True)):
            with self.subTest(arg=i), self.assertRaises(ValueError):
                verify_charge(lines, *args[:i], value, *args[i + 1:])

    def test_order_loss_and_extra(self):
        for mode in ("late", "renew", "flip", "empty"):
            lines, args = fixture(mode)
            pos = next(i for i, row in enumerate(lines) if row.startswith("UP_DECISION"))
            for malformed in (lines[1:], lines[:-1], lines + lines[-1:], stack(ARM) + lines,
                              lines + stack(CLAIM), lines[:pos-1] + lines[pos:pos+1] +
                              lines[pos-1:pos] + lines[pos+1:]):
                with self.assertRaises(ValueError):
                    verify_charge(malformed, *args)
            for i, row in enumerate(lines):
                if " ? " not in row:
                    with self.subTest(mode=mode, omitted=i), self.assertRaises(ValueError):
                        verify_charge(lines[:i] + lines[i+1:], *args)
        for n in (0, 15):
            lines, args = fixture(misses=n)
            with self.assertRaises(ValueError):
                verify_charge(lines, *args)


if __name__ == "__main__":
    main()
