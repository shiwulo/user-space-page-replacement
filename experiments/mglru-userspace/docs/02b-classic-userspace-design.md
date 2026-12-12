# 02B: run userspace selection without MGLRU
02A: same 7.0.14-upager-lab guest. The exact guest source's lru_gen_change_state(false) disables the core branch and, under each lruvec lock, drains multigeneration lists into ordinary LRU lists before the sysfs write returns. Never treat skipping lru_gen_shrink_lruvec() alone as a replacement.
 
## Call/data flow and ownership
1. The guest enables replacement only for the explicit memory.reclaim fixture, with MGLRU already disabled via its regular transition. Only target leaf memcg and node; initial workload is 4 KiB anonymous pages. Ordinary allocators and kswapd keep their existing nonblocking classic path.
2. In classic shrink_lruvec(), collect a bounded window at the cold end of LRU_INACTIVE_ANON under lru_lock with temporary refs. This is not the MGLRU generation list. Offer opaque generation-of-request + slot. Do not wait while holding lru_lock, a folio lock, or within blk_start_plug()/blk_finish_plug(). Prefer collecting outside the plug for this proactive fixture and passing the resolved selection down for one scan.
3. When shrink_inactive_list() would isolate folios, revalidate mode, target node/memcg, order, PTE/folio eligibility, and current inactive list membership under the lock. Use the same LRU deletion/accounting rules as isolate_lru_folios(); no removal from a stale list or access to a raw pointer from userspace. Drop all candidate refs before shrink_folio_list(); preserve NR_ISOLATED, PGSCAN/PGSTEAL, swap, rmap and dirty/writeback responsibilities.
4. No candidate, daemon exit, timeout, stale or invalid reply: native isolate_lru_folios() remains available without MGLRU. No daemon waits on allocator/kswapd or global reclaim. Disable concurrent mode-toggle in the controlled fixture, or synchronize and revalidate before isolation; never infer list type solely from an earlier global-branch check.
5. PEBS/IBS attribution comes later. Then explicit or asynchronous observations update userspace policy; not every raw PTE or inline access needs an RPC. Slab, group limits and OOM stay kernel policy.

## Tests before declaring 02B
- Existing 02A cases still pass without daemon. MGLRU-on positive control exercises target legacy paths at the same guest build. Replacement mode requires effective daemon control: record accepted selection, prove exactly that page was swapped, and verify original bytes after refault.
- Wrong epoch, invalid slot, unregister and timeout: zero honored replies, classic reclaim still advances, data survives. Also force native allocation pressure with daemon wedged; no synchronous wait from allocation path.
- Expose positive classic selection and reclaim events. Use eBPF entry probes and explicit post-guard events for inline functions; distinguish harmless disabled guard checks from actual MGLRU work. No supported probe/positive hit means unverified, not zero. Later include page-fault/refault, rmap, aging, fork/exec/exit and debugfs manual triggers before claiming full coverage.

## Per-trigger trace acceptance (verified against the guest source)
At mm/vmscan.c:6658, sc.proactive is derived from MEMCG_RECLAIM_PROACTIVE; the explicit caller sets that flag (vmscan.c:7795). The trace at :6668 exposes order and GFP flags only. The charge-driven caller (memcontrol.c:2430) shares that trace. Do not infer proactive vs pressure from that event alone.

Run separately with barriers around each independent measurement:
| Trigger | Positive control | RPC expectation |
| --- | --- | --- |
| Explicit leaf memory.reclaim | sc->proactive=true at dispatch; native end event and target pgsteal | With daemon responsive, observe accepted slot, swap and refault. |
| 32 MiB allocation under 24 MiB memory.max | memory.events:max delta, pgscan/pgsteal delta and proactive=false for matching target; verify data | With daemon connected but deliberately nonresponsive, observe zero RPC offers/waits. |
| Guest kswapd | mm_vmscan_kswapd_wake plus kswapd-attributed scan/reclaim; do not count only a wake or rely on a memcg event | Zero RPC offers/waits with daemon connected but paused; controller must still see background progress. |

Record actual RPC sleep/wait attempts by trigger separately from return-to-classic reasons. A missing wake, scan, probe or positive hit is inconclusive, not a zero result. Use only a disposable guest and bounded pressure/timeouts.
