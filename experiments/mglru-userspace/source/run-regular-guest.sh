#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Use an empty, disposable KVM guest with the experimental ring and ext4.
set -euo pipefail
umask 077
src=$(cd "$(dirname "$0")" && pwd)
mode=${1:-}
seed=${UPAGER_TIE_SEED:-12345}
spare_test=0
case "$mode" in
    regular-single[01]|regular-spare[01]|regular-partial[01]|regular-double[01]) spare_test=1 ;;
esac
[[ $# == 1 && ( $mode == regular-scope || $mode == regular-cold[01] ||
    $mode == regular-rejoin || $mode == regular-rejoin-off ||
    $mode == regular-rejoin-close || $mode == regular-rejoin-quiet ||
    $mode == regular-live[01] || $mode == regular-off[01] ||
    $mode == regular-late[01] || $mode == regular-flip[01] ||
    $mode == regular-renew[01] || $mode == regular-empty[01] ||
    $mode == regular-replace[01] || $mode == regular-race[01] || $mode == regular-hot[01] ||
    $mode == regular-series[01] || $mode == regular-sprint[01] || $mode == regular-plain[01] ||
    $mode == regular-follow[01] || $mode == regular-short[01] || $mode == regular-trim[01] ||
    $mode == regular-rest[01] || $mode == regular-cool[01] || $mode == regular-steady[01] ||
    $mode == regular-reheat[01] || $spare_test == 1 ) ]] || exit 2
if [[ $mode == regular-short* || $mode == regular-trim* || $mode == regular-cool* ||
      $mode == regular-rest* || $mode == regular-steady* || $mode == regular-reheat* ||
      $spare_test == 1 ]]; then
    seed=${UPAGER_TIE_SEED:-15}
    [[ $seed == 15 ]] || exit 2
fi
[[ $seed =~ ^(0|[1-9][0-9]{0,9})$ && $seed -le 4294967295 ]] || exit 2
run=$(mktemp -d "$PWD/regular-run.XXXXXXXX")
echo "$run"
cd "$run"
mkdir -p root/{bin,dev,proc,sys,mnt} volume include/linux
cp "${KERNEL:?set KERNEL to a bzImage with CONFIG_EXT4_FS=y}" bzImage
cp "${BUSYBOX:?set BUSYBOX to a static busybox}" root/bin/busybox
cp "$src/../../../include/uapi/linux/upager_batch.h" include/linux/
cp "$src/regular-init" root/init
chmod 700 root/init
printf '%s %s\n' "$mode" "$seed" >root/run-case
cc=("${CC:-gcc}" -std=gnu11 -O2 -Wall -Wextra -Werror -static -Iinclude)
extra=
pages=258
if [[ $mode == regular-rejoin* ]]; then
    "${cc[@]}" "$src/regular-rejoin.c" "$src/upager_ring.c" -o root/bin/regular-rejoin
    rejoin=1
    trace=1
    if [[ $mode == regular-rejoin-off ]]; then rejoin=0; fi
    if [[ $mode == regular-rejoin-quiet ]]; then trace=0; fi
    extra=" upager_inventory_trace=$trace upager_lru_rejoin=$rejoin"
elif [[ $mode == regular-scope ]]; then
    "${cc[@]}" "$src/regular-scope.c" "$src/upager_ring.c" -o root/bin/regular-scope
else
    race=()
    if [[ $mode == regular-cold[01] ]]; then
        "${cc[@]}" "$src/mglru-ringd-fixture.c" -o root/bin/mglru-ringd-fixture
    else
        "${cc[@]}" "$src/regular-live.c" -o root/bin/regular-live
        if [[ $mode == regular-late* || $mode == regular-flip* ||
              $mode == regular-renew* || $mode == regular-empty* ||
              $mode == regular-replace* || $mode == regular-race* || $mode == regular-hot* ]]; then
            extra=" upager_charge_trace=1"
        fi
        if [[ $mode == regular-race[01] ]]; then
            race=("$src/regular-race.c" -Wl,--wrap=up_ring_peek)
        fi
        if [[ $mode == regular-series* || $mode == regular-sprint* ||
              $mode == regular-plain* || $mode == regular-follow* ||
              $mode == regular-short* || $mode == regular-trim* || $mode == regular-cool* ||
              $mode == regular-rest* || $mode == regular-steady* || $mode == regular-reheat* ||
              $spare_test == 1 ]]; then
            extra=" upager_charge_trace=1"
            pages=514
            if [[ $mode == regular-sprint* ]]; then
                race=("$src/regular-race.c" -DREGULAR_SPRINT -Wl,--wrap=up_ring_peek_run)
            fi
        fi
    fi
    "${cc[@]}" "$src/upager-ringd.c" "$src/upager_ring.c" "$src/upager_mglru.c" \
        "${race[@]}" -o root/bin/upager-ringd
fi
python3 - "$pages" <<'PY'
import sys
with open("volume/pages.bin", "xb") as f:
    f.write(bytes(1 + (i // 4096 * 13 + i // 251) % 251 for i in range(int(sys.argv[1]) * 4096)))
PY
truncate -s 16M data.raw
"${MKFS_EXT4:-mkfs.ext4}" -q -F -b 4096 -O ^has_journal -d volume data.raw
truncate -s 256M swap.raw
(cd root && find . -print0 | cpio --null -o -H newc --quiet | gzip -1 >../initrd.gz)
sha256sum bzImage initrd.gz root/init root/run-case root/bin/* data.raw volume/pages.bin >manifest.before
: >kernel.dump
timeout -k 5 90 "${QEMU:-qemu-system-x86_64}" \
    -machine q35,accel=kvm -cpu host -smp 2,maxcpus=2 -m 768M \
    -nographic -monitor none -nic none -nodefaults -no-reboot \
    -kernel bzImage -initrd initrd.gz -serial stdio -serial file:kernel.dump \
    -drive file=swap.raw,if=virtio,format=raw,cache=none \
    -drive file=data.raw,if=virtio,format=raw,readonly=on \
    -append "console=ttyS0 rdinit=/init loglevel=3 upager_lab_driver=1 upager_pressure_guest=1 transparent_hugepage=never oops=panic panic=1 upager_reclaim_trace=1$extra" \
    </dev/null >serial.raw 2>qemu.err
sha256sum serial.raw kernel.dump >manifest.after
if (( spare_test )); then
    exec python3 -B "$src/check_regular_spare.py" .
fi
case "$mode" in
    regular-rejoin*) exec python3 -B "$src/check_regular_rejoin.py" . ;;
    regular-series*|regular-sprint*|regular-plain*|regular-follow*)
        exec python3 -B "$src/check_regular_series.py" . ;;
    regular-short*|regular-trim*) exec python3 -B "$src/check_regular_short.py" . ;;
    regular-cool*|regular-steady*|regular-rest*|regular-reheat*)
        exec python3 -B "$src/check_regular_cool.py" . ;;
    regular-live*|regular-off*|regular-late*|regular-flip*|regular-renew*|regular-empty*|\
    regular-replace*|regular-race*|regular-hot*)
        exec python3 -B "$src/check_regular_live.py" . ;;
    *) exec python3 -B "$src/check_regular.py" . ;;
esac
