#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Replay a single isolated access-pmu serial block, including raw perf records."""
import re
import struct
import sys
from collections import Counter

_CONFIG = ("vendor signature pmu type event config config1 config2 precise period "
           "sample_type interval_ns pid tid base pages mm generation")
_WINDOW = ("window hot start_ns end_ns ticks loads samples valid hot_hits cold_hits hot_pages "
           "unsampled invalid foreign stale outside lost overflow malformed throttled loss_counter")
_RESULT = ("status source fallback reason err windows samples valid valid_ppm lost overflow "
           "unattributed")
_WORD = {"vendor", "signature", "pmu", "status", "source", "fallback", "reason", "hex"}


def _require(ok, reason):
    if not ok:
        raise ValueError("access-pmu " + reason)


def _fields(line, tag, fields):
    parts = line.split(" ")
    keys = fields.split()
    _require(parts[0] == "ACCESS_PMU_" + tag and len(parts) == len(keys) + 1, tag)
    result = {}
    for k, pair in zip(keys, parts[1:]):
        key, _, value = pair.partition("=")
        _require(key == k and value, tag + " " + k)
        if k not in _WORD:
            _require((k == "type" and value == "-1") or
                     re.fullmatch(r"0|[1-9][0-9]{0,19}", value), "number " + k)
            value = int(value)
            _require(value < 2**64, "overflow " + k)
        result[k] = value
    return result


def _config(c, disabled, all_loads):
    _require(re.fullmatch(r"[0-9a-f]{1,8}", c["signature"]) and
             re.fullmatch(r"[A-Za-z0-9_.-]{12}", c["vendor"]), "CPU signature")
    _require(0 < c["pid"] == c["tid"] < 2**31 and c["mm"] == c["generation"] == 1,
             "scope")
    _require(c["pages"] == 512 and c["sample_type"] == 14 and c["interval_ns"] == 8000000,
             "sampling contract")
    kind, pmu = c["type"], c["pmu"]
    _require(kind < 2**31, "PMU type")
    event = tuple(c[k] for k in "config config1 config2 precise period".split())
    source = "none"
    reasons = set()
    if all_loads:
        if c["vendor"] != "GenuineIntel" or c["signature"] != "a06d1":
            _require(kind == -1 and pmu == "none" and not c["event"], "unsupported model")
            reasons = {"unsupported_model"}
        elif kind == -1:
            _require(pmu == "none" and not c["event"], "absent CPU PMU")
            reasons = {"no_pmu"}
        elif kind != 4 or pmu != "cpu":
            _require(kind >= 4 and re.fullmatch(r"cpu(?:_[a-z0-9_]+)?", pmu), "PMU mismatch")
            reasons = {"no_cpu_pmu"}
        else:
            _require(c["event"] == 0xD0 and event == (0x81D0, 0, 0, 2, 16381),
                     "Granite Rapids PEBS ALL_LOADS event")
            source = "pebs"
    elif c["vendor"] == "GenuineIntel":
        if kind == -1:
            _require(pmu == "none" and not c["event"], "absent Intel PMU")
            reasons = {"no_pmu"}
        else:
            _require(kind >= 4 and re.fullmatch(r"cpu(?:_[a-z0-9_]+)?", pmu), "Intel PMU")
            if event[-1]:
                # mem-loads encodings advertised by arch/x86/events/intel/core.c.
                code = {0x0B: 0x100B, 0xCD: 0x01CD, 0xD0: 0x05D0}.get(c["event"])
                _require(code and event == (code, 3, 0, 2, 16381), "PEBS event")
                source = "pebs"
            else:
                reasons = {"bad_format"} if c["event"] else {"no_mem_loads", "bad_format"}
    elif c["vendor"] == "AuthenticAMD":
        _require(pmu == "ibs_op" and not c["event"], "AMD PMU")
        if kind == -1:
            reasons = {"no_ibs_op"}
        elif event[-1]:
            _require(kind > 5 and event == (0, 0, 1, 0, 65536), "IBS Op swfilt")
            source = "ibs"
        else:
            reasons = {"no_ibs_swfilt"}
    else:
        _require(kind == -1 and pmu == "none" and not c["event"], "vendor PMU")
        reasons = {"unsupported_vendor"}
    if source == "none":
        _require(not any(event), "unavailable event")
    if disabled:
        reasons = {"disabled"}
    if reasons:
        _require(not c["base"], "unused mapping")
    else:
        _require(0 < c["base"] <= 2**56 - 512 * 4096 and c["base"] % 4096 == 0, "mapping")
    return source, reasons


def _raw_records(lines, i, pos):
    records = []
    size = 0
    while pos < len(lines) and lines[pos].startswith("ACCESS_PMU_RAW "):
        r = _fields(lines[pos], "RAW", "window seq hex")
        _require(r["window"] == i and r["seq"] == len(records), "raw sequence")
        _require(re.fullmatch(r"[0-9a-f]{32,64}", r["hex"]) and len(r["hex"]) % 2 == 0,
                 "raw bytes")
        raw = bytes.fromhex(r["hex"])
        size += len(raw)
        _require(size <= 65536, "ring size")
        kind, misc, length = struct.unpack_from("<IHH", raw)
        _require({2: 24, 5: 32, 6: 32, 9: 32, 13: 16}.get(kind) == length == len(raw),
                 "perf header")
        records.append((kind, misc, raw))
        pos += 1
    return records, pos


def _replay(c, i, w, records, loss_counter):
    counts = Counter()
    pages = set()
    ring_lost = 0
    _require(w["window"] == w["hot"] == i and 0 < w["start_ns"] < w["end_ns"], "window")
    _require(w["ticks"] and 0 < w["loads"] <= 2**27 and w["loads"] % 4096 == 0, "timer")
    _require(w["overflow"] in (0, 1) and not (w["overflow"] and records), "overflow")
    _require(w["loss_counter"] >= loss_counter, "loss counter")
    counts["lost"] = w["loss_counter"] - loss_counter
    for kind, misc, raw in records:
        if kind in (2, 13):
            drop, = struct.unpack_from("<Q", raw, len(raw) - 8)
            _require(drop, "empty loss record")
            if kind == 2:
                ring_lost += drop
            else:
                counts["lost"] += drop
        elif kind in (5, 6):
            counts["throttled"] += 1
        else:
            pid, tid, timestamp, addr = struct.unpack_from("<IIQQ", raw, 8)
            counts["samples"] += 1
            if (misc & 7) != 2 or pid != c["pid"] or tid != c["tid"]:
                counts["foreign"] += 1
            elif not w["start_ns"] <= timestamp < w["end_ns"]:
                counts["stale"] += 1
            elif not addr:
                counts["invalid"] += 1
            elif not c["base"] <= addr < c["base"] + 512 * 4096:
                counts["outside"] += 1
            else:
                page = (addr - c["base"]) // 4096
                _require(page // 256 == i and addr % 64 == 0, "unexpected workload address")
                counts["valid"] += 1
                pages.add(page)
    counts.update({"hot_hits": counts["valid"], "hot_pages": len(pages),
                   "unsampled": 512 - len(pages)})
    for key in ("samples valid hot_hits cold_hits hot_pages unsampled invalid foreign stale "
                "outside lost malformed throttled").split():
        _require(w[key] == counts[key], "window " + key)
    return ring_lost


def verify_pmu(lines, disabled=False, all_loads=False):
    """Accept only a complete CONFIG through RESULT block with no extra lines."""
    _require(isinstance(lines, list) and len(lines) >= 2 and
             all(isinstance(line, str) for line in lines), "missing block")
    c = _fields(lines[0], "CONFIG", _CONFIG)
    result = _fields(lines[-1], "RESULT", _RESULT)
    _require(not (disabled and all_loads), "conflicting options")
    source, reasons = _config(c, disabled, all_loads)
    _require(result["source"] == source, "source")
    pos, previous_end, counter, reported = 1, 0, 0, 0
    windows = []
    if reasons:
        _require(not result["err"] and result["reason"] in reasons, "fallback reason")
        reason = result["reason"]
    elif result["reason"] in {"open_failed", "mmap_failed"}:
        _require(0 < result["err"] < 4096, "PMU errno")
        reason = result["reason"]
    else:
        _require(not result["err"], "unexpected errno")
        for i in range(2):
            records, pos = _raw_records(lines, i, pos)
            _require(pos < len(lines) - 1, "missing window")
            w = _fields(lines[pos], "WINDOW", _WINDOW)
            pos += 1
            _require(previous_end <= w["start_ns"], "overlapping windows")
            previous_end = w["end_ns"]
            reported += _replay(c, i, w, records, counter)
            counter = w["loss_counter"]
            _require(reported <= counter, "ring loss mismatch")
            windows.append(w)
        if not any(w["samples"] for w in windows):
            reason = "no_samples"
        elif not any(w["valid"] for w in windows):
            reason = "no_valid_addr"
        elif any(not w["valid"] or w["ticks"] != 1 or any(w[k] for k in
                 ("stale", "foreign", "overflow", "lost", "throttled")) for w in windows):
            reason = "sampling_gap"
        elif any(w["hot_hits"] < 8 or w["hot_pages"] < 4 for w in windows):
            reason = "insufficient_samples"
        else:
            reason = "ok"
    _require(pos == len(lines) - 1 and result["windows"] == len(windows), "extra records")
    for key in ("samples", "valid", "lost", "overflow"):
        _require(result[key] == sum(w[key] for w in windows), "total " + key)
    n, valid = result["samples"], result["valid"]
    _require(result["valid_ppm"] == (valid * 1000000 // n if n else 0) and
             result["unattributed"] == n - valid, "valid ratio")
    status, fallback = ("verified", "none") if reason == "ok" else ("unverified", "pte")
    _require((result["status"], result["fallback"], result["reason"]) ==
             (status, fallback, reason), "verdict")
    return status


def _self_test():
    """Fabricated parser inputs. These cannot demonstrate hardware availability."""
    intel = ("vendor=GenuineIntel signature=106a0 pmu=cpu type=4 event=205 config=461 "
             "config1=3 config2=0 precise=2 period=16381")
    amd = ("vendor=AuthenticAMD signature=a00 pmu=ibs_op type=7 event=0 config=0 "
           "config1=0 config2=1 precise=0 period=65536")
    config = ("ACCESS_PMU_CONFIG " + intel + " sample_type=14 interval_ns=8000000 "
              "pid=77 tid=77 base=4096 pages=512 mm=1 generation=1")
    zero = ("ACCESS_PMU_RESULT status=unverified source=pebs fallback=pte reason=open_failed "
            "err=6 windows=0 samples=0 valid=0 valid_ppm=0 lost=0 overflow=0 unattributed=0")
    assert verify_pmu([config, zero]) == "unverified"
    disabled = [config.replace("base=4096", "base=0"),
                zero.replace("open_failed err=6", "disabled err=0")]
    assert verify_pmu(disabled, True) == "unverified"
    lines = [config]
    for i in range(2):
        start = (i + 1) * 8000000
        for j in range(8):
            raw = struct.pack("<IHHIIQQ", 9, 2, 32, 77, 77, start + 3 * j,
                              (1 + 256 * i + j) * 4096)
            lines.append(f"ACCESS_PMU_RAW window={i} seq={j} hex={raw.hex()}")
        lines.append(f"ACCESS_PMU_WINDOW window={i} hot={i} start_ns={start} "
                     f"end_ns={start + 8000000} ticks=1 loads=4096 samples=8 valid=8 "
                     "hot_hits=8 cold_hits=0 hot_pages=8 unsampled=504 invalid=0 foreign=0 "
                     "stale=0 outside=0 lost=0 overflow=0 malformed=0 throttled=0 loss_counter=0")
    lines.append("ACCESS_PMU_RESULT status=verified source=pebs fallback=none reason=ok err=0 "
                 "windows=2 samples=16 valid=16 valid_ppm=1000000 lost=0 overflow=0 unattributed=0")
    assert verify_pmu(lines) == "verified"
    ibs = [line.replace(intel, amd).replace("source=pebs", "source=ibs") for line in lines]
    assert verify_pmu(ibs) == "verified"
    lost = lines.copy()
    lost[9] = lost[9].replace("lost=0", "lost=3").replace("counter=0", "counter=3")
    lost[18] = lost[18].replace("counter=0", "counter=3")
    lost.insert(18, "ACCESS_PMU_RAW window=1 seq=8 hex=" + struct.pack("<IHHQQ", 2, 0, 24, 5, 3).hex())
    lost[-1] = lost[-1].replace("status=verified", "status=unverified").replace(
        "none reason=ok", "pte reason=sampling_gap").replace("lost=0", "lost=3")
    assert verify_pmu(lost) == "unverified"
    absent = [config]
    empty = [config]
    for i in range(2):
        start = (i + 1) * 8000000
        no_address = struct.pack("<IHHIIQQ", 9, 2, 32, 77, 77, start, 0)
        absent.append(f"ACCESS_PMU_RAW window={i} seq=0 hex={no_address.hex()}")
        msg = (f"ACCESS_PMU_WINDOW window={i} hot={i} start_ns={start} "
               f"end_ns={start + 8000000} ticks=1 loads=4096 samples=1 valid=0 "
               "hot_hits=0 cold_hits=0 hot_pages=0 unsampled=512 invalid=1 foreign=0 "
               "stale=0 outside=0 lost=0 overflow=0 malformed=0 throttled=0 loss_counter=0")
        absent.append(msg)
        empty.append(msg.replace("samples=1", "samples=0").replace("invalid=1", "invalid=0"))
    result = zero.replace("open_failed err=6 windows=0", "no_samples err=0 windows=2")
    empty.append(result)
    absent.append(result.replace("no_samples", "no_valid_addr").replace("samples=0", "samples=2")
                  .replace("unattributed=0", "unattributed=2"))
    assert verify_pmu(empty) == verify_pmu(absent) == "unverified"
    bad = [[], disabled, [config, zero.replace("err=6", "err=0")],
           [*empty[:-1], absent[-1]], [*absent[:-1], empty[-1]],
           lines[:1] + lines[2:], lines[:-1], lines + lines[-1:],
           [x.replace("config2=1", "config2=0") for x in ibs],
           [x.replace("counter=3", "counter=2") for x in lost]]
    for field, other in (("config=461", "config=462"), ("precise=2", "precise=0"),
                         ("sample_type=14", "sample_type=13"), ("pid=77", "pid=78"),
                         ("valid_ppm=1000000", "valid_ppm=999999"), ("mm=1", "mm=0"),
                         ("hot_pages=8", "hot_pages=7"), ("unsampled=504", "unsampled=503"),
                         ("hot=1", "hot=0"), ("seq=2", "seq=1"), ("ticks=1", "ticks=2"),
                         ("start_ns=16000000", "start_ns=15000000"),
                         ("status=verified", "status=unverified"), ("hex=", "hex=0f")):
        bad.append([x.replace(field, other) for x in lines])
    for pos in (0, 4, 6, 8, 12, 19, 24, 26):
        sample = bytearray.fromhex(lines[1].split("hex=")[1])
        sample[pos] ^= 16 if pos == 26 else 1
        bad.append([config, "ACCESS_PMU_RAW window=0 seq=0 hex=" + sample.hex(), *lines[2:]])
    alt_event = ("vendor=GenuineIntel signature=a06d1 pmu=cpu type=4 event=208 config=33232 "
                 "config1=0 config2=0 precise=2 period=16381")
    alt = [x.replace(intel, alt_event) for x in lines]
    assert verify_pmu(alt, all_loads=True) == "verified"
    unsupported = ("vendor=GenuineIntel signature=106a0 pmu=none type=-1 event=0 config=0 "
                   "config1=0 config2=0 precise=0 period=0")
    assert verify_pmu([disabled[0].replace(intel, unsupported),
                       disabled[1].replace("disabled", "unsupported_model").replace("pebs", "none")],
                      all_loads=True) == "unverified"
    bad.append(alt)
    alternate_bad = [lines, ibs, disabled,
                     [x.replace("a06d1", "a06d2") for x in alt],
                     [x.replace("config1=0", "config1=3") for x in alt]]
    for case in alternate_bad:
        try:
            verify_pmu(case, all_loads=True)
        except ValueError:
            continue
        raise AssertionError("accepted wrong ALL_LOADS configuration")
    for i, case in enumerate(bad):
        try:
            verify_pmu(case)
        except ValueError:
            continue
        raise AssertionError(f"accepted mutation {i}")
    print("access-pmu synthetic replay passed 9 positive and", len(bad) + len(alternate_bad), "negative cases")


if __name__ == "__main__":
    if sys.argv[1:] != ["--self-test"]:
        sys.exit("usage: check_access_pmu.py --self-test")
    _self_test()
