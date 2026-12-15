# 由使用者空間選擇一般檔案的回收頁

**在四次不等待 daemon 的 Linux 開機實驗裡，使用者空間共指定 128 頁，實際消失的 128 頁與指定集合逐頁吻合，沒有誤收熱頁。** 在另兩次不啟動 daemon 的開機裡，核心每次都改走原生回收，各釋放 55 頁。四次有 daemon 的實驗各有一批 32 頁。此處的總數按開機分別計算。

2026-12-15 · Linux 7.0.14 x86-64 · QEMU KVM，兩顆 vCPU，768 MiB。一般檔案登記 `fead7b5f9`、第一組測試 `806711902`、核心回退診斷 `9d09e5381`、固定時間負載與驗證器 `69d8ef64f`。以下各客體使用同一 bzImage，KUnit 另行建置。客體執行 classic LRU 及 UPAGER ring，使用者空間 MGLRU 依 timerfd 與 PTE young 選頁。這組測試未使用 PEBS。

## 使用介面

[登記函式](../source/upager_file.h) `upager_file_ring(start, pages, nid)` 回傳帶有 CLOEXEC 的 ring fd，失敗時回傳 −1 並保留 errno。擁有映射的程序須具備 CAP_SYS_ADMIN，處於非 root 記憶體 cgroup。它在現有映射上呼叫此函式，保留映射，將 fd 交給另一程序。實例見[負載程式](../source/regular-live.c)的 worker 和 launch。只清除提供給 daemon 那一份的 CLOEXEC。開啟 ring 後，核心持有登記的引用，應用程式可以關閉控制及登記 fd。

- [新 ioctl](../../../include/uapi/linux/upager_batch.h) `UP_PRE_MGLRU_ENABLE_FILE` 在空白登記 fd 上一次綁定範圍和節點。沒有匿名列。檔案槽位仍為 `8192 + i`，其中 i 從登記起點算起。原有匿名及區塊裝置的登記順序不變。
- [核心](../../../mm/upager_mglru.inc)要求唯讀檔案系統上的普通檔案、無寫入權限的 fd，以及可讀、不可寫的共享映射。只允許完整且對齊的 1–8192 個基礎頁，拒絕 DAX 與特殊映射。唯讀 fd 的共享映射在本核心保留 VM_MAYSHARE，可能沒有 VM_SHARED。樣本和領批時須重新核對檔案、範圍與起始索引。MMU notifier 看到解除映射即撤銷登記。
- [取樣](../../../mm/upager_ring.inc)與[隔離](../../../mm/upager_charge.inc)仍檢查記憶體 cgroup、節點、映射身分、近期存取及實際可回收性。此實驗使用單一映射的乾淨 4 KiB 頁，檔案位於唯讀 ext4。沒有驗證其他檔案系統、可寫檔案、任意工作負載或跨多個映射的通用選頁。same-mm 隔離、M0、M1 和正式 B 沿用原狀。

## 固定時間施壓

每次開機重新掛載一個唯讀 ext4 映像。負載自 258 頁的檔案中，從位移 4096 開始映射 256 頁，檢查初始駐留為零，逐位元組讀取及核對後才開始計時。MADV_RANDOM 限制預讀，MADV_DONTFORK 避免子程序複製檔案映射。負載在 pagerlab 記憶體群組，監督程序及 daemon 在群組外。

[負載](../source/regular-live.c)每 10 ms 掃過指定的 128 個熱頁，共 120 輪。相對起點 1200 ms 時，通知監督程序將 memory.max 設為當下使用量加 16 頁，並停用該組交換。兩條 pipe 只傳送上限設定及解除的時點。**工作負載不讀 daemon 輸出，不等 SAMPLE、ARM 或 DONE。** 監督程序完成設定後，負載最多寫入 128 頁，每頁後檢查 mincore。觀察到缺頁即通知監督程序解除上限，核對原檔每一位元組與壓力頁的寫入值，確認所有頁恢復駐留，最後才等待 daemon 結束。daemon 輸出由 init 在負載結束後收集。

| 模式 | 熱區索引 | seed | 開始寫入 ms | 壓力區間 ms | 檔案缺頁 | 其中熱頁 | 核心回傳 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| off0 | 128–255 | 12345 | 1202.808 | 3.922 | 55 | 0 | 55 |
| live0 | 128–255 | 12345 | 1202.432 | 4.715 | 32 | 0 | 32 |
| live0 重跑 | 128–255 | 12345 | 1202.655 | 4.710 | 32 | 0 | 32 |
| live0 換 seed | 128–255 | 67890 | 1202.459 | 4.798 | 32 | 0 | 32 |
| off1 | 0–127 | 12345 | 1202.452 | 3.700 | 55 | 55 | 55 |
| live1 | 0–127 | 12345 | 1202.426 | 4.753 | 32 | 0 | 32 |

off 保留空閒 ring，不啟動 daemon，不使用 seed 選頁。兩個 off 客體都回收索引 0–54。live 使用 250 ms timer，第三次取樣後從 128 個同分冷頁抽 32 個。[驗證器](../source/check_regular_live.py)獨立重播候選，核對 ARMED、DONE、mincore 遮罩與核心回傳。固定 seed 復現同一組頁，改 seed 後集合改變，冷熱對調則選頁索引全部平移 128。每次的 pgsteal_direct 與實際消失頁數一致，oom 與 oom_kill 均為零。

本表只證明在這組條件下可以由 daemon 改變被回收的具體頁面。off 沒有週期 PTE 觀測，兩邊壓力頁數也不同，區間包括逐頁 mincore、printk 與堆疊傾印，不適合據此判定原生演算法優劣或效能提升。

## 立即回傳與可延後的部分

另見[提名之後才變熱的檔案頁](charge-renewal.md)。後續實驗在負載時鐘的 900 ms 新增讀取，逐頁檢查當下的 recent 遮罩，並在核心配置端核對配額餘量和實際重試分支。

第一波核心堆疊含 `handle_mm_fault → try_charge_memcg → try_to_free_mem_cgroup_pages → do_try_to_free_pages → shrink_node → shrink_lruvec → ub_ring_reclaim`，略去中間輔助函式。診斷開機會將限次 printk 及 dump_stack 寫入核心日誌，客體結束前將日誌傾印至另一個序列埠。這份證據不包含 vmcore。

| 位置 | 立即依賴 | 本次證據與界線 |
| --- | --- | --- |
| [`ub_ring_reclaim()` 入口](../../../mm/upager_charge.inc) | 當下沒有待領批次即回零，略過 ub_ring_take | 兩個 off 客體各記錄 10 次 gate=empty、take=0。只表示該時點看到的狀態 |
| `ub_ring_take()` | 成功取得檔案引用並領批才進入重驗 | live 觀察到領批。新增 busy、unmatched、closing 及呼叫前 flags、context 診斷，這些分支未在本組觸發 |
| `ub_charge_isolate()`、`ub_try_to_unmap()` | 當下依資格、近期存取與解除映射狀態決定移除或保留 | live 各批隔離和實收遮罩均為 ffffffff，recent 和 pageout 都是零。不能推論所有失敗分支都跑過 |
| `ub_ring_complete()`、`ub_ring_reclaim()` | 先發布 DONE 和狀態，再回傳實收數 | live 各批回 32。daemon 可稍後讀取 DONE 與 refault 更新政策 |
| [`shrink_lruvec()`](../../../mm/vmscan.c) | 實收達到尚缺頁數便退出當次呼叫，否則繼續核心掃描 | live 的 prior=0、goal=32、freed=32、satisfied=1。off 的 ring 每次貢獻 0，satisfied=0 |
| `try_to_free_mem_cgroup_pages()`、[`try_charge_memcg()`](../../../mm/memcontrol.c) | 回傳實際進展。配置端還要判斷餘額、stock、配置大小及重試條件 | 請求為 1，目標為 32，實際回傳 32 或 55。未逐一記錄配置端後續選用的重試分支 |

另外的[原生 MGLRU 清單](native-scan-returns.md)包含掃描預算、進度、類別、tier 及停止條件。[使用者回收清單](userspace-reclaim-returns.md)另列交換、DRAIN 以及同步副作用。這些量都必須以核心當下的實際結果為準。

## 其他檢查

- [登記測試](../source/regular-scope.c)在一個獨立客體核對 64 個檔案頁與空匿名列，完整快照及交錯讀取後的增量快照均吻合。錯誤節點、超界、越過檔尾、匿名、私有、區塊裝置及可寫檔案系統被拒絕。失敗後可用原 fd 正常登記，重複登記或擴充失敗。相同位址改映射後回 ESTALE。
- [雙批測試](../source/check_regular.py)另外四次開機，使用既有會等候 ARM 的測試程序，八批共 256 頁。逐批提名、隔離、實收與指定讀回一致，無指定熱頁被回收。一次的第二波 ARM 訊息插入第一波 charge 堆疊尾端。初版驗證器拒收，修正後核對同一份日誌，保留事件順序、必要函式及堆疊結尾的檢查，另驗截斷與錯序反例。
- 原有六次回歸涵蓋登記身分、區塊裝置同分抽籤、兩次匿名交換、區塊裝置反向熱區和原生掃描。匿名兩次各 32 頁由後續 DRAIN 確認，當下該批實收為 0。另有原生回收，不歸入這 32 頁。原生掃描另驗 60 筆紀錄、672 頁實收。
- KUnit 在預設 classic LRU 的獨立核心上通過 36 項，無失敗或跳過。包含無匿名列的 [packed image 測試](../../../mm/upager_ring_test.inc)。啟用原生 MGLRU 的起始測試有 16 項跳過，未作為全數通過的依據。Python 離線測試通過 175 項。
- 先導客體沒有配置透明大頁支援，MADV_NOHUGEPAGE 回 EINVAL。此試次未列入表內。啟動參數固定使用 transparent_hugepage=never，程式允許此項建議在沒有 THP 時回 EINVAL。

## 重跑

需要 x86-64 KVM、含靜態連結支援的 GCC、mkfs.ext4、cpio、gzip、Python 3、QEMU、靜態 BusyBox 及核心建置工具。使用全新的輸出目錄，先依 [README](../README.md) 設定 BUSYBOX、QEMU 的絕對路徑。從核心樹根執行下列 Bash。測試在全新 VM 中執行，主機只建立兩個一般檔案作為虛擬磁碟。

```bash
set -euo pipefail
umask 077
exp=$PWD/experiments/mglru-userspace
src=$exp/source
build=$(mktemp -d)
scripts/kconfig/merge_config.sh -m -O "$build" \
    "$exp/guest-m1-schema.config" "$exp/guest-ring.config"
scripts/config --file "$build/.config" --enable EXT4_FS
make O="$build" olddefconfig
make O="$build" -j8 bzImage
export KERNEL="$build/arch/x86/boot/bzImage" BUSYBOX QEMU
cd "$(mktemp -d)"
"$src/run-regular-guest.sh" regular-scope | tee scope.log
run_group() {
    local checker=$1 item log
    shift
    local runs=()
    for item in "$@"
    do
        log=$(mktemp)
        UPAGER_TIE_SEED="${item#*:}" "$src/run-regular-guest.sh" "regular-${item%:*}" | tee "$log"
        runs+=("$(head -1 "$log")")
    done
    python3 -B "$src/$checker" "${runs[@]}"
}
run_group check_regular_live.py off0:12345 live0:12345 live0:12345 live0:67890 off1:12345 live1:12345
run_group check_regular.py cold0:12345 cold0:12345 cold0:67890 cold1:12345
```

單次執行的第一行是私有結果目錄。serial.raw、kernel.dump 與兩份 manifest 分別提供客體報告、核心日誌和檔案完整性。堆疊可能包含位址和暫存器，僅在本機保存。離線重播能核對紀錄及雜湊，不能重新建立當時的頁面映射。

KUnit 使用另一個輸出目錄。在上述建置之後回到核心樹根，保留 build 變數。

```bash
kt=$(mktemp -d)
cp "$build/.config" "$kt/.config"
scripts/config --file "$kt/.config" --enable KUNIT --enable UPAGER_MGLRU_KUNIT_TEST \
    --disable KUNIT_ALL_TESTS --disable LRU_GEN_ENABLED
make O="$kt" olddefconfig
make O="$kt" -j8 bzImage
timeout -k 4 60 "$QEMU" -machine q35,accel=kvm -cpu host -smp 2,maxcpus=2 -m 768M \
    -nographic -monitor none -nic none -nodefaults -no-reboot \
    -kernel "$kt/arch/x86/boot/bzImage" -serial stdio \
    -append 'console=ttyS0 loglevel=7 kunit.filter_glob=upager-ring kunit_shutdown=poweroff panic=1 oops=panic' \
    >"$kt/kunit.log" </dev/null
grep -F 'upager-ring: pass:36 fail:0 skip:0 total:36' "$kt/kunit.log"
(cd "$src" && python3 -B -m unittest discover -p 'test*.py')
```

## 紀錄指紋

前四行為主核心、設定與 KUnit 的 SHA-256。其後依序為固定時間六次開機、雙批四次及登記一次，每列由左到右為 serial.raw、kernel.dump 的 SHA-256 與測試名稱。

```text
4e5b046d2820e68941b086b07d89cd1dbcc595a1e1a50fb47a6ed3f8a9cc25c8  bzImage
6eb1b2b795eee739c2b460717a8773dacf3b4beb3566eac8505d5ffccdade61d  guest.config
7834bc30443ffeec4cd1d87a638fc6bbde83157374cb94f89aed53ecdfea009d  kunit-bzImage
b5543e9fe9067db11fe561c7f11648b222b910e939365f6a9e163f000840fff6  kunit.log
925596afd78dbefc23e00b6576998c369c169ac15d5d43fc9bf884bad32aad3d  1ef9ad667d788ec609ebe5350b4a372e67b02ede3290a8a7cbdf50b930598181  regular-off0-12345
d158342be3468af0fe228f476336d30d881aebe43e875d70c1b3aad938cabf98  9e8221f54b9f4263705ea15a9685fe4e6e67b78d8f9a987009e2f2f55b04c4fd  regular-live0-12345
47a2fbcf584e29e0575943d7334831496880ea5d863609527e4de91b183cbd18  6d11905a7a25e2fd2e7a8ea326cf8228a95872f0df3fe7f3b75d64226d02646f  regular-live0-12345
cecde4a03243bf6b07b4a026cdea170f13ca46c00db5d0ddd9281707c4eb469e  6abba0e8fbfbda929c09b79f4f10f29e4c48ff7c3e816c2947f48a3ec50438c5  regular-live0-67890
eecad3dbbafcec4e425e5fe50715d9d731c0288e1a205e00451c3194ebb25bf2  823283b1bd8bed7792be488218018621dae177839d9c8e3a30d6531adf0fcfce  regular-off1-12345
8537d9093f17b89427feebc15f30c38ebb3d6fb9811f95e82c16b46bad8e3be8  7399d25a3de713c91b81c4174c239814ff57953e5e81a73ca11b210e33cdba9c  regular-live1-12345
c619e0897a5e5d783699e4000bbde9711b1f452dced833379f25c072bcd875ea  433fa6fb71689fd7c7de8019125192e4e269a7a226120d1a9c4b0c92fea6cbe4  regular-cold0-12345
205ad59c27d7917ff60dc4581893b15884e8d312065be390a53e3c9743c85497  1b34fdf49a361eba98b51de31adfd2de1d2c1a9d5a26ef3acbac1a93d7224f2b  regular-cold0-12345
c30091c3751555678e78c3125a7e42d5282f0bd21f5e54876cd9390418100837  a2a6b7f3c3e120ce52d6de14e445f330e7c3c0108a3f5cd434f007522ee72d95  regular-cold0-67890
ff2f2f1ad9c2b385c428e7c333e3ca6bf6b9121a3593ddef39460defe9ac4f90  c4e12507a400324c9724a0c569cfc361a94176704523660dee3fa71715963637  regular-cold1-12345
e6aa4b93d6eeed0c09050f81a3a0a07f853da5d78a62d550af5b0794e79cb2b0  673a3f884f9b3728304283538b81289280704601a47f01528aef88d7cc4ce8bf  regular-scope-12345
```
