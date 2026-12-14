# F0　M1 測試窗與判讀規格草案

本表依 [探針表](M1-probes-v1.0.md)、[共同設計](M1-joint-design.md) 和 [附掛規格](../docs/03-ebpf-acceptance.md) 整理。窗口名稱、具體觸發方式及輸出格式為提案。尚未在固定 guest 驗證可觸發性。M0 未結案，正式 B 未驗收。

## 每窗如何記錄

1. 固定建置、開機識別、CPU、工具與 tracefs 格式雜湊，保存負載參數、模式、時間邊界和原始計數。兩個 vCPU 各自做綁核陽性對照。按[觀測與排空順序](evidence-review.md)查驗 14 條 kprobe 和 18 條 tracepoint。掛載身分、存活期或計數不可信時不判通過。
2. 每組 A1、B、A2 依次重建等價負載。切換模式、排空世代串列和建立或拆除 cgroup 都在測量窗外完成，生命週期專窗除外。每窗獨立保存 S0、S1 與差值。
3. 判零須有同窗型的 A1、A2 陽性和 B 的實際觸發證據。逐一記錄入口及 guard 後語意，分開 ENTER、EFFECT。缺必要對照或必要點不可觀測，至多 INCONCLUSIVE。有效窗內違反必驗零或實收門檻才可據該項判失敗。非管理對照與生命週期保護分開判讀。
4. 另記壓力來源、bypass、送出數、等待、掃描、實收、讀回和排除理由。未量到的值保留未知。讀回損毀、OOM、主機受影響或計數失可信時停止並保留現場。

## 九組負載與對照

| 窗口 | 觸發及 A1、A2 陽性 | B 的判讀 | 常見誤判 |
|---|---|---|---|
| F-ROOT | 獨立全域直接回收，確認 root 分支、direct 進展與 ID 1 語意命中。分離 kswapd | 對應 root/native 分支 ID 1 為零。非管理情境查 bypass、零送出與零等待 | leaf F1 或共用 shrink_node 入口不能代證 |
| F1 | leaf 寫 memory.reclaim。三段皆查 memcg reclaim begin，A1、A2 查 ID 2、4。若測原生老化另驗 ID 5 陽性 | 對應必驗入口與語意為零，另驗下方正式 B 條件 | kswapd 掃描增量須為零。未觸發老化不能宣稱 ID 5 通過 |
| F1m | 小型冷匿名工作集，單次小目標寫入。原生對照查 ID 2 | 判 ID 2 零須有對照。以同次開機去識別鍵串起選中、隔離、實收、交換 PTE 和逐位元組讀回 | 只隔離或只分配交換槽不足。此窗不能替代 F1 佔比 |
| F-RMAP | 相鄰映射頁部分受訪，觸發反向映射掃描。分查 ID 6 入口與實際效果 | 確認一般 rmap 掃描仍有進展，核對對應 ID 6 入口和語意為零 | 入口命中不能代證 accessed bit 或世代效果 |
| F-SHADOW | 查原生 shadow 建立 ID 7，確認 PTE 換出後立即讀回，查原生 refault ID 8 | 兩個原生分支各為零，仍要驗 classic 讀回正確 | 普通 swap-in 和共用 workingset 入口無法證明原生分支 |
| F-DEBUGFS | 隔離老化與驅逐指令，分查 DEBUGFS 的 ID 5 與 ID 4 | 記錄相同操作的回傳值、入口及效果。分列停用拒絕和有效操作，依原先鎖定的匹配條件判讀 | 未送指令不能判零。ID 5 不能代替 ID 3 |
| F4-MAX | 單獨以 memory.max 觸發配額回收，無主動寫入。每段核對 max 事件與實收進展 | 查 MEMCG_MAX bypass，無 RPC 送出或等待，無 OOM，讀回正確 | memcg reclaim begin 單獨無法辨別壓力來源 |
| F4-KSWAPD | max/high 不限額，漸進施壓，核對 kswapd 掃描、實收及 ID 3 老化。另標 ID 1 背景子集 | 查 KSWAPD bypass、零 RPC 送出和等待。ID 3 僅在匹配的背景模式對照核對，排除於 admin-B 判零 | 喚醒不等於掃描。保留下方所有分類 |
| F-LIFECYCLE | 獨立觸發行程搬移和 cgroup 拆除，分查 ID 9、10 入口與 guard 後操作 | RETAIN_GUARD 允許入口命中。核對原生列表效果與零 RPC 等待 | 不得把共用 teardown 入口計為必驗零 |

## 正式 B 與背景窗

- F1 每筆核對 [Eq1–Eq3](M1-ABI-v1.0.md)、25 ms 名義預算與 30 ms 純等待上限。正常 B 要求 matched 至少一次、userspace 實收至少一頁、fallback_classic_* 為零、classic_scan_normal_pages 不超過起始頁數四倍，userspace 實收佔比至少 1%。分報零呼叫與佔比。保留失敗後重試的原始終局。正常 B 的 ESTALE 尚待查明。
- F4-KSWAPD 的 pure 要有有效觸發、正 kswapd 掃描、全域與 memcg 直接掃描都為零且未觸頂。任何 direct 污染列 mixed，即使同時觸頂也保留觸頂標記。缺計數不能判 pure。觸頂、未觸發、混入及不可判讀窗都保留在總窗分母，各窗只計一次。
- 正式開跑前凍結負載、重複次數、排除規則及上限。F1 的 128 MiB dirty／64 MiB 回收只是候選值。F1m 目標、root 壓力量、rmap 熱頁分布、shadow 時序、配額及背景施壓速率仍待校準。
