# M1 Verifier 證據交付審查清單（非新門檻）— M0 3/4 NOT CLOSED

本文件僅為 M1 證據交付之**審查清單**，**不是新門檻**，不新增或修改任何既定 ABI、程序、佔比或預算標準（既有規範仍以 [M1-ABI-v1.0.md](M1-ABI-v1.0.md)、[M1-probes-v1.0.md](M1-probes-v1.0.md) 與 [M1-probe-crosswalk-v1.0.md](M1-probe-crosswalk-v1.0.md) 為準）。目前狀態為 **M0 3/4 NOT CLOSED，不進 M2**；所有未執行的 guest 實機測試一律標為待補／待做，**不得把離線測試、診斷工具結果或無負載演練宣稱為正式實機通過**。

## 證據包與 32-link 三層區分審查表

| 證據項目 | 性質與不可混同邊界 | 應交付審查欄位（僅填摘要，不貼 raw log） | 目前缺件／狀態 |
|---|---|---|---|
| **Pack 1：原版九檔離線建置與測試** | 離線編譯與離線單測（`make` / `test` 離線 `12/12`）；**不等於** guest 實機驗收 | 原版九檔清單與雜湊（未改動確認）、`make` 建置狀態、離線 `test` `12/12` 摘要與對應 commit | 僅作離線交付欄位；尚缺同 commit 實機映像與 guest 端證據（**非實機 PASS**） |
| **Pack 2：`audit` 與 `20 links` canary 負對照** | 靜態／符號稽核與負對照健康檢查；`UNOBSERVABLE` **不可當成零** | 同 `c4d37309` 之 `audit` 摘要（ID `1`/`3`/`7`/`8` 為 `UNOBSERVABLE`）、`20-link` canary 負對照摘要、`/proc/cmdline`、正式 verifier 逐 link 與前後名冊 | 同 `c4d37309` **`audit`（`rc=2`）已留存**、**`20-link` 負對照（`rc=0`）已做**；目前缺件為 **`/proc/cmdline`** 與 **正式 verifier 逐 link／前後名冊** |
| **32-link（一）：診斷 ELF `32 links`** | 診斷工具於 **native fixture** 下之 32-link 驗證（**非無負載**）；**不可替代**正式 verifier 演練或正式負載驗收 | 診斷 ELF 雜湊、native fixture 摘要、`run_cnt==map_sum`、`list 0→14→14→0`、標註「診斷工具／非正式 verifier 驗收」 | **已有 native fixture 結果**（`run_cnt==map_sum`、`list 0→14→14→0`），但**不構成**正式 verifier 驗收證據 |
| **32-link（二）：正式 verifier `32 links` 無負載演練** | 正式 verifier 於無目標負載下的附掛、啟用與收尾演練；**非驗收**，不等於正式負載逐 link 證據 | 正式 verifier 雜湊、32 links 逐 CPU 附掛／啟用／清理摘要、`missed=0`、`rc=2`、標註「無負載演練／非驗收」 | **已做**（`missed=0`、`rc=2`、**非驗收**）；未涵蓋目標負載，不可宣稱負載 PASS |
| **32-link（三）：正式負載逐 link 證據** | 正式目標負載視窗下的逐 link 計數與取證；唯一可用於正式負載判讀的 32-link 層級 | 逐列欄位：`vCPU`、`probe`、BPF `prog_id`、`link_id`（**不可將 `PERF_EVENT_IOC_ID` 當 BPF `link_id`**）、`run_cnt`、`map_inv_sum`、`missed_checked`/`missed` 及清理確認 | **缺件／待補**（尚未取得正式負載逐 link 實機證據；**未通過**） |
| **Pack 3：兩項 fixture 預檢（非鎖定）** | 兩項 fixture 之觸發與規模預檢；**已完成預檢但未鎖定**，不構成開始實作或更改門檻 | 預檢摘要：`F1m` classic 六窗實際 userspace 各窗 `0/43`；`F4` 5 次中 `2` 純背景、`2` 污染、`1` 達上限未觸發；標註「已完成預檢／未鎖定」 | **已完成預檢、未鎖定**；鎖定與實機證據為交接待核項，由三方核准（非開始實作或更改門檻） |
| **Pack 4：Eq3 接收守恆取證** | 核對 [M1-ABI-v1.0.md](M1-ABI-v1.0.md) 既定 Eq3 接收守恆（非新公式）；**`stats` ABI 無 `pending` 欄，不得要求不存在的欄位**；**探索三種與正式五種分開** | 同一 phase 之 `S0`／`S1` **真實唯讀 `stats`**、**可信的端點結清證明**（等待回覆者退出＋排空）、**探索三種**與**正式五種**分類對帳分列 | **缺件／待補**（**CLI 未接**；尚缺同 phase `S0`/`S1` 真實唯讀 `stats` 與可信端點結清證明；**未通過**） |
| **Pack 5：`A1`/`B`/`A2` 正負對照** | 正式三段對照實機取證；須以前置交接待核項與正式負載逐 link 證據為前提 | 同映像指紋、三段各自新建負載紀錄、`A1`/`A2` 原生正對照命中、`B` 必驗零呼叫＋實際回收歸因分列、負對照結果 | **待做（尚未執行、未通過）** |

## 交付衛生與邊界提醒

1. **三層 `32 links` 嚴格分欄與 ID 不混用**：必須分開填報「診斷 ELF 32 links（具 native fixture）」、「正式 verifier 32 links 無負載演練」與「正式負載逐 link 證據」；正式逐列欄位中 `link_id` 指 BPF `link_id`，**禁止把 `PERF_EVENT_IOC_ID` 當成 BPF `link_id`**。
2. **禁止敏感與原始資料**：任何交付摘要皆**不可寫入** raw log、本機或研究機器私有路徑、持有者憑證、token 或個資。
3. **不變項聲明**：本清單不修改既有檔案、原版九檔、ABI、程式、門檻或 `main`；維持 **M0 3/4 NOT CLOSED**，**不進 M2**。
