"""Check an idle-ticket refusal against the final ledger and daemon policy."""
from check_quota_daemon import LOG, PAIRED, amounts, preferred
from check_repeat import check, fields

NAMES = ("anon", "file", "active", "active_anon")


def keys(prefix):
    return " ".join(prefix + "_" + name for name in NAMES)


def read_stop(take, g, policy="bg-deep", conserve=False):
    r = fields(take("QD_BG_STOP "), "gen reason accepted priority age_mask " +
               keys("before") + " cap_anon cap_file " + keys("want") + " " + keys("left"))
    check(r["gen"] == g["gen"], r)
    if not r["reason"]:
        check(not any(v for k, v in r.items() if k != "gen"), r)
        return r
    check(g["reason"] == "pri" and r["accepted"] == g["count"] and
          r["priority"] <= 12 and r["age_mask"] <= 3, r)
    left = [g[k]["queued"] for k in NAMES]
    check(left == [r["left_" + k] for k in NAMES], r)
    limit = 512 if policy in ("bg-compact", "bg-trim") else 2048
    b = r["before_anon"] + r["before_file"]
    if policy in PAIRED:
        a, f = r["before_anon"], r["before_file"]
        want = (a, f) if b <= limit and not (a and f) else (0, 0)
        check([*want, 0, 0] == [r["want_" + k] for k in NAMES], r)
        check(b > 0 and left[2:] == [0, 0], r)
        if a:
            eligible = not (f or r["cap_file"] or (r["age_mask"] & 1 and r["before_active"]) or
                            (r["age_mask"] & 2 and r["before_active_anon"])) and a <= r["cap_anon"]
        else:
            eligible = not (r["age_mask"] & 1 or r["before_active_anon"])
        tests = ((2, not eligible), (3, f and not r["cap_file"]), (4, b > limit),
                 (9, f > r["cap_file"]), (10, a > left[0]), (11, f > left[1]),
                 (12, g["count"] == (96 if policy in LOG else 64)))
        check(next((code for code, match in tests if match), None) == r["reason"], r)
        return r
    service = g.get("service", 0)
    clean = any((flag & 12) == 8 for flag in g["anon_raw"]) if service else None
    a, f = amounts(policy, b, volume=service, clean=clean) if b <= limit else (0, 0)
    af, aa = r["before_active"], r["before_active_anon"]
    mask = r["age_mask"]
    file_age = (af+1)//2 if mask & 1 and af <= limit else 0
    anon_age = (aa+1)//2 if mask & 2 and aa <= limit else 0
    check([a, f, file_age, anon_age] == [r["want_" + k] for k in NAMES], r)
    if policy == "bg-span" and r["reason"] == 2:
        # A positive inactive anonymous target cannot be a file trim pass.
        check(r["accepted"] > 0 and 0 < r["before_anon"] <= r["cap_anon"] and
              r["before_file"] == r["cap_file"] == 0 and left[1] > 0, r)
        return r
    if policy == "bg-compact" and r["reason"] == 2:
        check(not r["accepted"] and not (mask & 1) and not r["before_active_anon"] and not r["before_anon"] and
              r["before_file"] == r["cap_file"] > 0, r)
        return r
    if b <= limit and not service:
        a, f = preferred(policy, b, [r["cap_anon"], r["cap_file"]], left, conserve)
    # This fixture requires a refusal independently visible in the quota
    # inputs. Route, permissions and available swap need separate evidence.
    tests = ((3, b and min(r["cap_anon"], r["cap_file"]) == 0),
             (4, b > limit), (7, policy == "bg-span-cap" and b > 512), (8, a > r["cap_anon"]), (9, f > r["cap_file"]),
             (10, a > left[0]), (11, f > left[1]), (12, g["count"] == 64),
             (13, mask & 2 and aa > limit), (14, anon_age > left[3]),
             (15, mask & 1 and af > limit), (16, file_age > left[2]))
    check(next((code for code, match in tests if match), None) == r["reason"], r)
    return r
