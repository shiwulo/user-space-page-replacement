#!/usr/bin/env python3
"""Shared allowlist for the host launcher and serial verifier."""
import sys


SUITES = {}
CONCURRENT = set()


def register(disk, cpus, nodes, concurrent, names):
    for name in names.split():
        for suite in ([name[:-1]+s for s in "01"] if name.endswith("@") else [name]):
            if suite in SUITES:
                raise ValueError(f"duplicate batch suite {suite}")
            SUITES[suite] = (disk, cpus, nodes)
            if concurrent:
                CONCURRENT.add(suite)


# @ expands a pair of mirrored cases.
register('dual', 2, 1, False, 'access-observe access-scope access-tie-cold@ access-scan-off access-scan-on access-scan-drop access-scan-path')
register('none', 2, 1, False, """
age-anon large mglru-perf-probe small swap-cascade swap-drain swap-hot swap-native swap-pipe swap-policy
swap-recycle swap-warm
""")

register('single', 2, 1, False, """
age bulk busy charge controls file follow handoff hint hot-chain hot-daemon hot-empty hot-even
hot-expire hot-fault hot-half hot-native hot-odd hot-paired hot-policy hot-zero kswapd
kswapd-bg-follow-native kswapd-bg-follow-half
kswapd-bg-six-split kswapd-bg-follow kswapd-bg-follow-zero kswapd-bg-follow-even
kswapd-bg-six kswapd-bg-alt kswapd-bg-compact kswapd-bg-continue kswapd-bg-deep kswapd-bg-endguard
kswapd-bg-file kswapd-bg-historyguard kswapd-bg-keep-high kswapd-bg-keep-high-one
kswapd-bg-keep-low kswapd-bg-keep-low-one kswapd-bg-lfu kswapd-bg-lfu-flip kswapd-bg-lfu-live
kswapd-bg-lfu-two kswapd-bg-lfu-two-auto kswapd-bg-lfu-two-mirror kswapd-bg-lfu-two-pair
kswapd-bg-lfu-two-time kswapd-bg-lfu-two-warm kswapd-bg-log kswapd-bg-long kswapd-bg-lru
kswapd-bg-lru-flip kswapd-bg-lru-live kswapd-bg-lru-two kswapd-bg-lru-two-auto
kswapd-bg-lru-two-mirror kswapd-bg-lru-two-pair kswapd-bg-lru-two-time kswapd-bg-lru-two-warm
kswapd-bg-mapguard kswapd-bg-offsetguard kswapd-bg-order-cache kswapd-bg-order-write
kswapd-bg-orderguard kswapd-bg-pair kswapd-bg-pairguard kswapd-bg-probe-high kswapd-bg-probe-low
kswapd-bg-cycle kswapd-bg-cycle-probe kswapd-bg-service50 kswapd-bg-service75 kswapd-bg-service100
kswapd-bg-refresh kswapd-bg-reserve kswapd-bg-reuse kswapd-bg-reuse-audit
kswapd-bg-reuse-audit-map kswapd-bg-reuse-expire kswapd-bg-reuse-new kswapd-bg-reuse-remap
kswapd-bg-reuse-zero kswapd-bg-reuseguard kswapd-bg-span kswapd-bg-span-cap kswapd-bg-span-first
kswapd-bg-span-half kswapd-bg-span-last kswapd-bg-stop kswapd-bg-trim kswapd-bg-trim-guard
kswapd-bg-watch-cache kswapd-bg-watch-split kswapd-bg-watch-write kswapd-bg-wide kswapd-cross
kswapd-daemon kswapd-direct-guard kswapd-empty kswapd-expire kswapd-handoff kswapd-limit
kswapd-native kswapd-pair kswapd-pair-fixed kswapd-pcp kswapd-repeat kswapd-stall
kswapd-tail-half kswapd-wide mglru-epoch mglru-file-cold0 mglru-file-cold1 mglru-max-cold0 mglru-max-cold1 mglru-ring mglru-ringd-cold0 mglru-ringd-cold1 mglru-swap-cold0 mglru-swap-cold1 mglru-swap-noswap mix-anon mix-file mix-noswap mixed policyd policyd-ahead-even
policyd-ahead-odd policyd-cycle-even policyd-cycle-odd policyd-dual-even policyd-dual-odd
policyd-even policyd-lead-even policyd-lead-odd policyd-live-even policyd-live-odd policyd-odd
policyd-random policyd-rush-even policyd-rush-odd policyd-timer-even policyd-timer-odd
policyd-wake-even policyd-wake-odd policyd-watch-even policyd-watch-odd pressure qd-anon
qd-balanced qd-bg-guard qd-blocked qd-budget-guard qd-burst-plan-anon qd-burst-plan-balanced
qd-burst-plan-file qd-burst-plan-only qd-burst-quad-full qd-burst-quad-half qd-burst-tail-full
qd-burst-tail-half qd-burst-tri-early qd-burst-tri-full qd-burst-tri-half qd-burst-tri-light
qd-burst-tri-slim qd-burst-tri-trim qd-burst-wide-anon qd-burst-wide-balanced qd-burst-wide-file
qd-volume-guard qd-flex-guard qd-follow-guard qd-six-guard qd-deep-guard qd-early-guard qd-expire qd-file qd-file-guard qd-long-tail-half qd-long-tri-light
qd-proactive-guard qd-proactive-half qd-quad-guard qd-restart qd-series-anon qd-series-balanced
qd-series-file qd-series-plan-anon qd-series-plan-balanced qd-series-plan-file
qd-series-plan-only qd-stall qd-tail-guard qd-tri-guard qd-wide-guard quota-anon quota-file
quota-off service stream stream-stall
""")

register('single', 2, 2, False, """
qd-proactive-n@
""")

register('dual', 2, 2, False, """
qd-peer-guard qd-proactive-dual@ qd-proactive-pair@ qd-proactive-split@
""")

register('dual', 2, 1, False, """
qd-direct-scope@ qd-direct-split@ qd-proactive-offline@ qd-proactive-scope@
qd-proactive-survive@
""")

register('third', 2, 1, True, "qd-proactive-rollpair@")

register('third', 2, 1, False, """
qd-proactive-rebind@ qd-proactive-recreate@ qd-proactive-replace@ qd-proactive-rolling@
""")

register('dual', 2, 1, True, """
qd-direct-adaptive@ qd-direct-allpte@ qd-direct-anonmap@ qd-direct-audit@ qd-direct-autoage@
qd-direct-autoscan@ qd-direct-bitmap@ qd-direct-both@ qd-direct-burst@ qd-direct-cap@
qd-direct-charge@ qd-direct-choice@ qd-direct-concurrent@ qd-direct-cool@ qd-direct-cycle@
qd-direct-delta@ qd-direct-dense@ qd-direct-during@ qd-direct-epoch@ qd-direct-fixed@
qd-direct-flags@ qd-direct-flush@ qd-direct-history@ qd-direct-lanes@ qd-direct-load@
qd-direct-lock@ qd-direct-long@ qd-direct-mapped@ qd-direct-meter@ qd-direct-mid@
qd-direct-miss@ qd-direct-noextra@ qd-direct-normal@ qd-direct-observe@ qd-direct-plain@
qd-direct-pool@ qd-direct-protect@ qd-direct-ratio@ qd-direct-readback@ qd-direct-rearm@
qd-direct-region@ qd-direct-renew@ qd-direct-reserve@ qd-direct-retain@ qd-direct-retry@
qd-direct-return@ qd-direct-revisit@ qd-direct-sample@ qd-direct-shift@ qd-direct-single@
qd-direct-stride@ qd-direct-touch@ qd-direct-tries@ qd-direct-volume@ qd-direct-watch@
qd-direct-window@ qd-proactive-concurrent@ qd-proactive-lane@ qd-proactive-lock@ qd-proactive-retry@
qd-proactive-timed@
""")

register('dual', 4, 2, True, """
qd-direct-fithigh@ qd-direct-fitlow@ qd-direct-fitmid@ qd-direct-fixedhigh@ qd-direct-fixedlow@
qd-direct-mapctl@ qd-direct-filemap@
qd-direct-inherit@ qd-direct-initial@ qd-direct-nodes@ qd-direct-rebind@ qd-direct-restart@
qd-direct-resume@ qd-direct-survive@ qd-direct-tune@
""")

register('dual', 4, 1, True, """
qd-direct-extend@ qd-direct-four@ qd-direct-native@ qd-direct-override@ qd-direct-ref@
qd-direct-renewal@ qd-direct-rise@ qd-direct-second@ qd-direct-spread@ qd-direct-stay@
qd-direct-tight@
""")


if __name__ == "__main__":
    if len(sys.argv) != 2 or sys.argv[1] not in SUITES:
        sys.exit("expected one suite from " + " ".join(sorted(SUITES)))
    print(*SUITES[sys.argv[1]])
