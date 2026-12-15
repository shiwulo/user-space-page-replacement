#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Run only on a KVM host with a matching experimental x86-64 kernel.
set -euo pipefail
umask 077
src=$(cd "$(dirname "$0")" && pwd)
suite=${1:-}
rotate=${UPAGER_ROTATE:-}
timeout_s=120
if [[ -n $rotate ]]; then
    [[ ( $rotate == minute || $rotate == quick ) && $suite == access-tie-cold0 &&
       ${UPAGER_HOST_ACCEL:-} == tcg && ${UPAGER_ACCESS_PATH:-0} == 0 &&
       ( ${UPAGER_ACCESS_FEED:-} == host-shadow || ${UPAGER_ACCESS_FEED:-} == host-protect ) ]] ||
        { echo "rotation requires TCG, tagged feed and access-tie-cold0" >&2; exit 2; }
    timeout_s=260
fi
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
if [[ $suite != access-* ]]; then
    for name in upager-quota mix-fixture batch-daemon batch-fixture pressure-fixture service-fixture upager-policyd policyd-fixture handoff-fixture swap-fixture age-pressure; do
        "${CC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror -static -Iinclude \
            "$src/$name.c" -o "root/bin/$name"
    done
fi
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
scan_arg=
flow=${UPAGER_LRU_FLOW:-0}
[[ $flow == 0 || ( $suite == access-scan-path && $flow == [12] ) ]] ||
    { echo "UPAGER_LRU_FLOW=1 or 2 requires access-scan-path" >&2; exit 2; }
case "${UPAGER_ACCESS_PATH:-0}" in
    0) ;;
    1)
        [[ $suite == access-tie-cold[01] && ${UPAGER_HOST_ACCEL:-} == tcg &&
           ( ${UPAGER_ACCESS_FEED:-} == host-protect || ${UPAGER_ACCESS_FEED:-} == host-shadow ) ]] ||
            { echo "access path needs a tagged TCG tie run" >&2; exit 2; }
        scan_arg=" upager_reclaim_trace=1"
        touch root/access-path
        ;;
    *) echo "invalid UPAGER_ACCESS_PATH" >&2; exit 2 ;;
esac
if [[ $suite == access-scan-* ]]; then
    scan_arg=" upager_scan=${suite#access-scan-}"
    pages=8192
    first=128
    flow_flags=()
    if [[ $suite == access-scan-path ]]; then
        pages=${UPAGER_PATH_PAGES:-8192}
        first=${UPAGER_PATH_FIRST:-128}
        [[ $pages == 2048 || $pages == 8192 ]] || exit 2
        [[ $first == 128 || ($pages == 8192 && $first == 768) ]] || exit 2
        if [[ $flow != 0 ]]; then
            [[ $pages == 8192 && $first == 128 ]] || exit 2
            flow_flags=(-DUPAGER_FLOW="$flow")
            scan_arg+=" upager_lru_flow=1"
            echo "$flow" >root/native-flow
        fi
    fi
    "${CC:-gcc}" -std=gnu11 -O2 -Wall -Wextra -Werror -static -Iinclude \
        -DNATIVE_PAGES="$pages" -DFIRST_REQUEST="$first" "${flow_flags[@]}" \
        "$src/native-scan-load.c" -o root/bin/native-scan-load
elif [[ $suite == access-scope ]]; then
    "${CC:-gcc}" -std=gnu11 -O2 -Wall -Wextra -Werror -static -Iinclude \
        "$src/access-scope.c" "$src/upager_ring.c" -o root/bin/access-scope
elif [[ $suite == access-observe ]]; then
    "${CC:-gcc}" -std=gnu11 -O2 -Wall -Wextra -Werror -static -Iinclude \
        "$src/access-pmu.c" -o root/bin/access-pmu
    "${CC:-gcc}" -std=gnu11 -O2 -Wall -Wextra -Werror -static -Iinclude \
        "$src/access-pte.c" "$src/upager_ring.c" "$src/upager_mglru.c" -o root/bin/access-pte
elif [[ $suite == access-tie-cold[01] ]]; then
    seed=${UPAGER_TIE_SEED:-12345}
    [[ $seed =~ ^(0|[1-9][0-9]{0,9})$ && $seed -le 4294967295 ]] || exit 2
    echo "$seed" >root/tie-seed
    if [[ -n $rotate ]]; then
        echo "$rotate" >root/rotate
        "${CC:-gcc}" -std=gnu11 -O2 -Wall -Wextra -Werror -static \
            "$src/access-rotate.c" -o root/bin/access-rotate
    fi
    feed=${UPAGER_ACCESS_FEED:-}
    case "$feed" in
        "") ;;
        disabled|auto|all-loads|host-linux|host-shadow|host-protect) echo "$feed" >root/access-feed ;;
        *) echo "invalid UPAGER_ACCESS_FEED" >&2; exit 2 ;;
    esac
    "${CC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror -static -Iinclude \
        "$src/mglru-ringd-fixture.c" -o root/bin/mglru-ringd-fixture
    "${CC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror -static -Iinclude \
        "$src/upager-ringd.c" "$src/upager_ring.c" "$src/upager_mglru.c" -o root/bin/upager-ringd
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
elif [[ $suite == access-scan-* ]]; then
    touch root/access-scan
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
if [[ -f root/tie-seed ]]; then
    sha256sum root/tie-seed >> manifest.before
    if [[ -n $rotate ]]; then
        sha256sum root/rotate >> manifest.before
    fi
    if [[ -f root/access-feed ]]; then
        sha256sum root/access-feed >> manifest.before
    fi
fi
memory=(-m 768M)
machine=q35,accel=kvm
launcher=()
if [[ ${feed:-} == host-* ]]; then
    [[ ${UPAGER_RECLAIM_TRACE:-0} == 0 ]] || { echo "ttyS1 already in use" >&2; exit 2; }
    host_flags=()
    case "${UPAGER_HOST_ACCEL:-kvm}" in
        kvm) ;;
        tcg) machine=q35,accel=tcg; host_flags=(-DUPAGER_TCG_CONTROL) ;;
        *) exit 2 ;;
    esac
    if [[ $feed != host-linux ]]; then
        [[ $machine == q35,accel=tcg ]] || { echo "tagged experiment requires TCG" >&2; exit 2; }
        host_flags+=(-DUPAGER_BYTE_AUDIT -DUPAGER_TAGGED)
    fi
    "${HOSTCC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror "${host_flags[@]}" "$src/host-vcpu-perf.c" -o host-vcpu-perf
    sha256sum host-vcpu-perf >>manifest.before
    launcher=(python3 -B "$src/qemu_host_perf.py")
fi
if [[ ${feed:-} == host-* || ${UPAGER_QEMU_RAM:-} == 2G ]]; then
    [[ $nodes == 1 && $suite == access-* ]] || exit 2
    machine+=,memory-backend=upager.ram,max-ram-below-4g=2G
    memory=(-m 2G -object memory-backend-memfd,id=upager.ram,size=2G,share=off,seal=on,merge=off,dump=off)
    printf '%s\n' "$machine" "${memory[@]}" >qemu-memory.txt
    sha256sum qemu-memory.txt >>manifest.before
fi
if [[ $nodes == 2 && $cpus == 2 ]]; then
    memory=(-m 1024M -object memory-backend-ram,id=m0,size=512M -object memory-backend-ram,id=m1,size=512M
            -numa node,nodeid=0,cpus=0,memdev=m0 -numa node,nodeid=1,cpus=1,memdev=m1)
fi
if [[ $nodes == 2 && $cpus == 4 ]]; then
    memory=(-m 1024M -object memory-backend-ram,id=m0,size=512M -object memory-backend-ram,id=m1,size=512M
            -numa node,nodeid=0,cpus=0,cpus=2,memdev=m0 -numa node,nodeid=1,cpus=1,cpus=3,memdev=m1)
fi
# PEBS format is a non-migratable KVM CPU capability on some hosts.
# Never request a format or MSR that the host has not exposed.
cpu=host
case "${UPAGER_QEMU_PEBS:-0}" in
    0) ;;
    1) cpu=host,migratable=off,pmu=on ;;
    *) echo "invalid UPAGER_QEMU_PEBS" >&2; exit 2 ;;
esac
if [[ $suite == access-* ]]; then
    if [[ $machine == q35,accel=tcg,* ]]; then
        cpu=max
    fi
    printf 'cpu=%s\n' "$cpu" >qemu-cpu.txt
fi
timeout -k 5 "$timeout_s" "${launcher[@]}" "${QEMU:-qemu-system-x86_64}" \
    -machine "$machine" -cpu "$cpu" -smp "$cpus,maxcpus=$cpus" "${memory[@]}" \
    -nographic -monitor none -nic none -nodefaults -no-reboot \
    -kernel bzImage -initrd initrd.gz -serial stdio "${drives[@]}" \
    -append "console=ttyS0 rdinit=/init loglevel=3 upager_lab_driver=1 upager_pressure_guest=1 transparent_hugepage=never oops=panic panic=1$scan_arg" \
    </dev/null >serial.raw 2>qemu.err
sha256sum serial.raw > manifest.after
if [[ ${feed:-} == host-* ]]; then
    sha256sum qemu-ram.json host-perf.log >>manifest.after
    if [[ ${UPAGER_ACCESS_PATH:-0} == 1 ]]; then
        sha256sum access.dump >>manifest.after
    fi
fi
if [[ $suite == access-* ]]; then
    sha256sum qemu-cpu.txt >> manifest.after
fi
if [[ -n $rotate ]]; then
    exec python3 -B "$src/check_rotate.py" "$rotate" .
elif [[ ${UPAGER_ACCESS_PATH:-0} == 1 ]]; then
    exec python3 -B "$src/check_access_matrix.py" --path-case "$suite" .
elif [[ $suite == access-scan-path ]]; then
    exec python3 -B "$src/check_native_path.py" "$suite" serial.raw "$flow"
elif [[ $suite == access-scan-* ]]; then
    exec python3 -B "$src/check_native_scan.py" "$suite" serial.raw
elif [[ $suite == access-* ]]; then
    exec python3 -B "$src/check_access.py" "$suite" serial.raw "${seed:-}" "${feed:-}"
fi
python3 -B "$src/check_batch_run.py" "$suite" serial.raw
