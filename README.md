# 把 Linux 的選頁策略移到 userspace

**一句話：讓 userspace 決定「丟哪一頁」，讓 kernel 決定「這頁現在能不能丟」，並由 kernel 實際回收。**

## 為什麼這樣拆？

我們想試不同的選頁演算法，不想每換一種策略就改一次 kernel。第一版先讓 daemon 從候選頁中隨機選，驗證接線；之後才讓策略參考 PEBS／IBS 的記憶體取樣，優先保留常被存取的頁。這不是把整個 MGLRU 搬出去：頁表、folio、LRU、swap 和回收安全仍由 kernel 管。

第一階段只改 **QEMU guest 內，指定 cgroup 的匿名頁，以及管理者主動寫入 `memory.reclaim` 的路徑**。不改 host；`memory.max`、`memory.high`、配置記憶體觸發的直接回收以及背景 `kswapd` 不等 daemon。驗收中的「MGLRU 呼叫為零」也只指指定測試窗和必驗路徑，不是整顆 kernel 都不再用 MGLRU。

## 一次回收怎麼走？

```text
管理者寫 memory.reclaim
         ↓
kernel 找出合格候選頁，傳候選槽位與請求 ID
         ↓
userspace daemon 回傳要回收的槽位
         ↓
kernel 核對它仍屬於這筆交易、仍可回收
         ↓
kernel 隔離、回收或換出；測試程式讀回驗證內容
```

- **不讓 userspace 碰 folio。** 傳的是槽位和識別資料，不是 kernel 指標。daemon 回答的是排序決策，不代表已完成回收；最後要看實際回收的頁數。
- **不能拿舊答案回收新頁。** 設計用 `write_id` 區分整筆寫入、`req_id` 區分每次請求、`slot_epoch` 區分槽位世代。結帳與歷史登記在同一把端點鎖內；遲到、重複或世代不符的回覆只記帳，不再改動回收結果。
- **daemon 卡住時不拖住回收。** 等待 daemon 前要放開 LRU 鎖。目標是整筆寫入累計只等 **0.025 秒**，驗收上限 **0.030 秒**（含排程餘裕，guest 單調時鐘量測），不是每輪重給預算。daemon 缺席、逾時或回覆無效時由 kernel 接手，並分開記錄備援和正常 classic 掃描。舊原型不是這個整筆限時的實證。

## 現在做到哪裡？

| 部分 | 現況 |
|---|---|
| M0 基線 | **3／4，未結案**。已有基線指紋、等待預算規格與原型回歸；呼叫點清冊還要與 guest 的 A1 寬探結果逐項對帳。 |
| M1 選頁與觀測 | 原型已證明可以收 daemon 回覆、由 kernel 回收並讀回；不代表已通過 M1。離線 tracepoint ABI 已核對；探針表仍待實機確認。 |
| M1 實機證據 | 預檢看見 9 個 tracepoint、81 個非 common 欄位；18／18 是成功開啟 perf fd。**不等於** 32／32 BPF links 已附掛、更不等於開始收數。這個 commit 的事件宣告尚未接齊正式發送點。 |
| Gemini 驗收程式 | 四檔仍是草案，草案自查只列 74 欄。尚未逐欄對齊真實 ABI，也未完成編譯及 guest 測試。 |
| M2–M4 | 尚未進入正式驗收。依序驗失效與歸因、PEBS／IBS 策略、效能與回收品質。 |

## 怎麼知道有替換成功，而不是沒有測到？

1. **A1 和 A2 都用原生路徑**，B 才切換成 userspace，三段重建同等匿名頁負載。必要探針要在原生對照有命中；B 中只在確認探針健康、實際有回收的前提下判零。
2. **B 不能只看零。** 要有有效回覆，也要有實際由 userspace 選中而回收的頁；佔比低於 **1%** 不宣稱 userspace 主導。正常 classic 掃描另計，不能跟備援混算。另用小測試驗證單頁原型確實會回收選中的頁。
3. **按 CPU 查探針。** 兩個 vCPU 各驗證 9 個 tracepoint、6 個原生入口和 1 個 canary，共 32 個 links。計數與取證分開；安裝失敗、正對照沒命中或必要路徑不可觀測時，不能把零當通過。必驗探針 ID 1、7、8 目前尚未解列，相關測試最多只能判 `INCONCLUSIVE`。
4. **另外測不該等待的路徑。** `memory.max` 壓力和 `kswapd` 用獨立測試窗，確認真的有壓力或掃描，但等待 daemon 的時間為 0。另用 daemon 停住、無 daemon、無效回覆與讀回比對驗證備援。

## 下一步

- **M1**：依 pinned header 和同一映像的 tracefs `format` 校準 C loader，跑離線自測，再做逐 CPU 附掛和 A1 寬探。接齊實際事件發送點後，從同一 commit 重建，重驗映像指紋、schema、探針及 A1/B/A2。
- **M2**：驗證整筆等待預算、失效回覆與計數守恆；核對請求及實際回收能否歸到同一筆寫入。
- **M3**：先用可重播樣本比較隨機與冷頁選擇，報候選數與候選集中熱頁比例。Guest PEBS 曾回 `ENXIO`；host Intel 取樣後重播不是 guest 即時取樣。IBS 仍需另在 AMD 驗證。
- **M4**：跑之前固定負載、指標與門檻；比較回收寫入時間、吞吐、CPU 成本和換出後讀回／refault，不看結果後改門檻。

## 原始碼基準

基準為 Ubuntu Linux `7.0.0-44.44`；本文件描述 [原型 commit `6519f41b`](https://github.com/shiwulo/user-space-page-replacement/tree/6519f41b0a14c1dff427b8627b76b6a53dd492a9) 與後續驗收設計，不把待實作設計算成原型現有功能。

- [Tracepoint 宣告](https://github.com/shiwulo/user-space-page-replacement/blob/6519f41b0a14c1dff427b8627b76b6a53dd492a9/include/trace/events/upager.h)
- [原型請求與回覆](https://github.com/shiwulo/user-space-page-replacement/blob/6519f41b0a14c1dff427b8627b76b6a53dd492a9/mm/upager_lab.inc)
- [回收分支](https://github.com/shiwulo/user-space-page-replacement/blob/6519f41b0a14c1dff427b8627b76b6a53dd492a9/mm/vmscan.c)
- [M1 schema 的證據邊界](experiments/mglru-userspace/review/M1-schema-provenance.md)
