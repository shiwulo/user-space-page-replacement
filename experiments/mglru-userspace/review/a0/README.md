# A0　隔離 guest 的 tracefs 與 perf 開啟診斷

2026-12-14 以 Q35/KVM、2 vCPU、768 MiB、無網路、無外接磁碟開機一次。使用整合候選映像，與原 M0 及後續批次策略映像分開記錄。完整輸出含核心位址，僅在本機保存。[去識別摘要](observed.json) 以事件 ID 對應名稱和非 common 欄位數，ID 僅對該次開機有效。

| 檔案 | SHA-256 |
|---|---|
| bzImage | `2e1f230f86ae265e267b78196c81e476bb69690ec44f3471d9a078c0a9f88e35` |
| vmlinux | `0758207b140c548cdb983e01c8766636108134d351943428fd65e3751a4b1ad8` |
| initrd | `e25c5cf2224ee1ed81ddcc3314624abbe78433985ca419fc627f7c8b9997cd45` |
| 靜態 perf-check | `a87bac684f8dfa86d59fdffc5fcf600aceaae3d6b3e163490447480ab98083e9` |

同次開機的 config.gz 解壓後與建置設定雜湊相符。online、present、possible 都為 0-1。9 個事件的 81 個欄位符合 [v1.0](../M1-ABI-v1.0.md) 的名稱、型別、順序、位寬與符號，以及本次 x86-64 自然對齊預期偏移。每個事件在每顆 CPU 上各開啟一次並取 PERF_EVENT_IOC_ID，18 個 ID 皆有效且互異。六個入口及 canary 均出現在 kallsyms 與 available_filter_functions。前後 kprobes 清單為空。bpf_stats_enabled 讀值為 0。

本診斷只開啟 disabled perf event，未附掛 BPF、啟用計數或執行回收。未證明逐 CPU 陽性、熱插拔全窗狀態或 A1/B/A2。更換映像就要重新擷取。

## 重跑方式

以此目錄為起點，用靜態 BusyBox 和下列檔案建立獨立 initramfs。init 只供隔離 guest 開機。以同版 Linux 設定開機，將完整序列輸出保存為私有檔案。

```sh
mkdir -p "$ROOT"/{bin,proc,sys,dev,capture}
install -m 0755 "$BUSYBOX" "$ROOT/bin/busybox"
install -m 0755 init "$ROOT/init"
gcc -std=gnu11 -O2 -Wall -Wextra -Werror -static perf-check.c -o "$ROOT/bin/perf-check"
(cd "$ROOT" && find . -print0 | cpio --null -o -H newc | gzip -1) > initrd.gz
```

擷取後執行 `python3 verify.py "$SERIAL"` 與 `python3 -B test_capture.py "$SERIAL"`。驗證器在記憶體內核對 guest 回報的雜湊並讀取封包。八個內容變異和三個封裝異常均被拒絕。腳本僅適用於本專案可信、受控的本機擷取檔。
