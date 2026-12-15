# D5　舊版 ABI 語意遷移草案

對照 [v1 第 15–21 行](M1-ABI-v1.md) 與 [v1.0](M1-ABI-v1.0.md)。下列文字與負對照供審查，尚未改動凍結候選規格或執行 guest 驗收。

## 建議遷入的七項規則

| 舊版來源 | v1.0 位置與現況 | 建議保留的判準 | 應拒絕的例子 |
|---|---|---|---|
| L16 靜止快照 | L31–35 容許在途計數 | 正式 S1 前等 writer 完成、回覆端靜止、同步接收並限時排空。pending_or_settling 與 received_pending 均須為零 | write_end 已見，仍有一筆在途回覆就取 S1 |
| L16 缺失上下文 | L34 已有未知歸屬桶 | 缺上下文仍要記錄。無法可信歸屬時用 write_id=0，僅在情境不明時用 UNKNOWN | 晚回覆因找不到寫入而被靜默略過 |
| L16 非管理掃描 | L21、23 區分掃描類別與 bypass | 依 ctx_class 單獨核對非管理掃描，write_id=0，不併入管理寫入的 NORMAL 或 FAILOVER 總數 | 把 kswapd 的 4 頁全算進管理者備援 |
| L17 等待 | L27–29 已有時間與單次定案規則 | 保留 TASK_KILLABLE、單調高解析計時與短或零 slack，釋放 LRU 鎖後等待，喚醒時在端點鎖內重查狀態、fatal_signal_pending 和期限 | 喚醒就算成功，或逾時與回覆各結案一次 |
| L20 重試 | L27–29 要求新 req_id | 留存每輪終局。失敗後重試成功仍有失敗紀錄。INVALID_SLOT_UNRECOVERED 僅適用未恢復的情形，遮罩不能代替逐輪計數 | INVALID_SLOT 後 MATCHED，報表只留第二輪並宣稱零失敗 |
| L20 掃描與資料 | L3、38 已定義頁單位和分支 | 在相應分支完成記帳後取掃描與實收值。載荷不得帶核心原始指標或 PFN | 目標 32 頁、實掃 4 頁卻填 32，或新增指標欄位 |
| L21 早退 | L19、38 已排除合成值 | 保留致命訊號早退，依控制流程辨識合成 SWAP_CLUSTER_MAX。實收取實際回收記帳 | 過濾掉剛好收回同數頁的真實回收，或把隔離、writeback 啟動或交換槽當成實收 |

## 欄位與接收順序

- reclaim_write_end 增加 hook_entries、submitted、terminal_count 和五個 skip 計數。victim_req_complete 增加 reply_consumed，non_admin_bypass 增加 wait_ns。
- victim_reply_drop.reason 改為 drop_reason。non_admin_bypass.reason 仍有效。native_semantic.probe_key 改為 native_semantic_id，依 [M1 表](M1-probes-v1.0.md) 解碼。
- 依 v1.0 L30 先查 MALFORMED，再查完整身分的已消費紀錄或未消費終局，分判 DUPLICATE、LATE。保留每端點 64 筆退休紀錄，活躍與結算中的項目另存。未命中紀錄且符合當前 req_id 但 epoch 錯誤才判 WRONG_EPOCH。其餘錯誤 ID 判 WRONG_REQ_ID，超出歷史不可猜成 LATE。符合身分且在期限內的回覆只消費一次，無效槽位仍有終局。
- [離線檢查器](check_m1_schema.py) 限定目前每行一個純量欄位的格式。六個記憶體內負對照涵蓋型別、賦值、缺欄、payload 指標、PFN 欄名與 tracepoint 指標。它無法判定一般整數欄位執行時是否被填入敏感值，仍需審核發送點。

待七項語意寫入正式規格或其引用附錄，並確認讀取端、測試與審查文件採用相符的欄位和拒因順序，再審查舊版標記。指引更新與同映像 tracefs 驗收分開記錄。
