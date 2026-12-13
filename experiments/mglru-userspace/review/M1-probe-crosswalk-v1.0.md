# M1 Probe ID Crosswalk (1–10) and ENTER/EFFECT Boundary — M0 NOT CLOSED

[M1-probes-v1.0.md](M1-probes-v1.0.md) is the canonical 1–10 `native_semantic_id` table. [M1-ABI-v1.0.md](M1-ABI-v1.0.md) is the current offline ABI freeze candidate ([M1-ABI-v1.md](M1-ABI-v1.md) is a superseded historical draft).

**Scope & provenance boundary:** Public `main` currently contains the nine `upager` tracepoint declarations (`include/trace/events/upager.h`) without connected runtime emitters (see [M1-schema-provenance.md](M1-schema-provenance.md)). This crosswalk documents the ID migration and the integrated-image semantic emission contract only; it does **not** claim that public `main` ships unreleased runtime emitter code or guest acceptance results. No gate, share threshold, or ABI value is changed here. M0 remains NOT CLOSED; M2 is not entered.

## 1–10 Canonical ID Crosswalk

| Canonical ID (`M1-probes-v1.0.md`) | Symbol | Historical `M0-v1.1-static-supplement.md` index | Policy summary | Integrated-image `native_semantic` `ENTER`/`EFFECT` note |
|---|---|---|---|---|
| 1 | `lru_gen_shrink_node` | 1 | `MUST_ZERO` (root/native); `NON_ADMIN_ONLY` (kswapd) | **`ENTER` only** (`action=1`); no `EFFECT` |
| 2 | `lru_gen_shrink_lruvec` | 2 | `MUST_ZERO` (leaf/admin) | Exact compiled symbol; entry kprobe plus post-guard body marker (see `M1-probes-v1.0.md`) |
| 3 | `lru_gen_age_node` | 3 | `NON_ADMIN_ONLY` (kswapd) | **`ENTER` only** (`action=1`); no `EFFECT` |
| 4 | `evict_folios` | 4 (`evict_folios` part) | `MUST_ZERO` (native eviction) | Exact compiled symbol; native vs. debugfs contexts separated |
| 5 | `try_to_inc_max_seq` | 5 | `MUST_ZERO` (matching aging/debugfs) | Exact compiled symbol; `ENTER` distinct from sequence `EFFECT` |
| 6 | `lru_gen_look_around` | Unnumbered ("Additional inventoried") | `MUST_ZERO` (matching rmap fixture) | Exact compiled symbol; `ENTER` distinct from accessed-bit/gen `EFFECT` |
| 7 | `lru_gen_eviction` | 4 (`lru_gen_eviction` shadow part) | `MUST_ZERO` (native shadow creation) | **Both `ENTER` (`action=1`) and `EFFECT` (`action=2`)** |
| 8 | `lru_gen_refault` | 8 | `MUST_ZERO` (swap/refault control) | **Both `ENTER` (`action=1`) and `EFFECT` (`action=2`)** |
| 9 | `lru_gen_migrate_mm` | 6 (historical index, migrated) | `RETAIN_GUARD` / lifecycle | Exact compiled symbol; post-guard lifecycle mutation |
| 10 | `mem_cgroup_css_offline` | 7 (historical index, migrated) | `RETAIN_GUARD` / lifecycle | Exact compiled symbol; native helper distinct from common teardown |

## Semantic Emission and Identity Rules

1. **`ENTER` vs. `EFFECT` (`M1-ABI-v1.0.md`: `action=1` ENTER, `action=2` EFFECT):**
   - In the integrated image, inline semantic targets **`1` (`lru_gen_shrink_node`)** and **`3` (`lru_gen_age_node`)** emit **`ENTER` only** (`action=1`); do not expect or require `EFFECT` for IDs `1` or `3`.
   - Inline semantic targets **`7` (`lru_gen_eviction`)** and **`8` (`lru_gen_refault`)** emit **both `ENTER` (`action=1`) and `EFFECT` (`action=2`)**.
2. **Tracefs event ID vs. QEMU semantic payload ID:**
   - The **tracefs event ID** received when opening or inspecting tracefs (assigned per built kernel/boot for `upager:native_semantic` and read from tracefs `id`/`format`) is **distinct from** the **`native_semantic_id` (`u16`, values `1`–`10`)** carried in the `upager:native_semantic` event payload inside QEMU. Never equate or cross-map tracefs event IDs with semantic payload IDs `1`–`10`.
3. **Native kprobes are not semantic payload emitters:**
   - Native entry kprobes attached to compiled kernel symbols (e.g., `lru_gen_shrink_lruvec`, `evict_folios`) are independent entry-observation probes and **must not** be treated as, counted as, or substituted for `upager:native_semantic` payload emissions (`native_semantic_id` / `action`).
