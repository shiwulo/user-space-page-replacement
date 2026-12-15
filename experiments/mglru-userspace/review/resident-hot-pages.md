# 常駐 daemon 每分鐘切換熱頁的回收測試

2026-12-15，Linux 7.0.14，QEMU TCG，Intel Xeon 674X。**同一個 daemon 跨過兩次熱區切換，採用主機 PEBS 後，第二映射的指定熱頁被回收的次數從 5 降至 0。** 兩組各提名、隔離、實收並讀回 96 頁。原映射當時的熱區各有 128 頁，六波都沒有收走其中任何一頁。

| 客體時間 | 原映射反覆讀的頁 | 第二映射指定的 8 頁 | 只記錄時收走的指定頁數 | 採用時收走的指定頁數 | 兩組各自實收 |
| --- | --- | --- | ---: | ---: | ---: |
| 0–60 秒 | 128–255 | 0–7 | 3 | 0 | 32 |
| 60–120 秒 | 0–127 | 128–135 | 1 | 0 | 32 |
| 120–180 秒 | 128–255 | 0–7 | 1 | 0 | 32 |

![三分鐘的逐頁回收結果。只記錄組依序收走第 1、3、6 頁，第 129 頁和第 5 頁。採用組保留全部指定熱頁。](resident-hot-pages.svg)

圖中的頁號從 0 開始。[繪圖程式](../source/plot_resident.py)先核對兩組實驗，再根據讀回前的 `mincore` 缺頁遮罩標示實收位置。綠色和黃色代表受控負載安排的熱區。每組 96 個頁號在三輪之間也沒有重複。

## 兩組如何配對

[負載](../source/access-resident.c)在單次開機內保留同一個行程、兩個各 256 頁的登記區、cgroup、ring 及 [daemon](../source/upager-ringd.c)。一組只記錄主機 PEBS 命中，另一組將可歸屬的命中加入保護。兩組使用相同的核心、唯讀資料磁碟和執行檔分別開機。初始檔案系統內的取樣設定不同，兩份 initrd 的雜湊也不同。這與[每分鐘重建負載和 daemon 的實驗](pebs-minute-reclaim.md)分開統計。

主映射指向客體的唯讀磁碟。每輪以單調時鐘排程，每 50 ms 讀取熱半區，每分鐘執行 1,200 次，每組共 3,600 次。施壓及讀回期間可能延遲並補讀。第二映射先讀另一半的 128 頁並核對頁框相同，然後只對其中 8 頁密集讀取。每分鐘的兩個視窗各做 524,288 次帶頁內位移標記的讀取，隨後解除第二映射。daemon 知道時鐘起點和提名週期，沒有接收熱區方向或 victim 清單。

[主機取樣器](../source/host-vcpu-perf.c)對 vCPU 0 的 TCG 執行緒設定事件 `0x81d0`、`precise_ip=2` 和週期 8,191。以該次 QEMU 行程實測的 RAM 基址換算，2 GiB 是映射長度。每組六次核對 RAM 配置。驗證器核對整段密集讀取落在取樣視窗內，事件未要求 `PERF_SAMPLE_TIME`，無法逐筆核對時間。採用樣本還要比對頁內標記、註冊行程及連續頁面身分。六個標記視窗中，原映射 PTE 的 young 位元都沒有命中這 8 頁。

| 統計 | 只記錄 | 採用 |
| --- | ---: | ---: |
| 主機樣本，皆精準且資料位址非零 | 12,748 | 13,986 |
| 位址落在受查 RAM 範圍 | 735 | 777 |
| 送到客體的頁號與標記組合 | 55 | 59 |
| 六個窗可歸屬的指定頁次 | 48 | 48 |
| 報告遺失、溢位或事件錯誤 | 0 | 0 |
| 三輪總長（秒） | 180.048545 | 180.050027 |

上述數字來自主機逐窗計數和客體比對。主機程式在記憶體解析原始樣本，報告保留計數及可重播證據。未抽到的頁不會因此判冷。這項測試範圍限於受控映射和主機 TCG 路徑，客體原生 PEBS、任意程式和其他平台的行為須分開驗證。

## 同一個 daemon 的時序與抽籤

每組在 720 個 250 ms 時間格中完成 714 次有效刷新，其中首筆是完整快照，其餘 713 筆是差異更新。每次提名後等待回收，跳過兩格，結清後接回未來的時間格。沒有漏掉其他格，沒有重設模型或重新同步。初始化和完整讀回會接觸全部頁，切換邊界的一格同時看到前後兩個熱半區。下表從各輪實際開始計時，列出首次只見本輪熱半區的取樣，以及完成提名的時刻。

| 指標（ms） | 第一輪 | 第二輪 | 第三輪 |
| --- | ---: | ---: | ---: |
| 只記錄組首次分辨熱半區 | 378.180 | 378.507 | 379.218 |
| 採用組首次分辨熱半區 | 379.162 | 378.090 | 378.111 |
| 只記錄組完成提名 | 3653.875 | 3641.903 | 3641.535 |
| 採用組完成提名 | 3654.390 | 3646.134 | 3640.881 |
| 只記錄組施壓寫入至觀察缺頁 | 25.896 | 16.986 | 10.844 |
| 採用組施壓寫入至觀察缺頁 | 26.036 | 15.939 | 24.006 |

第二格預定在 375 ms，提名預定在 3,625 ms，外部監督程序在負載提出請求後才調整 `memory.max`，請求預定在 4,100 ms。這些時間描述受控排程下的觀測，無法推算任意時刻切換的最壞反應時間。寫入時間包括每次寫入後的 `mincore` 查詢。

本次三次提名的 epoch 是 15、253、491，最舊世代是 3、62、121。[驗證器](../source/check_resident.py)依實際時間格重播，允許每次提名後跳過一至三格。只記錄組候選數皆為 128，採用組為 120。第三輪回到第一個半區時，首輪已回收並讀回的 32 頁排在後面，故截止處同分的只有 96 和 88 頁。以 12345、12346、12347 逐輪重播不放回抽籤，比對 32 個槽位的順序、核心隔離及實收位元、讀回前缺失的 32 頁與讀回後每個位元組。每波 `pgscan_direct` 和 `pgsteal_direct` 都增加 32，額外掃描、額外回收及 OOM 均為 0。

## 駐留、頁面身分和立即回傳

後續的[延後加入 LRU 測試](deferred-lru-add.md)開啟選用的核心功能，兩組均辨認全部 96 次重新載入，提名順序與上圖相同。以下保留原始對照數據。

`mincore` 與內容比對確認每組 96 頁都已讀回。結束時兩組 daemon 均辨認 73 次 refault。兩組其餘各 23 頁已駐留，最後一次走訪時 `folio_test_lru()` 仍為假。核心逐輪讀回後記到的 `off_lru` 在兩組皆為 18、5、23。最後一次變化都在 epoch 492，此後直到 714，daemon 的未知數量與核心的變化紀錄一致。此處只能核對缺口數量，無法由計數推斷每個缺席頁的身分。客體內建 MGLRU 由 [init](../source/resident-init) 關閉，使用者空間維護世代，核心 classic LRU 負責最後的資格檢查及回收。

[核心記錄](../../../mm/upager_mglru.inc#L451)預設關閉。啟用 `upager_inventory_trace=1` 後，在原有判斷點統計 LRU 失敗數，離開頁表走訪後用 `pr_info` 印出首次及變化，最多 16 筆。首筆另用 `dump_stack()`。[檢查程式](../source/check_resident_path.py)核對同一次開機的兩條序列埠、cgroup、每個 epoch、五個首次堆疊及三波回收結果。這是核心日誌與堆疊傾印。每波的 `UP_PATH` 記錄均已取得，堆疊只涵蓋首次呼叫。

| 呼叫點 | 當下需要的結果與後續動作 |
| --- | --- |
| [ub_mglru_pte](../../../mm/upager_mglru.inc#L337) | `folio_test_lru` 為假就不能列入可選頁。後續的隔離仍要重驗資格 |
| [ub_ring_refresh](../../../mm/upager_ring.inc#L161) | `ub_mglru_sample` 成功後才可核對世代及發布差異。錯誤快照不能當冷頁證據 |
| [rd_process_epoch、rd_submit_picks](../source/upager-ringd.c) | 先檢查頁面身分、世代推進、選頁及 ARM 回傳，受理後才進入等待結果的狀態 |
| [shrink_lruvec](../../../mm/vmscan.c#L6189) | `ub_ring_reclaim` 每次實收 32 頁，當次目標為 32，達標後直接返回。未達標須繼續原生掃描 |
| [try_charge_memcg](../../../mm/memcontrol.c#L2435) | `try_to_free_mem_cgroup_pages` 每次回傳 32，配置者結合可用餘額和配置條件決定是否重試 |
| [consume_done_event](../source/upager_ring.c#L429) | 必須先核對提交序號、數量及實收位元。確認回收就結束舊身分，即使下次清單重用同一實體頁框也要重新起算 |

`timerfd` 與 ring 喚醒只通知有工作可做。核心不等待 daemon 選頁，已發布的 DONE 才能結算。詳細依賴見[使用者選頁路徑](userspace-reclaim-returns.md)與[原生 MGLRU](mglru-call-contracts.md)。

## 失敗案例與回歸

- 舊版對照曾出現讀回 32 頁，只有 31 個新身分。修正 `4752ce92a` 保留已提交的槽位，依實際回收位元讓舊身分失效。驗證器拒絕該份紀錄。
- KVM 停用硬體取樣的兩次短測都回收 96 頁，指定熱頁同為 3、1、1。預設模式辨認 73 次 refault。設定 `UPAGER_LOCAL_DRAIN=1` 後辨認 96 次。這個對照在每次讀回後對未觸碰的額外壓力頁做 `MADV_COLD`，促使該 CPU 處理待加入 LRU 的頁面。該範圍不含候選頁，兩份長測均未開啟這個對照。
- 表中長測使用 `a18fdc767` 的核心及 `660110767` 的使用者程式。在補上直接呼叫 `rd_init` 的週期參數檢查前，另做過一次三分鐘配對，各波實收頁序與表中完全一致。提交版另跑 TCG 配對短測，開啟上述對照，兩組各辨認 96 次 refault，指定熱頁實收仍為 5 和 0。
- KUnit 36 項、Python 209 項通過。ASan／UBSan 下 ring 3,359 項、daemon 1,620 項、MGLRU 22,630 項與同分抽籤測試通過。原有 `access-tie-cold0`、`mglru-ringd-cold1`、`mglru-swap-cold0` 客體回歸也通過。

## 重跑與查核

依 [README](../README.md) 和[主機 PEBS 設定](qemu-host-pebs.md)準備 `KERNEL`、靜態 `BUSYBOX` 與 `QEMU` 的絕對路徑。主機需要 perf 權限。這次在已授權的測試主機使用 QEMU 包裝程式和 `UPAGER_HOST_PERF_SUDO=1`。僅對可信任的來源和執行檔使用該設定。

```bash
set -euo pipefail
umask 077
src="$PWD/experiments/mglru-userspace/source"
export KERNEL BUSYBOX QEMU UPAGER_TIE_SEED=12345 UPAGER_LOCAL_DRAIN=0
cd "$(mktemp -d)"
for arm in shadow protect; do
    "$src/run-resident-guest.sh" minute "host-$arm" | tee "$arm.log"
done
python3 -B "$src/check_resident.py" minute "$(head -1 shadow.log)" "$(head -1 protect.log)"
python3 -B "$src/plot_resident.py" "$(head -1 shadow.log)" "$(head -1 protect.log)" >pages.svg
```

`quick` 每輪 8 秒。單獨測試 KVM 的 PTE 路徑可執行 `"$src/run-resident-guest.sh" quick disabled`。每份輸出的首行是私有工作目錄，包含 `serial.raw`、`access.dump`、前後雜湊清單。`swap.raw` 只記錄開機前雜湊，客體會重新格式化此拋棄式磁碟。TCG 組另有 `host-perf.log` 和 `qemu-ram.json`。日誌與堆疊可能含敏感位址，留在測試主機。以下是兩份長測的 SHA-256。

```text
a07b59b3500f81d3f01396ea237ba4807efa939662c3c05b4a765ccf4590a575  bzImage
70ae533b854d0b0a8e7ae6b6908e01c213842ce4eb2d127ba076ba8ba152e6f5  upager-ringd
02405fd9a3d8f9b6b75029c77f06e1fb6bf3dfa4507dfc631313c7ca34d115ce  shadow/serial.raw
4754e1796cd7db37e4b91a67d91461fcb42257b54496ed9b42e2153caa4c27f6  shadow/access.dump
521b7229df7676d6fa96f71b4dd03bb82487cd34c7a7390fccb5859607ed2840  protect/serial.raw
6bd9d5e9da2c5d307c2f4f952d96b18a063bb79a24761d4985ea0600e27b6ce1  protect/access.dump
```

本實驗未變更 same-mm 隔離、M0、M1 及正式 B 的驗收狀態。
