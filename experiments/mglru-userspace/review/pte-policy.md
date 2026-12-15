# 以映射存取位元驅動使用者空間選頁

這份操作說明適用於獨立 KVM 診斷。兩個同層 cgroup 各有一個工作程序和一個位於壓力域外的 daemon。每個 daemon 根據自己獲授權的映射取樣，決定四類頁的取用順序、掃描量、匿名與檔案比例，以及兩類活躍頁的降級量。核心仍建立候選、檢查資格、執行隔離與回收，並在無法使用票券時走原生回收。未覆蓋未登記程序及所有背景路徑。

## 重跑雙向壓力窗

從實驗分支的儲存庫根目錄執行。先將 KERNEL 設為同版實驗核心的 x86-64 bzImage，BUSYBOX 設為靜態 BusyBox。主機需要 KVM、QEMU、靜態 C 工具鏈與 Python 3。runner 會建立一次性 guest 磁碟與獨立的 batch-run 目錄。不要在主機直接啟動 guest 內的工作負載。

```bash
s=experiments/mglru-userspace/source
"$s/run-batch-guest.sh" qd-direct-lanes0
"$s/run-batch-guest.sh" qd-direct-lanes1
```

方向數字指定最後一輪讀取較多檔案頁的一側，與鎖槽編號無關。使用每次執行首行列出的目錄作為 RUN，SUITE 使用該次案例名稱。

```bash
python3 -B "$s/check_batch_run.py" "$SUITE" "$RUN/serial.raw"
python3 -B "$s/audit_file_prefix.py" "$RUN/serial.raw"
python3 -B "$s/mutate_lock_lanes.py" "$RUN/serial.raw"
```

第一個命令判讀完整窗口。第二個命令供診斷，包含失敗窗。第三個命令只接受已通過的分鎖紀錄，逐一變造欄位以測試拒絕路徑。guest 結束碼為零只能證明程序完成。

## 一張票的資料流程

1. 工作程序登記私有匿名區域及唯讀共享區塊裝置映射。各區域 8192 個基頁。daemon 只繼承對應區域 fd。測試程式另保存實際讀取集合，供事後核對。
2. 每類候選分成四窗，每窗 512 頁。daemon 讀取相對匿名位置及檔案頁索引和取樣時的 PTE young 位元。排除已存取頁，每窗選 384 頁。首個活躍窗另保留前 64 格。無法滿額時不提交。
3. 檔案熱度使用這次有標記且前次沒有標記的非活躍候選數。至少 96 頁時，掃描比例為 75%，匿名比例為 25%。其餘為 100% 和 12%。位元本身不提供時間戳，候選替換會影響差集。
4. 同時存活的兩張命令 87 票各使用一把鎖。提交和退役等控制操作固定依序取兩把鎖。掃描預留及完成只取對應鎖。取鎖後重新核對目前票的槽位，鎖槽不受 cgroup 編號或開啟順序保證。
5. 每次壓力前有三次閒置票輪替。末代兩個寫入者在固定 memory.max 下分別配置 896 頁。驗證同時核對票內逐列取用、四類端點位置、原生計數、兩張票的鎖槽及資料讀回。配置間隔重疊不能證明兩個核心臨界區同時執行。

各次通過與失敗結果見 [批次試驗](batch-experiments.md) 第 314 組起。這些記錄不作為 M1 正式驗收。

## 重複讀取和輪次更新

若負載反覆讀取同一批頁，累積位元的差集無法區分未再讀取與反覆讀取。可在實驗 guest 重跑 qd-direct-rearm0 及 qd-direct-rearm1，使用者空間政策以每輪的在場 PTE 存取位元計算熱度。

- 工作程序登記兩區後由原 mm 明確授權命令 96。測試 daemon 只拿到該區域描述符，使用 --range-epoch 1 和 --lock-tries 0。
- 每次提交後呼叫命令 97，再發布當輪就緒訊號。核心在兩段各最多 8192 個基頁的範圍內檢查普通在場 PTE，清除 young 並要求刷新對應位址轉譯。保留 folio 的 referenced 與 young 狀態。x86 可將大範圍刷新擴大到整個 mm。遇到部分走訪失敗或結果複製失敗，先前清除的位元不會還原。
- 匿名登記只綁定 mm 與數值區間，無法保證 VMA 從未被替換。檔案區另驗同一檔案物件與起始頁索引。THP 關閉。測試用同步點讓工作程序在取樣及清除期間暫停，連續執行中的程序可能在兩步之間讀取頁面。
- qd-direct-renew 使用另一種實驗對照。測試控制程序開啟 guest 工作者的 clear_refs，將可寫 fd 交給 daemon。此法涉及整個 mm，fd 與區域配對由測試控制程序負責。qd-direct-flush 在其後對登記區間另要求刷新。這兩種對照都不應用在未隔離的工作程序。

## 分開讀回

qd-direct-readback0 與 qd-direct-readback1 在壓力結束、上限解除且 daemon 退出後，依序讀回匿名區與檔案區。每一段逐位元組核對後暫停兩個工作程序，控制端重讀 pagemap、mincore 與各組 memory.stat。檢查器對這個固定負載要求匿名階段只有一般缺頁增加，檔案階段的重大缺頁和 workingset_refault_file 增量各自等於原缺頁數。若更換預讀、快取、頁面大小或負載，這些數量關係需要重新驗證。

## 兩輪選頁

qd-direct-window0 與 qd-direct-window1 將 --range-epoch 設為 2。daemon 以匿名登記區的相對頁號與檔案頁索引，分別保留 1024、2048 位元組的上輪取樣。當輪或前一輪在候選中觀察到存取的頁不送入回收或降級遮罩。前輪資料在新票提交和清除成功後替換。熱度、掃描量與四類預算依舊只採計當輪。每窗找不到足額候選時以 ENOSPC 結束。若映射替換，位置歷史不能證明頁面身分延續。

## 重讀前輪的配對測量

以相同核心分別執行 qd-direct-revisit0、qd-direct-return0、qd-direct-revisit1、qd-direct-return1。revisit 只看當輪，return 看兩輪。將四個 runner 輸出目錄交給 `python3 -B "$s/compare_revisit.py" "$A" "$B" "$C" "$D"`。程式重播每窗，核對輸出目錄裡的核心、工作程序、daemon、資料磁碟指紋，同方向逐筆比較候選頁序、取樣、政策參數與各類實取總量。程序與 cgroup 各自核對缺頁，並在完整讀回前單列重讀成本。逐次核心供給上限可不同。保留原始執行目錄才可進行配對。

## 同類跨窗選頁

qd-direct-pool0、qd-direct-pool1 使用 --range-epoch pool，把匿名兩類分別視為 2048 個候選，依提供的順序選 1536 個合格頁。qd-direct-dense0、qd-direct-dense1 使用 --range-epoch all，檔案兩類也這樣選。每類首個活躍窗的前 64 個位置仍保留。這兩個選項均保留前輪取樣，需搭配單次取鎖。命令 98 允許單窗 0 至 512 頁，逐類驗總額後才壓縮，既有命令 94 仍限制每窗 384 頁。合格總量不足時 daemon 回報 ENOSPC，未覆蓋的請求沿用核心備援。

## 壓力期間持續讀取

qd-direct-during0、qd-direct-during1 在同側施壓時持續讀取。qd-direct-watch0、qd-direct-watch1 另要求退役後的 UP_PRE_BG_STOP 全零。這個欄位只涵蓋已記錄的拒絕，仍需核對取鎖失敗、各類實取和實際頁面變化。qd-direct-cap0、qd-direct-cap1 只供負對照，第四輪改填全檔案掃描表。check_direct_cap.py 由主檢查器呼叫，驗證超過檔案上限、退役、額外原生掃描、壓力與讀回，不授予完整覆蓋結論。

## 兩組配額

qd-direct-choice0、qd-direct-choice1 透過命令 98 使用較長的 up_direct_choice。兩個表各自驗證 0 至 512 的掃描預算。daemon 提交全檔案首選表及熱度調整的基本表。掃描時先核對首選的兩類上限與佇列餘量，不足時再核對基本表。兩個選項共用頁面順序和活躍頁政策。不等待使用者空間。舊長度仍只啟用基本表。當首選與基本表在單頁上相同時，僅憑分配結果無法區分。首票另送超額和非零保留欄兩次錯誤請求，驗證核心拒絕。

## 一般選頁與四 vCPU 對照

一般 daemon 用 --range-epoch 2 搭配 --pool-policy adaptive 或 file-first。前者提交一份熱度調整配額，後者另交檔案優先配額。兩者均停用預期失敗的測試請求。以下命令在實驗 guest 內由啟動端執行，CG 指向目標 cgroup，REGION 為工作程序明確授權且傳入的區域描述符，daemon 位於目標組外。仍需實驗核心、已登記映射與足額四類候選。

```bash
/bin/upager-quota --cgroup "$CG" --policy tail-half --direct-long 0 \
  --sample-file 1 --sample-young 1 --anon-percent auto --scan-percent auto \
  --age mapped --region-fd "$REGION" --lock-tries 0 --try-report lane \
  --range-epoch 2 --pool-policy file-first
```

qd-direct-normal0、qd-direct-normal1 在雙 CPU 跑 file-first。四 vCPU 則用 qd-direct-four0、qd-direct-four1 與 qd-direct-spread0、qd-direct-spread1 對照。讀取程序在施壓前移到 CPU 2、3，配置程序留在 CPU 0、1。驗證兩側讀取區間重疊，未測核心函式同時執行時間。以四個輸出目錄執行 `python3 -B "$s/compare_choice.py" "$SPREAD0" "$FOUR0" "$SPREAD1" "$FOUR1"`。

## 退役回饋與兩輪壓力

上述命令亦可把 file-first 改成 `feedback` 或 `feedback-history`。兩者都保留檔案優先表。若前一票退役時確實回收檔案頁，備用表用完整掃描量，匿名比例由當代和前代的非活躍檔案標記數較大者決定。達到 96 頁時取 25%，其餘取 12%。前票無檔案回收時，僅用當代標記，高熱側掃描量回到 75%。熱度與頁面歷史各自依原始取樣更新。

`feedback-history` 於前票有檔案回收時額外排除上上代觀察到的頁。歷史以映射內偏移記錄，不能推論從未進入候選的頁面。測試只涵蓋同一程序和固定映射。

以相同核心、程式與資料跑 qd-direct-second0、qd-direct-extend0、qd-direct-second1、qd-direct-extend1。每份紀錄先用 check_batch_run.py 和 mutate_lock_lanes.py 檢查。audit_file_prefix.py 只適用單輪。四個輸出目錄再一起交給配對檢查器。

```bash
python3 -B "$s/compare_history.py" "$SECOND0" "$EXTEND0" "$SECOND1" "$EXTEND1"
```

配對要求兩輪交換與駐留差額、每代候選順序及取樣、前四票選擇與完整讀回缺頁數相同。第五票遮罩必須不同。若任一方向未對齊，即使單窗都通過也不合併為雙向比較。輸出依序列出第三代重讀與累積完整讀回的次要、主要缺頁數。

## 容量不足時的歷史取捨

feedback-history 先排除本代、前代和上上代的標記。若某類不足 1536 頁，僅從這類原本可選、只因上上代標記被排除的頁面補足。由候選尾端向前補，最後仍由核心依原提案順序消費遮罩。最近兩代及活躍類前 64 個保留位置不參與補選。若仍不足，維持 ENOSPC。這項規則不保證補入的頁面都不會被消費。

用 qd-direct-tight0、qd-direct-tight1 在第四票提交後、配置開始前各多讀一次匿名偏移 1024 至 1279。檢查器根據實際頁序重算可選集合，以歷史、位置排序後再還原 FIFO。要求第五票兩側非活躍匿名類確實需要補選，並核對額外讀取的 256 頁沒有換出。

## 提交後才發生的檔案讀取

`--file-refs 1` 搭配 --pool-policy 時，會驗證提交前讀取 cmd 99 回 EAGAIN，並於退役後讀取兩次。cmd 75 的 referenced 計數維持原意。cmd 99 依 folio_check_references 的判定順序拆分為 VM_LOCKED、反向映射查詢回傳 -1、查詢回傳正值。正值可能包含 folio 層的資訊，無法單憑此計數還原某一次應用程式存取。-1 也無法單獨證明特定鎖競爭。這些是每張票的合計值。

qd-direct-ref0、qd-direct-ref1 在第五票已提交且兩側偏移 1024 仍駐留時，各讀該檔案頁一次。指定側改用 MADV_NORMAL，另一側維持 MADV_RANDOM。完整讀回前兩側都恢復 MADV_RANDOM。僅這個案例要求指定側第五票恰好保留一頁，且必須是該偏移。原有全回收案例繼續拒絕任何保留。

## 由 daemon 預先決定新引用的檔案頁是否升級

一般啟動可用 `--pool-policy feedback-history --file-refs promote`。前票確有檔案回收時，daemon 才送出較長的 up_direct_promote，整張票的非活躍檔案頁共用這個決定。限傳統 LRU。正值查詢原本會保留於非活躍類時改成升級，VM_LOCKED、反向映射無法判定、查無引用及原生升級的結果不變。既有短回覆與雙表長度保持原意。舊核心不接受新長度，沒有自動降級。

qd-direct-rise0、qd-direct-rise1 另用 promote-test 在首票確認錯誤動作及非零保留欄位都被拒絕。qd-direct-stay0、qd-direct-stay1 沿用舊雙表。每個方向的 MADV_NORMAL 側比對偏移 1024 在兩次取樣的頁框與活躍旗標，序列只輸出相同與否。客體內另以 cgroup 活躍檔案頁總量核對淨變化。

```bash
python3 -B "$s/compare_promote.py" "$STAY0" "$RISE0" "$STAY1" "$RISE1"
```

## 核對核心原判與實際改判

搭配 `--file-refs 1` 或 `--file-refs promote` 可加 `--file-actions 1` 讀取 cmd 100。eligible 只計傳統 LRU 查詢為正、完成所有原有升級檢查後原應保持非活躍的檔案頁。promoted 僅計實際依使用者空間指示改判的次數。正值且原本就會升級的頁不計入這兩欄。cmd 99 的長度與語意不變。這些計數僅在票退役且釋放後可讀。

以 qd-direct-native0、qd-direct-override0、qd-direct-native1、qd-direct-override1 的目錄執行同一個 compare_promote.py。native 只表示維持原有引用升級判定，選頁和其他配額仍來自 daemon。兩組都檢查施壓程序未繼承觀察程序的兩段檔案映射起點。

## 兩個群組分布在兩個 NUMA 節點

qd-direct-nodes0 與 qd-direct-nodes1 以 1 GiB 記憶體開機，CPU 0、2 位於節點 0，CPU 1、3 位於節點 1。兩個同層 cgroup 分別配置在節點 0、1，兩個 daemon 各以 --direct-long 指定所屬節點。只有兩張票均為 DIRECT_POOL，才允許不同節點且不同群組的配對。全域仍限兩張票。綁定前後均檢查相容性，第一張票發布前就固定其類型。

每次端點核對兩側 memory.numa_stat 的四類 LRU 位元組數，本節點須等於同群組 memory.stat，另一節點須為零。這些快照不能排除取樣間發生短暫遷移。案例尾碼指定晚讀採用 MADV_NORMAL 的一側。

## 第一個 daemon 退出後繼續消費同伴票

qd-direct-survive0、qd-direct-survive1 沿用雙節點雙群組配置。尾碼為後續留在線上的一側。另一側先啟動，仍以兩側第五票的序號確認實際順序。第四票的兩次配置維持重疊。第五票兩側寫入分開放行，第一側完成後發送 SIGTERM，以 waitid 確認正常退出，取中間快照，確認另一側仍有第五票再放行。報表 point 3 是第一輪終點 1 和第二輪終點 2 之間的快照。兩段各核對 VM 差額、未施壓側不變與每節點四類總量。daemon 在提交後及退役後讀取相同的鎖槽編號。

### 有序重啟的熱度傳遞

監督程序為同一工作負載、同一區域描述符及同一檔案映射建立專用的非阻塞 pipe，兩端預設 close-on-exec。舊程序使用 feedback-history 和 `--save-heat FD` 取得寫端。正常退役退出時只寫一筆 3088 位元組，包含版本、節點、群組 inode 和最近三次成功提交時觀察到的檔案與匿名頁位置聯集。寫入上限為 PIPE_BUF。監督程序須關閉自己的寫端，確認舊程序正常退出，再讓新程序使用 feedback-start 和 `--load-heat FD` 取得讀端。讀取要求完整一筆、版本與節點及群組一致、後續 EOF。兩個程序使用相同本機 ABI。

新程序重新綁定、取得新提案並重新取樣。匯入的位置僅作為首票的低優先候選，缺額仍可從尾端回填。當前取樣的排除規則繼續適用。舊票、頁框、權限、回收量都不跨程序傳遞。這套介面仰賴監督程序保持區域與檔案身分，群組與節點本身無法證明映射未換。未涵蓋非正常退出、任意映射替換、長期儲存或跨機還原。

### 已註冊檔案映射的完整取樣

既有取樣只能按這次提案的位置回傳 young。當第三代讀過的位置在第五代才首次進入提案，原本的重啟交接無法保留這次讀取。新方式需要擁有者在已同意 epoch 重設後再呼叫 UP_PRE_REGION_ALLOW_FILE_MAP（101）。只有註冊映射的 mm 可以授權，生命週期與既有區域描述符相同。原本 UP_PRE_REGION_EPOCH 的大小及回傳內容不變。

UP_PRE_REGION_FILE_EPOCH（102）與原本的 epoch 一樣核對區域及映射起始位置，走訪兩個受控範圍並清除 young。另以同一次 PTE 操作取得檔案區間的位圖。回傳的 first 是檔案起始頁號，1024 位元組依低位元起算，最多涵蓋 8192 頁。只包含已登記的檔案映射，匿名區仍只回傳總數。緩衝區在走訪前配置，完成後釋放。取樣可能與讀取交錯，並無跨頁原子快照。部分走訪或複製失敗時不能假設 young 仍存在。

舊程序在 feedback-history 使用 `--save-file-map FD`。此原型限制 first 為 8 的倍數且不超過 8192，僅支援位圖容納的檔案偏移。每輪比對位元數與檔案 young 總數。只替換交接時的三輪檔案聯集，舊程序本身仍依原提案取樣選頁。新程序沿用同一管線格式與低優先回填規則。日誌含實際取樣位置，只供已授權的隔離客體診斷。
