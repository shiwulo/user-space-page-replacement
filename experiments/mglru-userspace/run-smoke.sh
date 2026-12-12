#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "$0")"
umask 077
Q="$PWD/runtime/usr/bin/qemu-system-x86_64"
LIB="$PWD/runtime/usr/lib/x86_64-linux-gnu"
mkdir -p guest/root/{bin,dev,proc,sys,sbin}
cp /usr/bin/busybox guest/root/bin/busybox
for x in mount mkdir cat uname mkswap swapon sync poweroff; do ln -sf busybox "guest/root/bin/$x"; done
cp source/init guest/root/init
chmod +x guest/root/init
gcc -O2 -Wall -Wextra -static source/pager-smoke.c -o guest/root/bin/pager-smoke
(cd guest/root && find . -print0 | cpio --quiet --null -o -H newc | gzip -1) > guest/initrd.cpio.gz
truncate -s 256M guest/swap.img
log=$(mktemp "$PWD/logs/boot.XXXXXXXX.log")
echo "$log"
set +e
timeout -k 5s 100s sudo -n -u "$(id -un)" -g kvm -- env "LD_LIBRARY_PATH=$LIB" "$Q" \
 -machine q35,accel=kvm -cpu host,pmu=on -smp 2 -m 768M -nographic -monitor none -nic none -nodefaults -no-reboot \
 -L "$PWD/runtime/usr/share/qemu" -bios "$PWD/runtime/usr/share/seabios/bios-256k.bin" \
 -kernel "$PWD/guest/vmlinuz.stock" -initrd "$PWD/guest/initrd.cpio.gz" \
 -append 'console=ttyS0 rdinit=/init loglevel=4 transparent_hugepage=never' -serial stdio \
 -drive "file=$PWD/guest/swap.img,if=virtio,format=raw,cache=none" </dev/null >"$log" 2>&1
rc=$?
set -e
tail -35 "$log"
test "$rc" = 0
grep -q 'PAGER_SMOKE_EXIT=0' "$log"
