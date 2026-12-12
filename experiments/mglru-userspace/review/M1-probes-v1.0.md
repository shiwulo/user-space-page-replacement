# M1 probe table v1.0 — offline candidate; M0 NOT CLOSED

ID equals native_semantic_id. In each row the policy column states what is zero-able; the observation column distinguishes entry from semantic effect. Link/object addresses are hex and tied to the M0 build fingerprints; linked addresses below omit ffffffff. Exact symbols use entry kprobe plus post-guard tracepoint, subject to runtime attach. In the same vmlinux and applicable .o symbol tables, none of the four unresolved names had exact or .isra/.constprop/.part matches. No claim of complete inlining is made. A verified unique clone retains entry kprobe. Only a uniquely proved inlined block may be substituted by semantic tracepoint; otherwise UNOBSERVABLE.

| ID / symbol | Policy / semantics | Same-build observation / guard |
|---|---|---|
| 1 lru_gen_shrink_node | MUST_ZERO in corresponding root/native window, kswapd subset is NON_ADMIN_ONLY | UNOBSERVABLE standalone; caller shrink_node 813ab0c0 / vmscan.o b400; b422 guard relocation and b52f calls lru_gen_rotate_memcg. Native root edge after guards, not shared caller entrance. |
| 2 lru_gen_shrink_lruvec | MUST_ZERO leaf/admin, direct native dispatch | Exact 813a8df0 / vmscan.o 9130; mm/vmscan.c:5817 dispatch then body marker. |
| 3 lru_gen_age_node | NON_ADMIN_ONLY kswapd path; compare the matching aging contrast | UNOBSERVABLE standalone; balance_pgdat 813ab770 / vmscan.o bab0; bc0e guard, bc60 protection. Source chain balance_pgdat → kswapd_age_node:6746 → :6752. Separate debugfs aging lru_gen_seq_write:5584 → run_cmd:5542 → run_aging:5502 → try_to_inc_max_seq:5510 is ID 5, not false proof of ID 3. |
| 4 evict_folios | MUST_ZERO native eviction; not shadow construction | Exact 813a85b0 / vmscan.o 88f0; vmscan.c:4911 native and :5532 debugfs, contexts separated. |
| 5 try_to_inc_max_seq | MUST_ZERO in matching native aging or debugfs window; ENTER distinct from sequence EFFECT | Exact 813a58b0 / vmscan.o 5bf0; get_nr_to_scan:4864 and debugfs :5510. |
| 6 lru_gen_look_around | MUST_ZERO only with matching rmap fixture; ENTER distinct from accessed-bit or generation effect | Exact 813aa790 / vmscan.o aad0. rmap.c:973 → vmscan.c:4246; rmap.o relocation folio_referenced_one+0x144 targets exact symbol. |
| 7 lru_gen_eviction | MUST_ZERO for native shadow creation; not classic shadow | UNOBSERVABLE standalone; workingset.c:394 → :232, workingset_eviction 813b8d60 / workingset.o 03f0, guard relocation 03fb. Caller is not a proxy for native entry. |
| 8 lru_gen_refault | MUST_ZERO in swap/refault controls; ordinary swap-in is not native refault | UNOBSERVABLE standalone; workingset_refault 813b9100 / workingset.o 0790; guard relocation 07b2 and source native branch workingset.c:545–546. |
| 9 lru_gen_migrate_mm | RETAIN_GUARD/lifecycle; not one of the 8 default native probes; no waits in this path | Exact 813aa730 / vmscan.o aa70; post-guard native list mutation, not common entry. |
| 10 mem_cgroup_css_offline | RETAIN_GUARD/lifecycle; not one of the 8 default native probes; common teardown may remain | Exact 813f0db0 / memcontrol.o 3aa0; after public entry, distinguish native helper at memcontrol.c:3952. |

Pending for runtime: match each required fixture to its specific probe and window, independently prove positive A1 and A2, and reconcile wide A1 with the exact new image. A required unresolved MUST_ZERO prevents PASS. M0 NOT CLOSED.
