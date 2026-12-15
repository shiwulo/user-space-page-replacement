# 匿名頁寫入交換區時，讓 daemon 同時指定可立即回收的檔案頁

2026-12-15，Linux 7.0.14 x86-64。核心與 UAPI `96d6ad561`，daemon 和用戶端 `42ecbe7f1`，客體及驗證器 `c2e4f2705`。

**三次 `rescue` 都由 daemon 選出的檔案頁立即釋放 32 頁，300 ms 後再釋放指定的 32 個匿名頁。** 當次直接回收回傳 32。把兩個時間點加在一起才有 64。三次都保留了兩種頁面中剛被讀過的主頁。

## 把冷區前後對調

[客體程式](../source/swap-choice.c#L232)在兩個 256 頁的區域分別建立私有匿名頁及唯讀區塊裝置映射，頁大小 4 KiB。方向 0 的初始冷區是 0–127，方向 1 是 128–255。每 10 ms 讀取兩區各自的熱半部。所有模式都先逐位元組檢查檔案。先導測試沿用[匿名頁對照](swap-choice.md)的三輪額外預熱，第 4 次取樣沒有合格檔案頁，僅送出匿名提名。下表所有模式，包括基準組，都省去那三輪。

daemon 在受壓 cgroup 外，每 250 ms 依 PTE young 更新使用者空間 MGLRU。第 4 次取樣各從 128 個同代冷頁中抽取主批，備用頁另從剩餘 96 頁抽取。固定種子讓工作負載能在不讀 daemon 輸出的情況下，按預定位置重新讀取被選中的頁面。

| 頁種 | 代次 | 主批與備用種子 | 方向 0 的末位與備用頁 | 方向 1 的末位與備用頁 |
| --- | ---: | --- | --- | --- |
| 匿名 | 2 | 159、160 | 101、0 | 229、128 |
| 檔案，完整批 | 1 | 161、162 | 112、1 | 240、129 |

表內是各映射的頁序。檔案頁對應的 ring 槽號需加 8192。第 1100 到 1160 ms 共讀七輪，所有模式都重新讀取匿名末位。第 1200 ms 後設定 `memory.max` 為當時用量加 16 頁，逐頁寫入另一塊匿名區，第一次 max 事件即停。每組獨立啟動 KVM 客體，兩顆 vCPU、768 MiB RAM、256 MiB 交換裝置。方向 0 和 1 各七次，另重跑一次 `rescue1`。

| 模式 | 檔案提名及重新讀取 | 指定檔案頁立即釋放 | 原生掃描及回收各 | 當次回傳 | 方向 0 原生收走熱頁 | 方向 1 原生收走熱頁 |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| base | 僅提名匿名頁 | 0 | 55 | 55 | 0 | 55 |
| full | 32 頁 | 32 | 0 | 32 | 0 | 0 |
| half | 16 頁 | 16 | 25 | 41 | 0 | 25 |
| touch | 32 頁，重讀末位 | 31 | 1 | 32 | 0 | 1 |
| idlefile | 32 頁加備用，未重讀 | 32 | 0 | 32 | 0 | 0 |
| rescue | 32 頁加備用，重讀末位 | 32 | 0 | 32 | 0 | 0 |
| dual | 32 頁加備用，重讀末位和備用 | 31 | 1 | 32 | 0 | 1 |

**限制**　`dual1` 保住第 240、129 頁，但原生回收補取了熱區的第 0 頁。方向 0 的第 0 頁原本是冷頁，因此同樣的原生回收數可能有不同後果。這些數量只描述本次負載，不能保證其他壓力下的損失上限。

15 次都觀察到匿名頁送出 32、當下釋放 0、稍後 DRAIN 釋放 32。交換寫出及重新讀入各 32 頁。逐頁以 pagemap、mincore 比對施壓前、當次回收後、DRAIN 後及讀回後的狀態，另核對 cgroup 計數與完整讀回的內容。部分 `memory.stat` 計數有更新延遲，不能單靠 `swapcached` 推斷哪個頁已釋放。沒有 OOM。

## 哪些函數必須立即回應

| 呼叫位置 | 當下決策及其影響 |
| --- | --- |
| [ub_ring_arm](../../../mm/upager_charge.inc#L173) 與 [ub_ring_pair_snapshot](../../../mm/upager_charge.inc#L134) | 同一個 ring 必須有兩筆提交、兩格可用完成空間及相同取樣序號。驗證冷頁、身分範圍及備用槽，失敗時直接回錯。只在 classic LRU 啟用。 |
| [ub_charge_isolate](../../../mm/upager_charge.inc#L662) | 用 trylock 和映射版本檢查決定是否能隔離。在完整批次的末位發現身分相符的 young 主頁，才查一次已提名的備用頁。若備用頁也熱就略過。每種最多隔離 32 頁。 |
| [ub_ring_to_file](../../../mm/upager_charge.inc#L355) | 先記錄匿名結果及待處理的交換頁。在鎖內核對映射版本變化是否等於本批移除數，另查有效期。檔案處理量取提名數和剩餘需求的較小值，需求先上限 32，再扣除匿名當下實收，最低為零。這項限制適用於第二批。 |
| [ub_ring_reclaim](../../../mm/upager_charge.inc#L745) 與 [shrink_lruvec](../../../mm/vmscan.c#L6204) | 回傳兩批當下實收。達標就離開，否則執行原生掃描。回收執行緒不等待 daemon 補選或 DRAIN。 |
| [try_to_free_mem_cgroup_pages](../../../mm/vmscan.c#L7178) 與 [try_charge_memcg](../../../mm/memcontrol.c#L2489) | 帶回含原生回收的總進度，再查可用額度。15 次均走 `action=margin` 重試，再以 `result=stock` 結束。額度不足時還會依庫存、分配旗標及回收進度決定下一步。 |
| [ub_ring_ioctl](../../../mm/upager_ring.inc#L505) 與 [ub_ring_drain](../../../mm/upager_drain.inc#L122) | 有待處理的成對回覆時，完成佇列還沒清空就回 `-EBUSY`，不消耗提交項目。DRAIN 只處理先前待確認的匿名頁，無法改變先前分配的回傳值。 |

[ub_ring_complete](../../../mm/upager_charge.inc#L405)負責通知。在一次 release 更新公開兩筆 DONE，依序為匿名和檔案。第一批失敗時兩筆回錯，第二批失敗仍保留第一筆成功結果。第二筆只涵蓋實際採用的前段，daemon 撤回其餘提名。推進 `cq_head` 只能證明已回報消費位置。

[介面](../../../include/uapi/linux/upager_batch.h#L849)使用 `UP_RING_ARM_SWAP_FILE`，操作號 136。匿名備用頁可以是槽 0，透過旗標及 DONE 的高位標記區別。檔案備用頁直接記槽號。核心設十秒到期。[daemon](../source/upager-ringd.c#L979)選配 `--swap-file 1..32`，搭配直接匿名模式、批量 32、隨機同分選頁、swappiness 201 及延遲 DRAIN。若缺合格檔案頁或完成額度只夠一筆，仍可單送匿名頁。`--swap-file-spare 1` 只適用於設定 32 頁的檔案批次。這兩項預設關閉。

## 重跑與證據範圍

依 [README](../README.md) 建置實驗核心，設定 `KERNEL`、靜態 `BUSYBOX` 與支援 KVM 的 `QEMU` 絕對路徑，在核心樹根執行。

```bash
set -euo pipefail
umask 077
src="$PWD/experiments/mglru-userspace/source"
export KERNEL BUSYBOX QEMU
cd "$(mktemp -d)"
runs=()
for direction in 0 1
do
    for mode in base full half touch idlefile rescue dual
    do
        log="$mode$direction.log"
        "$src/run-swap-choice.sh" "swap-$mode$direction" | tee "$log"
        runs+=("$(head -1 "$log")")
    done
done
"$src/run-swap-choice.sh" swap-rescue1 | tee repeat.log
runs+=("$(head -1 repeat.log)")
python3 -B "$src/check_swap_file.py" "${runs[@]}"
```

[重播程式](../source/check_swap_file.py)獨立還原亂數提名和逐頁結果。[呼叫鏈檢查](../source/check_swap_trace.py)核對同次開機的 `serial.raw` 和 `kernel.dump`，包括 ARM、匿名隔離、轉到檔案批次、當下回傳、額度分支及 DRAIN。檔案備用切換與第二次 claim 有事件行，該處沒有另外印第二份堆疊。原始紀錄留在私有目錄。

完整矩陣 15 次，舊匿名與一般檔案各 9 次，共 33 個不同開機識別碼。另將同一份 `rescue1` 副本分別改動並重算雜湊，48 組錯誤均遭拒，包括保持總數卻對調 129 與 240 的存留狀態、錯報立即釋放 64 頁及跨開機替換核心記錄。

獨立 KUnit 客體通過 72 項，含 [10 項成對測試](../../../mm/upager_ring_test.inc#L2422)。匿名當下釋放導致第二批縮短或清空，僅在離線與 KUnit 檢查，這 15 次沒有出現。乾淨匯出通過 299 項 Python 測試與四組 C11 ASan、UBSan 測試。核心停用此功能時另編譯 `mm/vmscan.o`。KVM 單次施壓結果不涵蓋整機長時間運行、連續補選或 kswapd。位址換算另見 [TCG 每分鐘切換熱頁](qemu-pebs-minute.md)。
