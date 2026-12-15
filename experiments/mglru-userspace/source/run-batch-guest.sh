#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Run only on a KVM host with a matching experimental x86-64 kernel.
set -euo pipefail
umask 077
case ${1:-} in
    small|large|mix-anon|mix-file|mix-noswap|quota-anon|quota-file|quota-off|qd-file|qd-anon|qd-balanced|qd-series-file|qd-series-anon|qd-series-balanced|qd-series-plan-file|qd-series-plan-anon|qd-series-plan-balanced|qd-series-plan-only|qd-blocked|qd-wide-guard|qd-tri-guard|qd-early-guard|qd-budget-guard|qd-quad-guard|qd-tail-guard|qd-burst-tail-full|qd-burst-tail-half|qd-burst-quad-full|qd-burst-quad-half|qd-burst-tri-trim|qd-burst-tri-slim|qd-burst-tri-early|qd-long-tri-light|qd-long-tail-half|qd-restart|qd-stall|qd-expire|qd-deep-guard|qd-file-guard|qd-bg-guard|qd-proactive-guard|qd-proactive-half|qd-proactive-n0|qd-proactive-n1|qd-proactive-dual0|qd-proactive-dual1|qd-proactive-pair0|qd-proactive-pair1|qd-proactive-split0|qd-proactive-split1|qd-proactive-offline0|qd-proactive-offline1|qd-proactive-survive0|qd-proactive-survive1|qd-proactive-recreate0|qd-proactive-recreate1|qd-proactive-replace0|qd-proactive-replace1|qd-proactive-rebind0|qd-proactive-rebind1|qd-proactive-rolling0|qd-proactive-rolling1|qd-proactive-scope0|qd-proactive-scope1|qd-direct-scope0|qd-direct-scope1|qd-direct-split0|qd-direct-split1|qd-direct-concurrent0|qd-direct-concurrent1|qd-direct-lock0|qd-direct-lock1|qd-direct-audit0|qd-direct-audit1|qd-direct-touch0|qd-direct-touch1|qd-direct-stride0|qd-direct-stride1|qd-proactive-retry0|qd-proactive-retry1|qd-proactive-lock0|qd-proactive-lock1|qd-proactive-timed0|qd-proactive-timed1|qd-proactive-concurrent0|qd-proactive-concurrent1|qd-peer-guard|qd-burst-tri-light|qd-burst-tri-full|qd-burst-tri-half|qd-burst-wide-file|qd-burst-wide-anon|qd-burst-wide-balanced|qd-burst-plan-file|qd-burst-plan-anon|qd-burst-plan-balanced|qd-burst-plan-only|file|age|age-anon|follow|mixed|pressure|bulk|charge|hot-expire|hot-fault|hot-paired|hot-chain|hot-half|hot-zero|hot-native|hot-daemon|hot-empty|hot-policy|hot-even|hot-odd|swap-pipe|swap-cascade|swap-warm|swap-hot|swap-native|swap-recycle|swap-drain|swap-policy|stream|stream-stall|hint|busy|handoff|policyd|policyd-random|policyd-even|policyd-odd|policyd-dual-even|policyd-dual-odd|policyd-live-even|policyd-live-odd|policyd-cycle-even|policyd-cycle-odd|policyd-ahead-even|policyd-ahead-odd|policyd-lead-even|policyd-lead-odd|policyd-wake-even|policyd-wake-odd|policyd-rush-even|policyd-rush-odd|policyd-watch-even|policyd-watch-odd|policyd-timer-even|policyd-timer-odd|service|controls|kswapd|kswapd-handoff|kswapd-tail-half|kswapd-bg-wide|kswapd-bg-deep|kswapd-bg-stop|kswapd-bg-reserve|kswapd-bg-alt|kswapd-bg-compact|kswapd-bg-continue|kswapd-bg-trim|kswapd-bg-file|kswapd-bg-pairguard|kswapd-bg-reuseguard|kswapd-bg-orderguard|kswapd-bg-mapguard|kswapd-bg-log|kswapd-bg-reuse|kswapd-bg-reuse-zero|kswapd-bg-reuse-new|kswapd-bg-order-cache|kswapd-bg-order-write|kswapd-bg-watch-write|kswapd-bg-watch-split|kswapd-bg-keep-low|kswapd-bg-keep-low-one|kswapd-bg-probe-low|kswapd-bg-lfu|kswapd-bg-lfu-two-mirror|kswapd-bg-lru-two-mirror|kswapd-bg-lfu-two-pair|kswapd-bg-lru-two-pair|kswapd-bg-lfu-two-time|kswapd-bg-lru-two-time|kswapd-bg-lfu-two-auto|kswapd-bg-lru-two-auto|kswapd-bg-lfu-two-warm|kswapd-bg-lru-two-warm|kswapd-bg-lfu-two|kswapd-bg-lru-two|kswapd-bg-historyguard|kswapd-bg-lfu-live|kswapd-bg-lru-live|kswapd-bg-lfu-flip|kswapd-bg-lru-flip|kswapd-bg-lru|kswapd-bg-probe-high|kswapd-bg-keep-high-one|kswapd-bg-keep-high|kswapd-bg-watch-cache|kswapd-bg-reuse-expire|kswapd-bg-reuse-remap|kswapd-bg-reuse-audit|kswapd-bg-reuse-audit-map|kswapd-bg-long|kswapd-bg-pair|kswapd-bg-span|kswapd-bg-span-first|kswapd-bg-span-last|kswapd-bg-endguard|kswapd-bg-offsetguard|kswapd-bg-span-half|kswapd-bg-span-cap|kswapd-bg-trim-guard|kswapd-bg-refresh|kswapd-direct-guard|kswapd-native|kswapd-empty|kswapd-expire|kswapd-wide|kswapd-cross|kswapd-limit|kswapd-daemon|kswapd-stall|kswapd-repeat|kswapd-pcp|kswapd-pair|kswapd-pair-fixed) suite=$1 ;;
    *) echo "usage: KERNEL=... BUSYBOX=... $0 small|large|mix-anon|mix-file|mix-noswap|quota-anon|quota-file|quota-off|qd-file|qd-anon|qd-balanced|qd-series-file|qd-series-anon|qd-series-balanced|qd-series-plan-file|qd-series-plan-anon|qd-series-plan-balanced|qd-series-plan-only|qd-blocked|qd-wide-guard|qd-tri-guard|qd-early-guard|qd-budget-guard|qd-quad-guard|qd-tail-guard|qd-burst-tail-full|qd-burst-tail-half|qd-burst-quad-full|qd-burst-quad-half|qd-burst-tri-trim|qd-burst-tri-slim|qd-burst-tri-early|qd-long-tri-light|qd-long-tail-half|qd-restart|qd-stall|qd-expire|qd-deep-guard|qd-file-guard|qd-bg-guard|qd-proactive-guard|qd-proactive-half|qd-proactive-n0|qd-proactive-n1|qd-proactive-dual0|qd-proactive-dual1|qd-proactive-pair0|qd-proactive-pair1|qd-proactive-split0|qd-proactive-split1|qd-proactive-offline0|qd-proactive-offline1|qd-proactive-survive0|qd-proactive-survive1|qd-proactive-recreate0|qd-proactive-recreate1|qd-proactive-replace0|qd-proactive-replace1|qd-proactive-rebind0|qd-proactive-rebind1|qd-proactive-rolling0|qd-proactive-rolling1|qd-proactive-scope0|qd-proactive-scope1|qd-direct-scope0|qd-direct-scope1|qd-direct-split0|qd-direct-split1|qd-direct-concurrent0|qd-direct-concurrent1|qd-direct-lock0|qd-direct-lock1|qd-direct-audit0|qd-direct-audit1|qd-direct-touch0|qd-direct-touch1|qd-direct-stride0|qd-direct-stride1|qd-proactive-retry0|qd-proactive-retry1|qd-proactive-lock0|qd-proactive-lock1|qd-proactive-timed0|qd-proactive-timed1|qd-proactive-concurrent0|qd-proactive-concurrent1|qd-peer-guard|qd-burst-tri-light|qd-burst-tri-full|qd-burst-tri-half|qd-burst-wide-file|qd-burst-wide-anon|qd-burst-wide-balanced|qd-burst-plan-file|qd-burst-plan-anon|qd-burst-plan-balanced|qd-burst-plan-only|file|age|age-anon|follow|mixed|pressure|bulk|charge|hot-expire|hot-fault|hot-paired|hot-chain|hot-half|hot-zero|hot-native|hot-daemon|hot-empty|hot-policy|hot-even|hot-odd|swap-pipe|swap-cascade|swap-warm|swap-hot|swap-native|swap-recycle|swap-drain|swap-policy|stream|stream-stall|hint|busy|handoff|policyd|policyd-random|policyd-even|policyd-odd|policyd-dual-even|policyd-dual-odd|policyd-live-even|policyd-live-odd|policyd-cycle-even|policyd-cycle-odd|policyd-ahead-even|policyd-ahead-odd|policyd-lead-even|policyd-lead-odd|policyd-wake-even|policyd-wake-odd|policyd-rush-even|policyd-rush-odd|policyd-watch-even|policyd-watch-odd|policyd-timer-even|policyd-timer-odd|service|controls|kswapd|kswapd-handoff|kswapd-tail-half|kswapd-bg-wide|kswapd-bg-deep|kswapd-bg-stop|kswapd-bg-reserve|kswapd-bg-alt|kswapd-bg-compact|kswapd-bg-continue|kswapd-bg-trim|kswapd-bg-file|kswapd-bg-pairguard|kswapd-bg-reuseguard|kswapd-bg-orderguard|kswapd-bg-mapguard|kswapd-bg-log|kswapd-bg-reuse|kswapd-bg-reuse-zero|kswapd-bg-reuse-new|kswapd-bg-order-cache|kswapd-bg-order-write|kswapd-bg-watch-write|kswapd-bg-watch-split|kswapd-bg-keep-low|kswapd-bg-keep-low-one|kswapd-bg-probe-low|kswapd-bg-lfu|kswapd-bg-lfu-two-mirror|kswapd-bg-lru-two-mirror|kswapd-bg-lfu-two-pair|kswapd-bg-lru-two-pair|kswapd-bg-lfu-two-time|kswapd-bg-lru-two-time|kswapd-bg-lfu-two-auto|kswapd-bg-lru-two-auto|kswapd-bg-lfu-two-warm|kswapd-bg-lru-two-warm|kswapd-bg-lfu-two|kswapd-bg-lru-two|kswapd-bg-historyguard|kswapd-bg-lfu-live|kswapd-bg-lru-live|kswapd-bg-lfu-flip|kswapd-bg-lru-flip|kswapd-bg-lru|kswapd-bg-probe-high|kswapd-bg-keep-high-one|kswapd-bg-keep-high|kswapd-bg-watch-cache|kswapd-bg-reuse-expire|kswapd-bg-reuse-remap|kswapd-bg-reuse-audit|kswapd-bg-reuse-audit-map|kswapd-bg-long|kswapd-bg-pair|kswapd-bg-span|kswapd-bg-span-first|kswapd-bg-span-last|kswapd-bg-endguard|kswapd-bg-offsetguard|kswapd-bg-span-half|kswapd-bg-span-cap|kswapd-bg-trim-guard|kswapd-bg-refresh|kswapd-direct-guard|kswapd-native|kswapd-empty|kswapd-expire|kswapd-wide|kswapd-cross|kswapd-limit|kswapd-daemon|kswapd-stall|kswapd-repeat|kswapd-pcp|kswapd-pair|kswapd-pair-fixed" >&2; exit 2 ;;
esac
src=$(cd "$(dirname "$0")" && pwd)
run=$(mktemp -d "$PWD/batch-run.XXXXXXXX")
echo "$run"
mkdir -p "$run"/root/{bin,dev,proc,sys} "$run/include/linux"
cp "${KERNEL:?set KERNEL to bzImage}" "$run/bzImage"
cp "${BUSYBOX:?set BUSYBOX to static busybox}" "$run/root/bin/busybox"
cp "$src/batch-init" "$run/root/init"
cp "$src/../../../include/uapi/linux/upager_batch.h" "$run/include/linux/"
cd "$run"
for name in upager-quota mix-fixture batch-daemon batch-fixture pressure-fixture service-fixture upager-policyd policyd-fixture handoff-fixture swap-fixture age-pressure; do
    "${CC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror -static -Iinclude \
        "$src/$name.c" -o "root/bin/$name"
done
truncate -s 256M swap.raw
drives=(-drive file=swap.raw,if=virtio,format=raw,cache=none)
if [[ $suite == kswapd* ]]; then
    echo "$suite" >root/kswapd
else
    touch "root/$suite"
fi
if [[ $suite == qd-proactive-dual[01] || $suite == qd-proactive-pair[01] || $suite == qd-proactive-split[01] || $suite == qd-peer-guard || $suite == qd-proactive-offline[01] || $suite == qd-proactive-survive[01] || $suite == qd-proactive-recreate[01] || $suite == qd-proactive-replace[01] || $suite == qd-proactive-rebind[01] || $suite == qd-proactive-rolling[01] || $suite == qd-proactive-scope[01] || $suite == qd-direct-scope[01] || $suite == qd-direct-split[01] || $suite == qd-direct-concurrent[01] || $suite == qd-direct-lock[01] || $suite == qd-direct-audit[01] || $suite == qd-direct-touch[01] || $suite == qd-direct-stride[01] || $suite == qd-proactive-concurrent[01] || $suite == qd-proactive-timed[01] || $suite == qd-proactive-lock[01] || $suite == qd-proactive-retry[01] ]]; then
    "${HOSTCC:-gcc}" -std=c11 -Wall -Wextra -Werror -O2 "$src/dual-disk.c" -o dual-disk
    if [[ $suite == qd-proactive-recreate[01] || $suite == qd-proactive-replace[01] || $suite == qd-proactive-rebind[01] || $suite == qd-proactive-rolling[01] ]]; then
        ./dual-disk third
    else
        ./dual-disk
    fi
    drives+=( -drive file=data.raw,if=virtio,format=raw,readonly=on )
elif [[ $suite == qd-* || $suite == mix-* || $suite == quota-* || $suite == file || $suite == age || $suite == follow || $suite == mixed || $suite == pressure || $suite == bulk || $suite == charge || $suite == kswapd* || $suite == controls || $suite == service || $suite == policyd* || $suite == hint || $suite == busy || $suite == handoff || $suite == stream* || $suite == hot* ]]; then
    python3 - <<'PY'
with open("data.raw", "xb") as disk:
    disk.write(bytes(1 + (i // 4096 * 13 + i // 251) % 251 for i in range(33554432)))
PY
    drives+=(-drive file=data.raw,if=virtio,format=raw,readonly=on)
fi
(cd root && find . -print0 | cpio --null -o -H newc --quiet | gzip -1 > ../initrd.gz)
sha256sum bzImage initrd.gz root/init root/bin/* *.raw > manifest.before
memory=(-m 768M)
if [[ $suite == qd-proactive-n[01] || $suite == qd-proactive-dual[01] || $suite == qd-proactive-pair[01] || $suite == qd-proactive-split[01] || $suite == qd-peer-guard ]]; then
    memory=(-m 1024M -object memory-backend-ram,id=m0,size=512M -object memory-backend-ram,id=m1,size=512M
            -numa node,nodeid=0,cpus=0,memdev=m0 -numa node,nodeid=1,cpus=1,memdev=m1)
fi
timeout -k 5 120 "${QEMU:-qemu-system-x86_64}" \
    -machine q35,accel=kvm -cpu host -smp 2,maxcpus=2 "${memory[@]}" \
    -nographic -monitor none -nic none -nodefaults -no-reboot \
    -kernel bzImage -initrd initrd.gz -serial stdio "${drives[@]}" \
    -append 'console=ttyS0 rdinit=/init loglevel=3 upager_lab_driver=1 upager_pressure_guest=1 transparent_hugepage=never oops=panic panic=1' \
    </dev/null >serial.raw 2>qemu.err
sha256sum serial.raw > manifest.after
python3 -B "$src/check_batch_run.py" "$suite" serial.raw
