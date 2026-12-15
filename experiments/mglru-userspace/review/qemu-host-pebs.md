# 從 QEMU 的主機 PEBS 樣本換算客體實體頁

**本機 TCG 可以辨識受控負載的熱頁。KVM 的主機取樣未命中負載。** 測試使用 Intel Xeon 674X、主機 Linux 7.0.0-44-generic、QEMU 10.2.1、客體 Linux 7.0.14，兩顆 vCPU。TCG 在主機執行轉譯後的程式碼，透過[軟體 MMU](https://www.qemu.org/docs/master/devel/tcg.html)存取客體 RAM。KVM 路徑中，[Linux 7.0 的 Intel PMU 切換](https://github.com/torvalds/linux/blob/v7.0/arch/x86/events/intel/core.c#L5005-L5068)在進入客體時遮蔽主機 PEBS，客體事件另用 guest Debug Store。客體內自行開啟事件的[格式與權限測試](qemu-pebs-portability.md)另計。

## 直接呼叫 host Linux

[daemon](../source/upager-ringd.c) 使用 `--access-feed host-linux` 時，由[客體端](../source/host-perf-client.h)透過專用 ttyS1 請求啟停固定事件。[啟動程式](../source/qemu_host_perf.py)以私有 UNIX socket 的 SO_PEERCRED 核對 QEMU，經 QMP 取得 vCPU 0 的執行緒。[主機程式](../source/host-vcpu-perf.c)核對執行檔、執行緒、程序與映射，再對這個執行緒呼叫 [perf_event_open](https://man7.org/linux/man-pages/man2/perf_event_open.2.html)。檔案描述符由主機持有。未更動主機核心、KVM 或 QEMU 二進位，也沒有轉送任意客體 syscall。這次 QEMU 與採樣輔助程式均經 sudo 執行。

- 限 Intel signature `a06d1`，ALL_LOADS 事件 `0x81d0`，`precise_ip=2`，只收主機使用者態，排除 guest。KVM 組另數 guest cycles，TCG 組另數主機執行緒 cycles。為控制樣本量，週期分別是 257、8191。兩組不做效能或取樣率排名。
- 單一 2 GiB 私有 memfd 讓 QEMU 有連續的**主機虛擬**映射。2 GiB 是長度。基址 B 每次由 QEMU 的 RAMBlock 取得，另核對 /proc 的 VMA。每次觀察前後核對 system FlatView、可寫性、偏移與映射缺口，再用 [gpa2hva](https://github.com/qemu/qemu/blob/v10.2.1/monitor/hmp-cmds-target.c#L240-L283) 雙向檢查六個位置。
- 僅在本配置已驗證的半開區間 `[B + 1 MiB, B + 2 GiB)` 中，`GPA = HVA − B`。排除低端韌體區、ROM、其他映射、沒有位址的紀錄與主機程序的其他存取。不能套用到 guest 行程 VA 或主機實體位址，也不要求主機實體 RAM 連續。
- 每窗最多傳前 32 個不同的客體頁號。daemon 經 `up_ring_lookup_pa()` 與 `up_ring_slot_since()` 比對當前仍有效的同一頁，分開記錄命中、類型、區間與 young。主機事件只作診斷，不能單獨證明客體行程身分。實際選頁仍用 [PTE 與同分抽樣](daemon-access-feed.md)，核心在回收前重驗。取樣缺失不代表頁冷。

## 八次開機對照

每次有兩個計時窗。RAM 欄計入通過範圍檢查的所有樣本，送出欄計每窗去重且有上限的頁數，命中欄計成功對到註冊頁的次數。同一頁跨窗可重複計數。

| 模式 | seed | 熱半區 | 精確樣本 | 非零 ADDR | RAM | 送出 | 兩窗命中 |
| --- | ---: | --- | ---: | ---: | ---: | ---: | --- |
| KVM 1 | 12345 | 後 | 497 | 497 | 0 | 0 | 0、0 |
| KVM 2 | 12345 | 後 | 497 | 497 | 0 | 0 | 0、0 |
| KVM 3 | 67890 | 後 | 211 | 211 | 0 | 0 | 0、0 |
| KVM 4 | 12345 | 前 | 211 | 211 | 0 | 0 | 0、0 |
| TCG 1 | 12345 | 後 | 3268 | 3268 | 104 | 50 | 8、6 |
| TCG 2 | 12345 | 後 | 3054 | 3054 | 114 | 49 | 7、9 |
| TCG 3 | 67890 | 後 | 3306 | 3306 | 111 | 49 | 7、5 |
| TCG 4 | 12345 | 前 | 3365 | 3364 | 110 | 48 | 6、9 |

TCG 共 12,993 筆，439 筆落在 RAM。傳送的 196 次頁號中有 57 次命中，42 次在後半熱區，對調後 15 次在前半熱區。57 次全部 PTE young，冷區及匿名頁皆零。KVM 共 1,416 筆，均在 RAM 範圍外。各窗核對兩端計數，無遺失或溢位。兩組各實收並指定讀回 256 頁，固定 seed 有序重現、換 seed 改變集合、冷熱互換後逐項位移 128 頁。這裡只核對頁和熱區，位元組級驗證另用獨立程式。

同一客體內的[三分鐘熱頁切換測試](qemu-pebs-minute.md)另比對每筆 RAM 樣本的位元組位移。該測試沒有回收壓力，與上述八次開機分開統計。後續的[第二映射測試](host-pebs-selection.md)新增獨立的 `host-protect` 模式，驗證樣本對實際選頁的影響。

## 重跑

從核心樹根依 [README](../README.md) 設定 KERNEL、BUSYBOX、QEMU。在這台實驗機，QEMU 指向經授權的專用啟動包裝程式。若主機需要 sudo 啟動採樣程式，限在可信的實驗樹和私有目錄明確設定 `UPAGER_HOST_PERF_SUDO=1`，預設不提權。

```sh
set -eu
umask 077
src=$PWD/experiments/mglru-userspace/source
cd "$(mktemp -d)"
export UPAGER_ACCESS_FEED=host-linux UPAGER_QEMU_PEBS=1
for accel in kvm tcg
do
    export UPAGER_HOST_ACCEL=$accel
    UPAGER_TIE_SEED=12345 "$src/run-batch-guest.sh" access-tie-cold0 >"$accel-1.log"
    UPAGER_TIE_SEED=12345 "$src/run-batch-guest.sh" access-tie-cold0 >"$accel-2.log"
    UPAGER_TIE_SEED=67890 "$src/run-batch-guest.sh" access-tie-cold0 >"$accel-3.log"
    UPAGER_TIE_SEED=12345 "$src/run-batch-guest.sh" access-tie-cold1 >"$accel-4.log"
    python3 -B "$src/check_access_matrix.py" "$(head -1 "$accel-1.log")" \
        "$(head -1 "$accel-2.log")" "$(head -1 "$accel-3.log")" "$(head -1 "$accel-4.log")"
done
```

以下依 KVM 1–4、TCG 1–4 列出 serial.raw 的 SHA-256，原始位址與頁號均不進入輸出檔。

```text
c442eeaa697e8b684fdc29566ca39216601f737a63725ffbc0ba3af5f2767a8c
1435266e1eae342a96bcd30bf6dab88931baa506cfee0d639e0663cd56f1c642
a8d5c4dea2e07660c38a37a0b0ce5d7efcb1495e01485da337be2dcce1c4acb0
2d47db3029783397ccf3f35e11f504a30f17722b00890211464e2a239bb595c9
8333a20ffa1bf37287719dea354911f54885163548737896bd8ccf231721e16f
4ceefb902814192f25648a0e6585b99b21da9e70554a10922407a843682c9af8
4c5d714fb896fcaf5c0bcba94fe6d0eee67c66f51096b69133ce7af8b802b1ad
471de50c3068acaed8ff3d9d50e89e19c5c0231bed53cc2b6cd7db7605acd220
```
