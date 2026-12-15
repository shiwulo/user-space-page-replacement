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
The owner enables its two regions and passes the ring descriptor across exec.
For example, with the ring open on fd 3, the following command waits for two
file batches under memory.max pressure.

```sh
upager-ringd --ring-fd 3 --interval-ms 50 --batch 32 --swappiness 0 \
    --hold-ms 3000 --max-dones 2
```

The guest disables in-kernel MGLRU for these experiments. The daemon selects
logical slots. The kernel validates each selection and reports actual reclaim.
The guest fragment is for disposable test VMs only.
