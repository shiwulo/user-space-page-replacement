# 工作分工與相依性 · 2026-12-14

**M0 3/4 未結案，M1 與正式 B 未驗收。** 最先要取得的是固定整合映像與同建置來源、設定和工具指紋，以及同一開機的 guest 快照。獨立映像的結果只能用來診斷。M2–M4 可平行設計，執行依 [分期計畫](plan-v1.1.md) 逐階段放行。

前置欄列出本表的直接依賴。無前置的工作可以同時進行。Codex 負責整合及工具，agy 負責獨立核對。正式測量欄沿用整合端分工。獨立 guest 的診斷另列。完成審查只表示已交付文件或離線檢查。

## 已完成的平行工作

| ID | 前置 | 負責 | 已交付 |
|---|---|---|---|
| C1 | — | Codex | [ABI 靜態核對與三個負對照](check_m1_schema.py)，9 事件共 81 個欄位出現次數 |
| C2 | — | Codex | [poll 模型與修正方案](poll-review.md)，檢查喚醒、狀態確認與計時器 |
| G1 | — | agy | 01 協定反例、結算與舊版 ABI 七項要求審查 |
| G2 | — | agy | 02 M0 阻塞項及 ID 1–3 的適用窗口 |
| G3 | — | agy | 03 M2–M4 各階段失真案例與控制 |
| G4 | G1 | agy、Codex | 04 查證 sysctl 與統計 fd 兩種啟用路徑 |
| C3 | C1,G1,G2,G4 | Codex | [10 支探針映射、接收邊界與統計活性](evidence-review.md) |
| C4 | G3 | Codex | [M2–M4 設計草案](next-stage-design.md) |
| G5 | C4 | agy、Codex | 05 複核並修訂預算、純背景、熱頁精確率、遺失與配對統計 |

## M0 與 M1 的工作順序

| ID | 前置 | 負責 | 完成條件與現況 |
|---|---|---|---|
| I1 | — | 整合端 | [公開版指紋](i1-fingerprints.md)已核對。待核對受控整合樹與公開樹差異，確認九支 emitter、端點、loader、runner 版本。缺件先補，保存回退映像。待整合證據 |
| I2 | I1 | 整合端 | 凍結 commit、patch、config、vmlinux、映像及工具 SHA，固定 CPU 與開機身分。建置改變要重做受影響項目 |
| A0 | I2 | 整合端 | [候選映像診斷](a0/README.md)完成 81 欄與 18 次 perf 開啟核對。最終映像待 I2 固定後重取。
| A1P | C3,A0 | 整合端、agy | [root 診斷](diagnostic-findings.md)兩個 vCPU 各見 58 次 ID 1，仍缺完整對照。清冊與同建置物件、語意邊及寬探逐一對帳，交代未解析項和正式 fixture，不跨窗補證 |
| R0 | I2 | 整合端 | 對照 ok、bad、off 回歸與逐位元組讀回。[整筆等待模型](wait-budget.md)已驗合成反例。待補全靜默與先答後停證據，保留失敗試次 |
| M0 | A1P,R0 | 整合端、獨立審查 | 依 [M0 合約](../docs/M0-v1.1-contract.md) 四項逐項結案。不能從 3/4 猜定所缺項 |
| O1 | C1,C3,A0 | 整合端 | [獨立 A1 附掛紀錄](diagnostic-findings.md)已核對 32 列。仍須同版 ABI、32 條 link、逐 CPU 陽性與缺掛及早關負對照。保存全窗健康和卸載結果 |
| E1 | I2,O1 | 整合端、Codex | [單次中止紀錄](diagnostic-findings.md)已核對 LATE，未取得有效 S1。診斷正常 B 的 ESTALE。逐筆比對回覆內容、接收原因與有效期限，排除重送或延長等待混淆。必要修正回 I1 重建 |
| F0 | G2,C3 | Codex、agy | [九組測試窗草案](M1-fixtures.md)及[摘要檢查器](F0-offline.md)已完成合成測試。待鎖定 root、leaf、微型選頁、rmap、shadow/refault、debugfs、壓力及背景各窗的觸發與對照規格。待確認實際可觸發 |
| F1 | M0,O1,E1,F0 | 整合端 | 同映像各窗重建等價負載，依 A1 → B → A2 取獨立 S0/S1，逐筆驗 Eq1–3、等待、零判讀、端點靜止與排空 |
| F1m | M0,O1,E1,F0 | 整合端 | 小目標驗同頁隔離、實收、交換 PTE、讀回及 refault。單頁診斷不能代替正常 B 佔比 |
| F4 | M0,O1,F0 | 整合端 | memory.max 與 kswapd 分窗，保留混入、未觸發、觸頂窗及所有分母，驗正進展和零 RPC 等待 |
| M1 | F1,F1m,F4 | 整合端、獨立審查 | 依 [共同設計](M1-joint-design.md) 核對原生陽性、必驗零、matched、實收、備援及 NORMAL 上限。佔比須達 1%。不足先提有界多輪或批次方案並重驗 |

A1P 是寬探對帳，F1 的 A1 才是正式對照窗。O1、E1 可先做診斷。各 fixture 可在離線並行準備，同一 guest 的測量窗依序隔離，不同映像不得拼接。

## 後續介面與分期放行

| ID | 前置 | 負責 | 完成條件與現況 |
|---|---|---|---|
| D1 | C2,G1 | Codex、agy | [容量草案](candidate-sync.md)與有限模型已核對。候選 FIFO 同限槽數與位元組，預留 DELTA，單筆也設限。完整快照裝不下即降級。暫態衝突採有限退避。待壓力驗證 |
| D2 | D1 | Codex、agy | [同步模型](check_sync_model.py)已跑有限案例。BIND／RESYNC 同步回發布結果。READY 核對活躍 session、epoch 和已發布快照版本，單次生效才重置退避。無有效清冊跳過 PICK，零 RPC 等待 |
| D3 | G1 | Codex、agy | [結果帳務草案](result-accounting.md)已核對。BIND 後先讀狀態。提交前跳過無 RESULT。定案時按 endpoint 分配序號，舊 session 結果不得交新連線。分列已讀、排隊、在途與核心丟失。持久游標與高水位間的缺口不可覆寫，跨 incarnation 連續性未知 |
| D4 | D2,D3 | Codex、agy | [有界回覆模型](check_result_model.py)已跑有限案例。限制回覆筆數及編碼長度，逐頁核對身分及世代。按實收計剩餘量，防無號下溢。驗證斷線與重連交錯，64 筆請求歷史不保證可重播 RESULT |
| D5 | C3 | Codex、agy | [遷移草案](M1-abi-migration.md)已核對。待遷移舊版七項語意、審查欄名與拒因順序後再標記舊版。另審既有 PR 的開檔旗標、階段與文件差異，不自動合併 |
| M2 | M1,G5 | 整合端、agy | 失效、撤銷、候選重用、逾時、備援、雙壓力與讀回實測。未執行 |
| M3 | M2,G5 | 整合端、agy | 配對重播比較隨機與冷頁，分報即時取樣能力、未知與遺失。未執行 |
| M4 | M3,G5 | 整合端、agy | 試前凍結矩陣、種子、排除、指標、區間及回退。完成配對試驗與重現資料。未執行 |

D1–D4 是後續 /dev/upager 提案，不追加至 M1 門檻。各批次依證據種類送至審查分支，程式檢查、模型結果、設計文件與實機結論分開提交。實測缺件時保留待驗狀態。


## 獨立 userspace 策略原型

在 [userspace-policy 的 P1–P10 工作計畫](https://github.com/shiwulo/user-space-page-replacement/blob/1e5eabcc92f827252e546649482161b90fc72670/experiments/mglru-userspace/review/work-plan.md) 分別追蹤批次排序、active 降級、相鄰兩輪身分對應、匿名與檔案比例及壓力前預選。每次 guest 測量的適用範圍、失敗窗與摘要指紋收錄於[批次實驗紀錄](https://github.com/shiwulo/user-space-page-replacement/blob/1e5eabcc92f827252e546649482161b90fc72670/experiments/mglru-userspace/review/batch-experiments.md)。

截至該版本，非 root cgroup 的指定 writer 可讓 daemon 選匿名與乾淨檔案基頁。單節點、MGLRU 關閉的獨立 guest 另外測了降低 memory.max、配置觸頂及 kswapd 的乾淨檔案頁預選，逐頁對照偏移與駐留。清單用完時仍由核心維持進展。一般系統壓力、長時間運作、多節點、髒頁與大頁的替換政策仍待驗證。

常駐 upager-policyd 由目標 cgroup 外獨立運行。冷頁優先和隨機策略各經三輪 memory.max 測試，實收合計分別為 2,350 與 2,348 頁。含既有案例共 19 次開機、53 案通過。控制端每輪先等待刷新，連續壓力下的交接空窗與原生備援佔比仍待測量。

後續雙槽交接與匿名頁試驗另用獨立映像。乾淨檔案頁三輪降限時，暫停 daemon 可量出 2,484 頁原生實收。匿名頁則分列換出提交與真正實收，單次降限內由 daemon 再選乾淨 swap cache。退役完成通知版本八窗各實收 576–585 頁，皆與預選實收一致，其中一窗仍另有 32 頁原生掃描。這些數字僅適用該單節點 guest。

同窗檔案頁試驗以兩份遮罩預先指定降級及可回收的子集。全選與交錯半選分別轉交 1536 與 768 頁，各實收 267 頁。兩組的缺頁位置均吻合第二份清單的前 267 項。此結果依賴單節點傳統 LRU、乾淨檔案頁與預先授權。活躍匿名頁八個策略窗各送出 4096 頁，其中 3552 頁留在 swap cache，實收 544 頁皆來自原生路徑。待驗同窗再選。

這些結果不修改 M0–M4 門檻。正式 B 仍未驗收，不把獨立映像結果拼入正式測量。
