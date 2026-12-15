# 2026-12-14　獨立診斷的證據

各次擷取分開判讀，不能接成 A1/B/A2。下列摘要保留原始檔的 SHA-256，原始紀錄未隨附。雜湊用來辨認檔案，無法單獨證明開機時載入的內容。

## Root fixture 的 ID 1 觀測

序列輸出 SHA-256 為 `f27663092c1c9781ac0a6921d54912dbe5159c522a6f516d7f92e69129ed5501`。清單所列映像、vmlinux 與 initrd 三項重算均相符。映像 SHA-256 為 `2e1f230f86ae265e267b78196c81e476bb69690ec44f3471d9a078c0a9f88e35`，與[原 M0 指紋](M0-v1.1-static-fingerprints.txt)不同。

| 測試段 | 執行 CPU | ID 1 ENTER | 換出頁數 | kswapd 掃描增量 | 資料一致 |
|---|---:|---:|---:|---:|---|
| L5–159 | 0 | 58 | 16164 | 0 | 是 |
| L160–314 | 1 | 58 | 16026 | 0 | 是 |

只取 A1_ADMIN 與 A1_SWAP_REFAULT 標記之間的 native_semantic。兩段事件均標示 ctx_class=5 (DIRECT)、write_id=0、memcg_id=1。保留標記與實際事件分類的差別。每段兩 CPU 的 tracefs overrun、commit overrun 和 dropped events 皆為零。這證明兩個 vCPU 上各有一次以上語意事件，沒有逐 CPU BPF map、完整直接掃描計數、B 或 A2 的證據。

## 單次 F1 中止紀錄中的 ESTALE

另一份序列輸出 SHA-256 為 `a593c5a8b97a9f8729e710d54c77bdf8ddd8aa3bbf5fa4b404d3ef17c3a7be3c`。此次凍結清單的 init、驗證程式、BPF 物件、預測文件及 initrd 五項均相符。啟動參數指向上列映像路徑，但這份清單未獨立固定映像與設定。禁止把另一次 req=9 的 errno 記錄併入。

| 來源行 | 同一交易 write=1、req=7、epoch=7、slot=0 | 單調時間 ns |
|---|---|---:|
| L47 | submit 的整筆預算截止，早於本輪截止 458942984 | 437063527 |
| L29 | daemon 呼叫 write 前取樣 | 437394724 |
| L58 | 相同接收身分的 drop，reason=1 (LATE) | 437396993 |
| L29 | write 後取樣，errno=116 | 437399352 |
| L57 | terminal=7 (WRITE_BUDGET_EXHAUSTED)，reply_consumed=0 | 437693131 |

呼叫前取樣已晚 **331197 ns**。兩次取樣相隔 4628 ns，不能把這段時間當作整筆純等待。驗證程式採 CLOCK_MONOTONIC，BPF 記錄使用 bpf_ktime_get_ns，對照的核心期限採 ktime_get。drop 時間表示事件發出，沒有鎖內裁決時間。歷史環已退休與收件當下發現到期都可產生這組結果。不能單從發布先後推斷搶鎖順序，也未定位 daemon 為何較晚送出。

L37–39 顯示未完成排空、沒有可信 S1、遺失未知且未記到 write_end。L59 明示 non_acceptance=1。可辨認這筆拒因，不能認定 Eq3、全窗完整、正常 B 通過或其他執行的根因。

## 重跑

從本目錄用各自的原始序列檔執行。檢查器只支援上述兩種輸出結構，報告內容不取代清單比對。缺身分、跨開機重複標頭、時序不符或錯 CPU 時拒絕作出這兩種診斷。輸出永遠不授予正式驗收。

```sh
python3 check_diagnostic.py root "$ROOT_SERIAL"
python3 check_diagnostic.py late "$F1_SERIAL"
python3 -B test_diagnostic.py
```

## 另一次 Pack #4 A1 附掛診斷

此節屬獨立開機。序列檔 SHA-256 為 `2f5a2f3acf2972b19a619d72aa4ef080c1cd9e64cb78563b3423709cbda97423`。九項準備清單重算吻合。用 `python3 check_links.py "$PACK4_SERIAL"` 檢查 32 個獨立程式的輸出，另以 `python3 -B test_links.py` 檢查負對照。

| 類別 | 唯一 link | 選定 CPU 呼叫總數 | 選定 CPU 為零的列 |
|---|---:|---:|---:|
| tracepoint | 18 | 131332 | 16 |
| kprobe | 14 | 34472 | 0 |

每列 run_cnt 與兩個 CPU 的 map 呼叫總數一致，非選定 CPU 的呼叫都被跳過。18 列 tracepoint 均記錄非 legacy、卸載後 ENOENT、missed 不適用。只有 native_semantic 的兩列有正增量。14 列 kprobe 都記錄已查 missed 且為零。健康列回報 rb_drops、abi_mismatch、unknown_enum、inst_uninit 都為零。

原始 phase rc=2，eq3_reconciled=false。此檢查限定每條 link 使用獨立程式的輸出格式。它不驗證完整 perf fd 生命期，亦不能以零命中證明 16 列的觀測活性。沒有 B 或 A2。

## D04 雙 CPU canary 對照

另以固定工具組及核心建立衍生 initramfs，改用診斷 init，保留其餘 18 個成員的內容及模式。三次獨立開機均只跑符號稽核、含 tracepoint 的 canary 及僅 kprobe 的 canary。每次四個端點均為兩顆 CPU 在線且已啟用 BPF 統計。稽核三次均回傳 2，11 個符號中 shrink_node、age_node、eviction、refault 對應的四項不可觀測。

兩模式各三次均回報附掛兩條 canary kprobe，tracepoint 分別為 18 及 0。兩 CPU 陽性各 8，拆除 CPU1 後增量為 8、0。六份摘要均回報已檢查 kprobe missed 且為零、卸載清理及執行次數對帳成功。這些是工具摘要，缺逐條原始帳及整窗健康資料。

原離線檢查器要求 wrong_cpu_skips 為零，三次都拒收。保留此結果並另行重讀，僅將該欄作為無號計數記錄。六筆均為 24。每次重讀另以八種竄改確認能拒絕型別、範圍、陽性、拆除增量、結束標記、守恆及 missed 異常。

固定版本先執行 BPF 程式陣列，canary 先記 invocation，再依目前 CPU 過濾，只有相符才檢查 phase 與命中。在每次觸發遍歷所有存活實例且沒有其他觸發的模型下，陽性兩個 CPU 各有 8 次異 CPU 跳過，拆除後 CPU1 另有 8 次，合計 24。跳過已計入 invocation。總數無法驗證分布，含 tracepoint 的模式更會合併其他來源。不能把 24 定為驗收值，也不能據此主張 tracepoint 無漏失。

未執行完整 14 條 kprobe 的負載窗或早關負對照。未與其他開機拼接，O1 仍待驗。

## G78 四窗寬探重算

以重編物件、連結符號及基線過濾表重算 71 項清冊。49 個位置符合可探條件，15 個缺精確符號或已內聯，4 個不在基線過濾表，3 個符號有歧義。重新解析序列得到 49 個不同掛載別名，對應全部可探位置。早期報告的零掛載結論有誤。四窗合計 32 個位置命中，17 個靜默。

| 測量窗 | 含標記紀錄 | 可核對的觀測 |
|---|---:|---|
| admin 0 | 235789 | CPU 0 的 evict_folios 548 次，ID 7、8 各動作皆 16392 次 |
| admin 1 | 237190 | CPU 1 的 evict_folios 555 次，ID 7、8 各動作皆 16422 次 |
| max 0 | 82610 | CPU 1 的 evict_folios 685 次 |
| kswapd 0 | 556 | evict_folios 在 CPU 0、1 分別為 2、1 次 |

窗名尾碼不能當作事件 CPU。重新核對 11 份快照，逐窗逐 CPU 的緩衝項數符合彙總。報告的 overrun、commit overrun、丟棄及未解析數為零。共 556145 筆，包含 407893 個寬探命中、148063 個語意事件、169 個旁路事件及 20 個標記。三張對照表分別 132、17、2 列，與重新彙總相符。

留存資料以聚合與範例為主，缺完整逐筆時間序列，不能從數量證明事件一一對應或端到端零遺失。這次重算沒有建立正式開機身分或補齊未命中路徑，A1P 仍開放。歷史 02B 每次使用固定 30 ms 等待，未實作每筆寫入累計 25 ms 名目額度。合約第 3 項在該版確有缺口，仍無法從舊的 3/4 摘要認定其他三項都已核准。

進一步按事件來源拆開 kswapd 0 窗，CPU 0 有一次 try_to_free_pages 與 ID 1 的 DIRECT 入口，CPU 1 有一次 balance_pgdat 及 ID 1、3 的 KSWAPD 入口。即使目標 cgroup 直接回收計數為零，全窗仍混入直接回收，不能作隔離背景對照。admin 與 max 窗的 ID 7 上下文為 UNKNOWN，admin 的 ID 8 為 LIFECYCLE。事件所在的工作階段不能替代其上下文欄位。

## O1 逐實例計數與早關對照

本節使用 D04 的核心、BPF 物件及衍生使用者工具。三種模式各三次獨立開機，另以 [逐實例檢查器](check_canary_vectors.py) 分開回放。每次先做符號稽核，仍有上述四項不可觀測。逐條記錄卸載後的程式執行次數、兩個 CPU 的呼叫與跳過計數、程式及連結識別、再次查詢連結的 errno，以及 kprobe 的 missed 檢查狀態。另讀八個健康槽各兩顆 CPU 的值。每次含 18 條 TP、兩條 canary kprobe 及另一窗的兩條獨立 canary kprobe。九次共 198 列，卸載後均為 ENOENT，健康槽讀值全零。兩套 canary 的 CPU0 實例每次執行 32 次、跳過 16 次，CPU1 實例每次執行 16 次、跳過 8 次。此分布只適用這批固定刺激。

- idle 不加回收負載，18 條 TP 均為零。未取環資料。
- load 先後固定 CPU0 和 CPU1，分別建立 4096 頁匿名工作集並要求回收 1024 頁，核對交換 PTE、實收、無背景掃描、無 OOM 與全量讀回。兩個 native_semantic 實例的實際呼叫向量一致，兩個 CPU 的環接收筆數各為 4176–4372 及 4208–4264。
- early 在相同負載前先移除 CPU1 的 native_semantic 連結並確認 ENOENT。CPU1 各次實收 1032–1083 頁，在 CPU0 實例分別觀察到 4128–4332 次來自 CPU1 的呼叫，全部跳過。CPU1 實例執行與環接收均為零。CPU0 環仍接收 4184–4312 筆。

此負載觀察到每實收一頁對應四筆 native_semantic，僅作本批檢查。其餘 16 條 TP 未命中。健康槽是卸載後終值，環為分類計數，不能據此證明每筆事件的順序或全部路徑零遺失。九次回放與 120 組變造及模式錯配均符合預期。仍無同一整合映像的 32 條完整負載對照，O1 開放。
