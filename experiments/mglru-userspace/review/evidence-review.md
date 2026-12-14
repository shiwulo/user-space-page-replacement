# M0／M1 觀測範圍與對帳順序

本次靜態核對以 `3cff8a578` 為準。`6e77b6ff9` 僅更新 README。以下沒有新增 guest 實測。受控副本的摘錄行號不可直接套用至公開樹。

## 按符號對照探針

[M0 清冊](M0-v1.1-static-supplement.md) 的列號與 [M1 探針表](M1-probes-v1.0.md) 的 native_semantic_id 有差異。匯入舊資料時保留來源版本與符號。若只有 M0 第 4 列的數字，不能猜是下列哪支探針。

| M0 列 | M1 ID | 符號 | 可判讀的範圍 |
|---|---|---|---|
| 1 | 1 | lru_gen_shrink_node | root/native，kswapd 子集另列。不可用非 root F1 判零 |
| 2 | 2 | lru_gen_shrink_lruvec | leaf/admin 的 memory.reclaim 原生分派 |
| 3 | 3 | lru_gen_age_node | 獨立 kswapd aging 窗。debugfs 不能代證 |
| 4 | 4 | evict_folios | 區分原生與 debugfs 來源 |
| 5 | 5 | try_to_inc_max_seq | 對應 aging 或 debugfs。嘗試與效果分列 |
| 未編號 | 6 | lru_gen_look_around | 需要匹配的 rmap 觸發 |
| 4 | 7 | lru_gen_eviction | 原生 shadow 建立，排除 classic |
| 8 | 8 | lru_gen_refault | 有原生 shadow 陽性對照的 refault |
| 6 | 9 | lru_gen_migrate_mm | 生命週期 guard，共用入口可保留 |
| 7 | 10 | mem_cgroup_css_offline | 生命週期 guard，區分 teardown 與原生效果 |

在此版本 mm/vmscan.c，ID 1、2、3 呼叫分別在 L6092、5818、6753。原始碼定位不等於有獨立可掛符號。ID 1、3、7、8 須證明同建置的語意分支。只有共用 caller 命中時，保留不可觀測結論。必要點未知時結論至多 INCONCLUSIVE。

## 三層證據

1. [離線欄位檢查器](check_m1_schema.py) 比對 v1.0、payload、TP_PROTO、__field 和賦值。兩個版本均為 9 個事件、81 個欄位出現次數，含 27 個共用欄位。變更正負號、錯接來源、刪欄三組負對照均被拒絕，後續另補兩組指標及一組 PFN 欄名負對照。仍需同映像 tracefs 的 ID、offset、size、signedness 及發送點證據。
2. [附掛規格](../docs/03-ebpf-acceptance.md) 要求逐 CPU 的 fd 身分、生命期和陽性對照。兩個 vCPU 各 6 支入口與 1 支 canary，共 14 條 kprobe，核對型別、回傳長度及 missed 可查且為零。另有 18 條 tracepoint，核對 link ID，kprobe missed 記 N/A。缺掛、提前關閉或 fd 重用都不得通過。
3. 每窗取得獨立 S0/S1。停新工作，等待 writer 完成與 complete 在 write_end 前發布。保持 daemon 可用，阻止新回覆並等在途 write 返回。同步端點、限時排空延遲紀錄，核對 pending、settling、received_pending、環形緩衝區遺失、ABI 錯誤與未知列舉。靜止時才取 S1，之後才切模式。若跨窗維持附掛，在末窗 S1 後卸載並查舊 link ID 已消失。保留查詢錯誤與超時。

### run_cnt 的兩個開關

此版 kernel/bpf/syscall.c L6052–6104 的 BPF_ENABLE_STATS(BPF_STATS_RUN_TIME) 與 L6599–6628 的 sysctl 共用 static key。sysctl 回報自己保存的值。即使讀到零，其他統計 fd 仍可持有引用。include/linux/filter.h L763–777 的通用執行路徑依 static key 進入計數分支。

保留原 preflight 與窗前後 sysctl 記錄。建議 observer 自 S0 前持有自己的統計 fd 至 S1 後，記錄啟用失敗。用必觸發 canary 和對應對照窗驗證正增量，另查 recursion_misses。若多條 link 共用程式，在範圍一致且無其他執行來源時，比對每支程式的 Δrun_cnt 與對應所有 CPU 的 Δmap_inv_sum。兩者同為零無法證明活性，也不能據此推算每條 link 的呼叫數。

## 帳務與舊規格遷移

依 [v1.0 L27–38](M1-ABI-v1.0.md#L27-L38) 核對每筆寫入的 hook、送出、五類跳過與七類終局。Eq3 以相同接收邊界的計數差核對，保留 write_end 後、S1 前到達的回覆，無可信歸屬者獨立計入 write_id=0。正常 B 的 ESTALE 需對齊實送欄位、具型別的 drop_reason、同機單調時鐘與有效期限。僅看 errno 無法分類。

建議保留[舊版 L16–21](M1-ABI-v1.md#L16-L21) 七項要求，完成遷移審查後再標記舊版。欄名及拒因優先順序依 v1.0。

1. 正式結束快照須確認端點靜止。
2. 缺 context 的真實事件須保留，未知歸屬獨立計數。
3. 一般非管理者掃描獨立記錄。
4. 保留短或零 timer slack、致命訊號檢查、喚醒後鎖內重檢及單次清除。
5. 失敗後重試成功仍須保留首輪失敗，不能列為零失敗 B。
6. 取分支實際記帳值，不拿掃描目標代替，ABI 不攜帶原始指標或 PFN。
7. 保留 fatal signal 早退，依路徑排除合成回收值。隔離、writeback 或交換槽皆不足以證明實收。
