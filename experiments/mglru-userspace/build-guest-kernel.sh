#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
A=$PWD
export PATH="$A/runtime/usr/bin:$PATH"
export LD_LIBRARY_PATH="$A/runtime/usr/lib/x86_64-linux-gnu"
export BISON_PKGDATADIR="$A/runtime/usr/share/bison"
export M4="$A/runtime/usr/bin/m4"
src="$A/kernel/linux-source-7.0.0"
obj="$A/kernel/build"
mkdir -p "$obj"
includes="-I$A/runtime/usr/include -I$A/runtime/usr/include/x86_64-linux-gnu"
libs="-L$A/runtime/usr/lib/x86_64-linux-gnu"
km(){ make -C "$src" O="$obj" HOSTCFLAGS="$includes" HOSTLDFLAGS="$libs" "$@"; }
if [[ ! -f "$obj/.config" ]]; then
  km tinyconfig
  "$src/scripts/config" --file "$obj/.config" \
    --enable 64BIT --disable X86_X32_ABI --enable SMP --enable IKCONFIG --enable IKCONFIG_PROC \
    --enable PCI --enable PCI_MSI --enable VIRTIO_MENU --enable VIRTIO --enable VIRTIO_PCI --enable VIRTIO_BLK \
    --enable BLOCK --enable BLK_DEV_INITRD --enable RD_GZIP --enable BINFMT_ELF --enable BINFMT_SCRIPT \
    --enable PROC_FS --enable PROC_PAGE_MONITOR --enable SYSFS --enable TMPFS --enable DEVTMPFS \
    --enable SERIAL_8250 --enable SERIAL_8250_CONSOLE --enable TTY --enable PRINTK \
    --enable CGROUPS --enable MEMCG --enable SWAP --enable LRU_GEN --enable LRU_GEN_ENABLED \
    --enable DEBUG_FS --enable MULTIUSER --enable FUTEX --enable EPOLL --enable PERF_EVENTS \
    --enable KVM_GUEST --enable ACPI --enable HIGH_RES_TIMERS \
    --disable UNWINDER_ORC --enable UNWINDER_FRAME_POINTER --disable STACK_VALIDATION --disable DEBUG_INFO_BTF \
    --disable WERROR --set-str SYSTEM_TRUSTED_KEYS '' --set-str SYSTEM_REVOCATION_KEYS '' --set-str LOCALVERSION "-upager-lab"
fi
km olddefconfig
for k in X86_64 SWAP MEMCG LRU_GEN LRU_GEN_ENABLED DEBUG_FS VIRTIO_PCI VIRTIO_BLK RD_GZIP SERIAL_8250_CONSOLE PROC_PAGE_MONITOR; do
  grep -q "^CONFIG_$k=y$" "$obj/.config" || { echo "missing CONFIG_$k";exit 9; }
done
km -j12 bzImage
sha256sum "$obj/arch/x86/boot/bzImage"
