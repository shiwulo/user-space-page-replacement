# 主機 PEBS 對使用者空間選頁的影響

**三組配對實驗中，每組有 8 個反覆讀取但未被原映射的 PTE young 辨識的檔案頁。** 只記錄 PEBS 時，三組合計回收其中 12 頁。daemon 採用符合條件的 PEBS 樣本後，三組合計回收這類頁面 0 頁。兩種策略各提名、隔離、實收並指定讀回 192 頁，每批 32 頁，沒有額外驅逐。相同 seed 下，兩批實收集合均隨策略而改變。

2026-12-15 · Linux 7.0.14 客體，核心 `f9ea5d45a`，daemon 及驗證器 `f7f387de8`。沿用[主機硬體與位址條件](qemu-host-pebs.md)及[每分鐘切換熱頁的驗證](qemu-pebs-minute.md)。QEMU 10.2.1 使用 TCG、兩顆 vCPU、單一 2 GiB memfd。客體停用核心內建 MGLRU，使用者空間 MGLRU 透過 ring 交付候選。[原生 MGLRU 呼叫路徑](native-scan-returns.md)在另外的 KVM 開機驗證。

## 如何確認 PEBS 改變了選頁

1. [負載](../source/mglru-ringd-fixture.c)在 vCPU 0 上持有 256 個匿名頁和 256 個檔案頁，每頁 4 KiB。獨立的 daemon 在 vCPU 1，位於受壓 cgroup 外。兩組都使用 250 ms 的 timer，透過原映射重複讀取一半檔案頁，另一半為原 PTE 觀察下的冷區。實際程式在收到 SAMPLE 後先完成下述第二映射讀取，再讀原映射的熱半區。
2. 同一負載在兩個觀測窗各建立一次第二映射，對原 PTE 的冷半區 128 頁均讀一次，用 pagemap 核對兩映射當下指向同一批實體頁。接著只對其中前 8 頁做合計 524,288 次額外讀取。第 `w` 窗（從 1 起算）第 `i` 個檔案頁的位元組位移為 `0xa00 + 256 × (w − 1) + i`。讀後即撤除第二映射，核心仍只接受單一映射的候選。原 PTE 的 young 沒有被人為清除。
3. [主機取樣](../source/host-vcpu-perf.c)使用 Intel Xeon 674X 的 ALL_LOADS（`0x81d0`、`precise_ip=2`、週期 8191）。[主控](../source/qemu_host_perf.py)計算 HVA 減當次 RAM 基址，核對原始頁號清單。每窗最多選 32 組不同的頁號與位移標記，以 QMP 逐組反查實際位元組。這項上限不代表涵蓋全部存取。
4. [daemon](../source/upager-ringd.c)只採用目前有效、連續、可唯一識別的檔案頁，實體頁號及位移中的頁序須同時吻合。[核心檢查](../../../mm/upager_ring.inc)核對持有 ring 的子行程所宣告的父行程、父行程 mm、兩個登記起點、閒置狀態和最新序號。相鄰兩次快照的 MMU notifier generation 也須相同。停用、漏窗、身分變更或傳輸失敗都不提供新的熱度證據。未抽中的頁不因此變冷。
5. `host-shadow` 只記錄命中。`host-protect` 將正命中加入 MGLRU 的 young 觀測，排除當輪候選並更新世代。兩輪同分抽籤的候選數從 128、96 變成 120、88。第四個 epoch 在 ARM 結束後沒有新的 PMU 觀測窗，第二批仍受到前面升代的影響。
6. [選頁器](../source/upager_mglru.c)只在截止同分組做不放回抽樣。daemon 提前 ARM，`memory.max` 觸發時由[核心](../../../mm/upager_charge.inc)立即重驗資格、近期存取和映射，回收路徑沒有等待 daemon 或 QEMU 的步驟。[驗證器](../source/check_access.py)獨立重播抽籤順序，逐項核對 SAMPLE、ARMED、DONE、mincore、memcg 帳務及指定讀回。摘要中的 cold 指原映射的 PTE 冷區，另以第二映射實際讀取位置核算熱頁回收量。

## 六次開機

表內「傳送」計各窗去重後的頁號與標記組合。「回收熱頁」專指第二映射的 8 個反覆讀取頁。最後三欄各列出兩批結果。指定讀回計原先消失的頁再次駐留，未使用 workingset 計數代替。

| 配對 | 策略 | 首批 seed | 反覆讀取頁 | 精確樣本 | RAM | 傳送 | 回收熱頁 | 施壓 ns | 讀回 ns |
| --- | --- | ---: | --- | ---: | ---: | ---: | --- | --- | --- |
| 1 | host-shadow | 12345 | 0–7 | 5694 | 297 | 20 | 3、1 | 23030009、5782353 | 20578355、15335860 |
| 1 | host-protect | 12345 | 0–7 | 5543 | 276 | 20 | 0、0 | 13963763、20324067 | 18086802、13560523 |
| 2 | host-shadow | 12345 | 128–135 | 5455 | 285 | 22 | 3、1 | 12814176、8477257 | 20215206、15935785 |
| 2 | host-protect | 12345 | 128–135 | 5453 | 274 | 21 | 0、0 | 15160883、16443126 | 16057238、14091310 |
| 3 | host-shadow | 67890 | 0–7 | 5722 | 275 | 26 | 3、1 | 13452046、8123724 | 18951427、13473823 |
| 3 | host-protect | 67890 | 0–7 | 5426 | 273 | 24 | 0、0 | 16397858、7172693 | 16436698、15013015 |

共 33,293 筆主機樣本，33,292 筆有非零資料位址，1,680 筆在 RAM 範圍。133 組傳送紀錄中有 96 組命中登記檔案頁，12 個窗各 8 頁，均未在原映射觀察到 young。其餘 37 組沒有採用。所有窗的取樣遺失及溢位均為 0。客體用同一單調時鐘核對硬體啟用回覆、讀取開始、第二映射撤除及停用請求。每窗都完整覆蓋密集讀取，撤除後距停用至少 207 ms。STOP 來回 13.09–22.70 ms。這些延遲來自受控實驗，不足以推論一般負載的效能改善。

先導測試兩次發生主機寫完第二窗、客體逾時，驗證器都拒收。現行版本批次反查位址，主機等待客體的最後收件確認，保留 150 ms 接收上限。另有一次調整啟動腳本時客體完成、主機輸出清單不完整，也排除在上表之外。表中六次均來自同一份獨立程式快照。

**適用界線。** 位移是受控負載設計的標記。PEBS 提供的是主機 TCG 執行緒的資料位址，無法單憑此欄證明任意客體行程身分。此實驗僅能判定指定頁的關聯和政策效果。KVM 客體 ALL_LOADS 對照仍無有效資料位址，兩批共 64 頁由 PTE 路徑實收並讀回。AMD IBS 在這台 Intel 主機未驗。same-mm 隔離、M0 及正式 B 維持原狀。

## 重跑與核對

依 [README](../README.md) 和[實驗主機設定](qemu-host-pebs.md)指定 KERNEL、靜態 BUSYBOX、QEMU 與取樣權限。本機使用授權的 QEMU 啟動包裝程式和 `UPAGER_HOST_PERF_SUDO=1`。從核心樹根執行以下 Bash。

```bash
set -euo pipefail
umask 077
src="$PWD/experiments/mglru-userspace/source"
export KERNEL BUSYBOX QEMU UPAGER_HOST_ACCEL=tcg
cd "$(mktemp -d)"
"$src/run-batch-guest.sh" access-scope
runs=()
for pair in 1 2 3
do
    direction=0
    seed=12345
    if [[ $pair == 2 ]]; then direction=1; fi
    if [[ $pair == 3 ]]; then seed=67890; fi
    for mode in host-shadow host-protect
    do
        log="$pair-$mode.log"
        UPAGER_ACCESS_FEED="$mode" UPAGER_TIE_SEED="$seed" \
            "$src/run-batch-guest.sh" "access-tie-cold$direction" | tee "$log"
        runs+=("$(head -1 "$log")")
    done
done
python3 -B "$src/check_access_matrix.py" --protection "${runs[@]}"
```

[身分測試](../source/access-scope.c)另以雙向 pipe 協調父子行程。父行程 mm 不符、錯誤宣告、過期序號、錯誤範圍、非零輸入 generation 都被拒絕。mprotect 還原權限後 64 個匿名頁的頁號仍相同，舊快照回 ESTALE，新快照的 generation 已改變。相同虛擬位址重新映射到其他檔案偏移後，ring 回報撤銷。

依表格順序列出六份 `serial.raw` 的 SHA-256。驗證器另核對主機計數、ACK、開機設定、核心、負載和 daemon 雜湊。

```text
ed0df3b5b84e89d856de965bf14135ca76c08c4dd90fc9db58dc8b1fe0351b0c
01771870568ff52cdbdaf10a9c20e3cb64fb7ec50877555d1478c28a133dffd4
6146a4e424bde20c8d81bbb728b7a25a0211611c18ae126cc2631bc978eadc4e
7e1f2abdd0bd97d86aa277a022ac9c858aee1d5c2829bbe099735721cd891ce5
3713dbddcfc46e96048a51ef063a0946654e10e9b8f183b8363afa6a48c6af4d
9df97fa4247023dd220eee8644d6b2927e640b2bb866429e006f5d9e61c8ab01
```
