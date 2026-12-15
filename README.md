# 把 Linux 的選頁策略移到 userspace

**一句話：讓 userspace 決定「丟哪一頁」，讓 kernel 決定「這頁現在能不能丟」，並由 kernel 實際回收。**

## 為什麼這樣拆？

我們想試不同的選頁演算法，不想每換一種策略就改一次 kernel。第一版先讓 daemon 從候選頁中隨機選，驗證接線；之後才讓策略參考 PEBS／IBS 的記憶體取樣，優先保留常被存取的頁。這不是把整個 MGLRU 搬出去：頁表、folio、LRU、swap 和回收安全仍由 kernel 管。

第一階段只改 **QEMU guest 內，指定 cgroup 的匿名頁，以及管理者主動寫入 `memory.reclaim` 的路徑**。不改 host；`memory.max`、`memory.high`、配置記憶體觸發的直接回收以及背景 `kswapd` 不等 daemon。驗收中的「MGLRU 呼叫為零」也只指指定測試窗和必驗路徑，不是整顆 kernel 都不再用 MGLRU。

## 架構總覽：上面是 userspace，下面是 kernel space（提案 `/dev/upager`；現行原型為三個 `debugfs` 檔）

```mermaid
flowchart TB
    subgraph U["User space｜選頁 daemon（提案目標）"]
        direction LR
        UC["read：收快照／差異<br/>計時與限速觸發 RESYNC"]
        US["mmap：讀 PEBS／IBS 樣本"]
        UD["read：收 PICK_REQ<br/>write：回 PICK_REPLY"]
        UM["read：收 RESULT<br/>ioctl GET_STATUS 核對累計遺失游標"]
        UC --> UD
        US --> UD
        UD --> UM
    end

    subgraph I["跨界介面（提案 /dev/upager；尚未實作，現行原型為 debugfs）"]
        direction LR
        IS["① /dev/upager（提案）<br/>ioctl BIND／RESYNC 回傳 sync_epoch<br/>read SNAPSHOT_CHUNK／DELTA"]
        IP["② perf_event_open + mmap<br/>讀取樣環形緩衝區"]
        IQ["③ /dev/upager（提案）<br/>read PICK_REQ；write PICK_REPLY"]
        IR["④ /dev/upager（提案）<br/>read RESULT（不含備援）<br/>poll POLLPRI + ioctl GET_STATUS（獨立黏著狀態）"]
    end

    subgraph K["Kernel space｜保留 folio 與回收責任"]
        direction LR
        KC["維護候選清冊<br/>鎖內核對版本 V 才發布並全塊入列<br/>版本過期或佇列滿寫入獨立黏著狀態"]
        KP["perf_event 取樣"]
        KQ["memory.reclaim<br/>送請求，限時等待，鎖內收單或結清逾時"]
        KV["重驗、隔離與回收<br/>先定案並回報 userspace_reclaimed<br/>溢出遞增累計值喚醒 poll；缺額另走備援"]
        KQ --> KV
    end

    UC <--> IS
    US <--> IP
    UD <--> IQ
    IR <--> UM
    KC --> IS
    KP --> IP
    IQ <--> KQ
    KV --> IR

    classDef u fill:#eaf4ff,stroke:#4386bb,color:#102e46
    classDef i fill:#ecf4ea,stroke:#4d8060,color:#184432
    classDef k fill:#fef1df,stroke:#b17d36,color:#472e10
    class UC,US,UD,UM u
    class IS,IP,IQ,IR i
    class KC,KP,KQ,KV k
```

### 中間這條線：用什麼 Linux 介面、傳什麼？

**現行公開原型與上圖提案不同。** 現行公開原型在 guest 裡使用 [三個 `debugfs` 檔案](https://github.com/shiwulo/user-space-page-replacement/blob/1407fd20e63955f2522eec738d042a4a1c68ac86/mm/vmscan.c#L5775-L5777)：daemon 讀 `/sys/kernel/debug/upager_request` 拿到文字 `seq nr`（請求序號、當輪候選數），寫入 `upager_reply` 的文字是 `seq slot`（選哪個**當輪**槽位），`upager_stats` 提供彙總計數；原型並非透過 `/dev/upager` 維護長期候選清冊並批次回傳。以下是**下一版 `/dev/upager` 設計提案**，不是已實作或凍結的 ABI，也不代表固定驗收映像採用同一份原型程式。

| 圖中介面 | Userspace 端（提案 `/dev/upager`） | Kernel 端（提案 `/dev/upager`） |
|---|---|---|
| **① 候選清冊** | `open("/dev/upager")` 後以 `ioctl(BIND, cgroup_fd)` 選定有權管理的 cgroup 並取得 `sync_epoch`；以 `read()` 接收 `SNAPSHOT_CHUNK`、`DELTA`。只忽略舊 `sync_epoch` 的遲到分塊與殘留差異；**同步期間（`SYNCING`）若收到當前或較新 `sync_epoch` 的提前 `DELTA`，絕不靜默丟棄，立即中止本輪並轉入 `NEED_RETRY`**；當本輪分塊缺漏、末塊逾時或 `GET_STATUS` 回報 `resync_required`（候選佇列滿或快照版本過期）時，將本輪標為失敗（`NEED_RETRY`）並依限速呼叫 `ioctl(RESYNC)` 換新 `sync_epoch`；套用差異對已提前移除之候選冪等。 | 驗證呼叫者與 cgroup；`BIND`／`RESYNC` 先在鎖外對候選表做一致讀取並記錄版本 `V`，進入 `session_lock` 後清空舊快照殘塊與過期差異（不影響優先 `PICK_REQ`）並遞增 `sync_epoch`，**於同把鎖內核對現行候選版本仍為 `V` 才清除 `resync_required` 並將該版所有 `SNAPSHOT_CHUNK` 一次依序排入單一 FIFO 候選佇列**（保證後續同 `sync_epoch` 的 `DELTA` 嚴格排在末塊之後）。若發布前版本已更新為 `V+1`（`SNAPSHOT_STALE`）或候選佇列滿（`CANDIDATE_OVERFLOW`），**不發布過期快照、也不塞回滿佇列**，改寫入獨立於資料佇列的黏著 `SessionStatus.resync_required`（附原因）並喚醒 `poll(POLLPRI)`。 |
| **② 記憶體取樣** | 透過 `perf_event_open()` 設定有權限且硬體支援的 PEBS／IBS 事件，`mmap()` 後讀取樣本；以行程及位址的有效期間對到候選頁。 | Linux perf 將支援的樣本寫入 perf ring buffer；與 `/dev/upager` 選頁請求是不同通道。guest 若不支援，不假造樣本；先以隨機順位驗證選頁。 |
| **③ 選頁請求與回覆** | `poll()` 等通知、`read()` 收 `PICK_REQ`，從已發布清單取最多 `N` 個，`write()` 回一筆 `PICK_REPLY`（帶交易三元組 `write_id + req_id + slot_epoch` 與診斷用 `view.version`），不等新取樣；逾時或 `ESTALE` 不重送同一筆。 | 行政回收送優先請求，只在整筆剩餘等待預算內等待。在端點鎖內核對 `write_id + req_id + slot_epoch` 與有效期限：有效回覆先單次收單並轉為結算中（`SETTLING`），遲到／重複／無效只記拒因不採用；隔離與回收完成後再於同把鎖內定案歸檔歷史。 |
| **④ 回收結果與獨立狀態查詢** | `read()` 收 `RESULT`，用同一組交易三元組對回請求，顯示**僅由 daemon 候選實際回收的頁數（`userspace_reclaimed`，不含備援）**與跳過／未回收原因。另於 `poll(POLLPRI)`（或定時）呼叫 `ioctl(GET_STATUS)` 讀取獨立黏著狀態，以自有讀取游標比對單調累計值 `dropped_results_total`，**即使沒有後續 `RESULT` 也能感知遺失**，不把缺失的交易結果當成零。 | 重驗、隔離及回收並定案交易歷史後，以非阻塞方式送出 `RESULT(userspace_reclaimed, skipped)`；備援回收另走備援路徑並獨立記帳，**不混入 `userspace_reclaimed`**。若結果佇列滿而遺失，改在獨立黏著 `SessionStatus` 遞增單調累計 `dropped_results_total` 與 `status_seq`（讀取不歸零）並喚醒 `poll(POLLPRI)`，不阻塞回收。 |

`/dev/upager` 是暫定的**字元裝置**名稱（取代現行原型之三個 `debugfs` 檔，但尚未實作）。同一個 session 的訊息帶版本、型別、長度；請求、回覆與結果帶同一組交易三元組 `transaction = {write_id, req_id, slot_epoch}`。每次 `BIND`／`RESYNC` 產生新的同步世代 `sync_epoch`，大型清冊依 `(sync_epoch, snapshot_version, chunk_idx, total_chunks)` 分段傳遞，並以 `session_lock` 作為唯一發布交接點（核對現行候選版本仍等於快照版本 `V` 才全塊排入單一 FIFO 候選佇列，確保同 `sync_epoch` 的 `DELTA` 嚴格排在末塊之後），完整收齊才替換本地副本；選頁請求有獨立保留容量與優先權，不排在整份清冊後面。`SessionStatus`（含 `status_seq`、`resync_required`、`resync_reason ∈ {NONE, CANDIDATE_OVERFLOW, SNAPSHOT_STALE}`、單調累計 `dropped_results_total`）獨立於所有有界資料佇列之外，可透過 `poll(POLLPRI)` 感知並以 `ioctl(GET_STATUS)` 獨立查詢；核心保存累計值不歸零，userspace 另存讀取游標計算增量。候選資料只包含不透明的 `candidate_id + generation` 與取樣所需的最小資訊，**不傳 folio／PFN／kernel 指標**。候選頁 `generation`、同步世代 `sync_epoch` 與交易 `slot_epoch` 三者各自獨立。

### 上半部偽程式碼：userspace 怎麼呼叫提案 `/dev/upager` 介面？

```text
fd = open("/dev/upager", NONBLOCK)
active_sync_epoch = ioctl(fd, BIND, cgroup_fd)   # 取得本輪 sync_epoch，kernel 清空舊殘塊並送快照
sync_state = SYNCING                             # 狀態：{IDLE, SYNCING, NEED_RETRY}
expected_idx = 0
sync_deadline = now() + T_CHUNK
next_resync_at = 0
seen_dropped_results_total = 0                   # userspace 讀取游標（獨立於 kernel 累計值）

background:
    if PEBS/IBS is supported:
        samples = mmap(perf_event_open(target, sample_event))
        for sample in samples:
            if its process/address matches a live candidate generation:
                update_heat(sample)
    publish_ranked_snapshot()                    # 不在回覆的路徑現算；無取樣時可用隨機順位

while true:
    # IDLE 不設逾時；SYNCING 等 sync_deadline；NEED_RETRY 等 next_resync_at
    ev = poll(fd, POLLIN | POLLPRI, timeout=next_timer_ms(sync_state, sync_deadline, next_resync_at))

    if ev has POLLPRI:                           # 獨立黏著狀態變更（即使無後續 RESULT、佇列滿或快照過期也會醒來）
        st = ioctl(fd, GET_STATUS)               # 讀 {status_seq, resync_required, resync_reason, dropped_results_total}
        delta_dropped = st.dropped_results_total - seen_dropped_results_total
        if delta_dropped > 0:
            seen_dropped_results_total = st.dropped_results_total
            report_result_overflow(delta_dropped, st.dropped_results_total)   # 不把缺失交易當成 0
        if st.resync_required:                   # 含 CANDIDATE_OVERFLOW 與 SNAPSHOT_STALE
            discard_partial_snapshot()
            sync_state = NEED_RETRY              # 標記本輪失敗，交由下方限速重試觸發 RESYNC

    while (msg = read(fd)) != EAGAIN:
        if msg is SNAPSHOT_CHUNK:
            if msg.sync_epoch < active_sync_epoch:
                continue                         # 忽略舊 sync_epoch 的遲到分塊，不干擾本輪
            if sync_state != SYNCING:
                continue
            if msg.sync_epoch != active_sync_epoch or msg.chunk_idx != expected_idx or version_mismatch(msg):
                discard_partial_snapshot()
                sync_state = NEED_RETRY          # 明確區分「本輪已失敗」，不再被 SYNCING 擋住重試
            else:
                append_chunk(msg); expected_idx += 1
                sync_deadline = now() + T_CHUNK
                if expected_idx == msg.total_chunks:
                    replace_table_atomically(msg.snapshot_version)
                    sync_state = IDLE            # 本輪成功
        if msg is DELTA:
            if msg.sync_epoch < active_sync_epoch:
                continue                         # 只忽略舊 sync_epoch 的殘留差異
            if sync_state == SYNCING:
                # 當前／較新 epoch 的 DELTA 絕不應早於末塊到達；絕不靜默丟棄，立即中止並觸發重同步
                discard_partial_snapshot()
                sync_state = NEED_RETRY
            else if sync_state == IDLE and msg.sync_epoch == active_sync_epoch and msg.base_version == table.version and no_gap_detected():
                apply_atomically_idempotent(msg) # 容許 RESULT 已提前移除之候選重複撤銷
            else if sync_state == IDLE:
                sync_state = NEED_RETRY          # 版本斷鏈或 epoch 異常：觸發重同步
            # 若 sync_state == NEED_RETRY，本輪已排定 RESYNC，不套用舊清冊差異
        if msg is PICK_REQ:
            # msg.transaction = {write_id, req_id, slot_epoch}（與 candidate generation、sync_epoch 分開）
            view = read_published_ranking(msg.cgroup)
            reply = {msg.transaction, view.version, first_N(view, msg.max_pages)}
            write(fd, PICK_REPLY(reply))         # 遇到逾時／ESTALE 不重送同一筆
        if msg is RESULT:
            show(msg.transaction, msg.userspace_reclaimed, msg.skipped)       # 不含備援頁數
            remove_only_revoked_or_stale_candidates_from_local_table(msg)

    if sync_state == SYNCING and now() >= sync_deadline:
        discard_partial_snapshot()               # 末塊遺失或停滯逾時：轉入 NEED_RETRY
        sync_state = NEED_RETRY

    if sync_state == NEED_RETRY and now() >= next_resync_at:
        active_sync_epoch = ioctl(fd, RESYNC)    # 限速去重並取得全新 sync_epoch
        sync_state = SYNCING; expected_idx = 0
        sync_deadline = now() + T_CHUNK
        next_resync_at = now() + RESYNC_BACKOFF
```

在 daemon 裡，讀取執行緒可把清冊更新與排序交給背景執行緒；回覆只讀已發布的版本。

### 下半部偽程式碼：kernel 怎麼接住同一套提案 `/dev/upager` 介面？

```text
on_ioctl(BIND or RESYNC):
    check_permission_and_bound_cgroup()
    snapshot = collect_bounded_snapshot(cgroup)      # 鎖外以一致讀取（如 seqlock／短讀鎖）收集候選表並記版本 V
    need_wake = false
    under session_lock:
        drop_pending_candidate_chunks_and_deltas()   # 清空舊快照殘塊與過期差異，不影響優先 PICK_REQ
        session.sync_epoch += 1
        epoch = session.sync_epoch
        # 唯一發布交接點：核對現行候選版本仍為 V 才全塊排入單一 FIFO 佇列，確保同 epoch DELTA 嚴格在末塊之後
        if session.candidate_version != snapshot.version:
            # 收集快照至發布之間已有更新（例如 V → V+1）：不發布過期快照 V，改設獨立黏著重試
            status.resync_required = true
            status.resync_reason = SNAPSHOT_STALE
            status.status_seq += 1
            need_wake = true
        else if not try_enqueue_SNAPSHOT_CHUNKS_all_or_nothing(epoch, snapshot):
            # 候選佇列滿：全部回滾不留殘塊、不塞回滿佇列，改寫獨立黏著狀態
            status.resync_required = true
            status.resync_reason = CANDIDATE_OVERFLOW
            status.status_seq += 1
            need_wake = true
        else:
            status.resync_required = false
            status.resync_reason = NONE
    if need_wake:
        wake_poll(fd)
    return epoch

on_ioctl(GET_STATUS):
    under session_lock:
        snap = {status.status_seq, status.resync_required, status.resync_reason, status.dropped_results_total}
        session.last_read_status_seq = status.status_seq   # 僅推進本 fd 喚醒游標；累計值絕不歸零
    return snap

on_poll(fd):
    mask = 0
    if any_priority_pick_req_or_data_readable(): mask |= POLLIN
    if status.status_seq != session.last_read_status_seq: mask |= POLLPRI
    return mask

periodic_candidate_update:
    changes = diff_eligibility_from_folio()          # 鎖外掃描 folio，不持 session_lock
    if any_changes:
        need_wake = false
        under session_lock:
            old_version = session.candidate_version
            apply_changes_to_candidate_table(changes)
            session.candidate_version += 1
            new_version = session.candidate_version
            # 僅於有效快照已發布（not resync_required）時，才把同 epoch DELTA 排入 FIFO 末塊之後
            if not status.resync_required:
                if not try_enqueue_DELTA(session.sync_epoch, old_version, new_version, changes):
                    # 候選佇列滿：不塞回同一滿佇列，改寫獨立黏著狀態並喚醒 poll(POLLPRI)
                    status.resync_required = true
                    status.resync_reason = CANDIDATE_OVERFLOW
                    status.status_seq += 1
                    need_wake = true
        if need_wake:
            wake_poll(fd)

on_write(PICK_REPLY(reply)):
    validate_message_length_type_and_session()
    under endpoint_lock:
        # 核對 reply.transaction = {write_id, req_id, slot_epoch} 與有效期限；view.version 僅供版本診斷
        if request_not_pending_or_identity_invalid_or_expired(reply):
            count_rejection(); return error
        mark_consumed_and_settling_once(reply)   # 單次收單，進入 SETTLING（保留至回收歸因完成）
        wake_waiter()

on_admin_memory_reclaim(cgroup, N):
    if outside_target_leaf_cgroup: return existing_kernel_reclaim()
    request = new_transaction(cgroup, N)         # 建立 {write_id, req_id, slot_epoch}
    enqueue_PRIORITY_PICK_REQ(request)           # 不持 LRU 鎖或 folio 鎖
    reply = wait_with_remaining_whole_write_budget(request)
    under endpoint_lock:
        # 若尚未收單（逾時／訊號／daemon 離線），先單次結清逾時；已收單者維持 SETTLING
        settle_timeout_or_confirm_settling_once(request)
    userspace_reclaimed, skipped = 0, []
    for id, generation in valid_reply_or_empty(reply):
        if userspace_reclaimed >= N: break
        if not revalidate_and_isolate(id, generation, cgroup):
            skipped += {id, generation, reason}; continue
        got = reclaim_using_existing_kernel_path()
        if got > 0:
            userspace_reclaimed += got           # 只累計 daemon 候選實際回收數，不含備援
        else:
            skipped += {id, generation, TEMP_NOT_RECLAIMED}
    under endpoint_lock:
        # 隔離與回收歸因完成後，才將最終結果定案寫入交易歷史
        finalize_request_history_once(request, userspace_reclaimed)
    if not try_enqueue_RESULT_nonblocking(request, userspace_reclaimed, skipped):
        under session_lock:
            # 結果佇列滿：改遞增獨立黏著累計值並喚醒 poll(POLLPRI)，即使無後續 RESULT 也可立即查得
            status.dropped_results_total += 1
            status.status_seq += 1
        wake_poll(fd)
    if userspace_reclaimed < N:
        fallback_for_remaining_pages(N - userspace_reclaimed)   # 備援另計，絕不混入 RESULT.userspace_reclaimed
```

這條回呼只限 guest 中指定 leaf cgroup 的管理者 `memory.reclaim`。 `memory.max`、`memory.high`、配置記憶體及 `kswapd` 不等 daemon。daemon 認為某頁很冷，也不能跳過 kernel 隔離前的資格檢查。

## 核心設計：先公布候選頁，平時排序，需要時取清單

不是等 `memory.reclaim` 發生才開始找頁或讀計數器。**kernel 預先告知哪些頁可以列入候選；daemon 在背景持續收 PEBS／IBS 樣本，維護一份冷頁順位。**

```mermaid
sequenceDiagram
    participant K as Kernel
    participant D as Userspace daemon
    participant P as PEBS / IBS
    K->>D: 啟動時送完整候選清冊與版本
    loop 定期更新
        K-->>D: 有變動才送新增、撤銷與狀態差異
        P-->>D: 背景收集記憶體存取樣本
        D->>D: 更新候選頁的冷熱排序
    end
    Note over K,D: 若版本接不上，重新取得完整快照
    K->>D: 要回收最多 N 頁
    D-->>K: 回傳已排好的候選清單（冷頁優先）
```

### 選到過期頁時會怎樣？

```mermaid
flowchart TD
    A["Kernel 收到 daemon 的候選清單"] --> B["取下一個候選頁"]
    B --> C{"Kernel 查 folio：<br/>這頁現在仍可安全回收？"}
    C -->|是| D["隔離並嘗試回收<br/>成功計入 userspace_reclaimed；失敗記暫時未回收"]
    C -->|否| E["不換出這頁<br/>記下候選 ID 與跳過原因"]
    D --> F{"還需要頁面<br/>且清單尚未用完？"}
    E --> F
    F -->|是| B
    F -->|否| H["定案交易歷史並旁路送出 RESULT（不含備援）<br/>若佇列滿則遞增獨立累計 dropped_results_total 並喚醒 poll"]
    H --> G["若 userspace_reclaimed 未達 N：<br/>剩餘缺額另走 kernel 原定備援（另計，不混入 RESULT）"]
```

1. **先給完整候選集合，之後定期送差異。** 候選資格不是回收保證，也不會為了維持清冊把頁永久釘住。
2. **取樣和請求分開。** daemon 在背景用取樣的位址及行程身分對到候選頁，持續調整冷熱分數，發布一份可直接讀取的排名。沒有樣本只代表沒觀測到，不直接當成冷頁；無法可靠對到候選頁的樣本不計入。第一版可以先用隨機順位驗證接線，再接取樣。
3. **請求時回一批，不重新掃描。** daemon 從最近發布的順位回傳最多指定數量的候選頁；沒有足夠候選可以回較短的清單。kernel 不必等 daemon 重新排序，也不把回傳數量當成成功回收數。
4. **kernel 最後把關。** 每個候選以不透明識別碼和世代標記，而不是 folio 指標。回收前重新確認它仍屬於指定 cgroup、仍可回收、識別碼也未被重用。已失效的項目跳過；daemon 沒回、沒有可用清單或等待用盡時，由 kernel 的備援路徑接手。

### kernel 怎麼更新候選清冊？

- **第一次：送完整快照。** kernel 在 daemon 建立連線時，送出指定 cgroup 的候選頁、識別碼、世代與快照版本。daemon 建立本地副本，再用 PEBS／IBS 資料更新順位。
- **之後：定期批次送差異。** 兩次更新之間，kernel 合併同一頁的變動；到更新時間，只送新增、撤銷和狀態改變，不重傳整份清冊。沒有變動就不送頁面清單。更新間隔先做成可調參數，不在這裡先定死。
- **漏一批就重同步。** 差異帶同步世代與起始／結束版本；每次 `BIND`／`RESYNC` 具獨立 `sync_epoch`，並以 `session_lock` 為唯一發布交接點：kernel 鎖外讀取候選表快照版本 `V` 後，於 `session_lock` 內核對現行候選版本仍為 `V` 才清除 `resync_required` 並將該版全部分塊一次排入單一 FIFO 候選佇列，確保同 `sync_epoch` 的後續 `DELTA` 嚴格排在末塊之後；若發布前版本已變為 `V+1`（`SNAPSHOT_STALE`）或佇列滿（`CANDIDATE_OVERFLOW`），則不發布過期快照也不塞回滿佇列，改設獨立黏著 `SessionStatus.resync_required` 並喚醒 `poll(POLLPRI)`。daemon 只在 `IDLE` 且 `sync_epoch` 與版本連續時冪等套用差異，僅忽略舊 `sync_epoch` 的遲到分塊與差異；若 `SYNCING` 期間收到當前或較新 `sync_epoch` 的提前 `DELTA`，絕不靜默丟棄，而是與分塊缺漏、末塊逾時或 `GET_STATUS` 回報 `resync_required` 一樣立即中止本輪、轉入 `NEED_RETRY`，並依限速以 `ioctl(RESYNC)` 換新 `sync_epoch` 重取完整快照。撤銷後若識別碼重用，要換世代。
- **不為了等更新卡住回收。** kernel 查詢時，daemon 用最近完整套用的版本回覆。差異送得晚，只會讓 daemon 推薦過期候選，不應造成誤換出。kernel 在隔離的當下以現行狀態逐頁重驗；沒通過就不換出該頁，繼續試清單上的下一頁。若沒有可用結果，走原定備援。

### 哪些頁可以交給 daemon？

「kernel space 沒有在使用」在這裡指的是：**這頁是目標 cgroup 的匿名頁，而且目前沒有阻礙安全回收的 kernel 狀態**。不是看它有沒有 kernel 虛擬位址，也不是要求 folio 的引用計數為零。頁仍映射在 userspace，不代表它不能換出；必要時由 kernel 的回收路徑解除映射，再按規則換出。

kernel 查 `folio` 與回收狀態，先排除不符合回收範圍、不可驅逐、正在寫回或疑似被 DMA pin 住的頁。現在的 classic 原型還限定 inactive LRU 上的單頁匿名 folio，並核對 memcg、NUMA node 與 zone；這是原型篩選條件，不表示其他頁永遠不能回收。第一次公布只代表「當時符合候選條件」；真正隔離前仍由 kernel 重驗。daemon 只對候選 ID 排序，不讀 `folio`，也不判斷 kernel 引用是否可安全釋放。

**現況：** 上圖是要做的設計。現有 guest 原型是回收時提出候選、daemon 回覆選擇；尚未驗證「初始清冊＋增量更新＋背景取樣排序＋批次回傳」。

- **不讓 userspace 碰 folio。** 傳的是候選識別碼與世代，不是 kernel 指標。daemon 回答的是排序決策，不代表已完成回收；最後要看實際回收的頁數。
- **不能拿舊答案回收新頁。** 設計用 `write_id` 區分整筆寫入、`req_id` 區分每次請求、`slot_epoch` 區分槽位世代。結帳與歷史登記在同一把端點鎖內；遲到、重複或世代不符的回覆只記帳，不再改動回收結果。
- **daemon 卡住時不拖住回收。** 等待 daemon 前要放開 LRU 鎖。目標是整筆寫入累計只等 **0.025 秒**，驗收上限 **0.030 秒**（含排程餘裕，guest 單調時鐘量測），不是每輪重給預算。daemon 缺席、逾時或回覆無效時由 kernel 接手，並分開記錄備援和正常 classic 掃描。舊原型不是這個整筆限時的實證。

## 先看代號：M0–M4 是工作階段，A1／B／A2 是實驗對照

### M0–M4：我們做到哪一步？

| 階段 | 白話說明 | 什麼算過關？ |
|---|---|---|
| **M0：建立基準** | 先弄清楚 guest 跑的是哪個 kernel、有哪些 MGLRU 路徑、哪些看得到。 | 版本和雜湊可追溯；呼叫清冊與 guest 的探針結果對得上；等待預算有規格；有效回覆、無效回覆和無 daemon 三種原型回歸通過。 |
| **M1：驗證 userspace 真的接手選頁** | 在指定的回收路徑上，比較原生與 userspace 兩種模式。 | 探針在原生對照確實有命中；切到 userspace 後，必驗原生路徑在指定測試窗為零，而且 kernel 確實回收了 daemon 選中的頁。 |
| **M2：驗證失效時仍能回收** | 模擬 daemon 卡住、晚回覆或推薦過期頁。 | kernel 不誤換出、等待不超過整筆預算、必要時能走備援；測試能對帳是誰選的、哪頁被跳過、最後回收多少。 |
| **M3：驗證取樣能改善選頁** | 將 PEBS／IBS 資料用於冷熱排序，和隨機選頁比較。 | 能把樣本對到正確頁面；比較冷熱選頁結果，並交代候選集有多少頁、其中包含多少熱頁。 |
| **M4：正式比較效能與成本** | 量測把策略移出去之後，究竟快了、慢了，還是回收品質變了。 | 跑之前先固定負載與門檻，再比較吞吐、延遲、CPU 成本與回收後的 refault 等指標。 |

### A1／B／A2：怎麼判斷「零次呼叫」是真的？

每一段都重建同等的匿名頁負載，不沿用上一段回收後剩下的頁。A1 和 A2 用同一種**原生**模式，中間只有 B 改成 **userspace 選頁**。

```mermaid
flowchart LR
    A["A1：先跑原生 MGLRU<br/>確認探針能量到呼叫"] --> B["B：改跑 userspace 選頁<br/>確認原生必驗路徑為零，且真的有回收"] --> C["A2：切回原生 MGLRU<br/>確認探針重新量得到呼叫"]
```

重點是：**如果 A1 或 A2 量不到原生呼叫，B 的零不能算成功**，因為可能是探針沒看到。反過來，即使 B 的探針都讀到零，若沒回收任何 daemon 選中的頁，也不算替代成功。這個結論只適用於指定的 guest、負載和必驗路徑。

## 現在做到哪裡？

**更新：2026-12-14（台灣時間）。M0 檢查項 3／4，未結案；M1 未驗收；尚未進 M2。**

| 部分 | 已確認的結果 | 還缺什麼 |
|---|---|---|
| M0 基線 | 已固定 guest 映像、ABI 和等待預算；已取得 A1 寬探診斷。 | 正式 fixture 與必驗探針的對照，以及同映像實機證據仍未閉環。 |
| M1 驗收程式 | 在隔離副本完成欄位長度與缺值檢查，以及 endpoint 計數接線；編譯、既有 12 項離線測試通過。 | 離線結果不是 guest 正式驗收。 |
| Pack #4：逐 CPU 附掛 | 獨立 A1 負載診斷已核對 32 條 BPF links：14 條 kprobe、18 條 tracepoint。 | 正式 A1／B／A2 的逐 CPU、逐 link 證據尚未齊全。 |
| Eq3：回覆逐筆對帳 | 故障注入實測 6 次接收＝1 次消費＋5 類拒絕各 1 次。 | 正常 B 的回覆收到 `ESTALE`，尚無同窗 S0／S1、端點排空及 B／A2 的完整證據。 |
| F1m：找出同一頁的終局 | 追到 6 個選中頁面最後由核心傳統路徑收走；全窗回收 43 頁，userspace 立即回收 0 頁。 | fixture 未鎖定，未證明 userspace 達到正式回收佔比。 |
| F4：純背景回收 | 最近固定條件 5 窗，3 窗為純背景，2 窗混入直接回收。 | fixture 未鎖定；不挑成功窗替代整組結果。 |

候選頁的初始快照、後續差異更新、PEBS／IBS 排序是**設計目標**，不是目前已全部實作或驗證的功能。M0／M1 的驗收門檻不因上述診斷而變更。詳見[完整設計與證據快照](https://github.com/shiwulo/user-space-page-replacement/blob/a8fc3a0bc843eb9f451c466c920c165393ececd6/experiments/mglru-userspace/review/STATUS-2026-12-14.md)。

## 怎麼知道有替換成功，而不是沒有測到？

1. **A1 和 A2 都用原生路徑**，B 才切換成 userspace，三段重建同等匿名頁負載。必要探針要在原生對照有命中；B 中只在確認探針健康、實際有回收的前提下判零。
2. **B 不能只看零。** 要有有效回覆，也要有實際由 userspace 選中而回收的頁；佔比低於 **1%** 不宣稱 userspace 主導。正常 classic 掃描另計，不能跟備援混算。另用小測試驗證單頁原型確實會回收選中的頁。
3. **按 CPU 查探針。** 兩個 vCPU 各驗證 9 個 tracepoint、6 個原生入口和 1 個 canary，共 32 個 links。計數與取證分開；安裝失敗、正對照沒命中或必要路徑不可觀測時，不能把零當通過。獨立診斷已看到部分原生訊號，但必驗探針的正式窗口與陽性對照仍須核對，不能以跨窗資料補成通過。
4. **另外測不該等待的路徑。** `memory.max` 壓力和 `kswapd` 用獨立測試窗，確認真的有壓力或掃描，但等待 daemon 的時間為 0。另用 daemon 停住、無 daemon、無效回覆與讀回比對驗證備援。

### 1229-C 核對了哪些 tracepoint 檢查？

以下行號來自受控驗證程式的原始碼摘錄。Pack #4 的獨立 A1 診斷確認了 18 條 tracepoint link 的附掛情況。這次摘錄沒有逐條執行的原始紀錄，無法據此確認 18 條 link 都無遺失、計數守恆且成功卸載。**正式 B 仍未驗收。**

- **事件遺失**：L842–846 彙總各 CPU 的 ring buffer 丟棄、ABI 不符與未知列舉值，檢查是否有任一項非零。L848 列出前兩項的診斷值。
- **計數守恆**：L841 僅在註解提到運行中的 link 漏記與靜止後的 `run_cnt`。L505–506 是 canary 測試的輸出欄位。L317 計算 ABI 欄位數，與事件數無關。
- **結束與卸載**：L865–866 檢查 `upager_percpu_detach_and_reconcile()` 的回傳值並在失敗時報錯。L497 是 canary 測試中的同類檢查。

## 下一步

1. **查清正常 B 為什麼收到 `ESTALE`。** 錯誤碼本身分不出遲到、重複、請求 ID 錯誤或世代不符。診斷會對上 daemon 實際送出的欄位、核心記錄的拒絕原因，以及同一 guest 的單調時鐘和該筆請求的截止時間。離線修補尚未用新的 guest 執行驗證。不先延長等待預算，也不重送同一筆請求。
2. **核對 ID 1 的正式對照窗。** 探針表把 ID 1 放在 root/native、ID 2 放在 leaf/admin，ID 3 是另外的 kswapd aging 對照。舊診斷曾觀察到 ID 1／3 的入口，但該窗混有直接回收。非 root F1 不會走 ID 1 的原生 root 分支；先核對凍結的驗收表，不拿另一個窗口補算。
3. **補正式 M1。** 等正常 B 的原因釐清後，依原條件驗證同窗 S0／S1、端點排空、逐筆守恆及 A1／A2 陽性對照。F1m、F4 各自完成正式驗證，不以診斷樣本代替。
4. **之後才進 M2–M4。** 依序驗證失效處理、以 PEBS／IBS 做冷熱選頁，以及固定負載與門檻下的效能和回收品質。曾觀察到 guest PEBS 回 `ENXIO`；host 取樣重播不是 guest 即時取樣。

## 原始碼基準

基準為 Ubuntu Linux `7.0.0-44.44`；本文件描述 [原型 commit `6519f41b`](https://github.com/shiwulo/user-space-page-replacement/tree/6519f41b0a14c1dff427b8627b76b6a53dd492a9) 與後續驗收設計，不把待實作設計算成原型現有功能。

- [Tracepoint 宣告](https://github.com/shiwulo/user-space-page-replacement/blob/6519f41b0a14c1dff427b8627b76b6a53dd492a9/include/trace/events/upager.h)
- [原型請求與回覆](https://github.com/shiwulo/user-space-page-replacement/blob/6519f41b0a14c1dff427b8627b76b6a53dd492a9/mm/upager_lab.inc)
- [回收分支](https://github.com/shiwulo/user-space-page-replacement/blob/6519f41b0a14c1dff427b8627b76b6a53dd492a9/mm/vmscan.c)
- [M1 schema 的證據邊界](experiments/mglru-userspace/review/M1-schema-provenance.md)

### 怎麼回報被跳過的頁？

這是正常競態，不是整批失敗。在隔離與回收歸因定案後，kernel 以同一組交易三元組（`write_id`／`req_id`／`slot_epoch`）旁路回報給 userspace daemon：哪個候選 ID 被跳過或暫時未回收、對應原因（例如世代過期、資格已撤銷、目前無法安全隔離、隔離後暫時未回收），以及本批**僅由 daemon 候選實際回收的頁數（`userspace_reclaimed`，不含備援回收）**。若旁路結果佇列溢出，kernel 不阻塞回收，而是遞增獨立黏著狀態中的單調累計 `dropped_results_total` 與 `status_seq`（讀取不歸零）並喚醒 `poll(POLLPRI)`；daemon 透過 `ioctl(GET_STATUS)` 以自身讀取游標比對增量，**即使沒有後續 `RESULT` 也能即時偵測遺失**，且絕不將遺失的交易結果當成零。daemon 可先將被撤銷或過期的候選移除，後續差異對此採冪等套用；暫時無法回收的候選不一律永久移除。備援回收另走核心備援路徑並獨立記帳；不改 `memory.reclaim` 原有的寫入回傳格式，也不回傳 kernel 指標。回報是旁路，不為此多等一次 daemon。
