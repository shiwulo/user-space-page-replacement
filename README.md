# 把 Linux 的選頁策略移到 userspace

**一句話：讓 userspace 決定「丟哪一頁」，讓 kernel 決定「這頁現在能不能丟」，並由 kernel 實際回收。**

## 為什麼這樣拆？

我們想試不同的選頁演算法，不想每換一種策略就改一次 kernel。第一版先讓 daemon 從候選頁中隨機選，驗證接線；之後才讓策略參考 PEBS／IBS 的記憶體取樣，優先保留常被存取的頁。這不是把整個 MGLRU 搬出去：頁表、folio、LRU、swap 和回收安全仍由 kernel 管。

第一階段只改 **QEMU guest 內，指定 cgroup 的匿名頁，以及管理者主動寫入 `memory.reclaim` 的路徑**。不改 host；`memory.max`、`memory.high`、配置記憶體觸發的直接回收以及背景 `kswapd` 不等 daemon。驗收中的「MGLRU 呼叫為零」也只指指定測試窗和必驗路徑，不是整顆 kernel 都不再用 MGLRU。

## 核心設計：先公布候選頁，平時排序，需要時取清單

不是等 `memory.reclaim` 發生才開始找頁或讀計數器。**kernel 預先告知哪些頁可以列入候選；daemon 在背景持續收 PEBS／IBS 樣本，維護一份冷頁順位。**

```mermaid
sequenceDiagram
    participant K as Kernel
    participant D as Userspace daemon
    participant P as PEBS / IBS
    K->>D: 啟動時送完整候選清冊與版本
    loop 定期更新
        K-->>D: 有變動才送新增、撤銷與狀態差異
        P-->>D: 背景收集記憶體存取樣本
        D->>D: 更新候選頁的冷熱排序
    end
    Note over K,D: 若版本接不上，重新取得完整快照
    K->>D: 要回收最多 N 頁
    D-->>K: 回傳已排好的候選清單（冷頁優先）
```

### 選到過期頁時會怎樣？

```mermaid
flowchart TD
    A["Kernel 收到 daemon 的候選清單"] --> B["取下一個候選頁"]
    B --> C{"Kernel 查 folio：<br/>這頁現在仍可安全回收？"}
    C -->|是| D["隔離並嘗試回收<br/>成功才計入實際回收數"]
    C -->|否| E["不換出這頁<br/>記下候選 ID 與跳過原因"]
    D --> F{"還需要頁面<br/>且清單尚未用完？"}
    E --> F
    F -->|是| B
    F -->|否| G["仍有缺額時走 kernel 原定備援"]
    G --> H["回報 daemon：跳過原因與實際回收數<br/>管理工具可顯示給使用者"]
```

1. **先給完整候選集合，之後定期送差異。** 候選資格不是回收保證，也不會為了維持清冊把頁永久釘住。
2. **取樣和請求分開。** daemon 在背景用取樣的位址及行程身分對到候選頁，持續調整冷熱分數，發布一份可直接讀取的排名。沒有樣本只代表沒觀測到，不直接當成冷頁；無法可靠對到候選頁的樣本不計入。第一版可以先用隨機順位驗證接線，再接取樣。
3. **請求時回一批，不重新掃描。** daemon 從最近發布的順位回傳最多指定數量的候選頁；沒有足夠候選可以回較短的清單。kernel 不必等 daemon 重新排序，也不把回傳數量當成成功回收數。
4. **kernel 最後把關。** 每個候選以不透明識別碼和世代標記，而不是 folio 指標。回收前重新確認它仍屬於指定 cgroup、仍可回收、識別碼也未被重用。已失效的項目跳過；daemon 沒回、沒有可用清單或等待用盡時，由 kernel 的備援路徑接手。

### kernel 怎麼更新候選清冊？

- **第一次：送完整快照。** kernel 在 daemon 建立連線時，送出指定 cgroup 的候選頁、識別碼、世代與快照版本。daemon 建立本地副本，再用 PEBS／IBS 資料更新順位。
- **之後：定期批次送差異。** 兩次更新之間，kernel 合併同一頁的變動；到更新時間，只送新增、撤銷和狀態改變，不重傳整份清冊。沒有變動就不送頁面清單。更新間隔先做成可調參數，不在這裡先定死。
- **漏一批就重同步。** 差異帶起始與結束版本。daemon 只把差異套到相符的版本，整批套完才發布新排序；版本接不上、佇列溢出或 daemon 重啟，就重取完整快照。撤銷後若識別碼重用，要換世代。
- **不為了等更新卡住回收。** kernel 查詢時，daemon 用最近完整套用的版本回覆。差異送得晚，只會讓 daemon 推薦過期候選，不應造成誤換出。kernel 在隔離的當下以現行狀態逐頁重驗；沒通過就不換出該頁，繼續試清單上的下一頁。若沒有可用結果，走原定備援。

### 哪些頁可以交給 daemon？

「kernel space 沒有在使用」在這裡指的是：**這頁是目標 cgroup 的匿名頁，而且目前沒有阻礙安全回收的 kernel 狀態**。不是看它有沒有 kernel 虛擬位址，也不是要求 folio 的引用計數為零。頁仍映射在 userspace，不代表它不能換出；必要時由 kernel 的回收路徑解除映射，再按規則換出。

kernel 查 `folio` 與回收狀態，先排除不符合回收範圍、不可驅逐、正在寫回或疑似被 DMA pin 住的頁。現在的 classic 原型還限定 inactive LRU 上的單頁匿名 folio，並核對 memcg、NUMA node 與 zone；這是原型篩選條件，不表示其他頁永遠不能回收。第一次公布只代表「當時符合候選條件」；真正隔離前仍由 kernel 重驗。daemon 只對候選 ID 排序，不讀 `folio`，也不判斷 kernel 引用是否可安全釋放。

**現況：** 上圖是要做的設計。現有 guest 原型是回收時提出候選、daemon 回覆選擇；尚未驗證「初始清冊＋增量更新＋背景取樣排序＋批次回傳」。

- **不讓 userspace 碰 folio。** 傳的是候選識別碼與世代，不是 kernel 指標。daemon 回答的是排序決策，不代表已完成回收；最後要看實際回收的頁數。
- **不能拿舊答案回收新頁。** 設計用 `write_id` 區分整筆寫入、`req_id` 區分每次請求、`slot_epoch` 區分槽位世代。結帳與歷史登記在同一把端點鎖內；遲到、重複或世代不符的回覆只記帳，不再改動回收結果。
- **daemon 卡住時不拖住回收。** 等待 daemon 前要放開 LRU 鎖。目標是整筆寫入累計只等 **0.025 秒**，驗收上限 **0.030 秒**（含排程餘裕，guest 單調時鐘量測），不是每輪重給預算。daemon 缺席、逾時或回覆無效時由 kernel 接手，並分開記錄備援和正常 classic 掃描。舊原型不是這個整筆限時的實證。

## 現在做到哪裡？

| 部分 | 現況 |
|---|---|
| M0 基線 | **3／4，未結案**。已有基線指紋、等待預算規格與原型回歸；呼叫點清冊還要與 guest 的 A1 寬探結果逐項對帳。 |
| M1 選頁與觀測 | 原型已證明可以收 daemon 回覆、由 kernel 回收並讀回；預先公布候選和背景排名仍待實作，不代表已通過 M1。離線 tracepoint ABI 已核對；探針表仍待實機確認。 |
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
- **M2**：驗證候選撤銷及世代更新，再測整筆等待預算、失效回覆與守恆；核對批次請求及實際回收是否可歸到同一筆寫入。
- **M3**：將背景取樣接到候選排名，再用可重播樣本比較隨機與冷頁選擇，報候選數與候選集中熱頁比例。Guest PEBS 曾回 `ENXIO`；host Intel 取樣後重播不是 guest 即時取樣。IBS 仍需另在 AMD 驗證。
- **M4**：跑之前固定負載、指標與門檻；比較回收寫入時間、吞吐、CPU 成本和換出後讀回／refault，不看結果後改門檻。

## 原始碼基準

基準為 Ubuntu Linux `7.0.0-44.44`；本文件描述 [原型 commit `6519f41b`](https://github.com/shiwulo/user-space-page-replacement/tree/6519f41b0a14c1dff427b8627b76b6a53dd492a9) 與後續驗收設計，不把待實作設計算成原型現有功能。

- [Tracepoint 宣告](https://github.com/shiwulo/user-space-page-replacement/blob/6519f41b0a14c1dff427b8627b76b6a53dd492a9/include/trace/events/upager.h)
- [原型請求與回覆](https://github.com/shiwulo/user-space-page-replacement/blob/6519f41b0a14c1dff427b8627b76b6a53dd492a9/mm/upager_lab.inc)
- [回收分支](https://github.com/shiwulo/user-space-page-replacement/blob/6519f41b0a14c1dff427b8627b76b6a53dd492a9/mm/vmscan.c)
- [M1 schema 的證據邊界](experiments/mglru-userspace/review/M1-schema-provenance.md)

### 怎麼回報被跳過的頁？

這是正常競態，不是整批失敗。kernel 以同一筆 `write_id`／`req_id` 回報給 userspace daemon：哪個候選 ID 被跳過、原因（例如世代過期、資格已撤銷、目前無法安全隔離），以及本批實際回收多少頁。daemon 可先將被撤銷或過期的候選移除，不必等下一批差異；暫時無法回收的候選不一律永久移除。管理工具可顯示跳過原因與實際回收頁數；不改 `memory.reclaim` 原有的寫入回傳格式，也不回傳 kernel 指標。回報是旁路，不為此多等一次 daemon。
