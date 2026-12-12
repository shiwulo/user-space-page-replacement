# M0 call inventory — review draft
Scope: Linux 7.0.14-upager-lab, the precise Ubuntu 7.0.0-44.44 guest source/config only. The original source directory had no Git metadata: git_head: NONE. The publication commits are snapshots, not upstream commit IDs. Provenance and hashes: build-fingerprints.txt. This is a review draft, not acceptance or a claim of exhaustive dynamic coverage.

| Entry / purpose | Source route (file:line) | Policy / B expectation | Evidence and open issues |
|---|---|---|---|
| Explicit memory.reclaim | memcontrol.c:4652 -> vmscan.c:7791/7852 -> try_to_free_mem_cgroup_pages:6695 -> do_try_to_free_pages:6388 -> shrink_zones:6265 -> shrink_node:6083 -> shrink_lruvec:5803; MGLRU dispatch:5817, classic candidate:5823 | Common reclaim remains; actual MGLRU eviction zero in B; classic/user selection allowed | Static plus memcontrol.o/vmscan.o; existing three-role data readback passed, no A1/B/A2 counters |
| memory.max charge and limit write | memcontrol.c:2358/2430 and :4474/4512 -> same memcg entry | Keep kernel reclaim; no pager wait, distinguish from administrative | memcontrol.o relocations; classic pressure proven, separate replacement counter test pending |
| memory.high | memcontrol.c:2107 (charge recovery), :4419/4457 (limit write) -> same memcg entry | Keep kernel reclaim; non-proactive, no pager wait | Two different callers; no dedicated dynamic verdict |
| Direct allocator | page_alloc.c:4483 -> vmscan.c:6610/6645 -> do_try_to_free_pages -> shrink_zones/shrink_node | Keep kernel reclaim; no pager wait. Root dispatch vmscan.c:6091 separated from leaf dispatch | page_alloc.o relocation to try_to_free_pages; dynamic test not claimed |
| kswapd | vmscan.c:7387 -> balance_pgdat:6994/7114 -> kswapd_shrink_node:6921/6938 -> shrink_node:6083 | Kernel-owned; actual kswapd reclaim positive and no RPC wait in dedicated fixture | Resolve compiled clones to actual live symbols; dynamic test pending |
| Node reclaim / NUMA admin | vmscan.c:7666/7694 and :7940 -> user_proactive_reclaim with pgdat instead of leaf memcg; :7505 separate node path | Not a userspace target; exact nonroot memcg guard must reject it | Configuration and runtime dependency recorded separately; no exercise asserted |
| Debugfs aging/eviction | vmscan.c:5584 -> command dispatch :5571/:5574 -> run_aging:5502 / run_eviction:5513 -> evict_folios:4707 | Distinct management path, exclude explicit debugfs activity from normal fixture; inventory and separately test before any broader claim | Callback table and actual entry need runtime/compiled crosswalk |
| MGLRU internals | vmscan.c:4898/4911 try_to_shrink_lruvec -> evict_folios; :5047 leaf; :5068 root | Only semantically active MGLRU paths are MUST_ZERO in matching B fixture | Identify kprobe-eligible symbols in guest; verify A1/A2 separately |
| Swap-in / refault | swap_state.c:523 -> workingset.c:534/546 -> lru_gen_refault:283 | Common swap-in/refault kept. MGLRU-specific successful accounting separate; shadow-dependent | A POSITIVE requires a usable shadow; if absent, case cannot substantiate B zero |
| rmap / accessed bits | rmap.c:973 -> vmscan.c:4246 lru_gen_look_around | Common rmap remains; MGLRU-specific accessed-bit walk separate | Cross object call or inlining; no test claim |
| LRU insertion/removal | include/linux/mm_inline.h:254/284; wrappers:345/359/373. Runtime switch vmscan.c:5197/5230 drains into classic | Guards may execute; actual generation-list append/delete distinguished from classic behavior | Inline check against matching object disassembly, not absence from nm; ambiguous cases unobservable |
| MM lifecycle | kernel/fork.c:1195/2697 lru_gen_del_mm/add_mm; migration caller audit pending | Lifecycle bookkeeping not equivalent to victim choice; cannot claim whole-kernel zero | Keep indirect/inline gaps explicit |
| Classic selection and scan | vmscan.c:1978–2044 eligibility/isolate; :5823 selection; :5862 shrink_list; upager_lab.inc up_classic_scope/up_classic_reclaim | Selected folio after lock/revalidation; count real reclaim not just swap allocation. Normal scanning and failure fallback distinct | Existing source and regression; fine-grained attribution not measured |

## Eight review gates
1. Fingerprints: original package digest/source content identities, current kernel objects/config/vmlinux and patch digests included; live available_filter_functions and kallsyms snapshots and their hashes are outstanding.
2. Bidirectional closure: seed names plus ingress routes above. Unresolved debugfs ops targets, lifecycle/scheduler migration and build-specific indirect edges remain listed rather than inferred.
3. Two axes: expected policy effect versus observability. Current entries are classified; full per-symbol runtime mapping outstanding.
4. Object proof: matching-build object fingerprint and relocation/disassembly index included. vmlinux lacks DWARF/BTF. Map clones and inline bodies to a caller or semantic marker; unresolved cases UNOBSERVABLE.
5. Indirect/config gaps: debugfs file_operations dispatch, node reclaim CONFIG/mode, clone folding, rmap/PMU coverage and lifecycle paths stay explicit until resolved.
6. Classic boundary: eligible base-page selection before normal scan; post-reply recheck; actual pages reclaimed, scan pages and fallback disposition distinct.
7. Handoff only: guest bpf_stats_enabled, kprobes/list, per-CPU perf_event_open and A1 broad trace reconciliation outstanding; no M0 close or M1 valid formal data.
8. No assertion beyond matched fixtures and observed paths. No claim of all kernel callers zero, a tested 1% share, or live PEBS/IBS.

