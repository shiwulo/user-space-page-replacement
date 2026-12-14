"""Read a fixed public Git revision offline. No runtime or acceptance verdict."""
import hashlib
import json
import os
import re
import subprocess
import sys
from pathlib import Path

REV = "7913f50afd18ba3f8ec2f6507747a2311662b857"
ROOT = "experiments/mglru-userspace/"
HEADER = "include/trace/events/upager.h"
SCAN = ("mm/vmscan.c", "mm/upager_lab.inc", "mm/memcontrol.c", "mm/workingset.c")
M0 = ROOT + "review/M0-v1.1-static-fingerprints.txt"
CONTRACT = ROOT + "docs/M0-v1.1-contract.md"
A0 = ROOT + "review/a0/"
PATCHES = ("docs/01-random-reclaim.patch", "docs/02b-classic-userspace.patch")
FILES = (*SCAN, HEADER, M0, CONTRACT, A0 + "observed.json", A0 + "README.md",
         ROOT + "review/diagnostic-findings.md", ROOT + "guest.config",
         ROOT + "guest-m1-schema.config", *(ROOT + p for p in PATCHES))
EVENTS = ("reclaim_write_begin", "reclaim_write_end", "victim_req_submit",
          "victim_req_complete", "victim_reply_drop", "classic_userspace_isolate",
          "classic_scan_account", "native_semantic", "non_admin_bypass")


def read_blobs(repo):
    env = dict(os.environ, GIT_NO_REPLACE_OBJECTS="1", GIT_NO_LAZY_FETCH="1",
               GIT_ALLOW_PROTOCOL="")
    return {name: subprocess.check_output(
        ["git", "-C", str(repo), "show", "--no-textconv", "--no-ext-diff", REV + ":" + name],
        env=env) for name in FILES}


def digest(blob):
    return hashlib.sha256(blob).hexdigest()


def unique_match(pattern, text):
    matches = re.findall(pattern, text, re.M)
    if len(matches) != 1:
        raise ValueError("expected exactly one match for " + pattern)
    return matches[0]


def locations(text, pattern):
    return [text.count("\n", 0, m.start()) + 1 for m in re.finditer(pattern, text, re.M)]


def compare(blobs):
    hashes = {path: digest(blobs[path]) for path in FILES}
    text = {p: blobs[p].decode("utf-8") for p in FILES}

    def baseline(path):
        return unique_match(r"^([a-f0-9]{64})  " + re.escape(path) + "$", text[M0])

    m0 = {p: baseline("kernel/build/" + p) for p in (".config", "vmlinux", "arch/x86/boot/bzImage")}
    m0.update({p: baseline("kernel/linux-source-7.0.0/" + p) for p in SCAN[:2]})
    m0.update({p: baseline(p) for p in PATCHES})
    m0_checks = {p: hashes[ROOT + p] == m0[p] for p in PATCHES}
    m0_checks["guest.config"] = hashes[ROOT + "guest.config"] == m0[".config"]
    m0_checks[SCAN[1]] = hashes[SCAN[1]] == m0[SCAN[1]]
    vmscan = blobs[SCAN[0]]
    include = b"#include <trace/events/upager.h>\n"
    if vmscan.count(include) != 1:
        raise ValueError("ambiguous upager include")
    derived = digest(vmscan.replace(include, b"", 1))
    m0_checks["vmscan_without_include"] = derived == m0[SCAN[0]]

    a0 = json.loads(text[A0 + "observed.json"])
    reported = {k: a0[k] for k in ("capture_sha256", "boot_id_sha256", "config_sha256")}
    for item in ("bzImage", "vmlinux", "initrd", "靜態 perf-check"):
        reported[item] = unique_match(r"^\| " + item + r" \| `([a-f0-9]{64})` \|$",
                                      text[A0 + "README.md"])
    if not all(isinstance(v, str) and re.fullmatch(r"[a-f0-9]{64}", v)
               for v in reported.values()):
        raise ValueError("malformed A0 digest")
    root_image = unique_match(r"映像 SHA-256 為 `([a-f0-9]{64})`",
                              text[ROOT + "review/diagnostic-findings.md"])
    a0_events = [v[0] for v in a0["events"].values()]
    config = hashes[ROOT + "guest-m1-schema.config"]
    header = text[HEADER]
    declarations = {e: locations(header, rf"^TRACE_EVENT\({e},") for e in EVENTS}
    calls = {e: {p: locations(text[p], rf"\btrace_{e}\s*\(") for p in SCAN}
             for e in EVENTS}
    lab = text[SCAN[1]]
    wait = {"up_ask": locations(lab, r"\bup_ask\("),
            "wait_event_timeout": locations(lab, r"\bwait_event_timeout\("),
            "msecs_to_jiffies_30": locations(lab, r"\bmsecs_to_jiffies\(30\)"),
            "contract_line": locations(text[CONTRACT], r"^3\. Per memory.reclaim write:.*0\.030 s.*0\.025 s")}
    checks = {
        "static_m0_matches": m0_checks,
        "vmscan_raw_differs": hashes[SCAN[0]] != m0[SCAN[0]],
        "configs_distinct": len({config, m0[".config"], reported["config_sha256"]}) == 3,
        "reported_images_distinct": reported["bzImage"] != m0["arch/x86/boot/bzImage"],
        "reported_vmlinux_distinct": reported["vmlinux"] != m0["vmlinux"],
        "root_image_report_matches_a0": root_image == reported["bzImage"],
        "a0_summary_names": sorted(a0_events) == sorted(EVENTS),
        "nine_declarations": len(locations(header, r"^TRACE_EVENT\(")) == 9
                             and all(len(v) == 1 for v in declarations.values()),
        "no_direct_text_hits_in_four_files": not any(v for group in calls.values() for v in group.values()),
        "wait_lines": wait == {"up_ask": [100, 156, 229], "wait_event_timeout": [112],
                               "msecs_to_jiffies_30": [113], "contract_line": [5]},
    }
    ok = all(m0_checks.values()) and all(v for k, v in checks.items() if k != "static_m0_matches")
    return dict(revision=REV, git_blob_sha256=hashes, historical_m0_report=m0,
                a0_report=reported, schema_config_sha256=config,
                derived_vmscan_sha256=derived,
                removed_line=locations(text[SCAN[0]], r"^#include <trace/events/upager.h>$"),
                declarations=declarations, direct_text_hits=calls, wait_text_lines=wait,
                comparisons=checks, expected_static_pattern=ok,
                unknown=["controlled_integration_tree", "loader_and_runner", "binary_bytes",
                         "boot_identity", "runtime_emitters", "per_write_wait_ns"])


def main(repo):
    try:
        result = compare(read_blobs(repo))
    except (ValueError, KeyError, OSError, subprocess.CalledProcessError) as err:
        print(json.dumps(dict(revision=REV, state="unknown", reason=str(err))))
        return 2
    print(json.dumps(result, ensure_ascii=False, indent=2))
    return 0 if result["expected_static_pattern"] else 1


if __name__ == "__main__":
    if len(sys.argv) > 2:
        sys.exit("usage: python3 check_i1.py [repository-root]")
    sys.exit(main(Path(sys.argv[1]) if len(sys.argv) == 2 else Path.cwd()))
