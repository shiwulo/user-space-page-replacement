#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# One disposable guest with a resident worker and daemon across all three phases.
set -euo pipefail
umask 077
src=$(cd "$(dirname "$0")" && pwd)
kind=${1:-}
feed=${2:-}
seed=${UPAGER_TIE_SEED:-12345}
drain=${UPAGER_LOCAL_DRAIN:-0}
rejoin=${UPAGER_LRU_REJOIN:-0}
[[ $rejoin == 0 || $rejoin == 1 ]] || exit 2
[[ $drain == 0 || $drain == 1 ]] || exit 2
[[ $# == 2 && ( $kind == quick || $kind == minute ) &&
   ( $feed == host-shadow || $feed == host-protect || $feed == disabled ) ]] ||
    { echo "usage: $0 quick|minute host-shadow|host-protect|disabled" >&2; exit 2; }
[[ $seed =~ ^(0|[1-9][0-9]{0,9})$ && $seed -le 4294967295 ]] ||
    { echo "invalid UPAGER_TIE_SEED" >&2; exit 2; }
run=$(mktemp -d "$PWD/resident-run.XXXXXXXX")
echo "$run"
mkdir -p "$run"/root/{bin,dev,proc,sys} "$run/include/linux"
cp "${KERNEL:?set KERNEL to bzImage}" "$run/bzImage"
cp "${BUSYBOX:?set BUSYBOX to static busybox}" "$run/root/bin/busybox"
cp "$src/resident-init" "$run/root/init"
cp "$src/../../../include/uapi/linux/upager_batch.h" "$run/include/linux/"
cd "$run"
printf '%s\n' "$kind" >root/rotate
printf '%s\n' "$seed" >root/tie-seed
printf '%s\n' "$feed" >root/access-feed
printf '%s\n' "$drain" >root/local-drain
printf '%s\n' "$rejoin" >lru-rejoin
"${CC:-gcc}" -std=gnu11 -O2 -Wall -Wextra -Werror -static -Iinclude \
    "$src/access-resident.c" -o root/bin/access-resident
"${CC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror -static -Iinclude \
    "$src/upager-ringd.c" "$src/upager_ring.c" "$src/upager_mglru.c" -o root/bin/upager-ringd
truncate -s 256M swap.raw
"${HOSTCC:-gcc}" -std=c11 -Wall -Wextra -Werror -O2 "$src/dual-disk.c" -o dual-disk
./dual-disk
(cd root && find . -print0 | cpio --null -o -H newc --quiet | gzip -1 > ../initrd.gz)
sha256sum bzImage initrd.gz root/init root/bin/* *.raw root/tie-seed root/rotate root/access-feed root/local-drain >manifest.before

launcher=()
serial=(-serial stdio)
after=(serial.raw)
if [[ $feed == disabled ]]; then
    machine=q35,accel=kvm
    cpu=host
    # Leave ttyS1 unused so the kernel dump always travels on ttyS2.
    # Create the private file as the caller even with a privileged QEMU.
    : >access.dump
    serial+=(-serial null -serial file:access.dump)
else
    machine=q35,accel=tcg
    cpu=max
    export UPAGER_ROTATE="$kind" UPAGER_HOST_ACCEL=tcg UPAGER_ACCESS_PATH=1 UPAGER_ACCESS_FEED="$feed"
    "${HOSTCC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror \
        -DUPAGER_TCG_CONTROL -DUPAGER_BYTE_AUDIT -DUPAGER_TAGGED \
        "$src/host-vcpu-perf.c" -o host-vcpu-perf
    sha256sum host-vcpu-perf >>manifest.before
    launcher=(python3 -B "$src/qemu_host_perf.py")
    after+=(qemu-ram.json host-perf.log)
fi
machine+=,memory-backend=upager.ram,max-ram-below-4g=2G
memory=(-m 2G -object memory-backend-memfd,id=upager.ram,size=2G,share=off,seal=on,merge=off,dump=off)
printf '%s\n' "$machine" "${memory[@]}" >qemu-memory.txt
sha256sum qemu-memory.txt lru-rejoin >>manifest.before
printf 'cpu=%s\n' "$cpu" >qemu-cpu.txt
after+=(access.dump qemu-cpu.txt)

status=0
timeout -k 5 260 "${launcher[@]}" "${QEMU:-qemu-system-x86_64}" \
    -machine "$machine" -cpu "$cpu" -smp 2,maxcpus=2 "${memory[@]}" \
    -nographic -monitor none -nic none -nodefaults -no-reboot \
    -kernel bzImage -initrd initrd.gz "${serial[@]}" \
    -drive file=swap.raw,if=virtio,format=raw,cache=none \
    -drive file=data.raw,if=virtio,format=raw,readonly=on \
    -append "console=ttyS0 rdinit=/init loglevel=3 upager_lab_driver=1 upager_pressure_guest=1 transparent_hugepage=never oops=panic panic=1 upager_reclaim_trace=1 upager_inventory_trace=1 upager_lru_rejoin=$rejoin" \
    </dev/null >serial.raw 2>qemu.err || status=$?
if ((status)); then
    echo "resident guest failed ($status), see $run/qemu.err and $run/serial.raw" >&2
    exit "$status"
fi
sha256sum "${after[@]}" >manifest.after
(( $(stat -c %s serial.raw) <= 1048576 )) ||
    { echo "resident serial output exceeds 1 MiB" >&2; exit 1; }
exec python3 -B "$src/check_resident.py" "$kind" .
