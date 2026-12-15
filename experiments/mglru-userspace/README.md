# Userspace page-selection research
Linux base: Ubuntu linux-source-7.0.0 package 7.0.0-44.44 (Linux 7.0.14).
Pristine tarball SHA-256: fc43404bae2f9ef4e4be5c772128f7995c7643014d7ae361ceaa94498eaeff3f. Baseline commit: b7e6aa71cd171a09819dcbd0557cbca1aa276a7d. Guest changes: 5ca184b1aec4eb9e209c02db25da04dd321cb000.
The repository already contains the guest modifications. Do not reapply the historical patches.
Existing guest regression: valid reply, invalid reply, and absent daemon pass with data readback.
M0 inventory remains under review. M1 and formal B retain separate acceptance criteria.
The Intel KVM guest delivered [precise PEBS records](review/qemu-pebs.md)
with zero data addresses. The [daemon](review/daemon-access-feed.md) uses
PTE young and randomizes ties. Separate [host Linux PEBS measurements](review/qemu-host-pebs.md)
identified hot pages in TCG. The [three-minute test](review/qemu-pebs-minute.md)
checks page identity and byte offsets as the guest switches hot pages every minute.
Its standalone runner records private raw perf windows for offline replay,
including event attributes, clock conversion and QEMU reverse lookups.
Run `run-access-minute.sh strict` for a three-minute recording and a
[page-by-page heatmap](review/qemu-pebs-minute-strict.svg). This requires
all eight active pages in each window, rejects multiplexed counters and
checks every test-page hit against the inner clock bounds. Replay with
`check_minute.py --strict minute RUN`.
Use `check_minute.py --require-all-hot minute RUN` to require a sample
from each of the eight active pages in every window.
The [timed file reclaim test](review/pebs-minute-reclaim.md) repeats that
A → B → A pattern on a read-only disk. Each strategy runs for three minutes
in one TCG guest, with a fresh cgroup and daemon for each interval.
The [resident test](review/resident-hot-pages.md) keeps one daemon, owner,
ring and cgroup for the full three minutes. It replays all 96 victims per
boot and checks the sampled hot half against independent memory pressure,
kernel return values and file contents.
An [optional deferred LRU insertion test](review/deferred-lru-add.md)
tracks file pages still pending on the faulting CPU after readback.
Both three-minute runs recognized all 96 refaults and reproduced the
original victim order. The boot option defaults to off.
The [late access experiment](review/charge-renewal.md) changes which pages are
hot after nomination. The daemon can withdraw an expired offer and refresh
the PTE inventory before selecting again. The guest traces the actual retry
decision at the allocating task and separates native from user-selected frees.
The [in-place replacement experiment](review/charge-handoff.md) keeps the
original file batch available while the daemon checks PTEs and prepares a
new list. Both winners of the claim race are verified against one DONE,
the kernel charge path and the actual file offsets that disappeared.
The [four-batch test](review/charge-series.md) changes the hot set twice
while memory.max consumes the same run. It checks stale updates, allows
an optional shorter last batch and identifies native losses by file offset.
The two four-batch replay tools also use read-only `debugfs` to verify
the contents of the archived ext4 image.
The [second PTE observation](review/charge-cooling.md) lets the daemon
fill the final slot after a group of pages stops receiving reads for
500 ms. A renewed read after nomination caused the kernel to skip the
page in both directions. This option defaults to off.
The [conditional spare test](review/charge-spare.md) gives the daemon one
more choice for that final position. When the primary became hot, the
kernel reclaimed the preselected spare in all three trials where it
remained cold. When both were hot, native reclaim supplied one page.
The final charge stack and per-page outcomes are checked together.
The [anonymous spare test](review/swap-choice.md) lets the daemon preselect
one alternate for direct swap pressure. It checks the actual swap PTEs,
the allocating task's immediate return and the later swap cache removals
across nine independent boots, including a switch to slot zero.
The [paired anonymous and file test](review/swap-file.md) submits a second
list of cold file pages to cover the direct reclaim shortfall during swap
I/O. In 15 boots it compares the exact pages selected, the immediate
charge return, and the later swap cache frees. It includes a case where
both file candidates heat up and native reclaim takes another hot page.
The [two-charge test](review/swap-waves.md) keeps the same owner, cgroup,
daemon and ring through a second allocation failure. It varies the time
between charges and the delay before swap cache cleanup. Both settings
are checked against individual page outcomes and kernel return values.
In a separate [paired memory.max test](review/host-pebs-selection.md),
the daemon uses corroborated host PEBS hits to protect hot file pages
accessed through a second mapping. Optional [same-boot kernel stacks](review/host-pebs-selection.md#同一次開機的核心回傳與呼叫堆疊)
link the first file reclaim wave to a fault and check both charge returns.
The [native MGLRU kernel log](review/native-scan-returns.md)
shows which calls returned immediately and which branches skipped eviction.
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

## Regular files on a read-only filesystem

An owner can register a shared read-only file range without registering
anonymous pages. [upager_file_ring](source/upager_file.h) returns a descriptor
for the separate daemon. The [ext4 guest guide](review/regular-file-reclaim.md)
includes the additional kernel configuration, the one-shot registration
checks, and a [workload](source/regular-live.c) that starts memory pressure on
its own clock. It also shows how to check native fallback with no daemon.

## Timer sampling and reproducible tie breaking

The [acceptance report](review/page-access-sampling.md) covers the PTE windows,
stale and recently touched candidates, per-wave readback, and hardware limits.
Pass `--tie-seed 12345` to `upager-ringd` to sample without replacement
within a partially selected score group. The default selection order stays in
effect when this option is absent. Each nomination logs its effective seed on
stderr. Preserve both stdout and stderr for replay.

With the guest prerequisites above, run these tests from the kernel tree root.
Keep the raw logs private. The hardware probe records guest virtual addresses.

```sh
set -eu
umask 077
src=$PWD/experiments/mglru-userspace/source
work=$(mktemp -d)
cd "$work"
UPAGER_QEMU_PEBS=0 "$src/run-batch-guest.sh" access-observe >control.log
UPAGER_QEMU_PEBS=1 "$src/run-batch-guest.sh" access-observe >pebs.log
UPAGER_TIE_SEED=12345 "$src/run-batch-guest.sh" access-tie-cold0 >first.log
UPAGER_TIE_SEED=12345 "$src/run-batch-guest.sh" access-tie-cold0 >repeat.log
UPAGER_TIE_SEED=67890 "$src/run-batch-guest.sh" access-tie-cold0 >reseed.log
UPAGER_TIE_SEED=12345 "$src/run-batch-guest.sh" access-tie-cold1 >mirror.log
python3 -B "$src/check_access_matrix.py" "$(head -1 first.log)" \
    "$(head -1 repeat.log)" "$(head -1 reseed.log)" "$(head -1 mirror.log)"
cat control.log pebs.log
```

The first line in each log identifies its private run directory. A successful
`access-observe` can report unverified hardware alongside verified PTE
observations. On the tested Granite Rapids model, use the [QEMU replay
instructions](review/qemu-pebs.md) to check precision independently. The
opt-in CPU configuration disables filtering for live migration. Use it only
for disposable guests that stay on one host.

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
