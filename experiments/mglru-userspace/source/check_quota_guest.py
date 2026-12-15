"""Cross-check a standalone quota daemon against a single pressure window."""
from check_mix import PAGE, baseline, check_pressure
from check_quota_daemon import verify_daemon
from check_repeat import check, fields


def verify_guest(take, suite):
    a, v0 = baseline(take)
    limit = fields(take("MIX_LIMIT "), "bytes noswap swappiness")
    check(limit == dict(bytes=(a["bytes"] // PAGE - 128) * PAGE,
                        noswap=0, swappiness=100), limit)
    gens = verify_daemon(take, suite[3:])
    check(len(gens) >= 2 and gens[0]["reason"] == "timer" and
          not gens[0]["count"] and gens[1]["count"] > 0, suite)
    current = fields(take("MIX_EXIT "), "current")["current"]
    check(0 < current <= limit["bytes"], current)
    used = {}
    for name in ("anon", "file"):
        for g in gens:
            t = g[name]
            check(not t["dropped"] and t["isolated"] == t["taken"], t)
        used[name] = {k: sum(g[name][k] for g in gens) for k in ("taken", "reclaimed")}
    pageout = sum(g["pageout"] for g in gens)
    check(pageout == used["anon"]["taken"] > 0 and
          used["file"]["taken"] == used["file"]["reclaimed"] > 0, used)
    other = check_pressure(take, suite, a, v0, used, pageout, False)
    print(f"{suite} rounds={[g['count'] for g in gens]} used={used} other={other}")
