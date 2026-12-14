# I1／I2 公開來源與三組指紋的離線核對

固定公開 commit `7913f50afd18ba3f8ec2f6507747a2311662b857`。依[工作計畫](work-plan.md)保留 I1 受控整合差異及 I2 同建置凍結的待辦狀態。以下只核對公開 Git 物件和既有摘要。所有行號均指此 commit。

從包含該 commit 的儲存庫根目錄執行。程式以 Git 讀取固定 commit 的檔案原始位元組，計算 SHA-256，未使用工作樹檔案作為比對輸入。測試僅改記憶體內副本。

```sh
review=experiments/mglru-userspace/review
python3 -B "$review/check_i1.py"
python3 -B "$review/test_i1.py"
```

亦可指定本機儲存庫。檢查器第一個參數為根目錄，測試讀取環境變數 `I1_REPO`。結束碼 0 表示符合下列靜態特徵，1 表示比較有差異，2 表示缺物件或無法解析。即使回傳 0，實際發送、核心執行與計時仍未知。使用不同版本請另建比較，不把此結論沿用到新版本。

## 指紋與來源

| 組別 | 公開紀錄 | 設定 SHA-256 前 12 碼 | 能核對的範圍 |
|---|---|---|---|
| 歷史 M0 | [靜態指紋](M0-v1.1-static-fingerprints.txt) | `7195e971c956` | 兩份補丁、guest.config、mm/upager_lab.inc 與紀錄相符。原始來源未提供 Git HEAD |
| 公開 schema | [來源說明](M1-schema-provenance.md) | `f23d63abbd41` | 直接計算 guest-m1-schema.config、事件標頭和四個候選來源檔 |
| A0 候選 | [摘要](a0/observed.json)與[檔案清單](a0/README.md) | `c9262d7d2ced` | 讀取報告中的設定、開機 ID、擷取檔及四個產物指紋。九個事件名稱與公開宣告一致 |

`git_blob_sha256` 是 Git 所存檔案內容的 SHA-256。其餘輸出分列歷史 M0 與 A0 文件所載值。M0 與 A0 的 bzImage、vmlinux 指紋各異。[root 診斷摘要](diagnostic-findings.md)列出的映像指紋與 A0 相同，無法據此確認開機身分相同。未提供原始二進位與擷取內容，無法在此重算其指紋。不可混用各組的設定、開機 ID 或事件 ID。

公開 `mm/vmscan.c` 原始 SHA-256 以 `72c79d4b3788` 開頭。只在記憶體內移除唯一完整的 `#include <trace/events/upager.h>` 行（第 76 行）後，衍生檔雜湊以 `f2b6b1c5765e` 開頭，與歷史 M0 相符。程式分別輸出原檔及衍生檔指紋，避免把衍生結果當成原檔。

## I1 候選位置與限制

`include/trace/events/upager.h` 的九個 TRACE_EVENT 宣告位於 112、135、182、211、242、271、298、327、350 行。檢查器逐事件列出 `mm/vmscan.c`、`mm/upager_lab.inc`、`mm/memcontrol.c` 和 `mm/workingset.c` 內形如 `trace_<事件名>(` 的文字位置。固定版本在四檔均無直接匹配。此掃描可能命中註解，也可能漏掉包裝巨集、間接呼叫及其他檔案。欄位核對另見 [schema 檢查器](check_m1_schema.py)。

`mm/upager_lab.inc` 第 100 行定義 up_ask，第 156、229 行呼叫。第 112–113 行以 wait_event_timeout 與 msecs_to_jiffies(30) 設定單次等待。[M0 合約](../docs/M0-v1.1-contract.md)第 5 行要求每筆寫入跨輪共享 25 ms 名義預算、實際純等待合計最多 30 ms、首次逾時後停止送出。單次設定值不能用來推定實際等待時間、巢狀回收總額或受控端點是否符合合約。

仍須核對受控整合樹、九個發送位置與編譯路徑、端點、loader、runner、同建置產物和同次開機的原始證據。此檢查不驗收 M0、M1 或正式 B。
