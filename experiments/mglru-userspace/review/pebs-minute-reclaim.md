# 每分鐘變更熱頁並核對實際回收

2026-12-15 · Linux 7.0.14 客體 · QEMU TCG · Intel Xeon 674X 主機。**A → B → A 三分鐘內，daemon 採用 PEBS 後回收的指定熱頁從 12 頁次降到 0。** 兩種策略都回收並讀回 192 頁。每組各用一次開機，固定 seed 12345。這是針對指定頁與受控負載的正確性測試。

| 策略 | 秒數 | 第二映射反覆讀取的檔案頁 | 每個取樣窗辨識到的指定頁 | 各波實收 | 各波實收中包含的指定熱頁 |
| --- | ---: | --- | --- | --- | --- |
| 只記錄 | 0–60 | 0–7 | 8、8 | 32、32 | 3、1 |
| 只記錄 | 60–120 | 128–135 | 8、8 | 32、32 | 3、1 |
| 只記錄 | 120–180 | 0–7 | 8、8 | 32、32 | 3、1 |
| 採用 | 0–60 | 0–7 | 8、8 | 32、32 | 0、0 |
| 採用 | 60–120 | 128–135 | 8、8 | 32、32 | 0、0 |
| 採用 | 120–180 | 0–7 | 8、8 | 32、32 | 0、0 |

以採用組的首波為例，頭四個 victim 在檔案內的頁序是 112、96、13、104。第二分鐘變成 240、224、141、232。第三分鐘恢復原順序。[驗證器](../source/check_rotate.py)核對每一波所有 32 個位置。兩組各自的第二分鐘相對於第一分鐘精確平移 128 頁，第三分鐘重現第一分鐘的順序。兩種策略在同一分鐘使用相同的 seed，六組配對皆有不同 victim 集合。

## 實驗切換了什麼

後續的[常駐 daemon 配對測試](resident-hot-pages.md)保留三分鐘內的世代與 refault 歷史，並逐次核對核心即時回傳值。

[客體程式](../source/access-rotate.c)按單調時鐘的絕對期限啟動三輪。每輪使用同一塊唯讀磁碟的前 256 頁。清除快取並以 `mincore` 確認全冷後，建立新的 cgroup、負載、ring 和 daemon。每輪有兩個 PEBS 取樣窗、兩波 `memory.max` 壓力。該輪確認完畢後，監督程式每 100 ms 讀同一組熱頁，直到下一分鐘前解除映射、清理快取。這樣可以隔離上一輪的頁面帳務和世代狀態。這項測試沒有量測同一個常駐 daemon 保留歷史後需要多久才能適應。

原映射在 A 讀 128–255，B 讀 0–127。第二映射在另外半區重複讀指定 8 頁，兩個窗各 524,288 次，帶有頁序和窗次的位元組標記。[負載](../source/mglru-ringd-fixture.c)確認兩映射的頁號相同，取樣後解除第二映射。這 8 頁在原映射的 PTE young 均未命中。對照組只記錄這些 PEBS 樣本，採用組把有效命中加入熱度觀測。兩組都繼續使用原映射的 PTE young，並在同分的候選中隨機選頁。

[主機端](../source/qemu_host_perf.py)持有一條 QEMU 序列埠連線，每輪重新確認 vCPU 0、獨立開啟主機 perf 事件，前後共六次核對記憶體配置。在通過邊界檢查的線性區段，客體實體位址等於主機樣本位址減去該次實測的 RAM 基址。2 GiB 是 RAM 長度。只有抽中的頁號及位元組標記能和註冊頁對上時才採用，未抽中的頁無法據此判冷。客體原生 PEBS、KVM 與任意程式的身分辨識均不在本次驗證範圍。

客體階段開始時刻及總長如下，時間自各組開始起算。階段開始包含清理快取和建立 cgroup 的時間。

| 策略 | A 起點（秒） | B 起點（秒） | A 再次開始（秒） | 總長（秒） |
| --- | ---: | ---: | ---: | ---: |
| 只記錄 | 0.011679988 | 60.014671342 | 120.010930105 | 180.001823688 |
| 採用 | 0.012025403 | 60.012415359 | 120.024759285 | 180.002457649 |

[另一次位址測試](qemu-pebs-minute.md)在同一行程固定 16 個匿名頁，每分鐘第 10、30、50 秒核對實體位址及頁內偏移。這裡的六個窗在各分鐘開頭驗證實際回收，和那九個位址取樣窗分開統計。

## 實收證據與失敗對照

驗證包含主客體取樣紀錄、檔案雜湊、時間順序、抽籤重播、ARMED、DONE、隔離與實收遮罩、讀回前的駐留差異和指定讀回。每波 `pgscan_direct` 和 `pgsteal_direct` 增量都是 32，額外驅逐 0。每波新提名的 32 個槽位皆可由核心實收與讀回核對。命中次數按波統計，可重複計入不同分鐘的同一檔案頁。

第一份先導對照紀錄出現 DONE 和駐留差異均為 32，當下 `pgsteal` 增量卻為 0。核心 memcg 統計有[延遲刷新機制](../../../mm/memcontrol.c#L559)，該份資料缺少後續讀值，原因未定。新版在施壓計時結束後，每 25 ms 最多重讀 96 次，仍要求完整帳務吻合。另一次先導測試有多個行程交錯寫入同一行。現行監督程式等子行程結束後才輸出兩筆統計。兩份失敗的資料都未計入表格。最後兩組共 12 波均在初讀取得完整增量，重讀次數為 0。[合成測試](../source/test-rotate-stats.c)另驗延遲更新、最後一次重讀成功、逾時、超額、倒退與讀取失敗等 9 個案例。

## 重跑

依 [README](../README.md) 與[主機取樣設定](qemu-host-pebs.md)準備 `KERNEL`、靜態 `BUSYBOX` 和 `QEMU` 絕對路徑。有權使用 perf 的使用者可直接執行。本機使用授權的 QEMU 包裝程式，另設 `UPAGER_HOST_PERF_SUDO=1`。僅在信任來源與建置目錄時使用該選項。

```bash
set -euo pipefail
umask 077
src="$PWD/experiments/mglru-userspace/source"
run=$(mktemp -d)
mkdir -p "$run/include/linux"
cp include/uapi/linux/upager_batch.h "$run/include/linux/"
gcc -std=c11 -Wall -Wextra -Werror -O2 -I"$run/include" \
    "$src/test-rotate-stats.c" -o "$run/test-stats"
"$run/test-stats"
export KERNEL BUSYBOX QEMU UPAGER_HOST_ACCEL=tcg UPAGER_TIE_SEED=12345
export UPAGER_ROTATE=minute
cd "$run"
for arm in shadow protect; do
    UPAGER_ACCESS_FEED=host-$arm "$src/run-batch-guest.sh" access-tie-cold0 | tee "$arm.log"
done
python3 -B "$src/check_rotate.py" minute "$(head -1 shadow.log)" "$(head -1 protect.log)"
```

每個工作目錄有 `serial.raw`、`host-perf.log`、`qemu-ram.json` 和檔案雜湊清單。`quick` 每輪只有五秒，啟動與重播時都要使用同一模式。長測使用核心 `6f8b1f5bf` 和輪替測試快照，當時的啟動腳本沒有其他實驗使用的原生 LRU 診斷選項。合併版本 `1b83eea93` 另做短測，兩組各回收 192 頁，指定熱頁實收仍為 12 和 0。以下依序為核心、只記錄組與採用組的 serial.raw SHA-256。

```text
04abd0e1155304db99a9bc39dbd9aaa608d8d90337b96c7bc7890b599efaad71
d94ba5c0833844ad2305daed78d07469d64ab3749cb0bba66482154a6891e800
3dbdeef418cbfa5828e7b5781242f6fb7c82691961f321c024f2d6c5c155df45
```
