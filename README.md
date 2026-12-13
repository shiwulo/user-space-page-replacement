# 把 Linux 的選頁策略移到 userspace

**一句話：讓 userspace 決定「丟哪一頁」，讓 kernel 決定「這頁現在能不能丟」，並由 kernel 實際回收。**

## 為什麼這樣拆？

我們想試不同的選頁演算法，不想每換一種策略就改一次 kernel。第一版先讓 daemon 從候選頁中隨機選，驗證接線；之後才讓策略參考 PEBS／IBS 的記憶體取樣，優先保留常被存取的頁。這不是把整個 MGLRU 搬出去：頁表、folio、LRU、swap 和回收安全仍由 kernel 管。

第一階段只改 **QEMU guest 內，指定 cgroup 的匿名頁，以及管理者主動寫入 `memory.reclaim` 的路徑**。不改 host；`memory.max`、`memory.high`、配置記憶體觸發的直接回收以及背景 `kswapd` 不等 daemon。驗收中的「MGLRU 呼叫為零」也只指指定測試窗和必驗路徑，不是整顆 kernel 都不再用 MGLRU。

## 架構總覽：上面是 userspace，下面是 kernel space

```mermaid
flowchart TB
    subgraph U["User space｜維護冷熱、決定推薦順序"]
        direction LR
        UC["候選清冊副本<br/>Candidate Table"]
        US["PEBS／IBS 樣本讀取器<br/>依位址與世代歸屬樣本"]
        UR["冷熱評分器<br/>發布已排序的冷頁清單"]
        UD["選頁 daemon<br/>只讀已發布的清單"]
        UM["管理工具<br/>顯示回收數與跳過原因"]
        UC --> UR
        US --> UR
        UR --> UD
        UD --> UM
    end

    subgraph K["Kernel space｜決定候選資格、實際隔離和回收"]
        direction LR
        KC["候選管理器<br/>folio、候選 ID、世代、版本"]
        KP["perf_event<br/>PEBS／IBS 取樣出口"]
        KQ["行政回收入口<br/>memory.reclaim"]
        KV["依現況重驗並隔離 folio"]
        KR["原有回收路徑<br/>解除映射／換出"]
        KF["原定備援路徑"]
        KQ --> KV
        KV -->|驗證及隔離成功| KR
        KV -->|安全候選不足| KF
    end

    UC <-->|首次取快照；之後定期差異| KC
    US <-->|設定取樣；讀取樣本| KP
    UD <-->|收請求；回候選清單| KQ
    UM <-->|讀取回收結果與跳過原因| KV

    classDef u fill:#eaf4ff,stroke:#4386bb,color:#102e46
    classDef k fill:#fef1df,stroke:#b17d36,color:#472e10
    class UC,US,UR,UD,UM u
    class KC,KP,KQ,KV,KR,KF k
```

藍色的 userspace 不碰 `folio`；橘色的 kernel 不做冷熱策略。跨界箭頭傳的是資料和請求，不是 kernel 指標。圖中的直接回呼只指 guest 內指定 cgroup 的行政回收；`memory.max`、`memory.high`、配置記憶體與 `kswapd` 不等 daemon。

### 關鍵資料結構（概念，不是已凍結的 ABI）

| 名稱 | 維護者 | 關鍵欄位／用途 |
|---|---|---|
| `KernelCandidates` | kernel | 依 cgroup 保存 `candidate_id → {generation, folio 關聯}`，以及清冊版本與待送差異。只由 kernel 依安全的引用與鎖規則查 folio。 |
| `Snapshot` / `Delta` | kernel → daemon | 快照含 `cgroup, version, entries[]`；差異含 `base_version, new_version, add[], remove[], change[]`。必要的位址關聯只供目標工作集的取樣歸屬，不帶 kernel 指標。 |
| `DaemonCandidates` | daemon | 候選清冊副本與每頁的 `generation, heat_score, last_observed`；用可驗證的行程／位址／存續期間關聯配對取樣，不能只憑位址。 |
| `RankedSnapshot` | daemon | 不可變的排序副本：`cgroup, candidate_version, ordered_ids[]`。背景更新後一次切換，請求不必等重排。 |
| `PickRequest` / `PickReply` | 雙向 | 請求帶 `write_id, req_id, cgroup, max_pages`；回覆綁定交易 ID，帶 `candidate_version` 與有序的 `(candidate_id, generation)`。清冊版本可比 kernel 舊，但不可冒充新的交易。 |
| `ReclaimResult` | kernel → daemon／管理工具 | `write_id, req_id, actual_reclaimed, skipped[]`；每個跳過項目帶候選 ID 與原因。回報不阻塞回收。 |

### 演算法一：同步清冊與更新排序

```text
kernel 初次連線：
    發送同一版本的完整候選快照

kernel 定期更新：
    合併自上一版本累積的新增、撤銷、狀態變更
    若有差異，發送 Delta(base_version, new_version, changes)
    若無法維持連續版本，通知 daemon 重新取快照

daemon 背景工作：
    收到快照 → 替換本地清冊
    收到差異 → 版本相接才整批套用；否則重取快照
    收到取樣 → 核對行程、位址與該頁存續期間
                 無法對應或來自舊世代就不更新目前頁的分數
    對目前候選更新分數、排序、一次發布新的 RankedSnapshot

daemon 收到 PickRequest：
    讀取最近一次完整發布的 RankedSnapshot
    從該 cgroup 的排序取最多 max_pages 筆
    回傳請求 ID、清冊版本及候選 ID／世代；不重新掃描或等待取樣
```

### 演算法二：kernel 驗證候選並回收

```text
admin_reclaim(cgroup, requested_pages):
    建立 write_id，初始化整筆純等待預算
    在不持有 LRU 鎖時，送 PickRequest 並在剩餘預算內等回覆
    如果無回覆、交易 ID 不符或已超時：
        記錄原因，走原定備援

    對回覆中的唯一候選逐頁處理，直到實際回收量達標：
        以必需的鎖與引用查 ID、世代與當前 folio
        若過期、不屬於該 cgroup 或現在不可安全隔離：
            記錄此候選與原因；不換出，繼續下一頁
        否則：
            在重驗保護下隔離，再交給 kernel 既有回收路徑
            只有實際回收成功才累加；失敗按原路徑處置並記因

    非阻塞發布：實際回收數、跳過原因
    若仍缺頁，按原定備援處理剩餘量
```

上面是目標設計的虛擬碼，不代表現有原型已具備背景取樣、批次候選或這套回報介面。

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

## 先看代號：M0–M4 是工作階段，A1／B／A2 是實驗對照

### M0–M4：我們做到哪一步？

| 階段 | 白話說明 | 什麼算過關？ |
|---|---|---|
| **M0：建立基準** | 先弄清楚 guest 跑的是哪個 kernel、有哪些 MGLRU 路徑、哪些看得到。 | 版本和雜湊可追溯；呼叫清冊與 guest 的探針結果對得上；等待預算有規格；有效回覆、無效回覆和無 daemon 三種原型回歸通過。 |
| **M1：驗證 userspace 真的接手選頁** | 在指定的回收路徑上，比較原生與 userspace 兩種模式。 | 探針在原生對照確實有命中；切到 userspace 後，必驗原生路徑在指定測試窗為零，而且 kernel 確實回收了 daemon 選中的頁。 |
| **M2：驗證失效時仍能回收** | 模擬 daemon 卡住、晚回覆或推薦過期頁。 | kernel 不誤換出、等待不超過整筆預算、必要時能走備援；測試能對帳是誰選的、哪頁被跳過、最後回收多少。 |
| **M3：驗證取樣能改善選頁** | 將 PEBS／IBS 資料用於冷熱排序，和隨機選頁比較。 | 能把樣本對到正確頁面；比較冷熱選頁結果，並交代候選集有多少頁、其中包含多少熱頁。 |
| **M4：正式比較效能與成本** | 量測把策略移出去之後，究竟快了、慢了，還是回收品質變了。 | 跑之前先固定負載與門檻，再比較吞吐、延遲、CPU 成本與回收後的 refault 等指標。 |

### A1／B／A2：怎麼判斷「零次呼叫」是真的？

每一段都重建同等的匿名頁負載，不沿用上一段回收後剩下的頁。A1 和 A2 用同一種**原生**模式，中間只有 B 改成 **userspace 選頁**。

```mermaid
flowchart LR
    A["A1：先跑原生 MGLRU<br/>確認探針能量到呼叫"] --> B["B：改跑 userspace 選頁<br/>確認原生必驗路徑為零，且真的有回收"] --> C["A2：切回原生 MGLRU<br/>確認探針重新量得到呼叫"]
```

重點是：**如果 A1 或 A2 量不到原生呼叫，B 的零不能算成功**，因為可能是探針沒看到。反過來，即使 B 的探針都讀到零，若沒回收任何 daemon 選中的頁，也不算替代成功。這個結論只適用於指定的 guest、負載和必驗路徑。

## 現在做到哪裡？

**更新：2026-12-14（台灣時間）。M0 檢查項 3／4，未結案；M1 未驗收；尚未進 M2。**

| 部分 | 已確認的結果 | 還缺什麼 |
|---|---|---|
| M0 基線 | 已固定 guest 映像、ABI 和等待預算；已取得 A1 寬探診斷。 | 正式 fixture 與必驗探針的對照，以及同映像實機證據仍未閉環。 |
| M1 驗收程式 | 在隔離副本完成欄位長度與缺值檢查，以及 endpoint 計數接線；編譯、既有 12 項離線測試通過。 | 離線結果不是 guest 正式驗收。 |
| Pack #4：逐 CPU 附掛 | 獨立 A1 負載診斷已核對 32 條 BPF links：14 條 kprobe、18 條 tracepoint。 | 正式 A1／B／A2 的逐 CPU、逐 link 證據尚未齊全。 |
| Eq3：回覆逐筆對帳 | 故障注入實測 6 次接收＝1 次消費＋5 類拒絕各 1 次。 | 正常 B 的回覆收到 `ESTALE`，尚無同窗 S0／S1、端點排空及 B／A2 的完整證據。 |
| F1m：找出同一頁的終局 | 追到 6 個選中頁面最後由核心傳統路徑收走；全窗回收 43 頁，userspace 立即回收 0 頁。 | fixture 未鎖定，未證明 userspace 達到正式回收佔比。 |
| F4：純背景回收 | 最近固定條件 5 窗，3 窗為純背景，2 窗混入直接回收。 | fixture 未鎖定；不挑成功窗替代整組結果。 |

候選頁的初始快照、後續差異更新、PEBS／IBS 排序是**設計目標**，不是目前已全部實作或驗證的功能。M0／M1 的驗收門檻不因上述診斷而變更。詳見[完整設計與證據快照](https://github.com/shiwulo/user-space-page-replacement/blob/a8fc3a0bc843eb9f451c466c920c165393ececd6/experiments/mglru-userspace/review/STATUS-2026-12-14.md)。

## 怎麼知道有替換成功，而不是沒有測到？

1. **A1 和 A2 都用原生路徑**，B 才切換成 userspace，三段重建同等匿名頁負載。必要探針要在原生對照有命中；B 中只在確認探針健康、實際有回收的前提下判零。
2. **B 不能只看零。** 要有有效回覆，也要有實際由 userspace 選中而回收的頁；佔比低於 **1%** 不宣稱 userspace 主導。正常 classic 掃描另計，不能跟備援混算。另用小測試驗證單頁原型確實會回收選中的頁。
3. **按 CPU 查探針。** 兩個 vCPU 各驗證 9 個 tracepoint、6 個原生入口和 1 個 canary，共 32 個 links。計數與取證分開；安裝失敗、正對照沒命中或必要路徑不可觀測時，不能把零當通過。獨立診斷已看到部分原生訊號，但必驗探針的正式窗口與陽性對照仍須核對，不能以跨窗資料補成通過。
4. **另外測不該等待的路徑。** `memory.max` 壓力和 `kswapd` 用獨立測試窗，確認真的有壓力或掃描，但等待 daemon 的時間為 0。另用 daemon 停住、無 daemon、無效回覆與讀回比對驗證備援。

## 下一步

1. **查清正常 B 為什麼收到 `ESTALE`。** 錯誤碼本身分不出遲到、重複、請求 ID 錯誤或世代不符。診斷會對上 daemon 實際送出的欄位、核心記錄的拒絕原因，以及同一 guest 的單調時鐘和該筆請求的截止時間。離線修補尚未用新的 guest 執行驗證。不先延長等待預算，也不重送同一筆請求。
2. **核對 ID 1 的正式對照窗。** 探針表把 ID 1 放在 root/native、ID 2 放在 leaf/admin，ID 3 是另外的 kswapd aging 對照。舊診斷曾觀察到 ID 1／3 的入口，但該窗混有直接回收。非 root F1 不會走 ID 1 的原生 root 分支；先核對凍結的驗收表，不拿另一個窗口補算。
3. **補正式 M1。** 等正常 B 的原因釐清後，依原條件驗證同窗 S0／S1、端點排空、逐筆守恆及 A1／A2 陽性對照。F1m、F4 各自完成正式驗證，不以診斷樣本代替。
4. **之後才進 M2–M4。** 依序驗證失效處理、以 PEBS／IBS 做冷熱選頁，以及固定負載與門檻下的效能和回收品質。曾觀察到 guest PEBS 回 `ENXIO`；host 取樣重播不是 guest 即時取樣。

## 原始碼基準

基準為 Ubuntu Linux `7.0.0-44.44`；本文件描述 [原型 commit `6519f41b`](https://github.com/shiwulo/user-space-page-replacement/tree/6519f41b0a14c1dff427b8627b76b6a53dd492a9) 與後續驗收設計，不把待實作設計算成原型現有功能。

- [Tracepoint 宣告](https://github.com/shiwulo/user-space-page-replacement/blob/6519f41b0a14c1dff427b8627b76b6a53dd492a9/include/trace/events/upager.h)
- [原型請求與回覆](https://github.com/shiwulo/user-space-page-replacement/blob/6519f41b0a14c1dff427b8627b76b6a53dd492a9/mm/upager_lab.inc)
- [回收分支](https://github.com/shiwulo/user-space-page-replacement/blob/6519f41b0a14c1dff427b8627b76b6a53dd492a9/mm/vmscan.c)
- [M1 schema 的證據邊界](experiments/mglru-userspace/review/M1-schema-provenance.md)

### 怎麼回報被跳過的頁？

這是正常競態，不是整批失敗。kernel 以同一筆 `write_id`／`req_id` 回報給 userspace daemon：哪個候選 ID 被跳過、原因（例如世代過期、資格已撤銷、目前無法安全隔離），以及本批實際回收多少頁。daemon 可先將被撤銷或過期的候選移除，不必等下一批差異；暫時無法回收的候選不一律永久移除。管理工具可顯示跳過原因與實際回收頁數；不改 `memory.reclaim` 原有的寫入回傳格式，也不回傳 kernel 指標。回報是旁路，不為此多等一次 daemon。
