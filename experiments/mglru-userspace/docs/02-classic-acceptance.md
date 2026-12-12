# Stage 02A: establish classic LRU as the guest replacement-mode baseline
- Same existing guest bzImage, new private initramfs and swap, no host changes.
- Transition case: start MGLRU on, allocate and touch 32 MiB in a leaf memcg, synchronously write 0 to guest lru_gen/enabled, verify readback, then explicitly reclaim. Require pgscan and pgsteal to increase and observe at least one swapped PTE.
- Pressure case: with MGLRU off before allocation, cap only the test leaf at 24 MiB, touch 32 MiB with no memory.reclaim write, require memory.events:max, pgscan, pgsteal and swapped PTEs.
- In both cases no daemon, all experiment RPC counters unchanged, no OOM kill and byte-exact refault. Clear the test cap before reading back.
- Passing proves the classic fallback works. It does not certify zero MGLRU events. Stage 02B will use classic candidates; native MGLRU-on and off controls must exercise the same traced workload and distinguish disabled guard calls from substantive MGLRU work.
