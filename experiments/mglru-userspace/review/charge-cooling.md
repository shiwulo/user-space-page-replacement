# 停止讀取的檔案頁能否補足最後一批

2026-12-15，Linux 7.0.14 x86-64。核心 `4963577c0`、使用者空間 `888cc8080`、客體和重播工具 `6f2289159`。

[前次測試](charge-series.md)剩 63 頁可供兩批選擇，原生回收補了 1 頁。這次讓其中一小群新熱頁停止被讀取。**再觀察至少 500 ms 後，daemon 能從 15 個候選補足 1 頁。三次開機各由使用者選中並實收全部 128 頁。** 如果提名後重新讀取這群頁，核心在兩個方向都拒收該頁。原生回收仍會補收其他頁，可能碰到熱頁。

## 如何重現缺額

使用 768 MiB、兩顆 vCPU 的 KVM 客體，核心採 classic LRU，使用者空間執行 MGLRU。這組測試只靠 PTE young。每次開機沿用一個 owner、映射、ring、daemon 和受壓 cgroup。daemon 在該 cgroup 外。[工作負載](../source/regular-live.c)映射唯讀 ext4 檔案中間 512 個 4 KiB 頁。映射頁號從 0 開始，頁號 i 對應槽位 8192 + i，檔案位移為 (i + 1) × 4096。方向 0 以頁 0–255 為初始冷區，方向 1 則為 256–511。

1. 每 10 ms 讀一次原熱區。前三次取樣的 young 頁數為 512、256、256。daemon 先送四批各 32 頁。約第 750 ms 設定一次 `memory.max`，比當時用量多 16 頁，並設 `memory.swap.max=0`。第一次施壓收走 32 頁。
2. 第 900 ms 起讀取冷區前 128 頁中仍駐留的 116 頁。除 `steady` 外，第 950 ms 起停讀前 16 個位置。這 16 頁中已有 1 頁在首批被收走，還剩 15 頁。約第 1000 ms，第一次 PEEK 從 108 個冷頁重選餘下三批的 96 頁。啟用觀察的組別隨後清除 116 個已核對的 young 位元。
3. 第 1200 ms 再次施壓。第 1300 ms 起擴大讀取範圍，新增 13 頁。第二次 PEEK 時，兩批需要 64 頁，原有候選只剩 63 頁。daemon 先用這 63 頁，只對缺額從合格的停讀頁中依同順位抽選規則補入 1 頁。
4. `reheat` 在第 1580 ms 起把已停讀的整群駐留頁再讀七輪，負載不知道 daemon 選了哪一頁。約第 1650 ms 第三次施壓，隨後第四次施壓。施壓程序依實際駐留變化停止，不等待 daemon 通知。

## 每次開機的結果

| 模式 | 停讀後的觀察窗 | 新增候選 | 末批提名／使用者實收 | 四批使用者實收 | 原生實收 |
| --- | --- | ---: | ---: | ---: | ---: |
| `rest` 停讀，關閉再觀察 | 無 | 0 | 31／31 | 127 | 1 |
| `steady` 連續讀取 | 500.042–500.059 ms | 0 | 31／31 | 127 | 1 |
| `cool` 停讀 | 500.060–500.069 ms | 15 | 32／32 | 128 | 0 |
| `reheat` 提名後恢復讀取 | 500.070–500.076 ms | 15 | 32／31 | 127 | 1 |

每列各有兩個相反方向，`cool0` 另重跑一次。初始種子 15。前四批使用種子 15–18，第一次重選用 19–21，第二次用 22、23。兩方向最後補入映射頁 1 和 257，檔案位移分別為 8192 和 1056768。重跑 `cool0` 順序相同。三次 `cool` 末批的實收遮罩都是 `0xffffffff`。兩次 `reheat` 都有 `recent=0x80000000`，隔離和實收遮罩皆為 `0x7fffffff`，補入頁在讀回前仍駐留。

九次開機每一步的累計缺頁均為 32、64、96、128。以最終缺頁遮罩扣除所有 DONE 實收位置，六次有原生補收的實錄都指向映射頁 0。方向 0 在後來升溫的區域，方向 1 在原熱區。**原生備援未保證排除剛拒收的補頁。** 驗證器分開判斷補入頁由使用者收回、由原生收回或仍駐留。解除壓力後重讀完整映射、核對壓力頁寫入值和 512 頁駐留數，另用唯讀 debugfs 比對整個磁碟檔案與 UUID。

## 怎樣判定停讀

- [核心介面](../../../include/uapi/linux/upager_batch.h#L780)新增 `UP_RING_COOL_RUN`（133）。第一次成功替換完整清單、至少還有兩批滿額時，daemon 可對該游標發起一次觀察。核心檢查序號、游標、代次、期限和各批長度。[候選集合](../../../mm/upager_replace.inc#L254)要求上次 REFRESH 有資格且未呈 young，第一次 PEEK 已明確看到 young，再排除整份已接受的清單，包含已執行但跳過的提名。無法取得 PTE 鎖時，該次觀察為未知。
- [清除 young 前](../../../mm/upager_replace.inc#L275)重查 VMA、頁框、檔案、索引、memcg、節點、單一映射及可回收條件。核心清位後刷新 TLB，再確認游標仍有效。[傳出結果](../../../mm/upager_ring.inc#L383)失敗或游標競爭時，daemon 棄用此次樣本。已發生的清位無法還原。核心成功掃描後在複製前統計 marked，daemon 另核對舊槽位資格。錯誤路徑的零計數不能證明沒有清位。
- [daemon](../source/upager-ringd.c#L1409)從 ioctl 成功返回後開始單調時鐘計時，到第二次 PEEK 發出前為止。這個下限必須達到 `--cool-ms`，且第二次 PEEK 確認該頁仍冷。時間不足時可以縮短末批，保留原到期時間。[選頁函數](../source/upager_mglru.c#L1093)只在最後一批已有部分候選時補缺額。替換成功才採用新的策略狀態。
- `--cool-ms` 預設關閉。這裡用 `--cool-ms 500 --trim-last 1 --replace-rounds 2 --replace-ms 500 --interval-ms 250 --hold-ms 3000 --batch 32 --file-batches 4 --tie-seed 15 --swappiness 0 --max-dones 4`。其他觀察者也可能清掉 young，因此一次未見 young 無法證明期間完全沒有存取。

## 哪些回傳會立即改變結果

| 呼叫 | 同步決策 |
| --- | --- |
| PEEK、COOL、REPLACE | daemon 只採用有效樣本和成功替換的提名。過期、已在途、游標改變或複製錯誤均不能用作成功證據。回收執行緒不等第二次取樣。 |
| [`ub_ring_take`、`ub_ring_lookup`、`ub_charge_isolate`](../../../mm/upager_charge.inc#L399) | 依序決定有無可取批次、頁面是否仍合格及實際隔離結果。重新變熱的末位在此被排除。 |
| [`ub_ring_advance`、`ub_ring_complete`](../../../mm/upager_charge.inc#L228) | 前者決定能否繼續，後者在返回前處理下一批可見性。DONE 是 daemon 事後結算的通知。 |
| [`ub_ring_reclaim` → `shrink_lruvec`](../../../mm/vmscan.c#L6204) | 依實收累加進度。末批收 32 頁時已達標。只收 31 頁時繼續掃描，本次六次各由原生補足 1 頁。 |
| [`try_to_free_mem_cgroup_pages`](../../../mm/vmscan.c#L7142) → [`try_charge_memcg`](../../../mm/memcontrol.c#L2489) | 36 次請求各為 1 頁，回收目標和返回值均為 32。分配端先檢查 margin，實錄均走 `action=margin` 重試成功。若 margin 不足，後續分支才會用到回收進度。 |

## 重跑九組

依 [README](../README.md) 設定 KERNEL、BUSYBOX、QEMU。將 src 設為本版 source 目錄的絕對路徑。在空目錄使用 Bash、KVM、靜態 C 工具鏈、cpio、mkfs.ext4、debugfs 和 Python 3。

```bash
set -euo pipefail
for mode in rest0 steady0 cool0 rest1 steady1 cool1 cool0 reheat0 reheat1; do
    UPAGER_TIE_SEED=15 "$src/run-regular-guest.sh" "regular-$mode"
done | tee cooling.log
mapfile -t boots < <(grep '^/' cooling.log)
python3 -B "$src/check_regular_cool.py" "${boots[@]}"
```

[重播工具](../source/check_regular_cool.py)依讀取規則和首批缺頁重建停讀頁集合，核對核心清位總數、daemon 遮罩、提名及實際缺頁，並檢查時間和核心事件。另有 35 次舊情境回歸，合計 44 個不同的 KVM 開機 ID，已驗證前後雜湊和客體映像。五次先導未列入最終矩陣。另對實錄副本改值並更新雜湊，23 組反例全被拒絕。

獨立 KUnit 54 項通過、0 跳過。乾淨匯出的 Python 測試通過 270 項。ASan／UBSan 下 `test-mglru` 36,744 項、`test-ring` 4,288 項、`test-ringd` 4,443 項及 `test-mglru-ties` 均通過。一般客體映像 SHA-256 為 `9d68e4e2f971e5aa6ed1c42b7f2ecf2d866bab2ab97707da04efd5b8552483ce`。此結果限單一映射的唯讀檔案與直接回收，未涵蓋匿名頁、背景回收或跨程序隔離。
