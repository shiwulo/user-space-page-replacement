# 主提名重新變熱時，改查 daemon 預選的備用頁

2026-12-15，Linux 7.0.14 x86-64。核心與 UAPI `5d106b7bd`，使用者空間 `112b2650b`，客體與驗證器 `02e0daed1`。

**主頁重新變熱、備用頁仍冷時，三次開機都保留主頁，實收 128 個由 daemon 指定的頁面。** 同負載關閉備用頁時，兩個方向各只有 127 個指定頁實收，原生補收 1 頁。兩頁都熱時，核心拒收兩者，仍可由原生補收。這個選項預設關閉。

## 為何只多提一頁

[停讀後補選](charge-cooling.md)能在第二次 PEEK 時補滿名額，但發出提名後頁面還可能再次被讀取。這次讓使用者空間在送出主提名時，同時決定一個有條件的替代位置。回收端不用等 daemon，最多多查一個 PTE。仍只允許 32 個隔離位置。

- [工作負載](../source/regular-live.c)沿用 768 MiB、兩顆 vCPU 的 KVM 客體、唯讀 ext4 檔案、單一映射和同一個受壓 cgroup。核心採 classic LRU，daemon 在 cgroup 外執行 MGLRU。每 250 ms 觀察 PTE young。此組沒有啟用 PEBS。
- 映射中間 512 個 4 KiB 頁，頁號 i 對應槽位 8192 + i、檔案位移 (i + 1) × 4096。方向 0 的初始冷區是 0–255，方向 1 是 256–511。每次開機以一次設定的 `memory.max` 觸發四波直接回收，`memory.swap.max=0`。
- 初始種子 15。前兩波各收 32 頁。第一次 PEEK 觀察到 116 個新近存取頁，重選後開始另一次觀察。第二次 PEEK 前已滿 500 ms，原冷頁可用 63 頁，另有 15 個先前停讀、現在未見 young 的合格頁。兩批需要 64 頁，故只從這 15 頁補最後 1 頁。[選頁函數](../source/upager_mglru.c#L1117)用種子 23 抽主頁，再從剩餘 14 頁以種子 24 抽一個備用頁。兩筆不重複。
- 第二次替換成功後，第 1580 ms 起依固定區間恢復讀取，共七輪。前 8 個位置有 7 頁仍駐留，前 16 個位置有 15 頁仍駐留。工作負載跳過已缺的頁，沒有讀取提名結果。第 1650 ms 左右連續觸發最後兩波壓力。

## 九次開機的對照

數字均為每次開機的結果。兩個方向各跑四種情境，再重跑一次 `partial0`。

| 模式 | 恢復讀取 | 最後一位的實際處理 | 指定實收 | 拒收 | 原生實收 |
| --- | ---: | --- | ---: | ---: | ---: |
| `single` 關閉備援 | 7 頁 | 主頁變熱，跳過 | 127 | 1 | 1 |
| `spare` 開啟備援 | 0 頁 | 收主頁，撤回未用備用頁 | 128 | 0 | 0 |
| `partial` 開啟備援 | 7 頁 | 主頁變熱，改收備用頁 | 128 | 1 | 0 |
| `double` 開啟備援 | 15 頁 | 主頁與備用頁都熱，兩者都跳過 | 127 | 2 | 1 |

| 初始冷區 | 主頁號 | 備用頁號 | 主頁檔案位移 | 備用頁檔案位移 |
| --- | ---: | ---: | ---: | ---: |
| 0–255 | 1 | 12 | 8192 | 53248 |
| 256–511 | 257 | 268 | 1056768 | 1101824 |

四波後的累計缺頁為 32、64、96、128。排除提名前撤換的舊清單，9 × 128 個位置加上 7 個備用提名，共 1,159 個，其中實收 1,148 個、拒收 9 個、未用撤回 2 個。總缺頁 1,152，另 4 頁由原生補收。四次補收都落在映射頁 0，方向 0 屬於後來升溫的區域，方向 1 屬於原熱區。這只說明頁面曾被工作負載讀取，**原生備援沒有承諾排除熱頁**。讀回前確認被替換的主頁仍駐留。解除壓力後逐位元組檢查映射，核對壓力寫入值並確認 512 頁全數駐留。

## 同步回傳與事後通知

| 函數或介面 | 立即影響的決策 |
| --- | --- |
| [`UP_RING_REPLACE_SPARE`](../../../include/uapi/linux/upager_batch.h#L797)（134）與 [`ub_ring_replace_at`](../../../mm/upager_replace.inc#L145) | 新舊待執行批次都須滿額。備用頁須在當次 PEEK 的合格冷頁中，與已執行及新提名的槽位互斥。核心重新核對游標、代次、狀態與期限。成功才更新清單和備用頁，沿用原期限。後續成功替換會取代前一份備援。 |
| [`ub_ring_take`](../../../mm/upager_charge.inc#L401) → [`ub_ring_lookup`](../../../mm/upager_charge.inc#L459) | 取不到相符批次則回傳零進度。只有最後一批第 32 個主提名在初查時呈 young，且頁框、檔案和頁索引相符才切換。取鎖失敗、缺頁、身分不符都不觸發備用。備用頁在相同身分條件下才記錄為最近使用。 |
| [`ub_charge_isolate`](../../../mm/upager_charge.inc#L518) → [`ub_try_to_unmap`](../../../mm/vmscan.c#L1483) | 再檢查映射、代次和隔離資格。解除映射失敗時保留該頁。隔離後不再切換備用頁。 |
| [`ub_ring_reclaim`](../../../mm/upager_charge.inc#L601) → [`shrink_lruvec`](../../../mm/vmscan.c#L6204) | 按實收遮罩計算進度。末批回 32 時已達標，回 31 時繼續原生掃描，本次各補 1 頁。 |
| [`try_to_free_mem_cgroup_pages`](../../../mm/vmscan.c#L7142) → [`try_charge_memcg`](../../../mm/memcontrol.c#L2489) | 九組共 36 次請求各為 1 頁，回收目標與返回值各為 32。分配端先看 margin，全部走 `action=margin` 並以 `charged` 完成。margin 不足時才由後續分支判讀回收進度。 |
| [`ub_ring_advance`、`ub_ring_complete`](../../../mm/upager_charge.inc#L229) | 前者決定下一批是否可取，後者在返回前處理可見性並發布 DONE。daemon 收到通知後才結算，不需要回覆本次回收。 |

[核心追蹤](../../../mm/upager_charge.inc#L726)於啟用 charge 診斷時最多記 16 筆備用決策，第一筆另印出堆疊。七個開啟備援的客體各有一次。從 `asm_exc_page_fault`、`try_charge_memcg`、`try_to_free_mem_cgroup_pages`、`shrink_lruvec` 一路核對到 `ub_ring_reclaim`。堆疊取自最後一批回收端，個別 PTE 判斷則依據當次切換事件、遮罩和最終缺頁。保存的是序列埠核心日誌和堆疊。

[`consume_done_event`](../source/upager_ring.c#L431)只允許成功的滿額末批回報已接受的 `spare_slot`。非零代表已切換，所有遮罩的 bit 31 都屬於備用頁。`double` 有 `used=1`，但實收遮罩是 `0x7fffffff`，最近使用遮罩是 `0x80000000`。[`rd_settle_spare`](../source/upager-ringd.c#L612)另結算主頁的拒收。這解釋了為何一次提名切換可同時出現兩次拒收。

## 重跑

依 [README](../README.md) 設定 KERNEL、BUSYBOX、QEMU 與主機工具，將 src 指向本版 source 的絕對路徑，在空目錄用 Bash 執行。daemon 的 `--spare-last 1` 僅配合 [兩輪重選與冷卻觀察](charge-cooling.md)使用。這版只在普通候選恰好短缺一頁且另有合格備用時才送出新命令。

```bash
set -euo pipefail
for mode in single0 spare0 partial0 double0 single1 spare1 partial1 double1 partial0; do
    UPAGER_TIE_SEED=15 "$src/run-regular-guest.sh" "regular-$mode"
done | tee spares.log
mapfile -t boots < <(grep '^/' spares.log)
python3 -B "$src/check_regular_spare.py" "${boots[@]}"
```

[驗證器](../source/check_regular_spare.py)以首波缺頁重建候選和兩次抽籤，核對每批命令、實收、原生補收位置、charge 分支、堆疊及磁碟內容。另有 44 次回歸，53 個不同開機 ID 的前後雜湊、核心映像及開機封裝內 265 個檔案全部吻合。實錄副本改值後重算雜湊，37 組反例都被拒絕。較早的先導版不列入本表。

獨立 KUnit 58 項通過，0 跳過。乾淨匯出的 Python 測試 277 項通過。C11 ASan／UBSan 下 `test-mglru` 36,885 項、`test-ring` 4,906 項、`test-ringd` 5,509 項和 `test-mglru-ties` 均通過。一般客體核心 SHA-256 為 `6fefcc1e8ccae42b6492d3aef15e5ad7d9162596433f7148d78887307f7d7977`。適用範圍限單一映射的唯讀檔案、特定末位和直接回收。沒有測試匿名頁、背景回收、跨程序隔離或效能改善。
