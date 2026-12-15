# 匿名頁重新變熱後，daemon 預選哪一頁接替

2026-12-15，Linux 7.0.14 x86-64。核心與 UAPI `485eb802b`，daemon 和用戶端 `d9c4e8cbd`，客體與驗證器 `cf47af4db`。

**主頁重新變熱、備用頁仍冷時，三次都保留主頁，稍後各釋放 32 個指定頁。** 關閉備用頁或兩頁都熱時，各釋放 31 頁。九次直接回收中，使用者提名的頁面在當下均只完成送出，當次回傳的釋放量全由原生回收提供。

## 如何讓頁號可核對

- [測試程式](../source/swap-choice.c)使用兩顆 vCPU、768 MiB RAM、256 MiB 暫存交換裝置及一個唯讀資料裝置。各跑一台獨立 KVM 客體。核心使用 classic LRU，daemon 在受壓 cgroup 外執行使用者空間 MGLRU。此處依 PTE young 選頁，另有使用相同核心映像的 [TCG 每分鐘切換熱頁測試](qemu-pebs-minute.md)。
- 受壓行程建立 256 頁匿名區和 256 頁檔案區。每 10 ms 讀取匿名熱半區與全部檔案頁。方向 0 的初始冷區是 0–127，方向 1 是 128–255。daemon 每 250 ms 更新一次，第 4 次取樣從同代 128 個冷頁中以種子 159 隨機抽 32 個位置。
- 選配 `--swap-spare 1` 預設關閉。[daemon](../source/upager-ringd.c#L951)用種子 160 從同代剩下的 96 頁另抽一頁。同代不足時沿用原提名。兩個方向的末位主頁分別為 101、229，備用頁為 0、128。只可替換末位，最多隔離 32 頁。
- 第 1100 ms 起依模式對指定位置做七輪額外讀取。工作負載使用固定相對頁號 101 和 0，沒有讀取提名結果。第 1200 ms 後控制行程將 `memory.max` 設為當下用量加 16 頁。受壓行程逐頁寫入另一段匿名區，遇到第一次 max 事件即停。daemon 在完成通知後延遲 300 ms 發出 DRAIN。放寬上限後完整讀回匿名區、檔案區及寫入的壓力資料。

## 兩個方向和一次重跑

| 模式 | 重新讀取 | 最後一位 | 送出交換 | 當下釋放 | DRAIN 實收 | 拒收 |
| --- | --- | --- | ---: | ---: | ---: | ---: |
| single | 主頁 | 關閉備援，跳過主頁 | 31 | 0 | 31 | 1 |
| idle | 無 | 收主頁，撤回備用頁 | 32 | 0 | 32 | 0 |
| late | 主頁 | 改收備用頁 | 32 | 0 | 32 | 1 |
| both | 主頁、備用頁 | 兩者都跳過 | 31 | 0 | 31 | 2 |

表中數字為每次開機結果。先各跑兩個方向，再重跑一次 late0。九次都只出現一次 max 事件，沒有 OOM，資料均完整讀回。兩個方向的指定實收集合恰好平移 128 頁。late0 兩次實收頁號完全一致。

[驗證器](../source/check_swap_choice.py)逐位比對獨立重算的提名、完成通知、交換 PTE 和 `mincore`。在這組負載，所有送出頁在直接回收結束時仍在 swap cache，DRAIN 後只保留交換 PTE。DRAIN 前後沒有讀取測試映射。非指定頁的變化另計。

| 開機 | 原生掃描 | 原生實收及直接回傳 | 指定 DRAIN | 受測匿名區額外換出 | 其中已離開快取 | 檔案實收 | 讀回 pswpin |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| single0 | 89 | 40 | 31 | 49 | 0 | 40 | 31 |
| idle0、late0 | 89 | 40 | 32 | 49 | 0 | 40 | 32 |
| both0 | 89 | 40 | 31 | 48 | 0 | 40 | 31 |
| single1、both1 | 89 | 40 | 31 | 0 | 0 | 40 | 31 |
| idle1、late1 | 89 | 40 | 32 | 0 | 0 | 40 | 32 |
| late0 重跑 | 89 | 50 | 32 | 39 | 10 | 40 | 42 |

例如 idle0 的備用頁 0 雖未獲採用，仍被原生路徑換出，留在 swap cache。最後一次 late0 在 DRAIN 前後，受測匿名區有交換 PTE 且仍快取的頁數從 61 降到 29，當時 `memory.stat` 的 `swapcached` 兩次都顯示 249856 bytes。這個總數可能延遲更新。原生計數涵蓋整個 cgroup，額外換出欄只涵蓋受測的 256 頁匿名區。

## 哪些呼叫需要立即回傳

| 呼叫點 | 後續處理 |
| --- | --- |
| [ub_ring_arm](../../../mm/upager_charge.inc#L131) | 同步檢查批次、頁面類別、同一份清單、33 頁相異且都合格。額外提名失敗時不能推進 SQ 或擅自改送普通 ARM。成功僅代表核心已接收。 |
| [ub_ring_lookup](../../../mm/upager_charge.inc#L487) | 立即核對 PTE 與頁框。末位主頁符合登記且變熱時才能查替代位置。缺頁、頁框不符或取鎖失敗均不能據此啟用備援。備用頁也要再查一次。 |
| [ub_ring_reclaim](../../../mm/upager_charge.inc#L637) → [shrink_lruvec](../../../mm/vmscan.c#L6204) | 回傳已釋放的頁數。已送出交換但尚未釋放的頁面貢獻 0，原生掃描繼續。直接回收不能等待 daemon。 |
| [try_to_free_mem_cgroup_pages](../../../mm/vmscan.c#L7177) → [try_charge_memcg](../../../mm/memcontrol.c#L2489) | 回傳原生實收 40 或 50 頁。呼叫端另查實際餘額，九次均走 `action=margin` 重試，結果為 `stock`。 |
| [ub_ring_complete](../../../mm/upager_charge.inc#L304) | 發布 DONE 並喚醒用戶端。切換後第 31 位代表備用頁。以 `UP_RING_ANON_SPARE \| slot` 區分切換到 0 號頁和未切換。 |
| [ub_ring_drain](../../../mm/upager_drain.inc#L122) | 後續獨立的同步操作。依實際送出且尚未釋放的頁號驗證交換項目，回報本次隔離與移除結果。用戶端需讀 DONE.status 和遮罩，不能回填先前直接回收的進度。 |

[核心日誌驗證器](../source/check_swap_trace.py)按開機 ID、受壓行程、daemon、cgroup、序號和可靠堆疊核對 ARM、切換、直接回收、配置重試及 DRAIN。中間的 PTE 檢查依程式碼與輸出推斷，沒有逐頁函式進出紀錄。核心接受不重複的待處理子集，順序可由呼叫者決定。這個 daemon 依原提名順序送出全部有效頁，故實驗另檢查順序。低階用戶端已入隊的錯誤子集會由核心消費，收到空的 `-EINVAL` 完成通知後可以重試。

## 重跑

從核心樹根設定含實驗功能的 `KERNEL`、靜態 `BUSYBOX` 和支援 KVM 的 `QEMU` 絕對路徑。腳本只對拋棄式客體設定限制及交換裝置。

```bash
set -euo pipefail
umask 077
src="$PWD/experiments/mglru-userspace/source"
export KERNEL BUSYBOX QEMU
cd "$(mktemp -d)"
runs=()
for name in single0 idle0 late0 both0 single1 idle1 late1 both1 late0
do
    "$src/run-swap-choice.sh" "swap-$name" | tee "boot-${#runs[@]}.log"
    runs+=("$(head -1 "boot-${#runs[@]}.log")")
done
python3 -B "$src/check_swap_choice.py" "${runs[@]}"
```

核心單元測試 62 項通過，關閉 UPAGER_MGLRU 的 vmscan.o 也編譯成功。從 `33ac3489d` 匯出測試，Python 288 項通過，四組 C11 ASan/UBSan 測試通過。另重跑九次[檔案備用頁](charge-spare.md)對照。修改匿名頁實錄副本並重算雜湊後，37 組錯誤輸入均遭拒絕。此處只驗證單次直接壓力、4 KiB 頁與指定的讀取時序，沒有保證原生回收避開其他熱頁。
