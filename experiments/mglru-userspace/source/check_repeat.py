"""Per-wave checker for the fixed two-window background experiment."""
import sys
from pathlib import Path

PAIR = ("kswapd-pair", "kswapd-pair-fixed")
VM = ("wave point generation free dma32 pcp pcp0 pcp1 threshold0 threshold1 alloc "
      "nr_free_pages pgfree pgalloc_dma32 pgscan_kswapd pgsteal_kswapd pgscan_direct "
      "pgsteal_direct pgsteal_file pgsteal_anon nr_slab_reclaimable nr_slab_unreclaimable "
      "nr_kernel_misc_reclaimable nr_file_pages nr_anon_pages nr_page_table_pages "
      "slabs_scanned kswapd_inodesteal")
CG = ("wave point max oom file active_file inactive_file pgscan pgsteal pgscan_kswapd "
      "pgsteal_kswapd pgscan_direct pgsteal_direct")
ROUTE = ("pgscan_kswapd", "pgsteal_kswapd", "pgscan_direct", "pgsteal_direct")


def check(ok, why):
    if not ok:
        raise ValueError(why)


def fields(line, keys):
    words = line.split()[1:]
    check([w.partition("=")[0] for w in words] == keys.split(), line)
    result = dict(w.split("=", 1) for w in words)
    check(all(v.isascii() and v.isdigit() and len(v) <= 20 for v in result.values()), line)
    values = {k: int(v) for k, v in result.items()}
    check(all(v < 2**64 for v in values.values()), line)
    return values


def snapshot(take, wave, point, pair=False):
    if pair:
        queue = fields(take("ZONE_QUEUE "), "wave point retired")
        check((queue["wave"], queue["point"]) == (wave, point), queue)
    vm = fields(take("ZONE_VM "), VM)
    cg = fields(take("ZONE_CG "), CG)
    for sample in (vm, cg):
        check((sample["wave"], sample["point"]) == (wave, point), sample)
    check(vm["free"] >= vm["dma32"] > 0 and vm["pcp"] >= vm["pcp0"] + vm["pcp1"], vm)
    check(vm["alloc"] >= vm["pgalloc_dma32"] and vm["generation"] >= 2, vm)
    check(not cg["oom"] and not cg["max"], cg)
    if pair:
        vm["retired"] = queue["retired"]
        depth = vm["generation"] - vm["retired"]
        check(0 <= depth <= 2 and (point == 1 or depth == 2), (queue, depth))
    return vm, cg


def read_wave(take, wave, suite):
    if suite in ("kswapd-pcp", "kswapd-pair-fixed"):
        check(take("ZONE_PCP ") == f"ZONE_PCP wave={wave} fraction=512", wave)
    pre = fields(take("PRE "), "free min low high managed bg direct used")
    start = fields(take("ZONE "), "start min low high managed scale")
    end = fields(take("ZONE_END "), "free high stable")
    check(start["scale"] == 145 and 100000 < pre["managed"] == start["managed"] < 200000, start)
    check(0 < pre["min"] == start["min"] and 0 < pre["used"] < 736 * 1024**2, pre)
    for sample, factor in ((pre, 10), (start, 145)):
        gap = max(sample["min"] // 4, sample["managed"] * factor // 10000)
        check(sample["low"] == sample["min"] + gap and sample["high"] == sample["low"] + gap, sample)
    check(pre["direct"] == pre["bg"] == 0 and pre["free"] > pre["min"] + 1536, pre)
    check(start["min"] + 1536 < start["start"] < start["low"] and start["high"] - start["start"] < 8192, start)
    check(end["stable"] == 1 and end["free"] >= end["high"] == start["high"], end)
    v0, c0 = snapshot(take, wave, 0, suite in PAIR)
    v1, c1 = snapshot(take, wave, 1, suite in PAIR)
    check(c0["file"] == c0["inactive_file"] == 8192 * 4096 and not c0["active_file"], c0)
    vm = {k: v1[k] - v0[k] for k in v0}
    cg = {k: c1[k] - c0[k] for k in c0}
    if suite in PAIR:
        check(vm["retired"] >= 0, vm)
    check(vm["generation"] >= 0 and vm["alloc"] >= vm["pgalloc_dma32"] >= 0, vm)
    check(all(vm[k] >= 0 for k in ("pgfree", "slabs_scanned", "kswapd_inodesteal")), vm)
    check(vm["pgscan_direct"] == vm["pgsteal_direct"] == vm["pgsteal_anon"] == 0, vm)
    check(cg["pgscan_direct"] == cg["pgsteal_direct"] == 0, cg)
    check(vm["pgscan_kswapd"] >= cg["pgscan"] == cg["pgscan_kswapd"] >=
          cg["pgsteal"] == cg["pgsteal_kswapd"] > 0, cg)
    count = cg["pgsteal"]
    check(vm["pgscan_kswapd"] >= vm["pgsteal_kswapd"] >= count, vm)
    check(vm["pgsteal_file"] >= vm["pgsteal_kswapd"] and -cg["file"] == count * 4096, cg)
    residual = vm["free"] + vm["pcp"] - (vm["pgfree"] - vm["alloc"])
    print(f'wave={wave} target={count} zone_net={end["free"] - start["start"]} '
          f'dma32_minus_target={vm["dma32"] - count} other_kswapd={vm["pgsteal_kswapd"] - count} '
          f'pcp_delta={vm["pcp"]} free_pcp_residual={residual} slab_delta={vm["nr_slab_reclaimable"]}')
    return v0, v1, c0, c1


def readback(take, wave, count):
    data = fields(take("BG_READ "), "wave absent data_ok")
    check(data == dict(wave=wave, absent=count, data_ok=1), data)


def read_tickets(take, pair, full):
    """Only accept snapshot counts actually reached by the stage/retire stream."""
    selected, retired = {}, {}
    prefixes = set()
    while True:
        line = take(("STAGED ", "BG_ROUTE ", "STOP "))
        if line.startswith("STOP "):
            break
        if line.startswith("STAGED "):
            num = len(selected) + 1
            q = fields(line, "generation seq selected")
            check(q["generation"] == num and q["seq"] == 16 * num, q)
            check(0 < q["selected"] <= 4096 and (num not in full or q["selected"] == 4096), q)
            selected[num] = q["selected"]
            check(num - len(retired) <= (2 if pair else 1), ("queue depth", q))
        else:
            num = len(retired) + 1
            r = fields(line, "generation direct kswapd")
            t = fields(take("RETIRED "), "generation taken isolated reclaimed unused expired fallback")
            check(num in selected and r["generation"] == t["generation"] == num, (r, t))
            check(t["taken"] == t["isolated"] == t["reclaimed"] == r["kswapd"] and not r["direct"], (r, t))
            check(t["taken"] + t["unused"] + t["expired"] == selected[num], (num, t))
            retired[num] = t
        prefixes.add((len(selected), len(retired)))
    check(len(selected) == len(retired), ("unretired", len(selected), len(retired)))
    total = sum(t["taken"] for t in retired.values())
    check(line == f"STOP generations={len(retired)} taken={total} reclaimed={total} error=0", line)
    return retired, prefixes, total


def verify_repeat(take, suite="kswapd-repeat"):
    a, b, c, d = read_wave(take, 1, suite)
    check(all(c[k] == 0 for k in (*ROUTE, "pgscan", "pgsteal")), c)
    first = d["pgsteal"]
    readback(take, 1, first)
    e, f, g, h = read_wave(take, 2, suite)
    check(e["generation"] > b["generation"], e)
    check(all(b[k] == e[k] for k in (*ROUTE, "pgsteal_anon", "pgsteal_file")), e)
    check(all(d[k] == g[k] for k in (*ROUTE, "pgscan", "pgsteal")), g)
    second = h["pgsteal"] - g["pgsteal"]
    pair = suite in PAIR
    full = {1} if pair else {1, 2, a["generation"], e["generation"]}
    gens, prefixes, total = read_tickets(take, pair, full)
    check(f["generation"] <= len(gens), f)
    if pair:
        for point in (a, b, e, f):
            key = point["generation"], point["retired"]
            check(key in prefixes, ("unobserved queue prefix", key))
        check(e["retired"] >= b["generation"], ("overlapping waves", b, e))
    result = fields(take("BG_GLOBAL "), "scan direct direct_steal")
    check(result == dict(scan=f["pgscan_kswapd"] - a["pgscan_kswapd"], direct=0, direct_steal=0), result)
    readback(take, 2, second)
    check(take("END ") == f"END {suite} 0", "end")
    failures = []
    covered = set()
    for start, end, before, after in ((a, b, c, d), (e, f, g, h)):
        low = start["retired"] + 1 if pair else start["generation"]
        high = end["generation"]
        window = range(low, high + 1)
        covered.update(window)
        used = sum(gens[i]["taken"] for i in window)
        scan = after["pgscan"] - before["pgscan"]
        steal = after["pgsteal"] - before["pgsteal"]
        if pair:
            left, right = gens[low]["taken"], gens[low + 1]["taken"]
            print(f'wave={start["wave"]} first_gen={low} last_gen={high} '
                  f'first_taken={left} second_taken={right} both_taken={int(left > 0 and right > 0)} '
                  f'later_taken={used-left-right} native_scan={scan-used} other_steal={steal-used}')
        if used != scan or used != steal:
            failures.append(("wave accounting", start["wave"], used, scan, steal))
    for num, row in gens.items():
        if row["expired"] or row["fallback"] or (num not in covered and row["taken"]):
            failures.append(("ticket", num, row))
    if total != first + second:
        failures.append(("total", total, first, second))
    if min(first, second) < 1024:
        failures.append(("per-wave progress", first, second))
    check(not failures, failures)


if __name__ == "__main__":
    from check_batch_run import verify
    if len(sys.argv) == 2:
        verify(Path(sys.argv[1]), "kswapd-repeat")
    elif len(sys.argv) == 3 and sys.argv[1] in ("kswapd-repeat", "kswapd-pcp", *PAIR):
        verify(Path(sys.argv[2]), sys.argv[1])
    else:
        sys.exit("usage: check_repeat.py [kswapd-repeat|kswapd-pcp|kswapd-pair|kswapd-pair-fixed] serial.raw")
