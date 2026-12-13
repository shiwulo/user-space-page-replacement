# M1 Probe ID Crosswalk (1–10) and ENTER/EFFECT Boundary — M0 NOT CLOSED

[M1-probes-v1.0.md](M1-probes-v1.0.md) is the canonical 1–10 audit table (`native_semantic_id` numbering); **IDs `1`–`10` are canonical audit-table IDs and do not imply ten runtime `upager:native_semantic` emitter sites**. [M1-ABI-v1.0.md](M1-ABI-v1.0.md) is the current offline ABI freeze candidate ([M1-ABI-v1.md](M1-ABI-v1.md) is a superseded historical draft).

**Scope & provenance boundary:** Public `main` currently contains the nine `upager` tracepoint declarations (`include/trace/events/upager.h`) without connected runtime emitters (see [M1-schema-provenance.md](M1-schema-provenance.md)). For the pinned integrated image **`c4d37309524241d6712bfb1195f782e7bb362ad1`**, only IDs **`1`, `3`, `7`, and `8`** are active `upager:native_semantic` payload emitters; IDs **`2`, `4`, `5`, `6`, `9`, and `10`** are currently observed via compiled entry kprobes, with canonical table design requirements retained as **pending pre-acceptance verification**. This document does **not** claim that public `main` ships unreleased runtime emitter code or any guest runtime PASS. No kernel code, gate, share threshold, or ABI value is changed here. Status: **M0 NOT CLOSED**; M2 is not entered.

## 1–10 Canonical Audit-Table Crosswalk

| Canonical ID (`M1-probes-v1.0.md`) | Symbol | Historical `M0-v1.1-static-supplement.md` index | Policy summary | Pinned image `c4d37309524241d6712bfb1195f782e7bb362ad1` observation & canonical requirement |
|---|---|---|---|---|
| 1 | `lru_gen_shrink_node` | 1 | `MUST_ZERO` (root/native); `NON_ADMIN_ONLY` (kswapd) | **Active `native_semantic` payload (`ENTER` only, `action=1`)**; no `EFFECT` |
| 2 | `lru_gen_shrink_lruvec` | 2 | `MUST_ZERO` (leaf/admin) | **Compiled entry kprobe only**; do not claim a connected post-guard runtime emitter; canonical post-guard requirement in `M1-probes-v1.0.md` retained (**pending pre-acceptance verification**) |
| 3 | `lru_gen_age_node` | 3 | `NON_ADMIN_ONLY` (kswapd) | **Active `native_semantic` payload (`ENTER` only, `action=1`)**; no `EFFECT` |
| 4 | `evict_folios` | 4 (`evict_folios` part) | `MUST_ZERO` (native eviction) | **Compiled entry kprobe only**; canonical native vs. debugfs separation in `M1-probes-v1.0.md` retained (**pending pre-acceptance verification**) |
| 5 | `try_to_inc_max_seq` | 5 | `MUST_ZERO` (matching aging/debugfs) | **Compiled entry kprobe only**; canonical `ENTER` vs. sequence `EFFECT` requirement in `M1-probes-v1.0.md` retained (**pending pre-acceptance verification**) |
| 6 | `lru_gen_look_around` | Unnumbered ("Additional inventoried") | `MUST_ZERO` (matching rmap fixture) | **Compiled entry kprobe only**; canonical `ENTER` vs. accessed-bit/gen `EFFECT` requirement in `M1-probes-v1.0.md` retained (**pending pre-acceptance verification**) |
| 7 | `lru_gen_eviction` | 4 (`lru_gen_eviction` shadow part) | `MUST_ZERO` (native shadow creation) | **Active `native_semantic` payload: `ENTER` (`action=1`) and `EFFECT` (`action=2`), counted separately** |
| 8 | `lru_gen_refault` | 8 | `MUST_ZERO` (swap/refault control) | **Active `native_semantic` payload: `ENTER` (`action=1`) and `EFFECT` (`action=2`), counted separately** |
| 9 | `lru_gen_migrate_mm` | 6 (historical index, migrated) | `RETAIN_GUARD` / lifecycle | **Compiled entry kprobe only**; canonical post-guard lifecycle requirement in `M1-probes-v1.0.md` retained (**pending pre-acceptance verification**) |
| 10 | `mem_cgroup_css_offline` | 7 (historical index, migrated) | `RETAIN_GUARD` / lifecycle | **Compiled entry kprobe only**; canonical native-helper vs. common-teardown requirement in `M1-probes-v1.0.md` retained (**pending pre-acceptance verification**) |

## Semantic Emission and Identity Rules

1. **Audit-table numbering vs. active runtime emitters (`c4d37309524241d6712bfb1195f782e7bb362ad1`):**
   - Canonical IDs `1`–`10` enumerate audit-table entries in [M1-probes-v1.0.md](M1-probes-v1.0.md), not ten runtime `upager:native_semantic` emitters.
   - In pinned integrated image `c4d37309524241d6712bfb1195f782e7bb362ad1`, only IDs **`1`, `3`, `7`, and `8`** emit active `upager:native_semantic` payloads.
   - IDs **`2`, `4`, `5`, `6`, `9`, and `10`** are observed via compiled entry kprobes; specifically, **do not claim** that ID `2` (`lru_gen_shrink_lruvec`) has a connected post-guard runtime emitter. Canonical design requirements in [M1-probes-v1.0.md](M1-probes-v1.0.md) remain in force and are marked **pending pre-acceptance verification**.
2. **`ENTER` vs. `EFFECT` (`M1-ABI-v1.0.md`: `action=1` ENTER, `action=2` EFFECT):**
   - Active semantic payloads **`1` (`lru_gen_shrink_node`)** and **`3` (`lru_gen_age_node`)** are **`ENTER`-only** (`action=1`); do not expect or require `EFFECT` for IDs `1` or `3`.
   - Active semantic payloads **`7` (`lru_gen_eviction`)** and **`8` (`lru_gen_refault`)** emit **`ENTER` (`action=1`) and `EFFECT` (`action=2`)**, and **each action is counted separately**.
3. **Tracefs event ID vs. QEMU semantic payload ID:**
   - The **tracefs event ID** received when opening or inspecting tracefs (assigned per built kernel/boot for `upager:native_semantic` and read from tracefs `id`/`format`) is **distinct from** the `upager:native_semantic` payload field **`native_semantic_id` (`u16`)**, where `1`–`10` is the canonical reserved namespace rather than ten runtime emitters: in pinned `c4d37309`, only `{1,3,7,8}` write `upager:native_semantic` payloads at runtime while the other six (`{2,4,5,6,9,10}`) are observed via entry kprobes; never equate or cross-map tracefs event IDs with payload `native_semantic_id`.
4. **Native kprobes are not semantic payload emitters:**
   - Native entry kprobes attached to compiled kernel symbols (`2`, `4`, `5`, `6`, `9`, `10`) are independent entry-observation probes and **must not** be treated as, counted as, or substituted for `upager:native_semantic` payload emissions (`native_semantic_id` / `action`).

Status: **M0 NOT CLOSED**; offline crosswalk refinement only (no runtime PASS claimed; M2 not entered).
