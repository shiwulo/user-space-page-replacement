# 週期取樣、PEBS 與同分選頁驗收

2026-12-15。以 `81d916552` 的 Linux 7.0.14 重新建置客體，使用 `guest-m1-schema.config` 與 `guest-ring.config`。選頁器為 `e6ad85e57`，取樣、客體與重播程式為 `fbf2ad66a`。所有施壓皆在單次使用的 KVM 客體進行，啟動時關閉客體核心內建 MGLRU，採 classic LRU 的 UPAGER ring 路徑。每次只有一個客體。此處只驗已登記的基頁範圍，same-mm 隔離仍暫緩。M0、M1 與正式 B 皆維持原驗收狀態。

| 項目 | 判定 | 直接證據 |
| --- | --- | --- |
| timerfd 與 PTE young | 通過 | access12–14 各六個 50 ms 窗。匿名與檔案各 64 頁，兩類逐位遮罩一致 |
| 精確 PEBS 事件 | 通過 | access13、14 的兩窗分別為 19 + 123、49 + 201 筆。392 筆皆有 EXACT_IP，同一窗的 PID、TID、時間均相符 |
| 真實 PEBS 資料位址 | 在該環境未驗證 | ALL_LOADS 的 392 筆 ADDR 全零，有效率 0%。兩輪各自 lost、overflow 均為 0，第二輪另有 2 筆節流相關紀錄。mem-loads 開啟時回 ENXIO |
| AMD IBS Op | 在該環境未驗證 | 客體是 Intel。AMD 只有事件設定與合成記錄的解析測試 |
| 截止同分組抽籤 | 通過 | access15–18 共八批、256 筆提名，隔離 256、實收 256、指定讀回後重新駐留 256，未驅逐熱頁或匿名頁 |
| 晚到的存取、映射失效 | 通過 | 每次 access-observe 在抽籤後再觸及 1 頁，核心保留它。另一批同址換映射後回 ESTALE，未產生新 DONE |
| 原選頁順序 | 回歸通過 | access19 未傳入 seed，原本的兩波 cold1 客體驗證通過 |

## 各層如何判讀存取

[取樣程式](../source/access-pmu.c)以單執行緒、自身限定且不繼承的 perf fd 綁定一段存活中的映射。只有本次執行的 mm、映射世代、PID、TID、半開時間窗及已登記範圍吻合，才把資料位址換算成頁號並累加 hits。每次換映射或 mm 須另建註冊。這個受控程式在取樣期間不執行 fork、exec 或重映射。起始位址與原始事件只寫入私有客體紀錄。沒有以定時器的 IP、暫存器或 EXACT_IP 旗標推導資料頁。

每 8 ms 讀一次 timerfd，停用該次事件後，最多擷取 64 KiB 環形緩衝區。先量前 256 頁，再量後 256 頁。每窗需有至少 8 個有效熱區命中、4 個不同熱頁、0 個冷區命中，且時間窗完整。[解析器](../source/access-pmu.h)會區分未抽到的頁、零位址、範圍外、行程不符、過期、丟失、溢位與節流。PERF_FORMAT_LOST 與延後送達的 LOST 記錄須對帳。缺樣的頁保持未知，缺窗不可作為冷頁證據。[離線驗證器](../source/check_access_pmu.py)逐筆重算原始位元組及統計。

[QEMU 對照與 KVM 限制](qemu-pebs.md)記錄了初測 access09–11。下表使用重新建置的核心獨立複驗，兩套數字分開。客體可開精確事件，但缺少可用資料位址。硬體收集器目前是獨立的受控驗收程序，未將 PMU 命中餵給跨行程 daemon。daemon 持續採用 PTE 基線。停用事件、硬體開啟失敗、取不到位址均保留明確的 fallback 原因。

[明確提交測試](../source/access-pte.c)每個 tick 最多刷新一次，依序核對全域預熱、空窗、前半、後半、資料讀回後的全區與前半。每窗只判讀是否觀察到 young，沒有存取次數或指令來源的資訊。access13 第四窗從 32 個同分頁抽 8，重碰第一頁後 recent 遮罩為 `01`，隔離與實收皆為 `fe`，其餘 7 頁讀回且命中 shadow，提交至返回間隔 157262 ns。第六窗另抽 8 頁，在相同 VA 映射不同檔案區段，舊請求於 2148 ns 後回 `-116`，隔離、實收與重取均為 0，讀回新資料正確。這兩筆為顯式提交控制，不計入 memory.max 壓力實績。

## daemon 的可重播選擇

- [upager-ringd](../source/upager-ringd.c)在 `--tie-seed` 模式檢查 epoch、nid、覆蓋狀態及 [ring 的頁面身分](../source/upager_ring.c)。每次讀 timerfd 合併逾期次數，每次喚醒最多處理一份最新清單。每類上限 8192 個槽，最多四筆命令，每筆至多 32 頁。序號缺口、漏 tick 或重同步會重建模型並重新預熱。只有具備非零、可信且前一窗已存在的合格頁身分才能提名。多個槽指向同一頁時，只保留當前索引中的代表。已換頁、新出現、缺身分、當下為 young 的槽均不列入當次候選。
- 核心依登記的 mm、memcg 與 NUMA node 判定候選。daemon 先按模式限制匿名或檔案類別、背景 active 資格、最舊可掃世代及 tier 保護。[選擇器](../source/upager_mglru.c)每次最多訪視 4096 個基頁候選，依 tier、refs、workingset、成本及 swapcache 狀態分組，成本為 active 加兩倍 dirty。只有預算切入同分組時才抽籤，整組可取時不抽。組內先按 cookie 排序，再使用 SplitMix64、拒絕取餘偏差及部分 Fisher–Yates 不放回抽樣。seed 從命令列指定值開始，每筆非空提名遞增一次。重播需要相同政策狀態及候選集合。
- 兩次 250 ms 預熱後，daemon 對 256 個檔案頁及 256 個匿名頁的混合工作集提交檔案選擇。核心在 charge 時重驗資格，不等待 daemon。只依 DONE 的 reclaimed 遮罩確認。另一個負載行程用 mincore 差集核對實際消失的頁，再逐批觸碰、重查駐留並逐位元組讀回。表中 refault 是這次指定讀回的邏輯重取，與自發工作負載 refault、核心 workingset 計數分開。
- 取樣窗、提名、隔離、pageout、實收、讀回及壓力延遲各自記錄。pressure_ns 自第一筆施壓前計至觀察到駐留變化或回覆可讀，包含工作負載及觀測成本。這組結果不支持效能優劣結論。

| 實驗 | 冷區 | 逐批 seed | 逐批提名／隔離／實收／重取 | 逐批 pressure_ns |
| --- | --- | --- | --- | --- |
| access15 | 前半 | 12345、12346 | 各 32／32／32／32 | 1920188、1550609 |
| access16 | 前半 | 12345、12346 | 各 32／32／32／32 | 2208661、819084 |
| access17 | 前半 | 67890、67891 | 各 32／32／32／32 | 2290063、1540008 |
| access18 | 後半 | 12345、12346 | 各 32／32／32／32 | 1907329、1536194 |

[四次重播](../source/check_access_matrix.py)核對輸入雜湊、不同的序列紀錄、各波有序提名及實收。第一波 128 選 32，第二波 96 選 32。固定 seed 的兩次完全一致，改 seed 後兩批的集合都改變，互換冷熱區後每筆選擇都平移 128 頁。

## 原始證據與重跑

[重跑指令](../README.md#timer-sampling-and-reproducible-tie-breaking)每次輸出私有實驗目錄。目錄含 `serial.raw`、`manifest.before` 與 `manifest.after`。access12–18 另有 `qemu-cpu.txt`，選頁實驗保留 `root/tie-seed`。原始資料留在實驗機，Git 僅保存下列 SHA-256。核心 bzImage 為 `408f5987a982aac0a1b4a515ac275211a1939e9f6a6572e581985a9bf5d328b3`。

| 實驗 | serial.raw SHA-256 |
| --- | --- |
| access12 | `e7eac9b96f138e9f235f10df41595fa465f95a45ff743d1c686f6184fde53eec` |
| access13 | `c187ddbd7ab31f3a095f4b81d3a1fb140f3cca52b7b59be80ad06a6b9ddbfb60` |
| access14 | `70fa41bcc1fea5d24380e6c74064608d0c2b9fb7ee7de98af73d143b0dd985db` |
| access15 | `487a175df406d3e9e671028d64242190f4a9e716ebd4015547302a009bdeb361` |
| access16 | `fc16d73e85a24e584309a9f5135603e51aefca9f1d142bb5b0eeaf8a6d16ac35` |
| access17 | `39f69d4ea17d7d33a7313ac3b725d874bcb07c6cc78687b26f8a06d4f9fb7689` |
| access18 | `f95d2b6bc8b59d93f4cdcdb505acf35be4deb2cefc4394543dc3b11b90015ac3` |
| access19 | `136c8a45a655635a8f8c2a88ac84d36f9895baf5181fa6f975c4cf09ae13b642` |
