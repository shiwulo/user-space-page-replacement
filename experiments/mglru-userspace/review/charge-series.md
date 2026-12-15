# 四批檔案頁在回收途中重新選頁

2026-12-15，Linux 7.0.14 x86-64。核心 `2bc88df81`、使用者空間 `18b2d4534`、客體 `976f611e0`、離線驗證 `99e444069`。這次把[單批原地更換提名](charge-handoff.md)延伸到同一次登記的四批檔案頁。

**熱區變動兩次時，兩個相反方向各收回 128 個使用者指定頁，沒有原生補收。** 冷頁不足的另一組實驗中，允許最後一批只選 31 頁，原生補收從 45 頁減為 1 頁。那 1 頁仍在工作負載碰過的熱區。若要保護所有熱頁，單靠更換這份清單做不到。

## 測量方式

每次開一台 768 MiB、兩顆 vCPU 的 KVM 客體，使用 classic LRU 執行回收。使用者空間 MGLRU 以 PTE young 觀察存取，在同順位中以種子抽選。此處沒有使用 PEBS。相同核心另做了[每分鐘切換熱頁的 TCG 位址驗證](qemu-pebs-minute.md)。

- [工作負載](../source/regular-live.c)從唯讀 ext4 的 514 頁檔案跳過第一頁，映射中間 512 個 4 KiB 頁。方向 0 以低半部為初始冷區，方向 1 對調。整趟共用同一映射、daemon、ring 和受壓 cgroup。daemon 在該 cgroup 外。
- 每 10 ms 讀一次原熱區，共 165 輪。三次 PTE 取樣的 young 數為 512、256、256。第三次之後先登記四批互斥的 32 頁。第 750 ms 左右設定一次 `memory.max`，比當時用量多 16 頁，`memory.swap.max=0`。
- 第 750、1200、1650 ms 左右開始前三次施壓，第四次接在第三次之後。每次逐頁寫入，直到 `mincore` 顯示新增缺頁。施壓端沒有等待 daemon 的提名或完成訊號。第一輪升溫從第 900 ms 開始讀冷區前 128 頁，第二輪從第 1300 ms 開始再讀接下來的 16 頁。各輪排除先前已消失的頁，避免把重新調頁混入熱度。
- 每一步比對 512 位元缺頁遮罩、依提名次序編號的 DONE 位元、核心實收頁數、charge 的返回分支及 cgroup 計數。解除壓力後逐位元組驗證映射、檢查所有已寫入的壓力頁首位元組，並要求映射回到 512 頁駐留。主機還比對 ext4 UUID、`debugfs` 唯讀抽出的完整檔案和原始資料公式，包含首尾保留頁。

## 兩輪重選與競爭

| 模式 | 主要觀察 | 每次開機的使用者實收／原生實收 |
| --- | --- | ---: |
| `plain` | 不加熱、不重選，四批照原順序 | 128／0 |
| `sprint` | 只在測試程式延遲 PEEK 回傳 450 ms。第二批先被取走，舊游標更新得到 `-ESTALE`，整體順序與 plain 相同 | 128／0 |
| `series` | 首批後加熱。種子 12345 新增 112 個熱頁，剩餘 112 個可選頁中重選 96 頁 | 128／0 |
| `follow` | 兩批後再次加熱。種子 12345 再新增 11 個熱頁，其中 7 個仍列在待執行清單。兩個方向都避開全部 7 個，從 69 頁中選出 64 頁 | 128／0 |
| `follow0` 種子 80 | 第二次剛好剩 64 頁，兩批都能選滿 | 128／0 |

上述共 11 次開機，逐批核對 1,408 個實收頁。包含重跑相同種子與改成 67890 的對照。相同種子的順序重現，變更種子後每批的頁面集合都改變。反轉方向時每筆槽位相差 256。這些結果只涵蓋此負載和時序。

## 只剩 63 頁可供兩批選擇

兩方向都使用種子 15。第一次新增 116 個熱頁，第二次新增 13 個。第一次重選有 108 個候選，第二次只有 63 個。一般 `follow` 初測兩方向皆以退出碼 1 失敗，實際缺 162 頁，超過該測試要求的 128 頁。保留原判準，另以 `short` 和 `trim` 重跑並核對不同的因果路徑。下表每列為單次開機數據，兩方向計數相同。

| 模式 | 四次施壓後的累計缺頁 | 四批使用者實收 | 最近存取而跳過 | 縮減名額 | 原生實收 |
| --- | --- | --- | ---: | ---: | ---: |
| `short` 保留原提名 | 32、64、117、162 | 32、32、28、25 | 11 | 0 | 45 |
| `trim` 允許縮短末批 | 32、64、96、128 | 32、32、32、31 | 0 | 1 | 1 |

`short` 第二次重選在 daemon 內得到 `-ENODATA`，沒有發出第二次替換 ioctl。第三次 charge 先實收 28 頁，下一次進入回收時已有 28 頁，再收第四批 25 頁，同次 charge 共返回 53 頁。第四次施壓已無清單可取，原生路徑收了 45 頁。`trim` 則在游標 2 提交 32 加 31 頁，末批 DONE 為 `count=31 reclaimed=0x7fffffff`。最後一次 charge 由 31 個指定頁加 1 個原生頁達到目標。

以最終缺頁遮罩扣掉所有 DONE 實收位置，得到原生補收位置。方向 0 的 45 頁與 1 頁皆在第一次新增熱區，方向 1 全在原熱區。兩次 `trim` 都缺映射第 0 頁，即檔案位移 4096。這是依實際讀取區間分類，無法從位置推斷原生回收當下的 PTE young 值。四次壓力都以駐留數下降為停止條件，總寫入頁數可以不同，不能用這張表推算吞吐量或全機改善比例。

## 哪些回傳值會立刻改變路徑

| 函數或介面 | 呼叫端如何立即使用結果 |
| --- | --- |
| [`ub_ring_peek_at`、`ub_ring_replace_at`](../../../mm/upager_replace.inc) | daemon 取得冷頁圖後才重選。替換成功才採用新的 MGLRU 副本。游標已前進回 `-ESTALE`，在途回 `-EBUSY`，沒有登記回 `-ENOENT`，過期回 `-ETIMEDOUT`。失敗保留原清單的有效狀態。 |
| [`ub_ring_take`、`ub_charge_isolate`](../../../mm/upager_charge.inc) | 能否取得該批、隔離是否成功、哪些頁仍可回收，都影響本次進度。回收執行緒不等 daemon 回覆。 |
| `ub_ring_advance`、`ub_ring_complete` | 前者的布林值決定是否繼續下一批。後者沒有回傳值，但在返回回收端前已處理下一批可見性。使用者稍後讀取 DONE，據以結算成功、拒絕和取消。 |
| [`ub_ring_reclaim` → `shrink_lruvec`](../../../mm/vmscan.c#L6204) | 只累加本次實收。達標可立即返回，未達標繼續計算掃描量。實測有同一次 charge 取兩批以及原生補收兩種情形。 |
| [`try_to_free_mem_cgroup_pages` → `try_charge_memcg`](../../../mm/memcontrol.c#L2489) | 先重算 margin，足夠就重試 charge。若不足，後續進度分支才會用到回收數。本次四批實驗均看到 `action=margin` 及成功記帳。 |

[核心介面](../../../include/uapi/linux/upager_batch.h#L751)以 `seq/index/batches` 定位尚未取走的第一批。PEEK_RUN（130）只檢視 PTE，不清 young，排除先前所有已執行命令中的提名，包含被跳過的頁。REPLACE_RUN（131）必須一次更換完整的剩餘清單並保持各批長度。REPLACE_TRIM（132）允許把最後一批改為 1 至 32 頁。核心先檢查範圍、冷頁資格和重複項，再依序取得 `ub_job_lock` 和 `change_lock`，重查游標與期限。更新沒有重排登記或延長時限。

[daemon](../source/upager-ringd.c)使用 `--file-batches 4 --batch 32 --interval-ms 250 --hold-ms 3000 --max-dones 4`。加上 `--replace-ms 500` 啟用重選，`--replace-rounds 2` 讓下一輪等待成功的 DONE 推進游標。只有 `trim` 加上 `--trim-last 1`。同順位每次抽選使用下一個種子，已選頁不再進入同次重選的下一批。縮短末批後停止重選，縮減的名額另記為 `trimmed`。

## 重現與驗證

使用既有實驗環境的 `KERNEL`、`BUSYBOX`、`QEMU`，在空目錄執行。主機需要 KVM、靜態 C 工具鏈、cpio、mkfs.ext4、debugfs 和 Python 3。將 `src` 指向此版本的 `experiments/mglru-userspace/source` 絕對路徑。以下是 Bash 操作。

```bash
set -euo pipefail
run_case() {
    UPAGER_TIE_SEED="$2" "$src/run-regular-guest.sh" "regular-$1"
}
for mode in series0 sprint0 plain0 series1 sprint1 plain1 series0; do
    run_case "$mode" 12345
done | tee series.log
run_case series0 67890 | tee -a series.log
run_case follow0 12345 | tee -a series.log
run_case follow1 12345 | tee -a series.log
mapfile -t waves < <(grep '^/' series.log)
python3 -B "$src/check_regular_series.py" "${waves[@]}"
run_case follow0 80
for mode in short0 trim0 short1 trim1; do
    run_case "$mode" 15
done | tee shortage.log
mapfile -t scarce < <(grep '^/' shortage.log)
python3 -B "$src/check_regular_short.py" "${scarce[@]}"
```

最終 35 個不同開機 ID 包含上述 15 次、單批競爭 8 次及其他回歸 12 次。所有前後雜湊、核心映像與重播結果都已核對。獨立 KUnit 51 項通過，0 跳過。乾淨匯出的 Python 測試 261 項通過。ASan／UBSan 下 `test-mglru` 30,967 項、`test-ring` 3,743 項、`test-ringd` 3,678 項及 `test-mglru-ties` 均通過。本機另對實錄副本重算雜湊，14 組反例都被拒絕。原始紀錄未上傳。

一般客體核心 SHA-256 為 `c5086a7d5d84e122985ac0400f1fd723a56170bbf927e69889440eef25172f52`。這批資料限單一映射、唯讀檔案的直接回收。尚未驗證多映射別名、跨程序隔離、匿名頁或背景回收的同等行為。
