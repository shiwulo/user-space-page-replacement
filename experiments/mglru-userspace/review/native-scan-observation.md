# 原生 MGLRU 掃描觀測

2026-12-15，三次獨立 KVM 開機都通過[逐筆驗證](../source/check_native_scan.py)。開啟觀測時記下 60 趟掃描，實收合計 672 頁，與 memcg 帳務和讀回前消失的頁數相符。此階段由核心決定 victim，使用者空間於回收後讀取摘要，沒有等待 daemon 或套用選頁建議。

## 啟動方式

從核心樹根目錄依[客體建置說明](../README.md#build-the-isolated-ring-guest)設定 `KERNEL` 與靜態 `BUSYBOX` 的絕對路徑。下列命令依序以核心參數 `upager_scan=off`、`on`、`drop` 啟動三個一次性客體，各自輸出實驗目錄。

```sh
set -eu
src="$PWD/experiments/mglru-userspace/source"
export KERNEL BUSYBOX
export UPAGER_QEMU_PEBS=0
cd "$(mktemp -d)"
for mode in off on drop
do
    "$src/run-batch-guest.sh" "access-scan-$mode"
done
```

[啟動腳本](../source/batch-init)啟用原生 MGLRU。三次均為 Linux `7.0.14-upager-m1-schema`、`cpu=host`、2 vCPU、單一 NUMA 節點、768 MiB。[負載](../source/native-scan-load.c)的子程序在全新 `pagerlab` 內載入 `/dev/vdb` 前 8192 個 4 KiB 檔案頁。監督程序留在根 cgroup，向目標 `memory.reclaim` 寫入四次，每次請求 128 頁、`swappiness=0`。下表依序列出每次 `write()` 的單調時鐘耗時，排除 `mincore()`、讀回、統計及 debugfs 輸出。

| 模式 | 四次延遲（ns） | 容量 | 嘗試 | 保留 | 丟棄 | 待發布 | 保留紀錄實收（頁） |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| off | 323962、269195、273401、274636 | 0 | 0 | 0 | 0 | 0 | 無紀錄 |
| on | 316507、285330、274721、256811 | 256 | 60 | 60 | 0 | 0 | 672 |
| drop | 323284、270191、265080、264313 | 1 | 60 | 1 | 59 | 0 | 2 |

三組都請求 512 頁，實際 `pgscan = pgsteal = pgscan_proactive = pgsteal_proactive = 672`。每輪駐留量均下降，讀回前共缺 672 頁。逐位元組核對 33,554,432 bytes 後，8192 頁全部駐留。direct、kswapd 的掃描與回收，以及 `oom`、`oom_kill` 均為 0。

## 立即回傳值與證據界線

[掃描迴圈](../../../mm/vmscan.c)保留下列同步決策。[觀測程式](../../../mm/upager_scan.inc)只在分支決定後發布摘要，單次開機共用預配置陣列。滿時累計丟棄，已保留的紀錄不覆寫。

- `get_nr_to_scan()` 回傳正值才呼叫 `evict_folios()`。非正值立即停掃，負值使 `try_to_shrink_lruvec()` 回傳 true，這條 memcg 路徑的呼叫者據此將 memcg 旋轉至 `MEMCG_LRU_YOUNG`。
- `evict_folios()` 回傳的 `progress` 為零時停掃，否則累加到本趟 `scanned`，達本輪預算即停止。世代推進可改變回傳值。此處 `pgscan` 計入隔離頁數，實收另取 `sc->nr_reclaimed` 的增量。這次數值相同，仍不可用控制進度代替 `pgscan`。
- 尚未達預算才查 `should_abort_scan()`。非 root reclaim 在此回傳 false。外層 `try_to_free_mem_cgroup_pages()` 的回傳量則決定主動回收是否繼續或重試，一次寫入可經過多趟掃描。

on 組序號 1–60 均為 `cgid=14 nid=0 proactive=1 max_charge=0 kswapd=0 root=0`，`max_seq=3`，priority 8–12 各 12 筆。實測僅見 `stop=budget`，未覆蓋 `nonpositive`、`no_progress`、`continue` 或 `abort`。drop 組僅能核對首筆及丟棄帳務。每模式一次開機、四次寫入，無法推論整體效能或其他回收路徑的成本。

後續[即時回傳值與核心日誌](native-scan-returns.md)使用較小的工作集與較大的首次回收量，分別補到非正預算和實際執行停止判斷的證據。

## 原始證據

三份 `manifest.after` 及 `manifest.before` 中的唯讀輸入均已核對。客體會初始化 `swap.raw`，故排除該映像的事後比對。

| 目錄 | `serial.raw` SHA-256 |
| --- | --- |
| off | `64f1ec2ebf7704fc1fa4adac21da8c48de422a4c8312ad369038a22d8ac23c88` |
| on | `3459591a9782557639ecb7c0cf15713e9a98e21dcc663d2b93e3d040347a22e3` |
| drop | `d288a3f7200a7cc9467722f0148464c13225b3cb857d9995d2777d947c32435f` |

三組共用以下 SHA-256，個別 `initrd.gz` 的雜湊見各次清單。

```text
d502241aaf9efcf83dcad2aef4cef916721f8429e65d97f712463edca5946888  bzImage
5d0e87067e6d51f4dcbc59d1fe5457def7bf5373a815b7444e326e0c811eaf36  root/bin/native-scan-load
fae29619bcb031c335149c51e48bb6c081236cedbe1b2916e0695b61ed5de362  data.raw
```
