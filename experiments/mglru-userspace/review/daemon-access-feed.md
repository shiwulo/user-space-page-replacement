# 跨行程 daemon 的硬體取樣與 PTE 回退

2026-12-15，使用者空間版本 `58eb782926b01d68df8aef88e3f2b27725565dc0`。**七次 KVM 客體皆通過 PTE 取樣與同分抽樣。真實硬體資料位址在此環境未驗證。** 四次啟用 ALL_LOADS 的 daemon 共收到 26 筆樣本，資料位址全為零。七次合計提名、隔離、實收、指定讀回重取各 448 頁，全部為預期的冷檔案頁。熱檔案頁及匿名頁各驅逐 0 頁。

## 取樣如何影響選頁

- [負載程式](../source/mglru-ringd-fixture.c)將 ring 交給另一行程的 [upager-ringd](../source/upager-ringd.c)。啟用 `--access-feed` 時，fd 4 是 24 位元組的 memfd，含單執行緒父行程 PID 及匿名、檔案兩段的起點。daemon 檢查四項封印（WRITE、GROW、SHRINK、SEAL）、檔案類型、長度、父行程、對齊及區間互斥，再關閉 fd 4。位址不進入命令列或 daemon 日誌。
- [硬體取樣](../source/access-feed.h)針對該父行程開啟不繼承、exec 時移除的 perf 事件。每次 timer 喚醒先停事件，最多取 64 KiB，再更新 PTE。只有未提名的正常週期才會在通知負載前啟下一窗，ARM 及 DRAIN 期間不取樣。初次和 ARM 後第一個 epoch 缺乏完整觀測窗。
- [歸屬檢查](../source/access-pmu.h)要求使用者態、PID/TID 相符、單調時鐘落在半開窗內。有效資料位址以各區起點為基準換算為頁號，每區 256 個 4 KiB 頁。匿名與檔案頁分別套用對應的 ring 槽。只有連續 epoch、相同節點且 [ring 身分](../source/upager_ring.c)未變的已知頁才可額外保護。`valid` 計入範圍的樣本，`used` 計採用的相異頁，`extra` 計其中 PTE 未見 young 的頁。
- 事件不可用、空窗、缺位址、漏 tick、重同步、遺失、溢位或節流均保留 PTE 基線。未抽到的頁不增加冷度。PTE young 只能顯示有無觀察到存取。核心保留回收前的身分、存取及資格檢查。

## 七次壓力驗收

Intel Xeon 674X，Linux 7.0.14，兩顆 vCPU，`host,migratable=off,pmu=on`。客體關閉核心內建 MGLRU，使用 classic LRU 的 UPAGER ring 與使用者空間 MGLRU。每次四個 epoch，timer 週期 250 ms，PTE young 依序為 512、128、128、128 頁，可用的冷檔案候選為 0、128、128、96 頁。兩批各提名、隔離、實收與重取 32 頁，批間無重複。表內兩個延遲值均依第一批、第二批排列。

| 客體 | feed | 冷區 | 起始 seed | 第 2、3 窗樣本數 | 施壓延遲 ns | 指定讀回 ns |
| --- | --- | --- | --- | --- | --- | --- |
| feed1 | disabled | 前半 | 12345 | 停用 | 2076114、1542666 | 2862551、2688134 |
| feed2 | auto | 前半 | 12345 | 開啟失敗 | 2204229、644909 | 2735008、3508335 |
| feed3 | all-loads | 前半 | 12345 | 4、4 | 1286183、807402 | 2635384、2512928 |
| feed4 | all-loads | 前半 | 12345 | 4、4 | 1779682、1161681 | 6291612、2039748 |
| feed5 | all-loads | 前半 | 67890 | 4、4 | 2214036、1278032 | 3206827、2513566 |
| feed6 | all-loads | 後半 | 12345 | 2、0 | 2196243、950992 | 5598500、6976620 |
| feed7 | 未傳參數 | 前半 | 12345 | 無 feed 紀錄 | 1903763、1489829 | 3661051、2718096 |

`auto` 選 Intel mem-loads 時收到 `ENXIO`。Granite Rapids 的 ALL_LOADS 使用事件 `0x81d0`、`precise_ip=2`、週期 16381。feed3–6 的首末窗皆回 `missing_window`，中間共七窗回 `no_valid_addr`，feed6 第三窗回 `no_samples`。有效率 0/26，未記錄遺失、溢位或節流。`used` 與 `extra` 均為零。此處可驗證 daemon 的 PTE 回退。跨行程硬體正命中與 AMD IBS Op 仍待實機驗收。

[矩陣檢查](../source/check_access_matrix.py)確認 feed3、4 的有序提名相同，feed5 換 seed 後兩批集合都改變，feed6 冷熱互換後每項平移 128 頁。施壓延遲從首次寫入前量到駐留改變或回覆可讀，含負載與觀測成本。讀回時間涵蓋指定缺頁的首次觸碰及標記核對。重取由讀回前後的駐留差集確認，另有全資料逐位元組核對。這些數值不能推論自然 refault 率或效能優劣。

## 獨立 ADDR 與 PHYS_ADDR 對照

另以[既有探針](../source/mglru-perf-probe.c)及僅存於實驗機的變體做四次對照。原探針的 mem-loads 四次均回 `ENXIO`。變體僅對 Intel signature `a06d1` 選 ALL_LOADS，同時要求 `PERF_SAMPLE_ADDR` 與 `PERF_SAMPLE_PHYS_ADDR`，週期 16381、精度 2，只保留彙總。以下樣本獨立於上述 26 筆。

| CPU 選項 | 客體 PEBS 格式 | 變體結果 | 非零 ADDR／PHYS_ADDR | 變體記錄的遺失 |
| --- | --- | --- | --- | --- |
| host，兩次 | fmt0- | 各回 `EOPNOTSUPP` | 無樣本 | 不適用 |
| host,migratable=off,pmu=on，第一次 | fmt5+ | 234 筆，皆帶 EXACT_IP | 0／0 | 0 |
| 同上，第二次 | fmt5+ | 248 筆，皆帶 EXACT_IP | 0／0 | 0 |

兩次共 482 筆。指令精確旗標無法證明資料位址有效。這四次缺少逐筆原始樣本，僅供診斷，不能據此驗收位址歸屬。另見 [QEMU 與客體 PEBS 限制](qemu-pebs.md)。same-mm 隔離維持暫緩，M0 與正式 B 仍獨立驗收。

## 重播與檢查

依 [README](../README.md#build-the-isolated-ring-guest) 設定 KERNEL、BUSYBOX 與 QEMU。從核心樹根目錄執行，每次只啟動一台不遷移的隔離客體。各日誌首行給出私有紀錄目錄，保留 `serial.raw`、`manifest.before`、`manifest.after`、`qemu-cpu.txt`、`root/tie-seed` 及有啟用時的 `root/access-feed`。

```sh
set -eu
umask 077
src=$PWD/experiments/mglru-userspace/source
work=$(mktemp -d)
cd "$work"
export UPAGER_QEMU_PEBS=1
run_feed_guest() {
    UPAGER_ACCESS_FEED="$2" UPAGER_TIE_SEED="$3" \
        "$src/run-batch-guest.sh" "access-tie-cold$4" >"feed$1.log"
}
run_feed_guest 1 disabled 12345 0
run_feed_guest 2 auto 12345 0
run_feed_guest 3 all-loads 12345 0
run_feed_guest 4 all-loads 12345 0
run_feed_guest 5 all-loads 67890 0
run_feed_guest 6 all-loads 12345 1
run_feed_guest 7 '' 12345 0
python3 -B "$src/check_access_matrix.py" "$(head -1 feed3.log)" \
    "$(head -1 feed4.log)" "$(head -1 feed5.log)" "$(head -1 feed6.log)"
```

已有日誌時，單組可直接執行 `python3 -B "$src/check_access.py" access-tie-cold0 "$(head -1 feed3.log)/serial.raw" 12345 all-loads`。矩陣指令只讀四個既有目錄。上述腳本涵蓋 daemon 的七次驗收，未包含獨立變體。

[合成事件測試](../source/test-access-feed.c)與[解析測試](../source/test-access-pmu.c)通過，涵蓋雙區邊界、無效位址、身分與時間錯配、換映射、空窗、環形緩衝區繞回、遺失與溢位。[daemon 離線測試](../source/test-ringd.c)共 1525 項，失敗 0，包含封印、連續身分及額外保護。合成正例只能驗程式邏輯。

## SHA-256 核對

七次共用核心 `408f5987a982aac0a1b4a515ac275211a1939e9f6a6572e581985a9bf5d328b3`、daemon `332cf809dc2b8faddf9ffa6491fb733609a92988e01fa790176ca32403f14067` 及負載程式 `a0645c9387f38022ba86f476b915e3dee8bbbbbcbdc1af236b4db8b330bdb049`。矩陣輸出 `matrix-final.log` 的摘要為 `02274ead4ae5c70992e474e3747260cbfb1a3b5f8f3346a9c0d3e577bcb2f19f`。獨立變體原始碼的摘要為 `833bb7af153b71f5b1dda6d8a0dd4f98dea1c5b7954f6dd646739e815fc81baf`。

| 紀錄 | 序列輸出 SHA-256 |
| --- | --- |
| feed1 | `24fe52d93c0fe76fef6dcf3f67e256fa9762ffb75c8f7f09a392b1f137ade829` |
| feed2 | `87ffd6b288e6198f622450842ca590200da94c9ad09186e1e35d5439109e698a` |
| feed3 | `eae320a519639d5d60f571f70f38971122a8889d6c1268e2243d8f06c86ea413` |
| feed4 | `16965656835466ee341cf2ebbac3a8d032a1c1998ed065356a724e9117509b6b` |
| feed5 | `dcef556a61f1fccde04b73f05647984f743f2eeea86615953a591395040ce8c0` |
| feed6 | `20f0ec98504172a8b41726299a1d18d9e771f42f20267bbef10b17c4efdac228` |
| feed7 | `fbe8c4024d67d94f36c1e7b83e2d9935678153653c5ca97021c90996b79e015e` |
| 獨立對照 host，兩份內容相同 | `ce55026d29eee549e9b85d1bebab27b9120013dea4f6c875ae0ad1b1c7661590` |
| 獨立對照 fmt5+，234 筆 | `fd64f1fb66caa84d377423265b71450c425a91c76cc891374b0531f4c0215c0c` |
| 獨立對照 fmt5+，248 筆 | `6a9a4920bb15d408b7d81025813f33c38b85db0b8d791744308d45d2f9111987` |
