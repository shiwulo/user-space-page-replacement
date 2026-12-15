# 原生 MGLRU 的同步回傳值與狀態更新

本清單依 Linux 7.0.14 的 `policy` 工作樹整理，路徑從核心原始碼根目錄起算。行號依 2026-12-15 審查時的檔案，包含本樹已插入的實驗分支。這是靜態呼叫關係。分支是否執行、符號是否內聯及事件是否遺失，均須另查動態證據。

審查時的 SHA-256 前 16 碼為 `mm/vmscan.c` 的 `aee8e2f85e33c63f`、`include/linux/mm_inline.h` 的 `72e49dae91b08ffa`、`mm/rmap.c` 的 `663b78ac17499b37` 和 `mm/workingset.c` 的 `2976da0add38a1d2`。

**優先要保留的三種結果** 是 `get_nr_to_scan()` 的有號掃描額度、`evict_folios()` 的掃描進度、`shrink_folio_list()` 寫入回收流程的頁數。三者用途不同。`try_to_shrink_lruvec()` 回傳 true 表示要輪轉 memcg，單看它無法得知釋放頁數。使用者空間若預先提供候選與額度，核心仍須就本次呼叫的實際狀態產生這些結果。

| 本文用語 | 判準 |
|---|---|
| 同步回傳 | 呼叫端立刻依回傳值或輸出參數選擇下一步。可預先計算策略，但消費時要有有效答案與失效處理。 |
| 同步副作用 | 即使函式是 `void` 或呼叫端忽略回傳，下一步仍依賴它改過的頁表、引用、串列或計數。核心既有的批次合併可以保留，須在指定邊界完成。 |
| 可延後通知 | 可在本地結果成立後複製資料，供後續觀測或下一輪策略使用。本文提出的通知切分是設計建議，沒有新增介面。 |

## 1. 入口、範圍與頁數的去向

`CONFIG_LRU_GEN` 控制編譯，`CONFIG_LRU_GEN_ENABLED` 決定靜態分支預設值，`CONFIG_LRU_GEN_WALKS_MMU` 另受硬體支援限制，`CONFIG_LRU_GEN_STATS` 改變歷史桶數。見 `mm/Kconfig:1372–1398`、`include/linux/mmzone.h:456–478`、`mm/vmscan.c:2957–2975`。`get_cap()` 讀對應的靜態分支，`lru_gen_enabled()` 看全域核心開關，入列另看各 lruvec 的 `lrugen.enabled`。關閉功能後，部分生命週期函式仍可能執行。未編入時的替代實作見 `include/linux/mm_inline.h:312–338`、`include/linux/mm_types.h:1480–1502`、`include/linux/mmzone.h:630–669`、`mm/vmscan.c:6055–6072`。

| 呼叫點 | 同步回傳或必要副作用 | 呼叫端接下來做什麼 |
|---|---|---|
| `mm/page_alloc.c:4470–4483,4496–4523` 的 `__perform_reclaim()`、`__alloc_pages_direct_reclaim()` → `mm/vmscan.c:6956–6996` 的 `try_to_free_pages()` | 回傳直接回收進度。節流提前結束可回 1。 | `did_some_progress` 為零便離開本次嘗試，有進度才再試自由頁串列。1 有可能只是要求重試。 |
| `mm/memcontrol.c:2358,2435–2466` 的 `try_charge_memcg()` → `mm/vmscan.c:7041–7082` 的 `try_to_free_mem_cgroup_pages()` | 設定目標 memcg、至少 `SWAP_CLUSTER_MAX` 的回收目標、swap 與 proactive 選項，帶回 `do_try_to_free_pages()` 的進度。 | 先重查真正的 charge 餘額，必要時排空 stock。有回收進度時一般大小配置可再試。此回傳不保證 charge 一定成功。 |
| `mm/memcontrol.c:2091–2115,4424–4469,4479–4526,4651–4658` | `reclaim_high()` 累加祖先的回收量。`memory_high_write()`、`memory_max_write()` 在零進度耗用重試次數。`memory_reclaim()` 取 `user_proactive_reclaim()` 的狀態碼。 | high、max 寫入與 charge 來源需分開。max 寫入耗盡重試後可能進入 memcg OOM。主動回收的成功狀態為 0。 |
| `mm/vmscan.c:6611–6690,6734–6759,6768–6828` | `do_try_to_free_pages()` 呼叫 `shrink_zones()` → `shrink_node()`，兩者經 `sc` 回寫。目標達成或壓縮就緒即停，否則降低 priority 數值。 | 有進度回 `nr_reclaimed`，壓縮就緒可回 1。無進度按旗標重試完整 memcg 走訪、強制降級或放寬 low，最後才回 0。`shrink_all_memory()` 另從 `mm/vmscan.c:7840–7866` 走同一路徑。 |
| `mm/vmscan.c:225–237,6429–6453,6074–6095` | `cgroup_reclaim()` 看是否指定 memcg。`root_reclaim()` 看未指定或指定 root。`lru_gen_enabled()` 見 `include/linux/mm_inline.h:106–118`。 | 啟用且 root 時 `shrink_node()` 清 `sc->nr`，進 `lru_gen_shrink_node()` 即返回。非 root 時經 `shrink_node_memcgs()`，在 `shrink_lruvec()` 改走 `lru_gen_shrink_lruvec()`。兩個布林可同為真。 |
| `mm/vmscan.c:6350–6426,6451–6463,6524–6534` | `mem_cgroup_iter()` 取得下一群組。`mem_cgroup_calculate_protection()` 先更新保護，`mem_cgroup_below_min()` 直接略過，`mem_cgroup_below_low()` 可標記下輪重試。 | 呼叫 `shrink_lruvec()`、`shrink_slab()`，用 `sc` 的差額更新壓力。部分走訪達標時 `mem_cgroup_iter_break()`。`should_continue_reclaim()` 決定是否回到本節點重跑。 |
| `mm/vmscan.c:2611–2617,6092–6116,6141–6143,6703–6715,7095–7107` | 啟用時 `prepare_scan_control()` 與 `snapshot_refaults()` 直接返回。`kswapd_age_node()` 改呼叫 `lru_gen_age_node()`。 | 本樹兩處 `ub_ring_reclaim()` 都要求 `!lru_gen_enabled()`。classic LRU 的掃描配比、refault 快照及 `can_age_anon_pages()` 分支不能用來判定原生 MGLRU 執行了哪些決策。 |

## 2. 同步預算、選類型與選頁

`include/linux/mmzone.h:400–423,456–478,480–511` 定義最少 2 代、最多 4 代、4 個 tier，anon 為 0、file 為 1。`MIN_LRU_BATCH` 是 `BITS_PER_LONG`，`MAX_LRU_BATCH` 是前者乘 64。`max_seq` 兩類共用，各有 `min_seq[type]`。世代序號、循環桶索引、folio 數及基礎頁數須分開記錄。

| 呼叫點與函式 | 同步回傳與下一步 |
|---|---|
| `mm/vmscan.c:215–220,350–393,2990–3006,3028–3041,5159` 的 `get_swappiness()` | 若 `may_swap` 為假，或無法 demote 且群組可換頁數小於 `MIN_LRU_BATCH`，回 0。否則 `sc_swappiness()` 讀 proactive 覆寫或 memcg 設定。`min_type()`、`max_type()`、`for_each_evictable_type()` 決定允許嘗試哪些類型，0 僅 file，201 僅 anon，其餘可試兩類。常數見 `include/linux/swap.h:378–382`。 |
| `mm/vmscan.c:5064–5091,5108` 的 `should_run_aging()` | 同時回 bool 及 `*nr_to_scan`。令 `m` 為 `evictable_min_seq()` 取出的可回收類型最小 `min_seq`。`m + MIN_NR_GENS > max_seq` 時回 true、額度先置零。其他情況加總每代每區的非負頁數，等號成立時仍建議 aging。 |
| `mm/vmscan.c:2752–2812,5098–5122,5164–5168` 的 `get_nr_to_scan()` | 低於 min 回 −1。離線且有頁時回全量。其他情況先經 `apply_proportional_protection()` 按 min/low 縮放並視情況設 `memcg_low_skipped`。存在保護量時，縮放後先把掃描量墊高至至少 `SWAP_CLUSTER_MAX`。無須 aging 或在預設 priority 時回調整量右移 priority。需要 aging 且不在預設 priority 時，`try_to_inc_max_seq()` 成功回 −1、未成功回 0。正值才進入驅逐。 |
| `mm/vmscan.c:3457–3474,3512–3521,4896–4932` 的 `read_ctrl_pos()`、`positive_ctrl_err()` | 前者以輸出結構填入 gain、平均與本桶 refault，以及平均總量加本桶 protected、evicted。tier 參數等於 `MAX_NR_TIERS` 時加總所有層。令 `B = MIN_LRU_BATCH`，後者在 `pv.refaulted < B` 或 `pv.refaulted × (sp.total + B) × sp.gain ≤ (sp.refaulted + 1) × pv.total × pv.gain` 時為真。兩個判斷點共用這個答案。 |
| `mm/vmscan.c:4896–4948` 的 `get_type_to_scan()`、`get_tier_idx()` | swappiness ≤ 1 先 file，≥ 200 先 anon，中間區間以 anon/file 全層比較，anon 的 gain 為 swappiness，file 為 200 減 swappiness，true 對應 file。每個嘗試類型重算 tier，從第 1 層與第 0 層以 gain 3 對 2 比較，第一次為假就停止，回 `tier - 1` 作保護門檻。優先順序與可嘗試類型範圍分別計算。 |
| `mm/vmscan.c:4984–4993` 與 `mm/upager_lab.inc:184–207,229–257` | 本樹多了 `up_choose()`，在取得 LRU 鎖做原生隔離之前先呼叫。回 1 時已交付單頁清單與 type，便跳過原生 `isolate_folios()`。回 0 才走原生選頁。即使觀測到 `evict_folios()`，仍需分辨這條分支。 |
| `mm/vmscan.c:4935–4955,4990–4993` 的 `isolate_folios()` | 寫入 `*type_scanned` 和隔離清單。`scan_folios()` 非零即返回，零才在許可範圍內翻轉類型。兩類都沒有進度時回 0。 |
| `mm/vmscan.c:4733–4780,4852–4860` 的 `sort_folio()` | 已被提升則搬到正確代。高於 tier 門檻或 `refs + workingset == BIT(LRU_REFS_WIDTH) + 1` 則升代，後一種延遲提升不記 protected。超出可回收 zone 也移往新代尾。以上回 true 並計 sorted。回 false 才試隔離，包含交給通用路徑處理的不可逐出頁。 |
| `mm/vmscan.c:4782–4810,4854–4860` 的 `isolate_folio()` | 無 I/O 權限又需 I/O、取不到引用或失去 LRU 所有權時回 false，暫移 skipped 串列。成功則清 LRU 標記、按條件清 refs、呼叫 `lru_gen_del_folio(..., true)`，回 true 後加入隔離清單。此處刪除失敗只觸發警告，不能當作正常失敗分支。 |
| `mm/vmscan.c:4812–4894` 的 `scan_folios()` | `get_nr_gens() == MIN_NR_GENS` 直接回 0。從最老代按 zone 掃描，`remaining` 起始值為 `min(nr_to_scan, MAX_LRU_BATCH)`，每個 folio 減一，`scanned`、`isolated`、`skipped` 以基礎頁累加。累計隔離達 `MIN_LRU_BATCH` 可結束整批，單一 zone 略過量達門檻則結束該 zone。隔離有收穫或耗盡本批迭代額度時回 scanned，否則回 0。`PGSCAN` 記 isolated，`PGREFILL` 記 sorted，file 另累加 `sc->nr.file_taken`。 |
| `mm/vmscan.c:4964–5005,5054–5061,5170–5183` 的 `evict_folios()` | 掃描進度再加 `try_to_inc_min_seq()` 的 0/1。若已低於可逐出代數，進度強制歸零，已有隔離清單仍須處理。清單空則直接返回。呼叫者以回傳值判斷停掃與累計額度，`sc->nr_reclaimed` 另加實際回收流程回報的頁數。 |
| `mm/vmscan.c:5124–5195,5284,5321–5322` 的 `should_abort_scan()`、`try_to_shrink_lruvec()` | 非 root 不因 abort 判斷提早退出。root 達回收與壓縮目標，或 order 0 的 kswapd 所有合格 zone 均達安全水位才可中止。額度非正、進度零、掃描達額度也會停。只有最後的額度為負才回 true 觸發輪轉。未排隊髒頁等於全部 file_taken 且非零時喚醒回寫。 |

## 3. 隔離後的評估、反向映射與回收結果

`mm/vmscan.c:5003–5012,1765–1769` 的 `evict_folios()` 呼叫 `shrink_folio_list()` 時傳入 `ignore=false`。包裝函式以 `cap=NULL` 呼叫 `__shrink_folio_list()`。下表只列這條路徑，不能將同一函式中的實驗分支一併算入。

| 呼叫點與函式 | 同步回傳、必要副作用與下一步 |
|---|---|
| `mm/vmscan.c:1193–1249,1305–1347` | `folio_trylock()` 失敗先保留。通過毒頁檢查後，`sc->nr_scanned` 加基礎頁數。`folio_evictable()` 為假走活化處理。禁止解除映射且仍有映射便保留。`folio_check_dirty_writeback()` 寫出 dirty、writeback。遇回寫時依壅塞、回寫節流及能否進入檔案系統選擇活化、設 reclaim 標記或解鎖等待後重排。 |
| `mm/vmscan.c:877–887,901–940,1349–1364` | `folio_check_references()` 以持有 folio 鎖的狀態呼叫 `folio_referenced()`。先看輸出 `VM_LOCKED`，有則 `FOLIOREF_ACTIVATE`。其餘 −1 為 `FOLIOREF_KEEP`，0 為 `FOLIOREF_RECLAIM`。正值交 `lru_gen_set_refs()`，首次設 referenced 回 false 並保留，已有 referenced 或 workingset 時設 workingset 回 true 並活化。共用 switch 的 `FOLIOREF_RECLAIM_CLEAN` 由 classic 分支產生。 |
| `mm/rmap.c:1028–1049,1064–1099` | `folio_referenced()` 無映射或無 raw mapping 回 0。`invalid_folio_referenced_vma()` 對無讀取近期性或目標 cgroup 不符的 VMA 回 true 並略過。`rmap_walk()` 填結果和旗標，鎖競爭回 −1。未持鎖呼叫才有 trylock 失敗回 1 的分支。 |
| `mm/rmap.c:922–1025` | `folio_referenced_one()` 逐次使用 `page_vma_mapped_walk()`。需要補 mlock 時回填 `VM_LOCKED` 並停止。退出中或 OOM 已清理的 mm 獨佔 swapbacked anon 時記 −1 並停止。一般 PTE 用 `lru_gen_look_around()`，THP 的 PMD 用 `pmdp_clear_flush_young_notify()`。連同 `folio_test_clear_young()`，同一 VMA 有命中僅累加一次。剩餘 mapcount 耗盡回 false 停止走訪。 |
| `mm/vmscan.c:4499–4593` | `lru_gen_look_around()` 持 PTL 執行，目標 `ptep_clear_young_notify()` 未命中即回 false。命中後即使鎖競爭、特殊 VMA 或只有一頁而未查鄰頁，仍回 true。鄰頁限制在同一 PMD、VMA 內最多 `MIN_LRU_BATCH` 頁，經 PFN、memcg、節點檢查再更新熱度。命中密度足夠才對目前 `max_seq` 更新 Bloom filter。 |
| `mm/vmscan.c:1370–1450,1451–1507` | 可 demote 時優先放入遷移串列。需要新增 swap 的 anon 須有 I/O 權限且未被釘住。`folio_alloc_swap()` 非零時大頁可分割重試，仍失敗走活化。`try_to_unmap()` 無回傳，須再讀 `folio_mapped()` 及 `folio_maybe_dma_pinned()`，仍映射或可能被釘住則活化。 |
| `mm/vmscan.c:678–711,1510–1585` | 髒的 file LRU 頁設 reclaim 後活化。其餘通過 I/O 條件才先 `try_to_unmap_flush_dirty()` 再 `pageout()`。`PAGE_KEEP` 保留，`PAGE_ACTIVATE` 活化，`PAGE_CLEAN` 試釋放。`PAGE_SUCCESS` 記 pageout，仍回寫、又變髒或重新取鎖失敗均保留，只有重新確認乾淨才繼續。 |
| `mm/vmscan.c:718–820,1611–1699` | 需要 `filemap_release_folio()` 卻失敗則活化。lazyfree 須 `folio_ref_freeze(..., 1)` 成功，其餘正常有 mapping 的頁要 `__remove_mapping()` 回 1，回 0 則保留。進入活化處理時排除 mlocked 才設 active。成功釋放按基礎頁累加。另有無 mapping 的緩衝頁遇推測引用競爭時可先記 reclaimed。 |
| `mm/vmscan.c:1720–1762,5003–5012` | `demote_folio_list()` 的成功頁數併入 `nr_reclaimed` 並另記 `nr_demoted`，失敗頁在非 proactive 時可重試。清理 uncharge、TLB、待釋放頁和 I/O plug，退還未釋放清單。呼叫端立即累加 `sc->nr_reclaimed` 與未排隊髒頁數。 |
| `mm/vmscan.c:2047–2114,5014–5059` | 乾淨、非 active、無映射且無回寫的可逐出頁至多再試一輪。其餘可逐出頁若推算回最老代則設 active。`move_folios_to_lru()` 的移入頁數在此未使用，但必須處理引用、放回 LRU 或釋放。鎖內合併 `reset_batch_size()`，更新 `PGDEMOTE` 與 `PGSTEAL`，再決定是否重試。 |

因此單看 `PGSCAN`、`nr_scanned`、`pageout` 或 `PGSTEAL` 無法推導同一數量的實體頁已回到自由頁串列。特別是重試、拆頁、遷往別的節點及推測引用各自改變計量基礎。

## 4. MM 走訪、熱度和世代推進

| 呼叫點與函式 | 同步回傳、必要副作用與下一步 |
|---|---|
| `mm/vmscan.c:2967–2975,4319–4370,5121,5771` | `try_to_inc_max_seq()` 無 mm_state 時直接 `inc_max_seq()`。請求序號不大於走訪序號時回 false。`should_walk_mmu()` 看架構與開關，不能走訪或取不到 walk 時改走 `iterate_mm_list_nowalk()`。一般路徑以最後一次迭代結果決定是否呼叫 `inc_max_seq()`，最終回傳能否推進。 |
| `mm/vmscan.c:4111–4142,5319–5324,5348–5363,5874,5919` | `set_mm_walk()` 對 kswapd 使用節點儲存，其餘重用目前 reclaim state，要求配置時仍可能回 NULL。`clear_mm_walk()` 要求批次已清空，解除關聯並釋放另配的物件。 |
| `mm/vmscan.c:3162–3199,3297–3314,3341–3426,4359–4363` | `get_mm_list()` 選 memcg 或全域 FIFO，`get_mm_state()` 取 lruvec 走訪狀態。`get_next_mm()` 依節點使用位元及 force_scan 過濾，清位元並取 `mmget_not_zero()`。`iterate_mm_list()` 鎖內維護游標與尾端、必要時強制掃描。輸出的 mm 非空才走頁表，bool 表示是否走到尾端並推進序號。舊序號可回 false 且 mm 為 NULL。前一 mm 用 `mmput_async()` 歸還。nowalk 版只在有新序號時重設游標和推進。 |
| `mm/vmscan.c:4073–4109` | `walk_mm()` 檢查序號與 `mmap_read_trylock()`，失敗跳過。`walk_page_range()` 返回後解鎖，持 LRU 鎖合併批次。檢查是否需要重新排程後，只有 `-EAGAIN` 才續走。即使推進世代，也不能保證每個 mm 都走完。 |
| `mm/vmscan.c:3623–3693,3861,4027,4060` 及 `mm/pagewalk.c:380–387,512–529` | `should_skip_vma()` 作為 `test_walk`，正值代表略過該 VMA。排除無權限、無近期性、特殊或鎖定、hugetlb、不合 swappiness 的 anon、shmem 或 file，以及不支援的 mapping。`get_next_vma()` 回 bool 並更新走訪區間，供各層續走。 |
| `mm/vmscan.c:4031–4070` 及 `mm/pagewalk.c:273–276` | `walk_pud_range()` 掛在 `p4d_entry`。地址回繞或沒有後續 VMA 時回 1 結束本次走訪。走到區間邊界、需排程或累積達批次條件時寫 `next_addr` 並回 `-EAGAIN`。此處 1 與 `test_walk` 的 1 作用不同。 |
| `mm/vmscan.c:3870–4029` | `walk_pmd_range()` 略過空項，將需要加鎖的項目以位圖交 `walk_pmd_range_locked()`，末尾傳 −1 排空。PMD 鎖取不到即略過。一般非葉 PMD 的 `pmdp_test_and_clear_young()` 僅要清位元副作用，THP 依 `pmdp_clear_young_notify()` 的命中才更新。非葉剪枝另受 `should_clear_pmd_young()`、強制走訪及 notifier 限制。 |
| `mm/vmscan.c:3695–3765,3791–3868,4010–4023` | `get_pte_pfn()`、`get_pmd_pfn()` 回 −1 即略過。`get_pfn_folio()` 回 NULL 略過不合世代、memcg 或節點的頁。`walk_pte_range()` 在無 PTE 表或 PMD 已變時回 false，PTL 競爭回 true 以保留下一輪機會。通常以 `suitable_to_scan()` 的 `young × n ≥ total` 判斷，n 限 2 至 8。true 只表示可保留掃描提示。 |
| `include/linux/mmu_notifier.h:546–566,657–658` 及 `mm/vmscan.c:3767–3789,3825–3857,3930–3955` | `ptep_clear_young_notify()`、`pmdp_clear_young_notify()` 啟用 notifier 時合併本機清位元與 notifier 回傳值。命中後 `walk_update_folio()` 按條件傳遞髒位元並更新熱度。沒有 walk 時改用 `lru_gen_set_refs()`，為真且舊代有效並異於新代才 `folio_activate()`。此 notifier 回傳會改變本次判定，不能延後取值。 |
| `mm/vmscan.c:3090–3154,3316–3339,3395,4010–4023,4588–4590` | `filter_gen_from_seq()`、`get_item_key()` 定位 Bloom filter。`test_bloom_filter()` 在無 filter 時允許通過。`update_bloom_filter()` 在 MM 走訪寫下一代，rmap 寫目前代。`reset_bloom_filter()` 於迭代邊界清空或配置，`reset_mm_stats()` 合併統計。提示可容許誤判，仍會影響下次掃描。 |
| `mm/vmscan.c:3528–3549,3582–3621,3767–3789,4103,5040` | `folio_update_gen()` 首次只設 referenced 或已被隔離時回 −1。原子更新成功回舊代，與新代不同才 `update_batch_size()`。`reset_batch_size()` 將每代、類型及 zone 的差額併回 lruvec，保留頁表鎖與 LRU 鎖的既有分工。 |
| `mm/vmscan.c:3553–3580,4144–4195,4759,4774` | `folio_inc_gen()` 若已遭並行提升，回目前代，否則前進一個循環桶並更新大小，呼叫端依實際回傳搬移。`inc_min_seq()` 對可掃類型分批處理，滿 `MAX_LRU_BATCH` 回 false，外層須解鎖讓出 CPU 再試。不可掃類型跳過搬移。完成才推進最老代。 |
| `mm/vmscan.c:4197–4252,4993` | `try_to_inc_min_seq()` 嘗試跳過空代，必要時約束兩類的代差，確實推進任一最老代才回 true。此布林直接加到掃描進度。 |
| `mm/vmscan.c:3043–3060,3476–3510,4191,4246,4254–4317` | `get_nr_gens()` 算可見代數，`seq_is_valid()` 供一致性警告。`inc_max_seq()` 鎖內再驗序號，已過期回 false。滿桶先 `inc_min_seq()`，調整 active/inactive 相容計數。`reset_ctrl_pos()` 依切換方向與歷史桶數折半帶入平均或清桶。寫時間戳後以 `smp_store_release()` 發布新 `max_seq`，成功回 true。 |

## 5. Fault、LRU 進出與既有頁的存取

| 呼叫點與函式 | 同步回傳、必要副作用與下一步 |
|---|---|
| `mm/memory.c:6556–6575,6649–6682` 及 `include/linux/mm_inline.h:121–124,610–618` | `handle_mm_fault()` 中 `lru_gen_enter_fault()` 先以 `vma_has_recency()` 設 `current->in_lru_fault`。`VM_SEQ_READ`、`VM_RAND_READ` 或檔案 `FMODE_NOREUSE` 使結果為假。`hugetlb_fault()` 或 `__handle_mm_fault()` 回傳 fault 旗標後，`lru_gen_exit_fault()` 清狀態。此時 VMA 可能已失效，後續處理 OOM、記帳並回傳 `vm_fault_t`。 |
| `mm/swap.c:118–211,500–530,642–675,734–746` | `folio_add_lru_vma()` 對一般鎖定映射走 `mlock_new_folio()`，其餘進 `folio_add_lru()`。啟用 MGLRU、可入一般 LRU、`lru_gen_in_fault()` 為真且未設 `PF_MEMALLOC` 才由此設 active。`folio_batch_add_and_move()` 可先排隊，`folio_batch_move_lru()` 在批次處理時持鎖執行 `lru_add()` 等動作，`lru_add_drain()` 是本地排空邊界。 |
| `include/linux/mm_inline.h:28–30,126–172` | `folio_is_file_lru()` 依非 swapbacked 分類，包含 lazyfree。`lru_gen_from_seq()`、`lru_hist_from_seq()` 分別對世代數和歷史桶數取餘。`folio_lru_gen()` 回 −1 表示沒有世代。`lru_gen_is_active()` 判斷是否為最新兩代。`folio_lru_refs()` 未設 referenced 回 0，否則回編碼加 1。`lru_tier_from_refs()` 對 workingset 回最高層，其他用 `order_base_2(refs)`。 |
| `include/linux/mm_inline.h:220–252` | `lru_gen_folio_seq()` 回 `max(max_seq - depth + 1, min_seq[type])`。依優先順序，active 取深度 `MIN_NR_GENS - workingset`，reclaiming 取 `MAX_NR_GENS`，非 file 且未在 swapcache、或已設 reclaim 並具有髒頁或回寫狀態時取 `MIN_NR_GENS`，其餘取 `MAX_NR_GENS - workingset`。 |
| `include/linux/mm_inline.h:38–60,174–218,254–304,340–380` | `lruvec_add_folio()` 與 `lruvec_add_folio_tail()` 分別傳 false、true 給 `lru_gen_add_folio()`。成功寫入世代、清 active、插入首端或尾端並回 true。unevictable 或該 lruvec 未啟用則回 false 走一般記帳。`lruvec_del_folio()` 依 `lru_gen_del_folio()` 回傳決定是否還要走一般移除。無世代回 false，成功移除時若非 reclaiming 且屬活躍代則恢復 active。`lru_gen_update_size()` 和 `__update_lru_size()` 在鎖內維護世代與相容計數。 |
| `mm/swap.c:389–411,455–461`，`mm/filemap.c:2841,2854,3120,4122`，`mm/memory.c:1667–1668`，`mm/huge_memory.c:2466–2468` | 檔案存取和部分解除映射路徑會 `folio_mark_accessed()`。dropbehind 直接略過。MGLRU 用 `lru_gen_inc_refs()`，略過 unevictable，首次設 referenced，之後原子累加，滿值再設 workingset。之後排序與 eviction 會讀這些位元。 |
| `mm/swap.c:413–427,554–631,686–731` | `deactivate_file_folio()`、`folio_deactivate()` 依 `lru_gen_clear_refs()` 決定是否需搬移。無世代直接回 true。有世代先清 refs 與 workingset，已在最老代回 true，否則排入 `lru_deactivate_file()` 或 `lru_deactivate()`。`lru_lazyfree()` 先移除才呼叫清理，忽略布林，清 swapbacked 後以新類型入列。 |
| `mm/swap.c:213–238,303–354` 及 `mm/filemap.c:1657–1673` | `folio_activate()` 透過活化路徑改變之後的選代。`folio_end_writeback_no_dropbehind()` 清 reclaim 標誌命中時經 `folio_rotate_reclaimable()` 讓合格頁移到尾端。可批次搬移，引用與狀態要配對。 |
| `mm/swap.c:73–85`，`mm/vmscan.c:1979–1997,8256–8280`，`mm/compaction.c:1200`，`mm/mlock.c:61–166` | `__page_cache_release()` 處理最後離列。`folio_isolate_lru()` 取得 LRU 所有權才回 true 並交出已隔離頁。壓縮、mlock 與 `check_move_unevictable_folios()` 也可改變串列與可逐出性。舊名單中的頁可能已不在原位。 |
| `mm/migrate.c:764–799,1408–1410`，`include/linux/mm_inline.h:306–311`，`mm/huge_memory.c:3546,3590–3607,3742` | `folio_migrate_flags()` 透過 `folio_migrate_refs()` 複製 refs 欄位。`__split_folio_to_order()` 拆分時依遮罩傳遞旗標。複製狀態與建立新頁的時序會影響下一次入列和熱度判斷。 |

**配對工作負載的限制。** `experiments/mglru-userspace/source/mglru-pair-bench.c:1581–1582` 對檔案映射要求 `MADV_RANDOM`。若設定成功，`mm/madvise.c:1392–1393` 將其標為 `VM_RAND_READ`。這會令 `vma_has_recency()` 為假，`mm/vmscan.c:3635` 與 `mm/rmap.c:1039` 略過此映射，`mm/memory.c:6560` 也不會為該 fault 設熱度旗標。此條件仍允許其他映射或檔案存取提供熱度。比較時須單獨標示這項提示，不能外推到未設提示的一般檔案映射。

## 6. 驅逐記錄與 refault 回饋

| 呼叫點與函式 | 同步回傳、必要副作用與下一步 |
|---|---|
| `mm/vmscan.c:761–801` 及 `mm/workingset.c:199–258,381–394` | `__remove_mapping()` 確認引用能凍結且頁乾淨後，回收且 mapping 未退出才呼叫 `workingset_eviction()`，非 swapcache 路徑另要求屬 file LRU 且非 DAX。`lru_gen_eviction()` 用 folio 所屬 memcg、節點、類型與 tier，依 `min_seq[type]` 累加 `evicted`。token 高位放 min_seq，低位放 `max(refs - 1, 0)`。`pack_shadow()` 併入私有 memcg ID、節點及 workingset，回傳 shadow 給 `__swap_cache_del_folio()` 或 `__filemap_remove_folio()` 同步取代原項目。 |
| `mm/filemap.c:987–989`，`mm/swap_state.c:487–527`，`mm/workingset.c:534–547` | `filemap_add_folio()` 在有 shadow 且未指定 `__GFP_WRITE` 時，或 `__swap_cache_prepare_and_add()` 在成功準備且有 shadow 時，先 `workingset_refault()` 才 `folio_add_lru()`。兩者間的旗標變動直接影響入列。 |
| `mm/workingset.c:264–324` | `lru_gen_test_recent()` 透過 `unpack_shadow()` 還原 lruvec、token 與 workingset。截短後的 max_seq 與記錄序號絕對差小於 `MAX_NR_GENS` 才為近期。`lru_gen_refault()` 在 RCU 內檢查 lruvec 相符才記 `WORKINGSET_REFAULT`，即使不近期也會記。近期才依目前最老代與還原 tier 加 `refaulted`，在 fault 中另記 activate，並按原旗標恢復 workingset 或 refs 欄位。這些資料再由 `read_ctrl_pos()` 使用。 |
| `mm/workingset.c:418–436` 及 `mm/filemap.c:4575,4642–4648` | `workingset_test_recent()` 也供 `filemap_cachestat()` 查詢。true 影響回給查詢者的近期逐出計數。僅看到此判定，不能推定有 folio 回填或 refault 更新。 |

## 7. 節點、memcg、mm 與退出流程

| 呼叫點與函式 | 同步回傳、必要副作用與下一步 |
|---|---|
| `mm/vmscan.c:4377–4401,4460,5350` | `set_initial_priority()` 在預設 priority、目標至少 `MIN_LRU_BATCH` 時才改寫 `sc->priority`。可回收量從 inactive file 起算，`can_reclaim_anon_pages()` 為真才加 inactive anon。預估值限制在 `DEF_PRIORITY / 2` 至 `DEF_PRIORITY`。 |
| `mm/vmscan.c:4403–4486,7095–7107,7455` | `balance_pgdat()` → `kswapd_age_node()` → `lru_gen_age_node()` 先更新各群組保護。`lruvec_is_sizable()` 對線上群組檢查總量右移 priority 後是否非零，離線看原量。`lruvec_is_reclaimable()` 再看 min 及最老可逐出代是否已超過 TTL。TTL 非零且全都不可回收時，能取得 `oom_lock` 才呼叫 `out_of_memory()`，此處忽略其回傳。這個 age 入口本身沒有直接走頁表。 |
| `mm/vmscan.c:5308–5369,7818–7824` | 非 root 的 `lru_gen_shrink_lruvec()` 依 `try_to_shrink_lruvec()` 的 true 將群組轉到 YOUNG。root 的 `lru_gen_shrink_node()` 缺 may_writepage 或 may_unmap 即略過掃描。正常情況兩者都須排空本地 LRU、配對 I/O plug 和 walk。root 在 kswapd 中先將回收累計歸零，掃完加回舊值。未啟用 memcg 時只呼叫 `shrink_one()` 並忽略輪轉碼，否則走 `shrink_many()`。有進度才 `kswapd_try_clear_hopeless()`。 |
| `mm/vmscan.c:344–347,5197–5236` | `shrink_one()` 遇低於 min 回 `MEMCG_LRU_YOUNG`，低於 low 且未在尾段回 `MEMCG_LRU_TAIL` 延後一次，再遇才記 low 事件。接著嘗試回收、`shrink_slab()`、非 proactive 時更新 `vmpressure()`、`flush_reclaim_state()`。最後這一步僅對 root 把 reclaim state 累積的其他回收頁數併入 `sc->nr_reclaimed` 並清零來源。需輪轉且線上回 YOUNG，無需輪轉且夠大回 0，其餘先 TAIL 再 YOUNG。 |
| `mm/vmscan.c:3005–3006,4600–4652,5238–5306` | `shrink_many()` 由 `get_memcg_gen()` 選代，隨機選起始 bin，`get_memcg_bin()` 循環。RCU 內 `mem_cgroup_tryget()` 失敗則清理失效項，成功才離開 RCU 做回收。非零操作碼於下一項或退出前交 `lru_gen_rotate_memcg()`，再 put。HEAD、TAIL 調整段落，OLD、YOUNG 指定代。鎖內改串列和群組數，當前代清空才推進。遇 nulls 標記代數不符需重走。 |
| `mm/vmscan.c:7237–7265,7276–7306,7455–7505,7564,7742–7745` | `kswapd_shrink_node()` 將合格 zone 的目標相加，回收達 `compact_gap()` 可將 order 降為 0。掃描量或本次回收量任一達標回 true，`balance_pgdat()` 可不提高掃描強度。回收零進度仍會提高強度或退出 boost。`balance_pgdat()` 回傳 order，低於原 order 時 `kswapd()` 再試睡眠。`prepare_kswapd_sleep()` 喚醒等待者，節點無望或已平衡才回 true。 |
| `mm/vmscan.c:8021–8121`、`mm/internal.h:1296–1298` 及 `mm/page_alloc.c:3950–3964` | `node_reclaim()` 在可回收量太低時回 `NODE_RECLAIM_FULL`，不可阻塞、節點不合或鎖忙時回 `NODE_RECLAIM_NOSCAN`，配置器繼續找別處。實際執行則比較 `__node_reclaim()` 的頁數與所需頁數，回 0 或 1。兩個值都要重查 zone 水位才能決定是否重試配置。 |
| `mm/vmscan.c:8146–8245` | `user_proactive_reclaim()` 僅允許一個 memcg 或節點目標。原生路徑依批次頁數累計，達標回 0，參數錯誤、訊號、節點鎖忙、重試耗盡分別回 `-EINVAL`、`-EINTR`、`-EBUSY`、`-EAGAIN`。本樹另有 `ub_writer == current` 的 memcg 分支，直接回 `ub_reclaim()`。 |
| `mm/mm_init.c:1428,1770`，`mm/mmzone.c:75–93`，`mm/memcontrol.c:3735`，`mm/vmscan.c:3008–3026,5953–5983` | `lru_gen_init_pgdat()` 設好節點鎖與群組佇列。`lru_gen_init_lruvec()` 設世代串列、時間戳、enabled、初始 `max_seq = MIN_NR_GENS + 1`，有 mm_state 才設起始走訪序號。`get_lruvec()` 取群組在該節點的 lruvec，必要時補 pgdat，停用 memcg 時取節點本身的 lruvec。 |
| `mm/memcontrol.c:3761,3835,3916,3957,3969` 及 `mm/vmscan.c:4656–4716,5987–6023` | `lru_gen_init_memcg()` 初始化可用的 mm FIFO。`lru_gen_online_memcg()` 逐節點入列，`lru_gen_offline_memcg()` 轉 OLD，`lru_gen_release_memcg()` 才移除並更新群組數。`lru_gen_exit_memcg()` 檢查 FIFO 與頁數已清空，再釋放 Bloom filter。離線仍可能留下待回收頁。 |
| `mm/memcontrol-v1.c:178–188,321–333` 及 `mm/vmscan.c:4718–4725` | v1 軟限制超額且啟用 MGLRU 時，`lru_gen_soft_reclaim()` 把尚未在 HEAD 的群組轉到 HEAD。原先 `memcg1_soft_limit_reclaim()` 路徑在此模式回 0，不會從這次輪轉直接得到回收頁數。 |
| `include/linux/mm_types.h:1455–1478`，`kernel/fork.c:1143,1195,2694–2699`，`fs/exec.c:887–889`，`kernel/sched/core.c:5303`，`mm/vmscan.c:3201–3265` | `lru_gen_init_mm()` 初始化串列和 bitmap。新建非共享 mm 或 exec 時 `lru_gen_add_mm()` 取得 memcg 引用、更新尾游標並入列。exec 和排程切換使用 `lru_gen_use_mm()` 標示近期使用。`__mmput()` 內 `lru_gen_del_mm()` 鎖內逐節點修正 head、tail 後摘除，再歸還 memcg 引用。這些步驟保護走訪者。 |
| `mm/memcontrol.c:4231–4246,4265`，`kernel/exit.c:461–474,590`，`mm/vmscan.c:3268–3294` | 群組 attach 或退出時更換 mm owner 可能執行 `lru_gen_migrate_mm()`。須在 owner 的 task lock 保護下，比對 memcg。停用、尚未加入或未改變便直接返回，否則先 del 再 add。這裡更新的是 mm 的走訪歸屬。 |

## 8. 切換與控制介面

| 呼叫點與函式 | 同步回傳、必要副作用與下一步 |
|---|---|
| `mm/vmscan.c:6027–6053` | `init_lru_gen()` 以 late initcall 註冊 sysfs 與 debugfs。`sysfs_create_group()` 失敗會記錯誤，這個 initcall 最後仍回 0。確認介面存在需獨立證據。 |
| `mm/vmscan.c:5513–5576` | `min_ttl_ms_show()`、`enabled_show()` 回格式化長度，enabled 依實際硬體及開關輸出。`min_ttl_ms_store()` 轉換為 jiffies。`enabled_store()` 對核心開關呼叫 `lru_gen_change_state()`，其餘切靜態分支。解析錯誤回 `-EINVAL`，成功回寫入長度。 |
| `mm/vmscan.c:5375–5507` | `lru_gen_change_state()` 在 cgroup、CPU、記憶體熱插拔及互斥鎖保護下切換，逐 lruvec 在 LRU 鎖內檢查 `state_is_valid()` 和 `seq_is_valid()`，失效觸發警告。`fill_evictable()` 或 `drain_evictable()` 回 false 代表用完一批，須解鎖讓出 CPU 後繼續到完成。 |
| `mm/vmscan.c:5595–5761,5929–5947` | `lru_gen_seq_open()` 傳回 `seq_open()` 結果。`lru_gen_seq_start()` 可回 `ERR_PTR(-ENOMEM)`，start、`lru_gen_seq_next()` 回 lruvec 或 NULL 結束。`lru_gen_seq_show()` 和 `lru_gen_seq_show_full()` 逐欄讀值輸出，前者回 0。`lru_gen_seq_stop()` 中斷未完成的 memcg 迭代並釋放暫存。讀值沒有跨欄位一致快照保證。 |
| `mm/vmscan.c:5803–5842,5845–5927` | `lru_gen_seq_write()` 配置、複製、建立 reclaim 狀態與 walk，逐項解析。`run_cmd()` 驗證節點、memcg 及 swappiness，執行指令再 put。遇錯即停，已完成的指令不回滾。清理 walk、plug 及 task 狀態後回錯誤或寫入長度。 |
| `mm/vmscan.c:5763–5801,5830–5837` | `+` 的 `run_aging()` 若序號超前回 `-EINVAL`，否則嘗試推進目前 max_seq，回 0 或 `-EEXIST`。`-` 的 `run_eviction()` 若指定代太新回 `-EINVAL`，訊號中斷回 `-EINTR`。指定代已過、達標或 `evict_folios()` 回零均可回 0，所以寫入成功並不保證達到所求頁數。 |

## 9. 哪些可以改成延後通知

| 可另送的資料副本 | 必須保留在原呼叫邊界的工作 |
|---|---|
| 本次來源、目標、掃描量、隔離量、分類、回收量及原因。例如 `mm/vmscan.c:4884,5010` 的 trace 呼叫點可供比對。 | `sc` 的本輪累加、停止與重試判斷、記帳、頁面所有權轉移、回寫及釋放順序。trace 呼叫本身仍由核心當下執行。 |
| 已完成走訪的熱度摘要、代數變化、每類與 tier 的 eviction、refault、protected 差額。 | PTE 與 notifier 的回覆、folio 位元更新、shadow 安裝和入列前還原、批次結算及世代發布。下一次同步判斷若依賴這些值，就必須能讀到既有更新。 |
| 群組上線、離線、mm 更換 owner、退出及節點壓力的通知，可供使用者空間汰除舊計畫。 | FIFO 與迭代游標、RCU 和引用存續、目標及頁面再驗證、回收保護、OOM 與等待者喚醒均由當下呼叫處完成。跨邊界只攜帶有生命週期檢查的識別資料。 |

**實作分界** 建議由使用者空間預先決定下一輪世代推進意圖、類型與 tier 配比、掃描上限及候選順序。消費時若答案缺失、過期、已超過本次額度或目標失效，要能在核心當場決定略過或走明確的備援，並分開記錄。持有頁表鎖、LRU 鎖或 RCU 走訪期間不可等待使用者空間答覆。單靠延後送達的觀測事件，無法補回同一次呼叫已經採取的分支。
