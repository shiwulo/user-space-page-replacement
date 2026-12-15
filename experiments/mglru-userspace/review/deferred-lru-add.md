# 讀回的檔案頁何時重新進入選頁清單

2026-12-15，Linux 7.0.14，Intel Xeon 674X。**開啟 `upager_lru_rejoin=1` 後，兩次三分鐘測試都辨認出全部 96 次重新載入。每組的 96 個提名槽位與[前次實驗](resident-hot-pages.md)逐輪同序。** 預設關閉此選項。既有的 daemon、負載及使用者介面均未變動。

## 核心 4963577c0 的獨立重跑

2026-12-15，使用 `6f2289159` 匯出的 [TCG 常駐測試](../source/run-resident-guest.sh)。兩次開機各沿用同一個 daemon、owner、ring 和 cgroup 三分鐘。種子 12345，`UPAGER_LOCAL_DRAIN=0`、`UPAGER_LRU_REJOIN=1`。主熱區依序為映射頁 128–255、0–127、128–255。第二映射每輪讀取相反半區的前 8 頁。兩組都以 PTE young 追蹤主映射，僅保護組採用可歸屬的主機 PEBS 命中。這裡沒有開啟[停讀後補選](charge-cooling.md)。

| 組別 | 客體秒數 | 精確且非零的樣本 | 受查 RAM 內 | 傳入客體的頁號與標記組合 | 主熱區損失 | 第二映射指定頁逐輪損失 |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| 只記錄 | 180.046077 | 13,308 | 748 | 65 | 0 | 3、1、1 |
| 保護 | 180.044016 | 12,819 | 738 | 68 | 0 | 0、0、0 |

兩組各在六個主機視窗完成取樣，無遺失、溢位或事件錯誤。daemon 各完成 714 次取樣，在 epoch 15、253、491 提名。每輪實收 32 頁，每組確認 96 次重新載入，最後未入 LRU 頁數均為零。兩份實錄重播後，[逐頁圖](resident-hot-pages.svg)與下方原圖逐位元組相同。這組實驗查核受壓前後的頁面集合與回收結果，逐筆位址與位移另見[九窗測試](qemu-pebs-minute.md)。

## 每分鐘換一次熱區

[常駐負載](../source/access-resident.c)每 60 秒切換反覆讀取的半區，三輪內保留同一個 daemon。另一個映射密集存取相反半區中的 8 頁。每輪先由 daemon 提名 32 頁，再由獨立程序調整 `memory.max` 觸發直接回收。兩組都使用主機 PEBS，第一組只記錄，第二組把可歸屬的命中用於保護。**兩組六輪各實收 32 頁，均未收走主映射熱半區的任何頁面。**

| 客體時間 | 主熱區頁號 | 第二映射的指定頁號 | 只記錄組收走指定頁 | 保護組收走指定頁 | 兩組各自實收 |
| --- | --- | --- | ---: | ---: | ---: |
| 0–60 秒 | 128–255 | 0–7 | 3 | 0 | 32 |
| 60–120 秒 | 0–127 | 128–135 | 1 | 0 | 32 |
| 120–180 秒 | 128–255 | 0–7 | 1 | 0 | 32 |

![兩組三輪共 192 個實收位置，保護組保留指定熱頁](resident-hot-pages.svg)

[繪圖程式](../source/plot_resident.py)用本次兩份讀回前的缺頁遮罩重繪，SVG 與上次逐位元組相同。兩組各完成 714 次取樣，預定 720 格中每輪結算跳過兩格，沒有重新同步。實測時間分別為 180.040667 和 180.043954 秒。每輪首次只看到新熱半區的時間落在 378.529–379.539 ms，提名在 3,647.482–3,655.234 ms 完成。這是固定相位負載的觀測。

| TCG 主機六個視窗 | 只記錄 | 保護 |
| --- | ---: | ---: |
| 精確 IP 樣本 | 13,876 | 12,980 |
| 資料位址非零 | 13,875 | 12,980 |
| 落在受查 RAM 範圍 | 763 | 747 |
| 傳給客體的頁號與標記組合 | 66 | 51 |
| 遺失、溢位、事件錯誤 | 0 | 0 |

[主機程式](../source/host-vcpu-perf.c#L224)會略過範圍外的位址，包括這次的 1 筆零位址。用每次啟動核對過的 RAM 基址換算，2 GiB 是長度。逐位元組反查另見[獨立位址測試](qemu-pebs-minute.md)。以上結果限於受控 TCG 映射，不代表客體原生 PEBS 或任意行程的歸屬能力。

## 已駐留的頁面為何會缺席

讀回內容正確、頁面已駐留，仍可能留在原 CPU 的 `lru_add` 批次。先前兩次長測最後各有 23 頁未通過 `folio_test_lru()`，daemon 各辨認 73 次重新載入。這次[核心](../../../mm/upager_mglru.inc#L323)在第一次判斷失敗時記下檔案相對槽位。成功發布 REFRESH 後，[背景工作](../../../mm/upager_rejoin.inc)要求各 CPU 只處理符合登記條件的待加入頁。下一次取樣重新檢查身分與資格。新身分必須再經過完整觀察間隔才能當成冷頁。

| 提名 epoch | 首次缺席 → 再次取樣 epoch | 只記錄組缺席 → 剩餘 | 保護組缺席 → 剩餘 | 只記錄組工作耗時（ms） | 保護組工作耗時（ms） |
| --- | --- | ---: | ---: | ---: | ---: |
| 15 | 16 → 17 | 19 → 0 | 11 → 0 | 62.445 | 67.457 |
| 253 | 254 → 255 | 18 → 0 | 18 → 0 | 59.139 | 59.255 |
| 491 | 492 → 493 | 18 → 0 | 18 → 0 | 59.006 | 55.351 |

耗時含排程前設定的 50 ms，未設完成期限。每次工作都在 CPU 0 命中一個批次。[驗證器](../source/check_rejoin.py)逐輪核對請求與完成的頁號相同、皆屬該輪實收遮罩，再核對接續三個取樣的未知、新身分、可選頁和累計重新載入數。原頁被回收後可以重用頁框，這些數據不能證明原實體頁框延續。

## 同版對照

舊版和新版長測用了不同核心。另以**同一份核心**、相同執行檔和種子 12345 在 KVM 關閉 PEBS，各跑三輪、每輪 8 秒。[三組對照](../source/check_rejoin_matrix.py)逐輪實收集合相同。缺席數受 CPU 批次時機影響。

| 處理方式 | 辨認重新載入 | 最後缺席 | 背景工作逐輪移動 |
| --- | ---: | ---: | --- |
| 關閉 | 83 | 13 | 無 |
| 啟用 | 96 | 0 | 11、18、18 |
| 啟用，負載先在原 CPU 排空 | 96 | 0 | 無 |

[混合批次測試](../source/regular-rejoin.c)使用另一份唯讀 ext4 磁碟，CPU 0 交錯讀入檔案第 16–23 頁及範圍外第 0、15、24、257 頁。CPU 1 檢查 12 個相異頁框及其 LRU 旗標。完整快照後等待 200 ms，12 頁均未入列。接連兩次 REFRESH 後觀察到以下結果。

| 條件 | 登記的 8 頁入列 | 另外 4 頁入列 | 原 CPU 最後排空後入列 |
| --- | ---: | ---: | ---: |
| 啟用，保留 ring | 8 | 0 | 12 |
| 提早關閉 ring | 8 | 0 | 12 |
| 停用 | 0 | 0 | 12 |
| 啟用，關閉清單診斷 | 8 | 0 | 12 |

12 個頁框在檢查點均維持相同身分。兩組開啟功能和診斷者均只記錄一筆工作，保留 4 頁。提早關閉組在關閉描述符後寫入標記，當下 12 頁仍未入列，之後才出現工作堆疊。此測試未單獨記錄核心最後一次 `ub_ring_release` 的完成時間。另通過 `regular-scope` 和 `regular-live0`，後者實收 32 頁，熱頁損失為零。KUnit 通過 39 項，Python 通過 226 項。

## 哪些結果必須立刻取得

| 呼叫 | 呼叫者接下來的決定 |
| --- | --- |
| [ub_mglru_pte](../../../mm/upager_mglru.inc#L337) → ub_mglru_on_lru | 立即讀布林值。失敗者當次不得入選，背景工作無法改寫已發布的清單 |
| [ub_ring_ioctl](../../../mm/upager_ring.inc#L383) → ub_ring_refresh、ub_rejoin_needed、ub_rejoin_prepare | 檢查刷新結果、命令和缺席數。在區域鎖內嘗試占用唯一工作槽，持有檔案和 memcg 引用。忙碌就略過，後續刷新可再試 |
| [ub_rejoin_submit](../../../mm/upager_rejoin.inc#L120) → queue_delayed_work | 解鎖後排程，立即檢查是否入隊。未入隊就放回引用。ioctl 回傳原刷新結果，無須等待搬移 |
| [ub_rejoin_run](../../../mm/upager_rejoin.inc#L62) → queue_work_on、flush_work | 只有背景協調者在排程成功後等待該 CPU 完成，再檢查位圖以決定是否繼續。等待前已放開 CPU 熱插拔鎖 |
| [upager_lru_rejoin_local](../../../mm/swap.c#L198) | 在本機批次鎖內以 trylock 核對映射、偏移、memcg、節點。全部命中走原生整批入列，部分命中保留其他引用與順序。回傳數用於決定是否已取得首次有效堆疊 |
| daemon 提名、ub_ring_reclaim、shrink_lruvec、try_charge_memcg | 依序需要受理結果、實收遮罩與數量、剩餘目標和配置餘量。這六輪的直接回收均回傳 32，達標即返回。未達標需繼續原生回收。詳見[呼叫清單](userspace-reclaim-returns.md) |

定時器和 ring 喚醒只通知有工作。確認實收仍須讀 DONE。核心的回收執行緒不等待 daemon 或延後加入 LRU 的工作。

開啟 `upager_inventory_trace=1` 後，`pr_info` 至多記錄前 16 筆工作的開始與結束。每筆不超過 32 頁才列相對槽位。首次有效工作離開本機鎖後用 `dump_stack()`。第二序列埠的核心日誌顯示 `mm_percpu_wq`，由外到內可核對 `worker_thread → process_scheduled_works → ub_rejoin_cpu → upager_lru_rejoin_local`。本建置沒有可獨立核對的 `process_one_work` 堆疊框，帶問號的推測框不計。背景協調者與執行工作分屬不同執行緒，以同一請求及完成紀錄連結。

此實驗未覆蓋多個 ring 競爭、CPU 離線、頁面更換或長期鎖衝突下的成功率。全域只保留一筆待處理工作，不保證公平。未變更 same-mm 隔離、M0、M1 或正式 B 的驗收狀態。

## 重跑

依 [README](../README.md) 準備核心、靜態 BusyBox 和 QEMU 的絕對路徑。混合批次需要 `CONFIG_EXT4_FS=y` 與 `CONFIG_PROC_PAGE_MONITOR=y`。本次建置另開啟 LOCKDEP 和 PROVE_LOCKING。主機權限依[取樣說明](qemu-host-pebs.md)設定。在受控主機啟用 `UPAGER_HOST_PERF_SUDO=1` 前須信任這些程式及目錄。

```bash
set -euo pipefail
umask 077
src="$PWD/experiments/mglru-userspace/source"
export KERNEL BUSYBOX QEMU UPAGER_TIE_SEED=12345
cd "$(mktemp -d)"
export UPAGER_LRU_REJOIN=1 UPAGER_LOCAL_DRAIN=0
for arm in shadow protect; do
    "$src/run-resident-guest.sh" minute "host-$arm" | tee "$arm.log"
done
python3 -B "$src/check_resident.py" minute "$(head -1 shadow.log)" "$(head -1 protect.log)"
python3 -B "$src/plot_resident.py" "$(head -1 shadow.log)" "$(head -1 protect.log)" >pages.svg
for pair in 00 10 11; do
    UPAGER_LRU_REJOIN="${pair:0:1}" UPAGER_LOCAL_DRAIN="${pair:1:1}" \
        "$src/run-resident-guest.sh" quick disabled | tee "$pair.log"
done
python3 -B "$src/check_rejoin_matrix.py" quick "$(head -1 00.log)" "$(head -1 10.log)" "$(head -1 11.log)"
for mode in regular-rejoin regular-rejoin-close regular-rejoin-off regular-rejoin-quiet; do
    "$src/run-regular-guest.sh" "$mode"
done
```

三組對照要求停用組實際觀察到缺席，啟用組有三筆非空工作。原生批次若恰好自行排空，就沒有足夠證據完成這項對照。原始日誌保留於實驗主機。兩份長測的 SHA-256 如下。

```text
d56db8898eec6619cd97ba86d418c28e063f5c7bd3923b220ebce02434343937  bzImage
70ae533b854d0b0a8e7ae6b6908e01c213842ce4eb2d127ba076ba8ba152e6f5  upager-ringd
6dac8f683f5996f83b087b02260579935007b9f89e1e8e6b2ee2434e8b22989c  shadow/serial.raw
1508d58ade4a5f69a0da7fe47d84a298efcc7396b81c07ba87fa33fb5b99b85b  shadow/access.dump
2456bf59cdfe20bcfe4cbb6ff0f37e3aabe70c302f40fddb75b6b50479c11f92  shadow/host-perf.log
8c7a3576ddf668f6da131685a37b7104f02d61447047bc0ab185b79aa2bd8ccc  protect/serial.raw
7783be274d1947eef6ba5cf14aafca1f78f8e21c0fe19b6017044c374b6f04c1  protect/access.dump
f3b77afef920f26f6659367bddd4e02f4bf134b84f1bc21ffddaecfdba7cab3c  protect/host-perf.log
```
