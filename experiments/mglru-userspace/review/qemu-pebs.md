# QEMU 實機 PEBS 驗收

後續的[跨主機診斷與執行身分對照](qemu-pebs-portability.md)整理了上游補丁、CPU 選項、客體旗標、位址歸屬，以及六組同映像的 root 與一般使用者實測。

**客體可取得精確事件樣本。PEBS 資料位址在本環境仍未驗證。** 兩次啟用測試合計取得 450 筆使用者態 `PERF_RECORD_SAMPLE`，每筆都帶 `PERF_RECORD_MISC_EXACT_IP`，每筆資料位址都為零。這個旗標描述指令精度，不能用來判斷資料頁。取樣的內容為 TID、TIME 和 ADDR，沒有收集 IP。使用者空間選頁仍採 PTE young，缺少硬體樣本的頁保持未知。

## 同一環境的客體對照

Intel Xeon 674X，CPUID signature `a06d1`，KVM，QEMU 10.2.1，兩顆 vCPU，Linux 7.0.14。使用同一核心、init 及取樣程式。每次以新的客體和磁碟執行。每窗 8 ms，負載輪流讀取 512 個基頁中的前半及後半，事件週期 16381，`precise_ip=2`。先傳入 `--disabled` 驗回退，再開 `mem-loads`，最後以 `--all-loads` 執行獨立的精確度測試。

| 客體 | CPU 選項 | 核心報告 | ALL_LOADS 兩窗精確樣本 | 有效資料位址 | lost / overflow | 節流相關紀錄 |
| --- | --- | --- | --- | --- | --- | --- |
| access09 | `host` | fmt0- | 開啟失敗，errno 95 | 未取得 | 不適用 | 不適用 |
| access10 | `host,migratable=off,pmu=on` | fmt5+ | 27、172 | 0 / 199 | 0 / 0 | 0 |
| access11 | 同上 | fmt5+ | 50、201 | 0 / 251 | 0 / 0 | 2 |

三次 `mem-loads` 都以 errno 6 結束。access11 的節流相關紀錄獨立計數，不計入樣本。精確度通過只證實取到符合範圍的精確事件，不表示樣本足以量測資料頁熱度或支援跨主機遷移。

## 為何設定有效，資料位址仍缺失

- [QEMU 10.2.1 的 CPU 功能過濾](https://github.com/qemu/qemu/blob/v10.2.1/target/i386/cpu.c#L7491-L7581)會依 `migratable` 篩選 KVM 能力。[PERF_CAPABILITIES 欄位](https://github.com/qemu/qemu/blob/v10.2.1/target/i386/cpu.c#L1584-L1599)沒有把 PEBS 格式列為具名可遷移特徵。[KVM 寫入端](https://github.com/qemu/qemu/blob/v10.2.1/target/i386/kvm/kvm.c#L3868-L3878)另取可用能力與 CPU 設定的交集。這次只在一次性客體明確關閉可遷移性篩選，會連帶改變其他 CPU 特徵。預設仍使用 `host`。
- [唯讀 KVM 探針](../source/qemu-pebs-cap.c)在此機取得 `IA32_PERF_CAPABILITIES=0x225c0`，格式 5、baseline 位元 0。支援清單包含 DS_AREA、PEBS_ENABLE、PEBS_DATA_CFG，沒有 LD_LAT_THRESHOLD。能列出一個 MSR 不保證該 vCPU 可以使用它。[VMX](../../../arch/x86/kvm/vmx/vmx.c#L8163-L8187)移除了 adaptive PEBS 的 baseline 能力，[Intel vPMU](../../../arch/x86/kvm/vmx/pmu_intel.c#L186-L196)對 DATA_CFG 另查 baseline。此處不更改主機核心、模組設定或能力位元。
- `mem-loads` 的 `config=0x1cd, config1=3` 需要 [LDLAT 額外暫存器](../../../arch/x86/events/perf_event.h#L649-L651)。若客體[探測](../../../arch/x86/events/intel/core.c#L7444)無法存取額外暫存器，[事件設定](../../../arch/x86/events/core.c#L176-L193)會回傳 `ENXIO`，與本次觀測一致。
- `MEM_INST_RETIRED.ALL_LOADS` 的 `config=0x81d0, config1=0` 避開了 LDLAT。客體 Linux 在[格式 5 且缺少 baseline 時只使用基本紀錄](../../../arch/x86/events/intel/ds.c#L3398-L3425)，[資料位址需要 MEMINFO](../../../arch/x86/events/intel/ds.c#L2548-L2578)。後續若有提供相應記錄的環境，仍須重做雙窗位址對照才可採用。單靠這次的 QEMU 參數不會補出位址。

## 重跑與查核

依 [README](../README.md) 準備 `KERNEL`、`BUSYBOX` 和 KVM 版 `QEMU`，從核心原始碼根目錄執行。探針需要讀取 `/dev/kvm` 的權限。每次只啟動一台客體。命令中的 stdout 檔案第一行就是原始紀錄目錄。

```sh
set -eu
umask 077
src=$PWD/experiments/mglru-userspace/source
work=$(mktemp -d)
cd "$work"
cc -std=c11 -O2 -Wall -Wextra -Werror "$src/qemu-pebs-cap.c" -o cap
./cap >kvm.cap
UPAGER_QEMU_PEBS=0 "$src/run-batch-guest.sh" access-observe >control.log
UPAGER_QEMU_PEBS=1 "$src/run-batch-guest.sh" access-observe >opt-in.log
python3 -B "$src/qemu-pebs-check.py" --kvm-cap kvm.cap \
    --control "$(head -1 control.log)" "$(head -1 opt-in.log)"
```

[重播程式](../source/qemu-pebs-check.py)只驗這個 Granite Rapids 型號的精確事件。它會核對兩份 manifest、`qemu-cpu.txt`、`serial.raw`、客體格式、PID/TID、時間、原始樣本旗標及 PTE 對照。可用 `--kvm-cap` 比對客體與主機 KVM 的格式，`--control` 比對預設客體及工作負載。退出碼 0 表示有精確樣本，3 表示精確事件未驗證，1 表示紀錄有誤。資料位址依輸出的 `data_address` 欄獨立判讀。精確度與位址都不替代 M0、正式 B 或實際回收驗收。

原始紀錄含客體位址，只保留在私有實驗目錄。可用以下 SHA-256 核對本次的 `serial.raw`。

| 客體 | SHA-256 |
| --- | --- |
| access09 | `d2247aef61f678779ad5d0b3dd87d07b3f5f953229df23b04a4dc5d40b98d297` |
| access10 | `c4193abf08c4ab1c126c74fd511dbffb28713774532c1a21fd4db394992d984d` |
| access11 | `0d46e65b1906159d859e977ce9163c2939fa0ff20044cbf86870050068150301` |
