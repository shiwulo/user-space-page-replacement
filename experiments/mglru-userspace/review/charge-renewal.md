# 提名之後才變熱的檔案頁

2026-12-15，Linux 7.0.14 x86-64，KVM，2 vCPU，768 MiB。**在 128 個候選頁中有 64 個突然變熱時，沿用舊清單的兩次開機各實收 16 個使用者指定的冷頁，核心另收走 25 個熱頁。撤回舊提名並按新 PTE 重新選頁後，兩次各實收 32 個冷頁，原生掃描與熱頁損失都是 0。** 另外做了全部變熱的對照。原生回收仍會在記憶體不足時繼續。

核心 `6e889b0a2`，daemon `15204a570`，客體與驗證器 `a951065ec`。此處使用者空間維護 MGLRU，核心用 classic LRU 執行隔離和回收。一般開機不啟用新診斷。試驗沒有用 PMU 資料。

## 同一份負載，兩個方向

[負載](../source/regular-live.c)登記唯讀 ext4 檔案中連續 256 頁。方向 0 的初始冷區是 0–127，方向 1 是 128–255。原熱區每 10 ms 讀一次，共 120 次。daemon 使用 250 ms 的 timerfd，在第三份清單從同分頁隨機提名 32 頁。到 900 ms，負載額外讀取原冷區開頭的 64 或 128 頁，每 10 ms 一次共 30 次。到 1,200 ms，負載要求監督程序設定 memory.max，隨後逐頁寫入壓力區。負載不看 daemon 輸出。時鐘由負載自行控制，核心日誌另驗證首次新增讀取的標記位於第一批 ARM 之後。

| 模式 | 新增讀取 | 舊批結果 | 新批實收 | 原生實收 | 總缺頁 | 當下熱頁缺失 | 方向 0／1 施壓時間（ms） |
| --- | ---: | --- | ---: | ---: | ---: | ---: | --- |
| late | 64 | 16 實收、16 近期存取 | 0 | 25 | 41 | 25 | 5.676／4.407 |
| renew | 64 | 取消 32 | 32 | 0 | 32 | 0 | 4.999／5.046 |
| flip | 128 | 32 近期存取 | 0 | 55 | 55 | 55 | 5.811／5.747 |
| empty | 128 | 取消 32 | 0 | 55 | 55 | 55 | 3.684／3.698 |

每格頁數是單次開機的數值，兩個方向一致。時間含逐頁 mincore、診斷與堆疊開銷，無法由此比較效能。舊批持有上限為 3,000 ms，重新提名組同時縮短為 500 ms 並開啟 `--renew-on-timeout 1`。對照量到的是兩項設定合併的結果。

- late 的實收遮罩是 `cb38c578`，近期存取遮罩是 `34c73a87`。方向 0 有 9 個被使用者清單跳過的頁面仍在原生回收後缺席，方向 1 有 0 個。全程只看提名與缺頁的交集，會分別誤算成 25 與 16 個命中。真正的使用者實收兩次都是 16 頁。
- renew 第四次取樣看見 192 頁 young，從其餘 64 頁抽 32 頁。新舊提名有 7 頁重疊，這 7 頁先撤回，後來才經第二批實收。種子 12345 重跑得到相同的有序清單，換成 67890 後集合改變，方向對調後頁號逐項平移 128。四次 renew 共實收 128 頁。
- flip 和 empty 的所有頁都已變熱。flip 的已領批次有 32 個 recent，未進入隔離。empty 重新取樣後可選數為零，沒有第二次 ARM。兩種模式都由原生路徑補足需求。每次讀回後逐位元組核對原檔及壓力頁，256 頁全數駐留，沒有 OOM。
- 額外兩次回歸維持[原有測試](regular-file-reclaim.md)行為。live0 清單實收 32 頁且熱頁損失 0，off1 沒有 daemon，原生實收 55 頁。

## 立即回傳的依賴

| 位置 | 後續決定 |
| --- | --- |
| [up_ring_cancel](../source/upager_ring.c#L1454) | 必須檢查 ioctl 和 CQ 中相符的 DONE。若已領批，先處理競爭完成的結果。EBUSY 有界重試，缺少結果不能重選 |
| [upm_withdraw](../source/upager_mglru.c#L960) | 只對已確認取消的提名歸還身分，保留熱度及可用世代內的位置，清除資格直到下次觀察。取消在摘要中也計入 rejected，不能算成實收或重新載入 |
| [rd_after_armed_settled](../source/upager-ringd.c#L1317) | 撤銷及待處理 DRAIN 優先。正常到期且確認取消後才安排立即取樣。回到事件迴圈仍先處理停止條件。新清單須再次核對身分及 PTE。通知本身不授予回收資格 |
| [ub_ring_reclaim](../../../mm/upager_charge.inc) 與 [shrink_lruvec](../../../mm/vmscan.c#L6204) | 當下需要真正釋放的頁數。達到 32 頁才提早返回，不足就繼續既有掃描。原生以批次工作，可能超過目標 |
| [try_charge_memcg](../../../mm/memcontrol.c#L2489) | 收到實際回傳值後，先看當次配額餘量。10 個診斷客體的餘量都足以重試這 1 頁。5 次由 consume_stock 成功，5 次由 page_counter_try_charge 成功。無須等待使用者回覆 |

新選項限單批、使用種子的 PTE 檔案模式，持有時間至少涵蓋一個取樣間隔。期間若有其他執行緒先領批，核心仍使用當下合格的清單。取消與下一次 ARM 之間仍有短暫空窗。這是選用的使用者空間政策，沒有在核心加等待機制。

## 證據和重跑

從 `c537c74f5` 乾淨匯出後，239 項 Python 測試通過，12 份原始紀錄也全部重播成功。另開機跑 renew1，實收 32 頁且熱頁損失為 0。分別改動一份 renew0 副本中的取消原因、可選數、種子、配額餘量、取消命令及原生實收，每次重算雜湊，六個反例均被拒絕。

[檢查程式](../source/check_regular_live.py)先驗同一開機的資料和二進位雜湊，獨立重播種子及提名順序。[核心核對](../source/check_charge_decision.py)還要求 `upager_charge_trace=1` 和 `upager_reclaim_trace=1`，按 tid、cgid、序號及順序驗證 ring 命令、呼叫堆疊及每次回傳。每個紀錄點最多 16 筆。原生數字在 [inactive 掃描](../../../mm/vmscan.c#L2256) 和 [實收](../../../mm/vmscan.c#L2291) 的原始計數處另存，不用總數差值推估。這組只有一個節點與一筆 charge，要求 pgscan_direct、pgsteal_direct 分別與兩條路徑的掃描及實收和相等，同時核對讀回前的缺頁遮罩。多執行緒或多節點不可直接套用。

診斷開機使用 printk 和 dump_stack，另一路序列埠保存核心日誌。已核對 `handle_mm_fault → try_charge_memcg → try_to_free_mem_cgroup_pages → do_try_to_free_pages → shrink_node → shrink_lruvec → ub_ring_reclaim` 的可靠框架，及回到配置者後的分支堆疊。缺額時排空 stock、重試耗盡、強制計費和 OOM 等分支已加限次記錄，本次未觸發，僅有原始碼依據。KUnit 39 項通過。停用 CONFIG_UPAGER_MGLRU 另編譯 vmscan.o 和 memcontrol.o 成功。ASan／UBSan 下 ring、daemon、MGLRU 各通過 3,359、1,680、23,323 項檢查，另通過同分抽樣測試。

依 [README](../README.md) 準備核心、靜態 BusyBox 和 QEMU 路徑。每次啟動獨立 KVM 客體。

```bash
set -euo pipefail
umask 077
src="$PWD/experiments/mglru-userspace/source"
export KERNEL BUSYBOX QEMU
cd "$(mktemp -d)"
runs=()
for mode in late0 renew0 flip0 empty0 late1 renew1 flip1 empty1 renew0 renew0; do
    seed=12345
    if (( ${#runs[@]} == 9 )); then seed=67890; fi
    UPAGER_TIE_SEED=$seed "$src/run-regular-guest.sh" "regular-$mode" | tee run.log
    runs+=("$(head -1 run.log)")
done
python3 -B "$src/check_regular_live.py" "${runs[@]}"
```

每份記錄目錄的 serial.raw、kernel.dump 和 manifest 檔保留於實驗主機。共用建置的 SHA-256 如下。

```text
fcacb31d4763f68dfa9b803aab2fc17d6771c639fc90e8c7ac143648141cc3bf  bzImage
0ca0be4051090a4a4156a69212f176ee386ead388c573b354a434dea7794e978  regular-live
a71aff5518b56d49126eb1e125c4c6da6067681f16633126558fcb01c6a07e1c  upager-ringd
```
