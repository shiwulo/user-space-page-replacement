# 原生 MGLRU 的即時回傳與客體核心日誌

**核心必須立即知道可掃多少、這趟有沒有進展、是否該停，以及實際釋放多少頁。** 2026-12-15 的三個 KVM 客體在 `memory.reclaim` 觸發的檔案頁掃描中，合計記錄 226 次預算計算、203 次驅逐呼叫和 2 次停止判斷。每筆記錄皆有相同序號的 debugfs 和核心日誌輸出，沒有遺失。這些開機由核心內建 MGLRU 選頁。[使用者空間指定 victim 的壓力測試](host-pebs-selection.md)另行開機。

## 分支證據

每個客體有四次寫入。表中第一次請求以外的三次各請求 128 頁。測試開啟 `upager_scan=path`，只用非 root 的單一葉節點 cgroup，swappiness 為 0。每次都依 `pgscan_proactive`、`pgsteal_proactive`、讀回前消失頁數和全區資料逐位元組讀回比對，direct 和 kswapd 計數均為 0。

| 檔案頁數 | 第一次請求 | 預算計算 | 右移後為 0 | 驅逐呼叫 | 停止判斷 | 外層回傳 | 實收頁數 |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 8192 | 128 | 60 | 0 | 60 | 0 | 60 | 672 |
| 2048 | 128 | 84 | 23 | 61 | 0 | 84 | 599 |
| 8192 | 768 | 82 | 0 | 82 | 2 | 80 | 1235 |

在 2048 頁組，序號 1 的預算為 0，驅逐和停止判斷都沒有執行。在提高請求量的組別，序號 7、15 的預算分別為 126、122，該輪進度都是 64。兩次 `should_abort_scan()` 都實際回傳 false，下一圈繼續。最終 80 趟外層呼叫才回傳。三組共 2506 頁，`sort_folio()` 和 `isolate_folio()` 的實際呼叫次數各為 2506，沒有遇到需重排或略過的頁。各組重複讀到的起始 type 都為 file，未觸發 alternate type。

同一映像另重跑 [off、on、drop](native-scan-observation.md)。各實收 672 頁，off 零紀錄，on 保留 60 筆，drop 僅保留第 1 筆並報告 59 筆丟棄。故意丟棄的組別只驗計數與保留上限。

## 哪些結果不能延後

| 位置 | 呼叫端如何立即使用 | 本次可以確認的範圍 |
| --- | --- | --- |
| `get_nr_to_scan()` | 正值才進入驅逐，0 結束該趟，負值另要求輪轉 | 右移得到正值或零。保護、離線和 aging 的其他回傳仍只有程式依據 |
| `up_choose()`、`get_type_to_scan()`、`get_tier_idx()` | 已交付候選才略過原生選頁，否則立刻決定先掃的類別與可掃層級 | 未啟用顯式請求者。203 次驅逐中 up_choose 都回 0，初始類別均為 file，tier 均為 3 |
| `scan_folios()`、`isolate_folios()` | 前者在隔離成功或耗盡 folio 額度時回傳掃過的頁數。否則即使掃過也回 0，外層會在政策允許時嘗試另一類別 | 本次沒有嘗試第二類別 |
| `sort_folio()`、`isolate_folio()` | 重排成功則略過隔離，隔離成功才加入回收清單 | 觀察到未重排且成功隔離。記錄區分 folio 次數及基礎頁數 |
| `evict_folios()` | 取 `up_choose()` 或 `isolate_folios()` 回傳的 raw 加上 advanced，若 forced 則歸零。零進度停止，非零進度累加，達到預算即退出 | 203 次 advanced 與 forced 皆為 0，未遇到 no_progress。實收另取 `sc->nr_reclaimed` 差值 |
| `should_abort_scan()` | 只在仍有預算且已有進展時判斷要不要繼續 | 兩次實際回 false。其餘內圈在更早分支已決定退出。沒有測試 root 或 kswapd 的 true 分支 |
| `try_to_shrink_lruvec()` | 回傳 true 時，`lru_gen_shrink_lruvec()` 將 memcg 輪轉至年輕組。另一路 `shrink_one()` 還會考慮 online、大小及所在區段 | 三組均由前者呼叫，共 224 次外層回傳皆為 false，未覆蓋 true |
| `try_to_free_mem_cgroup_pages()` | 主動回收寫入會累計回傳量，決定下次請求與重試。charge 還會看餘額及 stock | 原生主動回收僅核對寫入結果和總帳。另在[使用者選頁的 memory.max 測試](host-pebs-selection.md#同一次開機的核心回傳與呼叫堆疊)實測 12 次，各回傳 32 頁 |
| `UP_RING_CHECK_SCOPE`、`up_ring_refresh()`、`upm_select_seeded()` | daemon 在使用正命中及提交前，必須即時核對登記、清單和候選 | [獨立的身分與配對測試](host-pebs-selection.md)驗了失效、同頁號的世代變更及選頁結果 |
| `ub_ring_take()`、`ub_charge_isolate()`、`ub_try_to_unmap()`、`ub_ring_reclaim()` | 立即決定可否領批、跳過哪幾頁、是否保留及原生回收要補多少 | 配對測試驗最終遮罩與實收。這份原生掃描日誌不涵蓋這些函式內部的全部分支 |

**核心必須在回傳實收前完成 DONE 發布。** [`ub_ring_complete()`](../../../mm/upager_charge.inc) 先寫結果，發布 CQ tail 與 phase 並喚醒等待者。daemon 可稍後讀取 DONE，配合取樣統計、掃描摘要和 refault 回饋更新後續批次。頁表、引用、LRU 串列與回收帳務仍要在核心指定的時點完成。完整靜態清單見[原生 MGLRU](mglru-call-contracts.md)及[使用者選頁回傳值](userspace-reclaim-returns.md)。

## 未領批時的對照

[一般檔案的固定時間測試](regular-file-reclaim.md)在其他客體使用 classic LRU，另驗沒有可領批次的路徑。兩次停用 daemon 的開機各觀察到 10 次 `gate=empty take=0`，ring 回零，原生回收持續到配置端收到 55 頁。當次目標均為 32 頁。此處沒有把掃描預算當作實收數。

## 核心日誌與重跑

[核心插點](../../../mm/vmscan.c)在實際呼叫處收集回傳與呼叫者名稱。[記錄器](../../../mm/upager_scan.inc)使用預先配置的 256 個位置，回收時沒有額外的等待或列印。首次完整讀取 debugfs 時，以 `pr_info` 將至多 128 條詳細結果送入 kernel log。[客體腳本](../source/batch-init)從 `dmesg` 擷取 `vmscan: UP_SCAN_PATH`，去除前綴後與 debugfs 摘要一起保存在 `serial.raw`。這是執行路徑的日誌傾印，未產生當機記憶體映像。布林值用 0 或 1 表示，尚未取得結果或略過的項目用 −1。預算的 −1 本身則是合法回傳。未觸發的分支保留為未驗證。

依 [README](../README.md) 設定 KERNEL、BUSYBOX 和 QEMU 後，在核心樹根執行。每次第一行會顯示實驗目錄。[逐筆驗證器](../source/check_native_path.py)拒絕缺行、順序錯置、提前回傳矛盾、未預期的遺失及錯誤帳務。

```bash
set -euo pipefail
umask 077
src="$PWD/experiments/mglru-userspace/source"
export KERNEL BUSYBOX QEMU
cd "$(mktemp -d)"
UPAGER_PATH_PAGES=8192 UPAGER_PATH_FIRST=128 "$src/run-batch-guest.sh" access-scan-path
UPAGER_PATH_PAGES=2048 UPAGER_PATH_FIRST=128 "$src/run-batch-guest.sh" access-scan-path
UPAGER_PATH_PAGES=8192 UPAGER_PATH_FIRST=768 "$src/run-batch-guest.sh" access-scan-path
```

核心 `f9ea5d45a`，驗證器 `f7f387de8`。第一行為 bzImage，後三行依表格順序列出 `serial.raw` 的 SHA-256。

```text
a0e03f55a3c043f0d6730263058fdae9a1384ef72502afa9d3b4d4489ed3830e
6687185e82ed05d9d626fd2f76b175866accd062e02f4391e585f4319f72ba14
2edeef62b38d78af41be6e7fd2e5b383e9e9cbd181df02695ef55a8571166b3f
ccd8fa44d02be2f4449fd6f8c7fe51ac9ffd998cf086d8d84c0733d68870fcf0
```

## 單頁與連續映射的回傳路徑

2026-12-15，`6f8b1f5bf`，另兩次 Linux 7.0.14 KVM 開機。**`lru_gen_look_around()` 回傳 true 時，可能只清除了當前 PTE 的 young 位元。** [呼叫端](../../../mm/rmap.c#L973)必須立刻用此結果累計 referenced，不能將 true 解讀為鄰頁數。

兩組在獨立非 root cgroup 使用 8,192 個 4 KiB 檔案頁。先逐頁讀取以控制預讀，再對 owner 的映射執行 `MADV_NORMAL`，在 owner 休眠時進行四次各請求 128 頁的 `memory.reclaim`。分割組用交錯的 `MADV_DONTDUMP` 製造單頁 VMA，於 fork 前及恢復一般存取建議後核對每個 VMA 邊界、權限及映射偏移。兩組都在讀回前切換原生 MGLRU 關閉再開啟，逐頁核對切換前、關閉時及恢復後的 `mincore` 位元相同。最後逐位元組驗證 32 MiB，均恢復 8,192 頁駐留。

| 路徑與帳務 | 連續 1 個 VMA | 單頁 8,192 個 VMA |
| --- | ---: | ---: |
| 掃描及成功隔離的基礎頁次數 | 1,162 | 8,854 |
| 目標 young 未命中，回 false | 652 | 662 |
| 單頁範圍直接回 true | 0 | 8,192 |
| 進入鄰頁掃描再回 true | 510 | 0 |
| 掃描中額外清除 young 的 PTE 次數 | 654 | 0 |
| 實收頁數及讀回前消失頁數 | 652 | 662 |
| 關閉時移出世代、恢復時移入世代，各自成功次數 | 7,540 | 7,530 |
| 掃描記錄數 | 68 | 193 |

隔離、查詢與清除 young 均按發生次數統計，同一頁可再次被掃到。這兩次受控實驗的 false 次數與實收量相等，不能據此斷言任一頁回 false 就一定能回收。兩組的 direct、kswapd、其他 cgroup、複合頁、切換失敗、鎖競爭和特殊 VMA 計數均為 0。鎖競爭及特殊 VMA 的提早回傳尚未實測。

### 哪些回傳立即決定下一步

- [`lru_gen_add_folio()` 和 `lru_gen_del_folio()`](../../../include/linux/mm_inline.h#L254) 會同步更新旗標、串列及頁數。通用 `lruvec_*` 包裝函式用布林值決定是否繼續走傳統 LRU。這次只計 [`isolate_folio()`](../../../mm/vmscan.c#L4809)、[`fill_evictable()`](../../../mm/vmscan.c#L5497) 和 [`drain_evictable()`](../../../mm/vmscan.c#L5526) 直接呼叫的結果。三處用成功值做一致性警告，未量測通用包裝函式的所有 fallback。
- [`lru_gen_look_around()`](../../../mm/vmscan.c#L4501) 在頁表鎖下執行。`folio_referenced_one()` 當場累計結果，再供 `folio_check_references()` 決定保留、啟用或繼續嘗試回收。鄰頁統計可延後讀取。
- 單頁組序號 133 的 [`evict_folios()`](../../../mm/vmscan.c#L4991) 有 `raw=2 advanced=1 forced=1`，回傳進度為 0，當輪 `no_progress`，實收也是 0。序號 134 的預算右移為 0，沒有呼叫驅逐。序號 135、136 的 [`try_to_inc_max_seq()`](../../../mm/vmscan.c#L5167) 成功，世代由 3 變 4 再到 5，`get_nr_to_scan()` 各回 −1，`try_to_shrink_lruvec()` 各回 true。[呼叫端](../../../mm/vmscan.c#L5400) 因此要求輪轉。這兩筆補上先前三組未觸發的 true 分支。另有 120 次 `should_abort_scan()` 回 false，沒有測到 true。

### 診斷範圍和重跑方式

[記錄器](../../../mm/upager_lru_flow.inc) 預設關閉。開機指定 `upager_lru_flow=1` 才計第一個非 root cgroup 的檔案頁，其他 cgroup 計入 foreign 並拒收。第一次讀取 debugfs 時停止收集並等待既有 RCU 讀者退出，才由讀取端印出一份摘要。debugfs 和 dmesg 的兩行來自同一份快照。兩者相等驗的是輸出完整性，另由 memcg 計數和駐留狀態交叉檢查。只有此選項將掃描詳細輸出提高至原有陣列的 256 筆上限，兩次均無遺漏、待發布或丟棄。

先導測試若保留 `MADV_RANDOM`，[`vma_has_recency()`](../../../include/linux/mm_inline.h#L610) 會讓反向映射檢查略過這些映射，兩組都沒有觸發 look-around。恢復 `MADV_NORMAL` 後，單頁組首次少了 65 筆詳細日誌。這些先導紀錄都未列入表格。停用 `CONFIG_UPAGER_MGLRU` 另行編譯 `mm/vmscan.o` 通過，該組只做編譯檢查。

沿用前節的建置與環境，在獨立工作目錄執行。

```bash
UPAGER_LRU_FLOW=1 "$src/run-batch-guest.sh" access-scan-path
UPAGER_LRU_FLOW=2 "$src/run-batch-guest.sh" access-scan-path
```

依序為 bzImage、連續映射及單頁映射的 serial.raw SHA-256。

```text
04abd0e1155304db99a9bc39dbd9aaa608d8d90337b96c7bc7890b599efaad71
b5eea97a84117b5434b7ed538ee5d8650e3c30c68594b31f71296120ff4fc9cc
fa83e738a4590786dd4b1e8b43ca7c71c01835869a01047844e45ad69bb36130
```
