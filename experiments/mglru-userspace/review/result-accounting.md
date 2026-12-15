# D3／D4　結果交付與有界回覆草案

本提案接續[候選同步](candidate-sync.md)。RESULT 用於 daemon 得知選頁結果。[M1 Eq3](M1-ABI-v1.0.md) 統計的是核心接收的回覆，仍須用同窗端點與外部追蹤資料核對。

## D3　每筆定案結果目前在哪裡

同一 boot_id 和 endpoint_incarnation_id 內，從零開始累計。每筆已提交交易只在定案時配一個 result_seq。以同一把鎖取得一致快照。

```text
finalized_result_seq = delivered_total + dropped_results_total + queued_results_count
```

送出前跳過沒有結果。在途、尚未定案的交易未配號。複製中的結果仍算排隊。只有佇列排空後才可省略最後一項。

| 時點 | 唯一記帳動作 |
|---|---|
| 定案 | 依 endpoint_lock、session_lock 順序完成身分與終局核對、配號和分流。若原 session 仍有效且有空間便入列，否則增加一次 drop。鎖外喚醒對應等待者 |
| read | 每 fd 序列化讀者，鎖內保留隊首，鎖外複製，成功後才移除並記 delivered。EFAULT 時保留原筆。不得讓舊讀者移除新 session 的資料 |
| 最後一次 release | 僅在身分吻合時清除活躍綁定，清掉舊 session 未讀項並等量增加 drop。單次 close 不保證最後引用已釋放 |
| 重啟 | BIND 後首次讀取前先 GET_STATUS。查端點與開機身分、定案序號、排隊、在途、累計讀取和丟失。身分改變或計數倒退標 CONTINUITY_UNKNOWN |

持久化時把結果和缺口一起提交，先同步暫存檔，再原子改名並同步目錄。以完整端點身分、序號與交易去重。若有可信的持久化前綴 P，且 Dp 僅含該前綴中的核心丟失，佇列全在 P 後，則後綴已讀數為下式。

```text
read_after_P = (finalized_result_seq - P) - queued_results_count - (dropped_results_total - Dp)
```

須再扣除前綴外已落盤的讀取才能估算未落盤數。缺少同一邊界的 Dp、存在未知缺口或差值不合法時停止推算。不可把較晚的累計 drop 配給較早的 P。保留未解區間，無重播資料時標記不可還原。64 筆分類歷史不保證能重建 RESULT。

## D4　回覆與剩餘量

1. 先檢查固定標頭與全域長度上限。使用防溢位乘加，比對實際長度和編碼筆數，限制 count 不超過全域上限及請求頁數乘提名倍率。請求相關上限用已確認身分的穩定請求資料核對。格式超限整批拒收，記一次 MALFORMED，不結案或喚醒。
2. 依原 session、交易三元組與期限判定，只能消費一次。同 session 重同步不取消原先合法送出的請求。sync_epoch、slot_epoch、候選 generation 各自核對，view.version 僅用於診斷。新請求仍受 READY 限制。
3. 去重並逐頁重驗身分、世代、cgroup 與可回收性，在所需鎖下隔離，離開 LRU 鎖再回收。記錄跳過原因，只算實際回收，依路徑排除致命訊號合成值。
4. 保留單次終局，發布 complete 與選頁 RESULT。只在實收小於目標時做無號減法。成功隔離後補掃列 NORMAL，選頁路徑未成功列 FAILOVER。補掃不進 RESULT，全部完成後才發 write_end。

## 判讀例

| 條件 | 預期 |
|---|---|
| 目標 10，選頁實收 4 或 12 | 各補 6 或 0。即使補足 10，第一筆 RESULT 仍只報 4 |
| 一筆排隊，複製失敗後 release | 失敗時仍排隊，release 後 drop 加一 |
| P=9、Dp=0，定案至 12，排隊 1，累計 drop 1，另有在途 1 | 後綴已讀 1。在途不計。僅憑總數無法區分第 10 或 11 筆丟失 |
| 舊交易在新 session 綁定後定案 | 舊結果只記一次 drop，不交新讀者。跨端點重建不相減 |
| 上限 8 筆，收到 16 筆 | 整批拒收，原請求仍待有效回覆或逾時 |
| 同 session 同 slot_epoch 的準時回覆跨 RESYNC，目標 4、實收 1 | 逐頁重驗後補 3。同步中的新請求跳過，不產生 RESULT |

[有限模型](check_result_model.py) 枚舉六種操作的六步序列，假設交易已合法提交、兩槽 FIFO、一次重綁身分和原子操作。另驗算缺口、回覆長度及殘餘量。模型未檢查真正的並行鎖、持久化、期限與核心回收。
