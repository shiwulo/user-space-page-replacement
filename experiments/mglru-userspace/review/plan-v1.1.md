# Project plan v1.1
Isolate a userspace page-selection policy in a QEMU guest. The kernel keeps candidate validity, folio lifetime, accounting, swap/page tables and actual reclaim. Begin with random selection for controlled memory.reclaim only; CQ pressure and kswapd do not wait for userspace. PEBS/IBS ordering is later; live guests must not be conflated with native trace replay. Host kernel unchanged.

- M0 (0.5–1 h): freeze verifiable source/config/image, budget, call inventory, existing guest regressions. Draft due 22:50 Taipei. Runtime snapshots/preflight/A1 reconciliation are explicit pending gates.
- M1 (1.5–3 h initially): joint design, fixed ABI/per-vCPU eBPF and independent entry probes, A1/B/A2 with positive and negative controls; no acceptance before M0 gates, and a bounded-call or batching design if share below 1%.
- M2 (2–4 h): stuck daemon, write-scoped timeout, independent quota/kswapd acceptance, byte-exact readback; fallback to classic LRU and zero daemon waits in non-admin pressure.
- M3 (1.5–3 h): native PEBS samples and guest replay; candidate count, hot-candidate fraction and unknown coverage. AMD IBS and live guest PMU reported separately.
- M4 (2.5–5 h): freeze matrix, order, thresholds and exclusion rules before runs. Paired throughput, tail latency, reclaim, refault, CPU and waiting. Proposed limits relative to classic: throughput -5%, p95 +10%, paired 95% intervals. Publish reproducibility and rollback.

Workflow: independently proposed alternatives exchanged via Muse, cross-review and joint decision record. Guest evidence, Gemini assessment and Muse approval are needed to close each milestone. Do not interpret 10-minute reviews as test results. Stop isolated guest work on corrupt readback, OOM, host impact, or untrustworthy counters. Report coverage limitations and failed trials. See M0/M1 documents for details.

