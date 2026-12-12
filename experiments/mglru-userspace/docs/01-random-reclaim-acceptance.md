# Milestone 01 — guest memcg proactive reclaim RPC
1. Scope: a test-only process named upager-test explicitly requests memory.reclaim on its non-root cgroup. An ordinary allocator, kswapd, or another group never waits for the daemon.
2. Kernel offers at most 8 eligible base anonymous folios from one oldest-generation window, as a sequence and slot indices; uniformly seeded userspace daemon chooses a slot. The kernel validates the sequence and ownership before isolating the exact chosen folio. Evidence: offers/honored/reclaimed counters and the selected PFN is observed swapped by the original owner. Data must match on refault.
3. Send a previous sequence and an out-of-range slot; expect ESTALE and EINVAL, no honored change for the bad response. Withhold the valid response to force bounded fallback; the cgroup reclaim still runs.
4. Stop the daemon and run the same command, check stock reclaim progress, no successful daemon selections and no hang.
5. Only the experimental guest kernel is built and booted. Save kernel patch, VMLinux build and boot logs and exact test commands. No numbers are final before end-to-end assertions pass.
