# M0 逐筆等待預算離線模型

依據 [M0 合約第 3 項](../docs/M0-v1.1-contract.md)、[等待協定](M1-ABI-v1.0.md)與[先答後停範例](next-stage-design.md)。這是合成事件的判讀測試，無法證明 guest 已採用共用預算、正確計時或完整收集。R0 仍須同建置的受控實測，M0 和正式 B 的進度不變。

在本目錄以 Python 3 標準庫執行。範例產生兩筆合成寫入，第一筆先答兩次再靜默，第二筆全程靜默。

```sh
python3 -B -m unittest -v test_wait_budget
python3 -B -c 'from test_wait_budget import sample, early, silence; import json; print(json.dumps(sample(early(), silence(2))))' |
    python3 -B check_wait_budget.py /dev/stdin
```

## 輸入

單一 JSON 物件含 `model="synthetic-wait-v1"`、`lost=0`、事前指定的正整數 `write_ids` 清單與 `events` 陣列。每列含 `write_id`、`event`、`ts_ns`。所有時間都用同一單調時鐘的整數奈秒。不同寫入可交錯，同一寫入依紀錄順序處理，所有巢狀輪次沿用同一 ID。

| event | 其他欄位與意義 |
|---|---|
| begin | 寫入開始 |
| submit | 每輪唯一正整數 req_id、絕對時間 round_deadline_ns 和 budget_deadline_ns |
| enter | 同一 req_id、arm_ns。時間戳在等待協定第一次檢查之前，arm_ns 表示此刻計畫最多等待多久 |
| leave | 同一 req_id、鎖內決定的 decision_ns、result 取 reply、round_timeout 或 budget_timeout。時間戳是等待者觀察到終局的時刻 |
| end | submitted 與另行記帳的 pure_wait_ns，供核對完整性和加總 |

此格式只涵蓋已送出且循序處理的請求，每次 submit 都要有 enter 和 leave。未送出的 skip 不建請求。實際事件若只有完成時戳、缺等待邊界或鎖內決定時間，無法據此還原。不能把既有 ABI 欄位、單次 LATE 或讀回結果直接當作這套輸入。模型假設清單、遺失數與提交總數可信，無法偵測三者同步漏記。

## 計算與判讀

每筆寫入加總 leave 減 enter，包含喚醒及重新取得鎖的延遲，排除等待以外的派送、回收和 I/O。前兩輪實耗 6 與 10 ms，第三輪最多再設定 9 ms。若第三輪實耗 12 ms，總計 28 ms。合法設定 9 ms 後因排程超時仍可能符合上限，設定 12 ms 已違反名義預算。兩個截止點取早者，同時到期記 budget_timeout。鎖內決定早於截止才可接受回覆，觀察終局的時間可更晚。首次逾時或耗盡 25 ms 後均不得重送。

輸出逐筆列出問題與請求 ID，整筆問題的請求 ID 為 null。max_complete_wait_ns 僅取完整寫入，failing_ids 保存所有已確認違規的寫入。30 ms 整仍在上限內，多 1 ns 就超限。已有決定且無須等待時可設 arm_ns 為零。缺事件、時序矛盾或身分無法配對列 unknown，零提交列 unexercised。結束碼 0 表示完整模型內各筆一致，1 表示有違規，2 表示輸入不完整或未觸發。若同時存在未知與違規，仍輸出已知違規並回傳 2。

全靜默模型只模擬首次等待逾時，無從證明後續多頁回收發生、daemon 全程就緒或實際巢狀路徑已觸發。正式測量仍需原始時戳、建置、事件健康及工作負載證據。
