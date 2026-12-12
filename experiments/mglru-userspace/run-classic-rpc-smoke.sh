#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "$0")"
umask 077
Q="$PWD/runtime/usr/bin/qemu-system-x86_64"
LIB="$PWD/runtime/usr/lib/x86_64-linux-gnu"
[[ -x "$Q" && -s kernel/build/arch/x86/boot/bzImage ]]
mkdir -p guest/classicrpcroot/{bin,dev,proc,sys,sbin}
cp /usr/bin/busybox guest/classicrpcroot/bin/busybox
for x in mount mkdir cat uname mkswap swapon sync poweroff; do ln -sf busybox "guest/classicrpcroot/bin/$x"; done
cp source/init-classic-rpc guest/classicrpcroot/init
chmod +x guest/classicrpcroot/init
cc -DTEST_COMM='"upager-classic"' -O2 -Wall -Wextra -static source/reclaim-rpc-test.c -o guest/classicrpcroot/bin/reclaim-rpc-test
(cd guest/classicrpcroot && find . -print0 | cpio --quiet --null -o -H newc | gzip -1) > guest/classic-rpc-initrd.cpio.gz
truncate -s 256M guest/classic-rpc-swap.img
log=$(mktemp "$PWD/logs/classic-rpc-boot.XXXXXXXX.log")
echo "$log"
rc=0
timeout -k 5 110 sudo -n -u "$(id -un)" -g kvm -- env "LD_LIBRARY_PATH=$LIB" "$Q" \
 -machine q35,accel=kvm -cpu host,pmu=on -smp 2 -m 768M -nographic -monitor none -nic none -nodefaults -no-reboot \
 -L "$PWD/runtime/usr/share/qemu" -bios "$PWD/runtime/usr/share/seabios/bios-256k.bin" \
 -kernel "$PWD/kernel/build/arch/x86/boot/bzImage" -initrd "$PWD/guest/classic-rpc-initrd.cpio.gz" \
 -append 'console=ttyS0 rdinit=/init loglevel=4 transparent_hugepage=never oops=panic panic=1' -serial stdio \
 -drive "file=$PWD/guest/classic-rpc-swap.img,if=virtio,format=raw,cache=none" </dev/null >"$log" 2>&1 || rc=$?
tail -130 "$log"
test "$rc" = 0
grep -q 'CLASSIC_RPC_BOOT.*upager-lab' "$log"
grep -q 'CLASSIC_RPC_ENABLED=0x0000' "$log"
for mode in ok bad off; do grep -q "RPC_TEST_$mode=0" "$log"; done
