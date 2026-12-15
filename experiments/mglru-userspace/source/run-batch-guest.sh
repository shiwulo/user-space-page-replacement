#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Run only on a KVM host with a matching experimental x86-64 kernel.
set -euo pipefail
umask 077
src=$(cd "$(dirname "$0")" && pwd)
suite=${1:-}
layout=$(python3 -B "$src/batch_suites.py" "$suite")
read -r disk cpus nodes <<<"$layout"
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
if [[ $suite == mglru-epoch ]]; then
    "${CC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror -static -Iinclude \
        "$src/mglru-epoch-fixture.c" -o "root/bin/mglru-epoch-fixture"
fi
if [[ $suite == mglru-file-cold0 || $suite == mglru-file-cold1 ]]; then
    "${CC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror -static -Iinclude \
        "$src/mglru-file-fixture.c" -o "root/bin/mglru-file-fixture"
    "${CC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror -static -Iinclude \
        "$src/upager-mglrud.c" "$src/upager_mglru.c" -o "root/bin/upager-mglrud"
fi
if [[ $suite == mglru-perf-probe ]]; then
    "${CC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror -static -Iinclude \
        "$src/mglru-perf-probe.c" -o "root/bin/mglru-perf-probe"
fi
if [[ $suite == mglru-ring ]]; then
    "${CC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror -static -Iinclude \
        "$src/mglru-ring-fixture.c" -o "root/bin/mglru-ring-fixture"
fi
if [[ $suite == mglru-max-cold0 || $suite == mglru-max-cold1 ]]; then
    "${CC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror -static -Iinclude \
        "$src/mglru-max-fixture.c" "$src/upager_mglru.c" -o "root/bin/mglru-max-fixture"
fi
if [[ $suite == mglru-ringd-cold0 || $suite == mglru-ringd-cold1 ]]; then
    "${CC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror -static -Iinclude \
        "$src/mglru-ringd-fixture.c" -o "root/bin/mglru-ringd-fixture"
    "${CC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror -static -Iinclude \
        "$src/upager-ringd.c" "$src/upager_ring.c" "$src/upager_mglru.c" \
        -o "root/bin/upager-ringd"
fi
if [[ $suite == mglru-swap-cold0 || $suite == mglru-swap-cold1 || $suite == mglru-swap-noswap ]]; then
    "${CC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror -static -Iinclude \
        "$src/mglru-swap-fixture.c" -o "root/bin/mglru-swap-fixture"
    "${CC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror -static -Iinclude \
        "$src/upager-ringd.c" "$src/upager_ring.c" "$src/upager_mglru.c" \
        -o "root/bin/upager-ringd"
fi
truncate -s 256M swap.raw
drives=(-drive file=swap.raw,if=virtio,format=raw,cache=none)
if [[ $suite == kswapd* ]]; then
    echo "$suite" >root/kswapd
else
    touch "root/$suite"
fi
if [[ $disk == dual || $disk == third ]]; then
    "${HOSTCC:-gcc}" -std=c11 -Wall -Wextra -Werror -O2 "$src/dual-disk.c" -o dual-disk
    if [[ $disk == third ]]; then
        ./dual-disk third
    else
        ./dual-disk
    fi
    drives+=( -drive file=data.raw,if=virtio,format=raw,readonly=on )
elif [[ $disk == single ]]; then
    python3 - <<'PY'
with open("data.raw", "xb") as disk:
    disk.write(bytes(1 + (i // 4096 * 13 + i // 251) % 251 for i in range(33554432)))
PY
    drives+=(-drive file=data.raw,if=virtio,format=raw,readonly=on)
fi
(cd root && find . -print0 | cpio --null -o -H newc --quiet | gzip -1 > ../initrd.gz)
sha256sum bzImage initrd.gz root/init root/bin/* *.raw > manifest.before
memory=(-m 768M)
if [[ $nodes == 2 && $cpus == 2 ]]; then
    memory=(-m 1024M -object memory-backend-ram,id=m0,size=512M -object memory-backend-ram,id=m1,size=512M
            -numa node,nodeid=0,cpus=0,memdev=m0 -numa node,nodeid=1,cpus=1,memdev=m1)
fi
if [[ $nodes == 2 && $cpus == 4 ]]; then
    memory=(-m 1024M -object memory-backend-ram,id=m0,size=512M -object memory-backend-ram,id=m1,size=512M
            -numa node,nodeid=0,cpus=0,cpus=2,memdev=m0 -numa node,nodeid=1,cpus=1,cpus=3,memdev=m1)
fi
timeout -k 5 120 "${QEMU:-qemu-system-x86_64}" \
    -machine q35,accel=kvm -cpu host -smp "$cpus,maxcpus=$cpus" "${memory[@]}" \
    -nographic -monitor none -nic none -nodefaults -no-reboot \
    -kernel bzImage -initrd initrd.gz -serial stdio "${drives[@]}" \
    -append 'console=ttyS0 rdinit=/init loglevel=3 upager_lab_driver=1 upager_pressure_guest=1 transparent_hugepage=never oops=panic panic=1' \
    </dev/null >serial.raw 2>qemu.err
sha256sum serial.raw > manifest.after
python3 -B "$src/check_batch_run.py" "$suite" serial.raw
