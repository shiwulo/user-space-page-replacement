# I1 整合候選的離線核對

本次檢查既有 G7/G8 候選，不改動實驗樹。它與[公開來源比對](i1-fingerprints.md)
分開。候選的 12 個清單項目逐一重算相符，涵蓋版本標記、兩次提交的差異、
七份核心來源及設定、vmlinux、bzImage。Git HEAD、原始檔、設定和
HEAD~2 到 HEAD 的差異位元組均做核對。這仍缺從零重建與產物重現性證明。

與 A0 清單比對，候選設定、vmlinux 與 bzImage 的 SHA-256 相同，
快速測試的 initrd 不同。解開該 initrd 的 newc 記錄，只在記憶體內核對
init、版本標記、摘要程式、BusyBox 和三個 fixture 執行檔，與該候選的
guest 目錄相符。另算 runner、驗證器與測試來源指紋，這些缺事前固定的
對照值。版本字串不能證明實際開機身分，不能拼接 A0 與此處的執行資料。

## 來源、符號與執行摘要

候選標頭與公開標頭的文字輸出格式有異，依 M1 ABI v1.0 核對的 81 個
欄位均符合。下表行號限於候選來源。符號表示 nm 列出對應
`__tracepoint_` 定義。末欄只加總既有快速測試 EV 摘要列，跨不同模式，
無法當作逐 CPU、逐窗或完整原始追蹤。

| 事件 | 直接呼叫文字位置 | 定義符號 | 摘要計數 |
|---|---|---|---:|
| reclaim_write_begin | mm/upager_lab.inc 141 | 有 | 1 |
| reclaim_write_end | mm/upager_lab.inc 154 | 有 | 1 |
| victim_req_submit | mm/upager_lab.inc 421 | 有 | 6 |
| victim_req_complete | mm/upager_lab.inc 105 | 有 | 6 |
| victim_reply_drop | mm/upager_lab.inc 321 | 有 | 未列 |
| classic_userspace_isolate | mm/upager_lab.inc 555 | 有 | 6 |
| classic_scan_account | mm/vmscan.c 2051 | 有 | 7 |
| native_semantic | mm/upager_semantic.h 30 | 有 | 131847 |
| non_admin_bypass | mm/upager_semantic.h 45 | 有 | 7 |

候選 mm/upager_lab.inc 第 4–5 行指定 25、30 ms，193 行檢查停止與預算，
411–416 行依剩餘量設定期限，428、450、453、456 行涉及計時、停止及累加。
既有摘要僅有一次正常寫入，無法據此獨立重算每次等待或驗全靜默、
先答後停。仍須 R0 原始邊界及 O1 的同開機、同版本觀測和排空證據。
未驗收 M0 或正式 B。

## 重現方式

在 review 目錄使用 Python 3、Git、GNU nm。只讀取本機既有候選，未隨
文件發送候選內容。輸出含本機清單與摘要指紋，應留在受控目錄。

```sh
python3 -B -m unittest test_candidate
python3 -B check_candidate.py "$candidate_root" "$fast_serial"
```

檢查器固定本次清單指紋。遇到別的版本應另作比對。結束碼零只表示
成功產生清冊。缺符號、無文字匹配、缺摘要列三者分開列示。摘要內即使
有正計數也不能取代原始事件、連結生命週期或 ABI 執行期核對。
