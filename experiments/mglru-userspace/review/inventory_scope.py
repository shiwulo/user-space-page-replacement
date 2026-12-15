"""Expected object scopes, never inferred runtime entry chains."""

VM = "mm/vmscan.o"
CG = "mm/memcontrol.o"
PA = "mm/page_alloc.o"
WS = "mm/workingset.o"
EX = "kernel/exit.o"

# A branch may bypass source helpers in optimized code. Such shortcuts
# are separate observations and never establish inlining by themselves.
ROUTES = {
    "memory.reclaim": [(CG, "memory_reclaim", VM, "user_proactive_reclaim"),
                       (VM, "user_proactive_reclaim", VM, "try_to_free_mem_cgroup_pages_ctx")],
    "memory.max": [(CG, f, VM, "try_to_free_mem_cgroup_pages")
                   for f in ("try_charge_memcg", "memory_max_write")],
    "memory.high": [(CG, f, VM, "try_to_free_mem_cgroup_pages")
                    for f in ("reclaim_high", "memory_high_write")],
    "allocator": [(PA, f, VM, "try_to_free_pages") for f in
                  ("__alloc_pages_direct_reclaim", "__perform_reclaim", "__alloc_pages_slowpath")],
    "kswapd": [(VM, "kswapd", VM, "balance_pgdat"),
               (VM, "balance_pgdat", VM, "kswapd_shrink_node"),
               (VM, "kswapd_shrink_node", VM, "shrink_node"),
               (VM, "balance_pgdat", VM, "shrink_node")],
    "node": [(PA, "__alloc_pages_slowpath", VM, "node_reclaim"),
             (VM, "node_reclaim", VM, "__node_reclaim"),
             (VM, "reclaim_store", VM, "user_proactive_reclaim")],
    "common": [(VM, a, VM, b) for a, b in (
        ("try_to_free_mem_cgroup_pages", "try_to_free_mem_cgroup_pages_ctx"),
        ("try_to_free_mem_cgroup_pages_ctx", "do_try_to_free_pages"),
        ("try_to_free_pages", "do_try_to_free_pages"),
        ("do_try_to_free_pages", "shrink_zones"), ("shrink_zones", "shrink_node"),
        ("do_try_to_free_pages", "shrink_node"), ("shrink_node", "shrink_node_memcgs"),
        ("shrink_node_memcgs", "shrink_lruvec"), ("shrink_node", "shrink_lruvec"))],
    "native": [(VM, a, VM, b) for a, b in (
        ("shrink_node", "lru_gen_shrink_node"), ("shrink_lruvec", "lru_gen_shrink_lruvec"),
        ("kswapd_age_node", "lru_gen_age_node"), ("try_to_shrink_lruvec", "evict_folios"),
        ("lru_gen_seq_write", "run_cmd"), ("lru_gen_seq_write", "evict_folios"),
        ("run_cmd", "run_aging"), ("run_cmd", "run_eviction"),
        ("run_aging", "try_to_inc_max_seq"), ("run_eviction", "evict_folios"))],
    "lifecycle": [(CG, "mem_cgroup_attach", VM, "lru_gen_migrate_mm"),
                  (EX, "try_to_set_owner", VM, "lru_gen_migrate_mm"),
                  ("kernel/fork.o", "kernel_clone", VM, "lru_gen_add_mm"),
                  ("kernel/fork.o", "__mmput", VM, "lru_gen_del_mm"),
                  ("fs/exec.o", "begin_new_exec", VM, "lru_gen_add_mm")],
    "rmap": [("mm/rmap.o", "folio_referenced_one", VM, "lru_gen_look_around")],
    "workingset": [(WS, "workingset_eviction", WS, "lru_gen_eviction"),
                   (WS, "workingset_refault", WS, "lru_gen_refault")],
    "classic": [(VM, "shrink_lruvec", VM, h) for h in ("up_classic_scope", "up_classic_reclaim")],
}
TABLES = [(CG, "memory_files", n) for n in ("memory_high_write", "memory_max_write", "memory_reclaim")]
TABLES += [(CG, "memory_cgrp_subsys", "mem_cgroup_css_offline"),
           (VM, "lru_gen_rw_fops", "lru_gen_seq_write")]


def scope(routes, tables, records, edges, pointers, objects, base):
    def local(obj, name):
        return [(n, k) for o, n, k in records[name]["symbols"] if o == obj and k in "tTwW"]

    def classify(src, fn, dst, target):
        caller = local(src, fn)
        callee = local(dst, target)
        hits = []
        for i, (path, _, _, owner, _, name, kind) in enumerate(edges):
            if not name or path != src or base(owner) != fn or base(name) != target:
                continue
            if not any(n == owner for n, _ in caller) or not any(n == name for n, _ in callee):
                continue
            if src != dst:
                if kind != "relocation" or [src, name, "U"] not in records[target]["symbols"]:
                    continue
                defs = [o for o, n, k in records[target]["symbols"] if o != "vmlinux" and
                        k in "TW" and n == name and objects[o]["archive_member"]]
                if defs != [dst]:
                    continue
            hits.append(i)
        reason = ("object-branch" if hits else "missing-caller-symbol" if not caller else
                  "missing-target-symbol" if not callee else "no-direct-branch")
        return dict(caller=[src, fn], target=[dst, target], reason=reason, evidence=hits)

    pairs = {axis: [classify(*pair) for pair in group] for axis, group in routes.items()}
    callbacks = []
    for obj, table, name in tables:
        hits = [i for i, (path, section, offset, owners, targets, expr) in enumerate(pointers)
                if path == obj and len(owners) == 1 and owners[0][0] == table and targets == [name]]
        callbacks.append(dict(object=obj, table=table, target=name, evidence=hits))
    return pairs, callbacks
