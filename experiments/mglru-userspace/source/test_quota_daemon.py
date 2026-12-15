"""Exercise the C policy and reporter against an independent Python replay."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from check_quota_daemon import FOLLOW, SIX, HISTORY, LIVE, TWO, JOINT, KEEP, SPAN, POLICIES, PLANS, WIDE, TRI, verify_text


class TestQuotaDaemon(unittest.TestCase):
    def test_refresh_shortage(self):
        from check_quota_daemon import preferred, alternate
        for b in range(4, 513):
            self.assertEqual(alternate(b, True), -(-b // 5))
        caps = [308, 176]
        left = [188, 53]
        self.assertEqual(preferred("bg-alt", 219, caps, left), (55, 164))
        self.assertEqual(preferred("bg-alt", 219, caps, left, True), (175, 44))
        for cap, remain in (([174, 176], left), (caps, [174, 53]), (caps, [188, 43])):
            self.assertEqual(preferred("bg-alt", 219, cap, remain, True), (55, 164))

    def test_proactive_route(self):
        log = self.logs["proactive-half"]
        for old, new in (("proactive=47", "proactive=46"),
                         ("direct=0 kswapd=0", "direct=1 kswapd=0"),
                         ("proactive=144", "proactive=0")):
            with self.subTest(old=old):
                self.assertIn(old, log)
                with self.assertRaises(ValueError):
                    verify_text(log.replace(old, new, 1), "proactive-half")

    def test_bg_upper_budget(self):
        log = self.logs["bg-wide"]
        for old, new in (("before=1023 assigned=512", "before=1023 assigned=511"),
                         ("before=1024 assigned=512", "before=1025 assigned=512"),
                         ("assigned_anon=256 assigned_file=768", "assigned_anon=255 assigned_file=769"),
                         ("direct=0 kswapd=255", "direct=255 kswapd=0")):
            with self.subTest(old=old):
                self.assertIn(old, log)
                with self.assertRaises(ValueError):
                    verify_text(log.replace(old, new, 1), "bg-wide")

    def test_bg_route(self):
        log = self.logs["bg-half"]
        for count in (47, 144):
            old = f"direct=0 kswapd={count} "
            self.assertIn(old, log)
            with self.assertRaises(ValueError):
                verify_text(log.replace(old, f"direct={count} kswapd=0 ", 1), "bg-half")
        with self.assertRaises(ValueError):
            verify_text(log.replace("policy=bg-half", "policy=tail-half"), "tail-half")

    def test_tail_rows(self):
        log = self.logs["tail-half"]
        for old, new in (("calls=2 ", "calls=1 "), ("before=64 assigned=32", "before=64 assigned=64"),
                         ("isolated=31 aged=30", "isolated=31 aged=32"), ("reserved=0", "reserved=1"),
                         ("QD_TAIL gen=2", "QD_TAIL gen=3")):
            with self.subTest(old=old):
                self.assertIn(old, log)
                with self.assertRaises(ValueError):
                    verify_text(log.replace(old, new, 1), "tail-half")

    def test_quad_rows(self):
        log = self.logs["quad-half"]
        for old, new in (("seq_active_anon=13 ", "seq_active_anon=9 "),
                         ("window=3 seq=16 ", "window=2 seq=16 "),
                         ("age_anon_hash=", "age_anon_hash=0"),
                         ("before=511 assigned=256 ", "before=511 assigned=255 "),
                         ("name=active_anon selected=1536", "name=active_anon selected=0")):
            with self.subTest(old=old):
                self.assertIn(old, log)
                with self.assertRaises(ValueError):
                    verify_text(log.replace(old, new, 1), "quad-half")

    @classmethod
    def setUpClass(cls):
        root = Path(__file__).resolve().parent
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "samples"
            subprocess.run(["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                            "-I", str(root / "include"), "-idirafter", str(root / "../../../include/uapi"), str(root / "test-quota-daemon.c"),
                            "-o", str(exe)], check=True)
            cls.logs = {p: subprocess.check_output([exe, p], text=True) for p in POLICIES + PLANS + WIDE + TRI + SPAN + JOINT + ("bg-file",)}
            cls.flex = subprocess.check_output([exe, "bg-flex"], text=True)
            cls.flex_probe = subprocess.check_output([exe, "bg-flex-probe"], text=True)
            cls.service = {suffix: subprocess.check_output([exe, "bg-service" + suffix], text=True)
                           for suffix in ("", "-half", "-cold", "-next")}

    def test_history(self):
        from check_quota_daemon import retained
        self.assertEqual(retained([5, 3], "bg-lru", [7]), 5)
        self.assertEqual(retained([5, 3], "bg-lfu", [3, 5]), 5)
        self.assertEqual(retained([5, 3], "bg-lfu", [3, 3, 5]), 3)
        self.assertEqual(retained([5, 3], "bg-lru", [3, 3, 5]), 5)
        for policy in HISTORY:
            log = self.logs[policy]
            for bad in ("", "1,,2", "-1", "18446744073709551616", ",".join(["123"]*33)):
                with self.subTest(policy=policy, bad=bad), self.assertRaises(ValueError):
                    verify_text(log.replace(next(x for x in log.splitlines() if x.startswith("QD_HISTORY gen=1 ")),
                                            f"QD_HISTORY gen=1 ids={bad}"), policy)

    def test_failed_update(self):
        from check_quota_daemon import verify_daemon

        policy = LIVE[0]
        first, second = self.logs[policy].split("QD_HISTORY gen=2 ", 1)
        refusal = "QD_REJECT gen=2 history_errno=11"

        def replay(text):
            lines = iter(text.splitlines())

            def take(prefix):
                line = next(lines, "")
                if not line.startswith(prefix):
                    raise ValueError(line)
                return line

            result = verify_daemon(take, policy, reject=11)
            self.assertIsNone(next(lines, None))
            return result

        self.assertEqual(len(replay(first + refusal)), 1)
        for bad in (refusal, first, first + refusal.replace("11", "22"),
                    first + "QD_STOP staged=1 retired=1 retries=0",
                    first + "QD_HISTORY gen=2 " + second):
            with self.assertRaises(ValueError):
                replay(bad)
        with self.assertRaises(ValueError):
            verify_text(first + refusal, policy)

    def test_warm_choice(self):
        from check_quota_daemon import verify_daemon

        for policy, best, other in zip(TWO, (1120, 3114), (123, 2117)):
            log = self.logs[policy]

            def replay(text):
                rows = iter(text.splitlines())

                def take(prefix):
                    line = next(rows, "")
                    if not line.startswith(prefix):
                        raise ValueError(line)
                    return line

                verify_daemon(take, policy, warm=True)
                self.assertIsNone(next(rows, None))

            entry = f"QD_WARM gen=2 index={best} reads=3"
            marker = "QD_PICK gen=2 name=anon window=0 "
            self.assertIn(marker, log)
            full = log.replace(marker, entry + "\n" + marker, 1)
            replay(full)
            for bad in ("", entry.replace("gen=2", "gen=1"),
                        entry.replace("reads=3", "reads=2"),
                        entry.replace(str(best), str(other))):
                with self.subTest(policy=policy, bad=bad), self.assertRaises(ValueError):
                    replay(full.replace(entry, bad))
            with self.assertRaises(ValueError):
                verify_text(full, policy)

    def test_joint(self):
        for p in JOINT:
            log = self.logs[p]
            records = verify_text(log, p)
            for r, n in zip(records, (2561, 2893, 3071, 3072)):
                self.assertEqual(r["offsets"], [(i*997+123) % 8192 for i in range(n)])
                self.assertEqual(r["file"]["selected"], n - 1 - (p in TWO))
            modes = TWO if p in TWO else LIVE if p in LIVE else HISTORY[:2] if p in HISTORY else JOINT[:2]
            other = modes[1] if p == modes[0] else modes[0]
            if p in HISTORY:
                for i, record in enumerate(records):
                    if p in TWO:
                        self.assertEqual(record["retained"], {123, 1120} if p == TWO[0] else {2117, 3114})
                        continue
                    choose_first = p.startswith("bg-lfu") ^ (p in LIVE and i == 0)
                    self.assertEqual(record["saved"], 123 if choose_first else 1120)
                with self.assertRaises(ValueError):
                    verify_text(log.replace("QD_HISTORY gen=2 ids=123", "QD_HISTORY gen=2 ids=124"), p)
            for a, b in ((p, other), ("ids=123,1120,", "ids=123,123,"),
                         ("seq=8 start=0", "seq=7 start=0"), ("seq=13 start=0", "seq=12 start=0")):
                self.assertIn(a, log)
                with self.assertRaises(ValueError):
                    verify_text(log.replace(a, b), other if a == p else p)

    def test_offsets(self):
        for policy in KEEP:
            log = self.logs[policy]
            records = verify_text(log, policy)
            for r, n in zip(records, [2561, 2893, 3071, 3072]):
                self.assertEqual(r["offsets"], list(range(n)))
                self.assertEqual(r["file"]["selected"], n-1)
            for old, new in (("ids=0,1,", "ids=1,1,"), ("start=32", "start=33"),
                             ("ids=0,1,", "ids=1,"), ("seq=6 ", "seq=7 ")):
                self.assertIn(old, log)
                with self.assertRaises(ValueError):
                    verify_text(log.replace(old, new, 1), policy)
            other = KEEP[1] if policy == KEEP[0] else KEEP[0]
            with self.assertRaises(ValueError):
                verify_text(log.replace(policy, other), other)

    def test_partial_file(self):
        for policy, taken in zip(SPAN, (2049, 1025, 513)):
            log = self.logs[policy]
            records = verify_text(log, policy)
            selected = [2561, 2893, 3071, 3072]
            if policy.endswith("-half"):
                selected = [(n+1)//2 for n in selected]
            self.assertEqual([r["file"]["selected"] for r in records], selected)
            self.assertEqual(records[1]["file"]["taken"], taken)
            for edit in ("", "0"*513):
                broken = log.replace("window=5 seq=11 flags=1 ", "window=5 seq=11 flags="+edit+" ", 1)
                self.assertNotEqual(broken, log)
                with self.assertRaises(ValueError):
                    verify_text(broken, policy)

    def test_file_only(self):
        policy = "bg-file"
        log = self.logs[policy]
        cases = verify_text(log, policy)
        self.assertEqual([x["file"]["taken"] for x in cases], [0, 2049, 0, 0])
        self.assertEqual(cases[2]["file"]["dropped"], 2240)
        for key in ("anon", "active", "active_anon"):
            self.assertTrue(all(x[key]["selected"] == 0 for x in cases))
        for old, new in (("window=4", "window=3"), ("file=2240", "file=2241"),
                         ("assigned_file=2048", "assigned_file=2047"),
                         ("before_anon=0", "before_anon=1"), ("seq_anon=0", "seq_anon=1")):
            self.assertIn(old, log)
            with self.assertRaises(ValueError):
                verify_text(log.replace(old, new, 1), policy)

    def test_policies(self):
        for policy, log in self.logs.items():
            if policy in SPAN + JOINT + ("bg-file",):
                continue
            cases = verify_text(log, policy)
            self.assertEqual([e["count"] for e in cases], [0, 2, 0, 0])
            self.assertEqual(cases[2]["anon"]["dropped"], 2688 if policy in SIX else 1792 if policy in ("bg-deep", "bg-reserve", "bg-alt") else 768 if policy in ("bg-compact", "bg-trim") else 1536 if policy in WIDE + TRI else 384)
            if policy in PLANS + WIDE + TRI:
                row = cases[1]["rows"][0]
                self.assertEqual((row["before_anon"], row["before_file"]), (0, 1))
                self.assertEqual(row["assigned_anon"], int(policy[5:] in ("anon", "balanced")))
                with self.assertRaises(ValueError):
                    verify_text(log.replace("cap_anon=1 ", "cap_anon=0 ", 1), policy)
                continue
            self.assertEqual(cases[1]["rows"][0]["assigned_anon"],
                             {"anon": 5, "file": 1, "balanced": 3}[policy])

    def test_follow_replay(self):
        from check_bg_quota import verify_follow
        from check_bg_stop import keys
        from check_quota_daemon import amounts, verify_daemon

        def replay(text, policy):
            lines = iter(text.splitlines())
            def take(prefix):
                line = next(lines, "")
                self.assertTrue(line.startswith(prefix), prefix)
                return line
            entry, = verify_daemon(take, policy, stop=True)
            self.assertIsNone(next(lines, None))
            return entry

        # The eighth assignment needs 384 slots beyond the original file
        # queue. The even mask supplies exactly 384 from rows 0 through 6.
        for policy, digit, count in zip(FOLLOW, "f05", (800, 0, 400)):
            self.assertEqual(amounts(policy, 802), (267, 535))
            self.assertEqual(amounts(policy, 1025), (512, 513))
            if not count:
                continue
            allow = digit * (42 * 16)
            saved = digit * (12 * 16) + "00000000" + digit * 8 + "0" * (29 * 16)
            prefix = self.logs[policy].partition("QD_RETIRE ")[0]
            rows = [f"QD_FOLLOW gen=1 allow={allow} saved={saved}",
                    "QD_NODE_AGE gen=1 pages=32 calls=3 before=96 assigned=96 taken=96 isolated=96 aged=96",
                    "QD_RETIRE gen=1 reason=stop waits=0 count=8 overflow=0"]
            for i, aged in enumerate((112, 112, 112, 112, 112, 112, 96, 32)):
                rows += [
                    f"QD_ROW gen=1 idx={i} before_anon=256 before_file=256 cap_anon=256 cap_file=384 "
                    "priority=4 assigned_anon=128 assigned_file=384 taken_anon=128 taken_file=384 "
                    "isolated_anon=128 isolated_file=384 reclaimed_anon=0 reclaimed_file=384 pageout=128",
                    f"QD_AGE gen=1 idx={i} before={aged*2} assigned={aged} taken={aged} isolated={aged} aged={aged}",
                    f"QD_AGE_ANON gen=1 idx={i} before=128 assigned=64 taken=64 isolated=64 aged=64",
                ]
            rows.append("QD_TAIL gen=1 calls=0 before=0 assigned=0 taken=0 isolated=0 aged=0 reserved=0")
            for name, n in zip(("anon", "file", "active", "active_anon"), (1024, 3072, 800, 608)):
                selected = 2688 + (count if name == "file" else 0)
                rows.append(f"QD_CLASS gen=1 name={name} selected={selected} taken={n} queued={selected-n} "
                            f"dropped=0 isolated={n} reclaimed={n if name == 'file' else 0} "
                            f"direct=0 kswapd={n} fallback=0")
            fields = "reason accepted priority age_mask " + keys("before") + " cap_anon cap_file " + keys("want") + " " + keys("left")
            rows += ["QD_DONE gen=1 pageout=1024",
                     "QD_BG_STOP gen=1 " + " ".join(k+"=0" for k in fields.split()),
                     "QD_STOP staged=1 retired=1 retries=0"]
            text = prefix + "\n".join(rows)
            g = replay(text, policy)
            self.assertEqual(g["follow"], count)
            self.assertEqual(g["node_age"]["taken"], 96)
            self.assertEqual(g["active_anon"]["taken"], 608)
            c = dict(pgscan=4096, pgsteal=3072, pgrefill=1408, pgdeactivate=1408)
            verify_follow(policy, g, c)
            if policy == "bg-follow":
                for k in c:
                    with self.assertRaises(ValueError):
                        verify_follow(policy, g, c | {k: c[k]+1})
            else:
                # Preserve final totals but move 32 slots to the eighth row.
                # They cannot satisfy the reservation for that same row.
                late = text.replace("before=224 assigned=112 taken=112 isolated=112 aged=112",
                                    "before=160 assigned=80 taken=80 isolated=80 aged=80", 1)
                late = late.replace("before=64 assigned=32 taken=32 isolated=32 aged=32",
                                    "before=128 assigned=64 taken=64 isolated=64 aged=64")
                with self.assertRaises(ValueError):
                    replay(late, policy)
            for old, new in (("allow="+digit, "allow=0"), ("saved="+digit, "saved=0"),
                             ("saved="+saved, "saved="+saved[16:]+saved[:16]),
                             ("aged=112", "aged=111"), ("QD_FOLLOW gen=1", "QD_FOLLOW gen=2"),
                             ("QD_NODE_AGE gen=1", "QD_NODE_AGE gen=2"), ("pages=32", "pages=31"),
                             ("calls=3", "calls=2"), ("before=96", "before=95"),
                             ("assigned=96", "assigned=95"), ("taken=96", "taken=95"),
                             ("isolated=96", "isolated=95"), ("aged=96", "aged=95"),
                             ("taken=608 queued=2080", "taken=512 queued=2176"),
                             ("file selected="+str(2688+count), "file selected=2688")):
                self.assertIn(old, text)
                with self.subTest(policy=policy, field=old[:10]), self.assertRaises(ValueError):
                    replay(text.replace(old, new, 1), policy)

    def test_follow_node_control(self):
        from check_bg_quota import verify_follow
        g = dict(anon=dict(taken=1000, reclaimed=0), file=dict(taken=3000, reclaimed=3000),
                 active=dict(taken=800), active_anon=dict(taken=128), aging=[dict(aged=800)],
                 aging_anon=[dict(aged=128)], tail=dict(aged=0), follow=800,
                 stop=dict(reason=0), reason="stop", node_age=dict(pages=0, calls=0, aged=0))
        c = dict(pgscan=4000, pgsteal=3000, pgrefill=992, pgdeactivate=992)
        verify_follow("bg-follow", g, c)
        for n in (928, 991, 993):
            with self.assertRaises(ValueError):
                verify_follow("bg-follow", g, c | dict(pgrefill=n, pgdeactivate=n))
        g.update(node_age=dict(pages=16, calls=4, aged=64), active_anon=dict(taken=192))
        verify_follow("bg-follow", g, c)
        with self.assertRaises(ValueError):
            verify_follow("bg-follow", g, c | dict(pgdeactivate=1024, pgrefill=1024))

    def test_follow_zero(self):
        from check_bg_quota import verify_follow
        from check_quota_daemon import read_follow
        line = "QD_FOLLOW gen=1 allow=" + "0" * 672 + " saved=" + "0" * 672
        self.assertEqual(read_follow(line, 1, "bg-follow-zero"), (0, 0))
        with self.assertRaises(ValueError):
            read_follow(line[:-1], 1, "bg-follow-zero")
        g = dict(anon=dict(taken=1, reclaimed=0), file=dict(taken=2500, reclaimed=2500),
                 active=dict(taken=1), active_anon=dict(taken=32), aging=[dict(aged=1)],
                 node_age=dict(pages=32, calls=1, aged=32),
                 aging_anon=[], tail=dict(aged=0), follow=0, stop=dict(reason=11), reason="pri")
        c = dict(pgscan=2502, pgsteal=2501, pgrefill=33, pgdeactivate=33)
        with self.assertRaises(ValueError):
            verify_follow("bg-follow-zero", g | dict(node_age=dict(pages=32, calls=0, aged=0)), c)
        verify_follow("bg-follow-zero", g, c)
        with self.assertRaises(ValueError):
            verify_follow("bg-follow-zero", g, c | dict(pgsteal=2500))
        with self.assertRaises(ValueError):
            verify_follow("bg-follow-zero", g | dict(stop=dict(reason=0), reason="stop"), c)

    @staticmethod
    def flex_generation(gen, offers, sizes, a, f, cached=0):
        from check_bg_stop import keys
        reason = "timer" if gen == 1 else "stop"
        allow = "".join(f"{((1 << sizes[2]) - 1) >> i & (2**64-1):016x}" for i in range(0, 2688, 64))
        saved = "00000000ffffffff" + "0" * 656
        rows = [f"QD_REFRESH gen={gen} again=0 busy=0 intr=0", offers.rstrip(),
                f"QD_FOLLOW gen={gen} allow={allow} saved={saved}",
                f"QD_NODE_AGE gen={gen} pages=32 calls=1 before=32 assigned=32 taken=32 isolated=32 aged=32",
                f"QD_RETIRE gen={gen} reason={reason} waits=0 count=1 overflow=0",
                f"QD_ROW gen={gen} idx=0 before_anon=64 before_file=32 cap_anon=96 cap_file=96 "
                f"priority=4 assigned_anon={a} assigned_file={f} taken_anon={a} taken_file={f} "
                f"isolated_anon={a} isolated_file={f} reclaimed_anon={cached} reclaimed_file={f} pageout={a-cached}"]
        for age in ("QD_AGE", "QD_AGE_ANON"):
            rows.append(f"{age} gen={gen} idx=0 before=64 assigned=32 taken=32 isolated=32 aged=32")
        rows.append(f"QD_TAIL gen={gen} calls=1 before=32 assigned=16 taken=16 isolated=16 aged=16 reserved=0")
        for name, n, selected in zip(("anon", "file", "active", "active_anon"), (a, f, 32, 80), sizes):
            selected += 32 if name == "file" else 0
            reclaimed = {"anon": cached, "file": f}.get(name, 0)
            rows.append(f"QD_CLASS gen={gen} name={name} selected={selected} taken={n} queued={selected-n} "
                        f"dropped=0 isolated={n} reclaimed={reclaimed} "
                        f"direct=0 kswapd={n} fallback=0")
        fields = "reason accepted priority age_mask " + keys("before") + " cap_anon cap_file " + keys("want") + " " + keys("left")
        rows += [f"QD_DONE gen={gen} pageout={a-cached}",
                 f"QD_BG_STOP gen={gen} " + " ".join(k+"=0" for k in fields.split())]
        return "\n".join(rows)

    def test_service_budget(self):
        from check_quota_daemon import amounts, verify_daemon
        for b, wanted in ((0, (0, 0)), (1, (0, 1)), (2, (1, 1)), (512, (96, 288)),
                          (513, (128, 257)), (1024, (256, 512)), (1025, (384, 385)),
                          (2048, (768, 768))):
            self.assertEqual(amounts("bg-flex", b, volume=75, clean=False), wanted)
        self.assertEqual(amounts("bg-flex", 1, volume=50, clean=True), (1, 0))
        for options in (dict(service=49), dict(service=101), dict(service=75.5),
                        dict(service=75, cycle=True), dict(service=75, probe=True),
                        dict(service=75, node_pages=0), dict(service=75, volume=75)):
            with self.subTest(options=options), self.assertRaises(ValueError):
                verify_daemon(None, "bg-follow", stop=True, refresh=True, **options)

    def test_service(self):
        sizes = [5100, 2180, 2077, 1737]
        end = "QD_REFRESH gen=0 again=0 busy=0 intr=0\nQD_STOP staged=1 retired=1 retries=0"
        for suffix, percent, a, f in (("", None, 64, 32), ("-half", 50, 32, 16)):
            sample = self.flex_generation(1, self.service[suffix], sizes, a, f, cached=a)
            log = sample + "\n" + end
            entry, = verify_text(log, "bg-service", percent)
            self.assertEqual(entry["service"], percent or 100)
            self.assertEqual(entry["anon_fifo"][:a], [8, 9] * (a // 2))
            with self.assertRaises(ValueError):
                verify_text(log, "bg-service", 100 if percent else 50)
        cold = self.flex_generation(1, self.service["-cold"], sizes, 18, 54)
        warm = self.flex_generation(2, self.service["-next"], sizes, 48, 24, cached=48)
        # With a native budget of 96 the cold table needs 54 file pages,
        # one above this pass's cap. The next generation has clean swap.
        cold = cold.partition("QD_BG_STOP ")[0].replace("reason=timer", "reason=pri") + (
            "QD_BG_STOP gen=1 reason=9 accepted=1 priority=4 age_mask=3 "
            "before_anon=64 before_file=32 before_active=64 before_active_anon=64 cap_anon=96 cap_file=53 "
            "want_anon=18 want_file=54 want_active=32 want_active_anon=32 "
            "left_anon=5082 left_file=2158 left_active=2045 left_active_anon=1657")
        log = "\n".join((cold, warm, end.replace("=1", "=2")))
        first, second = verify_text(log, "bg-service", 75)
        self.assertEqual(first["stop"]["reason"], 9)
        self.assertEqual(first["anon_fifo"], first["anon_raw"])
        self.assertEqual(second["offers"], [5100, 2180, 2333, 1801])
        self.assertEqual(second["anon_fifo"][:48], [8, 9] * 24)
        for old, new in (("QD_VOLUME gen=1 percent=75", "QD_VOLUME gen=1 percent=100"),
                         ("QD_VOLUME gen=2 percent=75\n", ""), ("policy=bg-flex", "policy=bg-service"),
                         ("seq_file=13 hash=", "seq_file=13 hash=0"), ("alt_hash=", "alt_hash=0"),
                         ("QD_FIRST gen=1 window=0 mask=0", "QD_FIRST gen=1 window=0 mask=1"),
                         ("cap_file=53", "cap_file=54"), ("want_anon=18 want_file=54", "want_anon=24 want_file=72"),
                         ("reason=9", "reason=8"), ("assigned_anon=48", "assigned_anon=47")):
            self.assertIn(old, log)
            with self.subTest(old=old), self.assertRaises(ValueError):
                verify_text(log.replace(old, new, 1), "bg-service", 75)
        for a, f in ((0, 0), (24, 72), (48, 24)):
            wrong = self.flex_generation(1, self.service["-cold"], sizes, a, f)
            with self.subTest(a=a, f=f), self.assertRaises(ValueError):
                verify_text(wrong + "\n" + end, "bg-service", 75)

    def test_cycle(self):
        from check_quota_daemon import amounts, verify_daemon

        def replay(text, probe=False):
            lines = iter(text.splitlines())
            def take(prefix):
                line = next(lines, "")
                if not line.startswith(prefix):
                    raise ValueError(prefix)
                return line
            result = verify_daemon(take, "bg-follow", stop=True, refresh=True, cycle=True, probe=probe)
            self.assertIsNone(next(lines, None))
            return result

        generation = self.flex_generation
        first = generation(1, self.logs["bg-follow"].partition("QD_RETIRE ")[0], [2688]*4, 24, 72)
        second = generation(2, self.flex, [5100, 2180, 2077, 1737], 64, 32, cached=64)
        end = "QD_REFRESH gen=0 again=0 busy=0 intr=0\nQD_STOP staged=2 retired=2 retries=0"
        one, two = replay("\n".join((first, second, end)))
        self.assertEqual(one["offers"], [3072]*4)
        self.assertEqual(two["policy"], "bg-flex")
        self.assertEqual((two["anon"]["reclaimed"], two["pageout"]), (64, 0))
        self.assertEqual(two["offers"], [5100, 2180, 2333, 1801])
        self.assertEqual(two["anon_fifo"], [8, 9]*637 + [0, 1, 4, 5, 12, 13]*637 + [0, 1, 4, 5])
        raw = [0, 1, 4, 5, 8, 9, 12, 13] * 637 + [0, 1, 4, 5]
        self.assertEqual(one["anon_raw"], one["anon_fifo"])
        self.assertEqual(two["anon_raw"], raw)
        probe = generation(2, self.flex_probe, [5100, 2180, 2077, 1737], 64, 32, cached=16)
        both = "\n".join((first, probe, end))
        _, observed = replay(both, probe=True)
        self.assertEqual(observed["anon_raw"], raw)
        self.assertEqual(observed["anon_fifo"], raw[:1536] + raw[2560:2576] + raw[1536:2560] + raw[2576:])
        with self.assertRaises(ValueError):
            replay(both)
        with self.assertRaises(ValueError):
            replay("\n".join((first, second, end)), probe=True)
        for old, new in (("window=2 mask=f", "window=2 mask=7"),
                         ("window=3 mask=0", "window=3 mask=1"),
                         ("window=5 mask=000000000000ffff", "window=5 mask=000000000001fffe")):
            self.assertIn(old, both)
            with self.subTest(old=old), self.assertRaises(ValueError):
                replay(both.replace(old, new, 1), probe=True)
        self.assertEqual(amounts("bg-flex", 1), (1, 0))
        self.assertEqual(amounts("bg-flex", 2048), (1366, 682))
        for old, new in (("seq=25 ", "seq=24 "), ("seq_file=37 ", "seq_file=31 "),
                         ("policy=bg-flex", "policy=bg-follow"), ("active=2077", "active=2333"),
                         ("window=10 seq=35 flags= ", "window=10 seq=35 flags=0 "),
                         ("window=5 seq=42 flags= mask=0", "window=5 seq=42 flags= mask=1"),
                         ("QD_FIRST gen=2 window=0 mask=3", "QD_FIRST gen=2 window=0 mask=1"),
                         ("QD_FIRST gen=2 window=11 mask=0", "QD_FIRST gen=2 window=11 mask=1"),
                         ("assigned_anon=64", "assigned_anon=65"), ("allow=f", "allow=7"),
                         ("file selected=2212", "file selected=2180")):
            self.assertIn(old, second)
            with self.subTest(old=old), self.assertRaises(ValueError):
                replay("\n".join((first, second.replace(old, new, 1), end)))

    def test_cycle_probe_partial(self):
        from check_quota_daemon import read_first, verify_daemon
        with self.assertRaisesRegex(ValueError, "probe requires cycle"):
            verify_daemon(None, "bg-follow", probe=True)
        raw = [0] * 1536 + [1] * 1024 + [4] * 5
        def take(_):
            w = next(indices)
            bits = "f" * 128 if w < 3 else "000000000000001f" + "0" * 112 if w == 5 else "0" * 128
            return f"QD_FIRST gen=3 window={w} mask={bits}"
        indices = iter(range(12))
        self.assertEqual(read_first(take, 3, raw, True), [0]*1536 + [4]*5 + [1]*1024)
        indices = iter(range(12))
        with self.assertRaises(ValueError):
            read_first(take, 3, raw[:-1], True)

    def test_six_split(self):
        from check_quota_daemon import preferred, alternate
        caps = [1255, 665]
        left = [895, 464]
        self.assertEqual(preferred("bg-six", 860, caps, left), (215, 645))
        self.assertEqual(preferred("bg-six-split", 860, caps, left), (614, 246))
        for available in ([613, 464], [895, 245]):
            self.assertEqual(preferred("bg-six-split", 860, caps, available), (215, 645))
        self.assertEqual(alternate(1024, policy="bg-six-split"), 293)
        self.assertEqual(alternate(1025, policy="bg-six-split"), 0)
        with self.assertRaises(ValueError):
            verify_text(self.logs["bg-six"].replace("policy=bg-six ", "policy=bg-six-split "), "bg-six-split")

    def test_six_shape(self):
        log = self.logs["bg-six"]
        for old, new in (("window=5 seq=24 ", "window=5 seq=23 "),
                         ("seq_file=7 ", "seq_file=5 "),
                         ("active_anon=2688 ", "active_anon=1792 "),
                         ("policy=bg-six ", "policy=bg-alt ")):
            with self.subTest(old=old):
                self.assertIn(old, log)
                with self.assertRaises(ValueError):
                    verify_text(log.replace(old, new, 1), "bg-six")
        with self.assertRaises(ValueError):
            verify_text(log, "bg-alt")

    def test_wide_shape(self):
        log = self.logs["wide-file"]
        for old, replacement in (("window=3 seq=8 ", "window=3 seq=7 "),
                                 ("window=2 seq=3 ", "window=1 seq=3 "),
                                 ("seq_file=5 ", "seq_file=2 "),
                                 ("selected=1536 ", "selected=384 ")):
            with self.subTest(old=old), self.assertRaises(ValueError):
                verify_text(log.replace(old, replacement, 1), "wide-file")

    def test_active_rows(self):
        log = self.logs["tri-half"]
        for old, new in (("seq_active=9 ", "seq_active=8 "), ("age_hash=", "age_hash=0"),
                         ("before=3 assigned=2 ", "before=3 assigned=3 "),
                         ("aged=253", "aged=256"), ("window=3 seq=12 ", "window=2 seq=12 "),
                         ("name=active selected=1536", "name=active selected=0")):
            self.assertIn(old, log)
            with self.subTest(old=old), self.assertRaises(ValueError):
                verify_text(log.replace(old, new, 1), "tri-half")

    def test_corruption(self):
        log = self.logs["anon"]
        for before, after in (
            ("seq=2 ", "seq=3 "), ("flags=444", "flags=144"), ("mask=", "mask=0"),
            ("policy=anon", "policy=file"), ("hash=51", "hash=52"), ("gen=2", "gen=3"),
            ("count=2", "count=3"), ("overflow=0", "overflow=1"), ("waits=0", "waits=2001"),
            ("reason=timer", "reason=stop"), ("priority=9", "priority=0"), ("idx=1", "idx=0"),
            ("assigned_anon=5", "assigned_anon=4"), ("cap_anon=6", "cap_anon=4"),
            ("taken_file=1", "taken_file=2"), ("isolated_anon=5", "isolated_anon=4"),
            ("reclaimed_file=1", "reclaimed_file=0"), ("pageout=5", "pageout=6"),
            ("queued=384", "queued=383"), ("dropped=384", "dropped=0"),
            ("fallback=0", "fallback=1"), ("retired=4", "retired=3"), ("QD_DONE", "QD_STAGED"),
        ):
            with self.subTest(before=before):
                self.assertIn(before, log)
                with self.assertRaises(ValueError):
                    verify_text(log.replace(before, after, 1), "anon")
        for text in (log.rsplit("QD_STOP", 1)[0], log + log):
            with self.assertRaises(ValueError):
                verify_text(text, "anon")


if __name__ == "__main__":
    unittest.main()
