# 候選清冊與 daemon 喚醒設計審查

對照 [介面提案 73c167dc2](https://github.com/shiwulo/user-space-page-replacement/blob/73c167dc271e60be33b4f1414d831d1e94ad36d6/README.md#L92-L216)。這裡驗證偽程式碼的有限時序，並未操作裝置。若底層 helper 已提供喚醒或失敗回滾，應將保證寫入介面契約。

## 三個可重現的反例

| 原文位置 | 最短情境 | 修正與驗證 |
|---|---|---|
| L93–94、192–216 | IDLE 已檢查空佇列。唯一 DELTA 入列成功，外層只在失敗時設 need_wake。若 helper 沒有喚醒，沒有下個事件可救援。 | 先登記等待再讀 readiness。成功發布資料後喚醒 POLLIN，獨立狀態更新喚醒 POLLPRI。四種插入位置中可能漏醒的情況由 2 降到 0。 |
| L186–190 | GET_STATUS 先推進游標，複製給使用者失敗，且沒有下一次更新。原狀態仍未讀卻失去通知。 | 每個 fd 序列化狀態讀取。複製成功才確認快照的序號。四種複製與併發組合中漏通知由 1 降到 0。 |
| L106、117、142–150 | NEED_RETRY 到期，但讀取一直沒遇到 EAGAIN。只要其他訊息持續補入，重試就可能無限延後。 | 每批都回到計時器和狀態處理。示例每訊息一拍，第 3 拍到期，佇列長 8、64、1024 時，原本第 8、64、1024 拍才檢查，四筆一批均在第 4 拍檢查。 |

從 repo 根目錄執行 `python3 experiments/mglru-userspace/review/check_poll_model.py`。模型假設單讀者、正確的等待佇列原語和固定處理時間。拍數沒有毫秒意義。四筆只是示例，實作仍要限制每批時間及單筆成本。

## 建議偽程式碼

```text
fd = open("/dev/upager", O_RDWR | O_NONBLOCK | O_CLOEXEC)
bind_and_check_publish_status()
read_status_before_first_data()
loop:
    handle_due_timers(monotonic_now())
    events = poll_until_next_absolute_deadline()
    if interrupted: continue
    if disconnected_or_fatal_error: invalidate_session_and_reconnect_with_backoff()
    else:
        if priority_status: read_status_or_keep_pending()
        if readable:
            while within_count_and_time_budget() and not timer_due():
                dispatch_one_nonblocking_or_break_on_eagain_eof_error()

GET_STATUS under per_fd_reader_mutex:
    snap = copy_state_under_session_lock()
    if copy_to_user_outside_session_lock(snap) fails: return EFAULT
    under session_lock: last_read_status_seq = snap.status_seq
    return success
```

若複製期間產生新狀態，確認舊快照後仍有 POLLPRI。後續驗證需注入複製失敗、連續更新、終端斷線及長時間可讀，並量測最長服務間隔。讀取批次上限無法單獨保證低優先佇列獲得服務，應另測持續 PICK 壓力下的候選更新與 RESULT 延遲。
