# 跨主機查核 PEBS 資料位址

[唯讀診斷工具](../source/qemu-pebs-diagnose.py)可在新主機先查看本機能力，再對已存檔的 `access-observe` 逐組找出資料位址缺在哪一層。它不啟動客體、不開啟效能事件，也不設定 MSR。輸出的 JSON 不含原始位址、PID 或原始樣本。

## 重播與判讀

按[隔離客體操作步驟](qemu-pebs.md)先保存同一主機上 `qemu-pebs-cap` 的輸出、預設 CPU 及啟用模式的實驗目錄。在實驗的工作目錄中可執行下列命令。`src` 為 `experiments/mglru-userspace/source` 的絕對路徑。

```sh
python3 -B "$src/test_qemu_pebs_diagnose.py"
"$src/qemu-pebs-diagnose.py" --local --kvm-cap kvm.cap \
    "$(head -1 control.log)" "$(head -1 opt-in.log)"
```

- `--local` 讀取執行診斷當下的 CPU 旗標、KVM 參數及 sysfs 各 PMU 的 `max_precise`、`mem-loads`。這些只是觀察值。若重播他機紀錄請省略此選項。
- `--kvm-cap` 讀取已儲存的主機 KVM 能力，並重新解碼格式及 baseline。省略時標為 `kvm_not_measured`。單獨提供這一項或 `--local` 就能先做能力盤點。
- 客體資料夾可傳入多個，每個都會核對 `manifest.after`、`serial.raw`、`qemu-cpu.txt`，並沿用 [access-observe 驗收器](../source/check_access.py)核對停用、主要事件、可選事件及 PTE 讀回。診斷不按 CPU 型號決定能力。主要事件由客體 sysfs 取得，仍須符合現有驗收器所認得的編碼。特定機型才可使用的 ALL_LOADS 控制在其他機型允許回覆 `unsupported_model`，不移植該機型的 raw event。
- 退出碼 **3** 表示沒有一組完成 PEBS 資料位址驗收，包括只做能力盤點時。**0** 表示至少一組有可核對的資料位址，仍須查看各組的 `address`。**1** 表示證據錯誤或檔案無法讀取。原有[精確樣本核對工具](../source/qemu-pebs-check.py)的退出碼獨立，精確 IP 旗標本身無法識別資料頁。

## 如何定位限制

| 診斷結果 | 判讀 |
| --- | --- |
| `kvm_no_pebs_format` | 此主機的 KVM 沒有宣告可傳入的格式。主機的 PEBS 旗標不足以保證 guest 取得支援 |
| `kvm_format_not_exposed_to_guest` | KVM 有非零格式，guest 僅看見 fmt0。可以用同機、同核心及同負載的 opt-in 模式做對照 |
| `kvm_guest_match` 和 `basic_only_no_meminfo` | 格式已傳入，但本核心的格式 4 至 6 缺少 baseline 時只會設定基本紀錄。換事件無法加出 MEMINFO |
| `extra_msr_unavailable_ldlat_unlisted` | 需要額外暫存器的事件開啟時回傳 ENXIO，且 KVM 列表缺少 LD_LAT_THRESHOLD。這與 perf 權限不足分別判斷 |
| `legacy_event_specific` 或 `adaptive_needs_raw_meminfo` | 有候選記錄格式，仍要由該機可用的記憶體事件產生短窗內能對回頁面的原始紀錄 |
| `unknown_record_format`、`guest_format_not_reported` 或 `inconsistent_capabilities` | 保留未知或矛盾狀態，先核對客體輸出及主機能力是否配對，不能直接宣告通過 |

[QEMU 寫入端](https://github.com/qemu/qemu/blob/v10.2.1/target/i386/kvm/kvm.c#L3868-L3878)只能使用 KVM 提供的能力。[VMX 的設定檢查](../../../arch/x86/kvm/vmx/vmx.c#L2622-L2632)要求 PEBS 相關位元一致，另查 DS、DTES64 和 CPU 型號。此版 [KVM 會移除 baseline](../../../arch/x86/kvm/vmx/vmx.c#L8163-L8187)。在客體，[ADDR、PHYS_ADDR 和 DATA_SRC](../../../arch/x86/events/intel/ds.c#L1702-L1723)都需要 MEMINFO。[啟用條件](../../../arch/x86/events/intel/ds.c#L1785-L1793)及 [DATA_CFG 寫入條件](../../../arch/x86/events/intel/ds.c#L1904-L1916)均要求 baseline。因此，本環境即使更改取樣欄位或事件週期，也無法由基本紀錄恢復資料位址。

## access12 至 access14 實測

| 組別 | 客體格式 | ALL_LOADS 兩窗精確樣本 | ADDR 等於零 | 遺失 / 溢位 | 節流相關紀錄 |
| --- | --- | --- | --- | --- | --- |
| access12，預設 | fmt0- | 開啟失敗，errno 95 | 無樣本 | 不適用 | 不適用 |
| access13，啟用 | fmt5+ | 19、123 | 142 / 142 | 0 / 0 | 0 |
| access14，啟用 | fmt5+ | 49、201 | 250 / 250 | 0 / 0 | 2 |

三組的 `mem-loads` 均為 errno 6。兩個啟用客體與 KVM 格式 5、baseline 0 一致。392 筆精確樣本全無資料位址，access14 另有一次節流及恢復。**本環境 PEBS 資料位址未驗證，繼續使用 PTE young。**

在能提供記憶體資料紀錄的環境，須核對兩個熱區相反的完整時間窗。每窗至少八筆有效命中、至少四個熱頁，冷區零命中，PID、TID、時間及頁歸屬須正確，且無遺失、溢位、節流或漏窗。診斷另要求對應事件的每筆樣本都有精確 IP 旗標。單元測試只驗條件分流，硬體判讀仍以私有 `serial.raw` 中的原始紀錄為準。依序列出三組 SHA-256。

```text
access12  e7eac9b96f138e9f235f10df41595fa465f95a45ff743d1c686f6184fde53eec
access13  c187ddbd7ab31f3a095f4b81d3a1fb140f3cca52b7b59be80ad06a6b9ddbfb60
access14  70fa41bcc1fea5d24380e6c74064608d0c2b9fb7ee7de98af73d143b0dd985db
```

## QEMU 執行身分對照

**在這台主機上，以 root 執行 QEMU 仍取不到 PEBS 資料位址。** 六組記錄的 `manifest.before` 與 access13 完全相同。逐檔重算核心、initrd、init、所有客體執行檔及唯讀資料磁碟的 SHA-256 均相符。可寫 swap 磁碟只比較開機前的雜湊。核心與 initrd 分別為 `408f5987a982aac0a1b4a515ac275211a1939e9f6a6572e581985a9bf5d328b3`、`c432db4871289c403fd84c867ed20283c487dda3691411fa319a04ae3b9e75bb`。

各組 `manifest.after` 的 `qemu-identity.txt`、`qemu-cpu.txt` 和 `serial.raw` 均通過 SHA-256 重算。每份身分紀錄都只列出一個宿主 QEMU 行程。user 三組使用同一個非零 EUID，root 三組的 EUID 均為 0。這次切換也改變了行程的有效群組，客體內採樣程式相同。兩種身分各有一組預設 CPU 對照和兩組啟用測試。

| 組別 | QEMU EUID | 客體格式 | ALL_LOADS 兩窗精確樣本 | 有效資料位址 | 節流相關紀錄 |
| --- | --- | --- | --- | --- | --- |
| user-host | 非零 | fmt0- | 開啟失敗，errno 95 | 無樣本 | 不適用 |
| root-host | 0 | fmt0- | 開啟失敗，errno 95 | 無樣本 | 不適用 |
| user-pebs | 非零 | fmt5+ | 48、196 | 0 / 244 | 2 |
| root-pebs | 0 | fmt5+ | 38、211 | 0 / 249 | 2 |
| user-retest | 非零 | fmt5+ | 18、203 | 0 / 221 | 2 |
| root-retest | 0 | fmt5+ | 32、211 | 0 / 243 | 2 |

`qemu-pebs-check.py` 以各自的預設組為對照，四個啟用組均通過精確事件檢查。非 root 取得 465 筆，root 取得 492 筆，合計 957 筆 ADDR 全為零，遺失及溢位均為零。六組 `mem-loads` 均回傳 errno 6，PTE 對照均通過。`qemu-pebs-diagnose.py` 回傳 3，四個啟用組均顯示格式 5、baseline 0，仍缺 MEMINFO。保留非 root 的 KVM 執行方式及 PTE 回退。各組 `serial.raw` 的 SHA-256 如下。

```text
user-host    cb518c8968219c7f5fbfbb09c7a6dc6760eaebbc3ff70d7913b8fc58e81afdd9
root-host    7a70534f4465f22e26b513d9eca3fdb60adf1025321940252ad00f19b8c60a13
user-pebs    9f114ae4b8a841830c41f2032ccdb3184e8c3d70c9bb3859c58928fa49b7a15d
root-pebs    49d6d9f63e83059942cb6a0f8b8b4b55b0a7091b59a685368b92a173c4b6c713
user-retest  7fee8acb1e719e1d38f4746d8aeb8efaf7d21acbac00342de6cc5e39def2b29a
root-retest  4e630b496d288038de6460054f515e037bea7323949a9f6d0619b574de32f76e
```

## 上游支援與本機參數

查核日期為 2026-12-15。主機 Linux 7.0.0-44-generic、Intel Xeon 674X、KVM 的 enable_pmu 為 Y，主機 CPU 旗標有 pebs 和 arch_perfmon。客體 Linux 7.0.14，兩個 vCPU。以下四次使用相同核心與另一份只列舉能力的 initrd，以 root 啟動 QEMU 10.2.1。這組沒有開 perf 事件，取樣結果另見前一節。

| QEMU 的 `-cpu` | 兩個 vCPU 的 pebs / arch_perfmon | 客體開機訊息 |
| --- | --- | --- |
| `host,pmu=off` | 1 / 0 | 僅軟體事件，沒有 PMU driver |
| `host` | 1 / 1 | Intel PMU，PEBS fmt0- |
| `host,pmu=on` | 1 / 1 | Intel PMU，PEBS fmt0- |
| `host,migratable=off,pmu=on` | 1 / 1 | Intel PMU，PEBS fmt5+ |

三組啟用 PMU 的客體都列出 8 個一般計數器與 3 個固定計數器。開事件前的 sysfs `caps/max_precise` 都讀到 0。單看這些值會漏掉啟用組實際取得的精確樣本。兩個額外的停機狀態啟動測試都以狀態 1 結束，`host,pmu=on,pebs=on` 和 `host,pmu=on,pebs-fmt=5` 分別回報找不到 pebs 和 pebs-fmt 屬性。

- [2020 年提案](https://patchew.org/QEMU/1583490005-27761-1-git-send-email-luwei.kang%40intel.com/1583490005-27761-2-git-send-email-luwei.kang%40intel.com/)提過 pebs。[2026 年 3 月的 v3](https://patchew.org/QEMU/20260304180713.360471-1-zide.chen%40intel.com/20260304180713.360471-12-zide.chen%40intel.com/)提出 pebs-fmt，[6 月的 v4](https://patchew.org/QEMU/20260604025546.19378-1-zide.chen%40intel.com/)明列移除 PEBS 相關補丁。核對 [QEMU 11.1.0 的 CPU 特徵](https://github.com/qemu/qemu/blob/v11.1.0/target/i386/cpu.c#L1621-L1636)與 [KVM 寫入端](https://github.com/qemu/qemu/blob/v11.1.0/target/i386/kvm/kvm.c#L4088-L4100)也沒有這兩個選項。11.1.0 僅核對原始碼，本機實跑版本為 10.2.1。
- [Linux 7.0 VMX](https://github.com/torvalds/linux/blob/v7.0/arch/x86/kvm/vmx/vmx.c#L8160-L8185)清掉 baseline，與本機讀出的 KVM 能力一致。[客體 perf 的格式選擇](https://github.com/torvalds/linux/blob/v7.0/arch/x86/events/intel/ds.c#L3382-L3415)和[記憶體欄位設定](https://github.com/torvalds/linux/blob/v7.0/arch/x86/events/intel/ds.c#L1703-L1723)說明格式 5 的基本紀錄缺少資料位址。更換 QEMU 或以 root 執行都不能單獨保證取得 MEMINFO。不擴充 KVM 所宣告的能力。

## 位址歸屬

[Intel 定義的 Data Linear Address](https://perfmon-events.intel.com/glossary/)指被取樣存取的資料線性位址。[客體 PEBS 設計](https://lkml.iu.edu/2112.1/03247.html)將紀錄交給 guest Debug Store。這裡由客體 perf 監測客體內的 workload。若紀錄含有效位址，應依受測行程的虛擬位址區間定位，保留原始紀錄。切勿把它當 QEMU 行程或 daemon 自己的指標。精確 IP 旗標只涉及指令位置。

[KVM 的位址空間](https://docs.kernel.org/virt/kvm/x86/mmu.html)分為 guest virtual、guest physical、host virtual 與 host physical。若改在 host 取樣，必須先識別當時的執行上下文及欄位種類。即使知道 guest 實體頁，也可能有多個 guest 行程或虛擬頁映射該頁。不能假設固定偏移或只靠 QEMU PID 回推唯一的受測頁。對本工作負載，ADDR 為零沒有可用資訊，不能以指令位址代替。
