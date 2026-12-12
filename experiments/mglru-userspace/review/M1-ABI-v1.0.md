# numa3 M1 Tracepoint ABI v1.0 — offline freeze candidate; M0 NOT CLOSED

Namespace upager. Each event has kernel-owned tracefs common_* plus abi_version:u16=1, ctx_class:u8, write_id:u64 before its own fields. Timestamp is the trace timestamp; duration fields are CLOCK_MONOTONIC ns. Page counts are base pages. No selected slot is s32 -1. These widths and signedness are normative; check offsets against the exact built tracefs format, not a packed C struct. Unsupported version, absent required field or incompatible format is infrastructure failure, not zero. The existing M0 image does not implement this ABI.

```text
reclaim_write_begin: memcg_id:u64 target_pages:u64 wait_nominal_budget_ns:u64
reclaim_write_end: rc:s32 reclaimed_pages:u64 pure_wait_ns:u64 total_write_ns:u64 rounds:u32 userspace_reclaimed_pages:u64 fallback_mask:u32 hook_entries:u64 submitted:u64 terminal_count:u64 skip_no_daemon:u64 skip_busy:u64 skip_no_candidate:u64 skip_budget:u64 skip_signal:u64
victim_req_submit: req_id:u64 slot_epoch:u64 nr_slots:u16 limit_ns:u64 round_deadline_ns:u64 budget_deadline_ns:u64
victim_req_complete: req_id:u64 slot_epoch:u64 selected_slot:s32 terminal:u8 wait_ns:u64 reclaimed_pages:u64 reply_consumed:u8
victim_reply_drop: req_id:u64 slot_epoch:u64 rx_req_id:u64 rx_epoch:u64 slot:s32 drop_reason:u8
classic_userspace_isolate: req_id:u64 slot_epoch:u64 selected_slot:s32 scanned_pages:u64 isolated_pages:u64
classic_scan_account: memcg_id:u64 scan_class:u8 lru:u8 fallback_mask:u32 scanned_pages:u64 reclaimed_pages:u64
native_semantic: memcg_id:u64 native_semantic_id:u16 action:u8
non_admin_bypass: memcg_id:u64 reason:u8 wait_ns:u64
```

## Numeric table
- ctx_class: 0 UNKNOWN, 1 ADMIN, 2 MEMCG_MAX, 3 MEMCG_HIGH, 4 KSWAPD, 5 DIRECT, 6 DEBUGFS, 7 LIFECYCLE, 8 NODE.
- terminal: 0 reserved, 1 MATCHED, 2 INVALID_SLOT, 3 STALE_CANDIDATE, 4 DAEMON_GONE, 5 SIGNAL_CANCELLED, 6 ROUND_TIMEOUT, 7 WRITE_BUDGET_EXHAUSTED. MATCHED requires actual locked isolation; it does not imply a reclaimed page. Only sent requests have a terminal event.
- drop_reason: 0 reserved, 1 LATE, 2 DUPLICATE, 3 WRONG_EPOCH, 4 WRONG_REQ_ID, 5 MALFORMED.
- scan_class: 0 reserved, 1 NORMAL, 2 FAILOVER. lru follows this build: 0 INACTIVE_ANON, 1 ACTIVE_ANON, 2 INACTIVE_FILE, 3 ACTIVE_FILE, 4 UNEVICTABLE.
- native_semantic_id: 0 reserved; 1–10 as in M1-probes-v1.0.md. action: 0 reserved, 1 ENTER, 2 EFFECT.
- non_admin_bypass.reason: 0 reserved, 1 MEMCG_MAX, 2 MEMCG_HIGH, 3 KSWAPD, 4 DIRECT, 5 DEBUGFS, 6 LIFECYCLE, 7 OTHER_OUT_OF_SCOPE. Non-admin bypass has write_id=0, wait_ns=0.
- fallback_mask: bits 0 NO_DAEMON, 1 BUSY, 2 NO_CANDIDATE, 3 ROUND_TIMEOUT, 4 BUDGET, 5 INVALID_SLOT_UNRECOVERED, 6 STALE, 7 SIGNAL, 8 DAEMON_GONE; other bits reserved. A mask is not a count.

## Timeout, terminal settlement and accounting
1. The endpoint state lock serializes response acceptance, timeout, signals and daemon exit. At the winning transition, remove the full request tuple from PENDING and insert a terminal or reply-consumed history entry before releasing the same lock. No unlocked gap may expose the retired request as unknown. For an accepted response, keep its reply-consumed entry while isolation completes, then update it to its final outcome; duplicates never settle a second time. A retry has a fresh req_id.
2. A timeout queues exactly one victim_req_complete when the terminal outcome and wait duration are known, using an immutable snapshot taken under the state lock. A consumed response emits complete only after final isolation/reclaim attribution is known. Publish complete before write_end, outside the endpoint lock, and retain the owning write reference until the event is published. No req_complete for a rejected frame or an unsent attempt.
3. Measure pure_wait_ns by summing per-request monotonic elapsed time from entering the wait protocol after submission (before the first condition check) to the waiting task observing the lock-protected disposition. Include wakeup/reacquisition delay; exclude subsequent folio isolation, IO, reclaim and event emission. An already decided outcome at entry requires no sleeping, but elapsed protocol time is measured; pre-submit skip is zero. Record total_write_ns separately. Never wait with lru_lock held. Nominal cumulative budget 25000000 ns; acceptance limit 30000000 ns for the actual sum. Use TASK_KILLABLE, high-resolution timeout, and no further submission after the first actual timeout. Use the earlier effective round/write deadline; ties are WRITE_BUDGET_EXHAUSTED. A response evaluated under the state lock at or past the effective deadline cannot win; if already cancelled it is classified by history. A pre-submit budget failure counts as skip_budget, no req_id and no terminal.
4. Validation order: MALFORMED first; then full-tuple history (reply consumed → DUPLICATE, terminal without consumption → LATE); then identifiable current req_id with wrong slot_epoch → WRONG_EPOCH; otherwise nonmatching req_id → WRONG_REQ_ID. Valid live frames are consumed exactly once, including an invalid selected slot. Retain the 64 most recent retired tuples **per endpoint**, plus active and settling tuples outside that ring until finished. Older, unprovable frames are not guessed late. Emit victim_reply_drop at validation, count once, no wake on drop. Use only trusted internal write attribution; otherwise write_id=0.
5. At a consistent snapshot, for each write:
   - hook_entries = submitted + skip_no_daemon + skip_busy + skip_no_candidate + skip_budget + skip_signal.
   - submitted = sum(terminal[1..7]) + pending_or_settling. At write_end pending_or_settling=0 and rounds=submitted=terminal_count.
   - received = reply_consumed + sum(drop_reason[1..5]) + received_pending. Check at a synchronized receive boundary and reconcile deferred counters/events; frames after write_end are an additional receive interval. Origins that cannot be trusted are counted and reconciled in write_id=0, never fabricated.
   Every offer including retry increments hook_entries once; an unsent offer enters exactly one skip bucket in the same write. If multiple pre-submit conditions apply, use the first tested in fixed order SIGNAL, BUDGET, NO_DAEMON, BUSY, NO_CANDIDATE. Expose loss/stream-health separately; absence of event delivery is not proof of zero.

## Classic list separation and acceptance boundary
Same-build mm/vmscan.c:1988 declares up_classic_isolate(dst); :2005 inserts into dst; :2011–2015 enters shrink_inactive_list and allocates its automatic folio_list; :2044 passes that call instance to up_classic_isolate; ordinary :2048 instead calls isolate_lru_folios. Userspace entry mm/upager_lab.inc:166 calls shrink_inactive_list(1,...,&selected); ordinary mm/vmscan.c:5862 → shrink_list → :2305 calls the helper with NULL. These are distinct calls and distinct stack list instances, never a shared list instance; :2068 shrink_folio_list is shared code. Unsuccessful daemon path is FAILOVER, successful isolate followed by residual scan is NORMAL. Count actual pages, not the fatal-signal synthetic SWAP_CLUSTER_MAX.

M0 NOT CLOSED: static evidence is not guest observation. Required unknown probes cap M1 at INCONCLUSIVE. No formal M1 data credit before guest snapshots, tool checks and A1 closure; online results and offline ABI signoff are separate.
