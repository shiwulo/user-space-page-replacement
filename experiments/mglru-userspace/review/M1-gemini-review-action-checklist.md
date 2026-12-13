# M1 Gemini Review Action Checklist — M0 3/4 NOT CLOSED (Pending Muse Approval)

Documentation-only action checklist recording Gemini review verdicts and pre-wiring remediation items on branch `review/m1-probe-crosswalk`. This file does **not** modify `main`, kernel/userspace code, baseline artifacts, ABI definitions, or acceptance thresholds, and performs no wiring or guest tests.

- **Milestone status:** `M0 3/4 NOT CLOSED`; **no M2**.
- **Governance status:** **Pending Muse approval** before any wiring, fixture lock, or formal handoff.
- **Provenance note:** Draft verifier / `llen` / `endpoint` implementations remain outside public `main` (see [M1-schema-provenance.md](M1-schema-provenance.md)); no unreleased runtime code or guest PASS is claimed here.

## Review Verdict Summary

| Item | Gemini Verdict | Blocking Scope / Gaps Recorded | Approval Status |
|---|---|---|---|
| **Pack C** | `DIAGNOSTIC_ONLY_ACCEPTED` | Diagnostic evidence only; **formal per-CPU** (formal verifier per-CPU / per-link workload evidence) and **`missed` gaps** remain open. | Pending Muse approval |
| **`llen` draft** | `DRAFT_NEEDS_FIX_BEFORE_WIRING` | Must fix returned field lengths before reads, missing `missed` never zero, and full link and fd cleanup before wiring. | Pending Muse approval |
| **`endpoint` draft** | `DRAFT_REJECT_OR_REVISE_BEFORE_WIRING` | Must fix same-window `S0`/`S1` field validation, producer join and drain, trace-ledger per-bucket reconciliation, and wrong-epoch / wrong-request / once-only negative controls before wiring. | Pending Muse approval |

## Action Items (Target File & Validation per Fix)

| ID | Area / Verdict | Required Fix or Gap Closure | Target File / Artifact Scope | Required Validation (Before Wiring / Acceptance) |
|---|---|---|---|---|
| **C-1** | Pack C (`DIAGNOSTIC_ONLY_ACCEPTED`) | Close **formal per-CPU** evidence gap: produce formal verifier per-CPU / per-link workload rows rather than relying on diagnostic ELF output. | Formal verifier Pack#4 deliverable (per [M1-verifier-evidence-checklist.md](M1-verifier-evidence-checklist.md) and [M1-offline-evidence-manifest-template.md](M1-offline-evidence-manifest-template.md)) | All 32 formal links (2 vCPU x 16) reported with `vCPU`, `probe`, BPF `prog_id`, BPF `link_id` (not `PERF_EVENT_IOC_ID`), `run_cnt`, `map_inv_sum`, and post-run cleanup on the pinned image. |
| **C-2** | Pack C (`DIAGNOSTIC_ONLY_ACCEPTED`) | Close **`missed` gap**: distinguish kprobe `missed` accounting from tracepoint link/loss/count checks rather than assuming zero across all 32 links. | Formal verifier `missed` reporting path & Pack#4 manifest rows | For all **14 kprobe links**: verify returned `llen` and `BPF_PERF_EVENT_KPROBE` before reading `missed`, require `missed_checked=true` and individually attributed `missed==0` (unchecked, missing, or `missed>0` fails closed; empty `kprobe_profile` is never proof of zero missed). For the **18 tracepoint links**: kprobe `missed` is **not applicable** and **never assumed zero**; require non-legacy link, post-detach `ENOENT`, quiescent `run_cnt==map_inv_sum`, `rb_drops==0`, `abi_mismatch==0`, and `unknown_enum==0`. |
| **L-1** | `llen` (`DRAFT_NEEDS_FIX_BEFORE_WIRING`) | Check **returned field lengths before reads** (validate kernel/syscall returned info length before reading each struct member). | Draft `llen` source (pre-wiring draft outside `main`) | Offline unit test with truncated/short `info_len` returns explicit error/unavailable status with zero out-of-bounds or uninitialized field reads (sanitizer/bounds check clean). |
| **L-2** | `llen` (`DRAFT_NEEDS_FIX_BEFORE_WIRING`) | Enforce **missing `missed` never zero**: when `missed` cannot be queried or is outside returned info length, mark `missed_checked=false` / fail closed and never coerce to `0`. | Draft `llen` source (pre-wiring draft outside `main`) | Offline negative unit test simulating absent/unreturned `missed` field asserts `missed_checked=false` and non-PASS / fail-closed return (never `missed=0` + checked). |
| **L-3** | `llen` (`DRAFT_NEEDS_FIX_BEFORE_WIRING`) | Enforce **full link and fd cleanup** on both normal exit and every partial-failure / error path (BPF links, prog/map fds, perf fds). | Draft `llen` source (pre-wiring draft outside `main`) | Offline failure-injection test (partial attach/open failure) verifies zero leaked fds (`/proc/self/fd` delta = 0) and full link detach/close before return. |
| **E-1** | `endpoint` (`DRAFT_REJECT_OR_REVISE_BEFORE_WIRING`) | Enforce **same-window `S0`/`S1` field validation** against the real read-only `stats` ABI (reject mismatched phases/windows, malformed parses, or fabricated fields such as nonexistent `pending`). | Draft `endpoint` source (pre-wiring draft outside `main`; schema ref [M1-ABI-v1.0.md](M1-ABI-v1.0.md)) | Offline tests verify matching `phase_id`/window enforcement, strict field parse checks on real read-only `stats`, and rejection of cross-window or truncated snapshots. |
| **E-2** | `endpoint` (`DRAFT_REJECT_OR_REVISE_BEFORE_WIRING`) | Enforce **producer join and drain**: explicitly join/confirm exit of reply-producing workers and drain in-flight replies prior to taking `S1`. | Draft `endpoint` source & harness teardown path (pre-wiring draft outside `main`) | Offline concurrency/teardown test confirms producer thread/process join completes and receive path drains before `S1` snapshot is captured (no late post-`S1` mutation). |
| **E-3** | `endpoint` (`DRAFT_REJECT_OR_REVISE_BEFORE_WIRING`) | Enforce **trace-ledger per-bucket reconciliation**: reconcile received, consumed, and every drop-reason bucket individually against the tracepoint ledger (not aggregate-only sums; keep exploratory-3 and formal-5 separate). | Draft `endpoint` reconciliation logic (pre-wiring draft outside `main`; Eq3 ref [M1-ABI-v1.0.md](M1-ABI-v1.0.md)) | Offline ledger test injecting single-bucket mismatches (e.g., swapping counts between two drop buckets while preserving total) must fail reconciliation. |
| **E-4** | `endpoint` (`DRAFT_REJECT_OR_REVISE_BEFORE_WIRING`) | Add explicit **negative controls: wrong epoch, wrong request, and once-only** settlement (`WRONG_EPOCH`, `WRONG_REQ_ID`, and duplicate/replay rejection without second settlement). | Draft `endpoint` negative-control suite (pre-wiring draft outside `main`) | Offline negative-control tests verify: wrong `slot_epoch` classified `WRONG_EPOCH`, unknown/mismatched `req_id` classified `WRONG_REQ_ID`, and duplicate valid replies never settle twice (`DUPLICATE` drop, `terminal_count` unchanged). |

## Open Fixtures & Governance Gate

- **`F1m` (OPEN):** Pre-check recorded (`0/43` userspace across six classic windows); remains **open / unlocked** and not accepted.
- **`F4` (OPEN):** Pre-check recorded (5 runs: 2 clean background, 2 contaminated, 1 hit cap without trigger); remains **open / unlocked** and not accepted.
- **Muse approval (PENDING):** All items above (`C-1`..`E-4`, `F1m`, `F4`) remain **pending Muse approval** before wiring or formal M1 progression.
- **Unchanged boundaries:** `main`, kernel/userspace code, baseline, ABI, and thresholds are untouched; **M0 3/4 NOT CLOSED; no M2**.
