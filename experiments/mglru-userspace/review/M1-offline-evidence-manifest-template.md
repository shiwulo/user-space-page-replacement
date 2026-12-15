# M1 離線證據交付空白範本（非新門檻）— M0 3/4 NOT CLOSED

本文件僅為離線審查用的**空白交付範本**，**不是新門檻**，不新增或修改任何程式、ABI、程序、佔比或門檻（既有規範以 [M1-ABI-v1.0.md](M1-ABI-v1.0.md)、[M1-probes-v1.0.md](M1-probes-v1.0.md)、[M1-probe-crosswalk-v1.0.md](M1-probe-crosswalk-v1.0.md) 與 [M1-verifier-evidence-checklist.md](M1-verifier-evidence-checklist.md) 為準）。狀態：**M0 3/4 NOT CLOSED，不進 M2**。

> **填寫衛生規則**：本範本僅定義欄位與空白佔位範例（`<TBD>`）。實填交付物**禁止包含**真實 raw log、機器私有路徑、主機名稱、憑證、token 或任何個資；所有原始證據僅填去識別化的交付件識別碼與 SHA-256。

## 共用建置與批次標頭（空白範例）

| 欄位 | 空白填寫範例 | 說明 |
|---|---|---|
| `manifest_id` | `<TBD>` | 本次離線交付批次識別碼 |
| `commit_sha` | `<40-hex-sha>` | 對應建置 commit |
| `image_sha256` | `<64-hex-sha256>` | 同次映像雜湊 |
| `vmlinux_sha256` | `<64-hex-sha256>` | 同次 `vmlinux` 雜湊 |
| `phase_label` | `<TBD>` | 本次交付所屬 phase 標籤 |
| `overall_status` | `<DRAFT \| INCOMPLETE \| READY_FOR_REVIEW>` | 不得自填 `PASS` |

---

## Pack C｜診斷交付（與正式 verifier 嚴格分開）

> 僅記錄診斷工具輸出摘要；**不可與正式 verifier 演練或正式負載驗收混欄或互代**。

| 欄位 | 空白填寫範例 | 說明 |
|---|---|---|
| `diag_elf_sha256` | `<64-hex-sha256>` | 診斷 ELF 雜湊 |
| `fixture_name` | `<TBD>` | 所用診斷 fixture 名稱（註明是否具負載） |
| `links_attached` | `<int>` | 診斷附掛數摘要 |
| `run_cnt_vs_map_sum` | `<run_cnt=TBD, map_sum=TBD, equal=TBD>` | 計數一致摘要 |
| `kprobes_list_seq` | `<pre->mid->mid->post>` | 診斷前後數量變化摘要 |
| `non_acceptance_mark` | `DIAGNOSTIC_ONLY_NOT_VERIFIER_ACCEPTANCE` | 固定聲明欄 |

---

## Pack#2｜同次 `/proc/cmdline` 與缺件標記規則

> **缺件規則**：若**同次執行**未採集 `/proc/cmdline`，**必須**明確標記為缺件，**禁止**以他次開機或他次執行之 `/proc/cmdline` 補貼充數。

| 欄位 | 有採集（空白範例） | 同次未採集（強制缺件標記範例） |
|---|---|---|
| `same_run_captured` | `true` | `false` |
| `missing_code` | `NONE` | `MISSING: NOT_CAPTURED_IN_SAME_RUN` |
| `cross_run_substitution` | `N/A` | `PROHIBITED` |
| `proc_cmdline_sha256` | `<64-hex-sha256>` | `<MISSING>` |
| `proc_cmdline_redacted_ref` | `<artifact-id>` | `<MISSING>` |
| `related_pack2_note` | `<audit / 20-link 摘要參照>` | `<標註缺 /proc/cmdline，維持待補>` |

---

## Pack#3｜正式 verifier `kprobes/list` 三階段原文與 SHA 欄位

> 必須同時填報**附掛前**、**已附掛**、**解除後**三階段之原文交付件參照與 SHA-256（**不填本機私有路徑、不貼 raw log**）。

| 階段 | `stage_id` | `kprobes_list_raw_ref`（原文交付件 ID） | `kprobes_list_sha256` | `entry_count` | `cleanup_check` |
|---|---|---|---|---|---|
| 附掛前 | `pre_attach` | `<artifact-id-pre>` | `<64-hex-sha256>` | `<int>` | `N/A` |
| 已附掛 | `attached` | `<artifact-id-attached>` | `<64-hex-sha256>` | `<int>` | `N/A` |
| 解除後 | `post_detach` | `<artifact-id-post>` | `<64-hex-sha256>` | `<int>` | `<MATCHES_PRE_ATTACH \| DIFF_FOUND \| MISSING>` |

---

## Pack#4｜`32 links`、Eq3 `S0`/`S1` 與逐筆 Record 對帳

### 4.1 `32 links` 逐列清冊（空白範例）

> `link_id` 指 **BPF `link_id`**，不可填入 `PERF_EVENT_IOC_ID`；正式交付時展開至全部 32 列。

| `vCPU` | `probe` | `BPF prog_id` | `BPF link_id` | `run_cnt` | `map_inv_sum` | `missed_checked` | `missed` | `cleanup` |
|---|---|---|---|---|---|---|---|---|
| `<0>` | `<probe_name>` | `<u32>` | `<u32>` | `<u64>` | `<u64>` | `<true \| false>` | `<u64>` | `<DETACHED \| FAILED>` |
| `<...>` | `<...>` | `<...>` | `<...>` | `<...>` | `<...>` | `<...>` | `<...>` | `<...>` |

### 4.2 Eq3 同一 phase `S0`/`S1` 對帳（空白範例）

> **`stats` ABI 無 `pending` 欄，本表不設不存在的 `pending` 欄。**`S0` 與 `S1` 必須來自同一 `phase_id` 之真實唯讀 `stats`，另附可信端點結清證明；**探索三種**與**正式五種**分類分開填報。

| 欄位 | `S0`（phase 起點） | `S1`（phase 終點） | `Delta (S1 - S0)` / 備註 |
|---|---|---|---|
| `phase_id` | `<same-phase-id>` | `<same-phase-id>` | 須完全一致 |
| `stats_source` | `<readonly-stats-ref-s0>` | `<readonly-stats-ref-s1>` | 真實唯讀 `stats` 參照與 SHA |
| `stats_sha256` | `<64-hex-sha256>` | `<64-hex-sha256>` | 原文雜湊（不含私密路徑） |
| `offers / honored / fallback / invalid / reclaimed` | `<u64/...>` | `<u64/...>` | 依實際唯讀 `stats` 欄位填寫 |
| `waiter_exited` | `N/A` | `<true \| false \| MISSING>` | 等待回覆者已退出證明 |
| `channel_drained` | `N/A` | `<true \| false \| MISSING>` | 通道排空確認 |
| `endpoint_settlement_proof_ref` | `N/A` | `<artifact-id \| MISSING>` | 可信端點結清證明參照 |
| `classification_mode` | `N/A` | `<EXPLORATORY_3 \| FORMAL_5>` | 探索三種與正式五種分欄對帳，不混算 |
| `exploratory_3_breakdown` | `N/A` | `<class1=TBD, class2=TBD, class3=TBD>` | 探索三種口徑（若非此口徑填 `N/A`） |
| `formal_5_breakdown` | `N/A` | `<LATE=TBD, DUPLICATE=TBD, WRONG_EPOCH=TBD, WRONG_REQ_ID=TBD, MALFORMED=TBD>` | 正式五種口徑（對應 `M1-ABI-v1.0.md` `drop_reason[1..5]`） |
| `eq3_reconciliation_status` | `N/A` | `<BALANCED \| UNBALANCED \| CLI_NOT_WIRED \| MISSING>` | 誠實填報缺件或 CLI 未接狀態 |

### 4.3 逐筆 Record 對帳表（空白範例）

> 每筆 record 須對應唯一 `write_id`／`req_id`／`epoch`（`slot_epoch`），並將輸入、預期分類、實測與去識別化原始證據參照分欄列出。

| `write_id` | `req_id` | `epoch` | `輸入（input）` | `預期分類（expected_class）` | `實測（observed_result）` | `原始證據（raw_evidence_ref / sha256）` |
|---|---|---|---|---|---|---|
| `<u64>` | `<u64>` | `<u64>` | `<payload/case 摘要>` | `<expected terminal / drop_reason>` | `<observed terminal / drop_reason / errno>` | `<artifact-id#line-or-rec / 64-hex-sha256>` |
| `<...>` | `<...>` | `<...>` | `<...>` | `<...>` | `<...>` | `<...>` |

---

## 不變項聲明

- 本範本為離線審查輔助表，**不構成新驗收門檻**，亦不修改任何程式、ABI、九檔、既有審查文件或 `main`。
- 維持 **M0 3/4 NOT CLOSED**，**不進 M2**；未執行的 guest 實機測試一律維持空白或 `<MISSING>`，不得宣稱通過。
