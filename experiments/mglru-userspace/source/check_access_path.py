# SPDX-License-Identifier: GPL-2.0
"""Match private guest printk output to a verified two-wave access run."""
import re

from check_access import require
from check_mglru_ringd import DONE_RE


BOOT = re.compile(r"UP_PATH_BOOT [0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}")
PREFIX = "vmscan: UP_PATH "
RETURN = ("try_to_free_mem_cgroup_pages", "try_charge_memcg", "handle_mm_fault")
DIRECT = ("shrink_lruvec", "shrink_node", "do_try_to_free_pages") + RETURN
STACKS = (("ub_ring_ioctl", "__x64_sys_ioctl"), ("ub_ring_reclaim",) + DIRECT,
          DIRECT, RETURN)


def stack(lines, expected):
    # Each site dumps only its first call. Ignore the unwinder's '?' guesses.
    markers = ["Call Trace:", "<TASK>", "</TASK>"]
    require([x.strip() for x in lines if x.strip() in markers] == markers, "stack markers")
    inside = False
    frames = []
    for line in lines:
        if line.strip() in markers[1:]:
            inside = line.strip() == "<TASK>"
        if inside:
            hit = re.fullmatch(r"\s*([a-zA-Z0-9_]+)(?:\.[\w.]+)?\+0x[0-9a-f]+/0x[0-9a-f]+\s*", line)
            if hit:
                frames.append(hit[1])
    it = iter(frames)
    require(all(name in it for name in expected), "missing ordered frames")


def dump_boot(serial, dump):
    """Match the two console streams before examining any reclaim events."""
    boot = [line for line in serial if "UP_PATH_BOOT" in line]
    require(len(boot) == 1 and BOOT.fullmatch(boot[0]) and dump[:1] == boot and
            sum("UP_PATH_BOOT" in line for line in dump) == 1, "guest boot mismatch")
    require(dump[-1:] == ["UP_ACCESS_END"] and dump.count("UP_ACCESS_END") == 1,
            "truncated or repeated dump")
    require(not any(re.search(r"BUG:|Oops:|WARNING:|Kernel panic|messages dropped", line)
                    for line in dump), "kernel diagnostic")
    version = [line.split()[2:3] for line in dump if line.startswith("Linux version ")]
    guest = [line.split()[1:] for line in serial if line.startswith("BATCH_BOOT ")]
    require(len(guest) == 1 and len(guest[0]) == 1 and version == guest, "kernel version")
    command = [line for line in dump if line.startswith("Kernel command line:")]
    require(len(command) == 1 and [x for x in command[0].split() if x.startswith(
        "upager_reclaim_trace=")] == ["upager_reclaim_trace=1"], "trace not enabled")
    return boot[0]


def verify_dump(serial, dump, *, waves=2):
    """Only for a single workload, one or two waves and no other claims."""
    require(waves in (1, 2), "invalid claim count")
    done = [DONE_RE.fullmatch(x) for x in serial if x.startswith("MGLRU_RINGD_DONE")]
    return verify_claims(serial, dump, range(3, 3 + waves), done)


def verify_claims(serial, dump, epochs, done):
    """Join parsed DONE records and expected epochs to the four kernel sites."""
    boot = dump_boot(serial, dump)
    waves = len(epochs)
    require(len(done) == waves and all(done), "missing DONE")
    positions = [i for i, x in enumerate(dump) if "UP_PATH " in x]
    require(len(positions) == 1 + waves * len(STACKS) and
            dump[positions[0]] == PREFIX + "enabled=1 limit=16",
            "extra or missing path records")
    positions = positions[1:] + [len(dump)]
    expected = []
    for n, row in enumerate(done, 1):
        epoch, _, isolated, sent, freed, recent, confirmed, rejected = row.groups()
        require(epoch == str(epochs[n - 1]) and (isolated, sent, freed, recent, confirmed, rejected)
                == ("ffffffff", "00000000", "ffffffff", "00000000", "32", "0"),
                "unexpected DONE masks")
        expected.extend([
            f"fn=ub_ring_ioctl sample={n} route=arm op=118 posted=1 rc=0",
            f"fn=ub_ring_reclaim sample={n} route=claim bg=0 anon=0 seq={epoch} index=0 run=0 "
            f"count=32 rc=0 scanned=32 isolated={isolated} recent={recent} sent={sent} freed={freed} budget=0",
            f"fn=shrink_lruvec sample={n} route=direct prior=0 goal=32 freed=32 satisfied=1",
            f"fn=try_to_free_mem_cgroup_pages sample={n} route=charge request=1 goal=32 returned=32",
        ])
    for i, fields in enumerate(expected):
        a, b = positions[i:i + 2]
        require(dump[a] == PREFIX + fields, "kernel return or order differs at event " + str(i + 1))
        if i < len(STACKS):
            # DONE is already visible on the other CPU. The second ARM
            # has no stack of its own and can land inside the first charge
            # dump. Check that event separately in its original position.
            # The worker cannot trigger its next claim until charge returns.
            end = positions[i + 2] if waves > 1 and i == len(STACKS) - 1 else b
            stack(dump[a + 1:end], STACKS[i])
        else:
            require(not any("Call Trace:" in x for x in dump[a + 1:b]), "extra stack")
    return boot
