# 同一個 daemon 遇到相隔 100 ms 的兩次直接回收

2026-12-15。Linux 7.0.14 核心 `96d6ad561`，daemon `42ecbe7f1`，兩波測試 `b6f969e4a`。

**當下一波在 100 ms 後到來，把實驗的 DRAIN 計時器從 300 ms 調成 25 ms，第二波就能使用 daemon 的新名單。** 四次短延遲測試都由核心實收 daemon 提名的 64 個不同檔案頁和 64 個不同匿名頁，沒有原生補收。此處維持既有預設值。25 ms 只在這套暫存交換裝置與指定負載上驗證。

## 兩波壓力的控制方式

每次啟動一台 KVM 客體。兩顆 vCPU、768 MiB 記憶體、256 MiB 交換裝置。沿用[成對選頁測試](swap-file.md)的 256 個匿名頁和 256 個唯讀檔案頁，使用同一個 owner、daemon、ring、cgroup 和 `memory.max` 上限。每頁 4 KiB。核心採 classic LRU，使用者空間 MGLRU 每 250 ms 以 PTE young 取樣。這次沒有使用備用頁或刻意重讀末位。

[工作負載](../source/swap-choice.c#L254)逐頁碰觸額外的匿名區，第一波看到 `memory.events max` 從 0 到 1 就停。每 10 ms 繼續讀兩塊映射中固定的熱半區。第二波從上一個寫入位置接續，計數從 1 到 2 才停。兩波之間沒有放寬上限，沒有讀取 daemon 的提名結果。間隔從第一波偵測到 max 事件後算到第二波開始施壓前。短間隔實測 101.178–101.379 ms，長間隔 801.336–801.378 ms。

| 模式 | 開機數 | 目標間隔 | DRAIN 延遲 | 第一波立即回傳 | 第二波立即回傳 | 兩波指定檔案頁實收 | 兩波指定匿名頁稍後實收 | 原生補收 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| burst | 3 | 100 ms | 300 ms | 32 | 48 | 32 | 32 | 48 |
| early | 4 | 100 ms | 25 ms | 32 | 32 | 64 | 64 | 0 |
| paced | 2 | 800 ms | 300 ms | 32 | 32 | 64 | 64 | 0 |

各欄是每次開機的頁數。三組第一波都在第 4 次取樣後採用種子 159、160，分別從兩個 128 頁冷區選 32 頁。第二份清單來自第 5 次取樣，使用種子 161、162，排除已經消失的頁面。每批檔案頁在直接回收中釋放，匿名頁先送出交換，稍後由 DRAIN 釋放。

方向 0 以 0–127 為冷區，方向 1 以 128–255 為冷區。**三次 burst 都額外收走 48 個檔案頁。** 方向 0 的一次全部來自冷區，方向 1 的兩次則都收走原先熱區的 0–47 頁。early 和 paced 的六次測試均保留兩種映射的全部熱頁。所有開機都核對了匿名區、檔案區和壓力區的讀回內容，沒有 OOM。

## 哪些函數決定下一步

1. [rd_after_armed_settled](../source/upager-ringd.c#L1567)發現有尚待確認的匿名頁，就啟動單次計時器。[事件迴圈](../source/upager-ringd.c#L1951)在等待期間暫停接收新取樣。計時器到期後 [rd_step_drain](../source/upager-ringd.c#L1558)檢查 DRAIN 的結果，再恢復取樣。映射版本有變動時，ring 可以立即就緒。
2. [ub_ring_reclaim](../../../mm/upager_charge.inc#L745)必須立即回報這輪實際釋放數。[shrink_lruvec](../../../mm/vmscan.c#L6204)依此判斷是否還需原生掃描。burst 第二波出現 `route=miss gate=empty`，直到分配完成才看見第一波 DRAIN 和新的 ARM。遲來的兩份提名最後逾時取消，皆未計入實收。early 和 paced 的順序皆為第一次 DRAIN、重新取樣、再次 ARM、第二波領取。
3. [try_to_free_mem_cgroup_pages](../../../mm/vmscan.c#L7178)回傳本輪進度，[try_charge_memcg](../../../mm/memcontrol.c#L2489)再查實際剩餘額度。18 次皆走 `action=margin` 後以 `result=stock` 結束。兩波的延後實收都不能補算進先前的直接回傳。

[核心紀錄檢查](../source/check_swap_wave_trace.py)依事件順序、執行緒和 cgroup 比對 `kernel.dump`，首個追蹤點有呼叫堆疊。第二次重走相同追蹤點時以事件行核對，不宣稱另有完整堆疊。[daemon 檢查](../source/check_wave_daemon.py)重建兩次選頁次序與取消結果。[跨波檢查](../source/check_swap_waves.py)在施壓前、第一波後、第二波前後、DRAIN 後和讀回後，核對兩塊映射的逐頁狀態。統計更新可能延遲，核對的是最終掃描與回收總量，另用各階段的 pagemap、mincore 確認各頁去向。

## 重跑

從核心樹根依 [README](../README.md) 設定實驗核心、靜態 BusyBox 和 KVM 啟動程式的絕對路徑。只在獨立客體產生壓力。

```bash
set -euo pipefail
umask 077
src="$PWD/experiments/mglru-userspace/source"
export KERNEL BUSYBOX QEMU
cd "$(mktemp -d)"
runs=()
for mode in burst0 early0 paced0 burst1 early1 paced1 burst1 early1 early0
do
    log=$(mktemp)
    "$src/run-swap-choice.sh" "swap-$mode" | tee "$log"
    runs+=("$(head -1 "$log")")
done
python3 -B "$src/check_swap_waves.py" "${runs[@]}"
```

九次矩陣以原始檔重播，另從完整啟動指令各跑三種模式一次。加上舊成對測試 15 次及匿名測試 9 次，共 36 個不同開機識別碼。重新編譯的工作負載和 daemon 與各次 initramfs 內的執行檔逐位元相符。修改每份紀錄的 13 個條件並更新雜湊，117 個反例均被拒絕。乾淨匯出通過 314 項 Python 測試及四組 C11 ASan、UBSan 測試。核心風格檢查對客體測試程式提出三處 `volatile` 警告，刻意保留這些讀寫以確保編譯器產生實際存取。

這次沒有涵蓋寫入較慢的交換裝置、短於清理延遲的持續壓力，或超過兩波的無限補選。TCG 位址正確性另見[每分鐘切換熱頁](qemu-pebs-minute.md)。
