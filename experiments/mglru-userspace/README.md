# Userspace page-selection research
Linux base: Ubuntu linux-source-7.0.0 package 7.0.0-44.44 (Linux 7.0.14).
Pristine tarball SHA-256: fc43404bae2f9ef4e4be5c772128f7995c7643014d7ae361ceaa94498eaeff3f. Baseline commit: b7e6aa71cd171a09819dcbd0557cbca1aa276a7d. Guest changes: 5ca184b1aec4eb9e209c02db25da04dd321cb000.
The repository already contains the guest modifications. Do not reapply the historical patches.
Existing guest regression: valid reply, invalid reply, and absent daemon pass with data readback.
M0 inventory remains under review; M1 and live PEBS are not validated. Sources are for an isolated QEMU guest.
No guest images, runtime binaries, raw host logs or credentials are included. Lab runners require the original runtime layout.

## Build the isolated ring guest

Run from the kernel tree root with the x86-64 kernel build dependencies installed.
Keep the historical schema configuration intact and build in a new directory.

```sh
profile=$(mktemp -d)
exp=experiments/mglru-userspace
scripts/kconfig/merge_config.sh -m -O "$profile" \
    "$exp/guest-m1-schema.config" "$exp/guest-ring.config"
make O="$profile" olddefconfig
make O="$profile" -j8 bzImage
export KERNEL="$profile/arch/x86/boot/bzImage"
```

The ring daemon uses timerfd for periodic samples and select for completions.
For the file tests, the owner enables both regions and passes the ring
descriptor across exec. An anonymous-only owner can use
`UP_PRE_MGLRU_ENABLE_ANON` immediately after `UP_PRE_REGION_SET`. The
file row then has zero pages and the region cannot be extended in place.
For example, with the ring open on fd 3, the following command waits for two
file batches under memory.max pressure.

```sh
upager-ringd --ring-fd 3 --interval-ms 250 --batch 32 --swappiness 0 \
    --hold-ms 3000 --max-dones 2
```

The guest disables in-kernel MGLRU for these experiments. The daemon selects
logical slots. The kernel validates each selection and reports actual reclaim.
The guest fragment is for disposable test VMs only.

Set `BUSYBOX` to an absolute path to a static BusyBox with the required
mount, cgroup setup, swap and shell utilities. Set `QEMU` if the KVM-capable
QEMU binary is outside PATH. Run these cases one at a time from a scratch
directory using the absolute path to `source/run-batch-guest.sh` with
`mglru-ringd-cold0` or `mglru-ringd-cold1` as the argument. Each invocation
creates fresh data and swap images in its own temporary run directory.
The two cases reverse which half of the file is repeatedly read.

## Prepare paired benchmark configurations

Keep the validation images above. Use fresh output directories for timings.
Set `stock` to the absolute path of an unmodified Linux 7.0.14 tree. Run the
following in the experimental tree. This disables lock debugging and ftrace
in both builds. Kconfig still selects different symbols in the two trees.

```sh
exp=experiments/mglru-userspace
base=$(mktemp -d)
for variant in native experimental; do
    out="$base/$variant"
    mkdir "$out"
    scripts/kconfig/merge_config.sh -m -O "$out" \
        "$exp/guest-m1-schema.config" "$exp/guest-ring.config" "$exp/guest-bench.config"
    tree=$PWD
    if test "$variant" = native; then
        tree=$stock
        scripts/config --file "$out/.config" --set-str LOCALVERSION "-vanilla-comparison" \
            -u UPAGER_MGLRU
    fi
    make -C "$tree" O="$out" olddefconfig
    make -C "$tree" O="$out" -j8 bzImage
done
scripts/diffconfig "$base/native/.config" "$base/experimental/.config"
```

Check the active MGLRU setting in every guest. The native control keeps
kernel MGLRU enabled. For an additional control, boot the experimental
image with kernel MGLRU enabled and leave the shared ring closed.
