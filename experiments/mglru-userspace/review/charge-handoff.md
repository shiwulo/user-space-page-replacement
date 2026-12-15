# 直接回收前原地更換 32 個檔案頁

2026-12-15。Linux 7.0.14，KVM x86-64，2 vCPU，768 MiB，開啟 lockdep。核心 `de93644c7`，daemon `0818b0648`，客體和驗證器 `3da926329`。**四次成功更換共回收 128 個使用者指定的冷頁，當下的熱頁缺失為零。** 刻意讓核心先領走舊清單的兩次開機，各依舊順序回報 16 個實收頁及 16 個近期讀取頁。每次開機只有一筆 ARM 和一筆 DONE。

## 如何判定先後

沿用[晚到存取實驗](charge-renewal.md)的唯讀 ext4 映射。方向 0 和 1 分別以檔案前半和後半的 128 頁為初始冷區。負載每 10 ms 讀熱區，在 900 ms 加讀原冷區的開頭 64 或 128 頁，在 1,200 ms 施加一次 cgroup v2 memory.max 壓力。工作程序自行計時，沒有等 daemon 選好才開始施壓。

daemon 每 250 ms 取樣，第三輪以種子 12345 提名 32 頁。加上 `--replace-ms 500 --hold-ms 3000` 後，ARM 成功 500 ms 時嘗試一次替換。此功能預設關閉，限單批 direct file、PTE 取樣及指定種子。沒有同時啟用硬體取樣或逾時重提。

| 模式 | 新增熱頁 | 核心實際使用 | 使用者實收 | 原生實收 | 熱頁缺失 | 施壓時間，方向 0／1（ms） |
| --- | ---: | --- | ---: | ---: | ---: | --- |
| replace | 64 | 新清單 | 32 | 0 | 0 | 5.030／5.101 |
| race | 64 | 舊清單 | 16 | 25 | 25 | 3.908／3.986 |
| hot | 128 | 舊清單 | 0 | 55 | 55 | 5.519／5.710 |

每列頁數是單次結果，兩方向相同。時間包含逐頁檢查與核心診斷，僅供定位。所有測試讀回原檔及壓力資料無誤，全部 256 個檔案頁恢復駐留。此處未量測 MGLRU refault 計數。

- **replace** 在同一份第 3 輪清單上找到 64 個仍冷且可選的頁。daemon 以種子 12346 從同分群組中不放回抽 32 頁。實收集合與 mincore 缺頁遮罩相等。兩次額外開機驗證重播及換種子，重播有序清單相同，改用初始種子 67890 後集合改變。方向切換後頁號平移 128。
- **race** 只在測試程式連入[延遲函式](../source/regular-race.c)，PEEK 成功後等 450 ms。核心先完成原批，替換回傳 `-ENOENT`。舊批實收遮罩 `cb38c578`，近期讀取遮罩 `34c73a87`。原生再取 25 頁，總共缺 41 頁。這是查詢後、提交前的競爭，未測到在途的 `-EBUSY`，後者由 KUnit 和模擬測試覆蓋。
- **hot** 的 PEEK 成功但候選為零。daemon 本地記錄 `-ENODATA`，沒有發出 REPLACE。原批 32 個 recent 均未隔離。全熱時仍由核心補足回收需求。

## 必須立即取得的回傳值

| 呼叫與來源 | 依回傳值決定的下一步 |
| --- | --- |
| [ub_ring_peek](../../../mm/upager_replace.inc#L50) | 只讀取原先合格、PTE 對應相同頁且沒有 young 的檔案位置。鎖忙、缺頁或身分不符就不列入。查詢失敗保留原批。整段查詢不清 young，不變更 epoch。 |
| [upm_replace_file](../source/upager_mglru.c#L943) | 以原政策的獨立副本保留同代、同類及成本排序。湊不滿 32 頁就放棄副本，不從較年輕世代補齊。 |
| [ub_ring_replace](../../../mm/upager_replace.inc#L105) 與 [rd_replace](../source/upager-ringd.c#L1367) | 檢查 seq、數量、資格、重複位置與冷頁遮罩。以和領取相同的鎖複查狀態、世代及期限。只有回傳 0 才採用新模型和順序。失敗時繼續等最後一次成功提交的 DONE。 |
| [ub_ring_take](../../../mm/upager_charge.inc#L396) 與 [ub_charge_isolate](../../../mm/upager_charge.inc#L484) | 取得原批或新批後仍重驗 PTE 和 folio。沒有可領批次或重驗失敗時不等待 daemon。 |
| [ub_ring_reclaim](../../../mm/upager_charge.inc#L557) → [shrink_lruvec](../../../mm/vmscan.c#L6204) | 只將實收頁數加入進度。達 32 頁就返回，未達則繼續原生掃描。 |
| [try_to_free_mem_cgroup_pages → try_charge_memcg](../../../mm/memcontrol.c#L2489) | 本次實測回傳 32、41 或 55。三組均走 margin 足夠後重試計費的分支。其他路徑還要看庫存、重試旗標及回收進度。 |

DONE 是結果通知。daemon 依每個位置的 reclaimed 和 recent 位元確認或退回頁面。REPLACE 不移除登記、不重新排隊、不延期限。核心的領取路徑仍使用 trylock，恰好碰到登記鎖或 PTE 鎖忙時可能漏領或短收。實測證明更換前可以領取原批，沒有保證所有競爭下都能領到。

## 帳目與重播

[監督程序](../source/regular-live.c#L318)在施壓計時結束、解除限制後先讀一次 memory.stat。若 direct 實收少於 mincore 缺頁數，每 10 ms 再讀，最多 301 次、約 3 秒。這段期間不讀回檔案。[memcg 統計](../../../mm/memcontrol.c#L542)會延後彙整小量更新。race 方向 1 首讀 16，第 62 次讀到 41。舊版 late 兩方向也曾首讀 16。驗證器仍要求最終 direct、實收、缺頁數及核心回傳吻合。未達成的先導記錄已排除。

在已建好實驗核心、設定 KERNEL、BUSYBOX 和 QEMU 的一般使用者環境，從 source 目錄執行以下命令。每次都是獨立客體，保留第一行列出的目錄。八組驗證另比對核心、程式、檔案內容和開機識別碼。

```bash
set -euo pipefail
runs=()
for spec in replace0 race0 hot0 replace1 race1 hot1 replace0 replace0:67890; do
    seed=12345
    if [[ $spec == *:* ]]; then seed=${spec#*:}; fi
    report=$(UPAGER_TIE_SEED=$seed ./run-regular-guest.sh "regular-${spec%:*}")
    printf '%s\n' "$report"
    runs+=("$(head -n 1 <<<"$report")")
done
python3 -B check_regular_live.py "${runs[@]}"
```

本輪另通過 12 組原流程回歸、44 項核心 ring KUnit、245 項 Python 測試和四個 C 測試程式的 ASan／UBSan 檢查。以實測紀錄製作 12 份負對照並重算雜湊，交換新舊清單、重複 DONE、改寫計數或回傳分支等情況均被拒收。未變更匿名頁、kswapd、多批次以及同一 mm 隔離的驗收範圍。
