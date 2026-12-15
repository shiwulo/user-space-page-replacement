#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Use an empty, disposable KVM guest with the experimental ring.
set -euo pipefail
umask 077
src=$(cd "$(dirname "$0")" && pwd)
mode=${1:-}
(( $# == 1 )) || exit 2
case "$mode" in
    swap-burst[01]|swap-paced[01]|swap-early[01]|\
    swap-four[01]|swap-steady[01]|swap-empty[01]|swap-cool[01]) check=check_swap_waves.py ;;
    swap-base[01]|swap-full[01]|swap-half[01]|swap-touch[01]|\
    swap-idlefile[01]|swap-rescue[01]|swap-dual[01]) check=check_swap_file.py ;;
    swap-single[01]|swap-idle[01]|swap-late[01]|swap-both[01]) check=check_swap_choice.py ;;
    *) exit 2 ;;
esac
run=$(mktemp -d "$PWD/swap-choice.XXXXXXXX")
echo "$run"
cd "$run"
mkdir -p root/{bin,dev,proc,sys} include/linux
cp "${KERNEL:?set KERNEL to a bzImage}" bzImage
cp "${BUSYBOX:?set BUSYBOX to a static busybox}" root/bin/busybox
cp "$src/../../../include/uapi/linux/upager_batch.h" include/linux/
cp "$src/swap-choice-init" root/init
chmod 700 root/init
printf '%s %s\n' "$mode" 159 >root/run-case
cc=("${CC:-gcc}" -std=gnu11 -O2 -Wall -Wextra -Werror -static -Iinclude)
"${cc[@]}" "$src/swap-choice.c" -o root/bin/swap-choice
"${cc[@]}" "$src/upager-ringd.c" "$src/upager_ring.c" "$src/upager_mglru.c" -o root/bin/upager-ringd
python3 - <<'PYTHON'
from pathlib import Path
Path('data.raw').write_bytes(bytes(1 + (i // 4096 * 13 + i // 251) % 251 for i in range(256 * 4096)))
PYTHON
truncate -s 256M swap.raw
(cd root && find . -print0 | cpio --null -o -H newc --quiet | gzip -1 >../initrd.gz)
sha256sum bzImage initrd.gz root/init root/run-case root/bin/* data.raw >manifest.before
: >kernel.dump
timeout -k 5 90 "${QEMU:-qemu-system-x86_64}" \
    -machine q35,accel=kvm -cpu host -smp 2,maxcpus=2 -m 768M \
    -nographic -monitor none -nic none -nodefaults -no-reboot \
    -kernel bzImage -initrd initrd.gz -serial stdio -serial file:kernel.dump \
    -drive file=swap.raw,if=virtio,format=raw,cache=none \
    -drive file=data.raw,if=virtio,format=raw,readonly=on \
    -append "console=ttyS0 rdinit=/init loglevel=3 upager_lab_driver=1 upager_pressure_guest=1 transparent_hugepage=never oops=panic panic=1 upager_reclaim_trace=1 upager_charge_trace=1" \
    </dev/null >serial.raw 2>qemu.err
sha256sum serial.raw kernel.dump >manifest.after
exec python3 -B "$src/$check" .
