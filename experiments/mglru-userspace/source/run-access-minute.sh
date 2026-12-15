#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Separate, disposable q35 TCG experiment using host user-space PEBS.
set -euo pipefail
umask 077
(( UID != 0 && EUID == UID )) || { echo "run the controller as a non-root user" >&2; exit 2; }
src=$(cd "$(dirname "$0")" && pwd)
(( $# <= 1 )) || exit 2
verify=--require-raw
case "${1:-minute}" in
    minute) arg= ;;
    strict) arg=; verify=--strict ;;
    quick) arg=quick ;;
    *) exit 2 ;;
esac
run=$(mktemp -d "$PWD/minute.XXXXXXXX")
echo "$run"
cd "$run"
mkdir -p root/{bin,dev,proc}
cp "${BUSYBOX:?set BUSYBOX}" root/bin/busybox
cp "${KERNEL:?set KERNEL}" bzImage
"${CC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror -static "$src/access-minute.c" -o root/bin/access-minute
"${HOSTCC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror -DUPAGER_TCG_CONTROL -DUPAGER_BYTE_AUDIT \
    -DUPAGER_MINUTE_RAW "$src/host-vcpu-perf.c" -o host-vcpu-perf
cat >root/init <<'EOF'
#!/bin/busybox sh
# UPAGER_MINUTE_RAW=1
set -eu
b=/bin/busybox
trap '$b poweroff -f' EXIT
$b mount -t devtmpfs devtmpfs /dev
$b mount -t proc proc /proc
echo MINUTE_BOOT "$($b uname -r)"
EOF
echo "/bin/access-minute${arg:+ $arg}" >> root/init
chmod 700 root/init
(cd root && find . -print0 | cpio --null -o -H newc --quiet | gzip -1 > ../initrd.gz)
sha256sum bzImage initrd.gz host-vcpu-perf root/init root/bin/* >manifest.before
timeout -k 5 245 python3 -B "$src/qemu_minute.py" "${QEMU:-qemu-system-x86_64}" \
    -machine q35,accel=tcg,memory-backend=upager.ram,max-ram-below-4g=2G \
    -cpu max -smp 2 -m 2G \
    -object memory-backend-memfd,id=upager.ram,size=2G,share=off,seal=on,merge=off,dump=off \
    -nographic -monitor none -nic none -nodefaults -no-reboot \
    -kernel bzImage -initrd initrd.gz -serial stdio \
    -append 'console=ttyS0 rdinit=/init loglevel=3 oops=panic panic=1' \
    </dev/null >serial.raw 2>qemu.err
sha256sum serial.raw minute.log minute.perf minute-proof.jsonl >manifest.after
python3 -B "$src/check_minute.py" "$verify" "${arg:-minute}" .
if [[ -z $arg ]]; then
    python3 -B "$src/plot_minute.py" . >hot-pages.svg
fi
