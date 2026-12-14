# F0 九窗離線對照檢查

依 [九窗草案](M1-fixtures.md)、[探針表](M1-probes-v1.0.md) 與 [ABI](M1-ABI-v1.0.md) 檢查整理過的計數摘要。這是候選輸入格式，尚未校準負載或在 guest 驗證。程式不會執行負載、讀取核心或認定正式 B。

## 用合成資料重現

在檔案所在目錄執行，僅需 Python 3 標準庫。最後一行的 B 窗預期是 mixed，且仍保留 capped=1。三窗都計入分母。

```sh
python3 -B -m unittest -v test_f0
python3 -B -c 'import json,test_f0; g=test_f0.sample("F4-KSWAPD"); g["rows"][1]["metrics"].update(capped=1,memcg_direct=3); print(json.dumps([g]))' | python3 -B check_f0.py -
```

實際輸入用 `python3 check_f0.py windows.json`。退出碼 0 只代表產出報表。重複 JSON 鍵、重複窗號、同組重複階段、非法數值或未知窗型會拒收整份檔案，修正前須保留原始檔，不能剔除失敗窗。

## 資料約定

頂層是非空 JSON 陣列，每組含 `fixture` 和 `rows`。一組代表一次獨立重建的 A1、B、A2 對照。重試另列一組，不能覆寫。可先交部分窗型，報表 `absent` 列出缺少的窗型。F1 若預先指定原生老化對照，加 `"aging": true`，另查 ID 5。

每列含下列欄位。可用 `test_f0.sample("F1")` 等取得九種合成範例。

- `window` 為檔內唯一非空字串，`phase` 依序為 A1、B、A2。缺階段或順序錯誤會標為 INCONCLUSIVE。
- 每列 `probe_table` 固定填 `M1-probes-v1.0`。缺版號或全組共用舊版一律無法判定。若已記錄 oom、host_affected 為正或 readback_ok 為零，報表會提示停測保存。未填寫安全指標不能當作安全證明。
- `build boot cpus tools tracefs workload` 為組內相同的非空字串。分別指建置清單指紋、開機 ID、固定 CPU 集、工具指紋、格式指紋及等價負載規格指紋。未知值請省略或用 null。程式僅比對字串，無法證明雜湊來源、窗間無熱插拔或負載真的等價。
- `metrics` 為該窗獨立 S0/S1 差值或已核對的條件，非負整數。缺值和 null 均為未知。旗標用 0 或 1。每窗都要有 `triggered` 和 `observable`，分別指負載實際觸發，以及同窗觀測、綁核陽性、掛載、計數與排空可信。須另外保留原始證據。未知欄名不會抵銷必填欄位。
- `check_f0.py` 的 TRIGGERS 列各窗三段都要為正的標記。PROBES 列 A1、A2 各自要為正的探針。entry 是精確入口，native 是已確認的原生分支，enter 和 effect 分記語意入口與效果。尾碼依 v1.0 ID。只能填對應脈絡的測量，不能以共用呼叫端、普通 swap-in 或不同版本的編號代替。DEBUGFS 的老化和驅逐分別取自隔離子窗，保留兩個原始回傳值。拒絕操作時對應 valid 填 0，交人工複核。
- B 檢查相應必驗零。F1m 的 same_page 代表已用同開機去識別鍵串起選中、隔離、實收、交換 PTE 與讀回。ROOT、MAX、KSWAPD 另查來源匹配的 bypass 與零 rpc_submit、wait_ns。生命週期允許入口命中，需另查 guard 後效果及零等待。背景窗的 background_1 指 ID 1 背景子集，native_3 指 kswapd 老化，兩者不列入管理窗判零。

## 報表界線

INCONCLUSIVE 表示缺對照、條件未滿或證據未知，已觀察的零值衝突仍列在 conflicts。ZERO_CONFLICT 表示對照齊備但指定零值有非零觀測。REVIEW 保留背景模式比對和生命週期保護判讀。CONTROLS_PRESENT 僅表示本表要求的對照與零值一致。

每個 F4-KSWAPD 實體窗只計一次。global_direct 或 memcg_direct 掃描增量任一為正即 mixed，即使觸頂亦保留 capped 旗標。否則缺分類資料列 unknown，再依序分 capped、untriggered、pure。pure 只描述觸發、掃描及污染狀態，仍須另核對實收、來源和整組證據。background_total 只統計已交付列，無法察覺整窗被省略，須與事前凍結的執行清單逐一核對。

這份摘要無法驗 Eq1–3、等待預算、逐頁身分、實收佔比、資料正確性或觀測鏈本身。遇 OOM、讀回損毀、主機受影響或計數失可信，仍依原草案停測並保存現場。M0、F0 的實際可觸發性和正式 B 均未結案。
