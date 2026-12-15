"""Per-wave checker for the fixed two-window background experiment."""
import sys
from pathlib import Path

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


def snapshot(take, wave, point):
    vm = fields(take("ZONE_VM "), VM)
    cg = fields(take("ZONE_CG "), CG)
    for sample in (vm, cg):
        check((sample["wave"], sample["point"]) == (wave, point), sample)
    check(vm["free"] >= vm["dma32"] > 0 and vm["pcp"] >= vm["pcp0"] + vm["pcp1"], vm)
    check(vm["alloc"] >= vm["pgalloc_dma32"] and vm["generation"] >= 2, vm)
    check(not cg["oom"] and not cg["max"], cg)
    return vm, cg


def read_wave(take, wave, suite):
    if suite == "kswapd-pcp":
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
    v0, c0 = snapshot(take, wave, 0)
    v1, c1 = snapshot(take, wave, 1)
    check(c0["file"] == c0["inactive_file"] == 8192 * 4096 and not c0["active_file"], c0)
    vm = {k: v1[k] - v0[k] for k in v0}
    cg = {k: c1[k] - c0[k] for k in c0}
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
    gens = {}
    while True:
        line = take(("STAGED ", "STOP "))
        if line.startswith("STOP "):
            break
        num = len(gens) + 1
        q = fields(line, "generation seq selected")
        r = fields(take("BG_ROUTE "), "generation direct kswapd")
        t = fields(take("RETIRED "), "generation taken isolated reclaimed unused expired fallback")
        check(q["generation"] == r["generation"] == t["generation"] == num, line)
        check(q["seq"] == num * 16 and 0 < q["selected"] <= 4096, q)
        if num in (1, 2, a["generation"], e["generation"]):
            check(q["selected"] == 4096, q)
        check(t["taken"] == t["isolated"] == t["reclaimed"] == r["kswapd"], t)
        check(t["taken"] + t["unused"] == q["selected"] and
              not (r["direct"] or t["expired"] or t["fallback"]), t)
        gens[num] = t["taken"]
    check(f["generation"] <= len(gens), f)
    total = sum(gens.values())
    check(line == f"STOP generations={len(gens)} taken={total} reclaimed={total} error=0", line)
    result = fields(take("BG_GLOBAL "), "scan direct direct_steal")
    check(result == dict(scan=f["pgscan_kswapd"] - a["pgscan_kswapd"], direct=0, direct_steal=0), result)
    readback(take, 2, second)
    check(take("END ") == f"END {suite} 0", "end")
    for start, end, before, after in ((a, b, c, d), (e, f, g, h)):
        used = sum(gens[i] for i in range(start["generation"], end["generation"] + 1))
        check(used == after["pgscan"] - before["pgscan"] ==
              after["pgsteal"] - before["pgsteal"], (start["wave"], used))
    check(total == first + second, gens)
    check(min(first, second) >= 1024, ("per-wave progress", first, second))


if __name__ == "__main__":
    from check_batch_run import verify
    if len(sys.argv) != 2:
        sys.exit("usage: check_repeat.py serial.raw")
    verify(Path(sys.argv[1]), "kswapd-repeat")
