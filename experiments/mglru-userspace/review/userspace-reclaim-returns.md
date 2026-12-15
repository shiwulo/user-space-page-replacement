# 使用者選頁與核心立即回傳的邊界

這份清單對應 Linux 7.0.14 的共享環實驗。核心內建 MGLRU 的同步呼叫點另見[原生 MGLRU 清單](mglru-call-contracts.md)。下文核心路徑相對於 Git 根目錄，使用者程式位於 [source](../source/)。行號為加入追蹤點時的版本，查閱後續修訂時以函式名稱為準。

**配置記憶體的執行緒不能等 daemon 決定頁面。** 使用者程序先取樣、管理世代和 tier，依重取回饋排好邏輯頁號。進入回收之後，核心必須立刻知道能否領取、能否隔離及實際釋放多少頁。這條路徑不等 daemon 回覆，原生回收仍可能補足缺口。臨時頁表、LRU 與引用保護留在核心。

## 呼叫者下一步必須使用的結果

| 呼叫位置 | 立即需要的值 | 影響 |
|---|---|---|
| `mm/memcontrol.c:2435` 的 `try_charge_memcg` | `try_to_free_mem_cgroup_pages` 回報的進度、餘額、配置大小、GFP 旗標 | 配額有餘量可重試，否則依序考慮排空 stock、重試限制、失敗及 OOM。回傳頁數不是唯一條件 |
| `mm/vmscan.c:7041` 的 `try_to_free_mem_cgroup_pages` | `do_try_to_free_pages` 的結果 | 設定本次至少一個 cluster 的回收量，帶入 max_charge，將本次回傳值交還配置者。其他 reclaim 情境的非零回傳也可能只代表應再試 |
| `mm/vmscan.c:6074` 的 `shrink_lruvec` | 原生 MGLRU 開關、root 判斷、剩餘目標、`ub_ring_reclaim` 的實收數 | 啟用原生 MGLRU 的非 root 路徑提前分派。使用者模式若本次已達標，直接返回，否則繼續掃描。背景使用 `get_scan_count` 的各串列額度 |
| `mm/upager_charge.inc:383–418` | `ub_job_matches`、`ub_ring_take`、`get_file_active` 的成功與否 | 只允許相符的群組、節點及角色。直接回收另比對 owner mm，背景要求對應 inactive 額度能容納整批。無法即時領取則本次貢獻零頁 |
| `mm/upager_charge.inc:446–523` | `ub_ring_trylock_pte`、`ub_ring_lookup`、`ub_charge_isolate` 的指標、狀態碼與遮罩 | 過期、映射失效或鎖衝突決定整批錯誤或逐頁跳過。讀到 young 要記錄 recent。只有通過頁面識別的候選能進入隔離檢查 |
| `mm/upager_mglru.inc:424` 與 `mm/vmscan.c:2148` | `ub_mglru_isolate`、`up_classic_isolate` 回傳的布林值與原 active 狀態 | 不符頁型、檔案索引、映射數、LRU 或節點條件就跳過。背景不可取 active 頁。倖存頁須恢復狀態 |
| `mm/vmscan.c:1152,1477` 與 `mm/rmap.c:2414` | `ub_try_to_unmap` 的布林值及 `removed/recent` | 解除映射失敗必須保留頁，必要時撤銷新 swap 配置。映射已移除仍可能留在快取。後續批次的世代比對依實際移除數 |
| `mm/vmscan.c:678,718,1542–1668` | `pageout` 的 KEEP、ACTIVATE、SUCCESS、CLEAN，`__remove_mapping` 是否成功 | 分流保留、啟用、檢查寫回或繼續移除。送出 I/O 與釋放是兩個事件。實收只依 `free_it` 的逐位結果 |
| `mm/upager_charge.inc:534–670` | `__shrink_folio_list` 的逐位輸出，`ub_ring_scan_left` 的剩餘掃描額度 | 此處未使用前者的總數回傳，改以 `hweight32(reclaimed)` 計算當次實收。背景只扣已掃描頁數一次，不扣缺席或新觸碰的候選 |
| `mm/upager_charge.inc:225–305` | `ub_ring_advance` 是否還有命令 | 在同一個登記與期限內重新待命或結清尾批。若出現額外映射變動，保留在途結果，後續回報失效。四批各有一筆 DONE |
| `mm/upager_drain.inc:6–154` | `ub_drain_validate`、`ub_drain_lock_pte`、`ub_clean_retry`、`__swap_count`、`__remove_mapping` | 只有同一批待處理頁的有序子集可以再次提名。檢查交換鍵、獨占、乾淨、未寫回及身分後才移除快取。DRAIN 的實收不能回填到之前的配置呼叫 |

## 使用者端的同步邊界

| 函式 | 後續動作 |
|---|---|
| `upager_ring.c` 的 `up_ring_refresh`、`up_ring_resync`、`up_ring_on_readable` | 收齊 BEGIN 到 END 才交給 `rd_process_epoch`。EAGAIN 稍後重試，撤銷要結束。清單有缺口需重建模型 |
| `upager_mglru.c` 的 `upm_should_age`、`upm_age`、`upm_select` | 依實際可選數、類型及世代決定是否提交。最多四次各 32 頁，先選過的 cookie 保留為 SELECTED。沒有足夠候選便提交短列或不提交 |
| `upager-ringd.c` 的 `rd_submit_picks` 與 `upager_ring.c` 的 `up_ring_arm_file_run` | 同步核對 ioctl 與 SQ head 前進量。確認未受理才能歸還候選。回覆矛盾須保留未結清狀態，重新同步失敗須先處理殘留 SQ |
| `up_ring_apply`、`up_ring_drain` | 同次操作要分別檢查 ioctl 和 DONE.status。前者成功只表示命令被消費 |
| `up_ring_poll_armed`、`up_ring_cancel`、`try_consume_armed_done`、`consume_done_event` | 每次最多取一筆。核對 seq、批號、總批數、數量和遮罩。取消遇 EBUSY 有界重試，ENOENT 重讀 CQ。撤銷後仍須收已發布的結果 |
| `settle_done`、`rd_after_armed_settled`、`rd_execute_drain` | 依每個 cookie 的實收位元確認，失敗或變熱要拒絕。需 DRAIN 的頁先留待處理。全部結清後才能刷新或退出，缺件必須報 UNSETTLED |

## 通知與不可延後的副作用

- `ub_mglru_invalidate` 的回傳為 0。變更世代、記下正在失效的範圍、撤銷 DRAIN 資格以及終止失效時解除標記都須即時完成。喚醒後，daemon 可以稍後才重取清單。
- `ub_ring_complete` 沒有回傳值，必須先填結果、更新狀態並以 release 發布 CQ。喚醒、POLLPRI 和計時器只提供通知，消費端不可據此認列實收。
- `memory.stat` 有跨 CPU 彙總延遲。保留即時讀值，必要時由目標群組外的監督程序另行重讀。不能在回收熱路徑等待統計更新，亦不可把預期值補入量測。

## 可核對的執行紀錄

在啟動選項中設定 `upager_reclaim_trace=1`，Linux 的 `pr_info` 透過 printk 記錄每個位置前 16 次結果，第一次另執行 `dump_stack()`。資料包括選頁角色、實際掃描量、命令序號、隔離、寫出、實收、回收目標及交給配置者的頁數。普通開機預設關閉。診斷客體將核心訊息與堆疊傾印至第二個序列埠，工作負載紀錄保留在第一個序列埠。原始傾印可能含暫存器及位址，只留在本機。

第 530 組啟用原生 MGLRU 的對照，看到 `get_nr_to_scan` 先回零，之後出現正額度，呼叫 `evict_folios` 並回報掃描進度。第 533 組在使用者空間模式觀察到以下兩條路徑。

- `handle_mm_fault → try_charge_memcg → try_to_free_mem_cgroup_pages → do_try_to_free_pages → shrink_node → shrink_lruvec → ub_ring_reclaim`。省略中間輔助函式。四次各返回 32，達成當次目標，使用者清單與實際消失的 128 頁逐頁吻合。
- `kswapd → balance_pgdat → shrink_node → shrink_lruvec → ub_ring_reclaim`。背景檔案頁可用額度 63，採用 32 頁。其他原生回收另計。
- 第 533 組匿名頁亦走直接回收，但堆疊出現 `seq_read_iter`。原測試在受限群組內讀取統計而引起配置，只能證明該次回收，不能認定由壓力頁缺頁所觸發。第 535 組改由群組外程序讀取後，兩方向均看到 `handle_mm_fault`。
- 第 535 組背景匿名頁的額度依次出現 4、8、16，直到 32 才領取。兩方向都是 32 頁寫出、當下零頁實收，另一次 DRAIN 才確認 32 頁。

未觸發的函式只列靜態依賴。堆疊因內聯、符號缺漏或猜測式展開而不足時，只能有限度確認已見的結果。明確矛盾、缺少 DONE 或資料錯誤仍屬失敗。限次紀錄不提供全域呼叫次數，亦不能以沒有紀錄證明永遠不會呼叫。
