# Userspace page-selection research
Linux base: Ubuntu linux-source-7.0.0 package 7.0.0-44.44 (Linux 7.0.14).
Pristine tarball SHA-256: fc43404bae2f9ef4e4be5c772128f7995c7643014d7ae361ceaa94498eaeff3f. Baseline commit: b7e6aa71cd171a09819dcbd0557cbca1aa276a7d. Guest changes: 5ca184b1aec4eb9e209c02db25da04dd321cb000.
The repository already contains the guest modifications. Do not reapply the historical patches.
Existing guest regression: valid reply, invalid reply, and absent daemon pass with data readback.
M0 inventory remains under review; M1 and live PEBS are not validated. Sources are for an isolated QEMU guest.
No guest images, runtime binaries, raw host logs or credentials are included. Lab runners require the original runtime layout.
