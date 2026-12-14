# M1 跨視角文件稽核與核心程式碼深度調研（2026-12-14，待 Codex 核准）

> **文件性質與邊界**：純文件稽核與程式碼唯讀調研報告，供 **Codex 最終審查與核准**後決定是否併入或納入後續修訂。本文件不修改 `main`、核心／使用者空間程式、ABI、既定門檻或既有審查文件，不執行 guest 實驗，不宣稱任何實機 PASS。狀態：**M0 3/4 NOT CLOSED；M1 未驗收；不進 M2**。
>
> **稽核基線**：`review/m1-probe-crosswalk` @ `a8fc3a0bc843eb9f451c466c920c165393ececd6`（含 [STATUS-2026-12-14.md](STATUS-2026-12-14.md)）；核心原始碼 `main` @ `b347d88df5a9aaa7a6868db16cecdd3dece2fea5` / `1407fd20e63955f2522eec738d042a4a1c68ac86`（Ubuntu Linux `7.0.0-44.44`）。不含任何 raw log、機器私有路徑、憑證或個資。

---

## 一、對應 [STATUS-2026-12-14.md](STATUS-2026-12-14.md) 兩項阻礙與 F1m 之實碼佐證

1. **F1m「userspace 立即回收 0/43、6 頁最後由傳統路徑收走」之核心實碼機理線索**：
   - `up_classic_reclaim()`（`mm/upager_lab.inc:166`）→ `shrink_inactive_list()`（`mm/vmscan.c:2069`）→ `shrink_folio_list(&folio_list, pgdat, sc, &stat, false, ...)` 固定傳入 `ignore_references = false`。
   - 於 `shrink_folio_list()`（`mm/vmscan.c:1257-1269`）內，每頁皆執行 `folio_check_references()`（`mm/vmscan.c:884-952`）→ `folio_referenced_one()`（`mm/rmap.c:975-987`）。
   - 若被選中的匿名頁硬體 PTE `Accessed=1`：
     - **第一次**：清除 PTE `Accessed`、設 `PG_referenced`（`mm/vmscan.c:933`）、回傳 **`FOLIOREF_KEEP`**（`:944`）→ `reclaimed = 0`，經 `move_folios_to_lru()`（`:2073`）放回 `LRU_INACTIVE_ANON`；因隔離成功，`up_classic_reclaim()` 仍計 `up_honored++`（`mm/upager_lab.inc:171`），接著 `shrink_lruvec()` 落入後續傳統 `shrink_list()` 迴圈（`mm/vmscan.c:5853-5866`），此時該頁 `Accessed` 已被清掉，因而由傳統路徑換出。
     - **第二次（若仍被存取）**：回傳 **`FOLIOREF_ACTIVATE`**（`mm/vmscan.c:936`）→ 升入 `LRU_ACTIVE_ANON`，對僅掃描 `LRU_INACTIVE_ANON` 的 `up_classic_reclaim()`（`mm/upager_lab.inc:144`）永久不可見。
   - **建議供 Codex 核對**：檢視 F1m 追蹤到的 6 頁是否即因首次選中遭 `FOLIOREF_KEEP` 退回，隨後在同一或下一輪傳統掃描被收走。

2. **ID 1（`lru_gen_shrink_node`）非 root F1 無法命中之實碼佐證**：
   - `mm/vmscan.c:6090` 明確判斷 `if (lru_gen_enabled() && root_reclaim(sc))` → `:6092 lru_gen_shrink_node(pgdat, sc)`。
   - 非 root leaf cgroup 寫入 `memory.reclaim` 時 `root_reclaim(sc) == false`，數學上不可能進入 ID 1 的 root 分支，與 [STATUS-2026-12-14.md](STATUS-2026-12-14.md) 及 [M1-probes-v1.0.md](M1-probes-v1.0.md) 判斷完全一致。

3. **正常 B `ESTALE` 與現有原型端點狀態機檢視**：
   - 原型 `mm/upager_lab.inc:51-60` 中 `up_reply_write()` 對遲到、重複、請求 ID 不符或 `up_pending == false` 一律回傳 `-ESTALE`，且無鎖內 deadline 檢查（`wait_event_timeout()` 逾時後至重取 `up_lock` 之間仍可能寫入 `up_reply`）；`sscanf`（`:51`）亦未拒尾端雜訊，且 `slot >= up_nr`（`:56-57`）未結清 `up_pending`。核對 `ESTALE` 分支時須搭配 `victim_reply_drop` 明確區分 5 類拒絕原因與同 guest 單調時鐘截止時間。

---

## 二、五項交叉稽核摘要（P0 / P1 / P2）

### 已確認完全一致
- **ABI 與標頭 100% 吻合**：[M1-ABI-v1.0.md](M1-ABI-v1.0.md) 與 `include/trace/events/upager.h` 之 **9 事件、81/81 非 common 欄位**（4 個 `s32` + 77 個 unsigned）在名稱、順序、寬度與正負號完全一致；`enum lru_list`（`0..4`）與 `include/linux/mmzone.h:314-325` 一致。
- **1–10 探針 ID 與歷史遷移一致**：[M1-probes-v1.0.md](M1-probes-v1.0.md)、[M1-probe-crosswalk-v1.0.md](M1-probe-crosswalk-v1.0.md)、[M0-v1.1-static-supplement.md](M0-v1.1-static-supplement.md) 對齊無誤（歷史 6/7 → 正式 9/10；正式 6=`look_around`、7=`eviction`、8=`refault`）。
- **Classic Mode B 隔離嚴密**：`up_classic_scope()`（`mm/upager_lab.inc:122-128`）對 `memory.max`、`memory.high`、direct reclaim、`kswapd`、NUMA node reclaim、root reclaim 與 debugfs 全數隔離。

### 待 Codex 審核之發現清單

| 嚴重度 | 類別 | 發現摘要與精確位置 | 建議處置（待 Codex 核准） |
|---|---|---|---|
| **P0-1** | 跨文件漂移 | [M1-verifier-evidence-checklist.md](M1-verifier-evidence-checklist.md)（L12–13）與 [M1-offline-evidence-manifest-template.md](M1-offline-evidence-manifest-template.md)（L64–71）落後並衝突於 [M1-gemini-review-action-checklist.md](M1-gemini-review-action-checklist.md)（L22 `C-2`）與 [STATUS-2026-12-14.md](STATUS-2026-12-14.md)：範本 4.1 僅允許 `missed_checked=<true\|false>` 與 `missed=<u64>`（無 `N/A`），亦缺 14 kprobe（`llen`、`BPF_PERF_EVENT_KPROBE`、空 `kprobe_profile` 非證據）vs 18 tracepoint（`missed=N/A`、non-legacy link、post-detach `ENOENT`、quiescent `run_cnt==map_inv_sum`、`rb_drops==0`、`abi_mismatch==0`、`unknown_enum==0`）分流 | 經核准後將 4.1 表拆為 14 kprobe 與 18 tracepoint 兩區塊，並同步更新 checklist L12–13 |
| **P0-2** | 跨文件撞號 | 三份文件 Pack 編號撞號：`Pack 3`（checklist L14 = `F1m`/`F4`）撞 `Pack#3`（template L50 = `kprobes/list`）；`Pack 4`（checklist L15 = 僅 Eq3）撞 `Pack#4`（template L62 與 `STATUS-2026-12-14.md` = 32 links + Eq3 + record）；checklist L11 未標 `Pack C`；且 checklist L14–15 之 `F4`（2/5 vs `STATUS-2026-12-14.md` 最新 3/5）與 `Eq3` 故障注入 6=1+5 尚待對齊 | 經核准後建立單一 Pack 編號對照，對齊 `STATUS-2026-12-14.md` |
| **P1-1** | 端點結清主體 | checklist L15 與 template L83 寫 `waiter_exited`（等待回覆者退出），但 `M1-gemini-review-action-checklist.md:27`（`E-2`）要求的是 **producer join and drain**（回覆產生端退出＋排空）；template 4.2/4.3 亦缺 `E-3` 逐 bucket 對帳與 `E-4` 必測負對照列 | 經核准後將 `waiter_exited` 明確改為 `producer_joined`（受控回覆產生程序結束）＋ `channel_drained`，並補 4.2/4.3 對應欄 |
| **P1-2** | Non-CO-RE Padding | `include/trace/events/upager.h:115-360` 9 事件含 94 B struct padding（每事件 offset `11..15` 皆有 5 B 空洞，`reclaim_write_end` 含 17 B 空洞）；`BPF_PROG_TYPE_TRACEPOINT` 禁 runtime 動態 `PTR_TO_CTX` offset | Loader 須以自然對齊 struct（含 `u8 __common[8]`）或 frozen `.rodata` offset 常數，啟動前逐一對照 tracefs `format` 81 欄 fail-closed 校準，嚴禁 `packed` 或比較 padding |
| **P1-3** | Eq1 / Eq3 與 Enum | (1) `Eq1` 未定義單輪 timeout 後重入 hook 的歸桶規則（繞過不計 `hook_entries` 或歸 `skip_budget`）；(2) `Eq3` LHS `received` 須靠外部唯讀 `stats`/daemon 計數並在端點全域（含 `write_id=0`）收斂；(3) `ctx_class`（`2..7`）與 `non_admin_bypass.reason`（`1..6`）存在 off-by-one；(4) `upager.h` 缺共用 enum 常數且 9 事件 `TP_printk` 未印出 54 個事件欄位 | 請 Codex 確認 `Eq1` 重入歸類；核心重建前建議補共用 enum helper 與完整 `TP_printk`（不影響二進位 ABI） |
| **P1-4** | 核心原型鎖定與競態 | (1) MGLRU `up_choose()` 於 `blk_plug` 內呼叫 `up_ask()`（`mm/vmscan.c:5057,:5613`，違反 `mm/upager_lab.inc:99`）；(2) `up_classic_reclaim()` 持 `up_call` 跨整個 `shrink_inactive_list()` / swap I/O（`mm/upager_lab.inc:138-176`）；(3) `up_detach()` 未持 `up_lock`（`:20-25`）；(4) `up_classic_eligible()` 查全域 `!lru_gen_enabled()` 而非 per-lruvec `!lv->lrugen.enabled`（`mm/vmscan.c:1982`）；(5) Mode A `up_choose()` 與 debugfs `lru_gen -`（`mm/vmscan.c:5562,:5599`）在 `comm=="upager-test"` 下有重疊 | 供 Codex 核對隔離整合分支並於乾淨 M1 commit 一併收斂 |
| **P1-5** | 行號偏移與漏列邊 | `mm/vmscan.c:76` 新增 `#include <trace/events/upager.h>`，使 `vmscan.c` L76 後所有文件行號系統性偏 **`+1`**（`shrink_lruvec` 為 `:5806`，原 `:5803` 偏 `+3`；其餘 7 個 MM 檔 0 偏移）。M0 清冊漏列兩個實碼呼叫者：`mm/filemap.c:988`（ID 8 `workingset_refault`）與 `kernel/exit.c:470`（ID 9 `lru_gen_migrate_mm`） | M0 結案前對齊乾淨 commit 之行號與呼叫邊 |
| **P1-6** | `c4d37309` 指紋與階段標示 | `c4d37309524241d6712bfb1195f782e7bb362ad1` 為外部整合建置，公開 repo 尚無其 `commit/config/vmlinux/bzImage` 雜湊；`M1-gemini-review-action-checklist.md:19,35` 建議分標 `[Before Wiring]`（`L-1..L-3`, `E-1..E-4`）、`[Before Fixture Lock]`（`F1m`, `F4`）、`[Before Formal Acceptance]`（`C-1`, `C-2`） | 供 Codex／Muse 確認指紋補登時機與閘門階段標示 |
| **P2** | 次要細節 | `M1-probe-crosswalk-v1.0.md:31` 標題 `QEMU semantic payload ID` 實為 guest-kernel 發送；`reclaim_write_end.rounds:u32` 與 `submitted:u64` 寬度不對稱（比對 Eq2 須拓寬 `u64`）；`map_sum` vs `map_inv_sum` 欄名統一 | 併同後續文件修訂處理 |

---

## 三、ID 7 / ID 8 `ENTER` vs `EFFECT` 實碼控制流定錨

| Canonical ID | 實碼位置 | `ENTER` (`action=1`) | `EFFECT` (`action=2`) | 實碼衍生不變量 |
|---|---|---|---|---|
| **7 (`lru_gen_eviction`)** | `mm/workingset.c:381` → `:393-394` → `:232-258` | `:232`（post-`lru_gen_enabled()`） | `:255`（`lrugen->evicted`）＋ `:257`（`pack_shadow`） | 中間無條件早退，**嚴格滿足 `id7.ENTER == id7.EFFECT`**（可作 1:1 內部一致性檢查） |
| **8 (`lru_gen_refault`)** | `mm/workingset.c:534` → `:545-546` → `:283-324`（呼叫者 `mm/swap_state.c:523` 與 `mm/filemap.c:988`） | `:283`（post-`lru_gen_enabled()`） | 通過兩處早退（`:296-298` 跨 lruvec、`:302-303` `!recent`）後於 `:305-321` 更新 `lrugen->refaulted` / `WORKINGSET_ACTIVATE_BASE` / 恢復 `PG_workingset` 或 `LRU_REFS_MASK` | **嚴格滿足 `id8.ENTER >= id8.EFFECT`**；A1/A2 陽性對照須證 `EFFECT > 0`，B 須兩者皆 `0` |

*(另驗證：ID 9 `lru_gen_migrate_mm` 與 ID 10 `lru_gen_offline_memcg` 皆不受 `lru_gen_enabled()` 閘控，驗證了二者維持 `RETAIN_GUARD` 而非 `MUST_ZERO_IN_B` 之合理性。)*

---

## 四、待 Codex 審查與核准之行動選項

1. **是否核准本 PR 併入 `review/m1-probe-crosswalk`**（僅新增本稽核對帳報告，無既有檔案衝突）。
2. **是否授權下一筆小 PR 執行 P0-1／P0-2／P1-1 文件對齊**（同步 `M1-verifier-evidence-checklist.md` 與 `M1-offline-evidence-manifest-template.md` 至 `C-2`、`E-2..E-4` 與 [STATUS-2026-12-14.md](STATUS-2026-12-14.md)）。
3. **請 Codex 核對並回覆兩項技術決策**：
   - F1m 6 頁終態是否確由 `folio_check_references()` `FOLIOREF_KEEP` 造成；
   - `Eq1` 於首輪 timeout 停送後之重入歸桶規則（不計 `hook_entries` 或計 `skip_budget`）。
