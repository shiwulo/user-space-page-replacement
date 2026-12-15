# 指定 memory.reclaim 的批次選頁試驗

使用獨立 2 vCPU、768 MiB QEMU/KVM guest，單一記憶體節點、256 MiB 私有 swap，MGLRU 關閉，起初測非 root cgroup 的匿名基頁，後續增加乾淨檔案頁與 active 降級。實驗 writer 開啟專用 fd，daemon 以選取集合決定要處理的候選。此路徑沒有 classic 自動補掃，未達目標回 EAGAIN，已回收的頁不回滾。其他程序與非管理壓力路徑維持原狀。這是獨立試驗，未取得正式 M1 驗收。

## 第一版　每輪最多 64 個候選、32 個選取

最早試跑在 zero 案例因工作負載子程序繼承停止管線而卡住，終止該 guest。修正後將管線建立移到工作負載 fork 之後。加入回覆計數及進度保護後，以同一映像分兩次開機，映像 SHA-256 為 `56c71369b31a3568383bf4abade830907b5858c8fb21e04a77793a400fa1cfd4`。

| 模式 | 目標頁數 | 往返 | 提名 | 隔離 | 實收 | 已換出 PTE | 等待 ns | 寫入結果 |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| 無 daemon | 128 | 0 | 0 | 0 | 0 | 0 | 0 | EAGAIN |
| 空選 | 128 | 1 | 0 | 0 | 0 | 0 | 416571 | EAGAIN |
| 超額 | 128 | 1 | 0 | 0 | 0 | 0 | 27458454 | EAGAIN |
| 靜默 | 128 | 1 | 0 | 0 | 0 | 0 | 26506492 | EAGAIN |
| 重複 | 128 | 18 | 533 | 533 | 128 | 405 | 265579 | 成功，拒絕 18 次重複回覆 |
| 隨機 | 128 | 13 | 416 | 416 | 128 | 288 | 1859565 | 成功 |
| 冷頁優先 | 128 | 13 | 416 | 416 | 128 | 288 | 282399 | 成功 |
| 冷頁優先，大目標 | 16384 | 642 | 20512 | 20512 | 9991 | 10521 | 25509243 | EAGAIN，最後一筆 ESTALE |

各窗資料逐位元組讀回一致，kswapd 掃描和 oom_kill 增量為零。提名與隔離為逐次累計，可能包含同一頁。已換出 PTE 只描述取樣時的頁表，寫回中的頁仍可能在 swap cache。實收取 shrink_folio_list 的回傳記帳。大目標未達標，下一輪維持 25 ms 名義預算與 30 ms 實測上限。

兩次序列輸出 SHA-256 分別為 `8c86c063373104bcdd17659a1741e3aa17b31ddb039a9073ae6224b8b2fdf3af` 和 `e664587e4d12d8fa8136f48502353f990313cb207bcef36831f6424f50d204f6`。

## 512 槽基線

每輪由 daemon 全域排序 512 槽，最多提名 256 頁，核心每 64 頁重檢一次。無效遮罩在期限內仍可同序號重送，此規則僅適用實驗介面。掃描數含重檢失敗的嘗試，隔離數另計。這批資料沒有為其他回收入口掛探針，無法據以認定正式 B。

小目標七例通過。無 daemon、空選、超額、靜默均回 EAGAIN，掃描、實收與換出皆為零。重複回覆拒絕 14 次。三個陽性案例各實收 128 頁。

同一開機內依序冷、隨機、隨機、冷、冷、隨機、隨機、冷、冷、隨機，各次目標與實收及 pgsteal 增量均為 16384。等待 4834827 至 12915423 ns，142 至 193 輪。換出 PTE 依序為 17888、17766、18054、32762，後六次皆為 32768。這項讀回前的額外換出有明顯順序效應，不能由此判定哪個策略較佳。兩批均逐位元組讀回成功，pgscan 與提名數相等，kswapd 掃描及 oom_kill 增量為零。

- bzImage SHA-256 `f655dcce07d87fddcc0f689be0aa708bfac66a952331278164b4bc3d4ced9f46`
- 小目標序列 SHA-256 `5830ff729cef70c19e2c41f7dd8bcd42416b2564157f636b16865c75c5e32dcc`
- 大目標序列 SHA-256 `2344048535ed92cfdd8a99c5a44bf42013ff1d4a5c8ff52d9b49ed2d2fab6687`

## 雙端取樣與 daemon 優先處理未映射的 swap cache

同一把 LRU 鎖內由兩端交替走訪，游標相遇只取一次，最多看 1024 項。兩策略看相同類型的快照。drain 優先提名未映射且在 swap cache 的候選，寫回中頁面仍由核心排除。這個提示不能證明頁面身分或預測寫回完成。

首次只要有優先候選就只挑該群，五次大目標中兩次耗盡 1024 輪，分別實收 9640 和 10134，均為 EAGAIN。修訂後若上限為 256 且優先候選不足 128，該輪改用完整冷頁排序。原等待上限不變。

八個小目標案例及十個大目標案例通過序列檢查。小目標 drain 實收與換出均 128。大目標各實收 16384，冷頁排序五次換出 16863、16845、16844、16633、16644，drain 五次換出 16498、16500、16469、16384、16384。屬同開機交錯診斷，未證實因果或正式效能優勢。檢查器核對 daemon 記帳及 digest 格式，無逐筆遮罩可重算 digest。

- 映像 SHA-256 `8b723c20adbd0d0a760ed075531204824f6ea5d45020f817362e4a99885b21ff`
- 失敗大目標序列 `62bd24c112dbfe3bc8c8b156d699ed21c14772997209143926b32de5fc2e22be`
- 修訂後小目標序列 `961fe34fc7b771ddcb5cd6294f65e99fbe8af2d0b7cbaa7321c38b7bfd6f84c5`
- 修訂後大目標序列 `831607ece56e6a4940afa735cdb250f7dd6e41eda60f52f9602af94355365d41`

### 交換快取對帳

另跑小目標八窗與大目標十窗，全部符合「present + swapped = 工作集頁數」及「swapped = 實收 + 同一 memcg 的 swapcached 增量頁數」。這支持額外換出的頁仍在交換快取的解釋。僅適用此靜止、無共享的匿名工作集，無法由總數還原逐頁寫回順序。兩次序列 SHA-256 為 `d98eb405fa4baa6da488e5fa34a98b7c385cc0f722ec367d541cce8a5005dbe9` 和 `678b802362b9ef41f396a3f9df0ff509ad783290268d9431b9d1b1a6f488ad0c`。

## 乾淨檔案頁與重現

實驗 writer 明確指定 swappiness=0 時僅交付 inactive file 單頁，禁止交換與寫回。max 維持匿名路徑。兩者在隔離前均重驗類別與資格。檔案工作集由唯讀 virtio block 映射建立，未使用 tmpfs。空選保留全部 8192 個 present PTE，回 EAGAIN。陽性由 daemon 選 128 頁，隔離、實收、pgsteal 均 128，剩 8064 個 present PTE，無 swap，完整讀回通過。未涵蓋髒檔、共享寫入與多頁 folio。

在具備 KVM、靜態 C 開發環境、cpio、Python 3 的 x86-64 主機，使用本分支編譯且內建 memcg、MGLRU、debugfs、swap、virtio block、initramfs 的核心和靜態 BusyBox。從可寫的空目錄執行，QEMU 可指向本機韌體啟動包裝程式。腳本僅掛載新建的 guest 磁碟，每次保留獨立輸出目錄。切勿直接在主機執行 batch-init。

```sh
export KERNEL=/path/to/bzImage BUSYBOX=/path/to/busybox
for suite in file small large; do
    /path/to/repo/experiments/mglru-userspace/source/run-batch-guest.sh "$suite" || exit 1
done
```

重現腳本三次開機依序通過 2、8、10 例。SHA-256 如下。

- 映像 `cec28d9c0a8682b4cc3797402a3c64f2c1e16651fe8bde618976d5f5b0d7d6b0`
- file `a047b6b6ca292842f16d386134856c72d0b1a8becab61033954627260e3d98bd`
- small `0f3cdc676518d4a6a15d61e39f74a041e4339438ec086d84c616414315e890e1`
- large `992cb5bd968740e49543499debf17d0f9eb2d1e55ba264015347053cab0bbbd4`

## 由 daemon 提名 active 頁降級

開啟端點後可用 UP_BATCH_AGE_FIRST 要求每次回收先提供一輪 active 快照，維持同一種 LRU 類別。核心只對遮罩選中的頁面鎖內重驗並降級，後續由 daemon 重新提名 inactive 頁進行回收。兩輪沒有持久頁面識別碼，不能主張同頁。age_picks 與 aged 分別記降級提名及實際降級，均不列入 pgscan 或 pgsteal。全 guest pgdeactivate 只在隔離環境用作交叉檢查。

另以 age 和 age-anon 執行重現腳本。各含空選和陽性。前者用唯讀磁碟重讀，後者由負載重讀自身匿名映射。空選回 EAGAIN，沒有降級、掃描或實收。陽性各降級 128 頁，另實收 128 頁。檔案窗以 mincore、memcg file 用量、pgsteal_file 及 PTE 數交叉核實，另查 pgsteal_anon 為零。每窗先檢查完整駐留與計費。分類回收計數為全 guest 數字。

匿名初版降級 128 後連續 32 輪沒有實收，136 個換出 PTE 全留在交換快取。另一次每遇小批次都等待的試驗在實收 110 時逾時。最終 daemon 在第 3 至 5 次請求且候選不足 128、沒有可優先處理的交換快取頁時才要求暫停 250 微秒。三次獨立開機均通過，但輪數仍有變動，沒有延遲保證。七筆手動變造的計數或完成列均被檢查器拒絕。

- 無進展序列 `448e299c2c3800be47484b13bfd937fb1d2641cdd670886528382fb585338389`
- 逾時序列 `795ffe9f471c66fece6701fa2e086026cf1f8272edf3ab5c66cf1da412b7362a`
- 映像 SHA-256 `5970524947d762acdef6544f8d1f07fa754ddc9d815cb7ae6ac3f8c3164c1e51`
- age-anon 序列 `548676b73229284582b1035a5d404cd4dd623b3ae2fdd725e73085a3cbf9db40`
- age-anon 序列 `90a7a2b39130696668ca396867fde18e21481c1221529c1366b4864516811b37`
- age-anon 序列 `f664bc53304e733d253c93e56991e6c6a39d0d08bdab49d62435a22a4247acf1`
- age 序列 `a34469dd07466e2718e88803b0b1bf57fb404394d39a5d06f1a4b800e9af2c20`
- file 序列 `4d2bcc5d4ffa13087961536755b11d29fe4f47e30c966161464f39cb007e0d2b`
- large 序列 `69ecceaccae3311ee1641427d1dbf1101eb2769cee35a00e13f1771e4d71a2ee`
- small 序列 `fb98a9b9c9eec122a2d05291ef89912558921b77d950c6770e5000ccf6516b01`

## 端點中斷與回收進展

writer 操作期間持有 ub_control。新 daemon 的 open 與變更降級選項的 ioctl 都採 trylock，忙碌時回 EBUSY。close 仍能取消未回答的請求，喚醒 writer。small 新增 disconnect，收到請求時嘗試變更選項，確認 EBUSY 後不回覆就關閉。檢查 writer 回 EAGAIN、收到零回覆、無掃描與實收，再以後續案例驗證端點能重新使用。這沒有刻意製造兩個 daemon 搶同一筆的排程。

首次回歸的大目標 drain 有一窗只實收 16273，剩 111 頁，等待 6260437 ns，回 EAGAIN。序列 SHA-256 為 `7f7aa58200ee62ac0d1cbfebb32a440fbab5811bdb94bb9967dbcfa2f157c5c4`。沒有逐頁歷史可判定是否重複提名同一頁。修訂後若小於 256 的提名上限連續不變，每四次重複讓冷頁排序重新選整批。這個上限也受可見候選數限制，並不等於精確剩餘量。

修訂後六次獨立開機均通過，含兩次各十窗的大目標。以下列出 SHA-256。

- 映像 `056f9d60bc9070f59fad32de1992430845d02d8380ec2cd95e09ce77eee206a0`
- age-anon 序列 `9b0ac68b91fd3dfa1ef38fdfff841ba458f4f675b41ec04f46891838dc898e11`
- age 序列 `546040d9771ed1cce4b8d3c09d871d78eaaac13cab2c38f13d2b51de3a0fbd6c`
- file 序列 `c9df7fa2f89d86ad1767dcab69e6bbe26af325ba3a0cc5d6188cc417df0c643b`
- large 序列 `23f50dbfbe04b4bcba64f933c6915fc6b38a7b165ce3f00e62b7c63f205dcb80`
- large 序列 `73773b524a27f332481f8a1641b78a71c81677a13f4ff3baedaa2e56a4a8185b`
- small 序列 `ee00d0f8e0ba721d952301a1755a7f887104f85eff75df721b741b7d86d027fc`

## 相鄰兩輪的頁面身分

follow 套件由 daemon 要求 UP_BATCH_AGE_FOLLOW。第一輪選中並成功降級的 folio 只保留到第二輪，以第一輪遮罩設定位元的升序編號。這個對應最多 256 頁，靠未中斷的引用維持，沒有公開 PFN。若有任一頁未能降級或交接前失效，釋放引用並結束。隔離前仍逐頁重驗。第二輪不再補入其他候選，短缺回 EAGAIN，已完成的降級與實收保留。一般 age 模式仍是獨立快照。

三個檔案頁案例第一輪均選中並降級 128 頁。第二輪重送上一筆回覆均回 ESTALE，再依序試驗空選、選半數、全選。掃描、隔離、實收、mincore 缺頁與檔案用量下降分別相符，為 0、64、128 頁。前兩例 EAGAIN，末例成功。每例均收到三筆回覆，接受兩筆、拒絕一筆。身分對應來自核心持續持有引用的實作，guest 計數僅支持總量，沒有逐頁外部追蹤。尚未提供任意跨輪或跨 session 的永久識別碼。

- 映像 SHA-256 `ff4e09716f4c619e56685ab3a43b1878cbbcdc272a721a97115c7dec0b868361`
- age-anon 序列 `f4728a9cb1a0efc9374fe840b1518db26860112aed102e2bd0edb1f995fb44ba`
- age 序列 `381595c16bfec0a52c29431e19cd2e08256e94056535c0b59a4a28d4016e5756`
- file 序列 `5c159804a58e31f8a18ff6c1e2f3814c352b2765404a47421f62e7e09434d4a8`
- follow 序列 `565f025e295bf8834195da0587f1878a9e7f369e142b717f5ba0da5fdcbeb0d6`
- large 序列 `1ee8ee4f1779676582c993e00b076a8f333670d565fb764f91380a3abd092774`
- small 序列 `8e40b601ad0883f0ac67e45065bca1a1b0c1e5b856697ba0225a3049e68b7c89`

## 混合工作集由 daemon 配額

在實驗 writer 的 swappiness=100 窗，匿名與乾淨檔案基頁各有最多 256 個候選，兩邊合計最多提名 256 頁。核心按快照類別將同一個回覆拆成分開的隔離批次，檔案批次禁交換和寫回。其他 writer 不受影響。此模式不與 active 首輪併用。

mixed 在同一 cgroup 內同時建立 32 MiB 匿名與 32 MiB 唯讀磁碟工作集。目標 128 頁，由 daemon 在第一輪要求 32 或 96 個檔案頁，其餘指定匿名頁。兩種配額皆按 pgsteal_file、pgsteal_anon、檔案駐留、記憶體用量及匿名 PTE 核對，兩份工作集全量讀回。第一輪檔案提名不保證實收，若失效，測試會因分類回收數不符而失敗。

首測實收比例正確，額外換出 256、255 個匿名頁。修訂後續輪只選可見的未映射交換快取候選，缺少時一次只追加一頁，第二與第三輪允許各要求短暫等待一次。兩次重開機各測兩種配額，每次均達標。額外換出分別為 0、21 及 7、28 頁。樣本僅作機制診斷。

- 首測序列 `a9a395d9ed4ee0b98d2e3953b0bdcb1cc37d33528f471c989aadcd1b6427261f`

- 映像 SHA-256 `91a4d82bc4c5008a51c4bde266a53aa9f2e430dc8a9cd7e02a7910926d0a162b`
- age-anon 序列 `b5a02970c547a2c67b03ba07f060a6f7dc1e3135fab8f83bf1408f7c49f0a48d`
- age 序列 `d4caa7aa96c715b212115cedc78cd3aeeb31c7a681ab5036be3e5fbfa86e5579`
- file 序列 `23a1107b8cafab6ae5eace8e97b995e22b10cccc79e0c1a7ff3aad170fd24b60`
- follow 序列 `eaf3fd84e588a8a1d7cf7f203ce10ea2d9d3e73f0d67541adc04c151157e1e84`
- large 序列 `32222adb9f576c65e9ba97627d19b2f43ce795d8afe4ae3abda2e18498fecd41`
- mixed 序列 `e291bd35ca562152d8ea9e903e744383c354cca6f0623359f3cafc29400bf51c`
- mixed 序列 `d9ce5323a69a8e1830eb7cb4ffc9248ff9257a6b7a6f6e2af4685578e2da61b3`
- small 序列 `dcb0acc716f0639586e8af1e76920f03556268ec1140204484d95e1434ff4dea`

## 模式與降級對帳

設定、關閉和 writer 開始時的模式快照都由 ub_lock 保護。執行中的 writer 禁止重設模式與新連線。一般 daemon 先設定降級再透過 UP_BATCH_INACTIVE 復原，驗證同一連線的切換。降級每 64 頁檢查致命訊號，略過只剩快照引用的候選，並比對 memcg 與 guest 的 pgdeactivate。這個引用數檢查只反映重驗當下。

共用旗標函式最初在降級後仍用 active 類別產生第二輪提示，三個 follow 案例均被 daemon 拒絕。失敗序列 SHA-256 為 `d3f13bebaeccc40f3344828095ff7d383024d9ed6559f0daabb7a4efe0db2882`。修正為先轉換 LRU 類別，再產生第二輪旗標。

- 映像 SHA-256 `1d3bd7d7415abe7e6724c5947f45041da483e4d952d21dde17eda7abd58fa05d`
- age-anon 序列 `34953c7963d4a47038be2273f4c9aa3ad3abecc2e7e7fc02ff96975deaae57d1`
- age 序列 `b5546a2e6afa58f3afe40f4a3f36e562003f49915d9620bdbf7e704a38a5fb51`
- file 序列 `4187e794b39d9ab79be2f728d8390ad541928a8e43d07623a11ae48195b3b695`
- follow 序列 `ae17198e33d5ddba3b47436a046ae880640872b6945ca5954ab27fac949d7be4`
- large 序列 `57ed5bc49bbcfe5f79e904c99ebee9e4694c20e148a500b3adda7d2db35607da`
- mixed 序列 `f2b149c70483576589f580e123a60a82b4b3c28a4db35cd97d559b0da1dcc63e`
- small 序列 `bb9dcdcbde5ab961e4ec46340895cc24cc546eb3afb2d54d14293ca440db469b`

## memory.max 直接回收的預選試驗

以 pressure 套件測四個獨立 cgroup。子行程建立 32 MiB 唯讀檔案映射，並在所屬 cgroup 以 C11 選頁函式預提交。父行程在 cgroup 外將 memory.max 調到 30 MiB，再復原並通知子行程核帳和讀回。這測的是降低上限引起的直接回收，尚未涵蓋分配時超額或 kswapd。使用者空間預選和負載在此測試共用子行程。

upager_preselect 只允許一份使用中的快照。候選最多 64 頁，使用者空間最多選 32 頁。從快照起算兩秒後不得消費，延後工作負責清理剩餘引用。重送已提交回覆須回 ESTALE。沒有可取用的選頁時保留核心進展。消費端嘗試取得短鎖，只接受符合目標 memcg 與 lruvec 的 inactive file 直接回收。這條路徑根據程式控制流不等 daemon 回覆。一般隔離、節流和 I/O 仍可能等待。

| 模式 | 預選 | 到期丟棄 | 預選實收 | 其他實收 | 總實收 |
|---|---:|---:|---:|---:|---:|
| 原生 | 0 | 0 | 0 | 975 | 975 |
| 空選 | 0 | 0 | 0 | 975 | 975 |
| 過期 | 32 | 32 | 0 | 975 | 975 |
| 有效 | 32 | 0 | 32 | 920 | 952 |

上表為首次開機。第二次過期窗其他實收與總實收均為 976，其餘相同。預選實收為有效窗總量的 3.36%。其他實收以 memcg pgsteal 減預選實收計算。fallback_calls 僅計已提交端點遇到空槽或過期的呼叫，無法細分所有原生回收原因。四窗 mincore 缺頁均與總實收一致，完整讀回，未見 kswapd 掃描與 OOM。這些計數不能證明全部壓力回收已交由使用者空間。

首輪外層檢查器尚無 pressure 入口，補入後對原始序列與重跑序列均驗證通過。另以 test-pressure-log.py 驗證 14 個單欄變造均被拒絕。首次序列 SHA-256 為 `359c2f6e18d254015d9b8cb1743e8df0c1e2a3292e34be60078a350b1fdc3d34`。

- 映像 SHA-256 `ea7c054361b1b65603f6fc58ca3f2d8d96fee6fe96bb927d47f7093063a0f28d`
- age-anon 序列 `6f222bfde304718c6e9ac99fd85aec086b29201e4428a0c1808c52a211392c0d`
- age 序列 `793fe94b27ceb3a5838f462cf607693066521e979cfb28fd13f5d73a1ce9288d`
- file 序列 `bfc77cb063faae2abcf277dd02f6fbca7dd2262bd782e4feb1c805922e5aecf0`
- follow 序列 `6f142c21fc4f88877c2576d20079c147303883dfd6fea06598a6bee52edbd3ac`
- large 序列 `be9511645a79b632d8d72a2aa5e17cc56f955535b124b0f679b0291788c06fe4`
- mixed 序列 `dc79e9e0439b49f06ac0fdefd1ec586087edc62e72c360dc1f3b0c1b8507260d`
- pressure 序列 `707416e0170f7a19a37d99e310d388e93fbd39d7209d5afcfd677dece14c1691`
- small 序列 `6179f4eb22d4b2f5277a6d5a92c46bd1b7b308827e5cea5d01f76a5bd814f3c3`

## 四批預提交與直接壓力

bulk 使用 upager_bulk，一次讀取四組最多各 512 個候選，每組最多選 256 頁。所有序號與遮罩通過才接受整批。錯誤的末批遮罩回 EINVAL，錯序號同時帶錯遮罩先回 ESTALE，修正後可提交一次。重送已接受的集合回 ESTALE。每次消費仍最多 32 頁，未用完的引用在關閉或到期清理。兩秒為失效期限，實際釋放時間取決於工作佇列排程。取用後零實收改回原生掃描，計入 fallback_calls。

沿用 32 MiB 唯讀映射與 30 MiB 上限。使用者空間從 2048 頁選 1024 頁。第一次三窗實收 975、976、975。第二次三窗為 975、975、976。每窗預選取用數、隔離數、實收數、pgscan、pgsteal、mincore 缺頁一致，剩餘 48 或 49 頁在取樣時仍排隊。其他實收、已記錄備援呼叫、kswapd 掃描、OOM 全為零，讀回正確。這是特定工作集的完整實收覆蓋。無法據此推論一般壓力、存取熱度判斷或長時間補充能力。

首次外層命令因尚缺 bulk 參數解析而失敗。新增對應檢查後重驗原始序列通過，另重跑完整測試。首次序列 SHA-256 為 `14f755833297a425f994419ba532df78e3eab7818721f4515d33489b8219a49d`。

- 映像 SHA-256 `f2bc5483f64471f241b36ba9e8fc4118dc07173635aabf2cb403b0811134e8b1`
- age-anon 序列 `389cb0de95eec75641eacbea84dadf42f0f5d8c0f755b58e9473a7ed50c0c9fc`
- age 序列 `0e3e4114055f6ae31b96815d7292931d86f5852cc91c2f00a227f42b9caca248`
- bulk 序列 `07a1bf27475696e4ef201d0a1f09a54beb712fd2d64b1c83ae29a15228415c5b`
- file 序列 `3e5bf529107d7a53beacc296420a2f98254764207fc13c01a8934c601e296f40`
- follow 序列 `92461bf4244bd312da964ffa45192894aa34756c9349624de77382b9f20cc78e`
- large 序列 `37ab176a86e1e381a238f83fe5e4c89ea2bb57b1a4672756d88910cf18dc1ce6`
- mixed 序列 `c8499156ca9b8eeef8851b8dc5015ded9ab8c893257de3ca2d25a49ad6c311db`
- pressure 序列 `c228e4a74a3358b350f573600c744c490481c71cdfa24392dfb870082cf56e9f`
- small 序列 `648664725cf1d90a32c3079cde4dece6044f7d980b61c88b69359d3804f18830`

## 配置時觸頂

charge 套件先在工作集仍低於上限時設定 memory.max 為 34 MiB，禁止該群組交換，核實設限沒有 pgsteal 增量。子行程寫入額外 4 MiB 匿名映射。三窗 memory.events 的 max 增量為 12、11、11，實收 671、616、617 頁，均由該群組預選的乾淨檔案頁供應。其他實收與 kswapd 掃描為零。新配置與原檔案映射讀回正確。

這裡的壓力由匿名寫入造成，犧牲頁皆為乾淨檔案頁。沒有證明匿名犧牲頁或完整系統的行為。

- 映像 SHA-256 `f2bc5483f64471f241b36ba9e8fc4118dc07173635aabf2cb403b0811134e8b1`
- bulk 序列 `b3591763293b159c2fbfe41f048cca4a78d49d8314fbdc526c8d8f176957bcb5`
- charge 序列 `44c372db1f9f4424d971145ee10a5ef178c36ff0fac6717f8679b7d4deeba35f`
- pressure 序列 `4b2155f6b85a0e23e1f3a8dba86a715a1677a898dd6cb786f7d0f8305b00f3b2`

## kswapd 的獨立預選端點

kswapd-native、kswapd-empty、kswapd-expire、kswapd 每次各啟動全新 guest。upager_background 限定由全域 kswapd 在目標 lruvec 取用，直接回收不讀這個清單。僅在帶測試標記的 guest 內調整水位，父行程用鎖定的匿名映射逐步降低 DMA32 可用頁數。觸發前禁止背景與直接掃描。升高低水位後再配置 64 頁，最多輪詢 100 次，每次要求等待 10 毫秒。在回到高水位後解除填充，資料讀回前核對總量。首兩次因準備條件未達而中止。縮小接近目標時的配置步幅後通過。

| 開機窗 | 預選實收 | 其他實收 | 直接掃描 | 到期丟棄 |
|---|---:|---:|---:|---:|
| 首次觸發 | 1024 | 838 | 0 | 0 |
| 原生 | 0 | 1878 | 0 | 0 |
| 空選 | 0 | 3456 | 0 | 0 |
| 到期 | 0 | 1878 | 0 | 1024 |
| 有效 1 | 1024 | 2420 | 0 | 0 |
| 有效 2 | 1024 | 2420 | 0 | 0 |

首次觸發後補上 kswapd 外層解析再驗原始序列。有效窗的預選清單均耗盡，剩餘頁由原生回收處理。各窗總掃描量不同，不能用未配對總量推論策略優勢。尚無跨所有回收入口的完整追蹤證明。

- 準備中止一 `09306ebc8296417427f4b0fa91098c9a23c06420ed7e4512b98dfcef54bda27b`
- 準備中止二 `aebc03c9891d031db0ce567f096f4f2269579618a79f66bb495422e8dafa0672`
- 首次觸發 `14a73b8cbacfd1a4ed090f716eec78d84826452ca71222cc14b710007227f7e5`

- 映像 SHA-256 `7621c1d966223542ba06c197f0de57aa28b3d9d93093ca07da2a28e4fd02531d`
- kswapd-empty 序列 `b941d31bfaaf78339b1ae4a002270d23b8e78d41c76f644745ea5ca8f1e6bb07`
- kswapd-expire 序列 `d5ec4f3da8cefc584795c61c9204cafd182f2b0cc67d315b64044f3c493f5464`
- kswapd-native 序列 `e94051b1755a76ed3877d357e4a0f193ee9689de1bd84abbb4f6efcab88473f0`
- kswapd 序列 `a6308809f79986f38add96ba49c46caa894913958a97b29ef16ec1d0ec9efcdd`
- kswapd 序列 `c427ce69fa525ef260e0a429e66ef583d2c4b58850ea67d70538b6cc85a46545`

## 逐頁核對與背景窗擴充

預選改用 FIFO，保留候選串列順序。只在使用者提供可讀 fd 且整批 folio 都屬於該檔案映射時，UP_PRE_INDICES 才回傳該窗的檔案頁索引。快照頁面不得重複。測試先記下遮罩選取的索引，後以 mincore 核實被取用的前綴。當 matched、總實收和全部缺頁數相等時，能核對本窗的缺頁集合，不能還原逐頁釋放時刻。

背景端點擴為 16 窗共 8192 頁，最多預選 4096 頁。每次取用仍最多 32 頁。新增相隔 50 毫秒的兩次穩定檢查，要求到達高水位且 pgscan_kswapd 與目標 pgsteal 同時不再增加。觸發前未見掃描，兩次有效窗分別實收 1878、3456，全部符合預選索引，無其他實收、直接掃描及 OOM。原生、空選與過期各自實收 3456、1972、1878 個非預選頁，過期清理 4096 頁。直接壓力 bulk 三窗各核實 975 個預選頁，charge 三窗分別為 564、616、564。另逐窗測試超額、錯序號及短回覆。

首輪擴充後 guest 實收 1878，外層仍以舊容量檢查而失敗，該輪沒有穩定檢查，未併入上列統計。8192 頁快照需要較長的 LRU 鎖持有時間，未量測最壞延遲。此處沒有長期補充或整機政策接管的結論。

- 映像 SHA-256 `bd590e59aaaceedeea51a2bf49ebc05d175d4e27d9c3f7fcd08222f8ba62df4a`
- bulk 序列 `478fb661e58340c802522ae507ae1d6d99fa63299270fa3a2b3f4c19d18c85a4`
- charge 序列 `a603f3f423194415c3a4c25eca3e10ba12e3eea4bd258f525f9980fff09a5ab9`
- kswapd-empty 序列 `4a8fa6b624a51925f3d06aeff2cad6238f0c381f903b1c45f2485a9cd0986e73`
- kswapd-expire 序列 `f3a3b2cafe3874ba68b13080568d2c17e6604cf415f69b5d537d2e5a93aa29cc`
- kswapd-native 序列 `a040583ecec9178e0649c504e4eb99e3891ba648430e0e455ee6227974acad18`
- kswapd 序列 `9ae406d90bfb93854304685c4b126e663c0bb8fbc5070096a873927b628f840a`
- kswapd 序列 `6a92047e03e83de77a3c049a4cd1794f5ad94ef8b35123fee59c57ab0fd8a185`
- pressure 序列 `fa265fb3dce174c4699b1e3bbee77a1330053960f7c2992ae94255343af69d49`

## 預選失效與過期對照

controls 每窗使用單獨 cgroup。加入並行開啟拒絕檢查。首次熱頁試驗以 30 MiB 上限只取用 853 筆就達到上限，仍有 171 筆排隊。改為 26 MiB 後兩次均取用 1024 筆，有一頁隔離但沒有實收，未達最初零隔離假設。重讀與鎖定的保護效果不同，因此另加鎖定組，保留嚴格零隔離檢查。

最終兩次開機均通過以下五種條件。

- 提交過晚時拒絕回覆，清理尚未提交的 2048 個引用。
- 已提交後逾期清理 1024 頁，預選實收零。
- 清單耗盡時預選實收 1024，其他實收 838。
- 重讀已選的 1024 頁後，隔離 1、預選實收 0，所有已選頁仍駐留，其他實收 1642。
- 鎖定已選的 1024 頁後，隔離與預選實收皆為零，其他實收 3023。

失敗序列 SHA-256 為 `00bb08abc58388c7913df78375d8ff1c9e6569de0c91538289fa8c4d83f9f3e8`、`413f55eec40a023bdaa41bc68f96ca42691e1a706880db09c4286c789dc3d13e` 與 `6d35142e147e0ecb107e30fc9bf2b74861a7302a4008171ae12aac71ffe3d9a5`。

- 映像 SHA-256 `bd590e59aaaceedeea51a2bf49ebc05d175d4e27d9c3f7fcd08222f8ba62df4a`
- controls 序列 `266b1ddbbe4a1f4c82b4033d5ebd69a5d503800efafb4a2af6a422a6b8063a63`
- controls 序列 `827586b1d7b870deb969f0a3f035005dd84d944a07693a1475cc67057e63b42d`

### 依映射與序號分段查詢

UP_PRE_INDICES 改為每次最多 64 個索引，要求序號、批次及起始位置，回傳實際長度。鎖內取得短期引用，解鎖後逐頁嘗試鎖定，再核對可讀檔案映射。錯序號與錯映射分別回 ESTALE、EXDEV。此為實驗 ABI 變更，需重建測試程式。候選與回覆配置依窗數調整，未選引用的暫存空間在寫入後釋放。八次開機共 19 例通過，含首窗索引的錯序號與錯映射檢查。背景有效窗 3456 頁全部對應到預選偏移。尚未測量最大鎖延遲。

- 映像 SHA-256 `c7976d1e62600f96c5ae78a088f6d02d57438500a435d1960b79b10e83e6d64c`
- bulk 序列 `c0e2e4c8f695510ea446fc3435f780226440de68c7d066641fadb2702489565e`
- charge 序列 `c49fee457934bcc45efab0f45b50e0d2ad8e6ba4d399e8b05a4c01c0663a2688`
- controls 序列 `ad737e6d0dd760d3d612f1e3e0e2b49ad8744a75c3da0c9c406b9affb1ba8f0b`
- kswapd-empty 序列 `1dce40a41ed37fafae6ebcf5720d6c563b2e0f1f842edc72dbb849dfb8ddbba0`
- kswapd-expire 序列 `66e925ef22fc0d6da09b745ed34e876a69900aeff3111f7b93962fa7754ed0df`
- kswapd-native 序列 `775279a8f0788625879c95f9239954a07c6dc9a7899c9f2fbae7211a9384615d`
- kswapd 序列 `e0d67b5debfe9ac5196f734870d0d546314ec7cf1870b17450153438cfa8fd85`
- pressure 序列 `2b3f2c9857111914d03d733fdef0661777bf32e2aa6cb297b5cce610968a0d93`

## 在受壓群組外選頁

service 套件以三個行程分開負載、政策和壓力控制。只有負載加入目標 cgroup。政策行程以 UP_PRE_BIND 交付 cgroup v2 目錄 fd，取得只用於一次預選的 CLOEXEC 描述符。控制端必須可寫並具備 CAP_SYS_ADMIN。核心確認 memory controller 屬於指定目錄且仍在線，持有該實例的引用，拒絕祖先替代與 root。提交與消費也排除正在離線的實例。目錄 fd 保留在政策行程，同一個目錄連續三次建立新清單，下一輪不能接受上一輪的回覆。

新增唯讀控制端、非 cgroup fd、根群組、並行第二次綁定、64 次空群組綁定與 fd 數量不變的檢查。未驗證切換 memory controller 與移除目標同時發生的所有交錯。

首次第二輪在重新讀回後立即量測檔案計費失敗。加入觀測後看到 33525760 位元組，差 7 頁。memory.stat 的統計刷新有門檻，測試改在建立清單前最多輪詢 60 次、每次 50 毫秒，仍要求完整 33554432 位元組。修訂後初測、兩次重跑及加入綁定檢查後兩次開機，每次三輪均通過。最後兩次各輪實收為 975、688、688 和 976、688、688，逐頁一致。這是同步輪次實驗，每次退役到下一輪之間沒有預選保障。

- 初次失敗 `8c9f6b1d7b52cdd1e9bc145f051db2c395fd666e08478404fce61a2feef5350d`
- 計費觀測 `41b2c8a436f298c73f9346ca5c322b639303391de96dae28f8a4eee19dbe93e7`
- 修訂後初測 `fce3393f513d3fb633d2184c9df13ba9459851984b1ea3fdfe60154f8bcb7b01`

- 映像 SHA-256 `b6410f04f427af0e2559417d562e8f208ee6773d65dd73b4c694435ed9eab7c5`
- age-anon 序列 `73efa8f8ad4ce7913769c76c9b6054ca00aa3db634c774021c578dbff863f0d2`
- age 序列 `723934edfd60c4340d318072746e65a623da6cee93dbed59995ee71ff2e7b20c`
- bulk 序列 `f73135a2c2a3451c79712d55a44f65b40a648352e885f26e344abc55f4fb1485`
- charge 序列 `7145044041168a4fc621090a1c60147ff7fee0cc33d650959f325fdbe33b1f86`
- controls 序列 `495d1343a7cc761dee58ce04116da1300493a61d223b3e9810179d37b90053be`
- file 序列 `d04f126e1a8c8849f936532c96735b833e174b0fb49d546857182d307bae2efb`
- follow 序列 `b24c22159f94295b8e26547f0e1841049a1c88edba46a9ebd89a8b81cf583e2e`
- kswapd-empty 序列 `ff619dbf9142ec716c4673d873c5d1df5e218356f1baa350111bfd9382db88d1`
- kswapd-expire 序列 `791646d155f1f3e6b36902b7cb7dfb88eefc9874f644833a81577e6a18c660aa`
- kswapd-native 序列 `4d1d0bb1a277d6b85d53dea0bf18ebc7f6b45a37dccb5adaa898a0327171cd5b`
- kswapd 序列 `64e5f69c8f502e947010b0394d7618f4c8f29e2bb3babc6578e8d5a7ec21ea43`
- large 序列 `8ab2fe136e7345c33e7313da03898a43c90155eb630e41434d6c0667ecada954`
- mixed 序列 `cc0b6be9cca899c821628eb5ad79b9a6b92a113cb951d3d12a874afce8446957`
- pressure 序列 `54c1bd81ac646f015d1b619f3a9ce7eba7e02f8c274ee75df3717b36a734e752`
- service 序列 `3b3eea672a8ae5cb1074f5af3a734e6530175c62481cc8577a046371163f513e`
- service 序列 `81f3ff48507a991dbf605f8fd24f54eb8568344f7721cb77ef539c3a566254c4`
- small 序列 `22c597952a9d06c96469d9e6ebfa10d41f63736a62c5e206b7b4c8867636e162`

### P9 常駐使用者空間策略與退役

在隔離 guest 執行 `run-batch-guest.sh policyd` 或 `policyd-random`。控制端啟動 `upager-policyd --cgroup /sys/fs/cgroup/pagerlab --policy cold` 或 `random`，只讀取逐行輸出，最後送 SIGTERM。daemon 不繼承負載同步管線，不改 memory.max。控制端等無壓力刷新，三次從完整 32 MiB 降到 30 MiB，逐輪查 mincore 並讀回全部內容。這裡核對缺頁總數，逐頁身分另由 service 案例核對。

每 25 ms 查詢，清單耗盡即輪替，餘量低於 384 且消費靜止至少 50 ms 或滿 1.4 秒亦輪替。空候選退避 100 ms。UP_PRE_RETIRE 在鎖內禁止新消費，凍結未用與過期數，等 taken 等於 direct 加 kswapd 才回傳。使用者端重試最多 5,000 次，每次間隔約 1 ms。失敗退出時 error 非零，總數只含完成對帳的世代。service 另驗未提交退役被拒、輸出位址錯誤後跨 2 秒到期再讀仍得到相同快照。

冷頁優先三輪 976、687、687 頁，隨機三輪 975、687、686 頁。各六個世代，三個無消費，總數分別為 2,350 與 2,348，逐輪實收等於缺頁數，合計等於 pgscan、pgsteal，背景掃描為零。控制端等刷新才施壓，未涵蓋關閉與再綁定間的空窗。票內 fallback 只記部分備援呼叫。無法據此推論連續壓力覆蓋率或比較效能。

以 runner 複製出的 include 目錄作為 -I，C11 編譯 test-policyd.c，ASan 與 UBSan 下七組模擬系統呼叫通過。包括中斷後多次 EAGAIN、重試耗盡、目標消失、停止、過期、空候選與統計讀取錯誤。這些時序由測試注入。test-policyd-log.py 對兩份序列各拒絕 112 次變造。

- 映像 SHA-256 `c46853a65cf4169e2943b864259ec560398bd5403384e01a6a1e73ae3631d960`
- age-anon 序列 `bf41077951ce73757195eb74f0ffc78bb57109ac12d9cdaba595d21738a8fdb3`
- age 序列 `588b8525c3909697e31a3d6ea2a0384ec0e41a2fdef957173c91d2013be05309`
- bulk 序列 `4b836fa43f9eecde86f21b98b2d6e9a8710e75124f60c09b1c6f7d566c4dfec2`
- charge 序列 `6d48a99cc84d944b6088822eaf8ea76a7c130261667ff74c7780235f11a2e1f3`
- controls 序列 `1fe3844a72a344feef4f6516da08ea17df632d7a2cad116a0b753ebc7c82cb20`
- file 序列 `9cae89e189db3a148cfe02e3636f6b7985b9ac0da0d785ecf013b92b43fc77b3`
- follow 序列 `d57d86947e847bcbbaf89e6c8c57a1fafbbb7b685df0e74743ada9635d5fd260`
- kswapd-empty 序列 `51aa79d8c6e7671779149b0c5971d9bf5b4b4d858df3b0c0a3bd34e67af9a763`
- kswapd-expire 序列 `751acc2903af0530f2ba8395f185b82876ee85106f41c09a337a6001bb467fc9`
- kswapd-native 序列 `38eed5c21f9b772946cdf0c1acd3a5f25aaa4c930ffb2d7219019d648fea2fde`
- kswapd 序列 `95de2c1dcae491aea196a37b3473b35a8d09d4064205e564fa23b66503a27497`
- large 序列 `7847273eacaa588462b4f6c82b66593a985cfa583e54547fdd0c45a587cc24c7`
- mixed 序列 `b7116ee8287780d78d90e8d44056c726e2c91e74a5a0c162c6d02f4982a2e00f`
- policyd-random 序列 `4b311a8066862effbf2b3c2f56699f3cff532b218503cef7c35a4ce766d07b8b`
- policyd 序列 `9b7f54b3d53eb696faab81087bef6a181f58f4a4b3b70cae2dc206b54fae72e8`
- pressure 序列 `377f8f14e5694f55d940c927adbc5b744105dc82c08f584456457ed13361fc6a`
- service 序列 `71f1dde0b5a63530156de88652dcab4bc28a03a11f08d80d7e6d5afc3dc9862c`
- service 序列 `876e6d39926bac1d4ee7b4a7fa75b0de9f07811dcce77db0ce5001bd4e34a741`
- small 序列 `763289e1be06a7271e328cb5b8a5899dcdfd1aa383bd72489532d963f829bb7e`

### P9 雙槽與原生回收對照

UP_PRE_NEXT 從外部已提交的選頁 fd 建立同一 cgroup 的下一份清單。兩份票含在途引用為上限。掃描前將前票所有已選頁位址雜湊至 8 KiB 位圖，只比較位址，不解參照舊頁。碰撞會額外排除候選，第二次掃描上限 5,120 項。準備清單的互斥鎖不進入回收路徑，取得候選仍在 LRU 鎖內，尚未測量關中斷時間。消費耗盡或到期可切至已提交的下一票。關閉或退役亦可交接，未提交的票仍不可消費。

同一核心 27 次開機、61 案。handoff 三次均先以兩批 1,024 與 838 頁完成單次降限。確認後票全部候選與前票已選頁偏移互斥，實收符合各自 FIFO 前綴。另驗拒絕提前建票與第三票、取消備票、前票先關閉或到期。三輪總量為 3,236、3,814、3,236 頁，各與直接掃描、實收及缺頁數吻合。

stream 使用 random 策略加 --prefetch，等前兩批提交，三輪由 32 MiB 降到 28 MiB。各輪間仍重新讀回、冷卻及等計費，後兩輪不等 daemon 回覆。stream-stall 在兩批提交後以 SIGSTOP 暫停 daemon，結束才送 SIGTERM 與 SIGCONT。兩組各三次開機，每次正常組預選實收 4,501／4,501 頁，暫停組 2,048／4,532 頁，差額 2,484 頁由核心實收。fallback 每次 84 次，無法細分備援原因。此處為總量核對，逐頁對照見 handoff。結果只適用此負載和計時，未量測長時間連續壓力。

- 映像 SHA-256 `eca8cdb8c3caa4bd8a48cb5330c648bf22da499543495c1a82ebfc2128c832ca`
- age-anon 序列 `88ab23edb5e21de6ff2f726a0fc1cf2007526dae9486bdec9e2b0197fa70d604`
- age 序列 `757d936fc3963e2cad23e26dde31b4d7cee35f5816e66b4a8090a9ec41137458`
- bulk 序列 `4f8215d1ee1b3f6d2864a8da60ef1eefc24076f17c965d71ce2d1086bffc33b6`
- charge 序列 `13ddad63f14ad49806c3f69e0f6ec6d33c47733d943ff2b404113d8ffd488b94`
- controls 序列 `66513715951724ba41a1c8c93f89864a76b39c6e9ac87078175008c0f72ae5f5`
- file 序列 `ac8b5ba09acdf424477f4c25e2d62ef6ff7d3c75026fc3ca701c7c47c573a073`
- follow 序列 `c769e8b76f7881ba83662f380ceb493f177201c238cff685a7a1e012cb569bae`
- handoff 序列 `8e22fa9977f42a78255d02605cf36dcf9cbece8fde7fc0d5208a4f087860c612`
- handoff 序列 `82ee32072b7157f7410126a92f9b1aeb32367f908841d8d13ddfb1b0e91bdf75`
- handoff 序列 `e3fb17ef7af8a856f1de6afef7f969f88448c7ca1d403731679313f1811bfbca`
- kswapd-empty 序列 `24bde01a37e3b431deca38b2269812444787b66f3aabee7ecd20cfdf47f0040c`
- kswapd-expire 序列 `ced387003352feaa4954138980293e90c3171cd2029ffa26401567507ef1fe43`
- kswapd-native 序列 `1a30abe396a52843989ee1241e948d72d45a0f57aa2c8aed9da6b16443413672`
- kswapd 序列 `dcfd8c1f13b8800cd6ec26212daa710c572cc86d38efb1c4975694366f3ae520`
- large 序列 `5806d9a0914504d3a8eba0d80f7a9106ff17ab677c4d4fb2aac0b3629d8cf94e`
- mixed 序列 `a2ccffbe3976cdcc7dc4c4faaa7f3f8a3c22349e380bd170ba99b5e4b6983cc5`
- policyd-random 序列 `fa3ee6036bcf94172d94dcdbbf7e93b6a61500da387d61bedcd8475e04475a0f`
- policyd 序列 `1eeac08e0f5f4fa2242633ebde57039bd881dd8eee1f060fdf401ffb6d83ff9b`
- pressure 序列 `69d44b569fc341d6026e1d279e9c0a7d363110a8c9c1557d1853df7539390fed`
- service 序列 `9140708b6d5012c8ce209272f0de110bfa6b1eddbf4334e6c285442d1dc1ba6a`
- small 序列 `bc0f28b24642fc7dc491e64cb3807d00e8361e6da69efa767d2e853cef37f3f6`
- stream-stall 序列 `40cdddd5e5391b45773607a7a513c0a4ebee646fcf75cf69205e10e6ecf87298`
- stream-stall 序列 `8d46bc4a55011ad31b7babdc65a7e583bc88f9dc643e92d5f642eb7e7eee6825`
- stream-stall 序列 `4da3976a33a0dfa57e87af742db1de55806029753e778524e04409913e64414b`
- stream 序列 `6422f0ce72bb690620db05623f7e3fdc809d49f8cdde916efdf3d12d65c0df36`
- stream 序列 `2ad5c9a40a838a5dbee9e3a296e869cc6cbf1519c945716fb51973297998180b`
- stream 序列 `6c02fea61840903f235b9045be3975353e24968a4e7cf38940cbfe6e0d4dc8d2`

### P9 預取計時與嚴格分窗

雙槽監看納入建票時間，遇 EBUSY 最多短重試五次。正常 stream 額外要求直接掃描等於 taken、完全由預選實收、無到期與備援。暫停組要求確認已停在第二批、只有第二批記錄備援。兩組均排除匿名實收、swap 寫出和 active 掃描。掃描差額只在各次 taken 都成功隔離的這組負載解讀。

八窗中七窗通過。三次 stream 各收 4,501 頁，原生掃描及實收均零。兩次通過的 stream-stall 各有 2,484 頁原生掃描與實收。第三次暫停窗雖實收數字一致，pgrefill=1 表示有 active 掃描，嚴格分窗拒絕，保留失敗序列 SHA-256 `776de1d97d2fa18a59252340df3a3f5c3d30a74d7c448b915939b47b87c6948c`。另兩次單槽回歸通過。八組模擬通過 ASan／UBSan，三次正常及兩次合格暫停紀錄各拒絕 119、66 項變造。以下列出合格窗。

- 映像 SHA-256 `eca8cdb8c3caa4bd8a48cb5330c648bf22da499543495c1a82ebfc2128c832ca`
- policyd-random 序列 `5e18e17eb1b3ac3593bf27fb9eb8f305f3be72edfb315f7e2d8164e866cb9238`
- policyd 序列 `2af79ae99fcad307a049eb6b85a71e95d6eaf35a1dfb8f8d8c22b1120029a06e`
- stream-stall 序列 `586734764f61eb4071c2eb2643d02c67c18afc4ccb39d12e5a97fbd7178705e6`
- stream-stall 序列 `ba6d94d8762a5671b3e3dd8c50c2d7bfc2cf5f6a41ba59bd035d45c9f39b6c9f`
- stream 序列 `d795a63b35de24e1730974e5b08b3676e235ca6699e3faa5b8c4cae2910b70f0`
- stream 序列 `af00f918849673a21ae00644aef81d305cb38e4e8b2a6b54b102fc0b9a179c87`
- stream 序列 `c9e5df34498a1bf85d7ea8655df567921e515ba2c3a180b4fc7ee1b2b36926e2`

### P9 匿名頁的換出和回收

新命令 --anon 以 UP_PRE_BIND_ANON 指定 inactive anon。只在可換出、可解除映射、可寫出且容許 IO 的目標直接壓力消費，保留 swap 額度檢查。額度耗盡時也不預選既有 swap cache。無權查詢匿名票的檔案偏移。成功送出 pageout 時同一批不立刻補掃，仍只把實收加入 reclaimed。UP_PRE_PAGEOUT 於退役後分列提交量，無法證明寫入成功。

三種套件各三次開機，32 MiB 私有非零基頁，guest 關閉 zswap。先驗 memory.swap.max=0 拒綁。swap-native 的原生實收分別為 1,075、1,089、1,029 頁。swap-policy 將 memory.max 調至 30 MiB，三次 cold 策略均送出 2,048 頁，預選直接實收零，原生實收 576 頁，餘 1,472 頁在 swap cache。

swap-drain 先執行同樣的第一階段，結束該 daemon，再由新 daemon 只選未映射且乾淨的 swap cache，降至 28 MiB。三次第二階段均由預選實收 643 頁，沒有新增換出，快取降至 829 頁。兩階段合計實收 1,219 頁，交換 PTE 2,048 個。控制端明確分兩階段，尚未證明單次降限可完成兩趟自主選頁。

每階段退役後三次取樣 vda 在途為零，間隔 10 ms。末端驗 present + swapped = 8,192、swapped = direct + cached = swap.current / 4096、direct ≤ pswpout ≤ swapped，排除匿名以外實收、背景掃描、換入、零頁與 lazyfree，再逐位元組讀回。取樣不能證明所有時刻都靜止。另驗八組 daemon 模擬，九份匿名紀錄共拒絕 703 個變造案例。以下包括同映像的既有套件回歸。

- 映像 SHA-256 `3a76ba0a6b9791c8838116354a24c9f9f80cb6fd8162635d2d238c7ea92f7259`
- swap-drain 序列 `9db2bb4c941fd39f4fc75adb6154b2c7c7c48f798072bb69315e1e98a1b8ec62`
- swap-drain 序列 `238aa26e7ff714a118f6103c8802c926ff03f6e1c1fc48b1bbf80d082250b441`
- swap-drain 序列 `c4ec6d0716e38a67fa08057e9e02d9cd856ef41f74bf6590a099a6a7eb7c9a9c`
- swap-native 序列 `200a79451088cfb999573417dc897872540906124ab192747a057452b8746de6`
- swap-native 序列 `16f26d366875b1f29e851a7e6a0d1181169e3fc8cacfdf37a1a1c23232237d94`
- swap-native 序列 `4adbc04ca38665c4ef6c65de0d34ef019776a7b5daa45fcc7f2c00e8a1f85dc6`
- swap-policy 序列 `ef9d20dc520214b9da086f92e3b2ff8da43df8b7ecb7348eeedc848bfaf100d2`
- swap-policy 序列 `9feb1a84379a1535c493d0c83d69af93516f341c3d30cc1a6564501874eea4eb`
- swap-policy 序列 `85e4b76e555269a029303abd7b457d9a4e7e1ca96b144b642b5cef037c82f240`
- age-anon 序列 `83cec374a7c81d9e12adf3d497c692fbd4079be4419833bb175a8f2bfefa4ea5`
- bulk 序列 `008f621296a9ecf7b866e6f9d3904fc9ec05934e2cb59cdc399ff7902e2fd898`
- handoff 序列 `126ecd2f751d492d941409f52b3ceee2bdadfa4949ef5f30a563f1f5f0b77bc9`
- kswapd 序列 `3c36bf18da5400d051e255bc90021040dda6f458480a191e8369dce0237f9f95`
- mixed 序列 `5423ef5ef72617f2c0167a7f6983641bcf14e7c1f9effada7b496a2f4d43b52d`
- pressure 序列 `1a088f5e24c9d09154e6b554ef337f0f5ff4185eb32c1e974b4b57c1243e81a6`
- service 序列 `aad7e219dc92a4ec4199c362ebc192cfda57727c14fb54361d2ab30f98afbea5`
- small 序列 `9d4141e93a494de8ec74d1e03abc8a1c97eac7d84592b458368dacf58d013da7`
- stream 序列 `b657b6914d8de2eb877c1f62db8a23f4b00a38100328f18dad154008b589e93e`

### P9 同一次降限的匿名再選

swap-recycle 在單次 30 MiB 降限內使用 --policy recycle --anon --prefetch。每批 1,024 頁的匿名清單餘量低於或等於 256 時提供 POLLPRI，另在耗盡、退役或過期時通知。壓力端不等待策略回覆。遮罩壓縮移到鎖外，最後用鎖內狀態重驗確認引用仍有效。daemon 看到 pageout 實績後才改選乾淨未映射 swap cache，無票且無候選時可重回冷選。後續批次必須全選這類候選、零新增寫出，並且實際消費大於零才認定同窗再選有進展。events 只能證明 poll 觀察到就緒。候選類別取自快照，未逐頁追蹤 swap slot。

探索版僅耗盡通知，五次中三次全部實收來自預選，一次另有 32 頁原生實收，一次未趕上再選，後者序列 `1ae3ceed31a28cb6acefccf1c190f0b5686f13ac07d87dcff553df568190c001`。提前通知後六次試驗均有預選實收 512 頁，另有 64 頁原生實收及 2 次備援呼叫。第一趟換出 1,591 至 1,687 頁。這些結果只通過再選進展檢查，未達全數預選。含回歸 13 次開機、17 案。

- 映像 SHA-256 `fdb78a548b1214f1f047aaa56ccbe244880df3f0ce5701897a116368136a4e42`
- controls 序列 `00a866d066ac01b0dd6f330624dc41af9087558208a3f863ca79d75909cc6dc7`
- handoff 序列 `6c04ef83a7fa5d91c72835ce9573fb869b541ba81f2cd9a38748d4634d97949f`
- service 序列 `729904a4666e30645bb02ad996f7f95b092716d29183e3d62f9d9cfbfa762aba`
- stream 序列 `58789ac7bda590a98fbff7cc3b91e6735c9cb19104dfe9b8d6d0405aa81078a4`
- swap-drain 序列 `6047f5b445ada75b5f3d4ffac1dba8605d6dc1f6e07b318d956d9b1d3a576af5`
- swap-native 序列 `06a32cc07c1a48ed9646119dc3cfefada65f3120facfa390fb5573352031b74a`
- swap-policy 序列 `9f5d3bd87f59788d1b23809658c1976edac1bf51f76813b5041aa7c8643d7f18`
- swap-recycle 序列 `273f460eb785cf8885e7c303ef077915923986bb43c5507d1a608801b9f6bc47`
- swap-recycle 序列 `b1057801382a5e11ddc554064f043b4d0221f459196a11b2105ddfd9ff2a73c1`
- swap-recycle 序列 `6273e191e1f1f765b16b8d4d8ddccdf66b8abfb22e6728acef6405e85a076019`
- swap-recycle 序列 `4b3db932790b9472299083ad55123d2b831c2f2d08f28099acc7bd47584997bb`
- swap-recycle 序列 `563284a1481756511b9f9017f23724ce1541de95e06b94213e7068f661b229ea`
- swap-recycle 序列 `66ee18fdd4ffaf4b7f0be95f18898978c64ce3371d2d951383729a0600966246`

### P9 退役完成通知

recycle 遇退役 EAGAIN 時以 POLLPRI 等最後一批完成，退役後只以在途歸零判斷就緒，最多等約五秒。顯式註記觀察到的就緒、退役等待及建票重試次數。核心回收不等待 daemon。

八次 swap-recycle 各觀察到 3 次刷新就緒、2 次退役等待、0 次建票忙碌重試。每次實收 576–585 頁，全部符合預選回收量。七次原生掃描差額為零，一次額外掃描 32 頁但沒有原生實收，當次總掃描 2,240 頁、預選消費 2,208 頁、實收 585 頁。票內 fallback=0 仍無法排除原生掃描。僅證明此 guest 單窗匿名負載，未證明其他時序或整機覆蓋。

八份記錄各拒絕 160 項變造。另三次不同匿名模式通過，daemon 十個模擬案例通過 ASan／UBSan，涵蓋等待就緒及掛斷。

- 映像 SHA-256 `8be2b9856aca546df3aa260a5067e292ee9773ff96a4c4510725a450ba4fd49c`
- swap-drain 序列 `525063f07f7843c125559441d91cb1eae6e282ba3cfc77319240c42243f7b600`
- swap-native 序列 `1b6b06f167df6ceafba683a0e7917beef2349fd6c103aa9236495e2f5c00fe77`
- swap-policy 序列 `f27c93de04d6249541aa2c5c7b319c702575995278b73d878e79230b1bea3a57`
- swap-recycle 序列 `b612707c2575b70c1adc55c9f20c6074bb9ae8dcdd43c824405f7a68b16d364f`
- swap-recycle 序列 `ddc631a19ab119a4a7ebdf9ecec6125e455cc95d6a8244d1d7e414a5145adac9`
- swap-recycle 序列 `084a59e6268cb8de83226351c9b5a098ac582359371483b79253ed53397653b7`
- swap-recycle 序列 `9847b072bf0ec3e0d2e29605de5d13c166aefe832594406dfcba17deb1c58a69`
- swap-recycle 序列 `e26d16f155c7fb01d5aa869fab37592cdeff3f65beae3d1a0c8a81d8311efec2`
- swap-recycle 序列 `2a4e65c7b7a7f8930913e97e5aa0f1ca3ec1b550687a6529113e3f12ff16cae5`
- swap-recycle 序列 `fa53ca550cd7716f92950ef25c6dd14e30c729baa63e7d97b1f54d14eeb6b62e`
- swap-recycle 序列 `ccb26d65ae1aa2e63f13946ebe4243ce1447afe5571891da8abe5f2c0b45c20e`

### P9 直接壓力下的 active 檔案頁提名

UP_PRE_BIND_AGE_FILE 使用 16 窗，每窗最多 512 頁、選 256 頁。只有原生 may_deactivate 允許時才消費，保留 folio_referenced、VM_EXEC 旋轉及原生計數。UP_PRE_AGED 分開記錄降級量，回收量不含降級。--age-file 是獨立 daemon 入口。

首輪僅 4 窗，起點有 39 個 inactive 頁，414 頁缺頁中僅 386 個符合已取名單，拒絕歸因。序列 SHA-256 `5bfc0b72546a649e1d67011f7c3faa229f2a9e25cc6fd6eb0ad15191019a4723`。後續將負載固定在 guest CPU 1，使用另一個事前配置的暫存頁排空待活化批次。起點需 32 MiB 全為 active_file、inactive_file 為零、8,192 頁駐留。

降至 31.5 MiB，原生及空選均實收 267 頁，其中奇數偏移 133 頁。隨機提名時 267 頁皆在已消費前綴，奇數 139 頁。只提名偶數時奇數缺頁為零，只提名奇數時 267 頁全部奇數。兩次獨立 daemon 均選 4,096、取 1,536、降級 1,536，與 pgrefill 及 pgdeactivate 相等。daemon 窗用 DEACTIVATE 及 RETIRED 查帳，AGED 的前六欄只記控制端自己持有的票，該窗全零。偏移核對由直接提交遮罩的控制端完成。此處最終 inactive 取頁順序仍由核心決定。

另有一個既有 stream 窗出現 pgrefill=1，實收雖吻合仍拒絕分窗。失敗序列 `97373e48f3db170dc608bed7d54b4fb9340e24d48797f8a55e951f73eee8d8d8`。以下只列通過檢查的序列。

- 映像 SHA-256 `7eb5e98f3b00d4ed4789c6f65ab9aeb713fc136c9d99f70083c2a7d2ea7c5d61`
- age-anon 序列 `654fa6603abb5c35904d1b2794e255a22343ee9eac424d2e66841c5a5620a532`
- age 序列 `1c1a49f4558e8f4f38aa61405aac0d26031f91811e8ba0e09b8c17c97d3336cf`
- bulk 序列 `70e8ac8aca1d34b8f554e674df60306d59233410778265887db54e6fd0cbd607`
- charge 序列 `fbcedd1a3166a325d8925b4b382674d5a5aadb628690e39e7dce979f75e98f4a`
- controls 序列 `8a4878aea50cc1a652a99cdc6b2a4f868d8a03e0633977dd79b88a9ab539169d`
- follow 序列 `9d87938e2dbc251545a76d8511568f82998397091d01d7f8ce6e1934337c4991`
- handoff 序列 `5b967c1e1a7dbe54223e5b1f58cb8876da989851aa12c34333ccc7524bc9b797`
- hot-daemon 序列 `00998103a47ef9f6ea5339658106c5bae583d58dfeb350ff4489e2a913efb747`
- hot-daemon 序列 `77f16106db7dd22af3e90f174269f42b64c4c33f43dcf32daa2619d369f5ab69`
- hot-empty 序列 `cac468c519d4fe2bf251286f0141cc41b505f7d3d45e541ef5fbd7d84744a1d7`
- hot-even 序列 `090ffeb2d49693e669411b901b1fd09793809d8e7b6fe2e6fd25d5c627633c9a`
- hot-native 序列 `6c599d788f9e91e1d5e8ad888241f3efd64acf004428b588c87996fcea6446ce`
- hot-odd 序列 `ace774e6de8f21784f89e915295b67f914e47e5d3954fbeaf5cb2ec9f2a3e98e`
- hot-policy 序列 `f9e2d7eccd68671cdd86af0e387d4281d89e6cdae2044b93a5e55bcf7d91d014`
- kswapd 序列 `97e5389d6071619540b8932a698029992759851d76970cc27dc89cd02f20bffe`
- mixed 序列 `fba99338b71c318efa0abd45ea1ea3bb94f83220313424d68dcadb768195a850`
- pressure 序列 `8193cb330889d1f4144d2f34cb16e7bda22c5e217377fc9a1657cb2a0f980a9e`
- service 序列 `1c162863349372637fa5ed25a90962581b6573bfbea84609ff5fcad0965e8a47`
- small 序列 `126df377bbb9fde185199478c18e32805080d2c301b3e53d7347fc4863b7301b`
- swap-drain 序列 `2f9e953453088885b7d78c237cd777a019e61b7696e3e726afcac8205b1df06d`
- swap-native 序列 `bfe57ff9f882ac4e16f43f8dec22d25c3358c087e26a71569500083edc46e4a9`
- swap-policy 序列 `b883b027e280c5dc147ca76b6e2f7b0c9c7192f29f7d0478a23285b88b5e3a55`
- swap-recycle 序列 `fb65e8aa9dfa155250e4483eddd4b9c9da8b388c50bf55f083ee21f5a640f594`

### P9 同窗檔案頁降級與回收

在傳統 LRU、單節點 guest 內將 memory.max 從 32 MiB 降到 31.5 MiB。
UP_PRE_BIND_CHAIN 讓 daemon 在壓力前交兩份遮罩，第二份限於第一份的子集。
核心只轉交整批成功隔離及降級的候選，依序重用第一份已取出的槽位。
兩階段共用到期判定，不能另排 UP_PRE_NEXT。短寫、序號過期、越界子集、
過早讀統計與要求下一票都須失敗。

8192 頁中先選 4096，降級 1536。全選及交錯半選分別轉交 1536、768 頁，
兩窗均回收 267 頁。mincore 查到的缺頁逐一吻合第二份清單前 267 個位置。
半選另有 1280 個授權未轉交，尚餘 501 頁。空選由原生路徑收回 267 頁。
獨立 daemon 使用 --policy random --age-file --follow-half，兩階段共取
1803 頁，實收 267 頁。位置核對來自另跑的 fixture。

延時退役時兩份清單分別過期 2560、1269 頁。先令退役複製回傳 EFAULT，
跨過期限重讀仍為未用 2560、1269 頁，過期均零。十份 active 序列的
366 個變異均被拒絕。此輪共 27 次開機、51 個案例。結果限於預先授權、
乾淨檔案頁及此壓力窗，未涵蓋一般負載或正式 B。

- 映像 SHA-256 `eebe04df590fc220135050cbd9f04c75f92eb40cf4bd38846631da4af381dc51`
- age-anon 序列 `afbb11aeb0e16c294544537ccd40db037f1da150d08ed7d42a01883aeb017b7d`
- age 序列 `796a5619a0f59ef7877d1bd835d068b83ef1b1a178368636e10cd052b429ce26`
- bulk 序列 `b7b2a4aa14cd714313bd44770b6be019aa746297f2776d30f7ffe178ff3f9263`
- charge 序列 `a5b7c42665e53bc400638bb44eccbb2d13cb475095a3e319ffaabfded18e49f7`
- controls 序列 `c97450dd0db31997e8fc016d730ccf5d8496bcd951443298ef9df65f7feff8b6`
- follow 序列 `d4ab61f1de86b6d1d3185ef89aee2bf5d5e1f3c923a6ee1b87e58b8d4d2f875e`
- handoff 序列 `357d7ceee9c31ec00963f02698fdc9bb51fc592dcb6760bafbf277f2c8b554a8`
- hot-chain 序列 `5a4258e9a088986d0a0c424f16768e88512952e03591eb611be4b3af40c9d970`
- hot-empty 序列 `bec53999eeb784d8626167db9fcd10215fc6a92a8da51c422b82c95988c9799b`
- hot-even 序列 `3e4e92e2b84f91ee20800aa72eab1a331d362724848be3272d25e131e1625273`
- hot-expire 序列 `f24c0dfb242688ba70dc65b22ea5b7ddd7f568ce83f12a47684ab0ff96932bfe`
- hot-fault 序列 `9d2f10aa3662e13b205be27e0924df4f97c311142a2d10404dd770b89d8d477f`
- hot-half 序列 `7e73392b699a2ee4fb8e283d0251dac936ed4e2672da0f9b7cd5b863f3ee0e2e`
- hot-native 序列 `157906c138ea700323d2b21e8d2bb0cfc147f2d2f465566721b7969d9c0c3985`
- hot-odd 序列 `4c10891977d129c63d77825ac93551c35d49fdbefc7e0edc5e3966ba989f7879`
- hot-paired 序列 `58b1956b6492b9d52595e3949ae7bdfc01f28ac666c69c77960f8ef55785804e`
- hot-zero 序列 `915cfbf6a7501b4455bed89fb5e14059c5350bc01f43850c2a8accdc3612afaa`
- kswapd 序列 `f2a5616fdedbf3075eb863a6eff2f66d7468dde9e5e33ea39dd5ac5129fa2032`
- mixed 序列 `8c4b342aa3760922d790e89020ab9136fff5e9089a6449ef70d3228931d47c8f`
- pressure 序列 `2c88dc1667c74dc4ae84965636b3b924820aa247bfe34875011e1ae766a5a89a`
- service 序列 `5e65d90c8a4dd42a632da7665717790ac5f72b8d89402a370a97b3d754581089`
- small 序列 `63572292e9fd5b7ab2905d36ed23956ad3890efdb63ba8b6ef0078af54365800`
- stream 序列 `27fcffef16f19c466294d44cf418a51c079822f584071fb7a12ccc381bdf5ab6`
- swap-drain 序列 `413a7acd8732756a6638b88f00de06112b97d88e09bc81e74568dc4d7a617ce2`
- swap-native 序列 `524791fb3122daf0a0e9f4efe386e3081d35382a1f518290c3bb7125c28276c2`
- swap-policy 序列 `bb7b17b913bdf93056c8c0a27f9ff9a233a9580a01c1ecb3517f6d7a6d0a146d`
- swap-recycle 序列 `470ee708e6e70090c8ec3d10f010678a8dda91dc96829cf2e289fea4c247b0c7`

### P9 活躍匿名頁的兩階段清單

新增 UP_PRE_BIND_CHAIN_ANON。daemon 用 --policy random --age-anon --follow-all
預選降級頁及其可換出子集。直接回收的 active 掃描及尾端平衡都保留既有
資格檢查，第二階段只接受同一 memcg 的 inactive anon，要求仍有 swap 額度
及換出、解除映射和 I/O 權限。清單不讓回收端等待 userspace。

先記兩個失敗窗。初版原生對照額外出現 8 頁 inactive anon，交換總帳不符。
將 mincore 堆疊預先觸頁後要求起始 active 正好 32 MiB、inactive 為零。
另一次 daemon 在第一份清單用完就退役，送出 3857 頁，剩餘 239 頁。
修正後監控兩份清單的 POLLPRI，仍允許停止、期限和異常退役。
最後一批可能尚在執行，必須等 RETIRE 成功再核對兩份統計。

- 初版原生序列 `47b653b0805efc3165458a8bf4e22f150a54b2f5867afa79aeeb5b5037919013`
- 提早退役序列 `19343157b2b49cfb48a9f1455cc94f08852916cde8e3d57cbcd223bb66dcd4b8`

同一次降至 30 MiB，八個策略窗各降級、轉交及送出 4096 頁，
pgrefill 和 pgdeactivate 各為 4130，另有 34 頁原生降級。
直接掃描 4640 頁，實收 544 頁全來自原生路徑，3552 頁留在 swap cache。
四個原生對照窗送出 858–1146 頁，實收 693–798 頁。
此策略換出較多，未證明效能改善。送出、交換 PTE、實收及讀回各自核對。
兩段皆取用的頁在 STOP taken 計兩次。fallback 是路徑計次，不能換算實收。
單票完整送出為本測試觀察目標，連續運作時仍可能有多代，未建立逐頁身分。

同映像 31 次開機、52 個案例通過。12 份匿名序列的 836 次變異均被拒絕，daemon 的 12 組模擬呼叫通過 ASan 和 UBSan。

- 映像 SHA-256 `ecc2b29ec8f8283fe37d2ecfabc4d80fb95a940cb794f66f6800bc6274ce7e76`
- age-anon 序列 `7bae81c8b2764de38e001e9bfec639af009a105d8e5eadd55add032ee95b5b9b`
- bulk 序列 `f4d877029ea43dd800b2304465c183b1ead93b18b9e878cd7f01d16ab0c31bac`
- charge 序列 `82120e7aa19877ebb6ed15202a80062c37da24b1bf01955acc0d376a9efdbf6d`
- controls 序列 `9862a980b8b9aa363a517112fc00c6b490d1e936fd302a282a76bce065513caf`
- handoff 序列 `3ac1d7bb0108698347f877cbdb60b5343326f7ce89474b75a4929d2a2d4d1292`
- hot-expire 序列 `de146098b92fa9f1e479f04f70645cfd55cd3394deacf83a1d4f878ca33f4436`
- hot-fault 序列 `eefe2bec2cce331a81cbb27a0835ef8a448eecc3af6226df55520042d4ad52cb`
- hot-half 序列 `89c3f3a104504c58088426184f2b11aed5728d2891ecb99bf91893ef8a645f09`
- hot-paired 序列 `97ad126fe5af3711ade92f45a0ec5268a6a1d7b9c92e66759589f1e2d1a4e6d7`
- kswapd 序列 `29eb785411aed0706f41e83cc3e15dba98316cf9abc7073fa0832a7db6073438`
- mixed 序列 `8c271e964d54e6210a58f29c0b1632efe255f382535684fd7b44e1928a6feb6f`
- pressure 序列 `d726fb9633203a684ccdb8de06b8c460717bf5ad4d7d17902f882cc3f749ab2d`
- service 序列 `f8ab2cba1abc5c2989f48dee6681e9a9c016818c34808518a42f9432b593802f`
- small 序列 `e6c15d1b20a2c5afcd6ad8131ff03f8aa92d0adf7dc2b11e5da292d87a680c2e`
- stream 序列 `8ccc94d59cb4eda66865e32445a760910b614879d001b456548a7677def099d1`
- swap-drain 序列 `2babafea57f512c00ae7e0d493ff1e65a217e6f3b849143c6aed07fc35f685b0`
- swap-hot 序列 `bd686ebafaadc2c4a3c729bfbfdec3c209abe60afd007bb75c8a9c3bcdb13a7a`
- swap-hot 序列 `c8bb19cca54b3b3e88e694d2e2480ef4eb551e9d60c50ec72273fd3ba321c76d`
- swap-hot 序列 `e827d65b0ef7726a1427193446b38a7b14dd37f3a773087a2994154905158d15`
- swap-hot 序列 `fc8aea9c4ce90050d331c3f3223ecbeffa58b320bab0ee4f6a0f619012b23845`
- swap-hot 序列 `53dcf5ebb07cf76f1eeb3c1b853f05acf07c6002cefc540abbe71e7a5152f3d0`
- swap-hot 序列 `0a2d6dea91cb82bd7760ca45c92f5c812b907e191a1dca6951dc805d76dd73dc`
- swap-hot 序列 `333976d8c0345bb4f17faafe4f1fe1c4f7f6aa48300a883221a25ba57580f772`
- swap-hot 序列 `5f0af7900c1fdfba709e686b0973fc42ef6d9e642ce40249db53d444d053c285`
- swap-native 序列 `122cea231bc4dd8dcc50bae46594dbed868cb0ebac2054f7e1c3b885fe634b41`
- swap-policy 序列 `94ae6ba0f5eb3661d050ef643802fe83fe4078aa8fc0832efe92024d98e34c1a`
- swap-recycle 序列 `ef1de8a661c3564f1882ece8223963d37f8c2bc5672e094d6ed60c17344d46b3`
- swap-warm 序列 `c251b653036d5750671fed80a5bfca8ed92bfd6d28e396d5e4d7542162af595a`
- swap-warm 序列 `bd1b3f069aa5f2b51eff3bd9b69614575a4323fc8e81ca0be75d451c0e2e6bf4`
- swap-warm 序列 `bc56dac56a7c9f7feb38fd231794f79a356f6c6fe4de0ecf2142f805238b0038`
- swap-warm 序列 `800b23e92ec85eec7be578f29f3c61bd7d650cc92b487cc6b86f3059e5a2d6fe`

### P9 匿名降級後由 daemon 同窗再選

--policy cascade --age-anon --follow-all 先每窗選上限的四分之一，再授權全部
已降級的提名。父票送出換頁後，退役完成再綁定 inactive anon，依新快照
只選未映射、非 dirty 的 swap cache。短暫忙碌或無候選做有限重試。
這些旗標僅表示取樣時狀態，兩輪沒有逐頁鍵。驗證分開計算實收、送出與
直接掃描，並核對無額外換出、資料完整、無 OOM 和無背景掃描。

四個探索窗各送出 1024 頁，策略實收 490–520，另有原生實收 64–96。
其中一窗直接掃描比換出加實收多 32 頁（序列
`3ee2592ef30776b0698120b5e4714edc3013665aaba8c14d02922b2e3ab14d16`），
未達零多餘掃描。此模式將差額獨立列為 excess_scan，負值拒收，
另列 other_scan 及 other_reclaimed。原先單票和原生對照仍要求零差額。

追加八窗各送出 1024 頁，策略實收 480–557，原生實收 32–96，
額外掃描 0–64。八份序列的 1152 次變異全數拒絕。下一步評估提前準備後繼。
同輪共 18 次開機，有一個 stream 檔案頁回歸因 pgrefill=1 被拒絕，
序列 `95580d897810cfc01885d5ecfd616c8bdcd14b47b2fa54c596d792a886502a0d`。
下列指紋只列通過的 17 窗。

- 映像 SHA-256 `ecc2b29ec8f8283fe37d2ecfabc4d80fb95a940cb794f66f6800bc6274ce7e76`
- handoff 序列 `91b549d73af0cd69b5c1e8bda145eed14c99b45d270fb315f553da0cfebe6246`
- hot-paired 序列 `2fc9f75b3325fadef8298e9f235a7700403aa157b08b69b18bed19a39a843f4f`
- service 序列 `11c0075b157b67e7e9beb780675944b30ddf029a66345a97b05c498e78d6e997`
- small 序列 `8634d194a1a3bf51a2ac798139074b33a2dd3a65062f9722187df652fd773339`
- swap-cascade 序列 `89a272c034b233afdd8713267a61a629265805657df0e1376f97b7707b0d4bf2`
- swap-cascade 序列 `0c803f2e84d7208a2dc425011b3961f18ec46a648c6797b54b1bf29daac5b834`
- swap-cascade 序列 `9bed2524937f15551fac6e7b60ec1c09b96fed5f1eb5423f844521093be3c669`
- swap-cascade 序列 `88907c64422c8bdf4b95a57a2d8c43d24c02b5e9be1b804afc2a28ed576329b5`
- swap-cascade 序列 `e4d25cd54d398def39f245fe6f4275649df321b4debf87c858ea9d487503ee42`
- swap-cascade 序列 `0c8933c86c65e2b2fa7aded0285c51d3306e5bdce6c448b8c895417544d25a88`
- swap-cascade 序列 `e135aa77597ee60417cd458ec63361967dadf5585018089eea8739fc1b6137f3`
- swap-cascade 序列 `e754ae1765ce6e5065a83c21e62e51cf4834c4cb8932a4eed1854143817b45d3`
- swap-drain 序列 `6e21d2cd0b7c62b85e4e20fe4ad66d6829e0d4b55a4f8b0ceff40c9a66343473`
- swap-hot 序列 `4a30989d771edd008f7fa854503cc603349f0af8ad23fc1faec655bc70916fa6`
- swap-policy 序列 `bc1f7baa57454b9849b3d449e8613f181205ee048ae37ab30e3a272620bd027b`
- swap-recycle 序列 `fb37a2b7ae4ef5819d0075e158f41ecefa0372ab23931ba418919695c4f8de23`
- swap-warm 序列 `54d4c8bc8f872e3928a1fba58760a09f1ebe93b01d902872d84d413e6b3019e3`

### P9 檔案頁壓力窗的取鎖失敗對照

先把讀取執行緒固定在 CPU 1，於移入群組前觸及 mincore 緩衝區，
三次降限前都要求 active_file、anon、pgrefill 為零，inactive_file 為
32 MiB。調整前後的降限實收基數不同，不作配對效能比較。

兩個額外掃描 32 頁的失敗窗均保留。第一次原生實收 32 頁，序列
`a52a6ba6fca4691fdd8f11b043ce1deafa7171aca061099422264e0caab338d3`。
改以 poll 等待檔案票耗盡、保留 25 ms 定時檢查後，八次中一次仍有
原生實收 15 頁，序列
`64f37a9675324490291262a3b9f78bc38c8c6788a3588a9a4766a87d5b011d2b`。
兩次 fallback 皆零，沒有取鎖紀錄，不能追認原因。

UP_PRE_FILE_BUSY 累計 guest 內非主動 memcg 直接回收 inactive file 時，
已有 live 指標、但未取得票鎖的次數。失敗分支不解參考票，不等待、不重試。
這是全機計次，不能推算單票或頁數。busy 對照將降限與連續 STATS 查詢
分綁兩個 vCPU，每輪降限 30 MiB，三輪核對缺頁、直接掃描和直接實收。
三次探索開機各記到 27、28、43 次取鎖失敗，仍有原生實收，fallback 皆零。
一般 stream 另跑八窗全部零差額及零取鎖失敗，停用補水的對照仍可量得原生實收。

本輪回歸 14 次開機、26 案通過，busy 對照另記到 32 次取鎖失敗、原生實收 897 頁。

- 映像 SHA-256 `6740c6933bd9d3eb6be2b512709cb497bca3b78e6a2a001de70f575320ec6068`
- busy 序列 `5e1c6be4893d28ea0885a01f1ffc7c27994e02449cdd39aa55ebb411f0610937`
- controls 序列 `1b46f2c19abdd152f57841f50c5693aba1b8cf53eac9ce3324d9e5ce3cec0efc`
- handoff 序列 `c39f60f20860e532601d61b86412c6efc09df3df76993989eda747417743beb4`
- hot-chain 序列 `c48f1c4db02c5414f2746f05921d4695c8dd59cae258ad5dda8eef74027e16d8`
- hot-paired 序列 `f1d8cc4c160557f6f960c2dc03d59c6ed076b4cb39596db8006264377886caba`
- policyd-random 序列 `895b1305d50a1a840c35e20b29149cbb05616dc4e633cabbe0cdb895b4723df2`
- policyd 序列 `3e2afa5cbd35e93e1d27c2b2908a28ded0b7dccb93a3abee7b97d542355ff766`
- service 序列 `673ea9410c0718bcac49b731ccf6f9aee080fe25d8b30ffab165f36b272f0c33`
- small 序列 `0e03e355bbb5338ade1a58ba5dce0a432d877e124a0d6e725800ff0602eeebdb`
- stream-stall 序列 `8f03955111278d9e815569cb9e2bc48e6a45607564d0fc3e3f5df8fe1b22283f`
- stream 序列 `349c1ba9ce1d97e09b4eed86e900245b58c857599be4ec82ca2c6b288e7e55b2`
- swap-cascade 序列 `ef75cfba6d1eb17cfe70422bf0319a6492952ea234505662f7bb45f39923e7c2`
- swap-hot 序列 `99a14a44b07d13fa6fa76b78947a5341a8a71acf35cd27626d621001fd3f2ed3`
- swap-recycle 序列 `3059750aa32a2bbf48a1be16a6e27e1a94fc7b98bd53362defc82156bb1e1852`

### P9 票據提交與統計讀取的鎖競爭

原本在共用鎖內複製輸入指標及回填選頁，改為一次只允許一名寫者，
在鎖外整理新的指標陣列，鎖內重驗狀態與交換所有權。過期時失敗寫者
僅釋放私有陣列，未選引用只由成功寫者釋放。兩個行程提交同一份合法
雙遮罩，要求恰好一個成功；另一個回 ESTALE。控制窗另驗已提交或過期後
即使遮罩超額也先回 ESTALE。這些測試未證明所有排程交錯皆已觸發。

縮短鎖內工作後仍有一份 stream 失敗。三輪記到一次全機 file_busy，
預選掃描與實收均為 5554，cgroup 直接掃描 5586，實收 5584，
故另掃 32、另收 30。序列
`cd021bd18cf37ff02e37f7d7a2af178eaa32e4caedd86776a66f0e543000ee32`。
計數無法指認持鎖者。
該輪共 28 次開機，另 27 次的 46 個案例符合檢查。因仍有取鎖失敗，
這輪未作為發布依據。

UP_PRE_REMAINING 只回傳 inactive file 的單次 queued 讀值。daemon 以此
決定何時刷新，完整計數仍讀退役快照。提示本身不保證清單尚未過期、
未用額度仍可使用或已結算。直接回收維持一次 trylock，不加重試或等待。

同映像、同樣各三輪降限，分綁查詢及施壓行程。busy 讀完整統計，
三次開機分別有 24、25、38 次取鎖失敗，原生實收分別為 696、733、1126。
hint 改讀剩餘量，三次均無取鎖失敗、額外掃描或原生實收。
八個一般 stream 窗各實收 5586 頁，全部與預選相符。暫停補水的對照保留
原生差額。15 份紀錄共 483 次變異均被 test-contention-log.py 拒絕。
這些資料只比較指定負載下的差額，不能推定其他控制操作沒有鎖競爭。

新映像首輪 38 次開機中，37 次共 56 個案例符合門檻。
另一次背景窗 976 頁逐一吻合、原生差額零，未達 1024 頁進展門檻。
保留失敗序列 `ef602e0a932cb1cf10dda063bdf547b58f9a6064ef7c45de905cc7557728bb11`。
預先追加五個同映像背景窗，三窗 1878 頁，一窗 3456 頁，一窗 976 頁。合計背景六窗四窗符合，兩窗未達 1024 頁。直接壓力的提示讀取不適用這組背景票，未認定背景穩定達標。

- 映像 SHA-256 `9109012086db9e54dae74354c1a1d74d0a1aeec050fd930090cbc54921357404`
- bulk 符合序列 `5664b4e999e75a514c39a361e5646de9a40f10ee24810e1b8261f48a36582824`
- busy 符合序列 `15a23a44d387f74760d5c1b2d0b56b41886e0dc01b2f5397933a81164bcc334d`
- busy 符合序列 `720894b8e3c036f03557b50e09be1e109ae892ad150930b123258249bdd933a8`
- busy 符合序列 `47d3d42c4869af1d276bce9f6b3ebc21032efdc9f8a9b939ad36bd51390390c1`
- charge 符合序列 `618507a5ce32e18d51ff0b7e4d7b5608249108bebe7b34d233d300ed3a72a2f2`
- controls 符合序列 `5b48f66d60ead087c676d7162710fff8b0c67c5ccc3912e9ef8f49f9650ca003`
- handoff 符合序列 `5151711513a5301ab6f18051ad3fb7ee23e6019df313838356620cd2d3cd7014`
- hint 符合序列 `e222968471712f22acd937dc27522538e8d2e948c11dc4842c034547a2d11864`
- hint 符合序列 `c649572990141080e9f8e9855d660b955e082f459eb6af7b9b47f1124fc683f8`
- hint 符合序列 `1ff51672f0deadc460f56556b812379e42f6a9af7fb172463e0f9a4bfd987453`
- hot-chain 符合序列 `e2a21fc5d9bcb032049993bbb794103e3aef7c7fcd7c2428a9de784531e4c570`
- hot-chain 符合序列 `5de1d232e797c48d8dd2eb5373c42ad8bb3bb03a9309b875152dc9d5f4812e06`
- hot-daemon 符合序列 `e33f314e873f0e6b349928047802969c4a11042666651ae16a33b47f0561a73d`
- hot-expire 符合序列 `578b4ba8824a6378b265dcaccee831d6df245ae4a977e9873452383b049d64c2`
- hot-fault 符合序列 `6ffae472d78a0dc4c68aefceefcc7987c88319539548113a8556452eca52cee7`
- hot-half 符合序列 `288dbda0f8d43c32faedd6f008e97c37b51ff9a46740b7f5fb58d55c7c531950`
- hot-paired 符合序列 `1b79d6c4d2f583377abbeff946b33418a5e48159f53874c6f46fbe3af033a9e8`
- hot-zero 符合序列 `1fef2b6f945b0ef2b3232b561ca33fba36dd5f0b417bf2182dbaabd80c734085`
- kswapd 失敗序列 `ef602e0a932cb1cf10dda063bdf547b58f9a6064ef7c45de905cc7557728bb11`
- policyd-random 符合序列 `0e92a52358a541ec6070c9ca8454a9d29fcf4b123871d8f047d3f2716e259f43`
- policyd 符合序列 `2fbd94379a49b745163ee0dad0afe1f67a3dae9ad81952b23f9b2385e1630c12`
- pressure 符合序列 `9e7bd1bbc3016a3e8313ddf8dd3efe0a5397b5a67318fa1eaeb705716672edad`
- service 符合序列 `b0d373b361f253d459ae822d85782954cf4eb1ee48d353c5e49fbd0c2ea2c986`
- small 符合序列 `9e9770c67a414c82ab5d14bf6620a36c171c3077f5c371a91ed0a4582668f4c8`
- stream-stall 符合序列 `135b49b5696834b1ca42a22bc42e8bc3cd29c915dfcb99a723ef2aa736819de2`
- stream 符合序列 `767ac1eddd95284bafaa3c276ee4481b9ffeb89c1b1f079b0bba52a14bd78643`
- stream 符合序列 `da1c5f783d9a7ca7dc5aee8f664bc612ecbeebbfda5603b7d4ec825711ae8129`
- stream 符合序列 `7a412d96b9dafc3de0f3581e4ae2d3133d57760c2981f86cb1ccb791e4541ca8`
- stream 符合序列 `0580787a208ec4817463d30d3da0cffef81fb708a95854e3bd14a3a292726589`
- stream 符合序列 `cb530fdf5fc5cf32fbd6c83441b9b8c1322febee94a8073927cfb81b587e6364`
- stream 符合序列 `cbd89c22969345474ca72964631bfcc3a90fc00a10a7d5cc34efbe209ab4a6a8`
- stream 符合序列 `669290438739f7a87a5ce12a5c90f1a56cde6a9b4efe2319eba7a26791038573`
- stream 符合序列 `ab1950aa83307df6794de4db587b1a1244edf82f2e5954766b978c896cf4ab2c`
- swap-cascade 符合序列 `e581f47ba39fd3bac6da4199cb4063c93a435d4b1a19df2f4a1adf1567103259`
- swap-drain 符合序列 `262a1d32c54d5917b67d7974084289eae06f80b3c1750b89a53027d617428935`
- swap-hot 符合序列 `c324273e03d3c837d2d3a57a5a9c3f89bb0b7315a6756d19d5fddc85e39ad280`
- swap-policy 符合序列 `1b38b5a628b1ecceb3cebc96a4989273f0443deb62a191f24ac75f3683285468`
- swap-recycle 符合序列 `b6202908188364d266405738f403d5835cd54cb9315cea9a7a4951e44ae6c97c`
- kswapd 符合序列 `d1b7070862a483990235da768188bf6336c8fd0477667db3e0f4d0f77df650fc`
- kswapd 失敗序列 `5d52fbdcdd8f772c6dd4ac8cd4da06648adc60c8339095a6270b15fb4e402625`
- kswapd 符合序列 `cca664b5f5a961d1b1db193ab9f61a2376bfa31988247e42e46f3073d822828a`
- kswapd 符合序列 `c340270b9069737af639aef2703c6f568bed93f1bb15e3e193a7e906b93a7fbb`
- kswapd 符合序列 `78d25c0ad5f9c2a0183c79a09c09a33a7791629f5b43a97f3d8b0a287d2b33ee`

### P9 外部常駐 daemon 的背景清單與反向對照

UP_PRE_BIND_BACKGROUND 由目標群組以外的 daemon 持有。使用
`--policy random --background`，選自單節點傳統 LRU 的 inactive file，
16 窗各最多 512 候選、256 頁提名。只接受單票，禁止 UP_PRE_NEXT、
預取、匿名及降級模式。回收路徑不等待 daemon，第一票須在無壓力下
完整刷新，之後才啟動水位測試。暫停對照在第二票完成後以 SIGSTOP
暫停三秒，確認 4096 頁全數到期。退役統計逐代區分 direct、kswapd、
未用及過期。全域與群組 direct 掃描及實收均須為零，群組 kswapd
掃描和實收各自對上總數，檔案減量、缺頁及實收一致，並核對所有位元組。

先在原 watermark_scale_factor 130 做四個正常及兩個暫停探索窗。
正常窗 1878、1878、3456 頁達標，另一次 976 頁低於 1024 頁。
暫停窗由原生收回 1878 和 3456 頁。舊格式尚未列印 scale，保留序列
指紋，不當作新版測試重播。
- kswapd-daemon 探索序列 `6b6332cfc42f05db31d4c0a7521acf45356783fa9175ec8a5fbfc04982749dba`
- kswapd-daemon 探索序列 `395a34bc8b88ac0b2eea006ab46f7b241dd2d27c89aba4fb440ce49fdaf91b9e`
- kswapd-daemon 探索序列 `54d5405b5e04db78572532344473e3260e22adfab77b25c9c2305404b24b1f13`
- kswapd-daemon 探索序列 `9f1794f08077d5df06d054021cf1a0619a4107e1f67d6b6077cdb5fe36dfea77`
- kswapd-stall 探索序列 `3cbe6c01f08cb4bc074468d2be4f4d71d04aa1c4dc93bf02137afe4db02bfba6`
- kswapd-stall 探索序列 `007c5b696be6771fb45e4aea68f399a75f1320b07e794e9659016f35540c9f79`

後續採獨立壓力設定。保留填充目標、最低安全水位、上限與進展門檻，
外部模式提高水位比例至 145，逐窗核對 managed、min、low、high 及穩定。
八個正常窗中四窗 1878、四窗 3456 頁。群組背景掃描和實收均符合提名，
另外四個暫停窗各由原生實收 1878 頁。12 份紀錄共拒絕 1044 次變異。
兩種水位不合併報通過率。本組 daemon 沒有輸出檔案位置，不能從總量
推定逐頁命中，亦未測多群組、連續補水或所有全域背景工作。

反向對照各三次。kswapd-cross 使用直接票，1024 頁提名全部未用，
背景各掃 3759 頁、實收 2735 頁。kswapd-limit 使用背景票，
4096 頁提名全部未用，memory.max 各直接掃 1956 頁、實收 978 頁。
兩組無過期，排除未因壓力觸發而誤判。六份紀錄另拒絕 207 次變異。
錯類型清單仍持有引用，不能據此宣稱對原生回收沒有影響。

兩輪完整回歸的舊 kswapd 窗（比例 130）分別只收 976 和 1001 頁，
保留為失敗。另以 kswapd-wide 在 145 跑原有位置比對。
四窗皆符合前綴位置核對，三窗 1878 頁、另一窗 3456 頁。
另兩個外部 daemon 正常窗分別 3456 與 976 頁，後者仍未達門檻。
故比例 145 的外部 daemon 正常窗共十窗，九窗符合，一窗失敗；
六個暫停窗均符合預期。提高水位差並未保證進展。
失敗窗內 DMA32 free 從 3076 升到 6508，該群組實收 976，
不能將整體 free 變化都歸因於這個群組。保留後續量測其他釋放來源。

新版水位紀錄共 55 次開機，52 次的 89 個案例通過，3 次低於進展門檻，全部保留。

- 映像 SHA-256 `9a29006b513a7065fa2fbad4db94616b6888a233a63b29df72837a6ad43b41e7`
- busy 符合序列 `e6051f0c0ec039305ab10921680c1874842d8602fed0430a66e0afa99f863bda`
- handoff 符合序列 `9435b4c75c620dc42dcb01da33dec669de400fed581d22ed9ee1ef3f2d40f606`
- hint 符合序列 `3bfa6e7635ec2704483707dab59a401970378f51abf74439a79f5f610990b60b`
- hot-chain 符合序列 `3498bf92a4132a32c0c886553113aad27bf92ba8e6f8c34af1d2d989206c64c7`
- hot-paired 符合序列 `4b3140f76e667dd82b30ec44c8eefae61a173973fb4bfb15b2b57d71a446d2e2`
- kswapd-daemon 符合序列 `9db3c7ca284480f7ae7e0ea9a9ea7d9e6aa8602cbe1df10dc7949e36e74025c1`
- kswapd-daemon 符合序列 `47fad8c856cc50b23fa5d7689df23bba950070a0ff254bed31b850d339ca13b9`
- kswapd-daemon 符合序列 `2487bc0bafc0e314840a803321db4c93ca7d65f2787e603b55e72e547dfdb69f`
- kswapd-daemon 符合序列 `1b54b8602110ee763d3fcc4aa56a20f4fb25b995151adac05eaaa3869f162d7a`
- kswapd-daemon 符合序列 `6f3ade8143e444898a5a567cc6a5b59a8be04f4613183fc12be800591def8bad`
- kswapd-daemon 符合序列 `7090da2d59f2e71b4c76542959f357370332efb53072379149bf806a315a5777`
- kswapd-daemon 符合序列 `4e2ba8f6e52933dd7979bc1255fec589bdaa1443519f745d8ca5a68442bf96c0`
- kswapd-daemon 符合序列 `cd1146a4e9e7dc125f583e0c60acd06ba04c0185dd2be965d99c73e0736ebc37`
- kswapd-empty 符合序列 `5bbf95fec3312019851893e61fd40c4575085b646e65798e826272765e2bfe4d`
- kswapd-expire 符合序列 `9cfea521e42049d69a3522043750b906034b2a41b93996d8172b1829ac685d5a`
- kswapd-native 符合序列 `825bdc3cfa085d2f988892b2051a8d6db9f40bebf45fbeea3a2f7b2aafb528fb`
- kswapd-stall 符合序列 `09a26a2ec351974b40a64d7d3f6e1c54c74bf16cad41dcc5afd630a87d054155`
- kswapd-stall 符合序列 `5a97d1ddc53b6b04f802881e1d41c6d769202952aeab83a59d956bb61bc637cf`
- kswapd-stall 符合序列 `456afd5374055e5536b6ede27459515b1999723431482014888327ce4f7acf9f`
- kswapd-stall 符合序列 `19c93b2fc7add377e5834309cc1c2cbae1acd474b2956429ddbb0f8bc1e4f880`
- kswapd 失敗序列 `1d55b25f80fe54ed4304bcc589968da7df81e11cd122e077b335630dd31142c6`
- pressure 符合序列 `87bba48efda85784d00ef12092fd4e420fe785ae224e3c3e9843360102e1048f`
- service 符合序列 `69d19ccb07adaf8218bf9025d5a1d97e53921bd886149684ac115b4ee30aa55a`
- small 符合序列 `202e6e6de768571dc211110036d5d47466eb8b3a4862afc25be1c2166e2105bb`
- stream-stall 符合序列 `82e1b16d3f402dee21093ec69e9e4d7e1c58bc33f08dbc01f1320a322a74e528`
- stream 符合序列 `dae2cacd21dab8e283a10988beb0aa5b034bef8259617c5431b6456f89207d57`
- swap-cascade 符合序列 `1c82ac7459c19e397a026451a75de4841a85544afc8b867210473dc84080d1da`
- swap-hot 符合序列 `48806b82002e51a597849ff74054d7d1fbfacf04e0e7bc9ee9dbc27348a6d22e`
- swap-recycle 符合序列 `3409911d36e4aeba95d588ce083239e1c796e1c7567e8db0e287de0f944d2e9f`
- bulk 符合序列 `41a9bbeac234e15ff52a3a26c94ba76dca62ae0a9ad82d720cff7547579bc026`
- kswapd-cross 符合序列 `b3ee9e4ea7f4813be84ec668c1019e0ffba2cdb42405aa6b277eacd14102f6da`
- kswapd-cross 符合序列 `6ed87e25c73b1c1a392ab93ab529b5d32af86a8b83d29129bf07e809b95da52e`
- kswapd-cross 符合序列 `df484e5407eb143af875bee9910570c722e07eb9ed7f24927c33a1549be2a35a`
- kswapd-daemon 符合序列 `1a709fb5107e096a00ae523300a3d5925edaa81d8e227481dffc58ecd1604cd3`
- kswapd-empty 符合序列 `ca8a13000a18d9ecaf67f2f6c35cd92ddcd6610dee2863745830cb875e7cbfe3`
- kswapd-expire 符合序列 `a9a1c13e5c2cb5f3538870776d3ca89f86ffbb59cd8ad430382763fa7bee31f5`
- kswapd-limit 符合序列 `1b547ef6dab531dacba98757dfc98f3755ed598bef0e15832f4d6c7018e0795f`
- kswapd-limit 符合序列 `8bb63c630d5b51cc2cf32293175e6ddee9d6d725ef4c350cb2febf25534dd41d`
- kswapd-limit 符合序列 `fc72af11df84fc0c5e51b9f52fc453f3d318e5285fd0f3fcf3658706fb9f9d6b`
- kswapd-native 符合序列 `13f1097637871a4f054dcc1fe37065985ae8dcfd7a5007cda8de52e1a0783b4a`
- kswapd-stall 符合序列 `c71cb61e1878162de5ec039c520c72a73a573e56f150aa6eb26adc6627a04941`
- kswapd 失敗序列 `f0ecc11c7604fc73970058ae90ea949a964cffaac8eaecf3cc2f576d7ad6d1ba`
- pressure 符合序列 `47020e58160efd2eb8c39fc471652ce80292d023f51d4bbe800c3e80c55f0a0f`
- small 符合序列 `880d8b62be257008152aa47cee214a3d9e201c3cb8d77a7b2a150cd526f31b60`
- bulk 符合序列 `fdb21d2075d5acb5f7c3f5a844281e499c0a330fc43893e89a3aed98c91227c7`
- kswapd-cross 符合序列 `ea008cc38e056ebf1108fce025f87c90e8765064350b02d92121616a7ab932f3`
- kswapd-daemon 失敗序列 `871742910100a12b7bf50808bdf5049dfbd89a2c6d8069faea550f0e1f3843d1`
- kswapd-limit 符合序列 `85fadb1946e3bf42da15a5110d154366bee84ad1aecb54ae4b51b66566d19fee`
- kswapd-stall 符合序列 `d11d60d5d222522c415ce9e9243dcff18dbf3779a02102e417c030406a65a240`
- kswapd-wide 符合序列 `a7a45c1f4748cf818e96bbe1820649c5585a9d175f0f66aec4bd16c630de5579`
- kswapd-wide 符合序列 `a10d3cfe363ad5cc04e75f5c64ed9c689439f31f96ac427b4b4e204719374c53`
- kswapd-wide 符合序列 `ee067aa2860fd62c730e953332f170821176d827c94207de9afefd7e38c25544`
- kswapd-wide 符合序列 `aabac602a34aaf0d691c157000a65072ce919a203e4837a0a7f360333a0c3046`
- pressure 符合序列 `f8be43241a51b8e4ccd13453cfc6b9e7d809e05eea306e5767b2c193ec52de72`
- small 符合序列 `fa1062468062f958e4f3283ff62e092a345ef0e4d4a77c4a13fabe653987e86d`

### P9 匿名頁提前提交後繼清單

在同一次 memory.max 降限中，pipeline 模式先提名 1024 個 active 匿名頁並授權降級後送出。第二階段剩餘 1–256 頁且已有送出時，daemon 可依 POLLIN 取得新的 inactive 快照，排除當時尚待處理的頁，只選乾淨且已解除映射的 swap cache。後繼清單取消時重新通知仍符合條件的父票。清單各有原本的期限，核心不等待 daemon。父票退役與消費者自動接替分開記錄。

同映像十次 swap-pipe 都在父票尚餘 243 或 251 頁時提交，均由退役推進，沒有觀察到消費者自動接替。每窗送出 1024 頁，策略實收 544–600 頁。八窗無額外掃描，一窗額外掃描 8 頁且無額外實收，一窗原生掃描並實收 32 頁。十窗日誌共拒絕 1865 個變異輸入。這些計數不能證明跨快照逐頁身分、整個回收路徑由使用者空間決策或延遲改善。取消通知仍需獨立競態驗證。

背景 kswapd-daemon 再次出現只回收 976 頁的低進展窗，未達 1024 頁門檻。該窗全域與目標直接掃描、直接實收均為零，背景掃描、背景實收及檔案頁缺席數均為 976。保留失敗判定。

- 映像 SHA-256 `8145774063d72761b638248587bec2bad686ee63088c1efb8b71bf0f8333e0a6`
- bulk 符合序列 `434a87605f470707c11ef1ac32b0df09b651e3013579cc9ee99ee768ca562cbf`
- busy 符合序列 `75b30e16ef5923ed6254b01841ac8b50b04a803c3faa186cc0ce990010266399`
- charge 符合序列 `7b1d3d1fe2b3ba72a470c10c545b68d6987b1f4fd8f339b1e85b399446a290d3`
- controls 符合序列 `40a49c8f81860dfe43bd1886bab96aa863939cd80b2c0569c857d5918cd24f3f`
- handoff 符合序列 `056c29dc89d4346c373573326673f77856a1f314fd90088bf376151acb64f4f0`
- hint 符合序列 `7bd34bef51c8c62c6e546a575ff3ac404080cee1505bb69d00042a3764dc542f`
- hot-chain 符合序列 `87c20742d934c347665ea7df963e00a5ebadbb527c11765d0137ecd1aa7b6fa2`
- hot-expire 符合序列 `ef7a80d32e124b9fd55ebd64a0b73a0f008c8e0563c93ae085df885d0122d4d9`
- hot-fault 符合序列 `34ade570c64ebcae55078110eb8d36a6f1a103e0b49a449ecca46c7303636db8`
- hot-half 符合序列 `746b2e6018acec9da5bf5f608d679440a0188143e0cde28ff9dd13a30d3bbb9e`
- hot-paired 符合序列 `ca4121491796d2f2b1e68bf61dee6ca5a51fb4f984852be3a29eafff7ed25e9d`
- kswapd-cross 符合序列 `2cc99edbbb53ffc0c8951b4aad6371515998a86760cdc75251f0f51debf8642a`
- kswapd-daemon 失敗序列 `5a0c05604219da1ada75ffe70b407465fccdaf764b6b20ff92e37b242aca5b6c`
- kswapd-limit 符合序列 `0c79e7ae5ced8bde6237ca83d489960981bd0002eb653ae707e89a3bb3783eab`
- kswapd-stall 符合序列 `0e9e0208726c9b62096625155c10908d559ee6b922368be6b872b4f6604204a1`
- kswapd-wide 符合序列 `f6cb99b36f75fb5734d62b3b34ee488d98c29ced52720c86c167a4fd75720e45`
- pressure 符合序列 `3e26242dfa6e8d2c423afdf891a8e93cae4f575b8caddd7612466b7f98d57458`
- small 符合序列 `b0b38023d58cd4830d4ccef6f1cb7092b402c299f233c1c853209f49a07435ef`
- stream-stall 符合序列 `a5ed8156cd88ec79779a5b1b851602672843914a57a6a548a5845322c155c65c`
- stream 符合序列 `6d2b516eafeb8336deb7fe72987d829692a04be5a2c946d150d2c4b35c937656`
- swap-cascade 符合序列 `180d6e5188c3e68499f1dac2b609331c3028262aa1001df8c2bc32768ec6a25b`
- swap-drain 符合序列 `fa9265559a58cb22f2f943639acff2bd685e9dc5b74be5b734e272ae742aacb8`
- swap-hot 符合序列 `a90d54f3b60679689e8a699b06a94bae5ce48730850a29fb7e96e452d95fab70`
- swap-native 符合序列 `7d1ce5cf4db42b02b8a353ab3702101b84fd64268baa5ef212d7df4f290f603f`
- swap-pipe 符合序列 `9e5bca6bc324dd418e761ade303ae27e7674100a6bb087533e3efb63eeddb049`
- swap-pipe 符合序列 `afcc0aacea62fc2f2e706614b3e209d637983e43a5d89dfaddc665c325fe97aa`
- swap-pipe 符合序列 `29cc3537601e89e5f4c2c0ad59b640d9719b1a4f76fcce531b446ffb210a3f5f`
- swap-pipe 符合序列 `cbb94803d110d9409b57d141bf559ea737ea662bea108b5d04b36f99431d494a`
- swap-pipe 符合序列 `88074cdd72fe009cb9f67edc0c60ea329cb190df0d7a1adeb0df8b869b9b2df0`
- swap-pipe 符合序列 `02aa360dcf6bb5c87944158ad77eae66bf4e65b87e06b76e7a3c1daa29f5bd1d`
- swap-pipe 符合序列 `267db4a9b278dbda79f21fb92e661af913cefee0376f36d2850d6f15013af006`
- swap-pipe 符合序列 `8904a64900ff5e957d8fa06e95e6501b95eee71a4a0b1f057cd0e20b7b360281`
- swap-pipe 符合序列 `4dbac0f8d43de8a2e817ad696da8b9788765bc0da6675264c18258056cf7ace1`
- swap-pipe 符合序列 `c8a41dd4333195842830dedf2b648b85573291661955f5d48dab8727e1e7e967`
- swap-policy 符合序列 `b1832123473dd9c9a0e6471b1a88f324a240bdcd08322bdc7c6fd6b5291ad863`
- swap-recycle 符合序列 `7f427e9133c444aac6bebe7996c9f755b62257346d280faf5d4ddb7772176044`
- swap-warm 符合序列 `22dff4aab8ef1dba24969ecf0df8c4f2add782c20340a853426d133beb2e79b2`

### P9 同一背景 daemon 的兩個獨立壓力窗

kswapd-repeat 固定負載於 guest CPU 1，每窗前都核對 8192 頁全數駐留且為 inactive file。第一窗後讀回同一檔案，重新降溫，等待新一代提名。第二窗沿用相同水位算法，實際填充量依起始空閒頁數而定。每窗各自要求背景實收至少 1024 頁，直接回收為零，逐代實收和該窗掃描、實收、缺席頁數吻合。kswapd-pcp 另在 guest 寫入並讀回 percpu_pagelist_high_fraction=512，限制後續 PCP 高水位調整，既存快取仍可超過該水位。兩組都沒有改動宿主機參數。

開發期前三次無法確立首窗基線，固定 CPU 後兩次第二窗基線失敗。在全區 MADV_COLD 後再對首頁呼叫一次，以促使本 CPU 處理待辦降級。隨後兩次完整測試分別遇到第二窗 cgroup 計數與讀回不符、第二窗實收僅 58 頁。這七次均不計通過。

四對交錯測試中，兩組各有三次雙窗通過。預設組一個第二窗實收 58 頁，DMA32 空閒頁增加 4251，PCP 減少 4255。固定組一次首窗實收 976，PCP 減少 2697，次窗實收 5824，其中清單只覆蓋 4096，另有 54 次備援呼叫、1728 頁原生實收。PCP 的變動可解釋部分水位與實收差距，觀測點並非原子快照，也不能認定固定設定消除了低進展或證明先前各窗成因。另驗單次背景 daemon、暫停、原有 145 水位對照與小批次回歸。五組合成測試涵蓋逐窗門檻、事件順序、計數及設定讀回。

整理模式判別後各追加一次。預設組兩窗為 1878、3456，均通過。固定組兩窗為 1878、5574，第二窗再次超過單票容量，整組未通過。

- 映像 SHA-256 `8145774063d72761b638248587bec2bad686ee63088c1efb8b71bf0f8333e0a6`
- kswapd-repeat 失敗序列 `c9339e32d42165e4d5e2f1141a223a94047615dddff3845c49b61232af8dd5ef`
- kswapd-repeat 失敗序列 `8565bb275a94b525a4e7a0f6f4ce102cb45fb9484676005fb8f2c723c46ac9bc`
- kswapd-repeat 失敗序列 `23b8d7a152d6f95bb82c1ef99a478a1e5602558e193290915a1e34572238441f`
- kswapd-repeat 失敗序列 `4bf6a66e9bf0b73b837c315f1197b7ff99d11ded7a59c3764f9c3b7f6e9c2a74`
- kswapd-repeat 失敗序列 `e18f18b07dd7e48b6088147d3b3e1379b800e91e5f86ff98e4f39e9428bb87a6`
- kswapd-repeat 失敗序列 `463768f90a4aa2b759493f25a3450f3b18d5ec47b401070bd3a39b2fd9127b67`
- kswapd-repeat 失敗序列 `37be5102db0002675339faf4800816e8eecae68a0e65a99bef31436ed6ba3248`
- kswapd-daemon 符合序列 `f7bdb0201b802abe2df87116b251615b1b05a774a849ae863078c8b4f2b9d321`
- kswapd-pcp 符合序列 `39cdff463d8aa22ef3df0ba5f15061e61d793792963507776755f78748b5e1d2`
- kswapd-pcp 符合序列 `a7620a588a8b41141e4b1f5a579ca57bac324a0c20b200c4de5f8c040ff0539a`
- kswapd-pcp 符合序列 `3b885a045db4fa34b5a4504c32416fe6dbae1e03fa9451fac261009d555e639f`
- kswapd-pcp 失敗序列 `fb90887afb9d2201b1745586b80f41a1dacef5852602054d1800687176c1f989`
- kswapd-repeat 符合序列 `ab297e079d5cfa35658424fb4763cb580dbc236b39ab1e271fdef6d6db307135`
- kswapd-repeat 符合序列 `e9a3207266738e9bf1ab39dd0969d2b23b17e4720ab9bdbd19b3ebcdcf5a88c2`
- kswapd-repeat 失敗序列 `f741cefc40f745746cd1358fd010f16035e94506153b8911f0fbf2915ef038fc`
- kswapd-repeat 符合序列 `f6e21e242adadc9c52887c46772824b37fca706c73cd421ed5db335767566dca`
- kswapd-stall 符合序列 `6ac475deae197b44759d321a5f309bf9a91669de6beaf6cfba481235b3ade61e`
- kswapd-wide 符合序列 `024a0f8f9e72adc4f104a9cc99a7e54b2bad26ebfe7d7f0dc9bf34f32fb28628`
- small 符合序列 `66ac09cc46e2d86db7671ab29cc6ba8a8fb8b880bcf891d19069c3d159d5aba8`
- kswapd-pcp 失敗序列 `e4a7c99b7f462ca9b099d469a65f51fa1819090112cf9dbf7659b88b5f9eae83`
- kswapd-repeat 符合序列 `39f2cd36e79eec8403a124bd89d6de98b34c6566bb5c2433ad5f259973b94412`

### P9 同輪匿名與檔案頁額度

mix-file 和 mix-anon 的策略在目標 cgroup 外執行，與測試控制端同一行程。UP_PRE_BIND_MIX 在同一把 LRU 鎖下各提供 32 頁，前半為 inactive anon，後半為 inactive file。使用者空間提交 32 個分散位置，檔案頁各選 24 或 8 頁。每票只改一次 SCAN_FRACT 分配，原本兩類皆正、總額 B 在 4–32、各類不超過保護後上限與可用提名時，檔案額為 floor((B × 檔案提名數 + 16) / 32)，匿名額取餘數。整數化仍由核心處理。鎖忙、禁 swap、單類硬限制、背景與主動回收不使用此票。

一次取得兩段提名的引用，未用尾端於掃描前釋放。兩段在同一次迴圈內依原有類別順序處理，完成後才允許退役結算。queued 表示未使用額度，direct 表示已處理的提名數。遇到限流提早返回時，這個數字未必等於實際掃描。只有隔離數等於取用數的正向窗才拿來核對掃描差額。未消費的清單仍可能因持有引用影響原生回收。

兩輪三種負載都通過。正向窗優先序 9，原額匿名與檔案各 3，兩類上限各 6。偏重檔案改為 1、5，偏重匿名改為 4、2。提名的匿名頁全數送出，檔案頁全數實收。其餘原生檔案實收 117–245 頁，原生匿名實收 0–29。mix-noswap 在提交後將 memory.swap.max 設零，兩窗均未消費提名，原生掃描 192、實收 184 個檔案頁。各模式均驗完整讀回、錯誤序號、過早退役、單類及不足額遮罩、重複提交、禁止後繼票與重讀結算。尚未驗逐頁身分、持續額度控制或獨立常駐 daemon。

同映像的主動回收 mixed 套件中，mix32 在 52 輪後回 EAGAIN，實收 95/128，包含 32 個檔案頁和 63 個匿名頁，累計 49 輪無進展。mix96 達標。背景固定 PCP 對照第二窗實收 5824，預選僅 4096，另 54 次備援呼叫。兩套件均保留失敗。

- 映像 SHA-256 `1a5e9d62a3378904cf76cf59ea23d0e4d90dcf41a55503c2d68b90d40e39c203`
- bulk 符合序列 `6820ea8ba8fc58aba91f247f6f61ec22946a42c94db62c7da192f0e0d41718b7`
- charge 符合序列 `20f496f6e5a500ea3fdfee55cc2b1a98c6762196fd941dfec2378433b19fb0f9`
- controls 符合序列 `e29b5dd5c54d8050759a44b378c063b92380cd90ca7e007000bf8c59159416db`
- handoff 符合序列 `f9ad30322ad5fb419b4f22d84c23a7b74a2d23a50c58c777133efd2182dabd55`
- hot-chain 符合序列 `c8b0e17dd19a868d224986c3908cf2066b0db8075ec9d06d66d64e7143ebebc9`
- kswapd-daemon 符合序列 `d9cc484f050917b799341ce67bd7561ff5626f1534ed38a50f3992294c042b22`
- kswapd-pcp 失敗序列 `846e1962ada6e2d8cab6b167a283c39ec670c902939a77f96bb05e96e5a8ff3b`
- kswapd-repeat 符合序列 `149eed0732d0aebf48b313acf3769d704d112be9c7da4dfcc4b1fb71efe51e67`
- kswapd-wide 符合序列 `e0c2f89eead96fb6f0732f86837e36a9379d150dea2242bb16e397c077983046`
- mix-anon 符合序列 `7308936411a121c025c6156a09b59dd05148cee5fbcd8bc366c28cc698e9190c`
- mix-anon 符合序列 `8832eddfe37f2d5db50af191f1cec5a40e2b03ee21d877f830499b655c96cf8e`
- mix-file 符合序列 `199d7a785425be1337433f09c25fb8251b83f92a1f7d2518159ddec229fd0ff8`
- mix-file 符合序列 `48ef103c72c6d5fd04b6595e1c03f2eae0199e282da4ba5c33e60820c01e2779`
- mix-noswap 符合序列 `fe969e4f4f17b324cf5485e2421dd1f8f195021ace027f08e4ada51109c338b3`
- mix-noswap 符合序列 `98b8a662d3b78c61356865f21e25299b1561c2ee8373adcf56708301af5619b0`
- mixed 失敗序列 `13ef9b4acee7398b19b72b31e265915861f347284fae5ff6dd74bd3c1640bcfc`
- pressure 符合序列 `8f8547242743363e0c39aec47315612fa8b51769320f373989f1110529ba49b7`
- small 符合序列 `ce6ec8aaf06249735d298594560cb4fee52723d7e8f0c997bffc2a354254056c`
- stream 符合序列 `72f85d596628f30ba4b3da4e93cb609b67404a7087b21d3def4b9a375eab4cbe`
- swap-pipe 符合序列 `4e708e964982f02e8b24d3afce9fdad59cc12c299ce56d882900ba7c294b74b6`

### P8 主動混合回收的匿名頁重試

同映像追加五次 mixed，四次達標，一次 mix32 再停在 95 頁。當同一剩餘額度重複出現，原本的 daemon 只要看到未映射的 swap cache 就可能連續只選這一類。現在每重複四輪時允許用其他匿名候選補滿當輪剩餘額度，檔案頁配額仍只在首輪提交。沒有變更核心的連續無進展、輪數或等待上限。

調整後十次 mixed 的 20 案都達 128 頁，檔案各為指定的 32 或 96 頁，耗用 11–74 輪，純等待 426127–5909996 ns。仍有 6–50 輪無進展，結束時 swap cache 仍有 1–182 頁。增加提名可能造成額外換出，未證明效率改善或解決所有短缺。小批次、匿名降級與大批次回歸共 21 案通過。以下依序為追加基線與調整後序列。

- 映像 SHA-256 `1a5e9d62a3378904cf76cf59ea23d0e4d90dcf41a55503c2d68b90d40e39c203`
- mixed 符合序列 `a0590354bac29167dfa41d4e3a316626c2271cddd6f27b772af0d2c6dead14eb`
- mixed 符合序列 `6ce57e034c81abec3f87ae107ae286dd1699a32735ea3517b3992ce8c15c6c25`
- mixed 符合序列 `5e52e8ffff5ace4777da0444f47998ac206c5dbafef01c4608b2ee3d0d468f7f`
- mixed 符合序列 `6686385d2baf58e4f7e0e65a246e631190ab817367676aaff12fea24da1a630e`
- mixed 失敗序列 `0b57b076a89ecf49ebbdcbd14605ad23befa1458d8e026f018e577f0e2f8413c`
- small 符合序列 `2598da0dcfbfa54f783ca48706643f62a79ebfcab868c7f2e3ed90b7af8ba0a1`
- age-anon 符合序列 `b8cc60702ea903705b764c0a67e12a97dcbf9a0692dfee88db3b2a6068616fd0`
- large 符合序列 `9e49bf1efc0a86d666ed6719a10e1a2cae7568f1bfd618f8adea85bc29bcb190`
- mixed 符合序列 `b4fa24c3f526a196cf760b29d8e2df17c6a25f8b45c62d8c68ca81b5cd679a87`
- mixed 符合序列 `765b89295575dc234a5ee908c438baf594f04d8f037ea13f76336a412a6df43e`
- mixed 符合序列 `d06c1d611a92dabbb95c7f78c7ddd7766ec42b2d80b6cd915c434598837993d4`
- mixed 符合序列 `1fa34dd62b0b53ad2a7c4ff6f53ddf7e5979daa96f1ae5e4814edb68f1897cbb`
- mixed 符合序列 `93532c0618bcaa5633426bbcafe7a447daa38d61d2fd1229f652e0bb215582f3`
- mixed 符合序列 `ae9a5a27f43af6b836c4ba338657d2e7a158bb2e579ee8cd90d0bff5ef70aa91`
- mixed 符合序列 `eb5dfe4373de43b344269ed8b0d2e7a75f52a424f0dda53daf07f5f0cb0ae48f`
- mixed 符合序列 `544a59cef25399065a7d97589e15c06910ddd9a3dee8027206922626c48e24f2`
- mixed 符合序列 `285673e16206595b70a12010a5225d89ac8a3cf04ad87999602f5bf55820a6b6`
- mixed 符合序列 `7e3fe0137cac9e7dcbd1714fbffe95e070661f14c90f788e52eb5342b6a93653`
- small 符合序列 `2a93877cc44d030e8070c241e6121ab88d7696e2f80e31cafa59f6debb7b74b3`

### P9 背景壓力的自動接替與逐頁核對

UP_PRE_BG_NEXT 允許目標 cgroup 之外的控制端，為已提交且未過期的背景票預先建立一張同組後繼票。沿用 16 窗、不重疊候選、各自到期與最多兩票的限制。後繼票取得後獨立存續。原有直接與匿名後繼命令對背景票均拒絕。測試首票每窗只取 32 頁，次票各窗最多 256。兩票都在施壓前提交，第三票申請被拒。先讀兩票計數和 mincore，再退役與關閉，避免退役操作自行促成接替。

六次 kswapd-handoff 開機都在退役前用完首票 512 頁並取用次票。四次實收 1864，一次 3446，一次 961。六次缺頁位置與兩份清單實際取用的前綴吻合，無直接回收。961 頁那次第二票只取 449，未達總額 1024，仍判失敗。通過 5/6。這項驗證由測試程式準備兩份清單，尚未證明常駐 daemon 連續補充。

- 映像 SHA-256 `2aa1d0a7eb7a36db4fc22862d708717851bd91286576980dc36439ddec3ade4a`
- handoff 符合序列 `6b013e0a8883f3d7126e3864e37a6422da7e958ba460c39069d9ce76e100d632`
- kswapd-cross 符合序列 `9f45ec17d33938f6697583e35b68de1771e6af08666f16081a93811bdaea9dfd`
- kswapd-daemon 符合序列 `7cbab12e922c1af4653424d84b441edb9e1bd3c1a03bc42b589eadeabe3f4a49`
- kswapd-handoff 符合序列 `5ee907678d4c60dd2e6424133620566adf33466d05395c1d22775cfd8a11c50e`
- kswapd-handoff 符合序列 `371c0e5c6a9f4476dce63d24e025b5bb86138fc8797e962a002d2d57e0b4a66a`
- kswapd-handoff 符合序列 `a3905a98bf345b23db40885bdeb842e6f5e2ee9ba117ea51483795dd4a709537`
- kswapd-handoff 符合序列 `c1c5caa416f81ce357bdfbc2010601d914372504e211697ae1af18be7ad1a1c2`
- kswapd-handoff 失敗序列 `3936ce7f3db708c275866c3170cbb64e374db28762d1143b47c97bd2907bb0b0`
- kswapd-handoff 符合序列 `26df350fc8379c1dcbbc1909a93824b2cef440bf7705e6e09d5729a0b8e8cdb6`
- kswapd-limit 符合序列 `33e7048de3a603eb8986d4e2c439196bd7d32dcef1c71a5864f60d2f35b3f078`
- kswapd-stall 符合序列 `958aca79a8f6ceb5636c3937784c84fdee3884499e84f7db66ba55ffce57d4b5`
- kswapd-wide 符合序列 `e3ff1948f747754a1aaf04e2b82021eac7f5ba4955578f151a5d9b88e6cfd08e`
- mix-anon 符合序列 `465ff0871aa1ca68f0295fa03835cafd7638fda68e13399624a7d8c3af0c098b`
- mix-file 符合序列 `498e2914d452e157a1fa850e2fad08adb0848738963a377237ad74976880adea`
- mix-noswap 符合序列 `1bf197f3cb4053c04de6d5f97ba6af8f32c035a2b40c0e61000f8a44090ef399`
- small 符合序列 `9f68489dd2087564e9b4e97e432dc11e9371d51bf71456bd81515c27abc88354`
- stream 符合序列 `e3a7072544c892366e6c25cca6073a0b2f1a30a999978f1481f1295c077548b7`
- swap-pipe 符合序列 `4b3452ffe1b9d612dc3bd40bc87c98d2695d91371b06d9488c5037a66178d333`

### P9 常駐背景 daemon 的兩票補充

upager-policyd 可並用 --background 和 --prefetch，首票由背景綁定取得，後繼使用 UP_PRE_BG_NEXT。每窗起點需有兩筆已提交未退役紀錄，第二窗起點前，重新讀回時已提交的票必須全數退役。每次取樣從同一次日誌讀取計算提交及退役筆數，離線核對這對數值是否出現在實際事件順序中。日誌可能略晚於核心操作，不能直接據此決定哪張票在某一瞬間生效。

四對交錯雙窗中，預設組 2/4 通過。其餘兩次各為 976、58 頁，均無原生實收，但低於每窗 1024 頁門檻。固定 PCP 組 3/4 通過。其中一次第二窗由兩票分別取 3456、2368，合計 5824 頁，無原生差額。失敗的第二窗兩票實收 2615、2816，另有原生 367 頁及 12 次備援呼叫。十六窗有五窗取用了起點兩票，十五窗策略實收等於目標群組實收。無法由此判定整窗無原生分支或自動接替發生的精確時間。15 組 daemon 模擬測試經 ASan、UBSan 執行，另有 14 組背景逐窗判讀測試。

同映像另一次 swap-pipe 回歸在父票尚餘 211 頁時提交後繼，記錄到一次消費者自動接替，預選實收 580，無其餘實收或掃描。這一窗不能推論每次都由消費者推進。

- 映像 SHA-256 `2aa1d0a7eb7a36db4fc22862d708717851bd91286576980dc36439ddec3ade4a`
- handoff 符合序列 `170fe61c58993f8f8a272ea5dccd185248ab3a71dbd13b4a1ea11b065011c228`
- kswapd-daemon 符合序列 `a59f554a2df4026a42e2b7f90729147a185cfe837982268f79d71ff3240a93e6`
- kswapd-handoff 符合序列 `a53d4a656b8b497801830ee78d97c53a728c4bf3e12ef8795981a68a31a5715c`
- kswapd-pair-fixed 符合序列 `8786adc99c76ec021169aba6af6b63030a3d0d87a3f24309f931e8af13c0341b`
- kswapd-pair-fixed 符合序列 `6aff8590792255e4e055042ca975cead3ccb6b04be0b3618f3388e3545401733`
- kswapd-pair-fixed 失敗序列 `5bc7d8ee6731c8d0d7007de6049da60f617c210263ec9141dcc25dee08a1eb16`
- kswapd-pair-fixed 符合序列 `5df375293f5ee8d99fa97a5e88998b9de2847fb37118fb055be694255ac288c7`
- kswapd-pair 失敗序列 `9154687cac17ddca081157eedae714ff6e878b1860beed5a30074bbeb56ca120`
- kswapd-pair 符合序列 `7a79817c7f89c1cb6d08c5ce0c691fbe2f7b359c8008900aa9aa4264b2459451`
- kswapd-pair 符合序列 `332e3af9dbff2d28b008458dbf8a5189894ad56d05be0744d4d932d867f8879c`
- kswapd-pair 失敗序列 `b62f09b65d21a2fdc8a6a621b985a23e34b0a15fd284e587e7836cf8da18dd6f`
- kswapd-pcp 符合序列 `0d9c131d70b4c99737099d785c2aa146e841be00ffb846739e8a08149abfb258`
- kswapd-repeat 符合序列 `bdc859c45f215d60728a883981d96d9477a7a7cdd41b21445d40f241e1ab445a`
- kswapd-stall 符合序列 `1c55e73ede2b39404b0e62865213c2392737a24a025d825680103ffc5fb4b91d`
- small 符合序列 `7b3ed0266f6a122b9e9941cab261053856ba26ef209f4fcb9973fd6fc553ef3d`
- stream 符合序列 `e7a6d804b9579836b9d11e0781e45de010d4ba90f8973f748dc3347f66b57d0e`
- swap-pipe 符合序列 `5d446d6c7622c36ec9b5a99c1863ccbaf34a83d0839ce0559503f926d42c51ff`

### 多輪整數額度與釋放時機（96–99）

單節點傳統 LRU 的非根 memory.max 直接回收中，外部控制器以 UP_PRE_BIND_QUOTA 對 inactive 匿名、乾淨檔案各 512 個候選各選 384 個，並為總額 2 到 512 分別指定兩個整數。零對拒絕，其餘各至少一頁且總和保持原值。偏重類別取 min(B−1, floor((3B+2)/4))。核心保留優先級、初始總額、保護上限、swap 與隔離安全檢查。只有雙類正額 SCAN_FRACT 可用。每輪以 trylock 保留整輪，兩類分段按實取扣帳，最多記 64 輪。競爭失敗及其他入口仍可走原生路徑，無法排除在途引用影響。

96 啟動時尚未接好檢查器，以下依事後重播。偏檔案通過，偏匿名及拒絕的 swap PTE / pswpout 分別為 413/383、279/64。懷疑未用引用影響原生回收，未證實因果。97 起首次無法配額時釋放餘額，兩組三模式及 small 通過。98 增加全零立即釋放、禁止 swap、提交前後關閉、到期與重複退役檢查。25 次開機中 22 次符合，兩次施壓前匿名頁 3073 超出指定 3072，另一次背景第二窗僅收 121 頁。

99 改在加入群組前預觸堆疊與讀取緩衝，保留相同基線。16 次開機共 24 案通過。四次偏檔案均有六輪取匿名 47、檔案 137，檔案回收 137，無額外掃描。四次偏匿名均有七輪取 286、96，另有原生掃描 127、128 及檔案實收 128。四次全零均無取用。匿名送出不等於實收。此處由測試控制器預先提交，尚無連續重提名證據。96–97 依當時檢查格式重播，98–99 加查控制流程。

- 96 映像 SHA-256 `978c38e555dcedfaa1cb0803fbec458f4edaf4a6d01d8f8f2b15172bfceb33bd`
- quota-anon 失敗序列 `7c703e5b88958ac0f05c60a6f8c69f76d594d73db4830f540425307f63eab3d4`
- quota-file 符合序列 `442cb084d16e063cd0616f05358d86cad3fe8137e5861503e7967d6f1f4c14c2`
- quota-off 失敗序列 `1017ed9616c700dbb208a79fd4c223c4d7074a6cfcf21a00701f05bac392569e`

- 97 映像 SHA-256 `5f64febe3f247b76625c8363f724202358efee55f5260db2c8ed9d876366be5a`
- quota-anon 符合序列 `765b28c8072ac76a8011ae4f7597c18959c931e03c2e612f6b0ebd5454b866e2`
- quota-anon 符合序列 `15593650fdd9679a737a671a44870a93bb382d1f864b5a03443656cc9ce6e57f`
- quota-file 符合序列 `dd1c9617c07bc18eb0b9aa9ea3171ef1b698be197e21286c9b5c30c4adac998e`
- quota-file 符合序列 `2e9a21d2ff4e72fdda3673ed920272a457fff1d0374629b38d8b56144a7ef9d8`
- quota-off 符合序列 `8b0063bc327c87e5f142b04969482e54869c25dbe7b6c1375f4d6076dc247484`
- quota-off 符合序列 `dff88b76111c110369453a75bb890ac5e8bea8a680375ee677a6a97a6b726116`
- small 符合序列 `e6e50a9dd6c51be6e910a9a6d82e8dc6eab91cb64b60f130822f162241f68f77`

- 98 映像 SHA-256 `2ff6cf8116e3f59eac18f825b302cffc27ef6e0c725b7afc86ce1f339c4bc103`
- bulk 符合序列 `a9145f4d4080bce6f5e081b24415473739fc98ac2bd1ddf5bb44de9ab95d7da4`
- charge 符合序列 `3ee41b01b1b8ea39a35d8cca8e09ee2341e1e9eda0e02676eac1ec07d4ea4307`
- controls 符合序列 `59d3c2a3d38e49c8681c64a0ffded3c0903fd20db7766926210106f30eb1592e`
- handoff 符合序列 `06a95abc1638ba632d3624357b37617adf4c21f684bab8d56b9216499a763433`
- hot-chain 符合序列 `17013c9b4a17e7d7b0363d1593eba366ea5174ecfeeb447a54f9db8501b06138`
- kswapd-handoff 符合序列 `20f862e6c86a6458dcd4a707e981c3317d3a4bb2e619e64f55f23e1eb4a6fe1e`
- kswapd-pair-fixed 符合序列 `b8ae541154af561381c124732ae32f8e73292477e6f76c61647e200f5641525d`
- kswapd-pair 失敗序列 `2709eb403e2b7fe59d827bdf68f9b93d18c5883ffd4650a31e6e274b3866dd2a`
- mix-anon 符合序列 `37562afb23f7cd2f12e2accfd06f55caca69b63c63c70a66e1273f23b2145e67`
- mix-file 符合序列 `c19f7512aae4609d54579349074d241c7944096f8e04ef8bd598d76a1ef5604d`
- mix-noswap 符合序列 `e0d297e8e9178110fdec9accf4500d42e8236dc81b4eb1ee9d3f85681bb6e5e7`
- mixed 符合序列 `8429f525c5b86a58283f761ee4226d1478bd08e7ecd6b0f3074414ad0b73d293`
- pressure 符合序列 `dacdc444f5048d39cb0c773c30f9d21edf1489397b8505061dab5838dc0d4ddf`
- quota-anon 符合序列 `d0e1e5cbfdcf89c7d38bffb5d79a34f6e250ba7ae283d45cad2a45344a1f57b0`
- quota-anon 符合序列 `1031f9cfd8ef4098b5ce13a3f18a2a1bc75896b9dcc937a5e2602c2c385276b8`
- quota-anon 符合序列 `1f9e75a3494adbe00897eb019897558d4f5e02e58fa3abe4a08f184e0a68a12e`
- quota-file 符合序列 `db24e9af68ede71d854ca1f9b7e7958953672dcd6ea2ae134682e74a8d5aa7f8`
- quota-file 符合序列 `efbb192b2ef48e0ba26af13f3debf1d940b8f26d6c89fd831c3e03e66f1abece`
- quota-file 失敗序列 `518c33321868c34ad22c00c7bdabae535c105afe7baab05ff47f6869b64b5688`
- quota-off 符合序列 `77b0d65747d8871e68624639754aeb874c5304b9bec9954ece359c4d5119c40a`
- quota-off 符合序列 `d0ba3c3a1922a22e3c6d0472e92c857ac02846ea5fadffa959833ac28c13a968`
- quota-off 失敗序列 `acd067d9881ca1ce5d3cb05083288a201d5f44fb19778cad2a5224b4ecf401da`
- small 符合序列 `99e8e3a77595948c55419658665482d35929be9ac2ae057fa744dd09887d621b`
- stream 符合序列 `b83b038d0d6eba0d4c663380a6a832645c98221e18de8e176af71edb220122d4`
- swap-pipe 符合序列 `0a678b8f002d9801bbd162a0f7361130111e320d1225fcc7857ed4129ba1e3a3`

- 99 映像 SHA-256 `2ff6cf8116e3f59eac18f825b302cffc27ef6e0c725b7afc86ce1f339c4bc103`
- mix-anon 符合序列 `02eba389587cc10b9e93bb0752c9a20bb4a6e1a618daa5d94c383c7a5d57bc0e`
- mix-file 符合序列 `f8c380cf543017f0595fa0106031c77589fff197688031971399ee3227b6d38b`
- mix-noswap 符合序列 `b94e3bc06bf3089160cc6d080d6e64f6d56393100ad723f0fdb1cb561a88f575`
- quota-anon 符合序列 `ddee248853fa94f6020e7d60528bf5dece110e9c15f2591166c90e41cfd09f04`
- quota-anon 符合序列 `a9bb76235000fcc60ac58fb36ec4f54e5d7bf9be99c766a6c16fe1b333f03d58`
- quota-anon 符合序列 `78aaf3356fa4c7c9e222476c92bef17e720bb1d81be3e5f8fd6061149c9c251f`
- quota-anon 符合序列 `b67e9d075f74f88b93bc5a580e6ada099d5d5da2187d1d26ed0dbb96f3bfbe24`
- quota-file 符合序列 `6c96da15882d33418e48d24a79edde0ec84ca17de0cb68426fde976bf598a325`
- quota-file 符合序列 `78dddf12cb51ad926b410a4dd6296970eafa44d4e97a011f3b473237d8c6671a`
- quota-file 符合序列 `8b656558fad771ba112e1eaed9e1f3bece58ba0986a59d9291583e7ce1fd4a85`
- quota-file 符合序列 `d2a5dd9a572be0fe3224edfc231267099f6d0860300daa35862f8b17887f6be6`
- quota-off 符合序列 `225d2e85a0b7443cfb30954edc2bc339b614530c40df95f9157cfe5d1b1f2485`
- quota-off 符合序列 `ce30a2518caeb2a095dea9e79543c511705ee8f7724af7545db5ab4c303bfc49`
- quota-off 符合序列 `16c6de5d8704cafd2cd6f27ecdc51064b804b209ecb9193014e4193cb23aee91`
- quota-off 符合序列 `4b8bfeea73da517ae8b2c15aaee748d9bcb5126c57d22542cbe5d989d99a0203`
- small 符合序列 `c8ae1a537291bdea4b82e0abac40503c7facdfea8a13c597ad72f23fbc542e0b`

### 獨立額度 daemon（100–102）

在隔離 guest 的目標群組外執行 `upager-quota --cgroup PATH --policy file|anon|balanced`，標準輸出接普通檔。匿名與檔案各用冷頁優先排序，平分時奇數餘頁歸匿名。每代輸出候選旗標、遮罩與整數表摘要，退役後列出核心各輪計數。離線重算兩份遮罩、513 對額度的摘要及各輪分配，對照 memory.stat、全機類別差分、駐留與全量讀回。測試控制器看到首次空閒更新後才降限，結束用 SIGTERM 停機。每代單票，通知後或約 1400 ms 退役再提名。排程及輸出阻塞可能延遲退役，沒有無縫接替保證。

100 三次均因核心未啟用 signalfd 而未進入選頁。101–102 改為非阻塞管線及 epoll，同時收到停止與額度通知時先停止。三策略各四次都通過，按匿名、檔案次序列出數量。

- 偏檔案每次六輪取 47、137，平分七輪取 192、187，兩者均無額外掃描。
- 偏匿名七輪取 286、96。三次另有原生掃描 96、128，實收 96、52，第三代已提交但未取用。另一次原生掃描及實收均為 64、96，僅兩代。無法據此歸因於補票時機。
- 三策略的預選匿名均只觀察到送出，預選檔案全部實收。72 份單欄位破壞副本均被拒絕。另以合成事件核對退役重試上限及停機優先序，未對真實核心注入錯誤。

- 100 映像 SHA-256 `2ff6cf8116e3f59eac18f825b302cffc27ef6e0c725b7afc86ce1f339c4bc103`
- qd-anon 失敗序列 `d25af3a8acdeb33f831041ed351af82b1f23fd3df6cc664289a0f611c6a7bd53`
- qd-balanced 失敗序列 `81414ca46c963225eb7d1012f8b3815630f5164a39640eacfe472cd27cc4328b`
- qd-file 失敗序列 `5a0106e549ec41330647cf18f2edf8b514eb2cd6ac30bbedd071111ab9614b56`

- 101 映像 SHA-256 `2ff6cf8116e3f59eac18f825b302cffc27ef6e0c725b7afc86ce1f339c4bc103`
- qd-anon 符合序列 `5a371960ed5f60f89963a031672b5209eb9fa1cfe70afbd6cfd1c13739d5fbc3`
- qd-balanced 符合序列 `d34649846ff61cda1d4177ccbda8cc05473d1debe71d2b216e59c0ca45676b27`
- qd-file 符合序列 `b8c71bce3e5f6f5bff95752fa79b3c9de2ae0edc7e82b9d75bd295dce755e7c0`

- 102 映像 SHA-256 `2ff6cf8116e3f59eac18f825b302cffc27ef6e0c725b7afc86ce1f339c4bc103`
- mix-file 符合序列 `8f8803192764ed5be899e6026eabfb24c11319526f05871b47e604d04718e33f`
- qd-anon 符合序列 `f605090f2df73b1e15fc268ae926a737344e13f58f2579d939f35bb5b4dea6f7`
- qd-anon 符合序列 `1ed22dde10156b0fded67ad2a9d34f449a90aa8eab27c80854529e8d9af2453b`
- qd-anon 符合序列 `ccab8d6856c303292563faaff66729d9299a918d440877e08feaa44b5df91dd9`
- qd-balanced 符合序列 `a9a37c28f377d2d43eb67a084c7fe0c71e4b5b7aa70c6112bb07b97455aed9f3`
- qd-balanced 符合序列 `7d3af3a2422c83935aceeb5c063253a1a01600a139d6c7cc5de819c8190d1408`
- qd-balanced 符合序列 `ef8c8aa9107d49a5c276aaafed2c04c6e66653302fe82286cf65739ced830a36`
- qd-file 符合序列 `3c86aef9a94d7c6e7e92889b8957b9079369f959ecfdfd32ed4857fcc17963da`
- qd-file 符合序列 `7584a1ca95f61230ec6c7d76f73203053d5ea3f0931cdafe520fc2063c288e49`
- qd-file 符合序列 `1886b712ae148fea9603355bd8b187884de3f98a6dd264a64afdd2d46ace78c0`
- quota-off 符合序列 `c69c53272f7112ed1448045cb2fd45252392a8382623479a1654608704a4e915`
- small 符合序列 `b452852ed1c6b98ddbcc1c8a90e01d9ab29c8b1b4db9dbfa8b04b8dffae8657b`

### 連續三窗初測（103，沿用單窗送出判準）

- 103 映像 SHA-256 `2ff6cf8116e3f59eac18f825b302cffc27ef6e0c725b7afc86ce1f339c4bc103`
- qd-series-anon 失敗序列 `6ec7e890cf82854d2a8ba885e882671abf0399a4f6566b5d4bbcabe6af9d2503`
- qd-series-balanced 失敗序列 `065346ae3ddd9faaf5962af1751661936b2f62657563057ec7d3829f0b70dea4`
- qd-series-file 失敗序列 `ac46579a50f3ddcc1279ad5d2a7669e1646b2e1b6748bb94c2ee555898aa11df`

同一負載休眠期間，外部 daemon 連續服務三次降限，每窗按上次實際用量少 128 頁，窗間回復無上限並等待新代。首版離線判準要求全部匿名取用都送出，三次均拒絕。核對後兩窗可見已有未映射乾淨 swap cache。按遮罩由小到大逐輪切出實取前綴，此類數量須等於匿名實收，其他取用須等於送出。首窗與獨立單窗維持全送出。另在各窗核對 PTE、pswpout、swapcached、兩類掃描實收與餘額，最後全量讀回。103 三份按新判準重播均符合，僅作探索，不算新開機。數量吻合仍無法證明個別頁的身分。

### 連續三窗重測（104）

新開機偏匿名及平分各 3/3，偏檔案 2/3 通過。偏檔案另一次第三窗及停機後的 swap PTE 都是 128，pswpout 只有 125，保留失敗。通過的八組各有額外原生掃描及實收，預選匿名實收分別為偏匿名 147–189、平分 136–156、偏檔案 37 頁。另五次單窗回歸均通過。窗間等待新代，未驗證不間斷施壓。

- 104 映像 SHA-256 `2ff6cf8116e3f59eac18f825b302cffc27ef6e0c725b7afc86ce1f339c4bc103`
- mix-anon 符合序列 `fb8bec39fb865dca7827c0bdb6e8773d084250b56d843db5aaa1e6efe8a2bf51`
- qd-anon 符合序列 `b98b7c1f28f9cc2b0e91298ecb1e4ebed393c7d0dc9f41b4e689a6c26af45f72`
- qd-balanced 符合序列 `b4027def72350a7b1e8d033ee7b38378f8e08c6e80f01d16fcba2a57e19f144f`
- qd-file 符合序列 `8126e45b27561fd02f73c1112d7f04e9ed452bb169bfb3a10a04e52442126866`
- qd-series-anon 符合序列 `ae5e15379849c26d62635747408802dae6c1a0479d5437e980e774cfaec5c5e5`
- qd-series-anon 符合序列 `f1ebf46337118f083d78fe819c3b849813400bee079c61f87baf03b4be56f020`
- qd-series-anon 符合序列 `bfd3db582f440187b81a657935c19164c12211a163eb2887106816e9fce301a4`
- qd-series-balanced 符合序列 `7fd77c78072de24b9ed2aabb23e4f1829c5615d0e7c40d54b2fc07138933f2af`
- qd-series-balanced 符合序列 `6ee339bbe4f52834e815257da8b4cf3d68aac0630b46b1fd9a5803336f4cb033`
- qd-series-balanced 符合序列 `11f9e22ddeecb7da89bfabc4328604e2fc5c900d1a157a51d6959eca0c8b7bf1`
- qd-series-file 失敗序列 `0c0e9ecad39facca797ab08bc77d4cf2b2ed420395a1d27ac8957b804e7a1ef5`
- qd-series-file 符合序列 `467f5c356372ae986af3511df7a27d5ab95fd37c7815fbf53262c03b5e10f7d1`
- qd-series-file 符合序列 `36e3e74c27d42ced0568eab140ce474ec430a9fe3e8149967d392d36d559e7cb`
- quota-anon 符合序列 `cc6044739cd409ff25e3232a5a949051b4d609b0875f55465bbe4864ab7606bf`

### 容許單類與整數捨入的 PLAN 初測（105）

- 105 映像 SHA-256 `3197eee48d23a92adf7429bfe869771b194edd77477b0eebed1216310f5a364d`
- qd-series-plan-anon 符合序列 `620b743f71ba6627c6431d3a3149f4f4d9ca0517303fe35564b0a2101ce6b223`
- qd-series-plan-balanced 符合序列 `f7ac8c1999a310adf33671f5302dc06dc14a5b07e04bd4240ba632cfeecece71`
- qd-series-plan-file 符合序列 `402d1a171f8db59c0daf91edd5fcef4aa13e9c6231d430ab0e1a7c91a3f5baf0`
- qd-series-plan-only 失敗序列 `14f699dd11f92b7d80815df5ae372afe6ce89df88cc04f5098ebdc59d854f0d7`

新 ioctl UP_PRE_BIND_PLAN 使用既有雙遮罩與逐輪帳格式。保留 SCAN_FRACT 原始兩類權重和兩個保護上限都正、總額 1–512、直接回收及 swap 等限制。若只有整數捨入使一類變零，daemon 仍可改配。每列可全分給一類，總和不變，不能超過各類上限或剩餘數量。雙零拒絕。任一列表耗盡即結束。舊 QUOTA 仍拒絕單類分配。

105 的 plan-file、plan-balanced、plan-anon 三窗符合。偏匿名兩輪由 0/1 改為 1/0。plan-only 在總額 1–384 全分給檔案，其餘拒絕。它第一窗分配並回收 184 個檔案頁，第二窗 PTE 48、pswpout 37，未通過。前代釋放後新代可在同次降限中重取引用，尚無因果證明。

### PLAN 通知後延遲補票（106–107）

daemon 收到 PLAN 退役通知並記帳後，以可被停機訊號中斷的 50 ms 等待降低同次施壓中再取引用的機會。此時間無法保證回收已結束。各策略三次開機，每次三窗，窗間都先等下一代。以下數字為每次三窗合計，依匿名、檔案順序。

- plan-file 取用 141、414，實收 39–42、414。plan-balanced 取用 387、375，實收 165、375。六次都無額外掃描或實收。
- plan-anon 取用 735、244，實收 198–200、244，另有原生掃描及實收 64、96。
- plan-only 預選只取檔案 449 並全部實收，每次各見一次一頁額度，另有原生掃描 48、47 和原生實收 0、47。政策只控制已接受輪次。
- 另三次 qd-blocked 設 swappiness 200，檔案原始權重為零。全部無接受輪次、無檔案掃描，原生匿名掃描 350–638。這是禁止改配的負對照。

106–107 共 21 次開機 29 案符合。另以 96 份變造副本驗證跨窗檢查，初版未拒絕虛高保護上限。補上休眠負載各類最大頁數按 priority 位移的上界後，96 份均拒絕。此檢查排除超出負載的上限，無法還原掃描當下的精確 LRU 長度。

- 106 映像 SHA-256 `3197eee48d23a92adf7429bfe869771b194edd77477b0eebed1216310f5a364d`
- qd-blocked 符合序列 `a7be05b380fc0837caf8c6fad12578314ac284a71db0d9d279cfdf7b8150e268`
- qd-series-plan-anon 符合序列 `e2bb7c42339ed2a421e6b88c5af997318f9b77858aee6683ea3a56ade01a53ab`
- qd-series-plan-balanced 符合序列 `b6e5c33ae1eba013cd3a85823256c41049e5dd9010f72699d2f9eba699351f4a`
- qd-series-plan-file 符合序列 `467f5a772909dfc8db92a30f09c1b1da18d9576376049a4f744680643058ba84`
- qd-series-plan-only 符合序列 `7233646455b410dff8444e8a7cdd0e8b1d489202c5d6bf18ed9c9e39650f8aa3`

- 107 映像 SHA-256 `3197eee48d23a92adf7429bfe869771b194edd77477b0eebed1216310f5a364d`
- mix-noswap 符合序列 `d55b272185f32e94825d519fe1f55b0a625500753c816e1144ab60f491d7237b`
- qd-blocked 符合序列 `03419a1ac06f620bd729d31e75877bd5e0a968b1c125eb1073bde36c0b3ef2bc`
- qd-blocked 符合序列 `bd2c062bc81f55d88c88f25bf9f930c697c947fad4a3fc2906555a226499c355`
- qd-series-balanced 符合序列 `8edbebe0d9f6867bb05ecd16b9f9e457c79b0370c1eaef88d7953ea1631dd5fb`
- qd-series-plan-anon 符合序列 `9fc2850b3d656e5c07a350390d7d7b5ca3bb8069726fd81714bb10e430512992`
- qd-series-plan-anon 符合序列 `a80f9a82e818a5d3bb89442d4d067820f403583e4db785c78272ffa27719663a`
- qd-series-plan-balanced 符合序列 `2ca4cbf9945bced5786c9a9ea25e90488e56e3117bb62b72dafa13b16186c9dd`
- qd-series-plan-balanced 符合序列 `16d72f40c7a9225889c00d898d414833578740b54f1e82c85348d2d09c02002a`
- qd-series-plan-file 符合序列 `2d10994e4b92a1ffac1f110f5a7e4647aba42866d536e610cce1410bd5c83953`
- qd-series-plan-file 符合序列 `850e6428e8e8faece6c28bf7482875a029851b1c0ab0b2401ccd34d569035736`
- qd-series-plan-only 符合序列 `2148ddf95397dcf2a6ff4c68eb20ef5f801f8f245265af8160d4ccc70b3c3048`
- qd-series-plan-only 符合序列 `48812a16e0962e0b2864319c20b40aeac251abb3b3aede055655ccd8f718f312`
- quota-anon 符合序列 `f2436db8b6c55962ffa0845e2e9ca173fdb3af8e7c84c89a59d3613f9faefe03`
- quota-file 符合序列 `869b00ca3a65f1b15f4057e33ae38dff4b6ab81ec22ecd3b27538cf3ce2e4366`
- quota-off 符合序列 `f9c18b2d96256c5c130b1092da0e3d8b03a23fef6749121ffc4e57fe7c54184b`
- small 符合序列 `9e3b1743d805a8ef6286a7c9002bb0155810871da86a277090904b86dc51b064`

### 無窗間同步的四次連降（108–109）

外部 daemon 空閒刷新一次後，按每次 memory.current 再降 128 頁，四次寫入之間不恢復上限、不等補票或 I/O 空閒，也不輸出序列。最後恢復無上限並核對整段。記錄每次寫入的單調時鐘起迄及限額，只把回收量歸入整段。

108 四次因輸出將換行寫成可見字元而拒絕。109 修正輸出後，四種策略各兩次通過。從第一次寫入到最後一次返回約 12.29–14.69 ms，短於 50 ms 補票等待。整段均僅第二代有取用。

| PLAN 策略 | 接受輪次 | 預選取用 | 原生掃描 | 預選實收 | 原生實收 |
|---|---:|---:|---:|---:|---:|
| 偏檔案 | 17 | 458 | 286 | 341 | 286 |
| 平分 | 13 | 569 | 543 | 280 | 543 |
| 偏匿名 | 7 | 382 | 738 | 96 | 738 |
| 只選檔案 | 11 | 272 | 840 | 272 | 552 |

各策略兩次計數相同。當前證據無法區分終止是容量不足、保護上限或其他不可接受的條件，下一步獨立增加候選容量。

- 108 映像 SHA-256 `3197eee48d23a92adf7429bfe869771b194edd77477b0eebed1216310f5a364d`
- qd-burst-plan-anon 失敗序列 `7d110c722e0b47d3f8d59d22b0f7cf0c2300c1cdf15f00470fde3ba1ba077321`
- qd-burst-plan-balanced 失敗序列 `0f80d1d44211f3f5fcbf5ed637ee4a91ac03ae7209555636c1237c3ec3a2e606`
- qd-burst-plan-file 失敗序列 `5f82ffe83d60cc3ce0b5060456c5371bc788087780ec582c9c427ac2c3d801b0`
- qd-burst-plan-only 失敗序列 `87764be0a4253f8a1ae5665c5bf0edcd1aeeea8fe896ba036d4605d08784b8ad`

- 109 映像 SHA-256 `3197eee48d23a92adf7429bfe869771b194edd77477b0eebed1216310f5a364d`
- qd-burst-plan-anon 符合序列 `e645beaededce6e80316d0d5fc7f0f3f174bceea46f0c7b998bb7adfbfb30644`
- qd-burst-plan-anon 符合序列 `560bbc63dc282a9f8b702f0c72c74caf086eb6b41afbe3b08c5a1c73bf47e618`
- qd-burst-plan-balanced 符合序列 `17f1bd8169bfb41fd43ac71a42300065ec7e750ebd12008443d791e8bef1effb`
- qd-burst-plan-balanced 符合序列 `13e4fc129c7df3fec628c171d530623f5588842780229c4b36c49a0e546a3a92`
- qd-burst-plan-file 符合序列 `556a0070ff7552af455444902e7bf6cf8e5d1bfa69efc3a4427c030b39f01c46`
- qd-burst-plan-file 符合序列 `badb06c9c637d9c184724282a843a9d4d7ee2d589c95110e8890e44902e4b7de`
- qd-burst-plan-only 符合序列 `9b290b51fafc40d48485fb5bbc86b0c61f0bff18f858426ada5c799804c474c7`
- qd-burst-plan-only 符合序列 `6df4bef59b8fd8d5dabd2a8e454f908fb5ad7441fae40e397b30d0d8373c9f35`

### 同核心擴大預選清單（110–111）

UP_PRE_BIND_WIDE 每類給四個 512 槽候選窗，各窗按冷頁優先獨立選 384 頁。逐窗核對序號、旗標與遮罩，各類按窗及槽位順序合併。每類最多 1536 個已選引用，仍限制 512 頁總額與 64 輪。單次綁定暫持最多 4096 個候選引用，增大清單也增加鎖內走訪及未使用引用，未量測這項成本。

110 三策略初測均通過。111 同一核心以正反次序交錯測三策略兩種容量，每次獨立開機連降四次。下表為每次開機整段頁數。各容量的降限從各自當下用量計算，總掃描量可不同。

| 策略 | 每類 384 頁額外掃描 | 每類 1536 頁額外掃描 | 擴大後預選匿名送出 | 擴大後預選檔案實收 |
|---|---:|---:|---:|---:|
| 偏檔案 | 286 | 0 | 189 | 554 |
| 平分 | 543–545 | 0 | 807 | 789 |
| 偏匿名 | 738–804 | 384 | 1420 | 472 |

兩次寬清單負對照各拒絕 26 次錯誤寫入，含短回覆、各窗錯序與少選或多選、額度和錯誤。全零回覆立即釋放，退役未用 3072。檔案權重為零時未接管。即使無額外 inactive 掃描，活躍頁降級仍由核心決定。

- 110 映像 SHA-256 `b801b0cddc3a9b8abaf4319ffbd017a84bd2f199d407e337fabfdb208a96d173`
- qd-burst-wide-anon 符合序列 `7b4e51537d23543d3cdaac341b4fe72e032d8aaa4a1592442b3b0b90922582a2`
- qd-burst-wide-balanced 符合序列 `fa15d794e6fa75d9c49949165e203b0c9f7eab97f2dc48177c4b22fea3438429`
- qd-burst-wide-file 符合序列 `68ef41e4d53075ac284afc618b713c53cc9f87af73a48c17c11f768e9ba271a6`

- 111 映像 SHA-256 `b801b0cddc3a9b8abaf4319ffbd017a84bd2f199d407e337fabfdb208a96d173`
- mix-file 符合序列 `80a98778438c7d4543eb923fdb4ebdaed02b3830550bab050dfcce899464eca9`
- qd-burst-plan-anon 符合序列 `05a430345321a28c3bb650fbe61ac9ae93016dfcbf497ea12c6444a3ed31fe7d`
- qd-burst-plan-anon 符合序列 `8c5414484b50b4a015afee5999b6ea60040d0f692bc9c25060abeebf84ed97bb`
- qd-burst-plan-balanced 符合序列 `5bdd1b184e495dd9077c03b3b63eb8fcee11cd3d65bd4084607dade2fb8b244f`
- qd-burst-plan-balanced 符合序列 `ce36fc72f08c1e6ce2ad6ef7d2b496dd0b41394b5c921d1173f1dc7277972060`
- qd-burst-plan-file 符合序列 `8d273fd1931be3aac35bf96c8b3f97f709904654b66d37abfeb80965c754a30a`
- qd-burst-plan-file 符合序列 `8cf0e9d8ff1ef992a7ccb328ac4926e0397fe35fdab12343b127ab238dc64b1e`
- qd-burst-wide-anon 符合序列 `dc8c7960f959227701829b30b3f0b7340eb309a5977eb49f60b25193225dbaaa`
- qd-burst-wide-anon 符合序列 `e26cb6408f3a077f106bafad120fb696c6bd6d73d9951941268caa2cd4337b39`
- qd-burst-wide-balanced 符合序列 `4cd4fc3015679279d721d3fd433424224aa109b7d9ac8e9018d79e456006d0da`
- qd-burst-wide-balanced 符合序列 `fb057493f2f8e9786da8bd7906d6c33e22e1dcce19fdd90ce83795d48ce124fe`
- qd-burst-wide-file 符合序列 `ba0e1085bc1f784fb3a23bea96701e9e029aaf08716c439c668a4b8a6d238175`
- qd-burst-wide-file 符合序列 `50327d0478416fae92f9ca4a7c5b4466a7321a04bcacc720fd1a5fb3b68ef0fd`
- qd-wide-guard 符合序列 `38ff684ce007dd5a38616ecb3515a0719998b936759a8b872e881debbf1b01d7`
- qd-wide-guard 符合序列 `fa00037b9a0c0fe9a12bf6d106980c481c9994fd014bec0d18f5028fe84540e5`
- quota-off 符合序列 `7727bee6db0db7553086623d700a4e7fdf353299f83b19b73c4dc84e329a6f2f`
- small 符合序列 `18470dd74d663bfa48b8c98ccd7520b0bc21dd3ccd402c3a76edca64315d9bfb`

### 三類聯合額度初測（112）

- 112 映像 SHA-256 `5a412ae879a82d622652dee60599e57ba3f6aa6acdad29bb3c03fa2f38173f97`
- qd-burst-tri-full 失敗序列 `c2d680efc9f47a6b7f6308df6fed433f870a74e5cafaa11cd582447603edaccc`
- qd-burst-tri-half 失敗序列 `ddbb325fd9873ad85c32f919fa0b9238b36fd897e543fcaa254edc2ed85329e9`

UP_PRE_BIND_TRI 在 WIDE 後加四個活躍檔案窗。三類各選 1536，總候選最多 6144，核心在同一輪保留三份清單。非活躍額度沿用偏檔案策略。只有核心允許降級時，使用者空間可對原活躍檔案額度 B 提交 ceil(B/2) 至 B 的整數，最高 512。核心在按 32 頁分段及比例縮減前套用一次，仍檢查 LRU 身分、引用及可回收性。降級只計入 refill、deactivate，未列為實收。

112 初次全額與半額各在第一輪少隔離一頁，分別為 762/763 與 398/399。核心可在兩個非活躍額度為零時先走原生降級路徑。未證實失效的是同一頁。

### 活躍檔案尾端保留（113–114）

daemon 略過第一個活躍窗的前 64 槽，再從其餘 448 槽選 384。檢查器獨立核對 12 份遮罩和兩張表摘要。合成測試同步檢查保留區全零與其餘區域的冷頁優先，保持實取、隔離、降級三項相等的 guest 門檻。

每種模式各三次開機、每次四次連降。全額 763 頁均降級，另有 4 頁其他降級，預選匿名送出 189、檔案實收 554。半額每輪向上取整，原始合計 790、指派與完成 398，另有 4 頁其他降級，匿名送出 171、檔案實收 535。兩組均無額外非活躍掃描或實收。額度改變會影響後續 LRU 長度，不應把兩組視為相同的逐輪輸入。

兩次負對照各拒絕短回覆、末窗錯序和少選、三組降級額度錯誤與舊版退役 ioctl，並核對 4608 頁未用及重複退役結果相同。另在 daemon 提交後禁止 swap，三類均無取用，原生各收 191 個檔案頁。

113–114 共 17 次開機 25 案符合。從六次聯合測試各製作 12 份變造副本，涉及時間、限額、降級、序號及遮罩輸入，72 份均拒絕。

- 113 映像 SHA-256 `5a412ae879a82d622652dee60599e57ba3f6aa6acdad29bb3c03fa2f38173f97`
- qd-burst-tri-full 符合序列 `04b2f7b0f70483d62de85b61b0be6187cab927cb15ee70a0b031c12f88ffb963`
- qd-burst-tri-full 符合序列 `07d32a91e8465a3642b2ec0112480744079609b59537f7154fe92ce7d58a8ffd`
- qd-burst-tri-half 符合序列 `27cc750e34d47a1814eab7938647adb783bc8bfe09580206864431e485b229c8`
- qd-burst-tri-half 符合序列 `33f7bf463348aee8aa2d3a866f1a8c6e2a41bedee6fe2adf7e00ab3e274843da`

- 114 映像 SHA-256 `5a412ae879a82d622652dee60599e57ba3f6aa6acdad29bb3c03fa2f38173f97`
- hot-daemon 符合序列 `2cbaab12850a72705eec266c39c7c2a50ac597469b485bb2df1d22191ea274a4`
- mix-file 符合序列 `6b390953c41739eb227c0c701fd7e358142614d95e6c16c449e214215bd9edd4`
- qd-blocked 符合序列 `584402f2b6a128a0d8e63df454f8bd4292a40c8fc213cf41d17edfcddbd412a6`
- qd-burst-tri-full 符合序列 `759709b4536c6a941e8982d5c80dba7bcb7da8a67b3f58b8ece339681265e3e4`
- qd-burst-tri-half 符合序列 `ae616d68313db90d1d71d4d207ae107b4f10801b361d2168da2df118678a70ea`
- qd-burst-wide-anon 符合序列 `a4289f3eb93945775115d0feda57548038d5249a9befd82ad91c7f3bdff9bca6`
- qd-burst-wide-balanced 符合序列 `d541d774d334273e559936b61f8fe62227b4a2cb2f09bd2e6b0cb840210e3bc9`
- qd-burst-wide-file 符合序列 `ec3727ac49ebd8f5232e5a2ad2b9abd342cbd1e84637fcd06ecd59ff141691ec`
- qd-tri-guard 符合序列 `5b6e0adb5909f6062b1927436b503aaf3eaf2a4958a5fee63af01c6e60ca6f5d`
- qd-tri-guard 符合序列 `86fb78e5c54c3ba04b92b16d9a3d006d0598105bec25b757ab98cf0d2ab30f2d`
- qd-wide-guard 符合序列 `a5d27bc5150f0ca6e7abe7dd4022f172527c08239a4a78a754415cf5c1342841`
- quota-off 符合序列 `00bd658237082a7ec33cacf6bfb3c0af4910adde24003b9979d2b89e89fb820c`
- small 符合序列 `dff103f62ee2549dbb6f2f6a6ef481962a4faa378beb4d95be4a8774f29702bf`

### 僅有活躍檔案額度的輪次（115–116）

UP_PRE_BIND_EARLY 沿用三類格式。在兩個非活躍目標都為零時，若活躍檔案額度為正、允許降級、兩類原始權重都正且符合原有直接回收與 swap 條件，可取活躍清單。非活躍目標保持零。停用 swap 的兩次負對照均無三類取用。

全額 tri-early 與半額 tri-light 各三次四連降，均出現四輪只降級一頁的紀錄。總計每次全額 767，半額 794 取 402。活動清單指派、取用、隔離、降級相等。檔案實收分別為 554、535，匿名分別送出 189、171，無匿名實收。額外非活躍掃描、實收、refill 和 deactivate 的差額均為零。同一核心反向重測原 tri-full、tri-half 各兩次，皆另有 4 頁降級。此處只說明固定負載與該次整段對帳，仍有核心決定初始預算、觸發及安全檢查。

原始額度 1 改為 2 後，半額取整相同，僅用額度表無法識別。休眠負載沒有新增的活躍檔案頁，兩類權重都正時，正的檔案分配嚴格小於依優先級位移的類別上限。檢查器加驗此界後，六次開機共 42 份變造副本均被拒絕。

- 115 映像 SHA-256 `94a776b0eba57683fe463c5284bdf06071c10a024d7ab69d3ce0a50df8934cd9`
- qd-burst-tri-early 符合序列 `3197f879aa935ec97c8b76e3d96a01eabfb4a0b757aad22cdaabf10ac254e723`
- qd-burst-tri-light 符合序列 `833745f5103e4c128c542bd3b77736c58c9763982cc820d23a1512cb5cba67c3`

- 116 映像 SHA-256 `94a776b0eba57683fe463c5284bdf06071c10a024d7ab69d3ce0a50df8934cd9`
- hot-daemon 符合序列 `e5580b74614a462a67c81bb9f2e1d92c2ccaa857925eb2a803a9c74e7f71f552`
- qd-burst-tri-early 符合序列 `4d2178b8d5b47fda81acfce0a2cc89a9f1a8d70f612eaaaa50aee26751ecdfed`
- qd-burst-tri-early 符合序列 `d87387b12f9e4e62c710385b8d18d6eebf81dfec3ef9367ce1c7c7bb2981bc36`
- qd-burst-tri-full 符合序列 `c83d9cd8ec1eaea45e14f26624f9e6b6b8d28a7e2df6c6bc5e952e97cd060e4b`
- qd-burst-tri-full 符合序列 `d6eed0de02905c847f9d6454f9906c8fb1c7e1483e4b8e110519f89b31593482`
- qd-burst-tri-half 符合序列 `153027180682cabed808c1c9e75f83c7f7c9e042569d3ef19fbffe823ca9a946`
- qd-burst-tri-half 符合序列 `9e43ba1f01ca0c391c34e4fad6bf251eefb393c9b4323d2bf33b7c203c4dfbc4`
- qd-burst-tri-light 符合序列 `1f9763246b1e40878b8cc60ef07905ab92b30a4f965ae08950d659f83f7b9a27`
- qd-burst-tri-light 符合序列 `af8059ae71d9fb1ccccc0b41ea301b661398f4e75ce869e5c1d72ee04f432929`
- qd-burst-wide-file 符合序列 `b651360a2223b7b36715f05fb502e45c0ba5aef85262a73ff49383f3b6c8cae8`
- qd-early-guard 符合序列 `86311d5c423cfe28a8e129971fdbbf72154ccc85fb0b2bb27f158808cb371b05`
- qd-early-guard 符合序列 `a2be22f18367c0b3a117bf693210313b656c8565325e712cfcde60e911ccfdcd`
- qd-tri-guard 符合序列 `75d27650c796b0f51636948791b3c0716f9322a8d3fe52b016ad80809b1779ea`
- qd-wide-guard 符合序列 `a418480931e8d3fd0b1bae2f36c3c0bd6d765d3f0805e8bd07eb2660c9d8fc6d`
- quota-off 符合序列 `27e9c64d9adce7257ef770da659d2e41a3caa70f424683de07a1956b3dc21c09`
- small 符合序列 `03badc9e5ab402b022efab8e091a1b514e346e87b77aeee22e3b3d96fe70c65d`

### 使用者空間決定非活躍總掃描量（117–118）

UP_PRE_BIND_BUDGET 在 EARLY 的同一格式允許每個非零原始額度 B 提交合計 ceil(B/2) 至 B 的整數對，雙零仍為拒絕。零額度不能新增非活躍掃描。每類保護上限、核心進度與安全判斷不變。活躍檔案額度獨立取半，無活躍匿名負載。三種策略各三次四連降，含反序對照。下列頁數在每組的三次開機相同。

| 非活躍策略 | 接受輪次 | 原額度合計 | 實掃 | 匿名送出 | 檔案實收 | 降級 | 四次降限毫秒範圍 |
|---|---:|---:|---:|---:|---:|---:|---:|
| tri-light 全額 | 28 | 706 | 706 | 171 | 535 | 402 | 7.82–13.79 |
| tri-trim 四分之三向上取整 | 32 | 1471 | 1114 | 279 | 835 | 782 | 14.00–14.40 |
| tri-slim 半額向上取整 | 32 | 1520 | 768 | 189 | 579 | 781 | 11.85–16.37 |

三組清單外的掃描、實收、降級差額皆零。兩種縮額策略反而各多四輪，且整段實掃都比全額高。每次從當下用量再降 128 頁，實收超過要求會改變下一次限額。這裡無法推論固定工作量的吞吐優勢。另兩次停用 swap 對照，各拒絕十項錯誤操作，含非活躍總額零處增額、低於一半與超出上限。

- 117 映像 SHA-256 `4922a32383ef6d8ec77b6e23687d5c765ec709f2ed0ea672b21c811c218d5b5c`
- qd-burst-tri-light 符合序列 `0b3ab5c306e50973364292bc86640eb6ac59254ee6a2400d1f3085e53ddc43d1`
- qd-burst-tri-slim 符合序列 `8adec9e6dd0ceccaf6dd0af93777606975d0e5c733c61d61121aba8ebbf20bff`
- qd-burst-tri-trim 符合序列 `901893d4b8960f44688c48a3b2ff7c3bb4ded4f0faf538f4b44474044772aab4`

- 118 映像 SHA-256 `4922a32383ef6d8ec77b6e23687d5c765ec709f2ed0ea672b21c811c218d5b5c`
- qd-blocked 符合序列 `300c3d88def6bf52b2e8a3267a03c6a404b6cf066140f3edd4824b8b4a509863`
- qd-budget-guard 符合序列 `65e1e3b5baaca7667bd88dc4971b616c267d810827d4c0520cbfbf7b5933c562`
- qd-budget-guard 符合序列 `e28a5a0ac3b0de43cef1a61ffaf2bed0fb2bda09ab5e26cfc858c63781d39562`
- qd-burst-tri-early 符合序列 `a6c87da0462780e865d2d2e4e44757a60ceda5b116ad3338675abe80662b388a`
- qd-burst-tri-full 符合序列 `67bf3748d287edb1abdc023fe69834ce0bda92a2a58172d2363cc9b5d1a9630a`
- qd-burst-tri-light 符合序列 `5e343f6f1c5f843d950333f3d4dac16ee1b576febc737b39fe99133f0bb21d4f`
- qd-burst-tri-light 符合序列 `956bac9a29f044ab5437d9893a30b091de281832804a50dbcb3e448f9cd961be`
- qd-burst-tri-slim 符合序列 `83a15ef1680ddb79c0cb6877e39da69a17807c1a1b60b62a6b37b2f73ccabfae`
- qd-burst-tri-slim 符合序列 `e20c258b3bf0fb7222f7312a9f44f5025dff6e707eb794b99a8aa0906337132b`
- qd-burst-tri-trim 符合序列 `0f0198ef161657635759080b3375316d1bdb5b3283470545c71d5c8b8e980547`
- qd-burst-tri-trim 符合序列 `1c2f7844befa5be9ae6dfa1dfa803863e78d5ecd130096372884c3cab5573ce5`
- qd-early-guard 符合序列 `aab942ea5eefac8095f19108fb6bead94bfae9a1543b83553d59bb98044859a0`
- qd-wide-guard 符合序列 `a126325019f8778e08f444ee6610c198ab7f190e9c0a85fddf3e8735b8235b79`
- quota-off 符合序列 `166aa326bd11947f78c80fba6369a52e58d50ea604773b287f8775f83b883049`
- small 符合序列 `91f6a4db5e22e86b1ac75e64c6fb7bd78b1b85048a5e304d79fd24385ffcefeb`

### 四類頁面聯合預選（119–120）

單節點 classic LRU，四次連降 memory.max。使用者空間為非活躍匿名、非活躍檔案、活躍檔案及活躍匿名各交四窗，每窗 512 選 384。活躍匿名由串列另一端取樣，減少與原生尾端老化重疊。活躍檔案與活躍匿名首窗各跳過 64 個位置。壓力後逐位元組核對兩類資料。

各三次開機，全額活躍匿名降級 341/341，半額 181/350（逐輪向上取整）。兩者活躍檔案均為 402/794。全額取用非活躍匿名 192、實收檔案 577，半額為 190、571，匿名實收均零。無帳外非活躍掃描或實收。兩者仍各有 1024 頁額外的活躍匿名減量，與 refill 及 deactivate 差額一致。此處無法將差額逐筆歸因。另兩次防護測試覆蓋拒收、逾期、重送及提交後停用 swap，後者均由原生路徑收回 191 檔案頁。僅為隔離診斷。

- 119 映像 SHA-256 `d78a6653bd40356355e36a1d5777587298ba437f722ea0cd48804dacda8e4146`
- qd-burst-quad-full 符合序列 `15ebf24cf0be3693e8185c404051886eb776cc2cd374babf0a88c9d3b0fd119c`
- qd-burst-quad-half 符合序列 `3d123ca05b81c944f50ab1a6affaaa830852a7f6532d45903e7c4c0417d3537a`

- 120 映像 SHA-256 `d78a6653bd40356355e36a1d5777587298ba437f722ea0cd48804dacda8e4146`
- hot-daemon 符合序列 `13b6f4875f3ebffb9ea6cef475e4275c273248051dd1d6b29c40f567f37bc582`
- kswapd-handoff 符合序列 `93b5f33e933406076d6ae6f5c6250d0cb00968ef6218e7c0450e3ac7394b7ce9`
- qd-burst-quad-full 符合序列 `8f721319acdf1a717c56a3a2366bbe71f00db9c7f20f8777f65f1f87201ad118`
- qd-burst-quad-full 符合序列 `337481ffe4d532e0f673b195d04c1d04650374778f9b6cb524c1de943c501ef8`
- qd-burst-quad-half 符合序列 `5c6cb692c46ca728f074208177977b63eb029c5691ec2ab26b4adc95dd681da8`
- qd-burst-quad-half 符合序列 `066a374f262efbccb891644c5595273cfeb7221584e2a4dae404b920ae8f6b3d`
- qd-burst-tri-light 符合序列 `61fc6265ab346d75deaeb4f4c2b448862a5429291fbdac0ebd3ea9dba5db3bdd`
- qd-burst-tri-trim 符合序列 `fe20b827cacbf2bccc0730e5541f36c39406789337bb1bb9eb228b7ad36efe87`
- qd-burst-wide-balanced 符合序列 `326e3693dce57771342a84b5bc01d942a01be8929eede57abed92178211e3cba`
- qd-quad-guard 符合序列 `61bb0accdd67bd03cd4510e39d4d4b71680b2e079b65719d56bfddef1ff53fde`
- qd-quad-guard 符合序列 `df4b1d9340ad94f7e93c879a533b7061eabbb8ce00f0710511c172b922dbfb6b`
- quota-off 符合序列 `a67421997ae2490bae5b885104ebbe8fbbf361746968c737dccc63ebf80aee89`
- small 符合序列 `d61541b3e0f107465a3095e3db5eecd4510dbd8d71a3ff99e57d29f5e1ded24f`
- swap-hot 符合序列 `a8eb1520d1b4f9642e9cea769c06e6c213cb8b6be721aa4c8b201a16f980c929`

### 迴圈外活躍匿名降級（121–122）

新增 TAIL 綁定及退役命令，沿用四類清單及使用者空間額度表。原生判斷需要平衡時，先前迴圈的引用已釋放，重新嘗試取得同一目標的有效票，使用索引 32 的活躍匿名額度。競爭、逾期或餘量不足沿用原生處理。每代另列呼叫次數、原額、分配、取用、隔離及降級合計，無法重建每次呼叫的時間順序。

四次連降，全額與半額各三次均有 32 次平衡機會。全額迴圈內 341、外 1024，合計降級 1365。半額迴圈內 194、外 512，合計降級 706。兩者均降級 402 活躍檔案頁。全額匿名送出 192、檔案實收 577，半額分別為 185、554。匿名實收均零。檢查器要求隔離及降級與取用一致，整段 refill、deactivate、分型掃描和實收無額外差額。相同核心的 QUAD 對照各一次仍有 1024 頁額外匿名降級。

兩次 TAIL 防護測試均拒收七種錯誤，含誤用 QUAD 退役命令。逾期時四類共釋放 6144 個未用候選，重讀一致。另一次提名後停用 swap，平衡呼叫與票內掃描均零，原生掃描及收回 191 頁檔案。這組診斷限單節點、單目標、直接壓力。短窗結果無法涵蓋換票空窗、背景回收或其他回收分支。

- 121 映像 SHA-256 `40f598f0f472c3a8f34ee8c26ac4aac35cc66d978465eeeca6c72f7123336a58`
- qd-burst-tail-full 符合序列 `233f871e2476019a433fc6f75d25ffcdd565d1324d568f2b055b1d8f9c25bd07`
- qd-burst-tail-half 符合序列 `7f05f15bba6a0192799fc4c1f5cc9ed022f2f2dd53e529c7ecbf957808d928de`

- 122 映像 SHA-256 `40f598f0f472c3a8f34ee8c26ac4aac35cc66d978465eeeca6c72f7123336a58`
- qd-burst-quad-full 符合序列 `d11b2ac9caaeca52180c0c2a71f67723ce71ca420519f3ea5baeeb404d3c3221`
- qd-burst-quad-half 符合序列 `bc06413a21688980396f3679a1b2c42a8613080b4ac4f4c472d7bfcfb1609d2b`
- qd-burst-tail-full 符合序列 `df3cd6b44808edc10fc6fca27e752327bc359d935b88e5339b0542a5165c65d5`
- qd-burst-tail-full 符合序列 `3d05626cae0a48ff52228ad2769df8acbdb149016fde0b6c903a6f72a416d9dd`
- qd-burst-tail-half 符合序列 `3c08a5365a82130ccbe8594d416fa7f0f674333d8ee1e4c1e0bef4bd953700fa`
- qd-burst-tail-half 符合序列 `bd8784d0ad0a5ac796560b7320fe53c465311ae1b6619fa8e69dccfab4a07bf2`
- qd-burst-tri-light 符合序列 `5ccda41632e71c70ba7e49f40f995ae1b6b832580ed097756c531e45039049e1`
- qd-quad-guard 符合序列 `857c1c8133f0b32333badfacf3641c7de2ae60cb814b33a1a661a5ff7885c6c1`
- qd-tail-guard 符合序列 `585415a5ad45d8bc9b1dd3d0d4626f0a4de8cccec82da49419d5c199d3caf768`
- qd-tail-guard 符合序列 `35bb841b28f561b75b4ba803c3a0d783edc5f682f253d272c23bbe3a1b77c62c`
- quota-off 符合序列 `26b940249b529c033e1fdd980bc218c9daedbcbaca9483715a3f0b78fa37d75d`
- small 符合序列 `53a0fc9726a7cc45816533f18d0c882ecfd3ca1f30d2a895b7ffd955f38a609d`
- swap-hot 符合序列 `8fb0e5da00da528c7d6a63cbd4afd7226470653eaccaec75bd23b75d77636ad6`

### 固定間隔跨代降限（123–124）

等待第一代閒置退役及第二代提交後，每 220 ms 依絕對單調時間寫 memory.max，共 24 次，每次從前次實際用量減 32 頁。中間不讀 daemon 日誌、不解除限制。整段約 5.06 秒。只有實取非活躍頁的輪次列入跨越 64 輪的門檻，單代最多 64 列，另驗退役原因、無溢位、額度與冷頁遮罩、匿名送出與交換快取實收、資料讀回與整段差額。

兩種負載各三次獨立開機。三類每次跨四個工作代實取 35、24、28、17 輪，另有 24 輪只降級。匿名取 283 實收 128，檔案取 944 全收。四類半額每次 34、24、28、16 輪，另有 24 輪只降級。匿名取 328，兩次收 142、一次收 144，檔案取 980 全收。活躍匿名降級 1957，含 108 次迴圈外操作合計 1728 頁。六次掃描、實收及降級帳外差額皆零。工作代前三次依計時器退役、最後一次由停止訊號結束。

計時器換票與降限不保證重疊，無法推論連續覆蓋或零時間空窗。未測單代超過 64 列、斷線或配置更動。兩種負載的匿名初始分布不同，不能直接比較效能。

- 123 映像 SHA-256 `40f598f0f472c3a8f34ee8c26ac4aac35cc66d978465eeeca6c72f7123336a58`
- qd-long-tri-light 符合序列 `f1d7485dd490a3dd1c78e1ea0b6e3f06dd3895cde916d29c8ec56e604d8790ed`

- 124 映像 SHA-256 `40f598f0f472c3a8f34ee8c26ac4aac35cc66d978465eeeca6c72f7123336a58`
- qd-long-tail-half 符合序列 `90c6320f7c703250b562c901acb047d0ed9c506a4405a3d03b70aab14c4cd674`
- qd-long-tail-half 符合序列 `e8f803f80488092f92074c7812b3298301f7f3597557f52392bd269393e7aa74`
- qd-long-tail-half 符合序列 `fd9516a367a1834486cf4d7cd568d481999caee3a0a0df14b7c3bd561dea8ac2`
- qd-long-tri-light 符合序列 `792d08ebc428cb23cdf65c1cff4ab8664601a28a5e4ea04eedd70934dc4d52a7`
- qd-long-tri-light 符合序列 `4f6af1b854a9ae0336275e0d7353f8d4972da77d5e0c0435802fa49a47cab0e9`

### 四類 writer 斷線後重綁（125–126）

舊 writer 子行程獨占 selection fd，提交後自行暫停。控制端確認相同目標再次綁定得到 EBUSY，送 SIGKILL 並核對退出狀態，再重新綁定。前後各 16 窗序號範圍起點為 1 與 17。只共享回覆位元組，原封重送得到 ESTALE，僅更新序號就可提交。無消費退役四類共餘 6144 頁。接著啟動獨立半額 daemon，核對第三段序號不重疊，執行四連降。

125 首次 guest 正常結束，檢查器未把 restart 歸入四連降，錯認策略名稱而拒收。修正後原序列可重讀，另以 126 三次重開機驗證。三次都匿名取 185、檔案實收 554，降級活躍匿名 706、檔案 402，無額外掃描、實收或降級。此處終止的是測試 writer，退出時尚未施壓，不能據此推論在途回收或共享 fd 的關閉行為。

- 125 映像 SHA-256 `40f598f0f472c3a8f34ee8c26ac4aac35cc66d978465eeeca6c72f7123336a58`
- qd-restart 原拒收、修正後重讀符合序列 `4ea4c4d28564890907de9891c05c1259e6a0fa340f2d340191512ec61ae090f0`

- 126 映像 SHA-256 `40f598f0f472c3a8f34ee8c26ac4aac35cc66d978465eeeca6c72f7123336a58`
- qd-burst-tail-half 符合序列 `ff596250b85b16d817004ff13912473440e67a305746cdcf89685273bdd97cdc`
- qd-restart 符合序列 `5a666d50c939890b409794ef78ef28efba33fcb856ed4204277aef32426a09ff`
- qd-restart 符合序列 `83aef7c36af16d97880445cfe9ce441e8be7b810b32e0d6fa407287260e1ef05`
- qd-restart 符合序列 `8f1c816ea8b2b928a7711447c00d5d94013d2f35136dc1cc9411e447f9ca764a`
- qd-tail-guard 符合序列 `35b3bc234b84c6cc0f7205b16ca6b51e64fedf39539a073793495cec39b74082`

### 暫停常駐 daemon（127–128）

第二次提交後以 SIGSTOP 暫停 upager-quota，waitpid 核對停止。四次降限都在暫停區間內，完成後才送出停止請求及 SIGCONT，回收兩代帳本。每種時序各三次開機。

- 有效票每次有 28 列和 32 次迴圈外降級。匿名取用 185，檔案實收 554，活躍匿名及檔案降級 706、402。掃描、實收、降級均無額外差額。
- 先等至少 2.2 秒再施壓，第二代每次四類共丟棄 6144 個候選，取用和迴圈外呼叫均零。原生檔案掃描及實收每次 642，匿名掃描與實收配對為 371/153、374/78、368/167。三次均完成逐位元組讀回，無 OOM。

等待時間只用於建立逾期對照。停止時仍持有 fd。這裡驗證 daemon 沒有執行時的壓力進展，不推斷無任何核心等待，未量測關閉和隔離同時發生的交錯。

- 127 映像 SHA-256 `40f598f0f472c3a8f34ee8c26ac4aac35cc66d978465eeeca6c72f7123336a58`
- qd-expire 符合序列 `245ddab5790e0faf1abaab54985552c5b8e4357131a210e50990d2ae0462aec0`
- qd-stall 符合序列 `c5d2ac94052f3b9802bcc6869e61087c38c81d7c2359292fb896891b537f6864`

- 128 映像 SHA-256 `40f598f0f472c3a8f34ee8c26ac4aac35cc66d978465eeeca6c72f7123336a58`
- qd-expire 符合序列 `20453fea2b2e4f7b939e5def3912c1c6b1a87f14a260d80473673b06fe676868`
- qd-expire 符合序列 `ab57f7d6871ca82166dd6780653b0e1668e788d02a25b78dbca893bea5a2a75f`
- qd-long-tail-half 符合序列 `9596419952e847877f627dd4e219492ecd91da7ff192b43e5b96559fa46e1d22`
- qd-restart 符合序列 `246debfd4cb9500a0190868b92f614952b0ff0bbcbc0b261bac461456d42defa`
- qd-stall 符合序列 `e05fa4b6f7a79734574797ed0a1010c158d1d9e21f86aa12b12718ec46db5896`
- qd-stall 符合序列 `4e71151220fd504a7f1401911be4140af2ad6a5492c74a488a3643b364e1cf6c`

### 四類背景票（129–132）

新增背景專用綁定，限全域 kswapd 遍歷至指定非根 memcg 時取用。直接與背景票互斥，正常全域回收保留核心保護及上限。工作者保持休眠，第一代空轉，第二代結束後 daemon 僅等待停止。固定 swappiness 100、PCP 512，DMA32 水位係數由 10 提至 145。獨立核對全域及目標的直接掃描與實收增量皆零。目標實收依檔案駐留減量與匿名交換快取分解。票外量按目標扣除票內值，不以全域分型統計代替目標。

129 先因檢查器預期的輸出順序有誤拒收，修正後重讀符合。130 三次背景開機有一次起點 3810 高於 low 3740，觸發失敗。131 在第二代提交後做單次補填，一次超出 2048 頁準備上限，另兩次通過。前測依各版格式重讀。132 每批最多補 256 頁，總補填上限 8192 頁，維持原 736 MiB 總上限、水位及提前掃描拒收條件。

132 三次各補 384、656 或 1536 頁，全部符合。每次九列，另十次尾端降級。非活躍匿名取用 196 並送出，檔案取用及實收 588。活躍檔案、匿名分別取用 412、352。每次另有 4458–6532 頁掃描、3495–5045 頁實收與 5461–6495 頁降級。這只證明單張票參與四類背景回收，票外工作仍占多數。

- 129 映像 SHA-256 `c86259e190eedcc86bd50f38d2c99eb82853ba11068c96e5fc541048b1e82a2e`
- kswapd-tail-half 原拒收、修正後重讀符合序列 `41967229cddc900aa109f64e42a02e54c6a65522013bb0a9f379cf188f926282`

- 130 映像 SHA-256 `c86259e190eedcc86bd50f38d2c99eb82853ba11068c96e5fc541048b1e82a2e`
- kswapd-handoff 符合序列 `e4875534a4182fc4d24e32f398828a1b6a793b85b2fa467683bf1795daf3bf6d`
- kswapd-native 符合序列 `6f62c904ae6b64cd59e2f489dac6d0bf75ae5793c280eaa71c6886a812cc1206`
- kswapd-tail-half 符合序列 `43bdb86a3587fd0c66cce0199e1ce87f7af7f4847649568e98b88da603479cb0`
- kswapd-tail-half 失敗序列 `a1280f263876180cebda2b8901c4f2c99327e99524595582d3de79ab047d7641`
- kswapd-tail-half 符合序列 `ec3d75be7d37b0555fd2b1dcf53f41f86c528a16611632fb9108015afb85e4f9`
- qd-burst-tail-half 符合序列 `c9731aa61b1579b02187d1087842c77f11b9e78cb87cb1dcbcd5d6e5a05af7e4`
- qd-expire 符合序列 `a2e8a21bf4745fab144a272a47f9911632761456272bf607a060945db4aade7b`
- qd-stall 符合序列 `0a46c0be0c2252f070a03a91d1721ead798de58076201419caf6a45cddea5b6a`
- small 符合序列 `6606b3006a310abbd7a6e2840a2ee0755aa612d3b97c5613b29e528c7f5e586b`

- 131 映像 SHA-256 `c86259e190eedcc86bd50f38d2c99eb82853ba11068c96e5fc541048b1e82a2e`
- kswapd-handoff 符合序列 `e1046c63a4ab60178dc7e884c055f5010956e4828bdb378c96270c018e5e9027`
- kswapd-tail-half 符合序列 `ee083a717d743e8cebeb33243d4ff2202dbb9daee068f88386f3c2ce6f2babda`
- kswapd-tail-half 失敗序列 `4460b9b37f28cc01f89a52cc9ff8c809d654ebb94123a34dc45625698437d68c`
- kswapd-tail-half 符合序列 `80f1825f5e6427e925dbac44f5b9374bf1249496d49c5c7aac4d5367eccddd66`
- qd-long-tail-half 符合序列 `b9c09ad258d7afe57fedcb143634429e8669a59525d2269e82718575a9042dfa`

- 132 映像 SHA-256 `c86259e190eedcc86bd50f38d2c99eb82853ba11068c96e5fc541048b1e82a2e`
- kswapd-tail-half 符合序列 `14aafcdf09c2763d98fbafda64a8be20a6a5e1fcf2c7e57bff639b5baf7ebf9a`
- kswapd-tail-half 符合序列 `1f0a1acdcff7fda2efdc4682485c170ad305e4a1490288e0d1912965568b4849`
- kswapd-tail-half 符合序列 `86cbf61e1912efe7f6c756c46ac072b17b7fd367c239c45cda74a85998b817dd`

### 背景額度擴充與同目標直接壓力（133–136）

新增專用綁定命令，四張額度表由 513 項延長至 1025 項。清單仍各 1536 頁，舊命令維持原長度。新命令拒絕舊長度、過額檔案、過低活躍檔案及過高活躍匿名額度，另測僅最後一項有效可提交。檢查器要求新模式確有超過 512 頁的使用者空間分配。

133–134 在同核心各三次背景開機可重現第十輪。但背景票與直接壓力同時存在時，兩次直接對照都拒收。四類未被誤用，然而交換 PTE 與 pswpout 分別是 1421/357 和 1299/330。等候磁碟閒置不足以排除未送出的交換快取頁。此結果與未消費的額外引用妨礙 pageout 相符，未能逐頁證明原因。

135–136 同目標非活躍直接掃描碰到閒置背景配額票，先解除未用引用。控制端只在四次降限都結束後等待退役報告。三次重測都見 PRI、零取用、未用 6144 頁，交換 PTE 與 pswpout 分別同為 163、200、201。保留原檢查條件。未涵蓋同時已有掃描執行中的時序。

調整後同核心兩種背景模式各三次，原表每次九列，取用非活躍匿名 196、檔案 588，活躍檔案 412、匿名 352。延長表每次十列，依序為 395、1185、805、552。第十輪原額共 796 頁，分配匿名 199、檔案 597。票內檔案均實收，匿名均送出但票內實收為零。延長表仍另有 4189–4253 頁實收。未固定每次全域工作量，不作效能推論。

- 133 映像 SHA-256 `caad2b73e9765cef9aa6eabd00e528016554558f72f0fc629fee4d7afb626e72`
- kswapd-bg-wide 符合序列 `c261a3126241da7b2e688f33cb488c01363fd5b64bf257bd4e31db952501df23`
- kswapd-tail-half 符合序列 `f19cfa4d4281df0e8f73789b06fbe9505b82fc797c5238b20fd67c692a284368`

- 134 映像 SHA-256 `caad2b73e9765cef9aa6eabd00e528016554558f72f0fc629fee4d7afb626e72`
- kswapd-bg-wide 符合序列 `e2d24ad3b57df4b57c71c6a238174f0ad12a3ec0984b5405606e578b0185a627`
- kswapd-bg-wide 符合序列 `b0980d9462cf0217ca3127db2a2b7f44d619b499ac1754ce1ac46e448e3c7929`
- kswapd-handoff 符合序列 `a161f673aa7b27df40f626fc9fe6c093dcdea323e72e42060cd8061673ac3eee`
- kswapd-tail-half 符合序列 `ef2c242d3ad7fc569b11bb2b8aff6f1fa53ef8e5ac9a0cf3ecadbe4e55063c24`
- kswapd-tail-half 符合序列 `33bb7b8015b4b4247a01bd63282e35272b3ddef35091003f771b64d8db9be8e9`
- qd-bg-guard 失敗序列 `085343b70cf16cf6968049ff3b6387b86576af88ad3cf629c3313caf0ca873d5`
- qd-bg-guard 失敗序列 `2c6ae3edc77182397b4088e86c78f5975d1d8c836d08ab7806c1533708f37871`
- qd-burst-tail-half 符合序列 `f97b5dc09cd47a0475bfc6f0d76a067661e03d6688845aa2f4bd34a8e480fa57`
- small 符合序列 `57315d501e451dbd2f179ed893b6b251cd5d3863e439fcf02e18337f0f89f4ae`

- 135 映像 SHA-256 `8a737263e7823f3f03e62776fcaacd528d292efa445edeeb3d9b6f002eb7cfe0`
- kswapd-bg-wide 符合序列 `e4892c18275cee7b3a6e7a34804957551ff6ccf65afa5488c3a61ca70a3cb00b`
- kswapd-tail-half 符合序列 `eb8a78c3a1c28d6b28dba0c26a14bdf72ca39c8d18374b6aa00ac14d0aa32076`
- qd-bg-guard 符合序列 `df593c6f9da511d621dac21c9b80667acae0a55f0a107d57ed6f937d8eb707bf`

- 136 映像 SHA-256 `8a737263e7823f3f03e62776fcaacd528d292efa445edeeb3d9b6f002eb7cfe0`
- kswapd-bg-wide 符合序列 `8c2c06be69a3e78cab6122dd85e55f336470a8ea27393e175531b6f34c701aa9`
- kswapd-bg-wide 符合序列 `fc0ba7dd760df5e43e81af0b969085ab109a88d31ae9e7d98e97235fe9cc78ac`
- kswapd-handoff 符合序列 `bf8e47dbb122adae894d41dc511d178a2ea026de74b8ccf6345a9b6538dea9b0`
- kswapd-tail-half 符合序列 `10554d25e0883bf15747f279ab4ef41e96c71a3dbed37998715f24526ce3c840`
- kswapd-tail-half 符合序列 `4957ccfb454ea014b409465e51df74bd53406e3271995d8d9298a1f34de24ff2`
- qd-bg-guard 符合序列 `299e3a11c3f78b0b9a8f3e647d0c49a384b509f1184fcd082c62dd3c96a229e5`
- qd-bg-guard 符合序列 `00fbdc5237493b7207a2621926f873f4b873924e0f20939a8ebb5f58a7de9b7e`
- qd-burst-tail-half 符合序列 `a8a16cb0fa7e349747b5ff0f65b4f33d29b949d53067296344eb1ec061c98791`
- qd-long-tail-half 符合序列 `d9e02d73ea9ff18437346f76c9525cbad4bb9b7decd5252600b8f4e2b93eb6ba`
- qd-quad-guard 符合序列 `0ecc8c935f8a93fcc4b59b2a4012b50d533f2c6c1fd5a1bf1615a4cec068af74`
- small 符合序列 `7c0aa312f4f01a716711f0d9443973d8e6c8cfd6fb4cc5f6e4110dee4b6ab9e6`

### 反向取消對照（137–138）

將精確 lruvec 核對與消費路徑判定分開。同目標已有非活躍掃描，而回收路徑與配額票不相容時，不採用其決策。閒置票解除引用，在途票標記 closing，待持有者完成後再釋放。未提交、未取得鎖或已在途的情況仍可能有短暫引用干擾。

反向對照使用 tail-half 加單工作代選項，避免第三代補水。三次背景壓力均見第二代 PRI，無消費、無尾段呼叫，四類各餘 1536。目標原生實收 5828、5853、4327，直接掃描與實收增量均零。正向直接壓力對背景票另三次通過，原生檔案實收均為 642。兩類對照均保留逐位元組讀回，均未強制在途交錯。

- 137 映像 SHA-256 `a54d770df150f5ebaeeb09f8b1e06e44bd679785da91c0d4955d8ed59f55241d`
- kswapd-bg-wide 符合序列 `6a01c466642b45f938effce82d6645c56087cfbf3ad2b04728a7b94fb0ac934a`
- kswapd-direct-guard 符合序列 `80af08895592b2c17eeb39128537707825bec3dd99c49aba6ea18b86f24d2989`
- qd-bg-guard 符合序列 `073b8d27e7869eb7904c8017a1a0986850ca503de91ccf5576e78c712eb4c6f6`

- 138 映像 SHA-256 `a54d770df150f5ebaeeb09f8b1e06e44bd679785da91c0d4955d8ed59f55241d`
- kswapd-bg-wide 符合序列 `d55c9fe13e6429cfba0c20dd79968c73b3adf22205f6f222ab96653a41febee0`
- kswapd-direct-guard 符合序列 `f09ee010cfb4bccd00df8a32b8fe06e1a62b7b51f9ad0a1036da0ab06c21725a`
- kswapd-direct-guard 符合序列 `c27ab64b02de0d5e76cf4677a09f98f58259f5afd3acf3eb8b3a66b9987ed3b2`
- qd-bg-guard 符合序列 `b2f2a24bafc455036d64b0e6791e6f9190615b7d437e18ceaed6c43e5d66a799`
- qd-bg-guard 符合序列 `07d570769591c7719b161cf37c2b6b3ee4875f38924c8b9020207843a269ed36`
- qd-burst-tail-full 符合序列 `9b2fe96dd9491b31003b9a5a537efabc743fbd830016e236700a6ba59ea87855`
- qd-long-tail-half 符合序列 `f355b7448e135bf67e2db071c3aa73d02b079f77828c0a9164564048fb7643f0`
- quota-off 符合序列 `b7863bc55a97b3181d5b51045c0a68692cdf03d78eec317b3e9b08af02e325b4`
- small 符合序列 `a7fdc194223e2bdb16958b716f0f4f0e66ac3ce25291f0295bde2bdc40632ba5`

### memory.reclaim 專用票（139–140）

同一目標的主動回收使用獨立綁定及退役命令，維持 TAIL 報價與額度格式，四類另計 proactive。僅允許 classic LRU、同目標、雙正權重且符合既有回收條件的呼叫。保留舊 RPC 專用路徑，排除它可能提前返回的情況。目標外控制端寫一次 2 MiB，swappiness 100。每次核對目標 pgscan、pgsteal 各自等於 proactive 增量，直接與背景均零，另以全域分型、交換及檔案駐留差額交叉核對。

139 首次各一案後加嚴正向檢查，要求四類取用與隔離相等、兩類活躍頁減量與取用相等、無額外掃描、實收或降級。首測重讀及 140 每種再兩次均符合。專用票每次 38 列，匿名取用並送出 180、實收零，檔案取用及實收 532，活躍檔案與匿名分別降級 398、894。匿名含 44 次迴圈外操作共 704 頁。直接票負對照三次皆 PRI 且零消費，由原生路徑實收至少 512 頁並完整讀回。寫入的端到端時長無法代表 RPC 等待時間。

- 139 映像 SHA-256 `15a0839e805a7c41098be8810c7340e8fb54fe8429dbe8256027c5ee28775f05`
- qd-proactive-guard 符合序列 `9a138ef3c3875ae2e664fc4dc932c789bcc46159cdcd4090b7104a10989f1c08`
- qd-proactive-half 符合序列 `f12ee38999f62aac1f0a99c38d8ce40b08cfb6a7fc7bdb245540351e2f24af75`

- 140 映像 SHA-256 `15a0839e805a7c41098be8810c7340e8fb54fe8429dbe8256027c5ee28775f05`
- kswapd-bg-wide 符合序列 `8c19520d19e2656fa511464847572468e498b984251b37984f7e4f0a61604161`
- kswapd-direct-guard 符合序列 `928052db5deb065ef18957bd2fb26dfb6563d2635ad9031f6e53a04f69833ce1`
- qd-bg-guard 符合序列 `6f7081f33034e63414e16b69795bbd90d145159d5bcb511e9d026ad3c292d2f2`
- qd-burst-tail-half 符合序列 `8217153762ffb8018f855af7954128c59df755790b0f8da67421a2f1c1877424`
- qd-proactive-guard 符合序列 `932a90e2f7f2df536f0f2be83d14dba3928ee49157098d6f5c32d49cee36b5f6`
- qd-proactive-guard 符合序列 `6295b3ef7a5b4a551bf06d7c88df621c4762057fed9826e7884c67bf5e4205db`
- qd-proactive-half 符合序列 `189a6950401fdde25a9ca69e06f444447fccc613766b38a15b04a001726c0dba`
- qd-proactive-half 符合序列 `9dd9a3214d3d7cd270876270608f9c63765301e79d80f2e3b40c7dffcb66f842`
- small 符合序列 `8efa3361434338290ec21b7d65e000932f03a4bbdc4c08c34a9cd40ba6109a83`

### 指定 NUMA 節點的主動回收（141–143）

另建 NUMA 版核心，啟用 NUMA、X86_64_ACPI_NUMA、ACPI_NUMA，停用 NUMA_BALANCING。兩個 512 MiB 節點，CPU 0、1 分別對應 N0、N1。專用主動票接受 cgroup fd 及明確節點，快照選該節點，迴圈及尾段同時檢查節點和 memcg。兩節點下拒絕未指定、超範圍、離線、非零保留欄及無工作頁的節點。

各節點三次啟動，逐次核對前後四類 LRU 的 memory.numa_stat 本地數量與整組一致，遠端均零。每次 38 列，匿名送出 180，檔案實收 532，活躍檔案降級 398、匿名 894。沒有帳外掃描、實收或降級，讀回成功。另用 NUMA 核心單節點開機一次，原核心另七次共十五案。這項測量每次只在一個節點生成工作頁，尚未驗證另一個節點同時有候選或遷移。

- 141 映像 SHA-256 `bf963ca2e0aa11e6c9d30c8a8e72d77ed5e0ca29f3dbbd4c3b9f7c9a86dd24cb`
- qd-proactive-n0 符合序列 `3262687c3262e9bdda6d602f04cc2270b6d031ddd5a8bda72e21f383f92940f5`
- qd-proactive-n1 符合序列 `165330e94a6cbe1ad9da6b25cc1afc00a76e76bdd678c750e96ade1535493433`

- 142 映像 SHA-256 `bf963ca2e0aa11e6c9d30c8a8e72d77ed5e0ca29f3dbbd4c3b9f7c9a86dd24cb`
- qd-proactive-half 符合序列 `fa236d7d4513d674496d1eed25e73f730a3037401df1297971ff21e8100dbd80`
- qd-proactive-n0 符合序列 `1f6c3d1ad2bb8df17001acbdf570181b44e45d0aac4dc106703188db5fd563d8`
- qd-proactive-n0 符合序列 `49e72bce489c5a12e7e77bafd0a417ddd4bcaa2d504240fffb265e9d92b26188`
- qd-proactive-n1 符合序列 `11b913b2a7d1a8cfc8b986fe7965f421fb953aaf38475f94b6af3956e631fbc3`
- qd-proactive-n1 符合序列 `72a3708c252a92dfd91105825c50bc2898cbe393330f6bde428f994d3612cb22`

- 143 映像 SHA-256 `5dcceced9df664933a17de0ac92f5f17c0dcb769cecb54caec741925d499ef82`
- kswapd-bg-wide 符合序列 `fe6f173897473c7cc8717dc36ce7510f817d415538086a9fb214f7c79697b206`
- kswapd-direct-guard 符合序列 `cb646e58baba9aac1653076525271244965bd138d2153884ee6238e1f860c2d9`
- qd-bg-guard 符合序列 `e4fb50e71f4ccc4c484f6f69be42983ee664698b2ad38417ec3bfb4d9f9f2c24`
- qd-burst-tail-half 符合序列 `60e38b7ddc47398e17601bb7b1b2b6cee2223bb1eb36083f1a9d05ff7e4a4287`
- qd-proactive-guard 符合序列 `476fe82eb78d29ff2cedbbe203eb2d344e009df58b600bb7c5a0474b95fb8925`
- qd-proactive-half 符合序列 `d081d4b2015852beb3825e0b22baca98232ce50b09699508c561467855bef9bf`
- small 符合序列 `0f077a0924d09676fbe63061ed18b068a09eb7a489e8e162668ba628910d3566`

### 背景回收延伸至優先級 1

保留原有 1024 頁表，另以命令 41 提交上限 2048 頁的表。每類四窗各選 448 頁，上限各為 1792。大於 1024 的列保留 576 個 inactive file 名額，餘額給 inactive anon。這是固定負載的實驗策略。

144、145 各模式合計各三次。舊表取用 10 輪，新表取用 14 輪，四類依 IA、IF、AF、AA 順序各為 1388、1775、1533、999 頁。首輪優先級 1 的 inactive 預算為 1564，依表取用 988 與 576 頁。匿名送交換和實收分列。新表窗內另有 1731 至 3313 頁實收，舊表則為 1293 至 4180 頁。背景工作量浮動，不能據此推斷效能或完全接管。

- 144 映像 SHA-256 `bb256429b96edcfad1b4114aad3bc0f3678edcf5ebf1d8b20a5823d7c6baadf7`
- kswapd-bg-deep 符合序列 `65f9de2a39e47378d547f13da438e03e421d2421e57fa4be10dd820bd2fc3841`
- kswapd-bg-wide 符合序列 `33fee17695ed564668ee3cbf6b1566a3fec6cc1b1cc4ddbdae1f714d8c057620`

- 145 映像 SHA-256 `bb256429b96edcfad1b4114aad3bc0f3678edcf5ebf1d8b20a5823d7c6baadf7`
- kswapd-bg-deep 符合序列 `db1a87b07bafa51ce05790473bdcaca3655fcf745113e801352f7dcf6f75d13b`
- kswapd-bg-deep 符合序列 `8bb524ecd56ff232e199478b15699013e423ae0054cd1bb8fc82b0908cd71a51`
- kswapd-bg-wide 符合序列 `b578ab2336503daf664680cb9ed707fe4dd2f8bfe7ded2d8aafe2521791b9fbd`
- kswapd-bg-wide 符合序列 `601eece2221074463361bd18b616b7437dbf1430a462194180121c3f6faaf6d1`
- kswapd-direct-guard 符合序列 `f7607821dd30775ec2ee3a70f76b26416d2c6c89170d3580296c7a5344381d34`
- qd-bg-guard 符合序列 `a530f40e5b785177236347aa02265f16e6b35d23029e441f5b9c4fe2cfaccd20`
- qd-long-tail-half 符合序列 `d5c710d9d89a9c7cf6da8ad9513473abf05ac039353853df334eac03eaab981c`
- qd-proactive-half 符合序列 `cac10421943718a5d1acc6b6dbad5c2ceabba24ad3bd0ac1465d53483268f632`
- small 符合序列 `3e2be6ca52d8c5411b89ef0c4490984e190da947ebef5c535d1c71a689f259a6`

### 雙節點同時有候選，單票對照

CPU 0 發出一次 2 MiB memory.reclaim，各節點同屬一個 cgroup，依序確認各有 32 MiB 匿名頁及 32 MiB 唯讀檔案頁。兩段磁碟範圍不重疊，讀回使用全域偏移。兩個 worker 等待回收結束後各自核對內容。逐節點檢查 LRU 位元組、交換 PTE 與駐留頁，另比對 cgroup 和 VM 計數。

146 兩次初跑時外層檢查器尚未支援新模式而拒收。補完檢查後重播兩份序列均符合，以下 146 記重播結果。147 另做四次雙負載與兩次單負載回歸。合併六次雙負載，每方向三次，指定節點送交換 80–98 頁、檔案實收 238–291 頁，另一節點檔案實收 228–276 頁、匿名實收 8–60 頁。兩節點合計差額符合未綁節點端點變化。掃描計數為全窗差額，未逐頁記錄原生掃描的節點。不能據此宣稱跨節點完全接管。

- 146 映像 SHA-256 `9aad347e6f3182c3d92d007480dac46a71c71bb9c03dd031220807d56528dc11`
- qd-proactive-dual0 符合序列 `a83d84f3bd6ea5cd63369472cdedc08f0a9e2f75ef2216ce06dfb9a7af557b18`
- qd-proactive-dual1 符合序列 `2ed9f00abf12f5d0a768277e43e030686b08f5b48dfb33c3c34c3296c4559c51`

- 147 映像 SHA-256 `9aad347e6f3182c3d92d007480dac46a71c71bb9c03dd031220807d56528dc11`
- qd-proactive-dual0 符合序列 `0078ca2c39c57238fa05ee8a9f1752d469757c2a1d47466c440f65050ea5f451`
- qd-proactive-dual0 符合序列 `57703185db34633215fa24413c783d4ec52dd9a5fc58afcbf458bf234ba4933d`
- qd-proactive-dual1 符合序列 `8cd9afec9a2b47c3d7d8782481fe632b667f40f55ef491504d09f72ef2610bb3`
- qd-proactive-dual1 符合序列 `553e62f0154176a1aad77ccc175147e762cef4168e4a8c79f56406b4d876eca1`
- qd-proactive-n0 符合序列 `3b44e7d0a996c9b7b785a275cef391b349f71dc6e10414a4c63ea604b036c786`
- qd-proactive-n1 符合序列 `de925b66769db7dfe6947830906989563f8c3c4065a066afe3cc5176cd8372f7`

### 額度寫入邊界及優先級 1 證據

148 在舊核心重現 active file 1793 頁未按預期拒收。原有取用前仍有剩餘量檢查。149 改為兩類 active 都在寫入時限制每類最多 1792 頁，兩次負對照通過，並驗證最大索引、短寫、過期序號、重複提交、空表與重複退役。舊表與主動回收回歸通過。背景檢查也要求優先級 1 的同一輪四類均足額取用、降級完成、無丟棄且以 pri 退役。三份合成反例分別缺少該輪檔案降級、把餘量轉為丟棄或改為計時退役，均拒收。

- 148 映像 SHA-256 `bb256429b96edcfad1b4114aad3bc0f3678edcf5ebf1d8b20a5823d7c6baadf7`
- qd-deep-guard 失敗序列 `58a6811c496fb48f0a144b98be030182788fc6e9a51854c5801bcd98ff1c160b`

- 149 映像 SHA-256 `23666e50dc9730f0f104b9a82443184a51666539b705d318da1c602235d42411`
- kswapd-bg-deep 符合序列 `7871085512065413ab4e0d4fe39e77cb3e2dcbe680b2f8fba8dbb89446f8a214`
- kswapd-bg-wide 符合序列 `e64a19d9a9a65e07526ade4670db330aa251671958d914511ad13e4b144f09bc`
- qd-bg-guard 符合序列 `7c0b54e324ccf6f41ed9daf671b83cfb92a676d7de5771b3b1d1b7ce8655bc02`
- qd-deep-guard 符合序列 `dd8c964517ff7a278f6172f3948667600d6deda040f97fb4b6f4168b0caf695b`
- qd-deep-guard 符合序列 `c3f3acf144c21c396b417239164904632fd186d3c90e1d81c8b918fb73d99894`
- qd-proactive-half 符合序列 `4b176202bf652805e35168df89bdb47eb4852e14f7938ab619bffaa3a4f3608f`
- qd-tail-guard 符合序列 `f961da69947d082f265c61be9590e75446473d8f3f21fae4c8d4893ee0eca476`

### 雙節點雙票

限同一非根 cgroup 的兩個不同顯式節點，使用既有主動回收命令。各票立即可用，與既有的待接替票互斥。首票退役時另一票仍可被找到，最後引用釋放前繼續佔用全域兩票容量。兩票合計至多持有 16384 個候選頁引用，提交後共 12288 個，4 KiB 基頁時分別對應 64 與 48 MiB。未涵蓋熱插拔。

150、151 兩個 daemon 各經一次閒置刷新，四段序號不重疊。兩票有效時重綁兩節點皆拒收。CPU 0 寫入一次 2 MiB memory.reclaim，每種啟動順序各三次。兩節點各取用 IA 96、IF 285、AF 222、AA 731 頁。合計 192 頁送交換，仍在 swap cache，檔案實收 570 頁，降級 1906 頁。整窗掃描、實收、降級均無額外計數。對稱數量無法排除兩個節點的紀錄互換，需再驗不同策略。152 另驗單節點八次開機十六案。

- 150 映像 SHA-256 `2bee573d58bb6a68b0c93b2524d5fc85eff26466cd77253f17abd293d7e09950`
- qd-proactive-dual0 符合序列 `47fad5a2c926b7169387046ae032444464a7cdab0df8b9771fe546b2935987f5`
- qd-proactive-dual1 符合序列 `0fde8efee4f1744f950d9862df248561eafda71823858c92846dd215b1b32a81`
- qd-proactive-pair0 符合序列 `db493eb8f51b0ca5456db7bca3c988ff633f73a9eb036bd72e2e5f490edb1a0e`
- qd-proactive-pair1 符合序列 `6924dc9410e1d21c8a070a4e3acf9f45617cceb958aef789f5f86f938382c5d3`

- 151 映像 SHA-256 `2bee573d58bb6a68b0c93b2524d5fc85eff26466cd77253f17abd293d7e09950`
- qd-proactive-n0 符合序列 `4c378cd7a650240074f5c0402918c49030513631fa147cf33312d633e025eddb`
- qd-proactive-n1 符合序列 `ef6e59ce8e26105633f06d8a18a691b1b11b2f0962a32a08cad4696cf6536ed5`
- qd-proactive-pair0 符合序列 `fed798e03fe443607ec87e5541cba17d3b5b75437f64b7ccd5d25b3c17e47fe6`
- qd-proactive-pair0 符合序列 `4ca00c243060bd5c694991c0519641f832bc5b5935793820d039461055c75322`
- qd-proactive-pair1 符合序列 `558e33da3a845af1728d3b9ec5fd8a73b3960e44b3e662500b077b92e3b3d71f`
- qd-proactive-pair1 符合序列 `d191f74a97a0687da0f9158488f18c479b856267d8f878a1d31431cc86600a28`

- 152 映像 SHA-256 `fc976dae584230ac0764e6b7d5739a5d25f8544667dda219cbc7682310b3dbc9`
- handoff 符合序列 `c2a1b929945347ca0ee8e5a621d283513d4b12da0499d5698b8797e1f9dc08d9`
- kswapd-bg-deep 符合序列 `df5843805df8fed6711ea335cf5a1e118c39e7c06be5cb8d6cfa5a93b56ebf41`
- qd-deep-guard 符合序列 `e12a331f1d0d903629be03d4f70657b4733fbcbad3dc801abfb8d85a0b1ef64b`
- qd-long-tail-half 符合序列 `c6a2361b0ac6038f94bf01fbb40ba500baa966b80ce33006e1acd9854f64bf0a`
- qd-proactive-half 符合序列 `cc754e4781c335f9ee23093ec908de7a9a214042afa68020a8134aaea9bfd701`
- small 符合序列 `f5914bce3c6a71b343627411a500b9a0e4e82c990fdd54ccfe06a78843a008f3`
- stream 符合序列 `62ebc510a91ebef4394744acfd471cafee0b2f0087f6268de1b10307268a8b19`
- swap-recycle 符合序列 `29b53612e1626de2d240baa793d4519c39a21247b249fcd57979512baae57f20`

### 逐節點不同降級比例

153、154 在先啟動的一側改用 proactive-aa-full，將活躍匿名頁的迴圈內與尾端降級均設為全額，檔案維持半額。另一側仍用 proactive-half。調換先啟動的節點，各三次。全額側每次取用 88、265、198、1221 頁，半額側各 86、254、198、624 頁。兩側共實收 519 個檔案頁、送交換 174 頁，逐節點端點與票據對應，整窗無額外掃描、實收或降級。每側尾端各 33 次，全額及半額分別為 1056、528 頁。啟動次序與策略同時改變，不能據此推論效能。

無壓力負對照三次，每次兩種順序各建立五票，九次拒絕忙碌綁定、兩次退役並複查。涵蓋未提交與已提交票、複製描述符、先關主票或另一票、退役到最後關閉間的容量及異 cgroup 拒收。前後兩側資料與 LRU 未變。尚未在消費途中強制關閉。

- 153 映像 SHA-256 `2bee573d58bb6a68b0c93b2524d5fc85eff26466cd77253f17abd293d7e09950`
- qd-peer-guard 符合序列 `f57ac1c4cfed805cc97dc102428cdea68a0defa4f6a803d3fb7bdf3906a38ca4`
- qd-proactive-split0 符合序列 `67e82b9cedcf77ee71c61569c051456787c8bdd57ade946808ce5b3e02149337`
- qd-proactive-split1 符合序列 `3382716838021db2b76230fe678d358c0f1ae8e381195db0de5d1b31bf056857`

- 154 映像 SHA-256 `2bee573d58bb6a68b0c93b2524d5fc85eff26466cd77253f17abd293d7e09950`
- qd-peer-guard 符合序列 `302653f6f68e13e6dc43a883fc730360bbb74a346b8878f6852ec4e40f5870bd`
- qd-peer-guard 符合序列 `33aa38d10e90f1bce4eaf9f79f4170a4ba4fb9fca2b027e62ace73fe3710e001`
- qd-proactive-dual1 符合序列 `623523a45c731f9655135e252efbe8abc089827bbffce525934ac0552825db40`
- qd-proactive-pair0 符合序列 `c8e5866c624682216acc2cf20d19b2af99e4b0a4efe538e55d24037e57bdfd0e`
- qd-proactive-split0 符合序列 `d73b0bffadc09c95521c9cae84082b028136e4434ec432f8becb2791916f2751`
- qd-proactive-split0 符合序列 `391db5178ae3ab0b1fc1d07c9d84e7f98c4b092db1352e308d26d7f55195f3e0`
- qd-proactive-split1 符合序列 `d001ce361cf4fdeb65cc85c96165d30d44d2d8d9aa8d158e26d5035b643aacb1`
- qd-proactive-split1 符合序列 `3827f751ba9c148c242d5859ff0f38449c94a1e120a4cee7858a0b99c0ea9f22`

### 同一記憶體節點的兩個 cgroup

命令 42 允許同一節點的兩個不同 sibling memory cgroup 各有一票。與命令 40 互斥，同一票期重綁與非 sibling 均拒收。每側負載各有 32 MiB 匿名與 32 MiB 檔案，按固定順序各寫一次 2 MiB memory.reclaim，中間取兩側端點。daemon 與 writer 都在兩組之外。

155 是雙節點回歸。156 兩次缺少 node/has_memory，止於環境檢查。157 改用啟用 NUMA 的核心、單節點開機。兩次全額 AA 票都在 35 輪後只剩 5 頁，取用 1531 頁，檔案實收 468 頁，仍有原生實收。guest 資料讀回成功但獨立檢查未過，這兩次留存舊 full 標記。

158、159 另測向上取整 75% 與 50% 的 AA 額度。兩方向各三次，高比例側每次四類取用 169、512、371、1401 頁，另一側 180、532、398、894 頁。匿名送交換後都還在 swap cache，兩側檔案實收合計 1044 頁。兩次寫入分開對帳，未施壓組的總量不變，尚未逐頁核對。scope0、scope1 執行時需要 NUMA 核心與單一記憶體節點。

- 155 映像 SHA-256 `0bf04ec73898c46991afa2391c8073694bf93d9f65ba89722a0d3e2955656ebe`
- qd-peer-guard 符合序列 `8d06f7f1d9af1b37976beaaf0855d3f81719d4672a0fe9070949460dcc9a3810`
- qd-proactive-dual0 符合序列 `c4fb284c8a23d701018f10d6acbd62adc460e48ff12f31edf7c6e7b3d4bba2be`
- qd-proactive-split0 符合序列 `b4cba0542ef86adbfaf8c6a4203c1f0032ea7e15b90344433f7daa99c700beb0`
- qd-proactive-split1 符合序列 `622c7fa5d05208365036518b360962360ff199adabf0aef0be82fecff020dc57`

- 156 映像 SHA-256 `7fd641277d4122e9ce505f46e91a47a69669820cb2183ed32a22d87edd86c7fa`
- qd-proactive-scope0 失敗序列 `ff073a86af9f70453a6c599cee948660609c14cc1771d9230e1844ad4e284f55`
- qd-proactive-scope1 失敗序列 `fc3d60f231fcf57225449fe23b34e1ca1e3da9e343b5147f8a0e2a92328ee18d`

- 157 映像 SHA-256 `0bf04ec73898c46991afa2391c8073694bf93d9f65ba89722a0d3e2955656ebe`
- qd-proactive-scope0 失敗序列 `cf9dc161f89ea1f16548e5281dce17917606ae7b344eef0a691356c4debd5783`
- qd-proactive-scope1 失敗序列 `ebdd4a55a15c91fcfa012f0e9ac6e06e3be6ef0c81a7ee957108ec99096e5e74`

- 158 映像 SHA-256 `0bf04ec73898c46991afa2391c8073694bf93d9f65ba89722a0d3e2955656ebe`
- qd-proactive-scope0 符合序列 `f0da3dcfd3782f13e1d0f9ecf8ac5d0a7e5c7d5ea8797853eb06ef59b49c3787`
- qd-proactive-scope1 符合序列 `5e1311c96251b3ec42dd6f5276eba67b9ef1bd196fc195d92b9faec8a9043d10`

- 159 映像 SHA-256 `0bf04ec73898c46991afa2391c8073694bf93d9f65ba89722a0d3e2955656ebe`
- qd-peer-guard 符合序列 `f22ca3b8be06217467a655cc7acfba3249b4e0d7ce1d8b1b1c688af36c02a0d1`
- qd-proactive-dual1 符合序列 `0c41442546905f7ea4e51d35c9233fd7eb7adc7849306f35c335b8132f6ab13e`
- qd-proactive-half 符合序列 `3ef315926952fd8b9526136d4c4ccf6a04e7fb73c6c74480430b802011f3e356`
- qd-proactive-scope0 符合序列 `7d20b58a7e1cfd1274c276c80f01824a0a417aa8ba7ce8ae9cb92f6b02849a9e`
- qd-proactive-scope0 符合序列 `0c6430c3aee4f393c333a3be59915cb89b9fe686d35422cb661a3ead32e1869b`
- qd-proactive-scope1 符合序列 `28bbcf1cbfcf83b5515be7bf3000541841dd3f0d487b62b83e3ff636eb4fc5e9`
- qd-proactive-scope1 符合序列 `01ea364304c4c57bdc66468fa6faa743d46003a32dd4bca37f2bddb29770cba6`
- qd-proactive-split1 符合序列 `ecddf0d160a5c9a550790c4fdee28558c00dcfd61e5fdd883fa803ad3216b47c`

### 同層 cgroup 逐頁端點

160、161 各方向共三次。每次寫入前後逐一比較兩側各 8192 個匿名頁的 pagemap 項與 8192 個檔案頁的 mincore 位置。未受壓側的兩組序列在十二個寫入窗內分別保持一致。高比例側有 169 個匿名頁從 present 變為 swapped、512 個檔案頁失去駐留，半額側分別為 180、532。禁止匿名頁改映其他駐留頁框。頁框及交換項原值只留在 guest 記憶體，序列只記變動數。無法由檔案駐留判斷頁框身分，亦不能排除取樣之間短暫改變後復原。

- 160 映像 SHA-256 `0bf04ec73898c46991afa2391c8073694bf93d9f65ba89722a0d3e2955656ebe`
- qd-proactive-scope0 符合序列 `09686aed99fc384b940e9cd5c770db93ea042bd9a1d6511b6230ec79224cbed3`
- qd-proactive-scope1 符合序列 `9e5265b6d39f3b98d6ae63a7034f89c1507e53711689749ca7e9bd2d63c81035`

- 161 映像 SHA-256 `0bf04ec73898c46991afa2391c8073694bf93d9f65ba89722a0d3e2955656ebe`
- qd-proactive-scope0 符合序列 `45c0db7dc4f874a1a035ff3b2df71a49b56d678c9c258c2b7b98ed82019f1d8d`
- qd-proactive-scope0 符合序列 `994da13bb857ea8829d4c5707915cf8fb2da1521506ed76269040986f2fb12f4`
- qd-proactive-scope1 符合序列 `5f227a10f7d5521f0e94b085a0754494a64c76b414101d1e2dd410d9720fffb7`
- qd-proactive-scope1 符合序列 `74d99959eb87936bed1b01c09b5388aeb8c347292dd06ba5a57d6cd1e6d8f4f7`

### 背景票拒絕原因

162、163 以 bg-stop 選用相同 bg-deep 表，另在退役後以命令 43 讀取兩次快照。三次均在完成 14 輪後、優先級 7 的下一輪因 IF 不足停止。該輪原額度 IA 11、IF 14，分配 6、19，兩個類別上限分別為 36、22，但清單只剩 404、17。AF、AA 尚餘 259、793。離線依原表重算需求、剩餘與首個未滿足條件。閒置票查詢全零，退役前拒收。新增分支另經 24612 組合成比較，保留原接受與拒絕結果。

快照僅記錄未過期且沒有在途使用者的主掃描拒絕。零值不能證明沒有原生回收。原生計數仍為全窗差額，無法切分拒絕前後。

- 162 映像 SHA-256 `bb66154f4c9e2dfd2fa883a205119bc1a0e7b3a80864f2767c8778c792b1b684`
- kswapd-bg-deep 符合序列 `b4f998a6714a1359a0e49340cbae378c428a0d5a04415abcab0ddca556feedc0`
- kswapd-bg-stop 符合序列 `d68b351d9b71e8cd88c04dd79dfa97aa43aea7fee982e5c5af7a8930f4288161`
- qd-deep-guard 符合序列 `9db10bc8ded83c5b6013f78a5b8ec4d2b515a0356a02003dd629d4b4e7b45acd`

- 163 映像 SHA-256 `bb66154f4c9e2dfd2fa883a205119bc1a0e7b3a80864f2767c8778c792b1b684`
- kswapd-bg-stop 符合序列 `7884b25596daf151d00dfef6ae996128b736e8f0542adf2a3837c45a5178cc1f`
- kswapd-bg-stop 符合序列 `490f0ca6dd57a4bc207a7289900b497f0a11d8789f35c2e22cc9dc365d21f594`
- kswapd-direct-guard 符合序列 `c6dcbe73599c100cd8c2bb6f1fe90dfcfc99ae25fa20e5dae726963e57404732`
- qd-deep-guard 符合序列 `f31c95ad165b1ab65b5778a2b48d26c017b717b0008dc5242e2c68e5885e1589`
- qd-long-tail-half 符合序列 `a38142297a321b476e70aaae5625690969d96343b91cdf3ccd4929a32a204a5c`
- qd-proactive-half 符合序列 `c8a3cfbaad5e37a3e2c4b3141ffd8479d4c94901de417bfbc8d19ab1d43c49e7`
- small 符合序列 `4201ece4363b6dff6493cf7be4a5981d56e1fd4cf1a24bd445f400ea65b4ed77`

### 大額列保留更多檔案候選

164、165 的 bg-reserve 只改大於 1024 的列，當輪 IF 名額由 576 降至 384，餘額給 IA。三次均接手 17 輪，四類取用 1628、1727、1597、1078 頁。第 18 輪優先級 4，需求 IA 55、IF 167，剩餘 IA 164、IF 65。再次因 IF 不足拒絕。全窗原生實收仍有 3102 至 3370 頁。相較 bg-stop 延長三輪，但預選檔案實收從 1775 降至 1727 頁。延長輪數不等於提高實收。

- 164 映像 SHA-256 `bb66154f4c9e2dfd2fa883a205119bc1a0e7b3a80864f2767c8778c792b1b684`
- kswapd-bg-reserve 符合序列 `52cbe85ad75eb0aa5fd806374b9b35ede66edad9ebb711c8267a7d03dbe28f41`
- kswapd-bg-reserve 符合序列 `4a8e697436bed159d53c0d1350c0eda0308d46a41d93ecfbc0cebdea3cf02042`
- kswapd-bg-stop 符合序列 `c2463657c960b35c19a604acd2c00536b6b8212d0a02ecbb1be0dd7dbd164c6c`

- 165 映像 SHA-256 `bb66154f4c9e2dfd2fa883a205119bc1a0e7b3a80864f2767c8778c792b1b684`
- kswapd-bg-deep 符合序列 `94f17cdd1b19f37be5a93c9d626e25bae4482e09994ef5811196873872a81af7`
- kswapd-bg-reserve 符合序列 `e8758f8d95525a071550b6c384b72532abedfaaac19b1a8fe58d3260a817fb1e`
- kswapd-bg-wide 符合序列 `8feb793190e26718a748d922a89bf9e9b722cb4eb49e64570d0d172baf0ec3b6`
- qd-deep-guard 符合序列 `0a97f1b19b9c79df8fbce092f4d68658273ebb7c37f052065a115c6713a847d9`

### 預先指定第二種分配

命令 44 只在主表 IF 超出剩餘量時檢查備案。daemon 對預算 4 至 512 提交向上取整的 2/7 檔案額度，餘數給匿名頁。零值停用，核心不得自行改比例，兩側仍受候選餘量與當輪上限約束。拒絕快照的需求欄保留主表，檢查器另重算第二種分配能否採用。

166、167 三次均在第 18 輪由 IA 55、IF 167 改用 158、64，簽發額度仍為 222 頁。四類共取用 1786、1791、1670、1129 頁。第 19 輪 IA 僅餘 6，IF 餘 1，退回原生路徑。整窗原生實收另有 2918 至 3161 頁。另驗證短寫、保留位、無主表、同額或超額備案、末列合法邊界與重複提交。

- 166 映像 SHA-256 `18c2d4a8d778888515f3da941576ab8c021e11fa5238d9b6ef95ee0c174abf40`
- kswapd-bg-alt 符合序列 `fdc6ddffcd8f715edd2dcf0713f71a698512a8621efcccd31afdf8177cf3ad5e`
- kswapd-bg-alt 符合序列 `2854b3e23d592631a4e17dc220dfca3537628222033a24041f00ce790799887b`
- kswapd-bg-reserve 符合序列 `64f5b4994cd51c03322f0278e4939632256d23ec02ce768d813564b47e8f4b4b`

- 167 映像 SHA-256 `18c2d4a8d778888515f3da941576ab8c021e11fa5238d9b6ef95ee0c174abf40`
- kswapd-bg-alt 符合序列 `61ba3f7e518ca2be607d9068d02eaf927081850a81c8137ab91fb12ff5b1ee81`
- kswapd-bg-stop 符合序列 `bc0a259c88a3a868b2dadb427b59d5337a59dc7c799e53b59ba4e15f269ee291`
- kswapd-bg-wide 符合序列 `e6171a509dd0b9a24cb30a6fda9f42a049333fb5c07348d1601b2f569ed769e9`
- kswapd-direct-guard 符合序列 `1e738eeeaad7c560156862382b0e3b2d8b8da61c9c93f73aa54843903cb5f89a`
- qd-deep-guard 符合序列 `5c863b3d39dd2375a447229cad927b52c936ad8d5f6d9ce26db3297007d006ed`
- qd-long-tail-half 符合序列 `23a5c6d23e3334c20090859c132f2993700e94f8bf7a5cda06fd6d85cf2bfac1`
- qd-proactive-half 符合序列 `f934220946ee271edc8dc629c9cd50cab13608d03f891a59129277ed3f269f7e`

### P9 第一波後縮小候選清單（168、169）

三次獨立開機均在 18 輪後保留原工作集，active file 剩 1,757 頁。原先每類要求 2,048 頁的綁定回傳 EAGAIN。命令 45 改為四類各兩窗，每窗 512 頁由 daemon 選 384 頁，單輪上限 512。新程序連續兩代各排入每類 768 頁，依序由計時器與停止訊號退役。兩代均未取頁，前後四類頁數、PTE、swap、檔案駐留與回收計數一致，未要求總計費位元組固定。讀回正確。這只驗證可重新提交，尚未量到第二波消費或持續服務的空窗。

- 168 映像 SHA-256 `546b4ac6f10bb99aa98d7577c6a002b7ade30f8e15a09f1ae4b456512bc649a3`
- kswapd-bg-alt 符合序列 `362e7f02787a8ed7f520d1900432ab5318891f3532b67798258ccd3dd56f45a9`
- kswapd-bg-compact 符合序列 `cd5b4d61c16bd308db5d81886aee2df487489d978937e49926f1065054e20d43`

- 169 映像 SHA-256 `546b4ac6f10bb99aa98d7577c6a002b7ade30f8e15a09f1ae4b456512bc649a3`
- kswapd-bg-compact 符合序列 `b49d1da95982fefc607f4088d69e3a6411374e97e5d4fecb9153d3c4c20755d3`
- kswapd-bg-compact 符合序列 `d085bf035e75e12dc48038d23da600ac43f43b23d428b16467a88db0325bc3fc`
- kswapd-bg-wide 符合序列 `b061351910ca53e73b106ddff675657e4b50ec8e55475d33f0b2c3611604dc81`
- qd-deep-guard 符合序列 `c81cfa7316a7deaa335c06f7905493dad177d646b1a33a15c5526a21a16982dc`
- qd-long-tail-half 符合序列 `74b86e78a1e77c11a5ded454fa0e796cea811afc5efe1e25ad1391392c12c775`
- qd-wide-guard 符合序列 `c14492278cb9a0dd833805fbc17c2b50aa540d00d04e53143bb3d49579846988`

### P9 同一 daemon 跨兩次背景壓力（171–175）

第 170 組命令列名稱錯誤，未開機。171 重建工作集後 AF 少 31 頁。加入暖頁前排空及短暫等待後，172 第二波有 16 輪，備用分配尚需 63 頁 IF，當時只有 53 頁，未達兩波都實際採用備用表的門檻。這份紀錄用舊表判讀，換表後雜湊也不同。173 及 174 各有兩次符合、一次失敗。前者兩波之間多掃 10 頁，後者第二波觸發前已有回收。均保留失敗。另測原 ALT 與閒置小清單。

bg-refresh 沿用命令 44。當上一次回收退役時 IF 剩餘少於 IA，daemon 把下一張票的備用 IF 配額從向上取整的 2B/7 調為 B/5（4 至 512 頁），閒置退役保留此決策。判讀器由退役資料重建表雜湊，逐列核對實際選擇和容量限制。記錄 EAGAIN、EBUSY、EINTR 及結束前的重試。兩波之間先確認退役與綁定失敗，保留 500 ms 觀察期，再讀回全部原資料，重建匿名映射內容及四類分布。等待新票後才開始第二次填充，兩次 S0/S1 間核對系統與群組沒有額外掃描或實收，重建時允許降級計數增加。

175 三次各由第 2、5 代接手 18、17 輪，首波之後第 3 代成功前各遇 16 至 17 次 EAGAIN。第二波均使用備用表且有優先級 1 大額列，整窗另有 3151 至 3152 頁實收。均無直接回收或 OOM，讀回成功。這是有空窗且重建工作集的測試，尚未證明持續壓力可無縫換票。

- 171 映像 SHA-256 `546b4ac6f10bb99aa98d7577c6a002b7ade30f8e15a09f1ae4b456512bc649a3`
- kswapd-bg-compact 符合序列 `e69b94e7b1c9ad2114cdbb16e9adadb2749ee3527d56fe37085036a3f5536d9e`
- kswapd-bg-refresh 失敗序列 `cdc27171792a68c2d72b9952904a501c94c3d1eee2953cd9321d015953fa2ae9`

- 172 映像 SHA-256 `546b4ac6f10bb99aa98d7577c6a002b7ade30f8e15a09f1ae4b456512bc649a3`
- kswapd-bg-refresh 失敗序列 `4714ed022d8fb33836d9b172d19c4dbf0e64d8f9f9fcc8a9ad2f4cd9b4fb7fb9`

- 173 映像 SHA-256 `546b4ac6f10bb99aa98d7577c6a002b7ade30f8e15a09f1ae4b456512bc649a3`
- kswapd-bg-refresh 符合序列 `a95533194aa297695b449457cf804c2100d4bd97d25d4712ec6f80f69abe9f68`
- kswapd-bg-refresh 失敗序列 `de86886c65c0e44fef0897c012c1f302b607e696485e52e887ef094f534535fc`
- kswapd-bg-refresh 符合序列 `847fc6fc1b1c29d5273237e9a6dbdf7b2b74d2a32f885ff244d2a7cad2e56e36`

- 174 映像 SHA-256 `546b4ac6f10bb99aa98d7577c6a002b7ade30f8e15a09f1ae4b456512bc649a3`
- kswapd-bg-alt 符合序列 `bab4baaf3292aebe4689bc9e84b277dd3594898df577c47fd0d81e380fd99cc3`
- kswapd-bg-compact 符合序列 `ababaf86cf9ff3fb1d9ecdf56bea713ad4f52523bb9cfb893b5dbd1b4e0b1d10`
- kswapd-bg-refresh 符合序列 `37db54021a73753a4b583d733d62b294ef1efef4ddd271696af69f8e5580048e`
- kswapd-bg-refresh 符合序列 `df76c67422d24e2b4d2cf0f2ced4707b09e4563c24c7890861de678943f240af`
- kswapd-bg-refresh 失敗序列 `dcc8e277b0d2192fff2d1239cf6d8d78d3ba570ba85623e7358edfcf8748861c`

- 175 映像 SHA-256 `546b4ac6f10bb99aa98d7577c6a002b7ade30f8e15a09f1ae4b456512bc649a3`
- kswapd-bg-refresh 符合序列 `ff846f48700257207642a9a5a9269f4d11adf606608bae36bc2d4c473c46c760`
- kswapd-bg-refresh 符合序列 `ccab9fa663390c319fa1a044e6e0bede15b756c6b2fb52c9f39388fa586fdde0`
- kswapd-bg-refresh 符合序列 `05bbc63ab44673ab5036615f0ea3a25e00af9a56aafe7fecdbbad0b11412314c`

### P9 不喚醒工作負載的第二波背景壓力（176–181）

沿用第一波映射和交換狀態。原 daemon 已停止，新 daemon 的第一張小清單閒置退役，再以第二張承受下一波。要求前窗終點等於後窗起點，按新增 swapped PTE 核對新增 pageout，以 swap 計費減 swapcache 的增量核對匿名實收。每波都要求無直接回收，最後才喚醒工作負載逐位元組核對。

176 小清單第二波未取頁。177 加入退役查詢，三次均回報優先級 11、僅需一頁檔案頁，混合票因權重條件退出。兩次準備和觸發時 min 不同，三次均未達原四類消費門檻。保留 kswapd-bg-continue 探索窗。另立 trim 與 trim-guard，在同一隔離條件下暫停動態水位提升，結束後還原。178 兩組均遇可降級匿名頁但需求為零，當時核心與判讀都要求整個遮罩為零。修正後要求不得降級檔案頁、匿名掃描與匿名降級需求均為零，原負對照回放符合，正例仍失敗。

命令 46 共用命令 45 的四類格式。daemon 指定僅取 inactive file，每輪最多 512 頁，核心限制為 kswapd cache trim，排除匿名重平衡，拒絕非零匿名分配。179–181 新模式五次均接手九輪，檔案頁取用、隔離、實收均為 660，其他三類未取。後續需要 558 頁，超過表上限且剩餘僅 108。整窗四次通過，額外實收 3069 至 3938 頁。另一次 swap-in 增加 5，整窗失敗。三次舊票負對照均未取頁。這些數字不能推出效能改善、四類持續消費或無縫換票。

另驗過短回覆、最後一列混入匿名或少配一頁、重複提交、提前讀退役原因與閒置重讀。179 正反兩份序列共 22 個欄位變造全拒收。原有小清單、重建負載和直接壓力負對照另行回歸。

- 176 映像 SHA-256 `546b4ac6f10bb99aa98d7577c6a002b7ade30f8e15a09f1ae4b456512bc649a3`
- kswapd-bg-continue 失敗序列 `49b815581bd17fea667fd2a30748a601f7ed2236b32d939aef5ed21354339cc8`

- 177 映像 SHA-256 `4298d187303c73dd422ceceb2683a286264f4152fd84fdb8c97ed88240c20a3e`
- kswapd-bg-continue 失敗序列 `25dee83e5422796a13590ef7c4bae22561a52ade941803e45248efe61862d703`
- kswapd-bg-continue 失敗序列 `d8ea394cf3add6c3bc6a9f03e10f1974ed515971f4001c3726fd86d26df63340`
- kswapd-bg-continue 失敗序列 `0b36449e698dc00389e284a1b95081d35da48bfdb29b7103a2c1d8f1bb870d6d`

- 178 映像 SHA-256 `fca96d01d34d00e1eba3d74c94a231608850905238324875f0239e6c2aff192a`
- kswapd-bg-trim-guard 原判失敗，修正遮罩判讀後回放符合，序列 `01b64fb0afb35cd126d963ac6a763951f1674797e9afec2f8c3b1f1526f428a4`
- kswapd-bg-trim 失敗序列 `ae6937df605463af7478b452dd69f2b81d87816c99e58dad62dcd259d5d08760`

- 179 映像 SHA-256 `8449fbb33e9e29894e30a004f690599d1b069cbe786943d296e5b1e46b033582`
- kswapd-bg-trim-guard 符合序列 `2a931363e15ee3905375243e21303cf6d569495e55e70807ab7861641f9acbe1`
- kswapd-bg-trim 符合序列 `0b5005155ad0425910086c0d1ae9c8f0b8b7956d1159e574ddc73a2af9c4e8a5`
- qd-deep-guard 符合序列 `9ee9c7df4b2561f2214910b14679e6be994d9f719adbbf98da2e99f95026e69e`

- 180 映像 SHA-256 `8449fbb33e9e29894e30a004f690599d1b069cbe786943d296e5b1e46b033582`
- kswapd-bg-compact 符合序列 `721ce7dfa665dc43d75e501d787f9ff0ceb64059928bce2bbfd1c012e9df8f88`
- kswapd-bg-refresh 符合序列 `efc821153552c1f587d3fcb71cd5b783e31f5d3455c09b988b00c83134d90a3e`
- kswapd-bg-trim-guard 符合序列 `96aaa3d0ea4cc86c802ee04ab8bd629229fb0709c2156759625303c7bdd76c7f`
- kswapd-bg-trim-guard 符合序列 `e50a7097e18a6d076ec5b36704c51eecc9154bfb58cf0a9771f3c7309e5b66d3`
- kswapd-bg-trim 失敗序列 `f3cf64f508b720f4c080beefbe602e71a0b31e46850192807a9676f867100d4e`
- kswapd-bg-trim 符合序列 `104bb7a245b45d3f61f7c128b9a75509e4d217046082c8d628425d02dc8bbd9c`
- qd-bg-guard 符合序列 `68217f9048bdfed4377bbf6799f071aae88f919e56378659e5d88ad25e9aff64`

- 181 映像 SHA-256 `8449fbb33e9e29894e30a004f690599d1b069cbe786943d296e5b1e46b033582`
- kswapd-bg-trim 符合序列 `182334ff27d53e18479cb9c4f1ad18d7a00fc0756ea45510b5e23cb0bb31f6ff`
- kswapd-bg-trim 符合序列 `8cc15eea69054e26589edfea2920fa3d96a3cc5ac4a9158d06aa25bbfea91948`

### P9 僅持有 inactive file 的第二波（182–185）

命令 47 只提供五窗各 512 頁的 inactive file，daemon 每窗選 448 頁。每輪 1 至 2048 頁由表格核准全額或以零拒絕。核心限定原有 cache trim 路徑並禁用票上降級，匿名、active 兩類的候選、排隊與取用計數全部為零。沿用原工作集、相同水位設定與跨波交換帳務。

182 首次判讀漏登名稱，修正後同份原始序列通過，另列。183–185 的六次開機有五次整窗符合，另一次填充時已發生回收，在第二波開始前中止。五次均接手 17 輪，逐輪實際取用等於檔案掃描量，累計 2151 頁均隔離且實收。下一輪需 92 頁，餘 89 頁，停止原因為 IF 不足。第二波整窗另有 1481 至 2326 頁實收。不同開機的額外實收有變動，沒有據此推算加速比。

184 的 qd-file-guard 漏列 guest 啟動清單，實際跑成其他模式，判讀器拒收。185 修正後兩次通過。另查五窗身分及旗標、排他綁定、長度、保留欄、末窗遮罩、序號、預算上下界、重複提交、退役前讀取和退役後重讀。C11 合成測試與 Python 重算涵蓋 2048 頁上界及過期丟棄。另行回歸混合票、檔案小票、直接壓力與重建負載。

- 182 映像 SHA-256 `b98616b4b1eca63ca24f0a4e7f43aaa79cd0235253e4cd333597d2abfc13a4ce`
- kswapd-bg-file 初次判讀器缺策略名稱，補登後回放符合，序列 `d81b0161e31b2adf57332fd26295a24f1822043c0feab214ab8b26071b7ec711`

- 183 映像 SHA-256 `b98616b4b1eca63ca24f0a4e7f43aaa79cd0235253e4cd333597d2abfc13a4ce`
- kswapd-bg-file 失敗序列 `fb0209cc619889b209f1452dd8f88e3ede37de747a68fc2eb26dedbafe8fea81`
- kswapd-bg-file 符合序列 `474b21bf8a856bb78f42f2e38f347cc78523b491c9554d309b93c66eb5ea03af`
- kswapd-bg-file 符合序列 `9f373c4eb1e85c3fa95c3128baf437e699aff983bd8585520a2354e3cd25885d`
- kswapd-bg-trim-guard 符合序列 `8d01676e9d4be542a6ac668a2ceb47f3cdd01fdd7bab8356194a5702c873c9a6`
- kswapd-bg-trim 符合序列 `cfdb171520c46d8dc6ddda4ea60131153bbfb44116069099e571be308b83e080`

- 184 映像 SHA-256 `b98616b4b1eca63ca24f0a4e7f43aaa79cd0235253e4cd333597d2abfc13a4ce`
- kswapd-bg-file 符合序列 `0f52ee3ecb7380891adb28398a607b0821d8567cef1331e1a6bed36784b927d4`
- kswapd-bg-file 符合序列 `f509ead1f51cc740ae0ded08649aac52123e5f88d4edc9cffe87187028627cab`
- kswapd-bg-refresh 符合序列 `fc48eeded5055f4356addd0c9ac7bccbb726309540e3fb42b4b52d6cd0acc0b0`
- qd-file-guard 失敗序列 `46a1ae4f162e896f993a96c7488a1b867f44ae387dcb7e9bc252f7ffdba25333`
- qd-long-tail-half 符合序列 `fc919917b6d2377e2a9fa6023dcd9724310a13d6dfd4ebeeac37170789a9ade6`

- 185 映像 SHA-256 `b98616b4b1eca63ca24f0a4e7f43aaa79cd0235253e4cd333597d2abfc13a4ce`
- kswapd-bg-file 符合序列 `8e1f2ea1ca55790387c07604fad3208d2b3ee5dc2dff596d2ce85d1cb3154f50`
- qd-file-guard 符合序列 `4c2dcf27caaf3bb004f00be706f02e77a67ae142cdd75615d761577f514654b8`
- qd-file-guard 符合序列 `88e6d51f28ad7f4a533dcafccd6ccbbcb39a2ad63b80cc099dc50b1dd13ba13c`

### P9 動態末窗與使用者配額對照（186–188）

命令 48 提供五個 512 頁的完整窗和 1 至 512 頁的末窗。核心按實際候選數限制每個遮罩，拒絕整張空清單。daemon 可自行選取任意非空子集並對每個預算授權全額或拒絕。原本每類固定額度的其他命令維持不變。

186 全選取得 2893 頁後實收 2892 頁，遇到只要求匿名頁的下一輪。判讀器初判未涵蓋這種退出，補核正匿名需求、檔案需求與上限為零、票上有餘額後回放通過。另兩種策略原判通過。187 交錯重跑九次如下。數字為第二波，兩波之間不喚醒工作負載。

| daemon 決策 | 整窗通過 | 取用且實收檔案頁 | 額外實收 | 退出條件 |
| --- | --- | --- | --- | --- |
| 全選 | 3/3 | 2797 或 2892 | 552–1654 | 剩 1 頁，檔案駐留減量等於票上實收，下一輪要求匿名頁 |
| 每窗向上取半 | 3/3 | 1218 | 2382–3297 | 下一輪需 837 頁，餘 229 |
| 全選但拒絕超過 512 頁的列 | 2/3 | 660 | 3652–3774 | 票上仍有足夠頁數，daemon 拒絕 558 頁列 |

限額組另一次準備時已多掃三頁。188 補跑限額組符合，五窗回歸則在準備期中止。兩次末窗邊界測試均為 333 頁，索引 332 可單獨提交且重讀退役計數一致。空清單、索引 333、非零保留欄、末列少配和重複提交都拒絕。另以合成測試覆蓋 1、333、511、512 頁和錯誤長度。各組有原生匿名實收，駐留減量相符尚不足以核對留下的檔案頁身分。

- 186 映像 SHA-256 `86898847f5361cbbf22cf7d179d1d85ea9b39f2ef38215fe5cbd9df5363e46be`
- kswapd-bg-span-cap 符合序列 `5e3450388d979fcafbac9b272302d8a27f94124d251197e6bf654ff4e262f912`
- kswapd-bg-span-half 符合序列 `a49463aad739ab25955bb6ac0bcffd18aca2ccdf6a2008e261b3f680098780a1`
- kswapd-bg-span 初判未涵蓋退出原因，補核後回放符合，序列 `2fc052328c4610be08106cd9d84c20e2ddd41619a8aec3171c4959c85d8dce1d`

- 187 映像 SHA-256 `86898847f5361cbbf22cf7d179d1d85ea9b39f2ef38215fe5cbd9df5363e46be`
- kswapd-bg-span-cap 失敗序列 `693bc5d2c24e53a42ae0b674c1df8cd48f59916e6bcdb1550c2e4d9d19d36a7d`
- kswapd-bg-span-cap 符合序列 `293152fada52b3e404302f3b1d94717572945e183916fe65ad3bda85020dc6c8`
- kswapd-bg-span-cap 符合序列 `3f3d285c51ef6ce46b8233559fec820017fcb3062efd42297a531dfc0af11802`
- kswapd-bg-span-half 符合序列 `69f5cc079a5655e027ee06ea4781e9d02291222c242052b1b9c3496fba653d49`
- kswapd-bg-span-half 符合序列 `af0aaa5d3015d6dea43e4a3dfcd8facdbdfbc9e509612983afc3b68c964ccbdb`
- kswapd-bg-span-half 符合序列 `9d693b01cc7e6ec21ec78bc59bdb044cb6a28646b35032539a5c5a3903f8e965`
- kswapd-bg-span 符合序列 `3f7683193c3def31be0fb91c1e58f532258e1f01def943ec1ec1071677c76ec4`
- kswapd-bg-span 符合序列 `25b5bee536a6c9ab8c6c9ba63f987306bc9859e1bb73d1fd1bcbe1db77047255`
- kswapd-bg-span 符合序列 `7a442094d3d01258cd626abc049e8592a9f6bea562747ce42954d71756c807d5`

- 188 映像 SHA-256 `86898847f5361cbbf22cf7d179d1d85ea9b39f2ef38215fe5cbd9df5363e46be`
- kswapd-bg-endguard 符合序列 `a15875a3dfd378f8941e9398dbf568a45418a64caf3b602a0f06462d7adb135e`
- kswapd-bg-endguard 符合序列 `61d1db494473ba822a48dca550208244476f89541ad670a6b5205ffc807a4d3e`
- kswapd-bg-file 失敗序列 `1aeea631b05add6a2258e0d84e9b8c71f261a0e144181294557be27f7717d9b9`
- kswapd-bg-span-cap 符合序列 `12f1892be91d883afcd50814432c321988a4b914650ba90231aef20ac2548feb`

### P9 由 daemon 指定留下的單頁（189–191）

只對純檔案票開啟既有 UP_PRE_INDICES。daemon 以可讀的映射 fd 在提交前每次查最多 64 個檔案頁偏移。按清單順序保留第一頁或最後一頁，提交其餘遮罩。guest 在第二波前後分別輸出全部 8192 頁的 mincore 向量。回放要求候選無重複、原先都駐留、所選全部消費並實收、留下的頁仍在且沒有其他駐留差異。

189 首頁組準備時提前回收，末頁組符合。190 六次交錯五次整窗符合，一次觸發前回收。191 四次全部符合。另有兩次 fd 對照通過，末窗最後一頁只回一筆且尾部清零，超出範圍、錯序號、無效 fd、不同映射與提交後查詢均被拒絕。C11 與 Python 另驗短窗長度、偏移缺漏、重複、分段順序及互換策略標記。

[配對檢查](../source/check_keep_pair.py)依序接收首頁組與末頁組兩份原始序列，先各自完整回放，再要求兩次施壓前的駐留向量與有序候選完全相同。以相鄰兩次預排為一對，190 的三對中第一對符合，第二對缺有效窗，第三對初始工作集不同。191 兩對均符合。三對各有 2893 個候選，兩端分別為檔案頁偏移 3609 和 6434，兩側各實收 2892 頁。交換保留策略後，末端駐留差異精確限於這兩個位置。這項結果只對應第二波的檔案集合，仍有原生匿名實收，無法推論其他入口、跨輪同一 folio 或效能。

- 189 映像 SHA-256 `717de5b9195f35e215ca6cf00717ef8e38011ee7f2b77c04b3500b040d7ca4fb`
- kswapd-bg-span-first 失敗序列 `8d1af22a9ad0adbb184671c4e5715183f37394d8b108193a6c71f3895e90e835`
- kswapd-bg-span-last 符合序列 `27b3f033421db4a1df2b30d61c219f1d7536285959a2e311527e1b7df148a6e4`

- 190 映像 SHA-256 `717de5b9195f35e215ca6cf00717ef8e38011ee7f2b77c04b3500b040d7ca4fb`
- kswapd-bg-span-first 失敗序列 `369b582aec926ced487ae2d60484a1c6e50a7faaace3e2b478723cf70e7e4954`
- kswapd-bg-span-first 符合序列 `5b011776c87cb0b8604e2b6c4fd6855e1855d07a8ba7754603ad44ebdc98c0ee`
- kswapd-bg-span-first 符合序列 `38df00258153e3619bda3a76dfe575b4f66ece73b69879cc07d6fdbefd649a84`
- kswapd-bg-span-last 符合序列 `3018c3329d81b744a7ffdc59eaf9015160915334e48d4ee7fd5037f25faaa9e7`
- kswapd-bg-span-last 符合序列 `9cc2e7f6a70accfe170c57275f775290fddf24b8e32d15b1cb5b4fa3589afb33`
- kswapd-bg-span-last 符合序列 `36ee2353aeb57201ea6449dcfefcb0f522e38c3c349ec31ea5e0daa09ea47d63`

- 191 映像 SHA-256 `717de5b9195f35e215ca6cf00717ef8e38011ee7f2b77c04b3500b040d7ca4fb`
- kswapd-bg-offsetguard 符合序列 `7601bd0b0c6a27f11eb3e01d89486f5602659687a11e0c30012d79a7b504b3eb`
- kswapd-bg-offsetguard 符合序列 `232f7fd8e16d3a0634b90c406f9ebe531b2aa724406253ada8e0c2309a3f9037`
- kswapd-bg-span-first 符合序列 `9d0847099fad1284c4fe81f852720f668d8673721fd9d982bbb5e58db6cee35d`
- kswapd-bg-span-first 符合序列 `57546b454bf02066b0a712cc0dffc5fa14c32926b328b876020917b97b73298d`
- kswapd-bg-span-last 符合序列 `4f77e56877264a333b58e30ee1220df8e29084f7f7cb3c68b17d26baff1bc955`
- kswapd-bg-span-last 符合序列 `de424f787da6ac53d74fd5eb841802bf628a85124ec6b753677e41bfa48fe48b`

### P10 同節點兩個同層 cgroup 並行提交（192–193）

兩個獨立寫入程序分別固定於 CPU 0、1，在同一閘門放行後各寫一次 2 MiB memory.reclaim。兩個群組各有獨立負載、策略與頁面讀回。交換 75% 與 50% 匿名降級策略，檢查各群組的快照、序號、實際降級量、換出、實收與全域合計。單調時鐘僅包住 write，區間相交可能包含排程延遲，無法由此認定核心同時消費。

六次有五次完整符合，計時交集 4389873 至 5261573 ns。按 inactive anon、inactive file、active file、active anon 順序，75% 組消費 169、512、371、1401 頁，50% 組消費 180、532、398、894 頁，策略換邊後結果跟著交換。192 的 concurrent0 第零組檔案票只實收 509 頁，快照實收 539 頁，換出 188 頁也多於票內的 168 頁，拒收。第 193 組另有兩次循序對照與一次互斥檢查符合。仍須定位票外差額。

- 192 映像 SHA-256 `d49ba06d381f7addd908fd62bcbd966dae1b445262225cd36900ea33262cae49`
- qd-proactive-concurrent0 失敗序列 `7085242ad242b4d5ccf81b37aa38a71acb51fba3b3ebfcce036393f8bd8e53f9`
- qd-proactive-concurrent1 符合序列 `6071784b2f1929e7dbc00c9885bc9d1fb3ce0f200849d1b6768d8101044ef8cc`

- 193 映像 SHA-256 `d49ba06d381f7addd908fd62bcbd966dae1b445262225cd36900ea33262cae49`
- qd-peer-guard 符合序列 `675d807754a4b39acd1d8bb774a9063f9bc20a465dce34eb1b33140b5e508d12`
- qd-proactive-concurrent0 符合序列 `df4407db5958fbe93ba5135da09af311b6fcca7b649c5cab54c9f61f22e5fd71`
- qd-proactive-concurrent0 符合序列 `af5ebd1f0edeb16cb1a5675c4cb99f17a8c0897f9bfba78cd6ff1221e5fa75a2`
- qd-proactive-concurrent1 符合序列 `954397c3adab44c8068f94716cc7e747dfe6fbb7612d643702ca977c1b7fa6c0`
- qd-proactive-concurrent1 符合序列 `245c56149316bbb1eab5ffa17cbc14f951988555d3a39bd8655113bff462165a`
- qd-proactive-scope0 符合序列 `fbfa9b3361b72c306f5a0009306af0b3b282ea43c2cc144858fae99be10e9e3e`
- qd-proactive-scope1 符合序列 `3d7ea7f22331319c02bb49899a01ea6594de4d6746ac3f00d1c8a95aaba167f1`

### P9 同一張票從純檔案掃描轉入匿名掃描（194–196）

指令 49 提供五窗 inactive anon 和六窗 inactive file，最後一窗可短。daemon 選全部匿名頁、檔案頁保留第一頁。兩張額度表各列可拒絕或照原額接手，只有當次被要求的類別可用。匿名掃描須檔案上限為零且沒有可執行的 active 降級。沿用所有權、交換、期限與 I/O 檢查。最多記錄 64 輪。原生路徑仍決定掃描需求、輪次及壓力目標。

194 對照兩次符合。第一次介面檢查在第一波後仍可取得大票，未進入拒收測試。195、196 統一關閉 guest 水位提升後復原，兩次都驗過缺任一類、超出末窗、部分額度、零列非零、保留欄、重複提交七種拒收與退役重讀。195 首次跨類別僅取 1 匿名頁，既有檢查要求全數新寫出而拒收。依原始候選旗標及每輪 FIFO 核對，該頁已是未映射乾淨 swapcache，實收 1、新寫出 0。該版遇 active 非零即退出，依該版退出規則回放。後續依 shrink_list 的 may_deactivate 判斷實際能否降級。

196 三次新開機均為 42 輪檔案、19 輪匿名。各實收檔案 2892 頁與乾淨 swapcache 376 頁，另 1692 頁新寫出。下一輪需求 686 大於餘額 492，拒絕並釋放。票外實收分別為 686、998、1269 頁。另一次舊檔案票回歸符合。讀回逐位元組核對。沒有將寫出計入即時實收。

- 194 映像 SHA-256 `56cb1052ed01ebcddaec3c10e6b3aa6dc7e8abcdac6ee2a8b7e0e96c718aecb1`
- kswapd-bg-pairguard 失敗序列 `ed4d5605eec9177d094a4d8c6fde365922eb61547d6259d5c6c17077a018dce1`
- kswapd-bg-span 符合序列 `4f30d75f73dc97c15bcc17eeb4b89f81ac28f9fa404a345ec1816a92128b55d5`
- kswapd-bg-trim-guard 符合序列 `1ecc883c863a9d5db1c585ef5145b4090f4ea272f1ad3321c9878cc8abbe4b91`

- 195 映像 SHA-256 `56cb1052ed01ebcddaec3c10e6b3aa6dc7e8abcdac6ee2a8b7e0e96c718aecb1`
- kswapd-bg-pair 初判未涵蓋既有 swapcache，補核後回放符合，序列 `90ddcb6671e344603e0859a150f2882f04d8d8cc525408c72f10d1202f14a39c`
- kswapd-bg-pairguard 符合序列 `116a2ca7e645b2cec198d7d41110edb70b3f414d50aec8672d483a6aa87d2565`

- 196 映像 SHA-256 `d74b8d044573ee8e82bae726049aa6934d834450d1681a0e9b44dbe4a5c29eb0`
- kswapd-bg-pair 符合序列 `f405b70b2bcbe9b9e0ef21b7e5045547d61f92beb08b605651d7cae01d8bbe13`
- kswapd-bg-pair 符合序列 `3136209b12ec7b03d035192351d8e2601e0a2e46958d46b893c9b18c3e56d1c4`
- kswapd-bg-pair 符合序列 `6743455967cb5bb021909de198a5e7b38ec159d4f5bbda06f1b7d93357663bb0`
- kswapd-bg-pairguard 符合序列 `10f8624898e8108d8bdd136c62c0c0cb52db86e866b4c2b991f6ea14cea413f9`
- kswapd-bg-span 符合序列 `b84824ffe79323a598baa032e9cdcd8515d8e8875b4cd1f9dfa1fd0870e6e00c`

### P9 增加匿名頁候選（197–198）

指令 50 增至七窗 3584 頁匿名候選，檔案六窗及原額規則不變。六次新開機一次第二波準備時已發生回收，拒收。四次達到 64 輪紀錄上限，未寫入第 65 列。分別為 42 輪檔案、22 輪匿名，實收 2892 頁檔案與 376 頁 swapcache，新寫出 2381 頁，票外仍實收 1133 至 1380 頁。舊指令 49 回歸一次符合。

另一次 61 輪後停止，原先只接受票先退役，初判拒收。新增停止時仍有票的獨立檢查，要求無拒因、無退役等待、仍有餘額、目標群組無任何額外掃描、實收、降級或寫出。此窗的目標掃描 4960 頁與實收 3268 頁均與票內相符，另寫出 1692 頁。其餘五次未重現此結果。僅此窗對帳符合，並未證實原生路徑可以移除。

- 197 映像 SHA-256 `e0bcae91e305178f74864bf26a84ed05d51b46a90270bd66f67c3a45768e8870`
- kswapd-bg-long 失敗序列 `e84f965f881ceec672aae73a0f14fe03ef2cd1f5760a23ec5f8a59f18beab12c`
- kswapd-bg-long 初判未涵蓋停止時仍有票，補核後回放符合，序列 `40f522c40529cc0b8a0bdae6d6ca794c63a766960f61300c6170aff105836dc4`
- kswapd-bg-long 符合序列 `21a5cd62d6b8071939e576593779266b062c34fc1eab38e9589cd5b49983b506`
- kswapd-bg-pair 符合序列 `8e3f1de6c90954e5cd6467c5fce12f5bf3255d68ee720332ca8c63a603be74df`

- 198 映像 SHA-256 `e0bcae91e305178f74864bf26a84ed05d51b46a90270bd66f67c3a45768e8870`
- kswapd-bg-long 符合序列 `0fb3cf199845e4250c1c78ac20f0ab22d3ace38f1446818230937f884fabc589`
- kswapd-bg-long 符合序列 `2138a09aa946f296b7b5cc53c8b3f658225483726ed344e7a89c09f4ec430009`
- kswapd-bg-long 符合序列 `25f4c23d9f6d92cb611914527ec1d196afee1dd2f5a9e79d2f621a7db3175701`

### P9 延長紀錄且保持相同清單（199–200）

指令 51 延用七窗匿名與六窗檔案，僅增加 32 列非活躍類別記帳，指令 52 專用於退役。多餘欄位須為零，主表和延伸表合計最多 96 列。第 199 組使用未提交的初版，重查編譯警告發現釋放時對無配額票缺少條件保護，整組保留為前測，不能用於修正後版本。

第 200 組重建無警告。五項 controls 與 mix-anon 回歸符合。第二波的 96 列版三次皆通過對帳，兩次執行 71 輪後餘額 150 小於需求 686，票外實收分別 686、1221 頁。一次 62 輪後工作結束，目標群組沒有票外差額。舊 64 列版另一次達上限，票外實收 1222 頁。各窗均實收 2892 頁檔案、376 頁既有 swapcache。延後退出仍可能有票外實收，不能從單次差異推論改善幅度。

- 199 映像 SHA-256 `f5ee6c50542ca5b7a5cae384500e07b92acfe00983fe185ea9013326b880e151`
- kswapd-bg-log 符合序列 `4265512a18d06e1f31d512276dfdf766cb7def390bdaebdc44dd883d7a203023`
- kswapd-bg-log 符合序列 `ca5e5c870ef094da898fae75ba6350d2f0913fe6c61d2c8a936de84cbbaddfef`
- kswapd-bg-log 符合序列 `600aa1bfee53be6cd819626579843f2812fc9d5c177a4bd88a23aeec30df34d9`
- kswapd-bg-long 符合序列 `d139bfd1fe15ad988d5db7e49ede126172343e4206be3f0c7c8ae39ab37a54bd`

- 200 映像 SHA-256 `da5b115acd4a3adcc9ca62927a55ea07515b1c9dded5291c7b8c46d9809ae802`
- controls 符合序列 `905316c25db3266f6a7a8600d3ccb11b1e793320ac689eaea2ee78f4858090ad`
- kswapd-bg-log 符合序列 `33365c5a508daf376582841361d47f01e33bae154a7f4b637007b17dbda9f645`
- kswapd-bg-log 符合序列 `579c415dc8a68a208787601e332dbadb0501d96369b50afafadd19e5566c1663`
- kswapd-bg-log 符合序列 `35ff827701a322184f824bfe556666406705a36d1c3c42ce4796770a515e1df9`
- kswapd-bg-long 符合序列 `89a0aa131ca5f7628dc9965136445c173d7ec73381550a116f24999336b60daa`
- mix-anon 符合序列 `68b90996d688362c6fde114559a117e83c6bede9f0180602ade14fc7a73d0f53`

### P10 同層回收核心區間（201–202）

指令 53 選用獨立的時間診斷，指令 54 僅在退役且已釋放後回傳。每輪只量第一批 inactive 的 shrink_inactive_list 呼叫起訖，使用單調時鐘。對照組別、寫入 PID、CPU、代號、列號、類別與頁數，區間必須落在同一寫入內，按序不重疊。檢查提前讀取、重讀一致及無效列清零。

六次中五次逐組完整對帳，兩程序的核心呼叫區間每次有 10 到 17 對相交，交集總長 1034328 至 1541995 ns。量測包含可能的搶佔與等待，不能推斷同時持鎖或同時執行指令。另一次第零組掃描 692 頁，比票內 687 頁多 5，檔案實收 516 比票內 515 多 1，拒收。另有未計時的並行與循序回歸各一次符合。

- 201 映像 SHA-256 `02ac9439bd01ac8b6f1325b2fc227fc9f1351bd766b494b6446f19e1e853e595`
- qd-proactive-timed0 符合序列 `4306be8e90025a28e503dac6683367360d3058ea4ec8c9fa96ca783cd1ad4f00`
- qd-proactive-timed1 符合序列 `afcc45a4fe8fd2a10883da8fb1d0ab426481a9d8157424fafe579028e254ac12`

- 202 映像 SHA-256 `02ac9439bd01ac8b6f1325b2fc227fc9f1351bd766b494b6446f19e1e853e595`
- qd-proactive-concurrent0 符合序列 `4dc1247e4642e4a7149bd4500d202865110c88c1a1d701067d168f8e40571b75`
- qd-proactive-scope1 符合序列 `0a8449fcb3f3b123763982c0ff0bdf209a8ec322f5374074ecaf6265f3c20b5c`
- qd-proactive-timed0 失敗序列 `19656fbb628e8c6afba2ce7f98d3cd99be96872a5921ecc1501890995968d250`
- qd-proactive-timed0 符合序列 `acee0b0ffe4552e9c9fe8339d5742d5f26a583642113fde591c36359bfe31781`
- qd-proactive-timed1 符合序列 `c1a3943d0f4bb31402dca9122aa0b9fb393b71d244d7032021f29f5b7a2bcc45`
- qd-proactive-timed1 符合序列 `67f4842f63d1968ffddf775e26bf8c4311455827a2f32d02666fafd4b27f2971`

### P10 非等待取票拒絕的獨立量測（203）

固定 CPU 的寫入程序在受控 guest 以指令 55 開始、56 結束，記錄 trylock 失敗的 proactive 掃描要求與迴圈後降級次數。每 CPU 一窗，僅相同程序識別與開始時間可讀，不保存程序或票的指標。對照寫入區間、票內各列、端點 LRU 和全機計數，重讀須拒絕。

六次有四次未跳過且完整對帳。兩次有鎖忙，均拒收。第一次第零組跳過一輪與一次尾端降級，匿名和檔案需求 4、7，降級需求 12、37，票外實際掃描 11 頁，換出 4、實收檔案 7、降級 49。第二次第一組跳過一輪，需求 8、15、26、13，票外掃描 23 頁、降級 39 頁，換出 7、檔案實收 5。兩次掃描與降級差額皆可對帳，需求和實收須分開計算。不能據此判定第 192 或 202 組的成因。

- 203 映像 SHA-256 `f743d62a9984dc9e348347f1da63809fe6a866e42b05199e8b982f1d5a7c87f2`
- qd-proactive-lock0 符合序列 `87c7326267154f197817eb24354d71db91dac26fe2bc199ddbe1e7209e87ab94`
- qd-proactive-lock0 失敗序列 `9b44b653f787f679c2bb75d5fc111c59fbcc5a7f9af09f9428a13ddf003899f8`
- qd-proactive-lock0 失敗序列 `bf3819a9f8f41d379561dfb84c6b920d3918b79a3b75c1b80ea249cb965a0910`
- qd-proactive-lock1 符合序列 `58a946192d2d8bd0fb3018339104c662a7717b0550b131c74ec929dec6e8921d`
- qd-proactive-lock1 符合序列 `88b8b53af8f2c573ff32adf5b6a47782e15401d6fcedc7b4a34c46b2ac75aad8`
- qd-proactive-lock1 符合序列 `d2216408c548d60cc9c827d48c6dd51e44b524ae4fcc6d22568d4d99665a8e93`

### P10 明確啟用一次非阻塞重試（204–205）

指令 57–58 限定綁定單一 CPU 的 proactive 寫入程序。只在首次票鎖失敗時額外試一次，成功仍從頭查詢有效票、期限、身分與權限。沒有重試迴圈，直接壓力與背景路徑不啟用。分開記錄重試及仍跳過的掃描和尾端降級，錯誤結束指令或重複讀取皆拒絕。

十四次重試模式中十三次整窗符合。只有一次第一次取鎖失敗，額外一次取得鎖，兩側完整對帳。另一次沒有鎖忙，第一組隔離 517 頁檔案而實收 516，依全數實收門檻拒收。另兩次原單次取鎖對照符合且沒遇到鎖忙。資料只驗證一次成功重試，不能估計改善幅度，仍需重試也失敗的實例。

- 204 映像 SHA-256 `751ff71123bc6bcab27f3a3a03e1da02f506ce2e820f570ff21d9710fa4f9139`
- qd-proactive-lock0 符合序列 `bda1fa95b1ca40a678cebcdeb115881c3bd178fd0d8e5a3841c157cacbc4be1a`
- qd-proactive-lock1 符合序列 `d90a87f95875fc949f71552e520b35164f16aa7cc7eda18a0ce02525b61a21d2`
- qd-proactive-retry0 符合序列 `2fe0f007f98ed37e78f00992306798eb295ffa5ab390b63f1b4cfc36b434dfa6`
- qd-proactive-retry0 符合序列 `2403ffdfaa078f73f0f227de2398d64f4cba094a315839f53cfe91394ef952de`
- qd-proactive-retry0 符合序列 `9d0e3676549f032c9a0c745361ffdfc351d8ab52701d5fb384847f1eff972f68`
- qd-proactive-retry1 符合序列 `a2f9e24922464cb238b141789c376626364bd1f7f063ab544e3300f38e0cd16e`
- qd-proactive-retry1 符合序列 `ce536bc489a6252374028398f60c65056627b8481e5f56176081a4614891ea93`
- qd-proactive-retry1 符合序列 `de06364998f0d6af8c3077c15c2ffb855759ce60710e8d98102cef1c855315ce`

- 205 映像 SHA-256 `751ff71123bc6bcab27f3a3a03e1da02f506ce2e820f570ff21d9710fa4f9139`
- qd-proactive-retry0 符合序列 `a9914a976c0a6ab81e45707211b3d172cbb04cbe3543b5838e54b1869187e66a`
- qd-proactive-retry0 符合序列 `34f2baeeb6a0b45f46a9fd8a647adaa81b2c717bec3014390f5bb7a597a30ea0`
- qd-proactive-retry0 符合序列 `df60d4066e890ded2f5459f01a52af3dc95e6fc8f51cfcdd999d1372456a369e`
- qd-proactive-retry0 符合序列 `3c63c91fe1ec384a4e6c48c24fb1eb41b210c753bf4cb6023d77f30d53158424`
- qd-proactive-retry1 符合序列 `8de5db559f23694fbcf8adfab3f6e4eb90875c36093c34b857d08980be4f235f`
- qd-proactive-retry1 符合序列 `ebd91b799799edd2a6b690e70480bfc1a8a5c97e64e986b34aa9c7713b01de65`
- qd-proactive-retry1 失敗序列 `ddf52e77b968262c0f1559c9c6af5063665ce20cd33aa837bcb80b7596c78487`
- qd-proactive-retry1 符合序列 `9680ded741f93e6689f054c1908d3c509aa2886909cee42ad7d6507f76edbc74`

### P9 由 daemon 預授權同票第二次取頁（206–208）

以 199–200 的 96 輪表為基準。新命令 59 要求首輪選滿七個匿名窗，避免壓縮後失去原始槽號。daemon 另傳七組 512 位元遮罩，最多 1,024 位。正組授權前 1,024 槽，零組不授權。首次隔離後先放提名引用。只有在 PAGE_SUCCESS 後仍要放回 LRU、未映射、非髒且屬於 swapcache 的單頁，才可依授權新取引用。若當時仍在寫回，可先入列。

每輪預約時只能計入已保留的頁，不能借用本輪預計寫出的頁。先取完原始 FIFO，再按原槽號取用第二列，每頁最多再試一次。隔離時與縮頁取得頁鎖後核對同一 swap entry、無映射、乾淨且寫回已完成。重試不做降級、解映射或二次寫出。停用時由原有票的釋放者清掉剩餘引用，queued 表示停止時未用的數量。命令 60 要等退役和釋放完成後才能讀取，輸出原槽的寫出、保留、消費、隔離、回收遮罩與第二列計數，不回傳 swap entry。

重播器依原始旗標核對每輪首次寫出與既有乾淨 swapcache，另逐槽檢查第二列順序、祖先關係及每輪實收。合併列中的 selected 和 taken 包含重複提名與取用，不能當作相異頁數。嚴格 guest 判準要求二取頁全部實收，未隔離或未實收會拒收。70 項離線測試及 41 種策略的 ASan/UBSan 合成帳本通過。合成的 150 加 536 跨界案例另有真實 guest 對照。

206 的正組第二波有 42 輪檔案與 35 輪匿名。原本乾淨的 376 頁已釋放，新寫出 3,208 頁，其中 648 頁入列，605 頁再取並實收。下一輪需要 73 頁，餘 43，票外另掃及回收 73。207 的兩次正組分別再取並實收 536 頁及零頁，後者只用到原列 702 頁。兩次票外掃描與實收皆為零。三次零授權皆無二取，兩次有 686 頁票外掃描及回收，一次提前結束，原版 BG_LOG 亦提前結束。各次壓力長度不同，不能用差額推論效能增益。

208 再現 605 頁二取實收，但票外另有 491 頁掃描和回收。同組另測舊配對守衛，以及 1,024 個交錯槽合法提交後無壓力退役。短回覆、超出一槽、漏選原槽、提前查詢與重複提交都被拒絕。十次開機皆能重播，資料讀回一致。仍需驗證寫回未完成、重映射和過期交錯。下一步讓使用者策略略過原本已可釋放的乾淨頁。

- 206 映像 SHA-256 `2ba04e4e9feb979f23841b4c3df4ac28d8a6da95742038c3d26d7208f3df66ce`
- kswapd-bg-log 符合序列 `5830e63ab93d70b6546af22d13ce5ebbe1b82fef6c43c4235ffc46ccdb750f7d`
- kswapd-bg-reuse-zero 符合序列 `87e9bd80e4e11e354fa7a1b488b8ee1a5716e137596a4627da3013e1d898ba61`
- kswapd-bg-reuse 符合序列 `0400ee30166f9ef1c684bf12cde1ae8ed3b9dedd9f9896e1db2b5b3c0184f3a2`

- 207 映像 SHA-256 `2ba04e4e9feb979f23841b4c3df4ac28d8a6da95742038c3d26d7208f3df66ce`
- kswapd-bg-reuse-zero 符合序列 `3e44562c70e6028b06c338a3d7d94c02c6e553b8f63f8e0735a96137b264d970`
- kswapd-bg-reuse-zero 符合序列 `bac9785d70dd8c0a734d08b8186e06acc2afc60b9c9a1138d71667464fe1604d`
- kswapd-bg-reuse 符合序列 `8b9fe9827df0df9c8887b70ad982ca40d712e18310ff4af4f9de8fb63cc33121`
- kswapd-bg-reuse 符合序列 `e5688da7c159e44c12b0eb8cd03bcb521587eaebb63ba726bae3b8679825607f`

- 208 映像 SHA-256 `2ba04e4e9feb979f23841b4c3df4ac28d8a6da95742038c3d26d7208f3df66ce`
- kswapd-bg-pairguard 符合序列 `df6d9c86a4881ad9c524c9b5aeb8c94e5bb68bda9732a668709a1aaf6cd601b2`
- kswapd-bg-reuse 符合序列 `95f5929c37dcb017488b669abb7945d0d269af8c351e9f018418cf792d5ba4cf`
- kswapd-bg-reuseguard 符合序列 `db942e81131938ddd3ee3726cdc482304b042c997d8d2b1c18c743c8fcf6d6fc`

### P9 使用者依旗標授權（209）

保持 206–208 核心和 1,024 次上限。bg-reuse-new 跳過乾淨、無映射且已有交換項目的頁，依原始順序授權前 1,024 個其餘槽。重播器獨立由旗標重建逐槽授權，42 策略的 ASan/UBSan 合成測試與 70 項離線測試通過。

五次開機均可重播。三次新策略各保留 1,024 頁，實收 605、821、821 頁。第一次票外無差額，另兩次剩 203，下一輪需要 275，轉由原生路徑掃描並回收 275 頁。前綴對照保留 648、實收 536、無票外差額，零授權對照票外 686 頁。新策略確實避開 376 個可直接回收的槽，仍不能保證涵蓋整波。接著檢查尚有餘額時 daemon 停頓至過期的記帳。

- 209 映像 SHA-256 `2ba04e4e9feb979f23841b4c3df4ac28d8a6da95742038c3d26d7208f3df66ce`
- kswapd-bg-reuse-new 符合序列 `89b13a8fc013ab5944b6d2a36f7afda8a54242daa5215b4b8c2d8fc58ce7ff5c`
- kswapd-bg-reuse-new 符合序列 `af54f3549afc4e35004e137c7aa70288804b288be9f7c2257532b729e362966d`
- kswapd-bg-reuse-new 符合序列 `c6381ac0492132336e0ca9ef599cba739bf8191b6cdefa15c8020eb34e80b5d1`
- kswapd-bg-reuse-zero 符合序列 `40b33e01913d4c9173a659258c2d09d0be12a00cda693ee7bb371313a8a8bf9d`
- kswapd-bg-reuse 符合序列 `727b4cffd9e9ec8db9384955e6a141b09e428214ff1ac91100fd95fb59f52ac6`

### P9 在停頓期間保留和到期（210–211）

第二波在 bg-reuse-new 提交後，以 SIGSTOP 並等待客體確認 daemon 已停止。要求 1.4 秒內完成施壓、靜止與取樣，隨後再等至少 2.2 秒，核對期間沒有繼續或退出，再恢復 daemon 並等待退役紀錄。要求有二取餘額到期、全部佇列歸零、無提前拒絕、兩列未用數均轉入 dropped，且目標群組的掃描、實收與寫出全部可歸因。只驗證到期後可見的結算，沒有直接量到最後一次 put 的時間。

210 初次核對有兩窗因重播器覆寫第一波快照變數而報錯。分離驗證函式後重播同一份原始序列，分別有 326、488 個二取名額到期，後者在停頓期間已二取實收 536 頁。另一窗實收 821 後提前拒絕，餘 203，未滿足到期條件。211 重新開機兩窗各有 1,024 個二取名額到期，另一次第一波後仍能取得大票，未進入第二波。六次中四次滿足到期條件，保留初判與失敗。73 項離線測試通過。尚未證明停頓中遇到重映射或寫回未完成時的結果。

- 210 映像 SHA-256 `2ba04e4e9feb979f23841b4c3df4ac28d8a6da95742038c3d26d7208f3df66ce`
- kswapd-bg-reuse-expire 失敗序列 `9e5a07b6abee4c5c50650d1ecdd6c0089c37713b31878a58c97f44afb4f5ac7c`
- kswapd-bg-reuse-expire 初判快照變數覆寫，修正後回放符合，序列 `e83cbaac8c7a7388dfa31b82c5a4488ddc103fd9cbc628143bb374f6c1c322cf`
- kswapd-bg-reuse-expire 初判快照變數覆寫，修正後回放符合，序列 `31c5b5208d775875171f886715acd23602ce0f17c65a80a0f9027a49b0df4cea`

- 211 映像 SHA-256 `2ba04e4e9feb979f23841b4c3df4ac28d8a6da95742038c3d26d7208f3df66ce`
- kswapd-bg-reuse-expire 符合序列 `f1f3603b250103cf241bba1004c08a9a37b662741aec4a811c8f4e3739fb1300`
- kswapd-bg-reuse-expire 失敗序列 `c4c4375bb1d8cec5f27cb5460ad99e3d04705c4ec6e8800d3bfbc890f8912c47`
- kswapd-bg-reuse-expire 符合序列 `bf8c5099752103a58f92ec5843f6c01a0682dae8136f9739f9313f79eec4685f`

### P9 到期前重新映射（212）

沿用停頓流程，在第二波結束到恢復 daemon 之間，先等交換裝置靜止，由負載讀取 mincore 標示駐留的匿名頁並驗首位元組。核對映射增加量等於當下 swapcached 頁數，交換 PTE 同量下降，pswpin、pswpout、頁面掃描與回收不增加。保留讀取前快照核對原有回收等式，退役後再驗完整資料。

三次只有一次符合全部條件。該窗有 2,387 頁重新映射、二取已實收 821、餘 203 到期。這是總量證據，沒有逐槽身分。一次僅重新映射 65 頁，二取列為空。另一次 pswpin 增加 2，拒收，顯示 mincore 取樣本身不能保證不讀裝置。後續以逐槽到期狀態與未重新映射對照檢查。

- 212 映像 SHA-256 `2ba04e4e9feb979f23841b4c3df4ac28d8a6da95742038c3d26d7208f3df66ce`
- kswapd-bg-reuse-remap 符合序列 `1f1d19d18332536c8bd0b2ff4c20fe0337ee32eb4bbc0e16657959dbe96f7569`
- kswapd-bg-reuse-remap 失敗序列 `312fa83cc130a3fb477f396a3de83a6fd634337fe7deec7ec59e4b2719965581`
- kswapd-bg-reuse-remap 失敗序列 `2432c6e98eff650028b02fb4eadbe8f306142be654b13aec7ce549cbec5542b5`

### P9 到期逐槽核對（213）

新增選用命令 61、62，僅在到期釋放未用引用前，以非阻塞頁鎖檢查原槽。分列已映射、乾淨未映射且交換項目一致、鎖忙與其他。只在完全退役後讀取，連讀兩次須一致。重播器驗四集合互斥、聯集恰等於到期保留槽扣除已取槽，且數量與 dropped 一致。75 項離線測試、43 種策略合成測試通過。

四次開機中，未重讀組一次剩 216 槽，均符合乾淨未映射與交換項目一致的條件。另一次先拒絕，203 槽未到期，不採計。重讀組兩次整體分別重新映射 1,692、2,672 頁，其中到期的 1,024、488 個保留槽逐槽皆已映射。兩窗均未增加 pswpin。這只識別到期時的狀態，未實際發起第三波隔離，不能推論重映射時再次隔離已被拒絕。

- 213 映像 SHA-256 `3e4f0cfbfaba72548500399a4786b1564abee182f7e137131c465625e047e6be`
- kswapd-bg-reuse-audit-map 符合序列 `2ed1836b9cad5f913323450efbe07f88066223177b3733bc971908c38921f3d5`
- kswapd-bg-reuse-audit-map 符合序列 `1b83ae05c4cbdabd8a554cb066a81e06fd0f40bf560eda0fa83a71e59e5363e5`
- kswapd-bg-reuse-audit 符合序列 `79ea3935ab2caf3ceb4f653910baba233a7831229331c8815caf748a62f709ab`
- kswapd-bg-reuse-audit 失敗序列 `13328919798c4ede8b26fc828a17298501327e00f191f435bf7fbed37b4de869`

### P9 daemon 指定跨窗匿名頁順序（214–215）

命令 63 在完整七窗 IA 回覆後附 3,584 個 16 位元原槽號。使用者將乾淨未映射的 swapcache 排在前面或後面，同類維持原序。核心驗證完整排列並依序放入候選列，每次預約依照該順序取一段。隔離後的鏈表處理不保證批內逐頁時序。二取授權、實際寫出及二取結果始終使用原槽號。離線重建每一個排序位置、每輪取用的集合與二取順序。76 項離線測試、45 種 ASan/UBSan 合成策略通過。

八窗四窗通過，含無壓力反序提交與五次拒收。214 的 cache 優先一次二取 821 全實收，票外 275。另一次取 1,011 僅隔離實收 172。寫出優先一次準備期已觸發背景掃描，一次取 824 僅隔離實收 783。215 寫出優先兩次分別實收 128、923，票外 0、388。另一窗 cache 優先取 873 頁，全部未隔離。第一個匿名單頁需求在兩種排序下分別實收一頁或寫出一頁，不能從這些樣本推論優劣。三窗隔離不足維持嚴格拒收，待以逐槽分類查明原因。

- 214 映像 SHA-256 `e2f5ba25e13856f02c9fcf3dba417dd0b7df7cd01a8edab944c73ce8a45b840a`
- kswapd-bg-order-cache 符合序列 `0cb77310729215d40ecd568c2fb4d64f394acbb4c5474ca65157c90cfc752a9a`
- kswapd-bg-order-cache 失敗序列 `6e5176624062bb19ee0264071c19fb938908f32ac07dfbe47bfc6314223fba13`
- kswapd-bg-order-write 失敗序列 `71cbf92c915e2dc0fa2b456ab0b20b81c2f7934f097e93e573811a1dcbdd0bce`
- kswapd-bg-order-write 失敗序列 `0a5d16153873c7c69699794aa7db702046f79948ae3b60085d5b8ead310f1d1e`

- 215 映像 SHA-256 `e2f5ba25e13856f02c9fcf3dba417dd0b7df7cd01a8edab944c73ce8a45b840a`
- kswapd-bg-order-cache 失敗序列 `8ea54029376dd047761faca298c14b869aed7c08e92799fdc4eee77c8ca00668`
- kswapd-bg-order-write 符合序列 `c1fb950cb354393a50fa34a8299d2081e1ad74409d3bd24e417ad263f457726b`
- kswapd-bg-order-write 符合序列 `dedff280eb793fcade66cae0faa4e72afc79888135505ce38dad6a180c2ae127`
- kswapd-bg-orderguard 符合序列 `7f8e9305b4a8a6fdefa3188e5de249c47642d1c4ee3ee886a6c8ab4abc3ecb3c`

### P9 二取未隔離的逐槽原因（216）

命令 64 讀取排序票的二取隔離前檢查結果。按非阻塞頁鎖、頁型、映射、寫回、髒頁、交換項目順序檢查，頁型或項目不符併入 stale。其他包括一般 LRU 過濾與未進入逐頁檢查。重播要求六種遮罩互斥，聯集恰為已取但未隔離，總數等於 taken 減 isolated。沒有把未隔離頁列為成功。78 項離線測試、47 種策略合成通過。重播 194–215 的 93 窗，原本通過的 74 窗皆仍通過，16 窗仍拒收，3 窗為先前已記錄的檢查器修正。

六窗四窗符合，三窗實際二取並回收 901、128、923 頁，一窗未到二取。一次第一波後仍可取得大票。另一次先取乾淨頁，二取 840 中實收 580，未隔離的 260 槽全部仍在寫回，嚴格拒收。這個原因只適用該窗，不能回填 214–215 的缺額。下一步由使用者先排可二取的新寫出頁，接著直接釋放乾淨頁，再排其餘新寫出頁。

- 216 映像 SHA-256 `414b1ef0af6b0f814b0b0be83b399a504d361f9ccf1ca1bbc8278754a8cf0d55`
- kswapd-bg-watch-cache 符合序列 `7c197865269f9a38324f364cc35ec4be4683542141252c5ae65fff8ad5b33003`
- kswapd-bg-watch-cache 失敗序列 `997660df32d30ce444be4b0f6eec1d0bb6b3cc89e73a49c1606559d1c49bcbc4`
- kswapd-bg-watch-cache 符合序列 `1cc303b2fd44967862dff9d7f12c2f429c65da561f0e28c5791bbd6be8463260`
- kswapd-bg-watch-write 符合序列 `896a0e53bdc33d94f5259f185d30cdfde063362176ba83558f82a00ba949a56f`
- kswapd-bg-watch-write 失敗序列 `a0ab6fa2ef7a3ce513b8e91275442b1917a0def10058a7ea04c82429ead1bedf`
- kswapd-bg-watch-write 符合序列 `3a3f12d504ff3d580eb287bc9ca59ede171df1b12691a644f1c72c8d5bd332b4`

### P9 把可直接釋放頁排在兩段寫出之間（217）

沿用 216 映像，使用者先排最多 1,024 頁預授權寫出，再排乾淨未映射 swapcache，最後才排其他新寫出頁。同類保持原序。48 種策略合成、78 項離線測試通過。

五次開機三次符合。三段排序一次未用到二取，另外兩次同樣取 639 頁，一次全實收且票外無差額，另一次只實收 371 頁，268 頁寫回中。先寫出對照沒有用到二取，乾淨優先對照有 210 頁仍在寫回。兩個未全數隔離窗都拒收。排序能控制提名順序，不能保證裝置完成時間。

- 217 映像 SHA-256 `414b1ef0af6b0f814b0b0be83b399a504d361f9ccf1ca1bbc8278754a8cf0d55`
- kswapd-bg-watch-cache 失敗序列 `18cbc87f144addbaea866b29068f25455053485038566a2207c27820b8fe3404`
- kswapd-bg-watch-split 符合序列 `0088116adb4badd2fea08e03f7c4da1a662b79be7c3ada9d4a32a407eae311bf`
- kswapd-bg-watch-split 符合序列 `793dbc8b583d5a9da1740df1e2fd2d80d1fb969fe3997ae138bedda52004c4c9`
- kswapd-bg-watch-split 失敗序列 `917839b397810d232f156d28dd0a573c3ccc59e40a9e7ad83354514678fa4433`
- kswapd-bg-watch-write 符合序列 `400d6b0ed799059d71e245991c3ca93725f936e6d483c86d98dbd062732d9553`

### P9 同票混合匿名排序與檔案位移（218–220）

允許命令 63 的六個檔案窗在提交前，對呼叫端提供的可讀映射核對頁索引。匿名窗不能查詢。daemon 按三段排序匿名頁，再掃六個檔案窗保留最小或最大索引。兩代都列出每一組序號、起點、位移及提交遮罩。重播核對位移唯一性、遮罩及全 8,192 位駐留集合，要求第二波只移除選中的檔案頁。最低索引 3,072 與首槽 3,609 不同。79 項離線測試涵蓋短窗、跨窗錯序、錯誤序號、重複位移及策略錯配。

218 五次中舊檔案首尾對照及排序守衛通過，另兩次各保留 3,072、6,434，卻額外有 6、3 頁 pswpin，拒收。219 兩個原設定窗一個通過，另一個準備時已有背景掃描。額外四窗僅在第二波用客體 page-cluster=0 限制交換預讀，取樣後核對恢復原值 3。三窗符合，一窗有 254 個二取槽寫回中。三窗中兩個初判以變體名判斷票種而誤拒正常停止，改用實際策略重播，仍要求停止時票外無差額。對兩窗改動預讀設定、位圖、策略、序號、排序或讀回結果的 18 個反例均拒收。不同開機的壓力與候選分布會變，不能把前批的交換讀入歸因於特定程序。

220 重新開機四窗三窗符合。通過的三窗各保留一個指定索引、移除 2,892 頁，匿名二取實收 639、775、639 頁，第二波票外皆無差額。另一窗準備時有一次背景掃描而拒收。駐留位圖尚未證明保留頁能少一次裝置讀取。

- 218 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- kswapd-bg-keep-high 失敗序列 `a22351f695cf44d145726a5ec337201892951a2a1e14ee9946ca56e06bc88c6c`
- kswapd-bg-keep-low 失敗序列 `c324fc3992f09c6154c74ebcc75f74be259cc855e2ad7eba8b320ce9ae3b2f33`
- kswapd-bg-orderguard 符合序列 `528001977da038a032ceb5e509e8531d8d219db696c37867d014e6ce7b4297de`
- kswapd-bg-span-first 符合序列 `82327f2ebe9c09c27e86a9c4493d89da95379d13dc6ec18185456da9633c811d`
- kswapd-bg-span-last 符合序列 `6f567deb0d4075d3170083e909b65aa16ac11ada9320e2415cb2969d8121259d`

- 219 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- kswapd-bg-keep-high-one 初判用變體名誤拒正常退役，修正後重播符合，序列 `f75a39c50864a6c4a8da10861275e6d838e792f4ddb458ba80e60f97f230a2dc`
- kswapd-bg-keep-high-one 符合序列 `b4972fb6e0842b9cc2a56362823a40f09410961b550d73f91711c55671ef7e00`
- kswapd-bg-keep-high 符合序列 `e8fbab96883ea39db2cf83d179ef689d966d41dd032c6416c7ad5a4b3d4038b7`
- kswapd-bg-keep-low-one 失敗序列 `05c865c5787f25f0cae3131f6debca9a2a2b8af76652522c83bd28da9e575e41`
- kswapd-bg-keep-low-one 初判用變體名誤拒正常退役，修正後重播符合，序列 `ebfe287ac72d9b89edc31f98a1864e5333c96e74cfaa97dea47226c4e360604d`
- kswapd-bg-keep-low 失敗序列 `5b6be8e31d50ec1948227f22b5772a7155694b8c7f366bc4b5693fbabe627b7e`

- 220 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- kswapd-bg-keep-high-one 失敗序列 `9b2c0fedd938095847658f72582049bfcb63d47a55a6d76198acce5fab97b34d`
- kswapd-bg-keep-high-one 符合序列 `530e269fe94df3cf930eba0c85a11befae953eb607e664319a918b2b858faf4b`
- kswapd-bg-keep-low-one 符合序列 `2e67e54e8b892206b8f8633bf0fd7047b07187171f063692b526d4eff3b392b9`
- kswapd-bg-keep-low-one 符合序列 `bf5da4b5d314b16114364c005856085dcb6529a6f7dd458cd5d89300826196a9`

### P9 保留頁與被移除頁的實際讀取（221）

沿用第二波單頁交換預讀對照。結算後由父程序從第二代檔案位移紀錄取得最小、最大索引。固定先讀小再讀大，逐頁確認 mincore、4 KiB 內容以及客體 vdb 的讀取次數和扇區差。測量結束才恢復子程序做完整資料讀回。此處觀察的是客體虛擬磁碟，不量宿主機或實體磁碟。

低、高、高、低四窗通過。各移除 2,892 個候選頁，第二波均無票外差額。索引 3,072 和 6,434 中，使用者指定保留的那頁沒有新增讀取，另一頁恰增加一次讀取及八個 512 位元組扇區。兩種選擇都只讀取一次磁碟，證據顯示哪一頁命中可由 daemon 控制。僅一窗用到二取並實收 914 頁。80 項離線測試含對讀取順序、連續計數及命中欄位的反例。

- 221 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- kswapd-bg-probe-high 符合序列 `e95a42f1b93b52f87ebad2bc085422037226050b1d615fad301e18cc5da5031e`
- kswapd-bg-probe-high 符合序列 `b338dcba3ba466dc5991754e5cd64bbcada1e02cbb4d1769076b5ed42c0a7a37`
- kswapd-bg-probe-low 符合序列 `f9657d7708055053381e0e2a74ffe1a491ffc3c8bf344244bdbe4d9735c609f7`
- kswapd-bg-probe-low 符合序列 `c64ce1fe9ac34d788df88a106deb75a6ce8338a751983c2fa5e29ec354708e12`

### P9 應用程式歷史決定保留頁（222–223）

在隔離 guest 的 upager-quota 加入 bg-lfu、bg-lru。兩者沿用命令 63、64。搭配 --mapping 指向可讀映射，--history 傳入由舊到新的頁索引，以逗號分隔 1 至 32 個無符號十進位整數。啟動時解析一次，兩代用同一份紀錄。LFU 比較出現次數，同次數取最近者。LRU 保留最後讀取的頁。未出現頁並列，以候選順序決定。檔案六窗僅保留一頁，匿名頁仍採三段排序。這只使用應用程式選擇回報的存取，沒有觀測所有記憶體參照。

客體負載在初次載入後、MADV_COLD 之前，額外讀六次對映位元組。每次核對資料後經管線回報頁索引。控制程序將同一序列傳給 daemon。重播器比較兩代輸入、候選索引、保留遮罩、駐留位圖和結算後的兩頁讀取。原序列為 4096、5120、4096、4096、4096、5120，反向對照交換兩個頁號而維持讀取位置及次數。兩組皆固定先探測 4096 再探測 5120。

222 四窗三窗通過，223 四窗全過。八窗的檔案結果一致隨歷史反轉，LFU 保留讀四次的頁，LRU 保留末次讀取頁。保留頁未增加讀取，另一頁增加一次八個磁區。222 的一個 LFU 窗匿名二取 923 頁，仍有 133 頁寫回，僅回收 790，整窗拒收。223 有三窗二取為零，不能證明二取成效。下一步檢查同一程序在換票時更新歷史。

- 222 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- kswapd-bg-lfu 失敗序列 `a0c5155cf6140138805f268eab8c20d3358ccc39d991770a95ea42b4d6be93f0`
- kswapd-bg-lfu 符合序列 `ca05d330c50a417d8741493b24e245a4d8fc53ee52e7b3b173cc9e1b1554bf3d`
- kswapd-bg-lru 符合序列 `089923aeca2034060c27fcab24c2d6086bc702a9e9970313549338cd16cfc712`
- kswapd-bg-lru 符合序列 `6f79646bd8fccd2e0f5197ae2fd9e13d30f2b4ddc0df7fc612d3de6372aae5e3`

- 223 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- kswapd-bg-lfu-flip 符合序列 `dfc6f570d80b1bd700bf9ca7c387f5987cc8919b228acbf03112e71a37e7bd9f`
- kswapd-bg-lfu-flip 符合序列 `76af0ea80688725a48f895b3be388a7fbe62b3d2299875055df10a7445f2dbfe`
- kswapd-bg-lru-flip 符合序列 `24aa589a8154c9614c2fa0fe67e40746015ab34bdfd2ab59880a6cb86233f439`
- kswapd-bg-lru-flip 符合序列 `514343eebcfe08cc0dceca18e73318a2211d54f4f0db96a7d092bb7c125b5caf`

### P9 同一程序跨代改選（224–225）

bg-lfu-live、bg-lru-live 沿用原有映射與初始歷史。新增 --history-fd，限繼承的非阻塞唯讀管線，描述符大於 2。提交第一代後，負載從原映射再讀、核對並回報剩餘頁號。控制程序把新增事件以一行十進位序列一次寫入。第二代取得候選後只讀管線一次，兩代合計最多 32 個事件。缺資料、格式或容量錯誤均放棄第二代。沒有新增核心等待或 ABI。這個介面只收一次增量，要求單一生產者一次寫入。

第一代閒置，第二代才施壓。LFU 初始兩頁各讀一次，同頻取 5120，新增四次讀取後取 4096。LRU 初始只讀 4096，追加五次後取 5120。重播器獨立重算兩代，要求兩頁均在兩代候選中、保留位置反轉、後一代的實際駐留與裝置讀取符合選擇。只觀察第二代的實際命中。

224 四次誤將更新管線接到前置 bg-alt 程序，參數被拒，全部保留為失敗。225 改接後續混合選頁程序。
四窗全數通過，兩種策略各兩次。每次保留頁無新增裝置讀取，另一頁新增一次 4 KiB 讀取。匿名二取各有一窗實收 550、639 頁，其餘兩窗沒有二取。

- 224 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- kswapd-bg-lfu-live 失敗序列 `33903bee13287ae252bf9d02cd21d02dcca9b2a7c8270d7f0438fd3e2707c06f`
- kswapd-bg-lfu-live 失敗序列 `e5d8cf2a82f4a76b376ea7cd6bb2264420fb83c74683597b4b10f4312e8b9c7b`
- kswapd-bg-lru-live 失敗序列 `f0cd692ace97c9df663eab76dd8f3029e7ec2d61d593e0b4ee6e7722d95264fe`
- kswapd-bg-lru-live 失敗序列 `5b354f26c3a61eeb766eada199d8f8b7bc4de2e91cc7095450d89d83f4747a00`

- 225 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- kswapd-bg-lfu-live 符合序列 `1b5023ca137cb1e2b749deb4dc3ce952c63bd054846066499342815c799778d4`
- kswapd-bg-lfu-live 符合序列 `a391a5194f4a6e001da65231aa1b015eb3693b1930ad10a41125a0b0e1746b3c`
- kswapd-bg-lru-live 符合序列 `d09ee970caa5747e34ec487a0750ff20bd68f36922fa1f087387ee3cc64ca3f6`
- kswapd-bg-lru-live 符合序列 `4853ca51cc4275b1c4ef8202648c109e10d6a1bcf9de7b910967595243648f6c`

### P9 歷史更新失敗後重新取票（226）

兩次獨立開機各在同一負載依次啟動三個 bg-lfu-live 程序。第一代皆閒置至計時退役。第二代分別遇到寫端仍開啟但沒有資料、寫端提前關閉、缺換行的片段。程序關閉候選 fd 後記錄錯誤 11、22、22，皆以狀態 1 離開，沒有第二代提交紀錄。第一、三例在等待程序退出期間保持寫端開啟。重播要求錯誤碼、退出狀態、第一代選擇與候選序號符合，拒絕以正常停止或第二張票替代錯誤。兩次第四個程序均成功取票並改選 4096，重讀 5120 增加 4 KiB，匿名二取均實收 639 頁。只驗證重新取得候選與後續消費，未量測失敗期間的壓力覆蓋。

- 226 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- kswapd-bg-historyguard 符合序列 `2098175de7ea9a41413f1eef7d0c6693370d04110fc09848a8c1dbf23b3dd429`
- kswapd-bg-historyguard 符合序列 `1e7c3ca0c32ef9c735bd75a3f29fe4fd3f8b3bfa8959e05f30077939731dd063`

### P9 應用程式熱門頁與直接回收（227–229）

upager-policyd 的 skip-hot 搭配 --mapping PATH --bitmap PATH，可另加 --prefetch。首次讀入剛好 1024 位元組的位圖，對應單一映射的前 8192 頁，每個位元組低位在先。透過既有 UP_PRE_INDICES 核對映射並讀回位置，每窗依候選順序略過標記頁，至多選 256 頁。這只約束使用者空間的提名。票用盡後原生回收仍可選到標記頁。

三輪 memory.max 都從完整 32 MiB 檔案降到 30 MiB 限額，解除後讀回核對。負載每輪額外讀 2048 頁，even 組取索引除以四餘零者，odd 組取餘一者。每輪檢查位圖一致，daemon 採第一次回報。重播依票核對序號、選中位置、兩槽互斥、退役及實收。以每輪 mincore 缺頁集合比對各票先進先出前綴的聯集，檢查 cgroup 掃描、實收、背景差額與資料完整。駐留快照只能驗證集合，無法還原每頁隔離時刻。

227 單槽兩次均拒收。前兩輪各回收 976 頁，缺頁與選擇相符。第三輪可選 780 頁，全數實收，另有七次備援。973 個缺頁中 193 個落在熱門集合，恰等於總實收與 daemon 實收之差。

228–229 雙槽交換執行順序，四次均通過。各次三輪兩張票分別實收 976 加 0、804 加 161、890 加 65。全程共 2896 頁，選擇外的掃描、實收及熱門缺頁均為零。各輪之間等到新票才降限。此結果限於固定熱門集合與有間隔的三輪壓力。
229 另驗原有 cold、random 各一次，兩者皆通過。離線 C 測試遍歷 512 種長度與 256 種重複位元組組合，另驗跨映射、錯誤數量與超界索引。

- 227 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- policyd-even 失敗序列 `4545cde1fdab5490efe87ac734084d73d4338922fbbad9bd7c56b006a54b02db`
- policyd-odd 失敗序列 `a8a27006c30ac4a72eb987b2d1e811a6f44309024717698405c466b4f49a3c8c`

- 228 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- policyd-dual-even 符合序列 `ac9bc6197b3edc921438d6f82ee5f4bf66501482f254c37f7f9af34878cb5c5c`
- policyd-dual-odd 符合序列 `73bd3c6209dae18e12dcd2370ff6ee164b5ecaf01c393fa1e187327e0a915e98`

- 229 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- policyd-dual-even 符合序列 `e9456214bac2e65341c2f848eefb85f5b257c83e104bef5274ba77cb31e86b13`
- policyd-dual-odd 符合序列 `3a115aec8a07be59b3c22bc5944dafe751e134675f540cad7cb0a47d1c91a4ad`
- policyd-random 符合序列 `433f90d7918a23c34c8bb05e300928db2e85558637817b2dc40595dc5b222dde`
- policyd 符合序列 `337c9ee0bb9930bc1fb0808d6aea6c4016036739dde324a6da715bea45358f43`

### P9 三輪熱門集合輪替（230–231）

新增 --live-bitmap PATH。應用程式以完整的 1 KiB 一般檔案替換舊路徑，daemon 每次取票前重新開檔讀取。每張成功提交的票記下實際使用的位圖，既有票仍按原選擇消費。程式不支援原地改寫。兩種位圖參數都檢查一般檔案類型與精確長度。

客體負載的額外讀取在兩組互斥的 2048 頁之間來回切換。每次更新後多等三張票，涵蓋可能已開檔但尚未提交的選擇及雙槽更新。重播核對每張票略過當時的熱門頁，並要求實際受壓的一對票均持有本輪完整位圖。每輪都要觀察到另一組有缺頁，後兩輪因此能確認先前熱門的頁面重新成為回收目標。此測試不保證更新當下就停止使用舊票。
兩個方向交錯共四次開機，十二輪全部通過。每次各輪回收 976 頁，最後一輪由兩槽分取 943 與 33 頁。另一次固定位圖回歸實收 976、687、688，均符合實際缺頁集合。離線測試拒絕短檔、長檔、目錄、遺失檔案及序號、位圖竄改。

- 230 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- policyd-live-even 符合序列 `daaa77b08a0136ed6b77d4677e82a8b8c1230943f888f765e2ef17cedf9ca04e`
- policyd-live-odd 符合序列 `864a6c9d6bc90cfcfb673934406ba65bfeac2ca1f2e5541969dbfe4e7a6e70fa`

- 231 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- policyd-dual-even 符合序列 `88114c23ac4d47ed307d352d984c8f5edcd457fa46a35c7a191e009d3ea954af`
- policyd-live-even 符合序列 `6bafd3410509c1c90c94f3e58ec3334a3221fa5fd63b2d36473e7bdafd91b2df`
- policyd-live-odd 符合序列 `a4825d98c8808447e344d7c28f73379c6585866092d6777007d809bbf653bcee`

### P9 熱門位圖更新到雙槽交接（232–233）

--watch-bitmap PATH 沿用原子替換約定。每槽分別保存其提交使用的 1024 位元組，daemon 在既有監看迴圈中重讀位圖並與前槽比較。內容不同時提早走正常退役流程，後槽接替後依自己的快照再做判斷。控制組 --live-bitmap 只在取票前讀取。兩者都可能在舊票生效時消費舊選擇。更新作業都在使用者空間，監看迴圈通常休眠 25 ms，沒有保證更新上限。

測量以客體單調時鐘計算，從建立替換檔案前到觀察到連續兩張未退役票都記下本輪位圖。每次讀取日誌後若還未就緒就休眠 10 ms。重播核對位圖、序號、實際回收與駐留。此數值包含檔案與觀察成本。控制端等到新票再降限，不能推論連續壓力時沒有舊票消費。

232 四窗通過。更新與負載同步重疊，控制組四次觀察 1182–1213 ms，監看組兩個首次更新各約 805 ms，第二次約 11 及 22 ms。計時包含等待負載與 cgroup 檔案計量就緒，不能將全部時間歸因於換票。

233 四窗通過。改為先等就緒，再建立與發布位圖。首次就緒時間 753.6–904.0 ms，第二次 0.50–0.72 ms。自然退役四次觀察 1027.6–1246.7 ms，監看組 10.5–22.0 ms。兩組皆通過缺頁及帳務核對，控制組一窗各輪實收 976、687、688，其他各輪實收 976。不同窗回收量有差異，這些觀察值不代表一般效能或尾端延遲。

- 232 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- policyd-timer-even 符合序列 `6efad9df1fc4ccc65150478121d7455cb649542a1d75c795edf0428fee025050`
- policyd-timer-odd 符合序列 `fd2d497b30cc7834a22750e21013560dddfbd9b6fe556c76095b166f2d3437b9`
- policyd-watch-even 符合序列 `cf502c2dccf11e207736a3c021f2441af881c2994ccb9227f2577a8c6b941f16`
- policyd-watch-odd 符合序列 `9d0e10456ce769ab044011c3865644e216a541864499086162c600d13123ab27`

- 233 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- policyd-timer-even 符合序列 `d415882b8d738fbbef1f04cc2105db68a146896799a32e54bfd0469899140831`
- policyd-timer-odd 符合序列 `613b004b55adf3f25041b50df45ac9e58de133bd3a215b60658b39d334afc598`
- policyd-watch-even 符合序列 `3dd8c7286944cd30ecef2cb6d76e0f23070b7776ca7e9ce11631f47ec4004c68`
- policyd-watch-odd 符合序列 `ea19bd250223dbde72cc7d7fb441bcc3fa8c1c8c8ffcc7ffed1b729a7093e8d3`

### P9 更新後立即降限（234）

兩種起始頁組均先等第一對票。之後兩輪在負載與計量就緒後原子替換位圖，隨即降限，不等 daemon 也不讀取其進度。generation=0 表示未採樣。重播先要求所有提名符合各自的位圖、每票取用與實收相等、無備援、全窗掃描與實收均對帳。依退役順序串接每票實收的前綴，再依各輪缺頁數切分，比對實際缺頁集合。位圖與當輪不同的實收列作舊選擇，逐頁另計目前熱門集合的缺頁數。

兩次的第一輪各實收 976 頁，熱門頁零缺頁。第二輪各實收 973 頁，第三輪各實收 976 頁，這四輪全用舊選擇。第二輪各失去 323 個當前熱門頁，第三輪分別失去 694、652 個。四次降限呼叫耗時約 1.27–3.39 ms。兩次皆通過歸因檢查，均未保住當前熱門集合。

- 234 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- policyd-rush-even 符合序列 `784d6b29a2849f4372c21764a0fe3f15aeaf1729fb9fb6cd7cf87a2dc4ce5de4`
- policyd-rush-odd 符合序列 `b7786bb634609a0262f5ad2f1bf8f51897b4f9cc2b3c055249b34c7e81dd7b40`

### P9 主動通知與提前發布（235–236）

在 --watch-bitmap PATH --prefetch 後加 --eventfd FD，傳入由發布端持有的非阻塞讀寫 eventfd。每次替換檔案後寫入 1。daemon 的監看迴圈最多輪詢 25 ms，讀到計數後重新比較位圖。讀到通知不代表新選擇已提交。測試要求共收到兩個單位，允許合併為一次讀取。沒有增加核心回收路徑的等待。

235 發布及通知後立刻降限。四次均觀察到兩次通知。三次符合逐頁與總量核對，第二輪各有 247、247、623 頁沿用舊位圖，第三輪各有 527、976、976 頁。六輪目前熱門集合的缺頁數介於 81 與 496。另一次實收 2899 頁但掃描 2930 頁，差 31 頁，整窗拒收。這個差值只描述額外掃描。

236 改在收到負載的位圖時發布並通知，與 MADV_COLD、駐留和 cgroup 計量同步重疊，沒有另等 daemon。四次三次符合帳務及頁號核對。兩次所有輪次均無舊選擇，另一次第三輪 976 頁全用舊選擇，失去 468 個當前熱門頁。失敗窗第三輪第七張票用盡後有四次備援，總掃描比實收多 97 頁。提前量受工作進度影響。

- 235 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- policyd-wake-even 符合序列 `93b2d2c0f5698cd1efbeb37399875c315c2e9e4133e2e389982eb30655b87cbc`
- policyd-wake-even 失敗序列 `9234c6b697eae29c18a8805568a581b49eb57339c73b608b27770fca3214cdb9`
- policyd-wake-odd 符合序列 `a1dfb10d19aa7ad449915ac18115e85c47046f79aa697d878d5470a46c330178`
- policyd-wake-odd 符合序列 `40b924ac0bb0078eab865ee96084246c2d12849ea373d188e6c351c816ac3395`

- 236 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- policyd-lead-even 符合序列 `1e2f004a18edbc7786725977ed0c646ff8339f46058e2be3628d1ea36ce9eaac`
- policyd-lead-even 失敗序列 `66e1d1b1b9e48d4f71eb367ad13f3437ebfa3dffc72c08e73c18fbba4e1795f3`
- policyd-lead-odd 符合序列 `fdc8a48fed762fabfc4f9f376c3e6965f7f9c0be1d3f248aa6f1d89be606d143`
- policyd-lead-odd 符合序列 `876b5b244ac4aa9b3ad662f79776da515145bdc0214e35fcdab9842ae90cd764`

### P9 完整讀回前先發布（237–238）

第一輪照原流程。後續各輪先額外讀取與核對 2048 個熱門頁，發布實際讀取集合並通知，再讀回及核對整份 32 MiB 映射。重設與計量完成後直接降限，沒有等待 daemon 回報。除了原有 FIFO、缺頁及計數核對，這兩組要求每輪使用舊位圖的實收和目前熱門集合缺頁數均為零。

237 兩個方向各兩次，三輪每輪均實收 976 頁。238 兩個方向各一次，各十二輪實收合計 11712 頁，每次皆讀到 11 次通知。六次開機的 36 輪均符合所有檢查。238 通知結束至降限開始間隔約 181.5–1008.3 ms。負載的真實額外讀取和後續完整讀回提供了時間，也可能改變原生頁面順序。這組結果不保證更短間隔、未回報的工作集或持續配置壓力也相同。

- 237 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- policyd-ahead-even 符合序列 `a387fa6ceda3ac6465789403b5686efbc227f8b12dda1f893629539e15a6f605`
- policyd-ahead-even 符合序列 `e4a7612647a9f6134d48fb42f97f449879edc6305a9195a0045abd40eacc1378`
- policyd-ahead-odd 符合序列 `70fa2b90c6f1cd42284d8d4e0a714395396e1180108f4e12358ec21968963c28`
- policyd-ahead-odd 符合序列 `d367c640a7a1b24efb50935d355843fd953c981426a5935416adb8b1181cfc38`

- 238 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- policyd-cycle-even 符合序列 `72a829cb6d5f883742ec7e0eeb1aa5e9f271b8e95486671e5751e53ba2aa87d4`
- policyd-cycle-odd 符合序列 `a4ae4495d01d97fe1e3c2325035963e00b5101e15feaabccf25274dd5af2344f`

### P9 背景混合票保留兩頁（239–240）

bg-lfu-two 與 bg-lru-two 依既有規則在所有檔案候選中先後選出兩個不同位置。讀取序列為 4096、4608、4096、4608、5120、5632。LFU 保留前兩頁，LRU 保留後兩頁。重播逐窗核對遮罩並依固定頁號順序檢查兩次命中與兩次各 4 KiB 的裝置讀取。

239 兩窗都在消費完提名的 2891 頁後再要求一個檔案頁，拒絕原因 11。原生接手後只餘一個非活躍檔案頁，兩窗均拒收。

240 由控制程序在第二代提交後，對預計排名第一的頁做三次單位元組 pread，核對內容與裝置統計。兩窗都無新增讀取。重讀後的即時計量尚無變化，結算時活躍檔案頁數增加一頁，非活躍檔案頁餘一頁。四頁探測均符合預期，兩窗通過。不從總量判斷特定頁的活躍標記。此對照包含額外讀取行為，僅靠遮罩的兩窗皆未成功。

- 239 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- kswapd-bg-lfu-two 失敗序列 `92f61edbfc62a3d444960267d3985c74a1a5812c4cc1d6ca4229c64ae19d142b`
- kswapd-bg-lru-two 失敗序列 `cdd873fc5d1d64913fe9697b7bb742c91288ab340964fec4e6ee0a06dbc985cd`

- 240 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- kswapd-bg-lfu-two-warm 符合序列 `f410f7fbfc49d986e8f68b317fa54571663539e645b56b6bfcb67f12a5da76ec`
- kswapd-bg-lru-two-warm 符合序列 `e362253e907f6007b2f9fb8fa22eac1166624e5c683e2520e57cf5959c1f38d1`

### P9 daemon 依排名重讀（241–242）

兩頁政策新增 --warm-best，限附帶 --mapping 與 --history 的兩代測試。第二代寫入成功後，由 daemon 依最高分候選與系統頁大小換算位置，檢查乘法範圍後做三次單位元組 pread。測試控制程序只記錄前後磁碟計數，沒有替 daemon 指定位置或讀取資料。驗證器獨立重算第一名、兩個保留位置、其餘提名、駐留及四頁探測。讀回是一般使用者空間 I/O，在其他情境可能等待，亦不保證頁面升級。

241 四次僅一次全過。兩次檔案結果正確，但匿名二取分別有 854 與 17 頁仍在寫回。另一次在壓力觸發前已有回收。四次均保留。通過窗沒有二取。
242 交換順序重跑四次均全過，三次二取實收 639 頁，一次實收 914 頁。LFU 均自行重讀 4608，LRU 均自行重讀 5632，裝置未新增讀取。兩組合計八次五次全過。

- 241 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- kswapd-bg-lfu-two-auto 失敗序列 `bea273bb0472ccff790356303f9470b08ea1a0f44f5cb5f20d772666a1ff7ad5`
- kswapd-bg-lfu-two-auto 符合序列 `faa05bba6be0cacabd139a2f7af27899c292635f0a86f7da43908589566886f9`
- kswapd-bg-lru-two-auto 失敗序列 `bcf525a0bd562723202378feeec72af59052b24a699c372a197554444c429e39`
- kswapd-bg-lru-two-auto 失敗序列 `9c56511ad7d096c9bbb69bf5ef2db98983b1a609648f9f2e41bba7e190392857`

- 242 映像 SHA-256 `0a7fa47228756b4de3fa20c02a7bd5d0d80d8758ad6c03210ac0c075774f0cae`
- kswapd-bg-lfu-two-auto 符合序列 `8c0dbece22e683ceaa593958573b968db505e29ecd6173d61c315d1fe6944c59`
- kswapd-bg-lfu-two-auto 符合序列 `86df44c95bdc5b4dea3597ce780faa308aa580fec7f80d5d7fb461a056ebece8`
- kswapd-bg-lru-two-auto 符合序列 `7f42e03bc098bb0e00f135a136948fd2ebf13d13e9c946f9f71fb6070e630fe1`
- kswapd-bg-lru-two-auto 符合序列 `841efcc9ff421c18e19f929f75b1c9edb727de0ae0e8d2b98c8ea77a78493d07`

### P9 匿名再提名的時間與寫回（243–244）

命令 65 選用有時間樣本的排序票。只在這種票額外配置兩組各 1024 個單調時鐘讀數，共 16 KiB。第一組在初次回收批次返回後記錄實際保留的再提名頁，另一組在再取批次進入回收函式前記錄。索引依保存順序，同一批次共用時間。命令 66、67 在退役且釋放完成後才可讀。--retry-clock 要求提交前讀取回報 EAGAIN，退役後各讀兩次逐位元組相符，且未使用位置皆零。重播核對連續區段、數量、時間和原始頁槽的對應，與隔離時的寫回遮罩交叉比對。這是兩次處理間隔，無法確定個別頁面的 I/O 完成時間。

243 兩窗通過，一窗無二取，另一窗 914 頁皆回收，間隔 9.08–12.01 ms。244 四個計時窗兩窗通過，一窗無二取，另一窗 914 頁皆回收，間隔 8.91–11.54 ms。兩個拒收窗分別取 946、915 頁。前者自保存序號 348 到 945 共 598 頁仍在寫回，間隔 9.59–11.92 ms。後者序號 742 到 914 共 173 頁仍在寫回，間隔 8.78–9.24 ms。序號從零起算。跨窗時間範圍重疊，沒有可據以保證寫回完成的固定延遲。
244 同映像的未計時兩頁對照亦因寫回拒收，944 個二取位置中序號 351–741 共 391 個仍在寫回，之後還有實收。原排序守衛對照通過。只檢查首尾無法排除中間的寫回。

- 243 映像 SHA-256 `02709fe74f938ff47ccba4ae5b44f7a908ff878255e4ecec37e452aefbf2b4cf`
- kswapd-bg-lfu-two-time 符合序列 `2eba4bc070a93ba8e7ca510f843f6a8fffe5473385655112a4530738dcab5532`
- kswapd-bg-lru-two-time 符合序列 `57631d778ef7c125395a6f2eded8beb6083dd92fac8db5afd9d486ea855fc7c6`

- 244 映像 SHA-256 `02709fe74f938ff47ccba4ae5b44f7a908ff878255e4ecec37e452aefbf2b4cf`
- kswapd-bg-lfu-two-auto 失敗序列 `a43aa6c1c6cfbee36d77506884264ccb8d961b0b506145acb7362109e2f1718d`
- kswapd-bg-lfu-two-time 符合序列 `7ee6c1ec78611aa556d099e3ce68cb1b4300be6f974cd96d65646c1e6738bac2`
- kswapd-bg-lfu-two-time 符合序列 `2b2f452355a351d18c313ccdebe445c2909c0cff31ca48d9971fde980a06d600`
- kswapd-bg-lru-two-time 失敗序列 `4575513f0c4a94626ea8536582572d5717356cf05deab4927215b0af4bbf5c9e`
- kswapd-bg-lru-two-time 失敗序列 `6224512ae0afbf6c41932241a3a1921d6cbe9f48e8b09bb51f4e265177deb4ca`
- kswapd-bg-orderguard 符合序列 `f47db19e79dbe9c0c223dd41ec28a6d197920733fb86b636a36ebc6860dbbe1e`

### 245–246　匿名頁二取的候選配對

daemon 可選用 `--retry-pair`（68）。首次送出後留下的引用依序編號，前半第 i 頁仍寫回且第 i+512 頁已可用時，僅交換這兩個未消費位置。判斷只取樣寫回旗標，仍須在隔離時重驗。每對最多看一次，無等待、無追加票額。69 在退役後回傳四張位圖，重建實際二取順序及間隔，分列交換與提前後實收。固定寫回旗標的 C 測試以 ASan/UBSan 執行原函式，覆蓋保留數 0 到 1024、跨批與四種配對狀態，檢查引用、交換區項目與來源一致。離線共 94 項通過。

245 四窗僅 LFU 一窗完整通過且無二取。LRU 配對窗檢查 361 對，事件頁未全部出現在候選，拒收。另兩窗（含舊計時對照）在準備期即有背景回收。246 反向交替 LFU/LRU 四窗全過，檢查數依序為 0、318、512、512。兩組共檢查 1703 對，首位仍寫回為零，沒有實機交換或提前實收證據。合成測試只驗證交換邏輯。後續由 daemon 提交可驗證的配對順序。

- 245 映像 SHA-256 `76f59da6622ed558dce71c7618666ca17ebfe6690004c7454c2bb795743535fd`
- kswapd-bg-lfu-two-pair 符合序列 `6b00383abecdbcafff1a1609822dd1de8a861eaacbbd1ba930f42ebb19da6df2`
- kswapd-bg-lfu-two-pair 失敗序列 `cee57204eb93b065aa09c613f6bfce7fa3e6575c1a8afe6655977f72f5e172f7`
- kswapd-bg-lru-two-pair 失敗序列 `d6779faee369e113dd32bf1dc6c84a183d13849f9c9f9aaf930cdba23ecba2b5`
- kswapd-bg-lru-two-time 失敗序列 `6d8598885a86a5555e09b046245dfb33a2c16b0290bb5a2390ba652f3c2bda3f`

- 246 映像 SHA-256 `76f59da6622ed558dce71c7618666ca17ebfe6690004c7454c2bb795743535fd`
- kswapd-bg-lfu-two-pair 符合序列 `ca329bcc7e0de1d3e09c2303ba6e459efef6218491c7d51c8bbfbe60573efe18`
- kswapd-bg-lfu-two-pair 符合序列 `d5a07fd33dee0d14fa45f42b71a4a7eb9af8cf9cbec230429ddf02b9736e6dd2`
- kswapd-bg-lru-two-pair 符合序列 `34f789b9439267557f7a337c5e7cfbf52b27011ae4172d2c844e35f87f4ac5c9`
- kswapd-bg-lru-two-pair 符合序列 `719843cbb699251b92ea19dc35145647d6719160ceb48cf69886f28ccad9dd37`

### 247–248　由 daemon 指定二取配對

命令 70 使用 512 個 16 位元位置，須恰為 512 到 1023 的排列。daemon 的 `--retry-mirror` 送出 1023−i，序列逐段記錄並獨立驗算。保留數不足時只略過缺少夥伴的那一對。原始與鏡像兩種配對在 0 至 1024 個保留位置的合成測試皆過。核心建置無警告，95 項離線測試通過。

247 四窗通過。缺表、低於 512、高於 1023、重複位置、再次提交均拒收，同票修正後可提交。舊排序對照通過。LFU 二取 914 頁，檢查 512 對，未觸發交換。LRU 無二取。

248 三窗只有固定配對 LRU 對照通過，鏡像 LRU 在準備期已觸發背景回收。鏡像 LFU 二取 936 頁，檢查 512 對，其中 144 個前位仍寫回，110 對兩側均寫回。將 622–655 反向提前至 368–401，34 頁全部實收。這些頁原先都在前 936 位內，故只觀察到順序改變，沒有新增前綴外的實收頁。仍有 254 頁隔離時寫回，整窗拒收。不得把提前數當作淨收益。

- 247 映像 SHA-256 `c228f8863accad983f96f0200a21f1048bacb9fde60572c72e4e83db8bea44af`
- kswapd-bg-lfu-two-mirror 符合序列 `67a1fa0c251751613c82009fd3bcd1f1174b8dbbb81396b4f173dc12c6358518`
- kswapd-bg-lru-two-mirror 符合序列 `8709de09675b97a1706ee73827d655d3fcaacbe919ef27011c2194d444d8c076`
- kswapd-bg-mapguard 符合序列 `1c10101d650d583f2b7aeb8402b0201772672a9672a7c983e61f9bef6b72db47`
- kswapd-bg-orderguard 符合序列 `3d0e10cabac2b860c0601297f0a1a5e87c3852f3d2ecfa0fda6180bd83ffb8f5`

- 248 映像 SHA-256 `c228f8863accad983f96f0200a21f1048bacb9fde60572c72e4e83db8bea44af`
- kswapd-bg-lfu-two-mirror 失敗序列 `579452b1a6b5eb8f740034ab2126b5cca835c7c96b5100ac36d674afc5fb9a92`
- kswapd-bg-lru-two-mirror 失敗序列 `fa0ba0503c4575e1f3a51add2f470c6ae9591563da336d9c466f1e5bdad0c7f4`
- kswapd-bg-lru-two-pair 符合序列 `a6814265e9925f121993b4a03095cfe763cc4bbc87405858007571fb52b13fda`

### 249–250　同層群組離線與同名重建

249 兩次均使用未提供節點清單的映像，無法通過拓撲前置檢查。250 使用支援 NUMA 且僅啟用節點零的獨立 guest。兩張未提交票分屬同層群組，輪流將一個 worker 移至根群組、移除舊目錄並同名重建，保留舊目錄 fd 比對 inode。兩個方向均觀察到身分改變，舊票與跨組序號回覆均為 ESTALE，舊票不能結算。另一組原回覆仍可提交，四類各 1536 頁未消費，重建的空組綁定回 EAGAIN，兩個 worker 完整讀回。另一次循序雙組寫入對照通過。96 項離線測試通過。尚未驗證已提交票遇到離線時的實際消費。

- 249 映像 SHA-256 `c228f8863accad983f96f0200a21f1048bacb9fde60572c72e4e83db8bea44af`
- qd-proactive-offline0 失敗序列 `d025d4b2c183f41a84dad4dc8cc9a11fb6eeb3727670da3c665f708a813cad92`
- qd-proactive-offline1 失敗序列 `3f0d7765d21346611684d6a48eb5443bef75cab040a361ca51d244a6b02e7aed`

- 250 映像 SHA-256 `79bd05b2fb7891b9b0d80c33c0780e9f13d97e704a7945425287278e8cea23de`
- qd-proactive-offline0 符合序列 `bc89f8db5e58256c95b9498fa1398d5f7ce9768dc4ff8ffc190f8314388ae0f4`
- qd-proactive-offline1 符合序列 `90b1129019080bf0572229857a19a4743119efa607fa0ef9c3d99099a0b278eb`
- qd-proactive-scope0 符合序列 `d295a91e041811ce224fd5b9dae84de878829da64d9b71fb6b7572fe8572570a`

### 251–252　另一組已提交票的消費

兩個獨立 daemon 各完成一張空閒票、提交第二張後，將其中一組 worker 移到根、刪除該群組並同名重建。保留舊目錄 fd 和兩邊已提交票，只向存續組寫一次 2 MiB 的 memory.reclaim。取樣從重建後開始，舊 worker 的頁表與檔案駐留、同名新組的空帳分開驗證。

四次含反向重跑均通過。離線側四類各 1536 頁未取。存續側每次 38 輪，依序取用匿名 180、檔案 532、活躍檔案 398、活躍匿名 894 頁。匿名送出 180 頁，檔案實收 532 頁，逐頁變化、群組及全域差額均相符。雙方讀回正確，另一次循序對照通過。四份序列各改寫 writer、身分、檔案頁計數、事件、PTE 變化、當前用量、停止原因及讀回結果，32 份均拒收。仍須驗證同名新組自行施壓時，舊票不被誤用。

- 251 映像 SHA-256 `79bd05b2fb7891b9b0d80c33c0780e9f13d97e704a7945425287278e8cea23de`
- qd-proactive-survive0 符合序列 `3c20d793f8050a0d91f77e559eed379725e71735ff030ad4203c6e60e66badc4`
- qd-proactive-survive1 符合序列 `c9e82893016e60a481b933d669b7fdc7839edfbb6fa6f07a1737524b09f833a0`

- 252 映像 SHA-256 `79bd05b2fb7891b9b0d80c33c0780e9f13d97e704a7945425287278e8cea23de`
- qd-proactive-scope1 符合序列 `dc04be3523acb440c94cb31da3ce0ab91e16f8d9fcae664b392d1804bfc1097e`
- qd-proactive-survive0 符合序列 `e9dd914d2e9662b0c7888b4777b3958bccadd7333a0efa0179db883ad48c3e52`
- qd-proactive-survive1 符合序列 `de85be16d15c9e9d41cb50421267923ccfd29f319c5693042c9208eff1ca2dbf`

### 253–255　同名新群組主動回收與重新綁定

兩個 daemon 各提交第二代後，移出一個 worker 並同名重建群組。第三個 worker 在新組另建匿名負載與唯讀磁碟第三段 32 MiB 映射。原 worker 保持存活，三者均完整讀回。每窗只在新組寫入一次 2 MiB 請求。新組計數與第三個 worker 對帳，另一組逐頁與計數須不變。舊票結算時路徑取得的 current 屬於新群組。

253 swappiness=0 兩窗均由原生回收掃描並實收 527 頁檔案頁。254 swappiness=100 兩窗各原生掃描 895、換出 328、實收檔案頁 567。兩張舊票均無消費。另兩窗先退役兩個舊 daemon，重新開啟同名路徑、以新序號提交 75% 降級策略。每窗 41 輪，匿名送出 169、檔案實收 512、降級檔案 371 與匿名 1401 頁。255 將 CPU 與磁碟區段分開指定後重驗三種情境及存續票、雙節點單票對照。共十一窗均符合，雙節點單票仍含原生差額。九份同名新組序列各改八處作獨立負對照，72 份均拒收。未測只換一個 daemon 時兩組能否同時持有可消費票。

- 253 映像 SHA-256 `79bd05b2fb7891b9b0d80c33c0780e9f13d97e704a7945425287278e8cea23de`
- qd-proactive-recreate0 符合序列 `7efd16c0490ac4aaeeb45eac50a8583ef175e3c278870781aa191b919ea0bc6f`
- qd-proactive-recreate1 符合序列 `80aba0949effa8f6c7e3f002945652066d7887cdccd732680e6dadbd950afcea`

- 254 映像 SHA-256 `79bd05b2fb7891b9b0d80c33c0780e9f13d97e704a7945425287278e8cea23de`
- qd-proactive-rebind0 符合序列 `ded1df3d397c9fd143c135af0fec7513e962be8b9fbb14ef8c686abdbb83b837`
- qd-proactive-rebind1 符合序列 `69557bf62bd0289874fafd69417ea4f879fd48eb5a1e3d4f91984e3049b6fb01`
- qd-proactive-replace0 符合序列 `8f3ad4af59c30070168ba911cfaf4e01df85aedcec2eae7b2cab961dae7eeae1`
- qd-proactive-replace1 符合序列 `803fe742132a5dd1ecf60bac64d622d06002de7e5c1fc34a9f0d54d4015d2395`

- 255 映像 SHA-256 `79bd05b2fb7891b9b0d80c33c0780e9f13d97e704a7945425287278e8cea23de`
- qd-proactive-dual0 符合序列 `70fb6f38acff2a48f232dc3d2d761cea9d04ced88da100ceab99dfb4d6bb629e`
- qd-proactive-rebind1 符合序列 `c4cbbbcb98a072d4911f750f47d81ff05bc68bdc9ba0e5b213bd6f6f4a287095`
- qd-proactive-recreate0 符合序列 `7159231f5d9640eda87a4e198fa9880ab0df017dbfa92d81672518dbebf5d439`
- qd-proactive-replace1 符合序列 `10a2c04c44ff0e4d52c424441ebb2dd9efd1541b47190ca48974aa913346aa7c`
- qd-proactive-survive0 符合序列 `c897b8166a39b7a9e266966fac2d961b5bb28a7031b0758e5512c9c6d37f20fe`

### 256–257　只替換一側 daemon

新組已有第三段負載時，兩張舊票佔用名額，額外綁定回 EBUSY。只停止離線組的 daemon，舊票四類共 6144 頁未取。新 daemon 在同名群組取得第一張票，再次額外綁定仍為 EBUSY。先讓新組用 75% 策略，再讓存續組使用原第二代半額票，各寫一次 2 MiB 的 memory.reclaim。兩個方向各兩次，五個世代的序號範圍互斥，新票晚於四張舊票，三個 worker 資料均正確。

四窗各由新組送出匿名 169、實收檔案 512、降級活躍匿名 1401 頁。存續組各自為 180、532、894 頁。逐次核對未施壓組不變。這些寫入由控制程序循序觸發，未涵蓋同層兩組的 memory.max 直接壓力。

- 256 映像 SHA-256 `79bd05b2fb7891b9b0d80c33c0780e9f13d97e704a7945425287278e8cea23de`
- qd-proactive-rolling0 符合序列 `d46862d205ce1d3383bac00e81b058ddd43edd8741b4913b869d66de2ed39067`
- qd-proactive-rolling1 符合序列 `0c93109b9bbee3e4cf9f341bdc1ed5d2896b8d3f0c21babae8a730bae527bc7c`

- 257 映像 SHA-256 `79bd05b2fb7891b9b0d80c33c0780e9f13d97e704a7945425287278e8cea23de`
- qd-proactive-rolling0 符合序列 `67b592182f64aa06fba53cb959bf6ec35153eb12a658b4cf0372443d44a1626a`
- qd-proactive-rolling1 符合序列 `7b66af3ef76390de12cde751df4cadbd849a0d25420807d8e88b48b4bc2c6155`

### 258–259　同節點雙組直接回收

新增 71 與 `upager-quota --direct-scope 0`，只接受 tail-half 或 tail-full。重用 TAIL 的四類候選、提名表與結算格式。兩票限同節點、同層不同 memcg，與主動票分開。原保留鎖、重驗、原生備援與兩票上限不變。拒收同組重複、主動與直接混用、指定節點票混用、兩張已在位時再綁定。每組獨立 daemon，第二代提交後才開始，逐次將 memory.max 調低 2 MiB，取樣後恢復。

258 兩個施壓順序均通過，四次各送出匿名 192、實收檔案 572、降級活躍檔案 412 及活躍匿名 365 頁。259 固定寫入順序，讓活躍匿名降級全額策略在兩組交換。全額側各為 195、583、412、709 頁，半額側與 258 相同。逐組直接掃描、實收、逐頁轉換與全域分類差額相符，非目標組不變。既有主動循序及單側換代對照各一窗亦符合。96 項離線檢查通過。這裡的直接回收由降低上限觸發，尚未驗證同時寫入或兩組配置觸頂。

- 258 映像 SHA-256 `e65a646ca03b7c2363692cf6da717762c2d4ad9c0ddfd3bcb020bbf6c52b804e`
- qd-direct-scope0 符合序列 `8a8c1fc66cc8eee3799a0e7555da31e69a1151585b78df79d54e9d48a44ab29c`
- qd-direct-scope1 符合序列 `ce915069031bee8b93f2cf0cddcce402f8ec62ab703ec573fdfb225835cecac1`

- 259 映像 SHA-256 `e65a646ca03b7c2363692cf6da717762c2d4ad9c0ddfd3bcb020bbf6c52b804e`
- qd-direct-split0 符合序列 `c4aa244cd4846aac9bced30ff65bacf52d4e418287b5f854ce9a0b883a8081fe`
- qd-direct-split1 符合序列 `99c9ab1c1043f1d9a690370a72bb0838aeefe4c70a0df65f2854a61c94378935`
- qd-proactive-rolling1 符合序列 `20cda49f96dfc3f8feaa8c8c7e213ae10ee92f6195ce7ff5e7dbfafcc0727e04`
- qd-proactive-scope0 符合序列 `6d342382aa3690b0bc6c72501be9446e9cbf34e1ecda4cd28af02ad1ddceefa1`

### 260　重疊降限

兩個分別固定在 CPU 0、1 的程序同時等待放行，各降低所屬目標上限 2 MiB。以獨立 PID、群組 inode、前後用量及寫入起訖核對。全額在第二組時寫入計時區間重疊 3337831 ns，四類逐票與逐組差額全符。全額在第一組時，該組降級數 1121，票內兩類合計 411 + 708，差兩頁，拒收。此窗未量測保留鎖忙，原因待驗。主動並行對照通過。寫入區間交疊不證明核心同時執行。

- 260 映像 SHA-256 `e65a646ca03b7c2363692cf6da717762c2d4ad9c0ddfd3bcb020bbf6c52b804e`
- qd-direct-concurrent0 失敗序列 `66db084034cc4ca865faa60777ac41b4fde62fda719d0f2f9aed30fe472bfaa3`
- qd-direct-concurrent1 符合序列 `2ea301567666b872ff31ae9385038513e0feb81de545473d10f94a17e21c0466`
- qd-proactive-concurrent0 符合序列 `0dbabfaacd3eed3d2e47b8fd004efd5c1131709e31017f9e9da64c6a3258afbe`

### 261　直接回收的取票鎖觀測

72–73 只記錄綁定單一 CPU 的 writer 在非主動、有目標群組的直接回收取鎖失敗時，四類請求及尾端次數。與主動窗的結束命令分離，錯誤命令及重讀皆須 ESTALE。此模式不追加取鎖嘗試。四次同步降限皆未觀察到跳過。三次完整通過，另一次半額側檔案隔離 571 頁、實收 570，群組實收也為 570，拒收。該頁已隔離，不能歸因於取票鎖忙。主動鎖觀測對照通過。第 260 組的兩頁差額仍未定位。

- 261 映像 SHA-256 `f3b97a2b267bfd39b598b138bdef0af585443c35a0b8c35dbab7bc405c9230bc`
- qd-direct-lock0 符合序列 `19900d618000295b74451e7216146b6d43e17f8ff1539e1c3090214bfb2e1a3a`
- qd-direct-lock0 失敗序列 `75c02cd25f0dafd1f53e0c0931606d107dc8a2394c148b226dcf7f6a478864e3`
- qd-direct-lock1 符合序列 `2d7c37483d212f12439bc89739bc4d5be5ad70366a9e46bc9fa4c2abbabe5177`
- qd-direct-lock1 符合序列 `bf3efc66d22b265cd320da4494a740d464d55ee4513feb275c55d9592857ec5e`
- qd-proactive-lock1 符合序列 `2599a15fb91f095981c1ade8559e55f21a3e6098c4d8d787d222f57e6eba6740`

### 262　已隔離檔案頁的路徑計數

命令 74 綁定直接壓力診斷票，75 在退役後讀取同票累計。只在該票的非活躍檔案回收中收集 free_it 和 keep，另計初次頁鎖忙、引用判讀保留或活化、解映射失敗、無 mapping 與移除失敗。引用判讀包含反向映射鎖競爭等情況，不能直接解釋為應用程式讀取。每次核對 freed 等於實收，freed 加 kept 等於隔離，分類總數不得大於 kept。兩次讀取須相同。

四次雙組診斷均全數實收，兩側各 583、572 頁，共 4620 頁。另一次不開路徑觀測的取鎖對照通過。98 項離線測試通過。四窗均未重現第 261 組的一頁保留，不能倒推原因。下一步在提名後再讀取特定頁，驗證保留路徑。

- 262 映像 SHA-256 `d1f8d0930adfd5f00b905ab41f7aef21a6a7bc0885d56a74d9bd7c82279f9412`
- qd-direct-audit0 符合序列 `136b1b115ac43e75bbf37ee922b38f399e64bb35785e59fddf970e4b6b37e141`
- qd-direct-audit0 符合序列 `938e14b85bb5c9790bddeadfcf0c0419d6757aaf3a747b8bc0ca5402db4db17f`
- qd-direct-audit1 符合序列 `85e4e88ea6adfea07cc8474114984bda514f739c79cf150cc8a6558d6472a58e`
- qd-direct-audit1 符合序列 `ce3ff5e49a1777a4aa0c4e92fc547cb4470ecd7387036391ed831b0f5f8d3381`
- qd-direct-lock0 符合序列 `0220e387535cd66d001be0d02397320469792bb1f94703838d45e322e1488d70`

### 263–265　直接回收保留應用指定的間隔頁

263 兩窗在第二張票提交後，由全額組的 worker 每隔 16 頁對原先冷區做一次映射讀取，核對 192 個位元組後才放行兩個降限程序。兩次皆有 37 個重讀頁不再駐留，引用判讀保留數均為零，拒收。僅憑這組結果不能定位核心未保留的原因。

264–265 僅在直接診斷票開放第 4–7 個非活躍檔案窗的 UP_PRE_INDICES，依傳入的可讀映射及世代取得頁號。daemon 接受 `--direct-audit 0 --mapping /dev/vdb --avoid-every 16`，在各窗依序取前 384 個非指定位置，數量不足拒收。此處間隔由實驗事前給定，應用重讀仍在提交之後。獨立重建 2048 個相異位置、逐窗核對 QD_PICK 和 QD_STRIDE，消費前綴須與 8192 位 mincore 缺頁集合完全相等。

264 初判仍使用冷頁排序，兩窗誤用舊遮罩。修正後重播兩側均保留全部 192 頁，且各實收對應 583 頁。第一窗對側有一次取票鎖忙，跳過四類需求 2、3、5、3，額外換出 2、實收檔案 2、降級 8，整窗仍拒收。第二窗符合。265 三個間隔窗與未排除的診斷對照皆過，三窗各實收 583 頁且無重讀頁損失。100 項離線測試通過。待以工作程序實際讀取紀錄取代事前指定的間隔。

- 263 映像 SHA-256 `d1f8d0930adfd5f00b905ab41f7aef21a6a7bc0885d56a74d9bd7c82279f9412`
- qd-direct-touch0 失敗序列 `ef187f3edb6281a3b255ce6706812b55b1867e466763a2cf02cc253656b0ac11`
- qd-direct-touch1 失敗序列 `9fa905607b557ad2713dcdbeddd53077998d271b6759b0ba928d81aea8fe33b2`

- 264 映像 SHA-256 `6c2f4e9b509998c9baac82b0395b0e50f58a20ce86b6bf6d2e54172e6c74bfe4`
- qd-direct-stride0 失敗序列 `cf44da3d23a17b409059ec595e1bb8a72866ad6c9b9ad6ee3231d2f3891680b2`
- qd-direct-stride1 初判使用預設冷頁遮罩而拒收，修正後重播符合，序列 `00964bae5d3979f1694f3cb98d1f533679f024321d3e1241f64234397743699f`

- 265 映像 SHA-256 `6c2f4e9b509998c9baac82b0395b0e50f58a20ce86b6bf6d2e54172e6c74bfe4`
- qd-direct-audit1 符合序列 `f042080ca92cc4cf23eb02a007d12d6d29b95ed441f7098109d6a4819e9d3b25`
- qd-direct-stride0 符合序列 `8a22ee905c46c5e5b66abf4c1fdb723ca25487ac88daffa6f98773c72bcb2c43`
- qd-direct-stride0 符合序列 `c455d967f951f9f555a8edc9b69c7a241ac19ef9614930a38541367b9f502058`
- qd-direct-stride1 符合序列 `da804c61cfba060774eb28978dcaf6ff175a1849b7f5dc9d08cf095e25a39633`

### 266–267　應用讀取位圖與兩側獨立選頁

在獨立 guest 使用 `upager-quota --direct-audit 0 --mapping /dev/vdb --avoid-bitmap /exclusions` 配合 cgroup 及 tail 策略。此原型的位圖為 2048 位元組，第 i 個檔案頁對應第 i/8 位元組的低位起第 i%8 位。每代綁定前重讀，發布端以完整檔案改名。檔案長度錯誤、候選位置超過 16383 或任何一窗不足 384 個可選位置皆停止提交。與固定步距互斥。

第一代讀到全零。第一次提交後 worker 在每 16 頁中依組別和區段編號選一個位置，讀取並核對資料後標記共 192 頁。控制程序等讀取完成才發布。第二代 daemon 依位圖選頁，獨立重建兩代位圖與提名順序。266 兩個單側窗通過。267 兩窗雙方同時使用完整位圖，每窗 384 個重讀頁全數駐留，兩側實收 583 與 572 頁，交換策略後數量跟著換邊，與兩份提名前綴完全相符。單側位圖回歸符合。固定步距回歸窗尾端取鎖忙一次，額外降級 32 頁，拒收。101 項離線測試及 ASan/UBSan 位圖讀取、容量及範圍對照通過。測試使用單次發布及兩代票，尚未覆蓋配置觸頂。

- 266 映像 SHA-256 `6c2f4e9b509998c9baac82b0395b0e50f58a20ce86b6bf6d2e54172e6c74bfe4`
- qd-direct-bitmap0 符合序列 `5a7bf2819ebaff841a85367a50031ff121efb65bf015068d01187d229bf854a9`
- qd-direct-bitmap1 符合序列 `028adc9d34ed21893b75828cefa0ca026cbb949009c2608d5bbebf9b486b4952`

- 267 映像 SHA-256 `6c2f4e9b509998c9baac82b0395b0e50f58a20ce86b6bf6d2e54172e6c74bfe4`
- qd-direct-bitmap1 符合序列 `a6b7128b49a6aee4f7fca0ebcf67c36c7222491af35fc9e620328df651cb7c13`
- qd-direct-both0 符合序列 `60bbe5e2bab4178b903a21527e8ed1e9accae06ce1a50c4895929bab144f87b6`
- qd-direct-both1 符合序列 `f3ecb5d095896a1212da8260932f3b840f002e764a92905aa7c1761b44d8a0a9`
- qd-direct-stride0 失敗序列 `0dff941d2fb9e31b333bcea044eb0eaa29bbd826853224fa5215226b82b3a17f`

### 268–271 雙側配置觸頂

兩個固定 CPU 的子程序各在目標群組保留 256 頁餘額，再同步逐頁寫入標記並核讀。written 表示涵蓋的配置長度。時間交集包含排程。兩側各重讀 192 頁供 daemon 避開，逐頁核對檔案缺頁與票內選擇。要求 max 事件、無 OOM、實際回收至少配置頁數減 256，最後一項為實驗門檻。

268 的 charge 初版為 896 頁，只算 anon 漏計 swapcached，兩窗失敗，失敗結束後亦見客體交換裝置寫錯。269 改列兩項並核對總和，352 頁兩窗皆過。270 的 mid 512 頁僅方向 1 過，方向 0 一側 253 頁低於 256。load 896 頁兩窗都見 64 列溢位，兩側重讀頁分別失去 44/39、31/33。方向 0 另一票只剩一頁可降級。無法認定完整接管。271 重跑 352 頁兩窗與兩個舊對照全過。離線 102 項及 C sanitizer 回歸通過。

- 268 映像 SHA-256 `6c2f4e9b509998c9baac82b0395b0e50f58a20ce86b6bf6d2e54172e6c74bfe4`
- qd-direct-charge0 失敗序列 `4a55692cefdba1ecce75676d93479e06797233b5ff59fc9f3a05a9d6da5fdb96`
- qd-direct-charge1 失敗序列 `38980cc4f83b132517f1c8e54663b3d9c1b128f9d0571c60baa84942744db137`

- 269 映像 SHA-256 `6c2f4e9b509998c9baac82b0395b0e50f58a20ce86b6bf6d2e54172e6c74bfe4`
- qd-direct-charge0 符合序列 `0bf52bab72ab3e3c1c542d3723ce841d38a0916e3ab08df977439c3451d4d7d3`
- qd-direct-charge1 符合序列 `5e90cb60401ff865a9acd5b64c142f74a8e6019083d87ea16e98cb4c5b00594c`

- 270 映像 SHA-256 `6c2f4e9b509998c9baac82b0395b0e50f58a20ce86b6bf6d2e54172e6c74bfe4`
- qd-direct-load0 失敗序列 `86fa48c6b28f6268f76e90f7236f34075752c2becd155f3d15765cdcb92b5b25`
- qd-direct-load1 失敗序列 `26454c0f03931326c0626cb9b16f569cdc49e9f715bbba5b48f48eac003584df`
- qd-direct-mid0 失敗序列 `4d08145b45d75e8cc8c579ddfd21c592f29e27733107a542948fc377ea07b315`
- qd-direct-mid1 符合序列 `cb3b7a53b86d496ee7e51991403d2f261e6a448add45d11bdec7f779634a161c`

- 271 映像 SHA-256 `6c2f4e9b509998c9baac82b0395b0e50f58a20ce86b6bf6d2e54172e6c74bfe4`
- qd-direct-both0 符合序列 `e79095fad5b70ff5d1489366078c9d7b984f36e4bee0b4155a381d82fd15ac3e`
- qd-direct-charge0 符合序列 `817529ccbc5bf5750200f67e76432107af7d8adbd2e5ba860c7ff2a69c2fb064`
- qd-direct-charge1 符合序列 `4a90a3dbf7920d893d16963a295b6cc84ad970bda174c8fbd966554bea9e3022`
- qd-proactive-concurrent0 符合序列 `f80d1636a2ab271e65c396950a25008e3e3414055043b056d6da897e1c5ba513`

### 272–273 尾端降級與長帳本

命令 76/77 限直接回收，獨立配置 64 列掃描及兩類降級擴充，合計 128 列。daemon 以 --direct-long 將一般降級表和額外尾端分開，後者每次指定 8 或 4 頁，核心接受 1–32，保留欄須為零。同步 896 頁兩輪兩方向均耗用 76–84 列，無溢位。兩輪方向 1 全過，每側各保留 192 頁，檔案回收 670、655 頁。方向 0 兩輪均失敗，272 一側 637 未達 640，對側漏一次降級請求。273 一側漏一次含 7 檔案頁的請求，亦失去 7 個重讀頁，無法由數量確定因果。兩個舊對照過。

嚴格核心編譯、102 項離線測試與 C sanitizer 回歸過。另核對第 65、128 列及超界、未用列非零拒絕。對 272 方向 1 複本分別竄改尾端方案、三類第 65 列索引、總列數、溢位與尾端指派量，七份均遭拒。兩項改動一起測量，未分離各自效應。

- 272 映像 SHA-256 `f0487c18bebc07cccbb35d82235ff53b215a09d6e1b7b196bee28f40fa1d19df`
- qd-direct-long0 失敗序列 `bcfd3668787524be6786cf18662939dc883693a070a591c10914673e3acd4eb1`
- qd-direct-long1 符合序列 `b633b7893b30300e1aa3e43bfab39e0fe611700c98c560d582fc17f62e01926c`

- 273 映像 SHA-256 `f0487c18bebc07cccbb35d82235ff53b215a09d6e1b7b196bee28f40fa1d19df`
- qd-direct-both0 符合序列 `2c377bfda4510797e90fdb81d3ae990c283e239113e2bae94d04314a32f14908`
- qd-direct-charge1 符合序列 `9ae5dbed948f42f17b50052d3acb74b379035abb2ae7c14a772eb4e74f517fc7`
- qd-direct-long0 失敗序列 `0d48c817ebc80b2d35e5c37a88a85f87b719e336ee34ca108f1ae071a3aa46c6`
- qd-direct-long1 符合序列 `45f53b9d5568f11295f573339d262e9b5ca0315b1ea99bf64bcb043f394585a1`

### 274–275 直接回收一次重試與固定上限

命令 78/79 只為綁定單 CPU 的診斷 writer 啟用一次額外 trylock。沿用身分及時間驗證，初次失敗不保存票，重試仍失敗照常回退。274 兩個直接重試窗未遇競爭，方向 0 一側仍只收 637，方向 1 過。未重試長票對照漏一筆，主動重試對照過。

275 在觸頁前將雙側上限同定為 16640 頁（原本兩個 8192 頁陣列再加 256），先確認初始用量落在 16384 至 16639。保持 896 頁配置和 640 頁最低檔案回收門檻。兩輪交換策略皆過，兩側各保住 192 個重讀頁。兩次掃描、兩次尾端重試取鎖成功，未記剩餘跳過。兩策略分別回收 726、701 個檔案頁，94、86 列。固定上限改變實際餘額，不能單獨歸因於重試，未證明競爭必能恢復。103 項離線測試過。

- 274 映像 SHA-256 `238a1ee49498ab9673026a8c9df25254e0c56a2682209645c6cd1ad507301006`
- qd-direct-long1 失敗序列 `1da3694f086256ababecfe742b259872a3101721be3e4597fc6c1e5558f45389`
- qd-direct-retry0 失敗序列 `c14ed3efc8e40dc7e5e3ab5e13ca54cb279f3cd509270a8715c2f4d61b808800`
- qd-direct-retry1 符合序列 `ede3992014bddb4841970d1c92786e21c64f717c1c4f12c197928c1af7416060`
- qd-proactive-retry0 符合序列 `2d25b9776ba58dc6aead78523727f40eb1dc6aff89c340a1eaf0c6025e269fac`

- 275 映像 SHA-256 `238a1ee49498ab9673026a8c9df25254e0c56a2682209645c6cd1ad507301006`
- qd-direct-fixed0 符合序列 `c35752de41f0633437a02ac1056fb2439fb9a84c3be59ac6e23ddffd8fe7799e`
- qd-direct-fixed0 符合序列 `b70cb2a8c241c3275e28bb882fc7e2c130293bbf8530f16858df27a3433ad956`
- qd-direct-fixed1 符合序列 `ef9ed13ab6c876847c022d4987df020a8cba33e7abf0d780e85fd5116f9151a3`
- qd-direct-fixed1 符合序列 `7dfaf1f499923fe6bb66e4557ed6642cd53c21723ffabcda1e8f3a3d7eb53864`

### 276–277 由 daemon 分配非活躍頁掃描比例

兩側都採 tail-half 和 4 頁尾端額度，固定上限與重試條件。--direct-long 新增 --anon-percent 1..99，最接近整數，平手偏向檔案，總數為 1 時給檔案，其餘兩類至少各 1 頁。逐列重算 513 組預算雜湊及實際指派，依兩類實際掃描量比較匿名占比。

兩輪雙向及舊對照共五窗通過。交換後 25% 端均換出 241 頁、回收檔案 701 頁，12% 端均為 110、726，重讀頁零損失。比例是各列目標，總量受取整與回收輪次影響。換出只核對頁表和計數，不視為同步實收。103 項離線測試及 sanitizer 回歸過，含所有百分比與 1–512 頁的分配邊界。

- 276 映像 SHA-256 `238a1ee49498ab9673026a8c9df25254e0c56a2682209645c6cd1ad507301006`
- qd-direct-ratio0 符合序列 `3c36ecc4e31d9a6d7748a2305d66a2a1746d68cd3c3141b623578108ae95b800`
- qd-direct-ratio1 符合序列 `45bdc8d0236b6cbf16cac2e2d19e59c2d7819678f3d628e17535e1fcb08e2e31`

- 277 映像 SHA-256 `238a1ee49498ab9673026a8c9df25254e0c56a2682209645c6cd1ad507301006`
- qd-direct-fixed0 符合序列 `ff39daa2fd89d7f5526425ddad921df0d6ab2664470a8ee8094cb1a90a5f2257`
- qd-direct-ratio0 符合序列 `a4aa3475e9a8d4a7b677afd02fc245f3adb740d8632c14ea70ecd3aade8b9dd5`
- qd-direct-ratio1 符合序列 `fed1d0578097e1f1e470b39ae83d72b18229c00deb3461ede7e305e3dd6acd75`

### 278–279 依候選重讀數調整匿名額度

兩側同用 --anon-percent auto，在 2048 個檔案候選中逐一核對應用位圖。實驗分界為 96，達標將匿名目標提高至 25%，其餘用 12%。驗證器重建兩側整份位圖及候選交集，重算每代雜湊與每列指派。兩輪換邊四窗皆過。第一代均 0，第二代讀 192 頁的一側交集 128，另一側讀 48 頁交集 48，均保留重讀頁。未比較效能或最佳分界。

279 固定比例對照有一次一般重試仍未取鎖，該側請求含 15 檔案頁，失去 15 個重讀頁，整窗失敗。不能從數量推出頁身分。離線 103 項及 C sanitizer 回歸過，位圖另測 95/96、末位和票外標記。

- 278 映像 SHA-256 `238a1ee49498ab9673026a8c9df25254e0c56a2682209645c6cd1ad507301006`
- qd-direct-adaptive0 符合序列 `9f39823dbdbb9f74d10c041712c937de53ca9c4ae019875337be4e9dd8e150c3`
- qd-direct-adaptive1 符合序列 `162fc9eb0c5ac3564841a608803f69e3b56ae8dd34b27c524285fd00716d6460`

- 279 映像 SHA-256 `238a1ee49498ab9673026a8c9df25254e0c56a2682209645c6cd1ad507301006`
- qd-direct-adaptive0 符合序列 `23d5228d8649ef3ae20ca2a5d1c6729191141adf74798f5882cb13a44af14f30`
- qd-direct-adaptive1 符合序列 `f64dc1c15b718a0352ffb6efd5cdacace12958e697a208b46a5458d5c82e83ae`
- qd-direct-ratio0 失敗序列 `1cf72e6ce284ddb216f6a83adbda265f341eecdb55151774ee61416be942faab`

### 280–281 常駐服務熱度反轉

同一對 daemon 連續三代，每次在閒置票有效時清除應用位圖並重新讀取、原子發布。兩側先後交換 192 與 48 頁讀取量。前兩代計時退役且無消費，第三代施壓。檢查每代候選交集、位圖與額度，駐留保護僅要求最新一代。通過的兩個方向均見一側比例 12→25→12，另一側 12→12→25。另兩窗各有一次重試失敗且同側失去 7 個最新重讀頁，均拒收。兩個舊對照和 103 項離線測試通過。

- 280 映像 SHA-256 `238a1ee49498ab9673026a8c9df25254e0c56a2682209645c6cd1ad507301006`
- qd-direct-shift0 失敗序列 `933ec5cabae8eba26d2254aef07d316b46edb4e9ed643d5144ad5a68076d05ab`
- qd-direct-shift1 符合序列 `f230690067a03c1bfc5ed8e3fac8455c2134fbd9f4e871ef8bf75134d40d726a`

- 281 映像 SHA-256 `238a1ee49498ab9673026a8c9df25254e0c56a2682209645c6cd1ad507301006`
- qd-direct-adaptive0 符合序列 `ec72bb8c7cf5f123cc4894894228f88ae2e235e62b20ad7c3be4d7e3a187a57c`
- qd-direct-shift0 符合序列 `4263373d7d19e8eaed20bb4718819594d2098e4b5972cd1fb6a4267f3808916c`
- qd-direct-shift1 失敗序列 `a6ae184033edb5d3e0b0e6e9c340bac7915f4c49bfc914e90c3ae9c3e3cba1d7`
- qd-proactive-scope1 符合序列 `d9e5227111e43e267f1efd160af628d639b0e2147ed8d4f15a4434fb1ee20229`

### 282–283 診斷 writer 逐次試取

命令 80/81 限指定直接回收 writer，初次取鎖失敗後最多額外 trylock 四次，後三次前用 cpu_relax，記錄各次成功數。各次成功數之和加未恢復次數須等於遇競爭的掃描及尾端合計。三輪雙向反轉六窗與兩個舊對照均過，六窗合計四次競爭全部第一次重試成功，無第二至第四次成功樣本，無從認定增加上限有收益。舊模式維持原次數。104 項離線測試過。

- 282 映像 SHA-256 `a1acd1788bdc92d9a3a9c39e104bc212ccbdc55cf699df33da90aee31c820dc5`
- qd-direct-burst0 符合序列 `664297707ca3baa20e4ec02e1f6315047bebaef76274ad34db4db5663a04fb6e`
- qd-direct-burst1 符合序列 `b80bb8a786238468141da5e061d93bababa68d6648b9f82b9ebe8fa800dff23c`
- qd-direct-shift0 符合序列 `4d80b3bde77b0aa483616492a58a991690fc2772693aecf61feb23cb7685133a`
- qd-proactive-retry1 符合序列 `a1089af0b18d07c7d84ccc92dfc8afc2057dbe90a1b4972679fbc2263ede9586`

- 283 映像 SHA-256 `a1acd1788bdc92d9a3a9c39e104bc212ccbdc55cf699df33da90aee31c820dc5`
- qd-direct-burst0 符合序列 `dbe4f6ed64b7fcceea880c82e03f54cb7da41dbf5641e1d58707ffb079773bae`
- qd-direct-burst0 符合序列 `7e99462303e968aac74de03912ab9c0bc623ae825fa4220111da027ee1c7ee87`
- qd-direct-burst1 符合序列 `6a3fa079091d86f3f6e13f386fe301037d7b10e4d31995ffa2a65321f88c882d`
- qd-direct-burst1 符合序列 `eef8f4405c7659dfb97294b94c8ff762bf771ecb010e29ce5098905375baabc4`

### 284–287 非活躍掃描總量

命令 82 在長票上允許每列總數從一半向上取整至全部，daemon 以 --scan-percent 50..100 逐列向上取整後分配兩類。測試固定匿名目標 25%，交換 75% 與 100%。284 測試程式變數重名，編譯失敗無開機。285 方向 1 過，方向 0 漏一次尾端。首版仍沿用全零列拒接語意，286 起新命令對正預算拒絕全零，舊命令不變。另驗短回覆、511 頁時的零、255、512、尾端 0、33 和保留欄非零都拒收，同票修正至半額與尾端 32 可提交。

286 兩個負載窗各失去 19、7 個重讀頁且有取鎖失敗，兩個舊對照過。287 換邊皆過。100% 端原始／指派／取用為 970／970／942，75% 端為 1207／926／926。100% 端六列檔案指派 35–38 只取用 32，合計差 28。原始總量會隨後續輪次改變，不能將指定比例當整窗減量。核心仍生成基準並可提早停止。105 項離線測試、C sanitizer 回歸與六個非法命令列參數檢查過。

- 285 映像 SHA-256 `48aba69ae23fb987936fd90fb92cc639c8d0453e916723445d807fe54a3f41c4`
- qd-direct-volume0 失敗序列 `183a11d7f487b088d406c4809f8b3174237b69bbf3c735d9348e5623cad92a5c`
- qd-direct-volume1 符合序列 `bd239c79443db810a92999de3c5865f90b1aba8353b3e8b3d54df38c2c44ec12`

- 286 映像 SHA-256 `7f7e68dcd21b3ecb355e429c22f6a153c7468110420eafb17a76eee319ea1e6e`
- qd-direct-burst0 符合序列 `13420611a5d8142499905a9d28c2c5e1bfea62ffe19429aaf10c7e83564549c0`
- qd-direct-ratio1 符合序列 `834ab4d86cd8f7e542f6224a31365b33bcd87d667c1f62768879c8526af35bca`
- qd-direct-volume0 失敗序列 `4b37cfd270c20f4e912a3e8ab9fc6145c8793b92c6d151c0d7e2cf5042a8e74c`
- qd-direct-volume1 失敗序列 `f70347622a9bbecc21488394fb20efe97e67e3600ad87dabe452381314637355`

- 287 映像 SHA-256 `7f7e68dcd21b3ecb355e429c22f6a153c7468110420eafb17a76eee319ea1e6e`
- qd-direct-volume0 符合序列 `ec89ef5e807a5e1e0dcfcfcfa8397313e1ae9970f0bea034d1d0af299b0b1b4f`
- qd-direct-volume1 符合序列 `5b74ef60b96ea9f43f052eb631aaada614ee62bd645da4ad251c92bdcaa01ea9`

### 288–289 跨代同步切換總量及分配

--scan-percent auto 搭配 --anon-percent auto。交集達 96 時每列總量取 75%、其中匿名目標 25%，否則分別為 100%、12%。自動總量窗加驗每列四類指派均全取用，288 在新增此條件後重新驗證。兩輪四窗三過，通過窗兩側原始／指派／取用分別為 1207／926／926 和 836／836／836。289 方向 1 尾端一次競爭用盡四次重試仍漏接，票外多降級 32，拒收。兩個舊對照、106 項離線測試和 sanitizer 回歸過。每列全取用仍不能證明票外零備援。

- 288 映像 SHA-256 `7f7e68dcd21b3ecb355e429c22f6a153c7468110420eafb17a76eee319ea1e6e`
- qd-direct-autoscan0 符合序列 `8daad09bd3ea8df2d94326acedf09a57b16ae54cfc8c13c1eb4e8a751373080b`
- qd-direct-autoscan1 符合序列 `cef8795f5b937534f3fc32c2c1f4d94829572fa293e11a433e07baac532db8f4`

- 289 映像 SHA-256 `7f7e68dcd21b3ecb355e429c22f6a153c7468110420eafb17a76eee319ea1e6e`
- qd-direct-adaptive1 符合序列 `c23c65cac48192ab9cf64498823c9e095ce70b5f6830b664902353f5fc747a17`
- qd-direct-autoscan0 符合序列 `6a6bff5027bb8e84ca05ff4de776e5b9d63290ca6a8a5f16362f7ad8776bfedd`
- qd-direct-autoscan1 失敗序列 `779fb78b1bb81b5d262a4e70a1d729a16d1fa133090aabae0b8e6bc8e1235995`
- qd-direct-volume0 符合序列 `ddf8ea37cd632a62faa1824ccb5d2540bd5fa0492c02a1fb59bb291d801ffa19`

### 290–291 同步調整兩類活躍降級

--age auto 配合兩項自動掃描決策。高交集時檔案降級半額，匿名加量、尾端 6。低交集時交換加量類別，尾端 4。加量取四分之三向上取整，在不低於半額下限制為 32 頁。完整驗算每代兩種表雜湊、尾端、逐列取用及獨立端點。

兩輪交換熱度四窗及自動掃描舊對照過。高交集側匿名換出 230、檔案實收 713、檔案降級 627、匿名降級 989，低交集側依次 107、711、670、668。106 項離線測試及 C sanitizer 回歸過。全窗計數不能辨認每個活躍候選的去向。

- 290 映像 SHA-256 `7f7e68dcd21b3ecb355e429c22f6a153c7468110420eafb17a76eee319ea1e6e`
- qd-direct-autoage0 符合序列 `a62fb4d1df30fd45608d772897276489825b015f2b4de9188f1c8adb78427506`
- qd-direct-autoage1 符合序列 `0f8da0599ffe673f928561a8d6b113a55129bc2cc52180a629b2afa84d5b5f84`

- 291 映像 SHA-256 `7f7e68dcd21b3ecb355e429c22f6a153c7468110420eafb17a76eee319ea1e6e`
- qd-direct-autoage0 符合序列 `338422616c87ccac5ed8acff118363fdffd226c7bcb0042162b8e3be48845c25`
- qd-direct-autoage1 符合序列 `b44003faf0317d19a15648c1860078dcc84350ce7951647b4709a37e161f23f2`
- qd-direct-autoscan0 符合序列 `fe5cd210cfb9bab7852e31a0636e7ca5eea8fda5d30131ee07670704a7c7471c`

### 292–293 活躍檔案指定排除

命令 83 只接受直接總量票的活躍檔案窗 8–11，沿用可讀映射、序號與有效期檢查。--age mapped 在活躍檔案窗另外選頁，首窗保留原本 64 槽避讓。每側另讀 160 個活躍頁，第二、三代各有 64 頁出現在 2048 候選，重建位圖、偏移、每窗 384 個選擇均排除交集。非活躍比例只計非活躍交集。兩輪雙向與一個對照全過。293 增加兩種錯窗與錯序號拒收。106 項離線檢查與 C sanitizer 測試過。仍待獨立核對活躍檔案逐頁降級結果。

- 292 映像 SHA-256 `ff897c204ba79eb508980cdb199fc3637d9c2b8661af85d2936f3b4376e27034`
- qd-direct-mapped0 符合序列 `b5b68b8990200bb8de9d324f4b41d3fe09e280cd9f89d5d4be89db079c5db49b`
- qd-direct-mapped1 符合序列 `47a55dc83e0d700302148654c4140f8fa4af48b875144abac3556ff315f1d9a3`

- 293 映像 SHA-256 `ff897c204ba79eb508980cdb199fc3637d9c2b8661af85d2936f3b4376e27034`
- qd-direct-autoage0 符合序列 `4b007091a569206060e4bd18bf0380f31a4cb3261475c76f5d3099c9c740834a`
- qd-direct-mapped0 符合序列 `94e2113800cf98c6f1f314a1fb0b64efe26321f82bf3576939c23981c7c10f01`
- qd-direct-mapped1 符合序列 `5829c293da15aa735b80b0520e9e539fce356d5073e11296db6068a8a1ead5c2`

### 294–295 活躍檔案降級逐頁核對

客體觀察者對每側原本活躍的 5120 個檔案映射位置，在放行前與兩個配置程序結束後查工作程序的 pagemap 和 kpageflags。要求兩端為同頁框、檔案 LRU 且可回收，起始皆活躍。僅輸出相對位置位圖。驗證末端轉非活躍集合等於 daemon 提名序列的實際取用前綴，並與 160 個重讀位置不相交。兩輪雙向四窗均精確符合 627、670 頁，舊對照與 107 項離線檢查過。快照逐頁讀取，無法排除兩端之間的短暫變化或相同頁框重用。

- 294 映像 SHA-256 `ff897c204ba79eb508980cdb199fc3637d9c2b8661af85d2936f3b4376e27034`
- qd-direct-flags0 符合序列 `fd2d45c4568e76c64a78f8d1d8a2fe2f187765109cd6bac9a0053dbadf739d93`
- qd-direct-flags1 符合序列 `11e1f4f3fe515796a75d6efd0cf86d2eef8bc35626a7526fb51ab82693b8613c`

- 295 映像 SHA-256 `ff897c204ba79eb508980cdb199fc3637d9c2b8661af85d2936f3b4376e27034`
- qd-direct-flags0 符合序列 `d5f2a220e106eeb963880ee520408eae42ad50c5cf13c30a49b9285917e2d56a`
- qd-direct-flags1 符合序列 `fe3993950090ceefea87a2008b7738912b5c5d948d7bce03431ec4e691e9bf85`
- qd-direct-mapped0 符合序列 `ed938d647d5eb40ec8bea901c39aad0582cbc6a09cdcfef4b76b3e36cd38dbdc`

### 296–297 匿名位圖

客體對原工作程序的匿名範圍逐頁取樣。起始 3072 頁應為非活躍、其餘 5120 頁活躍。核對原非活躍位置轉交換 PTE，原活躍位置轉非活躍且仍在匿名 LRU，拒絕其餘轉換。兩輪雙向及舊對照全過。高交集側 230 個換出、989 個降級，低交集側 107、668。107 項離線測試過。這裡只將匿名變化位置的數量與帳本比對，尚無逐一對應候選位置的證據。

- 296 映像 SHA-256 `ff897c204ba79eb508980cdb199fc3637d9c2b8661af85d2936f3b4376e27034`
- qd-direct-anonmap0 符合序列 `38b3f6250f297ac2e75dd4e48e4e1520043724327eec34658e588a90cd7c96d7`
- qd-direct-anonmap1 符合序列 `b731efdd839dd0209aab0760e1759461631bc00e2b2c6fd601e769f67ab22035`

- 297 映像 SHA-256 `ff897c204ba79eb508980cdb199fc3637d9c2b8661af85d2936f3b4376e27034`
- qd-direct-anonmap0 符合序列 `a7aa6883a30d38f0a23292de5ce333eafb037d848f429ec8b467357f16679096`
- qd-direct-anonmap1 符合序列 `9860a0195ca2354ec3f147b715c01f4b866ff9f12640a3d9bcb577e2fac1de29`
- qd-direct-flags0 符合序列 `fcb8a8e2de3bc6c30253517356e8bee5d7b8e11fdca05115b3c0a363e1e4d829`

### 298–300 工作程序授權的匿名範圍

命令 84–86 建立獨立描述符、由有權限的工作程序一次登記本身可讀的私人匿名範圍、用未提交的總量票查兩組匿名窗。每次最多 64 頁，只回傳區域內頁偏移。描述符固定 mm 與數值區間，不固定 VMA 或頁面，不阻止退出，重新映射仍須按查詢當下解讀。daemon 以 --region-fd 繼承對應描述符。觀察者只在客體內使用頁框號。

298–299 各雙向及舊對照通過。獨立複核後 300 改用目標 VMA 偏移及 PVMW_SYNC 核對目前 PTE，避免依賴其他 mm 的 anon_vma 存活。偏移讀取暫存引用釋放前拒絕並行提交，反向亦拒絕，未刻意製造共用 fd 的競爭。300 雙向及兩個舊對照過。測未登記、錯類型、同層別組、工作程序已退出、錯序號、兩種檔案窗、提交後，以及重複登記、保留欄與檔案映射等拒收。108 項離線測試和 C sanitizer 回歸過。

匿名換出、降級與檔案回收、降級的端點集合分別等於四類 daemon 選擇的取用前綴。這是端點比較，無法推定每頁的執行時序或中途未發生其他變化。

- 298 映像 SHA-256 `f087fff0639f03ce0364aca012c7905029a48b0d630a39a7c1eb1df8b4ce5746`
- qd-direct-region0 符合序列 `0d33a040b4881947ab3e2fe19261adca828894843036d14ddef1e1ee57094fbe`
- qd-direct-region1 符合序列 `22754436c08ad37ed6d0c2b293d30c21f2203351932fe024824b33b3bbf43487`

- 299 映像 SHA-256 `f087fff0639f03ce0364aca012c7905029a48b0d630a39a7c1eb1df8b4ce5746`
- qd-direct-anonmap1 符合序列 `537773b808f951debf4070a1e1cea608d778889e43aac616a5bc4568ea74794d`
- qd-direct-region0 符合序列 `01af0a4a08b83bfccd13000e7230567ad05fc4cae2b834f840e3f38aee2e5f65`
- qd-direct-region1 符合序列 `d36217108d2b87e5e97196de3968ea3d1437e6d5a3af2be20c19675e354e6160`

- 300 映像 SHA-256 `4ac67060bb840eccda1d58109b4e48c5790a8f62aacc8ed29852a5acad52ba62`
- qd-direct-flags1 符合序列 `7fd3274657dc617820ce2177066a7d9c258db8e9a8c1908d60fae15cd2523f60`
- qd-direct-region0 符合序列 `b820495d67e8dc3f3dd2a0ecccea8a4d041e3071633f24ebe8c4db258d07d852`
- qd-direct-region1 符合序列 `e57011704dbdf5cf9d6926ca38962fbf9817923183b6095e5d371e6a3b2efd09`
- qd-direct-volume0 符合序列 `8171d90c5dab49cea56a136f19c02607509310687d4b813db7cd6a627298056b`

### P10 第 301–303 組　匿名讀取與上一代位圖

兩個工作程序各在第二、三代讀取不同的 256 頁匿名資料，每代含原非活躍頁 96 頁與活躍頁 160 頁。位圖在檔案區後各用 1024 位元組。daemon 依相對位置跳過標記，第一個活躍窗另保留前 64 格，每窗仍選 384 頁。歷史位圖只在提交成功後更新。

301 的兩個方向及 303 的單代重跑均失敗。高、低兩側分別隔離 230、107 頁，端點只見 222、103 頁換出。缺少的 8、4 頁全在上一代讀取位置，當代標記未見換出或降級。這是位置吻合，單憑端點無法確認各頁未換出的原因。

302、303 兩代排除的四窗均過，四類頁的端點集合都符合指定前綴。這裡總共只有兩代非空位圖，尚未驗證舊標記退出後的行為。

- 301 映像 SHA-256 `4ac67060bb840eccda1d58109b4e48c5790a8f62aacc8ed29852a5acad52ba62`
- qd-direct-protect0 失敗序列 `3522cc4b99cdc236e8d3728a9f25c564b54670d4862bb3e2b1d261baf778bcf5`
- qd-direct-protect1 失敗序列 `29037b8dcbbce4af40b883a110ff2e05f6b539f00191d607ee440403cfd6e882`

- 302 映像 SHA-256 `4ac67060bb840eccda1d58109b4e48c5790a8f62aacc8ed29852a5acad52ba62`
- qd-direct-history0 符合序列 `9d3a52659ff31f43b729613f751aa13bc082b534c909338348cffc559c2976f3`
- qd-direct-history1 符合序列 `7cfe41b05d5a13c1c9a194985244216a8acdcb945dfc6945d00e79e683c907e9`

- 303 映像 SHA-256 `4ac67060bb840eccda1d58109b4e48c5790a8f62aacc8ed29852a5acad52ba62`
- qd-direct-history0 符合序列 `12e1de12a9616ea1f6fda88f5d80d6fc47c658de0953e2998b2e9ff4ae18b0c8`
- qd-direct-history1 符合序列 `f4780d5642e3ba8798e3ee139083b7275c197970df880652ad4c79ddc9c2c5ad`
- qd-direct-protect1 失敗序列 `ae2365180dcdc71991056e1686f79a9e29a3f29193b8df2fe492a9c8befaf9e9`
- qd-direct-region0 符合序列 `449cfb4d4836a8acd0748a6c6f547e1925c9604d40b1d95fd88244cc20f68e85`

### P10 第 304–307 組　標記退出與應用端降溫

304 兩窗讀取與 302 相同，daemon 仍核對區域並記錄位圖，匿名 FIFO 忽略標記。兩窗均失敗。高側隔離 230 頁，實見換出 215 或 216 頁，低側隔離 107 頁只見 100 頁換出。另有當輪讀取的活躍匿名頁高側 31 頁、低側 21 頁被降級。

305–307 的三輪匿名讀取起點依序為 3、19、11，第二個工作程序各加 5，間隔 32 頁。305 僅保留最近兩輪，兩窗都缺高側 8 頁、低側 4 頁，均屬第一輪。306 保留三輪，兩窗過。延長保留仍有到期問題，候選不足 384 頁時拒絕提交。

307 維持兩輪保護，第三輪由工作程序對第一輪的 96 頁原非活躍匿名頁各執行一次 MADV_COLD。兩窗都通過。高、低側取用前綴中分別有 8、4 頁來自這批頁，均見換出，四類端點與資料讀回核對通過。這項介入需要應用程式合作，提示成功本身不能證明換出。各窗仍使用診斷寫入者的有限重試。

- 304 映像 SHA-256 `4ac67060bb840eccda1d58109b4e48c5790a8f62aacc8ed29852a5acad52ba62`
- qd-direct-observe0 失敗序列 `4b0b5b62fcfdf7ec02cfe9d4d440133efcdbb57f885988e3fdde6bdde5e9125e`
- qd-direct-observe1 失敗序列 `d03e0905d98f9ae955dc9e818fca418a0c7571724a7f84ad2befef0847970811`

- 305 映像 SHA-256 `4ac67060bb840eccda1d58109b4e48c5790a8f62aacc8ed29852a5acad52ba62`
- qd-direct-cycle0 失敗序列 `f406b6c3d59d5d905f60957cd3c10959ece878ea22e0d4852ee7503c0cd79d93`
- qd-direct-cycle1 失敗序列 `b8e6593a08b02cbe1e9f704d53eff47f6c3fbb7027c85603392cccea36f63a9b`

- 306 映像 SHA-256 `4ac67060bb840eccda1d58109b4e48c5790a8f62aacc8ed29852a5acad52ba62`
- qd-direct-retain0 符合序列 `74b639421e0b5e3cc205de643a1e65d482199f9bb49b46ea40535f7cbfb8ffd1`
- qd-direct-retain1 符合序列 `9aa9ecc10f6ba8a834005a20b3cf51f9eb2be97a4929e4b4a1cc9afdbaf1d036`

- 307 映像 SHA-256 `4ac67060bb840eccda1d58109b4e48c5790a8f62aacc8ed29852a5acad52ba62`
- qd-direct-cool0 符合序列 `9a2db3c4bdc102340a9e8f4033e5dc4d895ae68d38380d678e18e7f7635d7296`
- qd-direct-cool1 符合序列 `da5f6ef43099de0a39ff2363579cf4da9fe2c46c09b6ed6269052a3fab22f2a0`

### P10 第 308–311 組　一般寫入者與 daemon 選擇的有限重試

308 移除寫入者探針及其額外嘗試。方向 0 高側有 15 頁標記檔案頁失去駐留，方向 1 過。309 由 daemon 選用命令 87，方向 0 低側取用活躍匿名頁 664，實見 696 頁降級，方向 1 過。這兩組都無實際重試計數，無法歸因到特定鎖競爭。

310–311 修正換票時的授權檢查。daemon 以 --lock-tries 4 要求在原先取鎖失敗時最多增加四次非阻塞嘗試，限目標 cgroup 的直接回收。兩槽提示不解參照，取得鎖後核對目前票券、目標及期限，路由與可用額度另驗。命令 88 在退役釋放前回 EAGAIN，之後兩次讀回須一致。

四窗均過，311 方向 0 側 1 尾段第一次與第二次額外嘗試各成功一次，其餘三窗未見額外取鎖成功。計數不含用盡嘗試仍失敗，也不保證取鎖後消費。311 普通寫入者方向 0 未啟用額外重試也過。樣本無法推算改善率。

- 308 映像 SHA-256 `4ac67060bb840eccda1d58109b4e48c5790a8f62aacc8ed29852a5acad52ba62`
- qd-direct-plain0 失敗序列 `cfe1cfe080e42088ef7e195460c735528f5cbf30b8ec51f45b55a26ff99ef250`
- qd-direct-plain1 符合序列 `98a1a16e70ef219b1cc3f5fa11cda4d668ba1dc24eac3ddd07df84963d648edb`

- 309 映像 SHA-256 `991dcac19075a2a0b44e9a7b729a39351efa6ace84108a4e81d921df126674de`
- qd-direct-reserve0 失敗序列 `60d82c4e2af02f0a20e3cd7cfe32c9cf624666c9ff837726c39a2bc8fca4713a`
- qd-direct-reserve1 符合序列 `6862eb34e2068c13af68ed24b8a9d3b70d6a0c8eb01b5f0e093d6e4130281393`

- 310 映像 SHA-256 `21bf605fbe5cffd1d7bf2695ac8645e706d887c59df4c0f9ced04c966ce98ff2`
- qd-direct-tries0 符合序列 `200fd38a39000261684ca812ca80517ac3925db477c8130bef0a3307e43ea45e`
- qd-direct-tries1 符合序列 `56064d6283930c67c77dee6f03c8a05bd5d13bf7e6213b1f9839e5f3ad02f8cc`

- 311 映像 SHA-256 `21bf605fbe5cffd1d7bf2695ac8645e706d887c59df4c0f9ced04c966ce98ff2`
- qd-direct-plain0 符合序列 `cf45f84b31828edce6c7c1ba53bfbc19a7b0d71a1ce09af124caa48bd78d23e3`
- qd-direct-tries0 符合序列 `2269d13f97c347b36eceb2dffd38fe63b304269de0d92b6a2688184b0af270f8`
- qd-direct-tries1 符合序列 `8377dd8b0babc6f268cc57fd270006ee5f13a9b666df6561e6a4cbda05dcf1cf`

### P10 第 312–313 組　匿名頁存取位元取樣

命令 89 在既有匿名區域身分檢查期間從同一份在場 PTE 取得 young，以最高位回報。命令 86 維持原格式。daemon 設定 --sample-young 1 後跳過已存取頁，匿名讀取不再寫入應用位圖，也省去首輪到期的 MADV_COLD。測試仍保留初始化降溫、檔案位圖和工作程序的區域登記。

兩方向各兩窗通過。每窗兩側各四代，每代各 4096 個位置，共 32768 個候選觀測，含跨代重複。兩側合計非活躍及活躍匿名候選各代各見 0、128、256、384 個存取位元。逐位與預定讀取集合相交核對，四類取用前綴符合端點，讀回通過。313 另驗提交後拒查、舊介面回歸。位元未由查詢清除，無法辨別次數及時序，全熱時候選不足仍拒絕。

- 312 映像 SHA-256 `6f3a07d9ba974823a923ac771c461c736de8733d3361138ab49212c91d2c7462`
- qd-direct-sample0 符合序列 `5a1b48cb0945dfe5ecdc733c38cddefc2bb576593bec4b2b679b05da6730fb51`
- qd-direct-sample1 符合序列 `48ac34149c4b6ec272267a4b8b427e1c287de145e0390c9f4e55a68e955a8d8a`

- 313 映像 SHA-256 `6f3a07d9ba974823a923ac771c461c736de8733d3361138ab49212c91d2c7462`
- qd-direct-sample0 符合序列 `afca641f513796b18d6a99d182f3457b8bb33471cb3866ab7518d804679d6fee`
- qd-direct-sample1 符合序列 `a2d5334243dcf975d361aef08b24680555d8bdafa81d151a2a2d4a9a8484602a`
- qd-direct-tries0 符合序列 `55e3722767342fe77186127209e7900dcdc90a523c2f9204d24ce281b3f72428`

### P10 第 314–317 組　四類 PTE 取樣與取用前綴外的缺頁

工作程序透過同一區域 fd 登記唯讀共享區塊裝置映射。命令 90 要求原 mm，保留檔案參照至關閉。命令 91 核對 VMA、檔案、頁與在場 PTE，回傳檔案位置和 young。查詢未清除位元，映射不符時不猜測冷熱。這裡只測 4 KiB 基頁、已登記的單一映射及兩個各 8192 頁的區間。

工作程序保留讀取位置供測後核對。兩個 daemon 都只接收所屬區域 fd，未提供應用位圖或資料裝置路徑。--sample-young 1 和 --sample-file 1 依候選位元排除四類頁。314–315 固定熱區，兩側非活躍檔案候選各見 128、48 個標記。四窗三過，315 方向 1 側 0 缺 710 頁，707 頁符合取用前綴，另 3 頁位置為 1、25、39。舊匿名取樣回歸通過。

316–317 改用 --sample-file delta，僅依相較前次提交新增的標記計算熱度，保護仍涵蓋當下全部標記。前後候選更替也能形成新增標記，不能解讀為存取頻率。三輪移動讀取區間，高低側互換，兩次方向 0 均過。兩次方向 1 均失敗，側 0 缺 714 頁，706 頁符合取用前綴，另 8 頁均未入選，位置為 1、5、9、17、25、29、39、43。其中 9、17 為最後一輪讀取。可用 audit_file_prefix.py 對完整序列重建最後一代檔案差集。這只核對端點，不足以認定票外缺頁的原因，不改寫完整驗證的失敗結果。

- 314 映像 SHA-256 `bd57cf1dcc28a094f76371055702a6563ef3d2434090118422e4abe04cc33951`
- qd-direct-allpte0 符合序列 `cb8da947038ac942cbf24b85569b6caf99f651d8530b771a5d65b59ba79e78fd`
- qd-direct-allpte1 符合序列 `a789c284387019e118661ced260eae97690f5ec5288a21e8054b101c422b0976`

- 315 映像 SHA-256 `bd57cf1dcc28a094f76371055702a6563ef3d2434090118422e4abe04cc33951`
- qd-direct-allpte0 符合序列 `ee19eeeb51cc55ef53a2095ce7d17b6e9b26f95c433a38f85b9a15b12d2cfee8`
- qd-direct-allpte1 失敗序列 `709516f8c7356e994a1b06feb0de1db0c259cd600fc50fccde34006c70ae8836`
- qd-direct-sample1 符合序列 `3e2218c26c48e164a415a4765fb481421a87b2d906cdeba883a211cfcbd2fc4c`

- 316 映像 SHA-256 `bd57cf1dcc28a094f76371055702a6563ef3d2434090118422e4abe04cc33951`
- qd-direct-delta0 符合序列 `1164564c8bf2f315b4cac4b78414ae242d38515d461d63d4850456927f88d893`
- qd-direct-delta1 失敗序列 `8cd0191bffe8957e3ceb2fd79a6b0ede8c8cb34faf9504846eaaf2df3a79dc50`

- 317 映像 SHA-256 `bd57cf1dcc28a094f76371055702a6563ef3d2434090118422e4abe04cc33951`
- qd-direct-delta0 符合序列 `9e93bad5074b61e1e8a87a7ea545779c2c130e3f9d71125c8aa37b6776bb7bba`
- qd-direct-delta1 失敗序列 `6b5752c660f7429cb18fd2d1d9136003f3c1e220e3d93952c7e88373700078dd`

### P10 第 318–320 組　寫入者旁觀計數

318–319 寫入者只記錄漏接，額外取鎖仍由 daemon 選用。四窗皆過，未見漏接。319 另有移除旁觀計數的方向 1 失敗，側 0 有 7 頁未入選卻失去駐留。探針與排程皆可能影響時序，無法回推未測請求。

320 保留旁觀計數，取消額外嘗試。方向 0 過，方向 1 側 0 兩次未取得鎖，非活躍匿名、檔案、活躍檔案、活躍匿名請求為 5、7、13、5。相對票內取用的直接掃描與降級差額為 12、18。票外 7 個缺頁全在讀取集合，配置端匿名加快取少 20480 位元組。側 1 另有 1 頁在取用前綴內仍駐留。整窗失敗。

audit_file_prefix.py 另外列出配置差額，不會放寬完整檢查。六份旁觀紀錄各以 mutate_file_audit.py 驗 13 種錯誤。最初將結束時間加 1 ns 仍可在合法區間內，改為明確越界後 78 種變體皆拒絕。

- 318 映像 SHA-256 `399811b595e2c79e5ab22cdd1942f8da7616064d2d8d5d3dcc58f1439849782f`
- qd-direct-miss0 符合序列 `efeb461f13b5c6d8c9a973a6a093fbe941cc71eca42411898f3386f8033dbfc8`
- qd-direct-miss1 符合序列 `b4fdcd78dd5a1a5f28bcbf8b6656f87931e2a507beb789f0ba7dcaff47cd7f9a`

- 319 映像 SHA-256 `399811b595e2c79e5ab22cdd1942f8da7616064d2d8d5d3dcc58f1439849782f`
- qd-direct-delta1 失敗序列 `ccd3998caf16b4fae00b6c0ca07cfa1a3c7d08cd85d2044551244023c9beac83`
- qd-direct-miss0 符合序列 `ebc27b7bc780ebba3c4b1680bcd343d88a69533756351622f91c7fa6856ba177`
- qd-direct-miss1 符合序列 `c65b2b9a39ef1e94960fdd8b594fd32c56de852c7d04b09b50eb773dd9e5c971`

- 320 映像 SHA-256 `399811b595e2c79e5ab22cdd1942f8da7616064d2d8d5d3dcc58f1439849782f`
- qd-direct-noextra0 符合序列 `9079aa8aa6bbf41c9f027a658e6df9cace159353a4fce73eda00b7a29ed89763`
- qd-direct-noextra1 失敗序列 `7ccd64c864335b8fe9856ac56861a6ec5653eedf2b7f330c4d3fbe2f8ac2858b`

### P10 第 321–322 組　一般寫入者與按票耗盡計數

命令 92 查詢命令 87 的額外取鎖全部失敗次數和四類請求。只在耗盡時尋找 RCU 仍可見的同 lruvec 記帳物件，跨代可能漏計或歸入新票，撤下前可能包含剛過期或正在關閉的票。零值不保證全程沒有原生回收。退役查詢在鎖外等待讀者排空，兩次讀回會影響補票間隔。普通票拒絕查詢，退役前回 EAGAIN，退役後兩次讀值須相等。

321 方向 1 側 0 觀測到一次耗盡，請求為非活躍匿名 0、檔案 1、活躍檔案 2、活躍匿名 1。掃描差額 1、降級差額 3。檔案取用 710 頁，實際缺 711 頁。位置 1 屬先前讀取且未選中，單驗最後一輪將漏報。該窗失敗。321 另一窗及 322 兩窗過，四窗合計 52 份變體均拒絕。

- 321 映像 SHA-256 `4b5296917ffefdfd7066af85b8a402280f1235e902510d3c5fda481d4a30bef1`
- qd-direct-meter0 符合序列 `39302ae1f43d264f69a3cdda9db6f3567362beebcde780335c29b82e3b67a4e7`
- qd-direct-meter1 失敗序列 `10fcf319b0aec885e27bdf6e7c96dcf6482fd9b002e44fcaba2ebdf13dcb0934`

- 322 映像 SHA-256 `4b5296917ffefdfd7066af85b8a402280f1235e902510d3c5fda481d4a30bef1`
- qd-direct-meter0 符合序列 `bc287598244d722921572e26cc7f7a8ed3115ae90a3ca03bb6a6561bc5b71543`
- qd-direct-meter1 符合序列 `eea49314c803bdcf772e9f2e4c0505d264d96afb23acfef731c91b0a55c37f5f`

### P10 第 323–324 組　縮短掃描完成時的共用鎖區間

掃描所有者持有票券引用且 running 尚未清除時，先寫入結果列並計算剩餘量。發布剩餘量、清除 running 與決定釋放仍在鎖內。

323 方向 1 側 0 一次耗盡，四類請求 2、3、6、2，吻合掃描 5 頁與降級 8 頁差額。讀過的 1、5、9 號頁在取用前綴外失去駐留。方向 0 與主動回收對照過。324 另建單節點映像，背景 LFU、LRU 各一窗過。縮短鎖區間仍無法消除兄弟群組互相競爭的可能。

- 323 映像 SHA-256 `87cf33659be707bece6fc7ebae1cbc4e7eb9e41ec51315dba9e5d81ee04c5d13`
- qd-direct-meter0 符合序列 `62ad27ab1e480e1492d6185018c6ac6edc09bd6e9a4bd9fec6eae3ecdeff28b9`
- qd-direct-meter1 失敗序列 `7be562232951cda5215a325c9c936bbe4d43cbc38e7f318e36be80423006c85c`
- qd-proactive-retry1 符合序列 `1d6c137f93b5c8b08ccbe68695c57ce9e26e6fa2f059650a21179839c15b9ca7`

- 324 映像 SHA-256 `b28825d398cc89f2ec536493999086d9ef15d037a717f3967e89a925ac6b8b79`
- kswapd-bg-lfu-two-mirror 符合序列 `4f550a42c7da4edf9368b276ef4ee2cb1fe6268926a65815015565bf63db203b`
- kswapd-bg-lru-two-mirror 符合序列 `0e520ebeac1b3a7d929869ab4b2aa2aeb1ac60fb348a210efcb2b945a72559a7`

### P10 第 325–327 組　兄弟票券分鎖

控制操作依序取得主鎖和第二把鎖。兩張命令 87 票同時存活時，第二張提交者可獨立預留與完成，槽位在提交時固定。過期或退役撤銷提示。取鎖後先重驗槽位才讀取可變票券狀態。詳見 [PTE 選頁與重跑說明](pte-policy.md)。

325 初版兩個按票計數窗與一個熱度差集窗均過。326 限制耗盡計數只查實際嘗試的鎖槽，命令 93 讀回兩側末代分別為 1、0。兩個方向均過，兩窗未見額外取鎖取得或耗盡，共拒絕 28 個變體。另一個按票計數窗過。共用主鎖且無重試的對照失敗，側 0 有 7 個取用前綴外缺頁，掃描、降級差額 12、49。這個對照同時改變重試與探針，無法單獨歸因。327 單節點背景兩政策與小型九案回歸過。

- 325 映像 SHA-256 `6096d4eecbb3ac52b49be137f00d36ba5df82b54e280afc3d29189f96b79aa5c`
- qd-direct-delta1 符合序列 `6c0b9276f1afa52602d961df543236a8ca9ca05c4175c173f511261efc0cece6`
- qd-direct-meter0 符合序列 `a6b0c76b970a6e7fd0ce5ee65a8b3955078ad265c7cddc5f9b3e88283ac99dfe`
- qd-direct-meter1 符合序列 `bd04ec1e44e70e1ebdfc7e49dd9116cf4ab8e2697c5c4a4979d2214f2d15e3f4`

- 326 映像 SHA-256 `e8c6c4e91e60599d03395fc020400e710b9004d9bef1c9b37ee695031e99c406`
- qd-direct-lanes0 符合序列 `a579ce5a5d36e9f979ba76e6fce695e43be5896d291546bd9e3f83c66b969e34`
- qd-direct-lanes1 符合序列 `79e9ad58e9e9a7f933151efaad82c33d4b18e1c6faab5f95d6708ee3834d25c3`
- qd-direct-meter1 符合序列 `f6221c3fd7c48c6b67ea596466fd78b079be8df1a257a3584c649637116f689e`
- qd-direct-noextra0 失敗序列 `9c3062b12712a4c174430329dbaf93c4842f3fd74e1f7ae1ceab41e44fb27a90`

- 327 映像 SHA-256 `d61ecaddb77126f7e824a4747599149fab15891f4e83155aa74e8acb7e09920e`
- kswapd-bg-lfu-two-mirror 符合序列 `c84ae48f7d81b757fa1b806b821009b58ad1f23415865a04fd4fb991e7101dc0`
- kswapd-bg-lru-two-mirror 符合序列 `4100574f7ae6b2b5b868b468071f5919f55da86c114836ffe15582259aee2165`
- small 符合序列 `6758f45cc027f7625e87ed35702620bde1d809e5b81eb99e5ded3a116e68fcf9`

### P10 第 328–329 組　分鎖且不追加取鎖嘗試

命令 94 沿用分鎖、退役與查詢，daemon 明確選擇 --lock-tries 0。普通寫入者不啟用探針。328–329 移動熱區兩方向各兩窗均過。另測命令 87 既有四次重試介面一窗過。不可由此估算一般負載的失敗機率。

329 另由兩個隔離工作程序每輪讀取前各向自己的 clear_refs 寫 1，重新取樣同一批檔案位置的熱度變化。影響範圍是整個工作程序。兩窗末代當輪標記頁無缺失，取用的首輪非活躍匿名頁各 8、4 頁確實換出。兩組首輪 single 與兩個 epoch 窗各拒絕 14 份鎖槽與取樣變體、13 份差集變體。

- 328 映像 SHA-256 `76cf397dd8ef544a8947d67f772a50bdb1c6aa0c5cac8e461b1c431b8610dfc8`
- qd-direct-lanes1 符合序列 `de091ef658e6795f2af7ae6c33f062b61b4959247bf3c8139a7258d4082c7d60`
- qd-direct-single0 符合序列 `37f75c271a05df049197d4fb4e62ff7337a84f1f4d704d04c704e5152b74a015`
- qd-direct-single1 符合序列 `0652b99e557060016fcdc43c7c9d02e356da25e545c807b2160b55dada09ac92`

- 329 映像 SHA-256 `76cf397dd8ef544a8947d67f772a50bdb1c6aa0c5cac8e461b1c431b8610dfc8`
- qd-direct-epoch0 符合序列 `7c2f0e4f21e5e026f698ebbe81f72c2d3a0d5744991925ca3a8cb99d083b45e8`
- qd-direct-epoch1 符合序列 `8d982c11ff94701525e769a3874233370a2d88ab770671d12cc8739bc1233f49`
- qd-direct-single0 符合序列 `f7bccb5d6022cf24e7813e6d6e322d2ea8469a4d609f979452406b21ea35d2f2`
- qd-direct-single1 符合序列 `e77bc7f541b4e72d1fa496cb57dd24d59fd60dd34cd77f6ca17785c9df726e2d`

### P10 第 330–333 組　由 daemon 啟動取樣輪次

330 委派整個 guest 工作程序的 clear_refs 給 daemon。兩窗都失敗，側 1 末代非活躍檔案候選只見 2、126 頁標記，實際讀取應見 48、128 頁，分別失去當輪讀取頁 40、2 頁。此版 fs/proc/task_mmu.c 的模式 1 路徑不強制刷新 TLB。331 增加兩段映射刷新後兩窗過，省略刷新又失去 2 頁。觀察符合轉譯快取殘留的解釋，沒有逐頁追蹤 TLB。

332–333 改用工作程序授權的範圍操作。每側每代兩段各見 8192 個普通在場 PTE，初代 young 全零。三輪讀取各見匿名 256、檔案 352 或 208，與實際負載交替一致。兩方向四窗過。333 加驗同一檔案同址不同起始偏移時拒絕操作，恢復原區間才繼續。另驗整個工作程序清除再刷新一窗過。三個刷新窗與四個範圍窗合計拒絕 215 份變體。刷新粒度、部分失敗及同步限制見 [操作說明](pte-policy.md)。

- 330 映像 SHA-256 `76cf397dd8ef544a8947d67f772a50bdb1c6aa0c5cac8e461b1c431b8610dfc8`
- qd-direct-renew0 失敗序列 `62a08c30b7006ceff686c410417ea3d1928240e777762e70e09e0f90544622cb`
- qd-direct-renew1 失敗序列 `1c21690212737ce5285ad19e8f6c459cfc579566727700557c48fb0cc62e451b`

- 331 映像 SHA-256 `8503532f6749e6b431aaf1391a0da8430144f96aa72759f21c279f22be3afff1`
- qd-direct-flush0 符合序列 `f131dde2f539e5a724a5591fbc4825c81b1ab5489abe0805fe3813a59b75effd`
- qd-direct-flush1 符合序列 `393c301dd174bb2c886f1b7a2f464acd1976f61317af910a92ba6ddcd2f41f0c`
- qd-direct-renew0 失敗序列 `f3545a693af68e49ed7fb6599897978b7a3075dfcf6df733978a41bba22c8238`

- 332 映像 SHA-256 `64f09acf90759377c79c3f66a94641add99de648a0fccbf1bec8088c67e222e3`
- qd-direct-rearm0 符合序列 `f963966e2875da680ca8c4cc0f09c07bfff69fa6b82e738072aad8961a5b5cdc`
- qd-direct-rearm1 符合序列 `5ec7f346c71d56069d28c69b5c13e3a0842e41947ed9c468fde71f0700a93b78`

- 333 映像 SHA-256 `dfb93aa043cb14ce096d94862fd31a795ab8a4a8179d8afe30de978f896c87df`
- qd-direct-flush1 符合序列 `b9c2fb20b1f03a032b9b5066fd0c736522b05182c6d542352f24eb36264655fa`
- qd-direct-rearm0 符合序列 `6274340bd5ea7c53f2e2550996193c9a7b42bc69aa2c18ec9e35e3a275945963`
- qd-direct-rearm1 符合序列 `a8de9056e50d8252eefccd49ccd69d2e7a4ace456a4ff9e26fc60a0bb60d4aa4`

### 334–335 · 兩段讀回的駐留與缺頁

雙向各兩次，交換最後一輪熱區。每次高讀取側與低讀取側的匿名交換 PTE 分別為 230、107，壓力後仍全部計入 swapcached。匿名逐位元組讀回恢復兩側各 8192 個在場 PTE，pgfault 分別增加 230、107，pgmajfault、pswpin 與兩類 workingset_refault 皆無增量，檔案駐留逐頁不變。隨後讀回檔案，兩側各恢復至 8192 個駐留頁，pgfault、pgmajfault、workingset_refault_file 各增加 713、711，期間 pgscan_direct 不變。重播強制逐階段差值，這些關係只描述本負載。這次完整讀回是刻意施加的驗證，無法據此推論日常重用率或預測收益。

- 334 映像 SHA-256 `dfb93aa043cb14ce096d94862fd31a795ab8a4a8179d8afe30de978f896c87df`
- qd-direct-readback0 符合序列 `c555676a7d34da9a2f3d464ffcbbc7b436725a47a6ab08b0e7016831901b1907`
- qd-direct-readback1 符合序列 `ae9dde58dc2fa5b4d89ab97c7589748d627f96b3e7b877a721625c804a1e0eb5`

- 335 映像 SHA-256 `dfb93aa043cb14ce096d94862fd31a795ab8a4a8179d8afe30de978f896c87df`
- qd-direct-readback0 符合序列 `b246391632fc2b26e3bb91e6ed25651c0a2953d6a5a282b2e8441fb2b8ac8027`
- qd-direct-readback1 符合序列 `34c8f0f2b9660d29aec71669458c73b551659d5a026dd33c3c649f73873977d2`

### 336–337 · daemon 以兩輪存取紀錄選頁

第 336 組兩輪保護雙向測試，第 337 組相同程式交替跑兩輪與單輪。初版檢查器把選項與迴圈索引同名，造成七項舊測試失敗。更名後重播第 336 組，回歸測試全部通過。檢查器由前一輪的候選及原始取樣位元重建保護集合，獨立重算每一窗的提交遮罩。

單輪對照中，前一輪讀過的匿名頁每側有 24–40 頁被換出或降級，最後一輪較少讀檔的一側另失去 5 或 6 個前輪讀過的檔案頁。兩輪保護時這兩項皆為零。更早一輪的匿名頁仍有實際交換，保護會過期。完整讀回代價未下降，仍須分離特定頁的重用與刻意的完整讀回。

- 336 映像 SHA-256 `dfb93aa043cb14ce096d94862fd31a795ab8a4a8179d8afe30de978f896c87df`
- qd-direct-window0 符合序列 `20053511db79a9d72f21ac734f784e5482dcd728f4083a6e8a14808175d55d4c`
- qd-direct-window1 符合序列 `8c89e3fbb1c0822c3fc1048422bbebb668b6b60a9d9b5458b7be16b8eddb6e51`

- 337 映像 SHA-256 `dfb93aa043cb14ce096d94862fd31a795ab8a4a8179d8afe30de978f896c87df`
- qd-direct-readback0 符合序列 `e01f4edfbcd41a8fb0de168f74c35c866132588281a6b2bf470a8495cfabebca`
- qd-direct-readback1 符合序列 `abde3740b21cf6d8da9bd6e40088e3e89701197db5693399d7e48be7989c6fee`
- qd-direct-window0 符合序列 `10966950736b930bb3f7dec0d4ff87b2c6e5c745049b70a8830af99830b1e908`
- qd-direct-window1 符合序列 `9fd637232082eee7db7322552bf3d8d6239108720b45c8fffe5bfc3c5c70d35d`

### 338 · 重讀前輪頁的初版對照

單輪兩窗在重讀後的匿名全讀階段失敗。測試端錯把已重讀的檔案頁仍當作缺頁，且少量缺頁尚未反映於當下的 memory.stat。兩輪保護兩窗通過初版判據。以下狀態依初版重播，未記錄個別程序的缺頁數，不能用於修正後的比較。

- 338 映像 SHA-256 `dfb93aa043cb14ce096d94862fd31a795ab8a4a8179d8afe30de978f896c87df`
- qd-direct-return0 符合序列 `038e6ea0bd7a7a65fffae978fb97ff20d6c1289885decbf7655712e9a786a542`
- qd-direct-return1 符合序列 `eace305f8de8bd7c07c7aee2191752e913ac9ab2fd0f4223e706645f7083023c`
- qd-direct-revisit0 失敗序列 `3fe36a5bc0ceddf93d3853b5788b82b851aea24fa536564a961fc2ca96ad8318`
- qd-direct-revisit1 失敗序列 `5254d722d50069f5e482c0d103378021ab0ca411ea289d3b7153a4fec93ffd40`

### 339 · 已重讀頁延續至完整讀回

修正檔案駐留預期，並以 /proc/PID/stat 交叉核對每個工作程序。少量變更時 mem_cgroup_flush_stats 可跳過彙整，另有兩秒週期的延後工作。重讀完成時先固定暫停 2.5 秒再取樣，未保證延後工作必然及時執行，計數不符仍判失敗。

四窗通過。兩程序合計，兩個方向的單輪政策在重讀前輪時各有 10 次輕微缺頁，重大缺頁分別為 5、6 次。兩輪政策四項均為零。含後續完整逐位元組讀回時，各窗總計 337 次輕微和 1424 次重大缺頁。配對重播核對相同映像、測試程式、daemon、磁碟、同方向的候選順序、存取位元與各類實取量。這是固定回訪模式，未測一般工作負載的命中率或延遲。

- 339 映像 SHA-256 `dfb93aa043cb14ce096d94862fd31a795ab8a4a8179d8afe30de978f896c87df`
- qd-direct-return0 符合序列 `1595f0b2425a7dd6a2388eb973a1669b3be9392b2e66ddcc075b86720c099922`
- qd-direct-return1 符合序列 `294e8956867ed925fca65470552c8843ecc970cafc315dc5315ed24166089916`
- qd-direct-revisit0 符合序列 `c225ea37d86807767ac4fb63150abbeed659534fe8709149533d3b5590dd7655`
- qd-direct-revisit1 符合序列 `3b7b60e227ccabf3a61052267a6eb1c5c026cf62d9e6fcddb90c464b291ff09d`

### 340–341 · 同類跨窗補足

第 340 組兩窗皆過。第 98 號命令沿用單次取鎖，允許同類四窗不均分，核心在壓縮前驗每類 1536 頁。首票先把一個非活躍檔案名額移到活躍檔案，總量不變，收到 EINVAL 後原票正常提交。兩側最後一輪第一個匿名窗各剩 300 頁可選，改由其餘窗補足，上一輪重讀皆零缺頁。

第 341 組舊命令回歸過，四類集中讀取兩窗未滿足情境。活躍匿名候選首窗從區間尾端倒序列出，測試卻在低位址製造熱點，沒有造成預期的首窗短缺。保留原始失敗。

- 340 映像 SHA-256 `86ee0e35f7019b30b57865389558270ab3a4f78a6e4fa1bcbf09b7a2eca2bb1d`
- qd-direct-pool0 符合序列 `5e0b45279f5bc4ba8fb565769386c6ec6f3b66f320feed0d668acf0e66fb5c78`
- qd-direct-pool1 符合序列 `665bef57407c41779867b23303b08146a045d7a17afe0146dbdc79abb03af4e9`

- 341 映像 SHA-256 `e5ac1ee8307dee64787a4eefbbd98dc4b015055379a0f4592e40bbf04e14ac06`
- qd-direct-dense0 失敗序列 `fb9f8f657ebbe327b1b7edfb14b66a95c282db799fcb90140de748fe1fa14738`
- qd-direct-dense1 失敗序列 `ef6e2b4bca131b0b7bcad0452695bccebfa76a3dedd8bda138b70853654783a4`
- qd-direct-return1 符合序列 `fd8afd24371f88539a9aca2202f8c9ea1adcbfc3b18a740391bd390feb153748`

### 342 · 四類集中存取與跨窗選頁

調整活躍匿名頁讀取區為相對頁號 7936 至 8127。雙向各一窗通過。最後一輪第一窗實選數為非活躍匿名 300、活躍匿名 240、活躍檔案 248、較多讀檔側非活躍檔案 300。各類仍提交 1536 頁。每側清除 628 個匿名 young 位元，檔案為 718 或 394 個。前輪重讀四側均零缺頁。針對匿名與檔案的單元測試另驗足額、少一頁與匿名整窗不選，檢查器由候選逐位重算跨窗遮罩。測試期間工作程序在壓力窗暫停。

- 342 映像 SHA-256 `e5ac1ee8307dee64787a4eefbbd98dc4b015055379a0f4592e40bbf04e14ac06`
- qd-direct-dense0 符合序列 `058688bb131bfc4030c69d4e1cdfece159d165639b9210827495e46c3350bab3`
- qd-direct-dense1 符合序列 `31d1a22f15c1e03682fbbbd79badc84db7d40f26fba617f61844ccbc5a7dae01`

### 343–346 · 施壓期間持續讀取與配額拒絕

每個工作程序反覆讀取已受保護的 192 個匿名頁與 192 個檔案頁，每輪驗資料。僅計完整落入同側 896 頁配置起訖之間的輪次。這只證明使用者空間時段重疊，無法證明兩個 CPU 同時執行回收。第 343 組方向 1 通過，方向 0 的一側當輪讀過的檔案頁失去 15 頁，直接掃描多出 27 頁，未記到取鎖失敗。當時沒有拒絕紀錄，原因未定。

第 344 組起命令 98 的票在退役後可讀取第一個導致閒置票提前退出的拒絕原因，兩次讀取須相同。兩組 watch 雙向共四窗通過。第 345 組兩個 cap 案例起初均未通過完整覆蓋檢查，下列「符合」僅指另以負對照檢查器重播。兩側在第四輪全部要求檔案頁，要求 24、上限 23，拒絕碼 9，原生直接回收有進展，逐位元組讀回完整。第 346 組交錯重跑，cap1 符合，cap0 另有一次取鎖失敗，不能單獨歸因於配額，判失敗。三份單純拒絕紀錄各拒絕 18 個變造。負對照可出現實際換入，分開核對交換總量和 swapcache。

- 343 映像 SHA-256 `e5ac1ee8307dee64787a4eefbbd98dc4b015055379a0f4592e40bbf04e14ac06`
- qd-direct-during0 失敗序列 `e6af1b3ad9eab22da0ec586ae95e504c226c9cebe6a1982c9247d9d2707f1f9d`
- qd-direct-during1 符合序列 `5ebae3984efc54242d330a23fbdfa709707a13088caf23b56e50f6581f85a3f9`

- 344 映像 SHA-256 `9c6802dbb53ac253506afc8892e486730fa1b77040efc6699d7d38a9da29394d`
- qd-direct-watch0 符合序列 `61e65f35b96661024d40088b8bac2e1179bf8f6200bdc79bb9491f42515b663b`
- qd-direct-watch1 符合序列 `237c4972af18db850635717c89f1771a322e50e861957f3213741cba5ee1d916`

- 345 映像 SHA-256 `9c6802dbb53ac253506afc8892e486730fa1b77040efc6699d7d38a9da29394d`
- qd-direct-cap0 符合序列 `94875688ce34f72497f78b1185ae3d841d4c9300935e0c56ef663ea307f8aba5`
- qd-direct-cap1 符合序列 `957854660cfae649cd021e2e9017607e8f07149f774f9a86b2cffac24ea03f1d`

- 346 映像 SHA-256 `9c6802dbb53ac253506afc8892e486730fa1b77040efc6699d7d38a9da29394d`
- qd-direct-cap0 失敗序列 `cc5d692de30f6ddc3d97afa6c0a1dbe24efe279c32ac54b499152f87b0c4ea8d`
- qd-direct-cap1 符合序列 `0e20ffa6f6351e5acac9012f5f38d052fe902ab39e849f835b5021362937396a`
- qd-direct-watch0 符合序列 `7ce379a7983a5faeb3e1fff99425bba30a037dfe43f9a742dcb23c93a3ccfdf4`
- qd-direct-watch1 符合序列 `5bd0063ed8027feb0cdc34f99981d121186773fb273ae899b16b03138ed3d6f7`

### 347–349 · 同張票的兩個配額選項

第 347 組兩窗重播在匿名讀回失敗。低讀檔側有 58 次程序輕微缺頁，當下 cgroup 尚未更新，檔案全讀時才一併反映。第 348 組起僅在這個政策的匿名讀回後另等 2.5 秒，原先的計數條件不變。

第 348–349 組方向 1 兩窗通過。在至少兩頁的掃描中，兩側全檔案首選各用 41、32 次，受檔案上限限制後改用熱度配額各 24、31 次。兩份通過紀錄分別拒絕 74 個主檢查變造與 13 個檔案檢查變造。方向 0 兩窗失敗，分別有側 1、側 0 在同側施壓期間沒有完成整輪讀取。第 348 組單表回歸通過。雙 vCPU 排程無法保證每個讀者在指定期間內實際執行，尚不能認定雙向穩定。

- 347 映像 SHA-256 `ea76f9b0ef7f08bb9e5206ff6c87863480fde7aa836adb32c3e6a6f92150552a`
- qd-direct-choice0 失敗序列 `fd8850269dab570d207932032e9595fef3e82721935a5ab97cd9339734b3dfbf`
- qd-direct-choice1 失敗序列 `0e0bf3a4f8e15ac12e106b8f75ae7b6e6ee92edd0c8f94d5556098bf9e7c049d`

- 348 映像 SHA-256 `ea76f9b0ef7f08bb9e5206ff6c87863480fde7aa836adb32c3e6a6f92150552a`
- qd-direct-choice0 失敗序列 `dd21f351d48e308de1166a9e62c3417d48a5273ea1e54ce429f0613c2801318d`
- qd-direct-choice1 符合序列 `1faf1d43a41b82c095fb705d1959e009d05a622a0508de1a081bf07810bdca5c`
- qd-direct-watch0 符合序列 `4fc73de1062ae7eb5562a6b0c8ca3e82a52779d0edb92f9f9d84b826db2648b6`

- 349 映像 SHA-256 `ea76f9b0ef7f08bb9e5206ff6c87863480fde7aa836adb32c3e6a6f92150552a`
- qd-direct-choice0 失敗序列 `0f449bd341c41185d7327b748a580f7305ec0f308082aaf74b157fe6528953ef`
- qd-direct-choice1 符合序列 `39868bd1aa71c7e6e44b527ea6b9d37d39da8758204e23b6d2cfbd074c5c845a`

### 350–352 · 關閉錯誤請求，分開讀取與配置 CPU

第 350 組一般啟動雙 CPU 兩方向過。第 351 組起另建單節點四 vCPU 核心，保留鎖檢查。除了 NR_CPUS，設定差異還有 SPLIT_PTE_PTLOCKS、SPLIT_PMD_PTLOCKS。初次設定有一條既有 AppArmor Kconfig 字串警告，後續 bzImage 編譯未見警告。第 351 組雙表兩窗過，單表兩窗因 107 次匿名缺頁延後彙整而失敗。

第 352 組統一等待後四窗過。核對相同核心、daemon、工作程序、資料磁碟與同方向的候選、存取位元、選頁遮罩。兩方向完整讀回合計各為單表 337 次輕微及 1424 次重大缺頁、雙表 221 次輕微及 1405 次重大缺頁。兩種配置的實際掃描量不同，單次配對不能推論一般效能或延遲。重讀前輪均為零缺頁。

- 350 映像 SHA-256 `ea76f9b0ef7f08bb9e5206ff6c87863480fde7aa836adb32c3e6a6f92150552a`
- qd-direct-normal0 符合序列 `9a340793c6037b749ad96325fc9614e6bcf79e89ec511bb8dfc75f2eea4815f0`
- qd-direct-normal1 符合序列 `65e22bd3bb2e931359d806ca9d8db746503e6c12b912eef0dc2541c14b60d3a2`

- 351 映像 SHA-256 `3f7505a0ddfdab4939219c7b705db8566bc9f45419d355baab89b585d9d4f987`
- qd-direct-four0 符合序列 `439571fcd91993eba5ec6e4734d1ad8d918ba8372e6cdbe471f6ed9fa9c14cea`
- qd-direct-four1 符合序列 `eaada7a5bbb638465ac4345c7e01d6daf9489e6c35dfcada30fc4948bde16041`
- qd-direct-spread0 失敗序列 `8e2ec2b591156bca1680e71385e52928900355190d3fbbcf782227a6d0fc4eaf`
- qd-direct-spread1 失敗序列 `c6e09c328ab59c5e199aed072f416ed92fac8bdffad63f01f1ffa0f977a96d3c`

- 352 映像 SHA-256 `3f7505a0ddfdab4939219c7b705db8566bc9f45419d355baab89b585d9d4f987`
- qd-direct-four0 符合序列 `af93805fa6ce21e733ea4650fa7aa78ff1ca5a25e7c841bee396232aaae546d3`
- qd-direct-four1 符合序列 `46713bd8ee32f3c58758799b87af0c99c2620080831e1f2dcc5f3cb35286fd52`
- qd-direct-spread0 符合序列 `bc477ed5b17b5dcdc91295874f866135c64dd99751cbbfe1fb6c3a9e8e11b619`
- qd-direct-spread1 符合序列 `8f35bceed1e2e3cfbf41b991312529fd321e7207f5a6679e837d10f343370429`

### 353–354 · 同一 daemon 於壓力後重新出票

第 353 組雙向均未完成第五張票，區域查詢報 EXDEV，缺少逐頁失敗原因。第 354 組改為命令 98 建立候選時略過當下無映射的 folio，仍保留原掃描上限，解析索引時仍須驗工作程序的實際映射。兩方向都在第一次施壓後、完整讀回前完成第五輪，兩側各觀察到 192 個匿名頁與 192 個檔案頁被存取。由前輪端點逐頁排除缺頁，並按實際降級調整類別。四類選頁重新驗證後停止 daemon。這組沒有消費第五張票。

- 353 映像 SHA-256 `3f7505a0ddfdab4939219c7b705db8566bc9f45419d355baab89b585d9d4f987`
- qd-direct-renewal0 失敗序列 `dfcfe043fda76a9ba5cdef7a35e690da8f60b8b206ae3d68288eb21f774a9f42`
- qd-direct-renewal1 失敗序列 `e7e509c7d2d4171a0a27799f4069c296387a417abd885740546e0f5240c73fea`

- 354 映像 SHA-256 `3fee291a4d21ff16d3163a6e67ce6a0d14d622868c118d6dafefaa52f88c2f1c`
- qd-direct-renewal0 符合序列 `88a49d4b022dadc555b3c1db1a2fd629616d9d5d8083adc8feab98d996c68681`
- qd-direct-renewal1 符合序列 `733818aa92d03764ea894b1bbaa7e1622929631a3481ba3ca7cd0bd1d533e479`

### 355–357 · 依退役帳本調整第二輪配額

沿用第 354 組的四 CPU 客體。第四票期間兩側分別配置 896 頁並持續讀取。配置程序結束後兩側讀取暫停，保留原映射及 daemon。第五票就緒後核對前次終點與本次起點，各從當前用量下調 memory.max 512 頁。兩次施壓各自要求兩側操作時間重疊。第二次由外部寫入上限觸發，未測連續配置。

- 355 雙向都在前輪高熱側遇到檔案配額上限，請求 354 頁，允許 347 頁。該側先前讀取的 372 頁中有 231 頁失去駐留。不能將全程回收歸給 daemon。
- 356 若前票回收過檔案頁，取前票與當票標記數較大者決定比例。高熱側改用 25% 匿名比例及 75% 掃描量，後續請求 824 超過 512 上限。方向 0、1 分別失去 277、271 個前輪讀取頁。
- 357 的 `--pool-policy feedback` 在前票實際回收檔案頁後使用完整掃描預算。比率沿用 356，只保留上一票原始標記數，沒有逐代累積。兩方向皆通過。按前輪高、低熱側排序，第二輪新增交換 PTE 200、92，檔案回收 606、691，檔案降級 366、382，匿名降級 244、221。交換頁仍在 swapcache，未計入回收。前輪標記的 372、48 個非活躍檔案頁仍駐留。

檢查器重建每代遮罩與四條佇列，逐側核對兩輪轉移集合不重複、累積終點、回收計數及完整讀回。兩份通過序列各拒絕 89 個變造。第三代讀取集合已離開兩代保護範圍，重讀合計次要缺頁各 17，主要缺頁分別 43、42。未推論一般工作負載效能。

- 355 映像 SHA-256 `3fee291a4d21ff16d3163a6e67ce6a0d14d622868c118d6dafefaa52f88c2f1c`
- qd-direct-second0 失敗序列 `29e1b388f80d0e22c0d97ba70260a6c24ca85f4621fc27c30ba42974c5a40a31`
- qd-direct-second1 失敗序列 `462a8399766fbb84521f91b6bdf3029411cf25c64097f83cce696ef54bcbf342`

- 356 映像 SHA-256 `3fee291a4d21ff16d3163a6e67ce6a0d14d622868c118d6dafefaa52f88c2f1c`
- qd-direct-second0 失敗序列 `0cc27e80eb9427fa2c268e3f7af5b9ce3b0b913286191cb727bfcf4539beff89`
- qd-direct-second1 失敗序列 `a53f1bedba0eef7aba4137699044007a777981046fd232bb542c48ad79373021`

- 357 映像 SHA-256 `3fee291a4d21ff16d3163a6e67ce6a0d14d622868c118d6dafefaa52f88c2f1c`
- qd-direct-second0 符合序列 `1456076b67f0c932ea8491fdafa1db9ec5c914a3bcbd486f24fba311dec946be`
- qd-direct-second1 符合序列 `038f65b5082e7c6cf713d43ee4ac62c65776e6583d96694fa3381bfa69cebe42`

### 358–359 · 多留一代存取紀錄的代價

依 [操作說明](pte-policy.md) 在使用者空間增加 feedback-history，僅於前票已回收檔案頁時額外保留上上代的觀察。每組四次開機，兩方向分別跑 feedback 與 feedback-history。每次都通過兩輪端點與逐頁核對。

358 方向 0 首輪高熱側檔案回收分別 756、694 頁，配對檢查器拒絕整組。359 重新跑完四窗，核心、工作程序、daemon、資料各自相同。逐方向比對候選、取樣、前四票選擇與兩輪交換及回收差額，全部相符。第五票遮罩有變。第三代重讀的次要與主要缺頁，方向 0 從 17、43 降至 0、0，方向 1 從 17、42 降至 0、0。兩側完整讀回合計仍各為 530 次次要與 2764 次主要缺頁。這個策略改變缺頁發生在哪些頁面，沒有降低這次完整讀回的總量。未量測延遲、吞吐或整機效能。

- 358 映像 SHA-256 `3fee291a4d21ff16d3163a6e67ce6a0d14d622868c118d6dafefaa52f88c2f1c`
- qd-direct-extend0 符合序列 `7d633507ea38bd00352ed44a3a0213348c7b5eeede775e955d7234aa8d5385d4`
- qd-direct-extend1 符合序列 `fabf987c41ddeb2722be2c6ae8c8f8a82a2b0071dfcbe1b40993daa9d11566c1`
- qd-direct-second0 符合序列 `a6282053102044f80c01990e5ae340b739789b6ba23863f0d3f2c2ef3132a93c`
- qd-direct-second1 符合序列 `88b010d53054b2536b3617a84680f12a95ae9fc58680741a8adc13f7f02b5e71`

- 359 映像 SHA-256 `3fee291a4d21ff16d3163a6e67ce6a0d14d622868c118d6dafefaa52f88c2f1c`
- qd-direct-extend0 符合序列 `0fad55b501b1dfc8ad5476cca84cda80a7ca96259be2394ed7f2e390e69e28f2`
- qd-direct-extend1 符合序列 `918c8c06fc27c80971be4fd24bb042d687ff35f2f1597945001d0f876a828884`
- qd-direct-second0 符合序列 `f6f96e6f9f766b8d39a93562c45a66d9df18b0903d34c9e3ad8b939dcc0b5b74`
- qd-direct-second1 符合序列 `c6a98a70d61507bd481c7a5fc54825ae2f4a7f3e69e9c57e36669873b4334f13`

### 360–361 · 第三代保護超過候選餘量

第五票兩側各看到 448 個存取過的匿名 PTE。每側非活躍匿名候選中，三代合計排除 548 個位置，2048 個位置剩 1500 個。daemon 從只有最早一代標記的候選尾端補 36 個，最近兩代仍排除。這是提交選擇，不能算成已經換出 36 頁。

360 方向 0 失敗。側 1 第二輪取用 692 個檔案頁，691 個被回收，依佇列與駐留差集，保留位置是從零起算第 140 項、映射內偏移 908。五代候選皆含該頁，取樣均未見 accessed。referenced=1 合併 KEEP 與 ACTIVATE，包含反向映射鎖競爭等情形，無法從此欄認定程序讀過該頁。方向 1 通過。

361 以相同條件反向安排兩次開機，雙向通過。兩側每次都補 36 個非活躍匿名位置，另外三類均未補選。第三代重讀沒有缺頁。這兩次成功未排除 360 的間歇性保留。

- 360 映像 SHA-256 `3fee291a4d21ff16d3163a6e67ce6a0d14d622868c118d6dafefaa52f88c2f1c`
- qd-direct-tight0 失敗序列 `bd642e71189b154f3391667b3fbb55706352d411ace10685b937929e6a98c2ac`
- qd-direct-tight1 符合序列 `ae7bb62840723cd032a355a55ae146d58379bca0707ea3297af66f6d3a3b6974`

- 361 映像 SHA-256 `3fee291a4d21ff16d3163a6e67ce6a0d14d622868c118d6dafefaa52f88c2f1c`
- qd-direct-tight0 符合序列 `706705479da96d9e8622489935482ead21d1e2742e746a9d68856b006847dfbf`
- qd-direct-tight1 符合序列 `bc87ed9ed718eddf98c98b4f441f7325a6dae7874c22969b7fd9f0d689878f53`

### 362–363 · 提交與消費之間的新讀取

362 兩方向都未看到預期正值。僅指定側在提交後讀一次，兩側沿用 MADV_RANDOM。mm/rmap.c 的 invalid_folio_referenced_vma 會略過 vma_has_recency 為假的映射，include/linux/mm_inline.h 將 VM_RAND_READ 歸在這類。保留這兩個失敗窗。

363 兩側都在第五票提交後讀取相對偏移 1024，且都確認位於實際消費前綴。兩方向各自通過，MADV_NORMAL 側取用 607 頁、回收 606 頁，唯一保留頁正是 1024，正值計數為 1。MADV_RANDOM 側取用並回收 691 頁，正值計數為零。兩側 locked、indeterminate 都是零。兩側的先前熱度和配額不同，不能用回收總數比較兩種提示的效能。此結果無法倒推 360 的保留原因。

- 362 映像 SHA-256 `2c3a90eeed55e703330f03a95eff6f6161fe6b816a225cc13f2d61de3fa23172`
- qd-direct-ref0 失敗序列 `c714bbe41129b93a85164328344aaace41b756d9b583200e6839b1459465dd46`
- qd-direct-ref1 失敗序列 `169d23cd6251baf73022fb6c0fa52ef6d5e9ed3040863d157cb557bdff0f8b77`

- 363 映像 SHA-256 `2c3a90eeed55e703330f03a95eff6f6161fe6b816a225cc13f2d61de3fa23172`
- qd-direct-ref0 符合序列 `6369f10a5143774b2a01d8daa4e7f124a17c2dcb9ad3c779c58ce81ce778896e`
- qd-direct-ref1 符合序列 `5ea00861d677ef12148de8f70a12c97698f98dd651a4539ba5e6c73c30b51149`

### 364 · 使用者空間決定首次引用後的升級

四次開機的核心、工作程序、daemon 和資料相同。兩方向分別比對提案順序、存取位元、選擇遮罩、取用及回收列、逐頁交換與駐留變化和讀回成本。對照與升級案例皆保留指定頁，兩次取樣頁框相同。對照組起訖均非活躍，啟用升級後轉為活躍。兩方向完整讀回皆為 529 次次要、2764 次主要缺頁。此處僅有端點和淨帳，正值計數包含原生可升級的頁面，尚無分支改判次數。

- 364 映像 SHA-256 `dff2d638ee944c448a8e161515097be2a2b6e39794b27416a224981475ce9bae`
- qd-direct-rise0 符合序列 `debf987f1c3c1c5e8543d866722048a69f7650f07278b3ac0edc4abfe078ebcc`
- qd-direct-rise1 符合序列 `d9dc9e3a9f6ea736ffbc73872c863f816498953e530c533da900d13708ace203`
- qd-direct-stay0 符合序列 `4aa59b3408fec7c597495e59e3b4c165b9cf02150bbb0aa8b6af1df5a7e0401b`
- qd-direct-stay1 符合序列 `35adae099ae8b53f27e4c5ba37e7162f8f2df8c8de4dabd093bfaf2e01af38af`

### 365–366 · 核心改判次數

365 三窗符合。native1 第五票指定側有一次正值與一次無法判定，保留兩個頁面，未通過單頁控制。兩個偏移為 1024 與 1440，合計計數無法直接把原因分配到個別頁面。

366 由觀察程序在各目標工作程序啟動後設 MADV_DONTFORK。兩次施壓的子程序在進入屏障前，均核對兩段映射起點的 mincore 回 ENOMEM。四窗配對通過。兩方向第五票的 MADV_NORMAL 側原會保持非活躍的頁數均為 1。維持原判時改判 0，daemon 指定升級時改判 1，與同頁活躍旗標及 cgroup 淨帳一致。另一側兩欄皆為 0。兩個對照窗各拒絕 104 個變造，兩個升級窗各拒絕 106 個。未證明映射繼承是 365 失敗的原因。

- 365 映像 SHA-256 `8a4f8a4bbdd5444c3ece96e9075e2a3e2f78fd341ef0b5b0a86b68417261a0dc`
- qd-direct-native0 符合序列 `db78bf22bb44ca914e2ea9a48135390570bc4fa65ee05d6ef911641f61a6e090`
- qd-direct-native1 失敗序列 `b521a8d95d66819da1cafb39bdc3f78af9482bf7504a31df2d824abb071b6b51`
- qd-direct-override0 符合序列 `a88f0534d13b31fe4c8d471bca5b79e24c06c737616628c70e47e7e0db9fcc9e`
- qd-direct-override1 符合序列 `8bdf7519f0532614a5397c7ddb1b5466775f79b317b5eeb1dc968d37832690b6`

- 366 映像 SHA-256 `8a4f8a4bbdd5444c3ece96e9075e2a3e2f78fd341ef0b5b0a86b68417261a0dc`
- qd-direct-native0 符合序列 `20b5904a6938c28b1321187a3dc0b8caa4087a270815890e095a1e00ccbbb203`
- qd-direct-native1 符合序列 `5b2b7a313c389da148e7fad2b271698cbba781a77366963df29b0f837765e6d7`
- qd-direct-override0 符合序列 `f827d664da0bedbdf9ff833967b48625e70173215b312882dcf5d6d3dd7a05c2`
- qd-direct-override1 符合序列 `63a7620f48ee707bb1af6bb0f003eeceb175470520a86ad4d21dc32dba89a2e4`

### 367–368 · 跨節點的兩個直接回收 daemon

367 兩方向兩輪壓力都通過。三個端點各自核對兩群組與兩節點的四類頁數。指定側第五票各有一次實際升級，對側無改判。七項額外檢查包含錯節點空候選、同群組、非同層、兩種順序混用非池化直接票、混用主動回收及第三張票。兩份紀錄各拒絕 114 個變造。

368 同核心回歸三窗通過，涵蓋單節點雙群組直接回收、同群組雙節點主動回收及拒絕不相容同伴票。未測跨節點第一張票退役後另一張票獨立消費。

- 367 映像 SHA-256 `8880f6d7fbebc869a20c03bbc8e4c99e31efd4b9d31d6ddf5e7c5efa3a136e63`
- qd-direct-nodes0 符合序列 `9c6a1517aa50d73aec168d814acfcdfc28a1a89bcb4d40369c2d803e2d1247df`
- qd-direct-nodes1 符合序列 `1038c4f93749471a225307d3153de3581c4c32c31f86b55ba3ebb8e31f081ed1`

- 368 映像 SHA-256 `8880f6d7fbebc869a20c03bbc8e4c99e31efd4b9d31d6ddf5e7c5efa3a136e63`
- qd-direct-override1 符合序列 `0eec416e06377fefe3f9f097127dfbb29af291a727181ebe665284cf47a19b15`
- qd-peer-guard 符合序列 `ffbdd81edc5a4330ced33642e9c24934fbde339e1aa23dbbda813c6b4f10aa17`
- qd-proactive-pair0 符合序列 `e79c439e85220eb403ba4078bbb9518cf61f91af133a6bd39ce5ebf1f6c51680`

### 369–370 · 同伴票跨越第一個 daemon 退出

369 兩個方向均因客體報表還要求第二輪寫入重疊而中止，未取得完整帳本。370 只在交接案例的第二輪改查先後順序，其餘維持重疊檢查。兩方向均通過。第五票第一側起始序號 241、槽 0，另一側 257、槽 1。確認第一個 daemon 正常退出、觀察中間狀態後，再放行留存側。該側實際消費原第五票，檔案升級改判 1 頁。兩段的非施壓群組均維持原帳。未測中途插入新票。

- 369 映像 SHA-256 `8880f6d7fbebc869a20c03bbc8e4c99e31efd4b9d31d6ddf5e7c5efa3a136e63`
- qd-direct-survive0 失敗序列 `3ea4de19c7613cfad2f0fb7e792df042c8af65c7758bbe07461725f2b9ce98cf`
- qd-direct-survive1 失敗序列 `06ea6d9158cbfd26d9508a4bcd6456675d833e5a097de171df5675e2f966243b`

- 370 映像 SHA-256 `8880f6d7fbebc869a20c03bbc8e4c99e31efd4b9d31d6ddf5e7c5efa3a136e63`
- qd-direct-survive0 符合序列 `659c2ab51a15e551b6bc5294d228c73516cfee40fb28897d1996e8c8567634b4`
- qd-direct-survive1 符合序列 `5d5744e8fd2b5618751bbbeb1590562660578caeb2fbbd68a04a3198607363d9`

### 371 · 第一側重新綁定，另一側消費原票

qd-direct-rebind0、qd-direct-rebind1 雙向通過。延續 370 的中間快照。第一側 daemon 正常退出後，客體控制程序重新綁定該群組與節點。使用原第五票首窗序號 241 搭配新票其他欄位被 ESTALE 拒絕，更正為 273 後成功使用已釋出的槽 0。原同伴票首窗序號 257，槽 1。新票在同伴寫入開始前提交、在其結束後退役。四類各保留 1536 個候選，實取、隔離、回收、丟棄、回退及尾端呼叫均為零。兩份紀錄各拒絕 126 個變造。這裡用手動提交的閒置票，尚未驗證完整 daemon 重啟。

- 371 映像 SHA-256 `8880f6d7fbebc869a20c03bbc8e4c99e31efd4b9d31d6ddf5e7c5efa3a136e63`
- qd-direct-rebind0 符合序列 `170e43cb5959d50e80a3c2e94bc666f4406d9cf7ba470163c25949aa56bbdf65`
- qd-direct-rebind1 符合序列 `023a79c371cd43d5b5539cfe013ba496e604369b66c14546a86ea23cebe49c59`

### 372–373 · 同伴仍持票時重啟策略程序

372 的輔助函式與既有測試同名，編譯中止，沒有客體結果。更名後 373 的 qd-direct-restart0、1 均通過。控制程序保留原區域描述符。舊程序正常退出後，新 PID 重新綁定同一群組與節點，從第一代重建候選，槽 0 首窗序號 273。兩次都觀察到匿名頁 8042、檔案頁 6790，兩類 young 均為零。另一側以原票完成第二次寫入後，新程序正常退出，四類各剩 1536 頁，無消費。兩份紀錄各拒絕 124 個變造。此處只涵蓋有序退出及重建，沒有繼承歷史或驗證新票的回收。

- 373 映像 SHA-256 `8880f6d7fbebc869a20c03bbc8e4c99e31efd4b9d31d6ddf5e7c5efa3a136e63`
- qd-direct-restart0 符合序列 `06f98af3f221daca072fc4690038a739a4b060370604d4ec8ec23e676a66c2e7`
- qd-direct-restart1 符合序列 `05c67b4c36f938b1a942e792997ba61555a1ae4526983efc6ee6127ee86d80b2`

### 374–376 · 重啟後單側施壓

在同伴完成第二次寫入之後，單獨調低重啟側 memory.max。374 雙向降低 256 頁，新票在 priority 5 要求檔案 84 頁超過上限 83，以 CAP_FILE 退役。兩次皆有原生回收混入，steal_anon 增加 124，無法把全窗結果歸給新程序。保留失敗。375 改降 48 頁，初判驗證器的 touch、final 被同名區域變數覆寫。修正後兩份原始序列重播通過，各拒絕 133 個變造。376 雙向重新開機通過。

375、376 的新票各換出 9 頁、移除檔案 76 頁、降級檔案 63 頁及匿名 49 頁。四條佇列前綴、頁位圖、群組與全機計數一致，同伴狀態不變。重啟側最近讀過的 48 個檔案頁全部消失，重讀第三代出現 76 個檔案主要缺頁，同伴為零。這是沒有保留歷史的代價。小壓力通過仍留下 374 的配額問題。

- 374 映像 SHA-256 `8880f6d7fbebc869a20c03bbc8e4c99e31efd4b9d31d6ddf5e7c5efa3a136e63`
- qd-direct-resume0 失敗序列 `951f6c75cbc9c9857484013f002541def4d9e66d2671b2d300692d27dc6fc922`
- qd-direct-resume1 失敗序列 `73e6dcef6bbe0fc216407d25d65443c6d37a9090c83d61605d89b217eed9b153`

- 375 映像 SHA-256 `8880f6d7fbebc869a20c03bbc8e4c99e31efd4b9d31d6ddf5e7c5efa3a136e63`
- qd-direct-resume0 初判驗證器區域變數同名而拒收，修正後重播符合，序列 `6cef1072053cb044353a3c672d7839bb80763289b629ea0f1311699fec857db2`
- qd-direct-resume1 初判驗證器區域變數同名而拒收，修正後重播符合，序列 `617b427adc007f2e95b17a754a381a9ca69d77c207ff5f96d24ab38bb81c2a1b`

- 376 映像 SHA-256 `8880f6d7fbebc869a20c03bbc8e4c99e31efd4b9d31d6ddf5e7c5efa3a136e63`
- qd-direct-resume0 符合序列 `a909b480ce6f8d858eb2124b3a856918be57c82facb2435d5d975d84f54d4dcf`
- qd-direct-resume1 符合序列 `d9538884cf86c58a10f4cef5f41a0bb09042048426249652c7bcf019c8bac414`

### 377 · 重啟首票縮量

qd-direct-initial0、1 恢復 374 的 256 頁壓力。新程序選用 --pool-policy feedback-start，沿用 feedback-history，僅在第一票且未觀察到標記的非活躍檔案候選時，將備選分配的掃描量改為 75%。檔案優先表及核心上限維持原樣。兩方向皆通過，首票各換出 67 頁、移除檔案 507 頁、降級檔案 352 頁及匿名 212 頁。兩份紀錄各拒絕 133 個變造。最近讀過的檔案 48 頁全失，重讀第三代各出現檔案主要缺頁 119、匿名次要缺頁 2。縮量在本例避免配額拒絕，超過目標的回收及重啟後歷史遺失仍待處理。

- 377 映像 SHA-256 `8880f6d7fbebc869a20c03bbc8e4c99e31efd4b9d31d6ddf5e7c5efa3a136e63`
- qd-direct-initial0 符合序列 `1d1e2289f825240814a113d1420a09ee387e3f09bba9bbd9ce45f399df055e39`
- qd-direct-initial1 符合序列 `de5786ef56b969776e273895fcb77b388153b350b6ce84d27499df9d85c8c49d`

### 378 · 交接最近三輪的取樣

qd-direct-inherit0、1 與 377 相同的 256 頁壓力和 75% 首票備選量。舊程序正常退出時透過專用管線交接三輪取樣位置，新程序重建四條候選佇列。驗證器從舊日誌獨立重建位置聯集與新票遮罩，匿名非活躍類從尾端補 36 頁。兩個方向通過，各拒絕 135 個變造。另以 C11 ASan/UBSan 測試滑動三輪、短資料、錯版本、多餘資料、寫端未關、錯節點、錯群組及正確傳遞。

重啟側的換出、檔案移除、兩類降級仍為 67、507、352、212。最近讀取的檔案頁損失由 48 降至 0。第三代重讀由 119 次檔案主要缺頁、2 次匿名次要缺頁降至零。完整讀回重啟側兩類累計仍是 1909、217，缺頁移至後段。此處只比較這兩組的頁面身分與缺頁分布。限制見 [PTE 策略](pte-policy.md)。

- 378 映像 SHA-256 `8880f6d7fbebc869a20c03bbc8e4c99e31efd4b9d31d6ddf5e7c5efa3a136e63`
- qd-direct-inherit0 符合序列 `ce8b906586069dae553748376eca6ab1bcb37427de7ab05d66eabeb1955dc230`
- qd-direct-inherit1 符合序列 `21070de3e0bafb8fac585c815c9defd2a56c5390991e21c6f07f16cf353439d9`

### 379 · 首票備選量與超額回收

378 在最後一列前累計移除 254 個檔案頁，距 256 頁目標尚差 2，下一列另移除 253 頁。379 的 qd-direct-tune0、1 透過 feedback-start 新選項 `--start-percent 80` 增加首票備選量，未指定時仍用 75。兩個方向均通過，各拒絕 135 個變造。兩側替換程序各換出 35 頁、移除檔案 269 頁、降級檔案 188 頁及匿名 122 頁。第三代重讀缺頁維持零。重啟側完整讀回的匿名次要缺頁從 217 降至 185，檔案主要缺頁從 1909 降至 1671。

用 `python3 compare_restarts.py 0 INITIAL_DIR INHERIT_DIR TUNE_DIR` 重播 377、378、379 的同方向客體目錄，再換方向 1。六次均通過單次驗證。每個方向的映像、施壓前狀態與位圖、首票提案順序、初始用量及上限均相符。378 與 379 的選頁遮罩一致，結束時低於上限的差額由 251 降至 13 頁。這是以 378 選擇參數的固定壓力對照，尚無其他目標的泛化證據。

- 379 映像 SHA-256 `8880f6d7fbebc869a20c03bbc8e4c99e31efd4b9d31d6ddf5e7c5efa3a136e63`
- qd-direct-tune0 符合序列 `c67999c3c437954b67b6c664f87507f4e3711e000832f61599dacd762f799538`
- qd-direct-tune1 符合序列 `77b1d21d5c7d8b2868da062de29cc1f365592e9361c3946b87db43552e155e2b`

### 380 · 由獨立的 378 紀錄校準首票

`python3 plan_restart.py 0 INHERIT_DIR 192 256 384` 先驗證校準客體，再以固定觀測預算、上限與每類 1536 個候選模擬 50 到 100 的整數百分比。遇拒絕即停止該選項，以超額、匿名掃描、列數、百分比依序最小化。兩方向預測相同，數字於啟動前固定。以下每列一個新客體。校準模型假設檔案選取皆能移除，未使用當次客體結果決定當次策略。

| 方向及目標頁數 | 方案 | 預測超額 | 實際換出、移除 | 實際超額 | 第三代重讀 |
|---|---|---|---|---|---|
| 0、192 | 56% | 3 | 24、195 | 3 | 通過 |
| 0、192 | 固定 80% | — | 35、269 | 77 | 通過 |
| 0、256 | 76% | 0 | 33、256 | 0 | 通過 |
| 1、384 | 56% | 1 | 50、388 | 4 | 通過 |
| 1、384 | 固定 80% | — | 72、540 | 156 | **失敗**，檔案 2049 一次主要缺頁 |

三份校準策略紀錄各拒絕 135 個變造。384 頁校準案例最後一列原生檔案預算從校準時 216 變成 222。比較用 `check_restart_plan.py 1 high INHERIT_DIR PLANNED_DIR FIXED_DIR` 及 0 low。每對的映像、初始狀態與候選、遮罩及壓力一致。先完成讀回與結束記錄檢查，再單獨回報第三代缺頁。固定高壓對照雖可診斷，仍未通過。位置 2049 在第三代讀過，卻沒有進入當代檔案提案，因此舊票的取樣無法涵蓋。下一步測試在使用者空間區分沒有觀察到與已觀察但未讀取的候選。

- 380 映像 SHA-256 `8880f6d7fbebc869a20c03bbc8e4c99e31efd4b9d31d6ddf5e7c5efa3a136e63`
- qd-direct-fithigh1 符合序列 `073ff87ecc2554b91d348b1b199f4c357579571f4dd94bf391a80d3d57c223a7`
- qd-direct-fitlow0 符合序列 `a47720610da44ebd16e30d277e9970f6453d9614972e06bd0fdac0fee95e90ee`
- qd-direct-fitmid0 符合序列 `ed508517b099f7d557c6ba9009af47c5fcff0d047dacb86c84d250532817e980`
- qd-direct-fixedhigh1 失敗序列 `86775698512986e37c90fc9e5e1b64fb31c0055d906c5d77d24d12d8a3588d95`
- qd-direct-fixedlow0 符合序列 `705f68abdf3c7c0bb976983b8966a4fbd261c874aa764739faee2ad8e06e29ea`

### 381 · 反向校準與共用客體設定

反轉 380 的五個案例。192、256、384 頁目標超額仍為 3、0、4 頁。固定 80% 低壓通過，超額 77 頁。高壓超額 156 頁且第三代讀回檔案 2056 與 2064 出現主要缺頁，保留失敗。兩組固定高壓結果作為後續覆蓋率對照。

將主機啟動與驗證的允許清單移到 batch_suites.py，逐一比對原 382 個名稱、磁碟、CPU、節點設定和 168 個併發案例的分派，確認一致。客體依主機放入的案例標記選擇 mix、quota 和 qd 案例。117 項測試通過，包含鏡像、錯誤名稱及配置核對，另有 Bash 與 sh 語法檢查。此次新開機僅涵蓋上述五個案例。

- 381 映像 SHA-256 `8880f6d7fbebc869a20c03bbc8e4c99e31efd4b9d31d6ddf5e7c5efa3a136e63`
- qd-direct-fithigh0 符合序列 `5ef60bf0b3043849672d3916d46784f7e83ade2b2abf4bb02edad8ea3e76e180`
- qd-direct-fitlow1 符合序列 `b0596661957169937d64db8790eebefa05c682ee440085d00f571aa84a3e4df6`
- qd-direct-fitmid1 符合序列 `318a19a529eaac15439c74503efd90bac5cea56ed2da4a8674a22f70c40999cd`
- qd-direct-fixedhigh0 失敗序列 `7fad53a4c58183422196943f972fe6520b0ed91ae424f6b135d71cf1c7a7dcf4`
- qd-direct-fixedlow1 符合序列 `7d86f3c62aa6e441050ce42a479ba82ca384c71291197a330cb5a0e86b2b5e16`

### 382–384 · 由擁有者另行授權檔案全區取樣

使用相同核心、384 頁目標、80% 備選量。382 的兩個 filemap 案例將 1024 位元組位圖寫成一行十六進位，超過客體 1024 位元組的行緩衝，觀察器在第二代等候逾時。修為每段 256 位元組並驗起始索引、內容與總數。383 兩個方向通過，各拒絕 138 個變造。兩個方向均核對未授權、缺少前置授權、錯誤擁有者及替換映射位置的拒絕行為。實作與限制見 [PTE 策略](pte-policy.md)。

382 的 mapctl0、1 只交接提案內取樣，兩次第三代讀回都失敗。方向 0 與 383 起始用量相差一頁，拒絕配對，384 重跑對照。用 check_file_epoch.py 比較 384 的 mapctl0、382 的 mapctl1 與 383 對應的 filemap。每對的映像、原狀態及頁位圖、候選順序、起始用量與上限一致。重啟後一律換出 72、移除檔案 540、降級檔案 352 及匿名 212 頁。方向 0 的檔案 2056、2064 和方向 1 的 2049 在完整取樣後均保留，第三代讀回主要缺頁分別從 2、1 降為 0。完整讀回仍有 222 次匿名次要和 1942 次檔案主要缺頁，仍超額 156 頁。此結果僅限有序重啟及這兩個工作集。

- 382 映像 SHA-256 `2b317611e620b75f72d16aa45911a0cbbac9478c4fa7a78849918f62914b9a23`
- qd-direct-filemap0 失敗序列 `70777c7183f5b6b71f52468743d4d94ddadeb9b717ff288c84a0d53873e8f8a6`
- qd-direct-filemap1 失敗序列 `1592cab731359b091d3cf31ff86a5499085e8b6a3f962e49e2cfdc5e27a88ebe`
- qd-direct-mapctl0 失敗序列 `bb0746fa09edef92f18f665a9c536302c81174d50b25ee2603d4b13449f7a339`
- qd-direct-mapctl1 失敗序列 `15bea336c119357bfd35f202f83d3796b1792159751324971ae180e0c7996a8e`

- 383 映像 SHA-256 `2b317611e620b75f72d16aa45911a0cbbac9478c4fa7a78849918f62914b9a23`
- qd-direct-filemap0 符合序列 `aa19ec6d848c36659558dec042c7d9a7631da802016b5b745c688faddfba08c1`
- qd-direct-filemap1 符合序列 `9288c7341b8d91bac4bde4032f1eb75a4900dc9e84617a31b61fee26b01d1c37`

- 384 映像 SHA-256 `2b317611e620b75f72d16aa45911a0cbbac9478c4fa7a78849918f62914b9a23`
- qd-direct-mapctl0 失敗序列 `d7f934f5c30090a87071e62c6780b258d82abb7308d5a0cff41c71b669b00112`

### 385–388 · 主動回收獨立取鎖

385 的背景 LFU、LRU 鏡像回歸符合各自門檻，仍有原生掃描。主動併發方向 0 通過，方向 1 的一側實際換出 180、移除檔案 531，票內僅 176、523。386 加入寫入者取鎖探針，方向 0 記錄跳過 16、31、52、57 頁的四類要求，另見票外換出 12、移除檔案 15 與降級 109。方向 1 無跳過。容許重試的兩方向都通過，方向 1 有一次重試成功。兩組失敗來自不同開機，無法從 386 確認 385 的原因。

387 將 scoped proactive 納入雙槽路由，提交和撤銷沿用原本鎖序，掃描及尾端依 lruvec 選鎖，取鎖後再核對當前票。主動回收的路由提示不開啟額外 daemon 重試。--lane-scope 搭配命令 103 核對提交前 EAGAIN、提交後與退役後槽位相同。兩個方向的寫入及核心叢集均有重疊、兩槽不同，未請求重試且無跳過，各拒絕 16 個變造。無探針雙向亦過。388 的 rolling、rebind、direct-lanes 各兩個方向通過。仍需驗證換代後兩側同時回收。

- 385 映像 SHA-256 `2b317611e620b75f72d16aa45911a0cbbac9478c4fa7a78849918f62914b9a23`
- kswapd-bg-lfu-two-mirror 符合序列 `9d25cfb8272ef1b723b2dce37ca1c4619a1c12e27a41259802ea8311bae0da77`
- kswapd-bg-lru-two-mirror 符合序列 `848612a668e02e43dab73888f1f21ef22562c3b14ca7229a13b704393c04737c`
- qd-proactive-concurrent0 符合序列 `37bc1a03a6d53c6d209d40dc3e309e6ebee2db6457ec04d99b4ed5da5dcd6026`
- qd-proactive-concurrent1 失敗序列 `2f935a980ffc5ef2034c82c00acc22a3c7908e60e01c4e122d0a98b16568aeb8`

- 386 映像 SHA-256 `2b317611e620b75f72d16aa45911a0cbbac9478c4fa7a78849918f62914b9a23`
- qd-proactive-lock0 失敗序列 `56297aa9b0d5847646523b6f03550ba7a32f57fd55407fad3587de8e56cdc788`
- qd-proactive-lock1 符合序列 `50224c7304af566d3884db51bd54e880539521d47809aa7679582e6a3d1ffdd6`
- qd-proactive-retry0 符合序列 `4beb852b37bba9b3930ae06af9f0f1baabd6ee671818ec64b7d3af46a17ddd5d`
- qd-proactive-retry1 符合序列 `0ce660935ba101f9b2cbfcd46920e81f0abf4053fa8311f2915013413fb3c0e7`

- 387 映像 SHA-256 `2ef0f0c1693cda53776d080010b91ae364c86ac28e54ddb887e35e264fe9110b`
- qd-proactive-concurrent0 符合序列 `56570cc0d06166d07e177d823252a2fcf81e2bb23630578499ffef4e95978944`
- qd-proactive-concurrent1 符合序列 `6ddc343168ecbe91c0e42243d7865adce6da3741e33b9d921be78cb72245834b`
- qd-proactive-lane0 符合序列 `a53f2688f8f0fcd2e6ee8d7e7114bc8583f140da8798cada65f39aaaa53e5230`
- qd-proactive-lane1 符合序列 `21d818c95df0a0717d94a2ccd5d476bb08e787b87fcdd65266cb01ebaaf0d5ac`

- 388 映像 SHA-256 `2ef0f0c1693cda53776d080010b91ae364c86ac28e54ddb887e35e264fe9110b`
- qd-direct-lanes0 符合序列 `9b373fffbd9f9474f0d5481a74c25cca2045f496b7d28532ee22eb2be4790846`
- qd-direct-lanes1 符合序列 `b8d3d25d8255b3e59af78071eaa69fcc58ca506eb2cb6de42a0d529c8de9b385`
- qd-proactive-rebind0 符合序列 `14529c4511104a84414431f54e8ef9199929b94caf0e78ecb6015f0893db2e4b`
- qd-proactive-rebind1 符合序列 `fddb3b935c1a57b3ef3c6f93a0c4cb7611acab026877a23f6bba921a98ceafa0`
- qd-proactive-rolling0 符合序列 `9ff2cbbfae1b32b209dfcad0b2bb6d0b2d05ddb25b392c63493aff5e95bf8d0f`
- qd-proactive-rolling1 符合序列 `5d9d2a7ab29c9c463b2757496ebe9bf718ac28ff6161bc78e2645bfca3f007e0`

### 389–390 · 同名換代後同時主動回收

389 的 rollpair0 共用讀取側設定，舊工作程序等待額外訊號，兩側票據輸出後仍未完成。終止該客體，保留未完成序列。分離換代側與讀取側設定後，389 的方向 1 及 390 的雙向和兩個循序對照通過。

同名重建時以 cgroup inode 確認換代，舊第二票正常退役且未消費，新程序第一票使用釋出的槽位，對側使用原第二票。兩個寫入者在不同 CPU 同時執行 memory.reclaim，位置、時間、槽位、群組與全機計數及三組內容逐一核對。390 新側各換出 169、移除檔案 512、降級檔案 371 與匿名 1401 頁。存續側各為 180、532、398、894。兩方向無跳過，各拒絕 23 個變造。此結果限單節點的主動回收。

- 389 映像 SHA-256 `2ef0f0c1693cda53776d080010b91ae364c86ac28e54ddb887e35e264fe9110b`
- qd-proactive-rollpair0 失敗序列 `36c094bd445ef2158e9c032dc4f1ce89f91e930bb06a997d6f5cecae652812d8`
- qd-proactive-rollpair1 符合序列 `79e1e72ea7a6fe88739b5198c688d7e9d22268d90fcae349754601d54da541bb`

- 390 映像 SHA-256 `2ef0f0c1693cda53776d080010b91ae364c86ac28e54ddb887e35e264fe9110b`
- qd-proactive-rolling0 符合序列 `9c9349cecdfee7b7233bd4bf26699fe524f96d8feb0f8fd6040ac5b1aa73f3e4`
- qd-proactive-rolling1 符合序列 `b10b127db856270d3286f3dbf5184acf4506ba0a9dfaa1dc4ac1540f73a46f40`
- qd-proactive-rollpair0 符合序列 `fac1706542d92fb9266f03b411abd01b15146cd5a0bab19ffeba55324ef0a35b`
- qd-proactive-rollpair1 符合序列 `2985fb41ba5cf778aac68008a860957a7c3bb43731dfdf5c03466fa61bafd993`

### 391 · 同一背景壓力下擴大使用者預選範圍

新增獨立命令 UP_PRE_BIND_BG_SIX（104）。每類提供 6 × 512 頁，由 daemon 每窗選 448 頁，合計每類 2,688 頁。保留四窗介面及每輪 2,048 頁上限。qd-six-guard 在同一 guest 核對四類順序、末窗、雙向長度錯配、保留欄、替代額度及重複提交等七次拒絕，未用票重複退役後讀回正確。

兩次開機採相同映像、負載和水位設定。起始空閒各為 3,118、3,060 頁，高水位同為 6,456。兩窗均無直接回收和 OOM。目標群組的 kswapd 實收分別為 4,952、4,827 頁。

- bg-alt 完成 18 輪，票內實收 1,791，票外 3,161。下一輪匿名頁剩 6，需求 112。與第 385 組第一波一致。
- bg-six 完成 19 輪，票內實收 2,224，票外 2,603。第 20 輪預算 860，需求匿名 215、檔案 645，剩餘 895、464。停止碼 11。替代比例只提供到預算 512，未啟用。票外補入和降級各 3,037 頁。
- 票內多收 433 頁，票外少收 558 頁。兩窗總量相差 125 頁，不能把票外差額全算作新增票內回收。六窗送出 1,793 個匿名頁，票內匿名實收仍為零。

118 項離線測試及 C11 ASan/UBSan 檢查通過。原先合成測試固定假設四窗，加入六窗長度、末窗及同表對照後重驗。此結果只涵蓋指定背景負載。

- 391 映像 SHA-256 `fb7e36f15123f31d05062b276e57e6f5502d50fe6a3714a152c43a89e5eab6b2`
- kswapd-bg-alt 符合序列 `fe18f4fe1b23a9a71a75a875cb8444710bc01e92bee1d553779881d516e7d659`
- kswapd-bg-six 符合序列 `484ba02184c95585013775943156f8f1aba7be3b75c09fd5529266ce822a4bee`
- qd-six-guard 符合序列 `11fb535f71095c5b2c5d786fe97044ef485cf86d064ac433d9caaa635de638b8`

### 392 · 使用者程式擴大可替代的預算範圍

沿用 391 的核心與水位設定。bg-six-split 允許 daemon 在 513 至 1,024 頁的預算也提交向上取整的 2/7 檔案比例，僅在主方案檔案不足且另一組分配符合餘額及上限時採用。原有四窗、六窗照舊。三者皆重開客體實測，無直接回收與 OOM。

第 20 輪預算 860，主方案需 645 個檔案頁，餘額 464。替代方案成功選 614 個匿名頁、246 個檔案頁。20 輪合計換出 2,407 頁，票內實收 2,470 個檔案頁。群組實收 4,232 頁，票外 1,762 頁，另有 2,308 頁票外降級。下一輪需要 1,378 個匿名頁及 384 個檔案頁，只剩 281、218。兩類總和 499 低於預算 1,762，單靠重新分配無法補足。後續測試須由 daemon 明確決定哪些已降級頁可再選。119 項離線測試與 C11 ASan/UBSan 檢查通過。

- 392 映像 SHA-256 `fb7e36f15123f31d05062b276e57e6f5502d50fe6a3714a152c43a89e5eab6b2`
- kswapd-bg-alt 符合序列 `8f043bd58756d4d2fab31adcad39538cc38c30b6e0f885711af2a1f30a38efda`
- kswapd-bg-six-split 符合序列 `f9dbc494d9531f706792dcb9a2422483370f21df2a1f313f8537222e5a9b79c4`
- kswapd-bg-six 符合序列 `f990177fc70b7aba32f298e95bee9ea210b2fb9ce7eac66ce49ace75799cdc9c`

### 393 · 已降級檔案頁的逐頁授權初測

每類六窗。使用者程式在 2,688 位元的遮罩中指定哪些已選活躍檔案頁可再次提名。核心只有在整個小批次均隔離並降級時才把獲准的頁依序放進已消費的陣列空間，保留原有期限。新容量從下一輪起可用，取用仍須在 LRU 鎖下重驗資格。檔案列的 selected 包含追加次數，絕不能當作不同頁數。

初測沿用 513–1,024 頁預算的四分之三檔案分配，超過 1,024 則均分。全授權保存 1,814 頁，偶數授權保存 907 頁。兩例都在預算 802 時要求 602 個檔案頁，超過 577 的上限，停止碼 9。兩例均未實際使用追加頁，仍有 802 頁票外回收，故判失敗。零授權對照票外實收 1,938 頁。獨立過期測試無消費，四類合計丟棄 10,752 個提名，五項拒絕與讀回均符合。以下採本組初版額度表重播。

- 393 映像 SHA-256 `009731cc4731da41e163c9b40578ee02ad5a5d5f961942675223edfc0f5b03c4`
- kswapd-bg-follow-even 失敗序列 `eda3f04559d6fdff9a97eaad15adeb487e882b8e4ac18f503f22962ee932581f`
- kswapd-bg-follow-zero 符合序列 `4f04ef5efe6f227c8a60e819ffeaf53f29a9f3d4acfa9b1619dfd665f0cf6379`
- kswapd-bg-follow 失敗序列 `966fd217ed5f21ade05d76b7ad60e6f37b5762069c311dca8a79c907ecf83819`
- qd-follow-guard 符合序列 `ff30bb07fac7d97ab4662e91ecc010edc35fd766c9ab834066889e2f56005523`

### 394 · 消除票外非活躍頁掃描後仍有降級差額

daemon 把 513–1,024 頁預算的檔案比例降為向上取整的三分之二。全授權在 21 輪中處理 2,511 個匿名頁與 3,846 個檔案頁。保存 2,596 頁，實用 1,158 頁。群組掃描 6,357、實收 3,846，兩項差額都歸零。補入與降級仍各差 768 頁，故完整覆蓋失敗。偶數授權保存 1,045、使用 376，票外實收 1,564。零授權票外實收 810。兩個限制授權的對照都只檢查其指定條件，總回收量不同。以下指紋使用尚未納入節點降級路徑的版本。

- 394 映像 SHA-256 `009731cc4731da41e163c9b40578ee02ad5a5d5f961942675223edfc0f5b03c4`
- kswapd-bg-follow-even 符合序列 `8dadcdc16e24f437d9c46e6c195e27d42942b9c179ae1977f16846172641bc99`
- kswapd-bg-follow-zero 符合序列 `05fc01f30a08bad640e00d671803f2b81e6bc351e9b1322593b4d54ff4c82726`
- kswapd-bg-follow 失敗序列 `d78c12f2cf21109f87518a110f8a1b0a9503a532ed0eae89a28e84cdc2e3b858`

### 395 · 使用者授權已降級檔案頁接替與節點匿名頁降級

新增 UP_PRE_BIND_BG_FOLLOW（105）和退役後的 UP_PRE_FOLLOW_INFO（106）。前者沿用六窗的四類提名，另含已選活躍檔案頁的逐頁授權和每次節點降級額度。後者可重複讀取成功保留的槽位及節點降級計數。已降級頁的後續取用共用原票的檔案佇列，在 LRU 鎖下再次核對。整批未全數降級時不保留該批。這批乾淨負載的檢查器要求每輪完全隔離、降級。尚未驗證部分降級。

- kswapd_age_node 原本直接掃描每個群組的活躍匿名頁。新路徑在符合資格且有明確授權時使用同票的活躍匿名佇列。每次額度 32，原有掃描結尾的另一路徑仍為 16。過期、無適用票或額度不足時保留核心備援。
- 全授權的目標群組共 21 輪，掃描 6,357 頁，實收 3,846 頁，全是檔案頁。已降級 2,596 個檔案頁獲准保留，取用 1,158 個。2,511 個匿名頁換出後仍在交換快取，沒有計入實收。節點降級 24 × 32、掃描結尾降級 24 × 16，連同輪內降級共 4,990 頁。票外掃描、實收、補入和降級差額均為零。無直接回收或 OOM，空閒頁從 3,106 升至 7,152，高水位 6,456，讀回正確。
- 全 guest 掃描 7,399、實收 3,997，仍有 151 頁實收不在該群組。全授權只證明指定群組、指定單波負載的帳目吻合。核心仍決定觸發時機、資格及安全上限。
- 偶數授權保留 1,045、使用 376，票外實收 1,564。零授權無追加，票外實收 2,469。兩者都因檔案餘額不足停止。舊六窗替代方案仍有 1,762 頁票外實收。過期、超額、介面錯配等獨立檢查通過。

121 項離線測試和 C11 ASan/UBSan 檢查通過。三個授權案例各重播 28 個單欄錯誤，涵蓋遮罩、節點額度、群組計數、退役與記憶體快照，全部拒絕。393、394 的舊表與未含節點計數格式只保留當時判讀及指紋。

- 395 映像 SHA-256 `2b3aac884a306bf41c22ee1f2efe3213a9f5d8d98053f86664a985ef5c5c485a`
- kswapd-bg-follow-even 符合序列 `d1ff4cbd813a7bcd4d5673508aa2cca19bad9ad7f1bfd574795dde00922a9faa`
- kswapd-bg-follow-zero 符合序列 `d82c009d7c1e1dae9950dad129a7ac9224122dfbc9f45072897d11b41f297375`
- kswapd-bg-follow 符合序列 `2b51e84e549cdf4dee76fbd0b6d563a2b7594cb0ee2e6a329f52ea7e9515e024`
- kswapd-bg-six-split 符合序列 `a9f4be87a54473858b8bd4318f278e8d509a1769449fcae26ebadda8a7e78953`
- qd-follow-guard 符合序列 `fbf641a65a9568f053d115af91318e1902f7ba132e3f59187dc7a5042e6d2988`

### 396–397 · 固定檔案再提名，只改節點降級額度

同一核心、相同的四類提名政策和水位設定。daemon 的 --node-pages 參數限於 follow 系列，範圍 0–32。0 保留原生節點老化，掃描結尾的降級仍按使用者額度。共八次獨立開機，第 396 組第一次 16 頁試跑在施壓前空閒頁由 3,047 變為 3,843，高於低水位 3,740，觸發檢查拒絕。保留失敗分母，沒有修改水位或把未觸發視為零差額。

- 0 頁兩次。節點授權呼叫為零，群組補入、降級在票外各有 768 頁，掃描與實收差額為零。
- 16 頁三次有效。24 次節點降級合計 384 頁，掃描 6,236 頁，實收 3,774 頁，含追加的 1,086 頁。四項差額均為零。
- 32 頁兩次。24 次節點降級合計 768 頁，掃描 6,357 頁，實收 3,846 頁，含追加的 1,158 頁。四項差額均為零。

七個有效窗各拒絕 28 個單欄變造，共 196 個。另驗五項錯誤參數、122 項離線測試及 C11 ASan/UBSan。以上為單群組首波測量。32 頁模式結束時，非活躍匿名、非活躍檔案、活躍檔案、活躍匿名各有 5,466、1,822、2,524、2,726 頁。後三類已不足以原樣再提供每類 3,072 個候選。

- 396 映像 SHA-256 `2b3aac884a306bf41c22ee1f2efe3213a9f5d8d98053f86664a985ef5c5c485a`
- kswapd-bg-follow-half 失敗序列 `def453f0e0faffbfdc36437dbcef4beb638da4d069c5ea7f12ce21446876f6ee`
- kswapd-bg-follow-half 符合序列 `1d6fbe4b6061f23a9bf89910666340348dc7ad567cc2a1606f4c222a5caddd13`
- kswapd-bg-follow-native 符合序列 `f283713adea4d50efbe0db0a437ee435520111d2c72b70abb52a128d8ca0725c`
- kswapd-bg-follow 符合序列 `c391c1a5853f5bf482f451803411fff2941ece5a4046696901bf607b094bbaba`
- kswapd-bg-follow 符合序列 `1b3af696ff58aba3940d6519fb5524e2092249c79ddcab4992603082028657ee`

- 397 映像 SHA-256 `2b3aac884a306bf41c22ee1f2efe3213a9f5d8d98053f86664a985ef5c5c485a`
- kswapd-bg-follow-half 符合序列 `3b3b7d5f3f416827ff2166e25c9e444d3a2d54193714fa8320bce743382beb6b`
- kswapd-bg-follow-half 符合序列 `2a9c0c5ae463142d4cb9033a54ba1cad4f50675aa473d01767c18dd17ded5dcd`
- kswapd-bg-follow-native 符合序列 `6d895a9bb965371ef0a38fe567aaa98c870a2a74440346c780bcdec3595802a5`

### 398–399 · 同一工作集兩波，初次測試和驗證器誤拒

不喚醒工作程序，保留同一個 daemon 和目標群組。398 在第二波準備時已出現 116 頁直接掃描，最低水位升到 2,048 頁，拒絕歸因。399 在客體中暫停 watermark boost，測畢復原。兩波均完成且資料讀回正確。初版檢查卻要求每一波都必須有節點匿名降級，第二波呼叫數為零而拒絕。下列狀態保留初版判定。

第二波開始時非活躍匿名 5,466 頁，活躍匿名 2,726 頁。核心 kswapd_age_node 會先檢查節點是否缺乏非活躍匿名頁，掃描尾端也按群組檢查。不能由群組快照斷言節點的判定。修訂後要求首波有節點降級，第二波用逐類起訖、降級和回收帳核對實際呼叫，沒有呼叫不算執行過該路徑。

- 398 映像 SHA-256 `2c2021fd9665a45343faa90887a9289c90c82bd8ed07ff2022a0916e4ad5bf82`
- kswapd-bg-cycle 失敗序列 `1e37126b26dbbe2e06e11a4b0fb282ff3ffd29c867ba24a93deaf2b033285f2a`

- 399 映像 SHA-256 `2c2021fd9665a45343faa90887a9289c90c82bd8ed07ff2022a0916e4ad5bf82`
- kswapd-bg-cycle 失敗序列 `e89e8300e78646ac943f9c3854ad50895b72c32385bac77e654fb2f692efd964`

### 400–401 · 同一工作集實收前波的匿名頁，並改變第二波消費順序

執行 `kswapd-bg-cycle` 及 `kswapd-bg-cycle-probe`，daemon 從空閒的一代起連續運作。首波以 24 窗回覆。第一次完成非空掃描後換用 `UP_PRE_BIND_BG_FLEX`，依非活躍匿名、非活躍檔案、活躍檔案、活躍匿名順序提供 12、6、6、6 個 512 槽的窗。每類末窗可不足，空窗保留序號，各類至少提名一頁。核心只為實際候選持有引用，檔案再提名沿用已消費的活躍檔案位置。壓力路徑使用預先提交的額度，不等候使用者回覆。每次綁定持鎖查看的串列位置總上限為 30,720，尚未量測最壞延遲。

工作程序在兩波中間保持休眠。兩波間的四類頁量、換入換出、映射狀態、群組與客體回收計數都必須相符。第 399 組用此版檢查重播通過，仍單列初版結果。第 400–401 組在重建後另跑四次。四次首波均掃描 6,357 頁，實收 3,846 個檔案頁，2,511 個已換出的匿名頁全部留在交換快取。第二波四類實際候選各 5,466、1,822、2,524、2,726 頁。

daemon 將優先位元組成的子集依原順序移到最前，其餘候選維持相對次序。對照只改這個遮罩。一般模式先處理未映射且乾淨的交換快取頁。干預模式先處理原位置 0–1,535，再插入 2,560–2,575。檢查器要求這 16 個原位置還沒有換出，並從逐輪取用量重建預期的換出與實收。兩次干預的第 10 輪都出現 16 頁新換出，交換頁表項目淨增 16，兩次一般模式皆為零。這能區分採用使用者排序與從原隊首直接取用，無法辨識旗標一致的每一頁。

| 組別及模式 | 第二波匿名實收 | 檔案實收 | 新換出 | 結束快取 | 目標外實收，第一波／第二波 |
|---|---:|---:|---:|---:|---:|
| 400 一般 | 2,031 | 1,009 | 0 | 480 | 303／351 |
| 401 干預一 | 1,907 | 956 | 16 | 620 | 62／648 |
| 401 干預二 | 2,202 | 1,102 | 16 | 325 | 291／438 |
| 401 一般 | 2,217 | 1,101 | 0 | 294 | 275／426 |

八個壓力窗在目標群組的掃描、實收、補入及降級票外差額均為零。每次均有讀回驗證，無直接回收或 OOM。整台客體仍有表中的額外實收，皆屬匿名 LRU。不同開機的掃描輪數不完全相同，不能拿兩次總實收相減推算重排的效益。

新介面 `qd-flex-guard` 驗證 17 個拒絕案例及兩次不同票的退役，原 `qd-follow-guard` 也通過。四次兩波紀錄各拒絕 65 個單欄變造，合計 260 個。另通過 124 項離線測試及 C11 ASan/UBSan 檢查。

- 400 映像 SHA-256 `ae20478c5362caf09ac2803c1967fec25a955dcef50cc4bce89cde6958ea2875`
- kswapd-bg-cycle 符合序列 `a66e307929f00a82ce7dd3c2ccdb7dc43e8335bb0d3d1ffdabd209508e191445`
- qd-flex-guard 符合序列 `9e88a43a38af25dff9d48651e8940612480f735c47ee343afb1fc35b2791e298`
- qd-follow-guard 符合序列 `df86e0e29ca4e410ca074b3f67096fbe0d7d0a34e84f4ce3acc15f96673ced72`

- 401 映像 SHA-256 `ae20478c5362caf09ac2803c1967fec25a955dcef50cc4bce89cde6958ea2875`
- kswapd-bg-cycle-probe 符合序列 `60e48e998209dffeb9d75c622e8762df904d6653890e6635a5a3bd2aeec891bc`
- kswapd-bg-cycle-probe 符合序列 `f2bd052ae525daef4aedc4aae1d4ba30f9bad1962473c415ed55b30b546d2025`
- kswapd-bg-cycle 符合序列 `ec70f109b3f996ccefbee9189ae6530fb261b89bc277f03d6f738214f17acf8e`

### 402 · 使用者預先提交背景掃描量的核心介面

`UP_PRE_BIND_BG_VOLUME` 讓常駐程式第一代就使用不同長度的四類候選窗，對 1–2,048 各個原始非活躍掃描量預先提交一列額度。每列合計須介於向上取整的一半與原值之間，零列必須為零。每類即時上限、剩餘候選、換出許可、期限與備援檢查保留。客體 `qd-volume-guard` 通過 23 項拒絕檢查及半額、全額退役與重新綁定。舊 FLEX 仍拒絕半額表。

- 100% 兩波通過。第一波原始、指定及取用皆 6,357 頁，第二波皆 3,856 頁。第二波收到 2,511 個舊快取頁、1,280 個檔案頁，另新增 65 頁換出。目標群組的四個差額都為零，群組外仍有 302、261 頁實收。
- 75% 未通過。第一波原始合計 6,870 頁，逐輪向上取整後指定 5,161 頁，實收 3,121 頁。第二波第一個非空要求為匿名零、檔案一頁，停止碼 2，沒有採用預選。現有紀錄無法唯一判定觸發此路徑的核心條件，資料讀回成功仍不能計為通過。
- 50% 未通過。第一波前 27 輪原始合計 7,642 頁，指定 3,829 頁。下一輪要求降級 51 個活躍檔案頁，只剩 43 頁，停止碼 16。第二波另有 3 頁換入，未通過休眠工作集檢查。

這些是 classic LRU 執行介面的診斷。第一個要實作的使用者空間置換政策為 MGLRU，必須另外驗證世代推進、存取取樣、分層、重取回饋和實際選頁。

- 402 映像 SHA-256 `53dab61abdaf244e38ce492fa8ebe87a05f1d0c970a05ad5d4788729acf70216`
- kswapd-bg-service100 符合序列 `d3e2e597710907361d6ed5f310b5673a6347826fa4a33a418200bf97a2031262`
- kswapd-bg-service50 失敗序列 `2b8994f1e7d09d2d341236018bebee3c17e3bfb3aed1125ad084d87f9e0a3ced`
- kswapd-bg-service75 失敗序列 `20c1180af571db04147be59a7168dde8970f9e1dd51c2cca6c2daad26ab77d54`
- qd-volume-guard 符合序列 `805cb7f4bb5accbbb2322b9851b9f79a3e78dcae599d318489ef4e8cfd6f8e1e`

### 403 · 第一個使用者空間政策 MGLRU，先驗證觀測端

核心選配 `CONFIG_UPAGER_MGLRU=y`，由記憶體擁有者在非 root 群組登記同一個 mm 內的匿名區間與唯讀共用區塊裝置映射。另行啟用後，使用者程式透過區間描述符擷取兩段的逐頁狀態。每段上限 8,192 個基頁。觀測傳回相對位置、young、present、交換狀態及頁面旗標，不傳實體位址、PFN 或交換槽。MMU notifier 在區間解除映射或 mm 終止時撤銷觀測授權。這些位置代表邏輯頁，無法證明 COW、丟棄或重取後實體頁未改變。

客體 `mglru-epoch` 關閉原生 MGLRU，兩段各 64 頁。四次樣本的匿名與檔案存取數依次為 64／64、0／0、3／3、0／0。第三次位圖精確對應匿名 3、27、58 和檔案 5、31、61。撤銷後的重複描述符、匿名同址重建以及相同檔案同址重新映射都回報 ESTALE。讀回通過。兩段逐次走訪，並非同一瞬間的全域快照。

使用者空間由 agy 實作 `upager_mglru.c`，維護共同最大序號、匿名和檔案各自的最小序號、四個 tier 及重取回饋。一般 C11 與 ASan/UBSan 各執行 22,630 項檢查，另通過 126 項離線測試。此組分開驗證模型及核心取樣，尚未證明模型的提名會被核心執行。實作仍缺多群組輪轉、大頁、完整檔案存取訊號等項目。

- 403 映像 SHA-256 `0ec57a1ccec5aac5a7ee116aedec1c6a9feb067f17f61713dc5c60dc484ae8b5`
- mglru-epoch 符合序列 `2ccdc011b286b2e7c5b88ebd59559b146327a8d744e7eb2942d5ed77530370f2`

### 404–405 · 使用者空間 MGLRU 提名與逐頁回收

工作程序在非 root 群組內登記各 64 頁的匿名和唯讀檔案區間。另一個程序 `upager-mglrud` 取得授權描述符，使用四代視窗、swappiness 0、每批 8 頁。初次觸碰全部頁，後續四次只讀檔案的熱半區。前幾輪只取樣，放回未送出的 24 個提名。第五輪才把使用者空間 MGLRU 選定的順序交給核心。原生核心 MGLRU 關閉。

第 404 組的兩個方向都在啟動時失敗。子程序複製區間描述符至 fd 3 後又關閉舊控制 fd 3。此時尚未選頁。第 405 組修正描述符交接後重跑。核心也調整批次執行順序，在解除映射失敗時嘗試歸還本次新增的交換空間，並重查唯讀條件。

| 模式 | 冷區，從 0 起算 | 第五輪提名的檔案頁 | mincore 實際消失 | 熱頁、匿名頁消失 |
|---|---|---|---|---|
| mglru-file-cold0 | 0–31 | 24–31 | 24–31 | 0、0 |
| mglru-file-cold1 | 32–63 | 56–63 | 56–63 | 0、0 |

兩次隔離和實收遮罩均為 `0xff`，pageout 和 recent 均為零，讀回與 OOM 檢查通過。獨立區間另驗證啟用與撤銷、空結果、過長與重複提名、保留欄、越界、序號錯誤與重送、結果重讀、取樣後再讀的頁受保護。兩組原觀測測試均通過。

核心 `APPLY` 每個已交付樣本只接受一次，最多 32 個合格位置。隔離後，核心在反向映射中核對同一 mm 和頁位址，並檢查清掉的 PTE 是否又變成 young，有新存取就還原。未成功解除指定映射的頁不算本次實收。未選取替代頁。結果是當下的不可變快照，pageout 僅代表 PAGE_SUCCESS，無法證明寫入完成或記憶體已釋放。上述測試沒有穩定重現 COW 和解除映射之間的競爭。

AGY-52 修正測試的殘留輸出、錯誤遮罩及匿名頁升代時機。一般和 ASan/UBSan 各通過 daemon 425 項、政策 22,630 項，另通過 126 項 Python 測試。核心啟用版建置映像，停用版另編譯 rmap 和 vmscan。這裡只證明小範圍主動回收，尚未連接 memory.max 或 kswapd 的 MGLRU 提名，也沒有與原生 MGLRU 比較效能。

- 404 映像 SHA-256 `f6784ad54841b52e1aee7b756a7d74a9fd64d3a595e0e379ab2de93d241508df`
- mglru-epoch 符合序列 `3ed8ddbcaf32fd0a8b95af895f30260d41f204faa128dc3772a5d3af48318f1c`
- mglru-file-cold0 失敗序列 `a634782e41a494f7898b0defa8081467a2e48073bec7265b8c87e8fc7828f646`
- mglru-file-cold1 失敗序列 `d76438d8c01e54a8d6dceb68b72d8e5395e18af00706d3b3805bcd17479e19ca`

- 405 映像 SHA-256 `124d2198bb7fe86fd2cde637323d18afb5c2f4344429fb2215dfaaf1895ac07c`
- mglru-epoch 符合序列 `7eaffbc7bacceab3e36bd7202efd9222b571dd28ae4f0c7a1a96c3a0a6a6d9c6`
- mglru-file-cold0 符合序列 `b79175eea6a7f7774e2dcaa5291bc3393d91e9d74bb69ead65b1a2e7ae2e0b09`
- mglru-file-cold1 符合序列 `d7625988b9a2a5ed8a0b6c40319bce7c7110ecf9bbf4ed02aa06184459344893`

### 406–408 · 客體是否提供精確的資料位址樣本？

第 406 組在編譯中途因路徑緩衝區的截斷警告停止，沒有開機或序列紀錄。AGY-54 修正後，第 407、408 組以第 405 組的映像各自開機。客體已啟用 CONFIG_PERF_EVENTS，PMU 回報 granite_rapids、type 4、max_precise 0。有 mem-loads 別名，實際開啟精確事件兩次均失敗，errno 6。兩次 CPU_CLOCK 分別收到 2 個軟體樣本，資料位址及實體位址有效數均為零。檢查器通過表示正確辨識了能力限制。

這兩次開機沒有取得可用的 PEBS 資料位址，無法推論其他 PMU 或實體機的結果。熱度來源先用使用者空間定時觸發的 young 取樣。軟體計時中斷的指令位置不當成資料位置。客體只輸出統計，不記錄實際位址。

- 407 映像 SHA-256 `124d2198bb7fe86fd2cde637323d18afb5c2f4344429fb2215dfaaf1895ac07c`
- mglru-perf-probe 符合序列 `860eddaeadf95a76e16c8854cca8c63336993768aff4f9c44330cabc8f5d9726`

- 408 映像 SHA-256 `124d2198bb7fe86fd2cde637323d18afb5c2f4344429fb2215dfaaf1895ac07c`
- mglru-perf-probe 符合序列 `87e53fc35504c484120253394cc579c2cc22a10cd824f26b2a2af65e781a2b94`

### 409–411 · 共享清單、select 與提名傳送

第 409 組舊觀測與兩方向冷熱測試通過。第 410 組因測試程式的 64 位元指標型別不相容，編譯即停止，沒有客體序列。第 411 組修正後重跑三個對照和 AGY-56 的 mglru-ring。

1. 只有擁有者可在啟用後建立 ring fd。新增授權測試要求 CAP_SYS_ADMIN。唯讀 CQ、可寫 SQ 分開映射，拒絕可寫 CQ、以 mprotect 加寫權、私有映射、錯誤長度和偏移。撤銷會喚醒 poll 並回報 HUP 和 ERR，後續命令失敗。已經讀取或映射的舊快照不會被抹除。
2. 空環 select 逾時。首次 REFRESH 增加 128 筆，匿名與檔案各 64 個合格頁。實體頁基址僅提供給額外授權的共享環做取樣比對，客體核對對齊及唯一性，不記錄位址。第二輪更新 128 筆，第三輪零變動，第四輪各讀三頁，收到精確六筆變動。
3. 主動 ENTER 取一筆使用者命令，在核心中複製後再驗證。測試指定檔案頁 0、1、2、4，隔離與實收遮罩均為 0xf，mincore 變動遮罩 0x17。第五輪實際收到四筆刪除。另驗證重送、舊序號、重複位置、取樣後重讀、錯誤環索引與空環。這裡直接測傳輸介面，提名來自測試程式。
4. 另以各 4,096 頁的工作集故意不消費 CQ。觀察到一次 ENOSPC，捨棄積壓事件後以 RESYNC 重建 8,192 筆，溢位旗標清除。讀回通過，OOM 為零。

核心在映射失效或完整批次發布時喚醒使用者。初次缺頁、再次存取和其他映射的變動不保證逐次通知，須由使用者定時更新。取樣仍會掃過登記區間，只有傳輸量依差異縮減。實體頁位置只代表觀測當下，不能證明歷史樣本與現況的對應。回收要求有效樣本序號與邏輯位置，核心重新查 PTE 和頁框，最終在解除映射處核對 mm 與位址。這個版本未開放任意實體位址提交。

- 409 映像 SHA-256 `508b8f6634044d16369d30d3f5e3fab68f3e2d7ca93791f2089563896adac171`
- mglru-epoch 符合序列 `f497bf1a14bdbda45f756a6e1c61b47ed22ccdc63592896e9aa8208e4e65a3df`
- mglru-file-cold0 符合序列 `6e4a8b374b65e8d63620dd59c0ddb2bcf045deaead3724d68bb32293779234d2`
- mglru-file-cold1 符合序列 `8379f3eb62eceee0d0c607808e0cff0239f508d592740693cdcf5dbc42c191cf`

- 411 映像 SHA-256 `30963d146b21c1d6eca7784a688bab2fbc12a9fe6e2e3b6054b35073cff36bc2`
- mglru-epoch 符合序列 `ba871ea02cbb08ce670d09bd502639629661c40fe5e3c5aea23b2dda3a5713d1`
- mglru-file-cold0 符合序列 `b3d63e4d9541faf3648350304fbb34deb4403a1cc08f12f7fdad06cdce7770f0`
- mglru-file-cold1 符合序列 `6e7d6ca2c744d048cbc7e188f27005432f1e2661fac9ba956e74b35103116ad0`
- mglru-ring 符合序列 `e6e8c75b59e0e693465b1c0bf7d561e346d28c53c4897732b25d02412f479638`

### 412–413 · 使用者空間 MGLRU 預選與 memory.max 實際配額回收

AGY-55 共享環函式庫的 C11 和 ASan/UBSan 各 2,969 項檢查通過。本組使用 AGY-57 的獨立客體程式，直接讀寫共享環，將同一個程序內的工作集狀態交給 `upager_mglru.c`。沒有使用獨立常駐 daemon。測試主程式已可跑，尚未註冊為批次套件，使用臨時啟動流程，逐筆檢查原始序列及程式結束碼。重跑時將 `mglru-max-fixture.c` 與 `upager_mglru.c` 一起靜態連結，沿用 mglru-ring 的客體設定與磁碟，建立空的 pagerlab cgroup 後，各以表列參數獨立開機執行。

匿名與檔案各 256 頁。前四輪取樣後先讓使用者程式提名 32 個冷檔案頁，預選再取消。取消前 REFRESH、ENTER、ARM 和 RESYNC 均回 EBUSY。取消只收到一次 ECANCELED，沒有頁面消失。第五輪重新提名，核心先複製命令，測試程式馬上改寫已提交的 SQ 槽。主程序設定 memory.max 為當前使用量加 16 頁，沒有在設定時發生回收。擁有者再逐頁寫入獨立匿名區，直到實際配額回收產生 DONE。

| 案例 | 開機次數 | 檔案冷區 | 提名與 mincore 消失位置 | 每次 pgscan_direct / pgsteal_direct | 熱頁與匿名頁消失 |
|---|---|---|---|---|---|
| mglru-max-cold0 | 3 | 0–127 | 32–63 | 32 / 32 | 0 / 0 |
| mglru-max-cold1 | 3 | 128–255 | 160–191 | 32 / 32 | 0 / 0 |

六次均在額外寫入 40–42 頁後記錄一次 max 事件，隔離、實收及使用者確認皆 32 頁，pageout、recent、額外掃描、額外實收、OOM 均為零。資料與壓力區讀回成功。差額只表示這個觀測窗的合計。這些案例沒有部分成功、超時或持續壓力。

目前只接受單次、至多 32 個已登記的合格檔案位置，觸發者須為同一 mm、記憶體群組和節點。未命中或未達目標時允許原生回收。ARM 到觸發之間不持有頁面引用。未領取的預選經過十秒會逾時，仍保留映射或其他描述符的使用者若要停止預選，應先 CANCEL。計入 PGSCAN 的是實際交給 LRU 隔離檢查的位置，不能靠隔離數推算所有失敗時的掃描數。

- 412–413 映像 SHA-256 `8ba97bc2462794f42f57b878822174b7fa21fc7a383eb69483598a08548a7554`
- 412 mglru-max-cold0 符合序列 `9ce47d68081b486ba9c75b2b8068221f11fdc22448cf33bfa7dd08e53cf80a89`
- 412 mglru-max-cold1 符合序列 `9e503f3e6e36ed63a138d3a2b5d934882871dc9e2d9b11dff713de92f5a826b3`
- 413 mglru-max-cold0 符合序列 `dfb87dddcb3cf90f0b76787536b7baec71cb2bc30738b252ec1953dca867b512`
- 413 mglru-max-cold0 符合序列 `a1ccd20a33ce74e3289702e690bf514970ec9cc79c5508a671da32021f10ad20`
- 413 mglru-max-cold1 符合序列 `3b992ef2bfb8ecf40ed381d8bf417aadd223f124dc3b0760893b463aa29c8926`
- 413 mglru-max-cold1 符合序列 `0b7d46f1ec9763b79efb9456906059cfb43e14145d552f68dba7c8794817d7c1`

### 414–415 · 原生 MGLRU 啟動與回歸

第 414 組取自 kernel.org 的 [Linux 7.0.14](https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-7.0.14.tar.xz)，原始壓縮檔核對[公開 SHA-256 清單](https://cdn.kernel.org/pub/linux/kernel/v7.x/sha256sums.asc)，未修改來源。以實驗設定執行 olddefconfig，原生 MGLRU 啟動值為 0x0007，沒有 upager_batch 端點。相同硬體探測仍為 max_precise 0、精確事件 errno 6，兩個軟體樣本均無有效資料位址。兩個原始樹的可用設定不同，包含 Ubuntu 特有選項和 MMU notifier 相依性。這只檢查基準映像可開機，沒有測吞吐或延遲。

- 414 原生映像 SHA-256 `15314f3abc0393a510e43f13bc79331b8dc9137e9379999e999b4f2253765e73`
- 414 stock-perf 符合序列 `dbacd12188dfa2f4168f35a42d47a3d36238cfe34976946e177c1de5c6eb3529`

第 415 組在新增 ARM 後重驗共享環、取樣、兩方向主動回收與 perf 探測。

- 415 映像 SHA-256 `8ba97bc2462794f42f57b878822174b7fa21fc7a383eb69483598a08548a7554`
- mglru-epoch 符合序列 `b095df0fd461eb055ca011dbb34011b99bd39cadfe812dc51edb3812f3ecc1be`
- mglru-file-cold0 符合序列 `e71b593aca96b18cde1b8e66ba1ce38e460c540f8eab492959c0b083b40d1bbb`
- mglru-file-cold1 符合序列 `705f049367a018e891159926a7c3b36ca3ad19bdbbdd64cbf9e1b3c39adabf8d`
- mglru-perf-probe 符合序列 `bbefafbca8ecb4a1c39b15cff49fea44969a5d012332136be6e3a8d57cd98cd2`
- mglru-ring 符合序列 `9f5e33d3e84d3083fd6741821196fd0186288dded985eda6c9dd44fa4855c358`

### 416–417 · 共享環核心單元測試

獨立啟用 CONFIG_KUNIT、CONFIG_UPAGER_MGLRU_KUNIT_TEST 及 DEBUG_VM，保留 LRU_GEN 並關閉預設啟用，以 `kunit.filter_glob=upager-ring* kunit_shutdown=poweroff` 在開機期驗證。第 416 組初次跑過六項。第 417 組將正常 ARM 與撤權後取消改走 ioctl 分派，兩次開機皆 6 項通過、零失敗、零跳過。涵蓋無效提名、索引越界與溢位、32 位元索引回繞、逾時、取消和執行中拒絕取消。取消後再強制執行已排程的逾時工作，沒有第二筆完成事件。執行中錯誤的完成事件沒有殘留成功遮罩。這些是核心內部測試，使用模擬描述符，不測十秒實際延遲或競爭發生機率。


- 416 映像 SHA-256 `2ec6aa4fd75d3e40fe308194271eeb8266ba257df843efbdf442be64c1d6cdf5`，符合序列 `37d9d43a5047b9b1d6330376f33f9cf287566dca574129badaeaa7c2e3a33e33`

- 417 映像 SHA-256 `b1585376d2189ac1b3ee99b4920bd4d010ac31b8f88a59c352c8675ff322eeab`，符合序列 `cbdaa3c3020bb303654757b8ce6a2ba4eb21b81bf1ccaa46cd3d1b58a8ec5ba3`

- 417 映像 SHA-256 `b1585376d2189ac1b3ee99b4920bd4d010ac31b8f88a59c352c8675ff322eeab`，符合序列 `b021ff786320858cd1a7db51b3538c091b8512949dd63e0cbc8325257b74ba16`

### 418–420 · 分開預選匿名頁直接回收與背景檔案回收

新增兩個選配入口。`UP_RING_ARM_SWAP` 限擁有者的 memory.max 配額回收，整批必須是匿名頁。需要允許解除映射、寫出、使用交換空間及 I/O，還要核對 swappiness 與群組可用交換頁數。`UP_RING_ARM_BG` 限 kswapd，在群組保護與比例分配後，從非活躍檔案掃描額度中扣抵實際送交隔離檢查的數量。背景額度比批次小時整批保留。兩條路徑都只將實收計入回收目標。直接回收遇到部分成功或僅提交寫入，仍可能在原生掃描之外另外嘗試最多 32 頁。

第 418 組重跑原有兩方向檔案 memory.max 實測。兩次均只掃描及收回 32 頁，逐頁駐留差異吻合，無額外實收。

- 418 映像 SHA-256 `0a2aef79255d45ee685481c5945618d5585d746312eb2eb6e82b038556e63b16`
- 418 mglru-max-cold0 符合序列 `98a578c1c0dd7c7a06880562194ccf83f833524b12f9851ab22048a79b59ac0e`
- 418 mglru-max-cold1 符合序列 `ee026ff28ce2bc980879f07237f460fc89990ceb91d5ee1a35676261dd5a7bee`

第 419 組兩次獨立啟動 KUnit。兩次均 11 項通過、零跳過，新增檢查涵蓋執行者、群組、節點、31／32／33 頁額度、匿名與檔案混用拒絕、位置邊界、取消、換出與實收遮罩。使用模擬描述符及人工設定的完成狀態，沒有在此測得真實匿名換出或 kswapd 消費。



- 419 映像 SHA-256 `052ab4aa041ff5e2dca4b7074f32f5228d58b46e370bc5054703fceb6046925c`，符合序列 `19809739dadda68aea9fc5eb0e840daf31d0e526a0215dae69a71b2506033347`

- 419 映像 SHA-256 `052ab4aa041ff5e2dca4b7074f32f5228d58b46e370bc5054703fceb6046925c`，符合序列 `b5edc9683be7e6816c743a644056008320dc69c9299014bee2aedc1e7317861a`

第 420 組在一般映像驗證共享環、觀測及兩方向檔案主動回收。

- 420 映像 SHA-256 `0a2aef79255d45ee685481c5945618d5585d746312eb2eb6e82b038556e63b16`
- mglru-epoch 符合序列 `ac337944e5099b4b562f10d25a79dbaf8bc56976b46f231153512a36d674f902`
- mglru-file-cold0 符合序列 `fdd3089669f84a16c5b38810b2bef2ed50bb2ca436de4855e6194361cedeaf5f`
- mglru-file-cold1 符合序列 `9220d0ee368323723303f4f50ec0ffe1e9108418bcfefd37cb354f3f33b86712`
- mglru-ring 符合序列 `7a717cd1faf74498a89d25a68bbb8e86e06708ac50807f727fbe79d7954073d0`

### 421–423 · 一次性提名已換出但仍占用交換快取的頁面

ARM_SWAP 完成後，只有已隔離、解除映射、已提交寫入、尚未實收且保有交換項目識別的槽位可以再提名。使用者程式須在十秒內、下一次 REFRESH 或 RESYNC 之前送出相同序號的一筆 UP_RING_DRAIN。可以只挑一部分或更改次序。首次有效請求消耗整次機會，完成遮罩依這次送出的順序。寫回中、被其他程序映射、已讀回、已經移除或鎖衝突的頁都不補選。這次實收與先前的配額回收分開記錄。

核心只保存原槽位與數值，跨請求不持有頁面或交換裝置引用。最終釋放前在頁鎖與頁表鎖下確認相同的獨占交換項目、乾淨狀態與引用數。僅清除快取並保留交換 PTE。額外的區間失效可使整批失效。原頁框比對可排除已移動的頁，不能證明兩次觀測之間頁框從未被重新使用。

第 421 組兩次開機各 17 項 KUnit 全過。六個新增案例以模擬完成結果及核心失效回呼檢查可重試集合、拒發、重排與邊界、過期、單次消費和溢位。測試中的 mm 沒有使用者，無法據此判定真實快取移除或資料完整性。

- 421 映像 SHA-256 `16c414278e324e6946759b41870eb6e8e18a1cae5fc6e879428898bf1e332e22`，符合序列 `8be60811d2a9a395e00f6b26525a1fd064d39746234ea6075ba552847a678efe`

- 421 映像 SHA-256 `16c414278e324e6946759b41870eb6e8e18a1cae5fc6e879428898bf1e332e22`，符合序列 `86ef9a5dddb49256daab211f4260dea4883f6397ac59411f4a3030422a3ef0d2`

第 422 組重跑共享環、取樣及兩方向檔案主動回收。

- 422 映像 SHA-256 `078505c38b76c164daf90896a1a5daa55e916c268dbc18eb5ca5373af2c0a257`
- mglru-epoch 符合序列 `d9c2f3cbabf97229348b5655dfb40f4ce44ff5767c2b0a487fc6cca043d0cd97`
- mglru-file-cold0 符合序列 `c907db39648aaa7f914153a28567eec37a44944ac0903f1cb54c01f837aaaa4c`
- mglru-file-cold1 符合序列 `f075c44ff2b78f5dd2495e9342c7e76383bd19c7d1d4ee161ea7957e817fd2ad`
- mglru-ring 符合序列 `5e1dfb33b1c9c9db57366562f8548b178824a480b4636a8b142563bfcd789024`

第 423 組沿用獨立啟動的檔案負載。兩個方向均由 41 次寫入觸發配額，掃描 32 頁且實收指定 32 頁，熱頁全保留。第 422–423 組未觸發 DRAIN。

- 423 映像 SHA-256 `078505c38b76c164daf90896a1a5daa55e916c268dbc18eb5ca5373af2c0a257`
- mglru-max-cold0 符合序列 `c9c64ac34561f4a48738c1b298ac5765be930c2182a72eae19487436887d2e63`
- mglru-max-cold1 符合序列 `3b202143ab79f4f7d36e45da8cebb7ab860b3afc7f55c4a0cb910701bcce7496`

### 424 · 檔案配額案例納入客體測試套件

AGY-57 將兩個方向登記為 mglru-max-cold0 和 mglru-max-cold1。經由 run-batch-guest.sh 各啟動一次獨立客體，從 BATCH_BOOT 到 BATCH_COMPLETE 均通過。兩例都只發生一次 max 事件，直接掃描及實收分別為 32、32 頁，無額外掃描與實收，熱頁和匿名頁均保留。各自修改十個欄位的副本共 20 份均遭拒絕。

第 412、413、418、423 組共十份先前獨立啟動的紀錄沒有 BATCH_COMPLETE。完整套件檢查會拒絕這些紀錄。單獨重播每份從 MGLRU_MAX_PREP 至 END 的八行，均通過新驗證器的案例檢查。

- 424 映像 SHA-256 `078505c38b76c164daf90896a1a5daa55e916c268dbc18eb5ca5373af2c0a257`
- mglru-max-cold0 符合序列 `b22376fdb0505d55a28335d7c519cae3640b1cba7a4ab05a9cef62d85c6a2fb2`
- mglru-max-cold1 符合序列 `49351dee0c65e7265923fa37119f5aa53f915527fbb718cacb48684688cc0e3f`

### 425–428 · 隔離客體中的交換快取與整頁讀回

在專用 KUnit 映像建立一頁可寫匿名映射，填入非零圖樣，清除 young，配置交換空間，精確解除映射並等待寫回。交換快取仍駐留時，保留一個額外引用的對照允許隔離，但必須拒絕釋放。放掉引用再呼叫相同的逐頁清理函式，確認獨占交換 PTE 仍指向同一項目，快取查找已落空，最後重新讀入並比對全頁 4,096 位元組。

第 425 組自動啟動時尚無 swap，該案例被標記為跳過，之後重跑仍報跳過。第 426 組使用 `kunit.enable=1 kunit.autorun=0 kunit.filter_glob=upager-swap*`。啟用客體專用 swap、停用原生 MGLRU 後，寫入 `/sys/kernel/debug/kunit/upager-swap/run`，從同目錄 results 檢查無跳過的通過紀錄。

第 427 組另改動已保存的交換項目值和頁框值，各自確認拒絕隔離。兩次開機各重跑八次，16 次均通過。每次開機的整體 pswpin 及 pswpout 都從零增至八。這些是客體合計值。逐頁核對來自實際 PTE、快取查找與資料比對。這個測試直接呼叫 ub_drain_one，未經使用者端 SQ、真實 memory.max 觸發或完整 DRAIN 授權流程。

- 425 映像 SHA-256 `45119ff8fd35b4c9553264ba343a5f0d24bbbebe751d460cd6e131037a926d94`，跳過序列 `ad482c475fc55bdf40a76046c3ef79a62a8b3db5fa8f9e11ae49d943f42ec3ca`
- 426 映像 SHA-256 `45119ff8fd35b4c9553264ba343a5f0d24bbbebe751d460cd6e131037a926d94`，符合序列 `415826bea57290f608dbc3242c8266850e058c00abe2188d851677822c9a5dfb`
- 427 映像 SHA-256 `22b29c0d082028e9cd2790ba998ed6b324fab5005a01dec61a48925ee3298161`，符合序列 `c34c45b860a117bc8e4f17cbd5f46576f25667ee3ef8275bd08a055b6afa470e`
- 427 映像 SHA-256 `22b29c0d082028e9cd2790ba998ed6b324fab5005a01dec61a48925ee3298161`，符合序列 `13d6b78bfd98fbb7b1bb9cdccf599ff47b6a7c621d884dfabb551f67f9c09a8a`

第 428 組在相同映像另跑開機期共享環測試。兩次各 17 項均通過，沒有跳過。

- 428 映像 SHA-256 `22b29c0d082028e9cd2790ba998ed6b324fab5005a01dec61a48925ee3298161`，符合序列 `0515e506f83c8ad0e4231161a09006ff6d0aeec7f7613e87319f2b521500dd1b`

- 428 映像 SHA-256 `22b29c0d082028e9cd2790ba998ed6b324fab5005a01dec61a48925ee3298161`，符合序列 `05330dfa50b4a8c0dcb34db269e03d4b70f951dfdb5d195bc4f79ce6ff307d41`

### 429–431 · 共享環取樣只清除已登記的陣列範圍

每份狀態陣列與實體位址陣列原有 16,384 個位置，每個位置共十個位元組。兩段各登記 256 頁時，陣列清零量從 163,840 位元組降至 5,120 位元組。這是程式寫入範圍的計算，沒有量測執行時間。仍需走訪頁表、清除全部資格位圖並刷新兩段 TLB。保留全段刷新是因為 x86 的原生回收可以清除 accessed 位元而未即時刷新，僅刷新這次看到的熱頁可能影響下次重讀的辨識。

第 429 組一般映像的增量清單、8,192 頁溢位重建、重讀取樣和兩方向 memory.max 共四例均通過。同步設定時仍見既有 AppArmor Kconfig 第 120 行警告，重建時沒有新警告。

- 429 映像 SHA-256 `7fde23fae0579a90707d7a17303202c3b596e2041f43298be1b0a54725160b78`
- mglru-epoch 符合序列 `a3d2c9a2270b3e844a2ca7d26d8fa7ad69c3944d4212614783521028b087f451`
- mglru-max-cold0 符合序列 `75eaf6cc6d24bd839e3b93718d82216d1838b32e9e67af82a896b42a1170f858`
- mglru-max-cold1 符合序列 `23b4d9bdf15a5cfab4f31bdf8b005491654c51351b078c95ffd2ae1df0cb75be`
- mglru-ring 符合序列 `db474b456492af381508a594b7ba46c6d32f20861766cdc6a682073f535ac486`

第 430 組兩次開機各通過 18 項。新增的核心測試對兩組陣列預填非零值，以 3 頁及 17 頁的空洞檢查範圍內重置為零、相鄰欄位與另一段未被覆寫。空洞共用未觸碰的匿名映射，檔案讀取行為另見第 429 組。

- 430 映像 SHA-256 `8b304f5d78e0844af6997a69ce3cea7bfe5780364869fbcbc7f22a09ab7a7b7b`，符合序列 `53dc97abc8b32b64dfbb1a2e238a8a5371af55e6ff17202a71c40dbb10b2aac1`

- 430 映像 SHA-256 `8b304f5d78e0844af6997a69ce3cea7bfe5780364869fbcbc7f22a09ab7a7b7b`，符合序列 `530b7fb832e4d37b90eb0c827e3e8efb484f73ad315fd7ce35c5cb13e426056d`

第 431 組重用相同的取樣函式，兩個隔離客體各執行八次清除交換快取與整頁讀回，均通過。

- 431 映像 SHA-256 `8b304f5d78e0844af6997a69ce3cea7bfe5780364869fbcbc7f22a09ab7a7b7b`，符合序列 `b3bfa24c54e7f9ac6ba13bdaadcfc50db4c93334fbaf22e210b0bb37fe426a60`
- 431 映像 SHA-256 `8b304f5d78e0844af6997a69ce3cea7bfe5780364869fbcbc7f22a09ab7a7b7b`，符合序列 `0d92ca4d2f899643047ef8ae1dded636c22c69a4f5ba44befa275f0b0cd729a6`

### 432 · 在途提名與撤權後的完成記帳

兩次啟動各 20 項共享環核心測試通過。只有失效提示且完成環為空時，已預選的批次不報可讀或可寫。先前未讀的內容仍可讀。取消後讀完 DONE，未做新取樣前仍可看到失效提示。

撤權會優先報告 HUP 和 ERR，即使完成環已有事件。尚未執行的提名仍可取消，產生一筆取消完成。模擬核心已開始處理並回收部分提名時，取消先得到 EBUSY，核心發布一筆完成後再取消得到 ENOENT。原本的實收位圖完整保留。此處為核心內部的固定交錯順序，未測實際程序排程引起的競爭頻率。

- 432 映像 SHA-256 `8505deb416b09f56b8e8fc6d4ef160b91db7caceef7488c45c6e5e4176b8b62e`，符合序列 `7b0ac419823123f704e69a3dde10be620de2a2c6099d293c21d643dd1220cee5`

- 432 映像 SHA-256 `8505deb416b09f56b8e8fc6d4ef160b91db7caceef7488c45c6e5e4176b8b62e`，符合序列 `3722a4fc07457c4de240deb91a79c240fcf7c4148c9abdccfbc88f688b65fd27`

### 433–438 · 獨立的政策程序與兩波檔案配額壓力

擁有者在 pagerlab 記憶體群組登記 256 個匿名頁與 256 個檔案頁，交給另一個執行檔共享環描述符後關閉自己持有的環。政策程序在根群組執行，標準輸入接空裝置。timerfd 驅動取樣，select 等待時間與環事件。擁有者收到每次取樣報告後重讀熱半區。這個測試仍依政策程序的輸出安排工作集重讀及施壓時機。

第 433 組兩方向建立計時器時都得到 ENOSYS。第 434 組在原測試設定啟用 TIMERFD 後均成功啟動，首次樣本看見 512 個 young，第二次卻是 0，兩側均在施壓前被拒。第 435 組對各方向重用同一核心與 initramfs，指定 115200 波特率後仍失敗。第 436 組使用第 434 組的相同核心與兩個執行檔，改由簡化啟動程序暫存標準輸出，負載結束後再送到序列埠。兩方向均通過。這個對照無法單獨量出序列埠延遲。

第 437 組由完整套件在客體暫存標準輸出，錯誤碼照原樣傳回。冷熱兩方向均通過，四次取樣各有 512、128、128、128 個 young。兩波各 32 個提名、實收和逐頁駐留變化完全一致。第 438 組以反序執行，冷區在後半部時通過，冷區在前半部時第二次只看到 115 個 young，拒絕。50 毫秒的時序仍有不穩定情形。以上使用當時的 50 毫秒驗證器重播。

使用者端一般及 ASan／UBSan 編譯各通過環函式庫 3,096、常駐程序 308、舊政策程序 425、世代模型 22,630 項離線檢查。另驗證三個錯誤參數及實際開啟的描述符 1023、1024、1025。第一個可進入 attach，後兩個在使用 FD_SET 前拒絕。模擬撤權時須等到真實 DONE 才能入帳，逾時保留未結算狀態。離線測試未涵蓋實際程序間的撤權競爭。

- 433 映像 SHA-256 `7fde23fae0579a90707d7a17303202c3b596e2041f43298be1b0a54725160b78`
- mglru-ringd-cold0 失敗序列 `6e16bdd06d063e0dae77a59255a42853c00d0284bd524db12c820486828c7e4e`
- mglru-ringd-cold1 失敗序列 `10499b4e0fd273d9b80dd6a28706a806fb32aca4b50b6234abc81c28346c1a7e`

- 434 映像 SHA-256 `dfa3efb487e4c74d09b3e9cf97b58140694b4460eac7627080ceae261cd791ba`
- mglru-ringd-cold0 失敗序列 `f5810583bb1be65bb285039aaf91a7abfc209a0b7cb77b0ec91bce19a36d85ff`
- mglru-ringd-cold1 失敗序列 `061e5a1a1a5c5fa4f7da420d2110cd9707820092728cf55b7ba6d2e74f1c6d1b`

- 435 映像 SHA-256 `dfa3efb487e4c74d09b3e9cf97b58140694b4460eac7627080ceae261cd791ba`
- mglru-ringd-cold0 失敗序列 `594f52df6d462eb95bfd2af4361259a1fa2628b2d4b98fb93f9aae66574d23e3`
- mglru-ringd-cold1 失敗序列 `b7b96fa2823fb9414e9bd907204237ffbcb2f62139ea72eb660ce26701898faf`

- 436 映像 SHA-256 `dfa3efb487e4c74d09b3e9cf97b58140694b4460eac7627080ceae261cd791ba`
- mglru-ringd-cold0 符合序列 `f8cc6653c2e0722efe7724dbf3c1f47945a1132599554aaceed546e17307a05d`
- mglru-ringd-cold1 符合序列 `c29e79fb3822cae178c82722e60246f36986f386c6976c2fcd4c3da8f834ff7e`

- 437 映像 SHA-256 `dfa3efb487e4c74d09b3e9cf97b58140694b4460eac7627080ceae261cd791ba`
- mglru-ringd-cold0 符合序列 `7ae77bd51247f159a9ff032efe33c6455856e1228809c23cc561bff9c8de7bb8`
- mglru-ringd-cold1 符合序列 `b5b2799795da9445bc22d45447eb4be25c88e051173f24c53a106fc3e814d96b`

- 438 映像 SHA-256 `dfa3efb487e4c74d09b3e9cf97b58140694b4460eac7627080ceae261cd791ba`
- mglru-ringd-cold0 失敗序列 `9869f5d9f31d5c0a7148fb71d6d55c78caa88864dc6a326cb2d1f3250a902a63`
- mglru-ringd-cold1 符合序列 `995780a81bdf128227fc5e2b4a5f777a4cc83ed71e40460174f400fc21639298`

### 439 · 啟用計時器的原生核心

未修改的 Linux 7.0.14 重新啟用 TIMERFD 並開機，原生 MGLRU 為 0x0007。硬體精確事件開啟失敗，軟體取樣有兩筆，沒有一筆含有效的資料位置。這是基準映像開機檢查，尚無效能比較。

- 439 映像 SHA-256 `4d26c1218e72e5bb09d03eef96b29c450ed7352f8de5ca3cda8e3509d7ab311c`，啟動序列 `dfd52bd77d117603beadbd7b3b58316e78ba60bf7bfbd80650e60870f31eb3fb`

### 440–442 · 獨立使用者空間 MGLRU 連續補充兩次提名

沿用第 437–438 組核心與常駐程序，僅將負載要求與驗證器核對的取樣間隔改為 250 毫秒。第 440、442 組先測冷區在前半部，第 441 組先測後半部。六次啟動均通過。每次前兩輪暖機，第三、四輪各選出 32 個不重疊的冷檔案頁。四輪分別讀到 512、128、128、128 個 young，世代視窗寬度為四，沒有發生世代推進。

| 冷半區 | 第一波檔案頁索引 | 第二波檔案頁索引 | 每次開機實收 | 通過次數 |
|---|---|---|---|---|
| 0–127 | 0–31 | 32–63 | 64 | 3 |
| 128–255 | 128–159 | 160–191 | 64 | 3 |

每波在 ARM 前與實際寫入前均無淘汰。超過 memory.max 後，兩個直接回收計數 pgscan_direct 和 pgsteal_direct 都增加 32，沒有額外掃描或實收。提名、完成位圖與逐頁 mincore 差集相符。共 12 波、384 個冷檔案頁，未移除任何熱頁或匿名頁。六次均無 OOM，解除限制後資料比對和駐留檢查通過。以第 440 組兩份紀錄各改動一個欄位，共 40 份負對照全部遭拒。第 437 組的 50 毫秒驗證器另拒絕 40 份。

這次的間隔選擇給重讀工作較多時間，沒有證明所有排程都能及時完成。兩波之間仍有重新取樣和提交的時間。未測量此期間的原生回收、長時間運作的漏樣率、匿名頁壓力或背景回收。

- 440 映像 SHA-256 `dfa3efb487e4c74d09b3e9cf97b58140694b4460eac7627080ceae261cd791ba`
- mglru-ringd-cold0 符合序列 `a20cc516d8adccc6bfefde45a7420da0d61a327dbc5cbd4209f9930cd1ad2dfe`
- mglru-ringd-cold1 符合序列 `100dece19e169d6f2d52941e1a1430bd887f5064a1b3408ebe74c4f95abe8be7`

- 441 映像 SHA-256 `dfa3efb487e4c74d09b3e9cf97b58140694b4460eac7627080ceae261cd791ba`
- mglru-ringd-cold0 符合序列 `486643ac000479466b8810190f6b0bab139ed662529b9ea94cd8df15870e209c`
- mglru-ringd-cold1 符合序列 `5c46b96eca3b1b747194c5bb67f59e4d3c0185334e3f5b2be059bbe7d39401dc`

- 442 映像 SHA-256 `dfa3efb487e4c74d09b3e9cf97b58140694b4460eac7627080ceae261cd791ba`
- mglru-ringd-cold0 符合序列 `693d9314f4cc84766b8093f391378513b2509b77fd37355df0244df073ca29e0`
- mglru-ringd-cold1 符合序列 `4c6698617a2826b6774857c690eb2399d249168738d404486c854243d6f3dd10`

### 443–444 · 讓政策程序提前得知待處理提名已失效

已提交而尚未被核心取走的批次，若登記範圍內發生映射失效，現在可透過 poll 的 POLLPRI 或 select 的 exceptfds 收到提示。已進入執行階段的批次會抑制此提示，避免自身解除映射也觸發取消。一般讀取與完成記帳維持第 432 組的規則。收到提示與核心取走批次可能同時發生。程序仍須依 CANCEL 結果和唯一的 DONE 結算。

第 443 組兩次開機各通過 21 項核心測試。以真實 notifier 回呼函式注入範圍，檢查登記區間之間的空隙不觸發事件，重疊時收到優先喚醒、沒有新增完成事件，取消後才得到一筆完成。另驗證執行中的遮罩和撤銷優先順序。

- 443 映像 SHA-256 `8af7839dea534e867c189564868a0639008993d25a6df79bd0c80f4f34f67ffd`，符合序列 `680d05565b9aa171e231b0762c3fe24c3b085eb1c3623123592f5d2297cabb1d`

- 443 映像 SHA-256 `8af7839dea534e867c189564868a0639008993d25a6df79bd0c80f4f34f67ffd`，符合序列 `ff525f86667e3508a68816090d4623d542b768afcbf73d45e5b33c697da7252a`

第 444 組以一般測試映像跑共享環、工作程序內的配額回收兩方向和獨立常駐程序兩方向，共五次開機均通過。這些既有程式未要求 exceptfds。仍待使用者端實際監聽提示並重新取樣。

- 444 映像 SHA-256 `ad966e622f8b64019f172b7239d05fbaf2cff8c072d3a9560c9b14255495a29f`
- mglru-max-cold0 符合序列 `9b5506c25e342131e5d021dfb023fc465e16c338ad957d39090ce1162a2f0c6c`
- mglru-max-cold1 符合序列 `7025edb10e9136b1dce1bfe217b2a8b8e3f90cbc501314a0c8cfa800998ac843`
- mglru-ring 符合序列 `ded6a1502a600041e78a8065e13b7dc39f7f984d23e5ccb3e695ff4858407619`
- mglru-ringd-cold0 符合序列 `a4e59dcbab729941d287e38a4a3c472f2cffa8f79cfed648cb7cff1478b025e2`
- mglru-ringd-cold1 符合序列 `499c8a28d7182f798fca4ea7543cc6d3dad5de9081659f55b51b525d4522fabe`

### 445–447 · 僅授權匿名區間與交換快取再提名

UP_PRE_MGLRU_ENABLE_ANON 允許擁有者只登記私有匿名區間。原本的 ENABLE 仍需要兩個區間。啟用後，範圍固定，不能再追加檔案區間。匿名模式的檔案列長度為零，取樣不必走訪第二段頁表。權限、記憶體群組與節點限制維持不變。

第 445 組兩次開機各通過 22 項共享環核心測試。測試執行緒使用自己的實際匿名映射與預建的核心測試物件，檢查錯誤啟用模式、單列清單及上次留下的檔案提名資格已清除。測試未以根記憶體群組跳過正式啟用限制。

- 445 映像 SHA-256 `de7ec7145a22fb802d25c93bf7a79e2dd35f9bf153baf2a6a0c485795bfd0bd9`，符合序列 `8c085d18745557733c1a98b6dd6f4d305a20a9a19b4ba2f40be9b8e00dff4a30`

- 445 映像 SHA-256 `de7ec7145a22fb802d25c93bf7a79e2dd35f9bf153baf2a6a0c485795bfd0bd9`，符合序列 `de5d0aa62adee1f662d63a50417533bf2b7a4b86e655845694f843a9c31a7d4c`

第 446 組兩個客體均在啟用交換裝置後跑八次，每個客體 pswpout 和 pswpin 各增加八。測試以 REFRESH 取樣，模擬一筆已由核心取得的單頁命令，實際執行解除映射、MMU notifier、交換寫入與完成發布。移除額外引用後，從 SQ 送出 DRAIN，第一次 DONE 回報釋放一頁且沒有再次寫出。重送得到 ESTALE 且實收為零。每次都保留交換頁表項目，確認快取已清空後逐位元組比對讀回的 4,096 位元組。這裡沒有執行真正的配額壓力、ARM_SWAP 註冊或獨立政策程序。

- 446 映像 SHA-256 `de7ec7145a22fb802d25c93bf7a79e2dd35f9bf153baf2a6a0c485795bfd0bd9`，符合序列 `4d51c034d9f375246580ac9b219180943d1bb0a37cf30e092dd774b37ccfa254`
- 446 映像 SHA-256 `de7ec7145a22fb802d25c93bf7a79e2dd35f9bf153baf2a6a0c485795bfd0bd9`，符合序列 `e20dfa859734344c5755eff09c91029d7f66c04b7571fa15f75e8f3a650bcdc9`

第 447 組一般映像回歸原有雙區間的逐頁取樣、共享環、配額回收兩方向與獨立政策程序兩方向，六個案例通過。同步設定時仍有 AppArmor Kconfig 第 120 行的既有警告，重新建置沒有新警告。停用實驗介面時另以 olddefconfig 確認設定，mm/vmscan.o 在 -Werror 下編譯成功。

- 447 映像 SHA-256 `d7892806726233e890befdc7c70974c6061b203cccf1d871afa9d13f40e138e4`
- mglru-epoch 符合序列 `efc4f9263ec54049de7d26f796a028be2e5426ca2ec3233ee4e5df06c93878cb`
- mglru-max-cold0 符合序列 `8d2cb1f2d2f1f6c27b10396cffd3845a257a6f1653c5f06c94b2a1d94e502c9c`
- mglru-max-cold1 符合序列 `a9ffb06df1784858a4767a67207daea19e9fc94cdae227b84b34e2db46478ab0`
- mglru-ring 符合序列 `be50760bc2d0b23e78a47b6d2d68b3b531423f4e9da4722718aeed2f9b7152de`
- mglru-ringd-cold0 符合序列 `25b8da535b4b1d94657bcacf1f97768509a0bd7777c19f2b9cbf7819a4b54220`
- mglru-ringd-cold1 符合序列 `020ea4dbe4dca1525957d9268ba1cf9e3256c419701c84f6c536c3d217ca09af`

### 448–450 · 成對測試的映像開機檢查

另建兩份定時測量用的核心。保留原偵錯設定，另用 guest-bench.config 同時關閉兩邊的鎖偵錯及 ftrace。自基底與片段重新產生的兩份設定逐一比對原建置設定，位元組相同。兩邊同為 GCC 15.2.0、HZ 250、兩個 vCPU 和 768 MiB。原生樹為未修改 Linux 7.0.14，實驗樹含發行版差異和自訂介面。設定差異包含 MMU notifier、interval tree、ACPI 平台設定及編譯器選項，日後須加入實驗樹保留核心 MGLRU 的對照。

第 448 組使用原生樹，第 449 組使用實驗樹，兩者開機時均維持核心 MGLRU 0x0007，執行相同的探測程式。兩邊精確事件都無法開啟，各有兩個軟體樣本，沒有可用的資料位址。此處未執行頁面置換效能比較。

- 448 映像 SHA-256 `cfe8f5eaa338770b1b181f4d55c3aa3457752d9861801c2861c521b6ad6ee3b4`，符合序列 `634319bd208407751872ce4e4d84547f8bf420d8524741575e09e99020f0075d`
- 449 映像 SHA-256 `b1e36028481554c5cc523b3ca4adb76c707cacbf16140e0412c06ac2bcbc62a1`，符合序列 `456c53f883529cc1d37c888a9cb520ecca7bf5cc3a67420c6218cec6a35474a3`

第 450 組在第 449 組映像關閉核心 MGLRU，開啟使用者空間政策。共享環、兩方向獨立程序各一次均符合原本的核對條件。

- 450 映像 SHA-256 `b1e36028481554c5cc523b3ca4adb76c707cacbf16140e0412c06ac2bcbc62a1`
- mglru-ring 符合序列 `23cd00eac37ca004ed27d488dae3b7ba5d680cb908fa83d55dd4a8075923a654`
- mglru-ringd-cold0 符合序列 `5764376852a2289bc5b8b0773c3912c7f6f9ba8a5dec4eb0fcb1834906a85ddb`
- mglru-ringd-cold1 符合序列 `5ae4b953217d8fdf58fcb076e2d53dcedd431395bb4e378d2765742d212367fb`

### 451–452 · 依登記頁數配置兩份核心快照

舊版每個環都分配兩份最大容量的快照。現在根據不可變的登記長度分配，兩列位址連續存放，後接兩列狀態。檔案頁的邏輯編號仍從 8,192 起算。CQ、SQ、獨立 EPOCH 的版面和使用者程式不變。小區間在上次重置量優化後，這次也縮小了配置容量。

第 451 組在 4 KiB 基頁的 x86-64 客體開機兩次，每次通過 23 項核心測試。舊值按原有兩份結構的大小逐份向上取整，新值以測試中的 get_vm_area_size 核對。僅計核心內兩份私有快照，不含虛擬保護頁、分配器額外成本、共享環或常駐程序。

| 登記頁數，匿名與檔案 | 原有配置 | 新配置 |
|---|---|---|
| 1、0 | 328 KiB | 8 KiB |
| 3、14 | 328 KiB | 8 KiB |
| 256、256 | 328 KiB | 16 KiB |
| 8,192、8,192 | 328 KiB | 328 KiB |

測試另核對奇數邊界的位址對齊、跨列索引、空檔案列、最大編號及超界查詢。該容量差額不能直接換算成執行時間或程序 RSS。

- 451 映像 SHA-256 `25d8ef6fa05a1c606c0d467733556145b6bea64c37cfb5b294a2ede27609074f`，符合序列 `4c967acf36b0fdd7e00979b4fc8bf0a7cc1d850d402208889cc2c86ba70793ae`

- 451 映像 SHA-256 `25d8ef6fa05a1c606c0d467733556145b6bea64c37cfb5b294a2ede27609074f`，符合序列 `fe9b7a7905854a76edc0e3da22b3ca524be59d6e30e7f31e7c0eb3d4f47e7964`

第 452 組兩次開機合計完成 16 次真實換出、共享環再提名、重送拒絕及整頁讀回。

- 452 映像 SHA-256 `25d8ef6fa05a1c606c0d467733556145b6bea64c37cfb5b294a2ede27609074f`，符合序列 `4287ecf7d3f3f3f1a2ecd60af0ed46978ad3e789b56e6023d2dfb1c2c2a98f4b`
- 452 映像 SHA-256 `25d8ef6fa05a1c606c0d467733556145b6bea64c37cfb5b294a2ede27609074f`，符合序列 `4f37b4f544aaa0957065b102bdac5f4d7f52c9ea6cc88ab2866421c7a697d821`

第 453 組一般映像回歸逐頁取樣、共享環、兩方向主動檔案回收、兩方向單次配額及兩方向常駐程序共八例，全部符合。

- 453 映像 SHA-256 `1adbf4bd9fd43a00181408b0e58410ea925eb8ac7743bb92135c608e84821bea`
- mglru-epoch 符合序列 `b11e22ffc85f6b868d6b5f4b3a0c3c127f0e712ef8f7dc6b602f6269d49dc955`
- mglru-file-cold0 符合序列 `36340a531c7b66b3d91bcfdbeb5b0acf73d993848b0f8863af95c8ca98481a91`
- mglru-file-cold1 符合序列 `434f2e5dd1be44104f625e3bfe439c1c111e1365adb9097d420c90a7c33b21b3`
- mglru-max-cold0 符合序列 `cd31b09705b0aef0190285175627e38b34f569526a6bc2fb04794bbad6afe8ed`
- mglru-max-cold1 符合序列 `2066ee1b4c4b67e3cb8bafaa0b0d9e3f988806293ee14e3cf1427ddfd3dd3c0c`
- mglru-ring 符合序列 `33b98294b4ea044927dc804c308c3166c4ad29ce14f12dd21b21a5ac4a59aef0`
- mglru-ringd-cold0 符合序列 `a03debd7aeb36203fe73169a8b1edfcb67f38d519f7ed852120e66d5efd6de8a`
- mglru-ringd-cold1 符合序列 `5d162b354bc6b244fa0fc1709aeae0d59f23966c2af8dd403e532cebacac2cc4`

### 454–456 · 單頁輪替、索引回繞、換出及讀回

第 451–452 組的單頁測試從最大範圍縮成單頁時只重新配置下一份快照，僅取樣一次。正式路徑在開環時即依固定範圍建立相同大小的兩份。第 454 組讓測試兩份大小一致，連續完成三輪取樣。第一次發布從 U32_MAX − 1 開始，END 落在佇列首格。失效中重試得到 EAGAIN，尾端與已發布快照均未前進。之後兩輪 young 先清除再出現，交換後前一份快照均保留舊值。兩次開機各通過 23 項。

- 454 映像 SHA-256 `818f1e52c27736857fd95d76a12c6a53a3c9c2da623fe0ec779947f0c79077c4`，符合序列 `f0bf97d72e0c389adf27498ebb20470558f3411049733af02ed6db5b372bf9f5`

- 454 映像 SHA-256 `818f1e52c27736857fd95d76a12c6a53a3c9c2da623fe0ec779947f0c79077c4`，符合序列 `2868dbe14bb9bfe709d40ab76ce955422f1ece9128edc69138b6a146d011fd3c`

第 455 組再執行 16 次交換測試。每次清除交換快取後重新取樣，確認只見交換狀態且位址欄為零。完整讀回再取樣，確認頁面重新存在且上一份仍保留交換狀態。

- 455 映像 SHA-256 `818f1e52c27736857fd95d76a12c6a53a3c9c2da623fe0ec779947f0c79077c4`，符合序列 `3e3dfdb170ad44413acf5750af39272b22c8c89523664e8c62a611411b1ce85e`
- 455 映像 SHA-256 `818f1e52c27736857fd95d76a12c6a53a3c9c2da623fe0ec779947f0c79077c4`，符合序列 `7fa6acb462b56095f865f7484197825661d9e154ee02e4e4ab362c6e7f601200`

第 456 組改用關閉鎖偵錯與 ftrace 的映像。共享環與冷區在後半部的測試通過，冷區在前半部時第二輪只觀察到 0 個 young，尚未施壓就拒絕。第 457–462 組依次重用第 456、450、450、456、456、450 組的核心和各方向 initramfs，換用新的空白交換磁碟。第 458 組在舊版固定容量的核心也觀察到第二輪只有 74 個 young，其餘 11 次開機通過。延長計時器週期至 250 毫秒仍無法排除啟動時序的干擾。下階段檢查首次取樣的喚醒來源與實際間隔。

- 456 映像 SHA-256 `64d97ceb0650365249194fdd988ccbc247d3920786dd05b4e82ba7bd491b692a`
- mglru-ring 符合序列 `ffc149d511c07600e32e3e98f61752f9ee3fe787307a09a4ba7a336e3b0a5c3a`
- mglru-ringd-cold0 失敗序列 `25d53cc7dd93e563c1951bb45e7ad147f3c7e6d11ed3fef0fe9514e74f0d6097`
- mglru-ringd-cold1 符合序列 `a82774fee88d8a297f93f43c50be2d1d21bb5b677edf3d54c3193e25677252c2`

- 457 映像 SHA-256 `64d97ceb0650365249194fdd988ccbc247d3920786dd05b4e82ba7bd491b692a`
- mglru-ringd-cold0 符合序列 `a781a385a604b60e28595d7bae1f105802ee685620b5f4e7ea634eb1cbf049fa`
- mglru-ringd-cold1 符合序列 `55d1d25832f101a5b6f09e904ac3567cacc5fdfd5802fe6d1296df7043a92369`

- 458 映像 SHA-256 `b1e36028481554c5cc523b3ca4adb76c707cacbf16140e0412c06ac2bcbc62a1`
- mglru-ringd-cold0 符合序列 `132b468f3d72d6648e7506791afb9964b96cad1d7ab25306e8aeae7651290309`
- mglru-ringd-cold1 失敗序列 `50cd86b6bcc70b61d655cf32e930fd1cc12ed5bd3c18129d560ad3180c66f554`

- 459 映像 SHA-256 `b1e36028481554c5cc523b3ca4adb76c707cacbf16140e0412c06ac2bcbc62a1`
- mglru-ringd-cold0 符合序列 `08417c114fc9b88f236b0bd43b5508e791352d1bb34c783aa27fe8c9cb3ec23a`
- mglru-ringd-cold1 符合序列 `5ab599e7c753a467710f73a1f5110297a37e841f7c35609fe77c0efeeff599f9`

- 460 映像 SHA-256 `64d97ceb0650365249194fdd988ccbc247d3920786dd05b4e82ba7bd491b692a`
- mglru-ringd-cold0 符合序列 `5fd4ac6c0d5484928cdfedd5b4078ff183a7c74232980f140532befc556dd9b2`
- mglru-ringd-cold1 符合序列 `197ef79e14b4e7a09dc1acf65c597b0f095aa05bcb495de92d56175ff4cee536`

- 461 映像 SHA-256 `64d97ceb0650365249194fdd988ccbc247d3920786dd05b4e82ba7bd491b692a`
- mglru-ringd-cold0 符合序列 `165725bd83ed2588a7197af3d1add3857a1ca70c0265eb3c90ee55a80d86bec6`
- mglru-ringd-cold1 符合序列 `752cbd50e4d143b5ba4db1e1bc7a3375a020e9146e043043d1aca3554aa105f8`

- 462 映像 SHA-256 `b1e36028481554c5cc523b3ca4adb76c707cacbf16140e0412c06ac2bcbc62a1`
- mglru-ringd-cold0 符合序列 `64d796dd903e57830acbf0e38e299b3bde5902328b99563586b63c8f5df885ea`
- mglru-ringd-cold1 符合序列 `b7a45bb61cb3b9177e54a6da4cbb496c437c8d674232c17b7bcb2a632a2a3dfd`

### 463 · 匿名單區間的錯誤碼對照

第一版客體程式在同時登記兩個區間後提出 ENABLE_ANON。核心正確拒絕，回傳 EXDEV。測試只接受 EINVAL 或 EBUSY，因而停止。本次尚未進入通知與取消的檢查。

- 463 映像 SHA-256 `1adbf4bd9fd43a00181408b0e58410ea925eb8ac7743bb92135c608e84821bea`，失敗序列 `35f9bc246e67ab1489faaf3607ee09ea72bf9c15bf2a48713a48f0a4698e1860`

### 464–479 · 啟動時連續觸發兩次取樣

擁有者開環之後才 fork 與 exec。fork 複製可寫的私有映射時可觸發 MMU_NOTIFY_PROTECTION_PAGE。舊版 poll 在消費者要求第一份清單之前就可能送出可讀提示，讓第一次取樣與 daemon 原先安排的即時計時器接連觸發。這種情況下，增大週期仍無法保證兩個樣本間有足夠時間重讀熱區。

第 464–479 組暫時在核心記錄第一次取得取樣鎖時的單調時間、初次清單之前是否見過可讀提示，以及前後兩輪的映射變更計數差。在第二次清單發布後計算間隔，才印出一行摘要。兩側均使用第 456 組相同方向的 initramfs 和 250 毫秒參數，保持相同的客體設定與診斷輸出層級。這是從第一次取樣開始到第二次發布後的經過時間，包含頁表走訪，沒有直接量測使用者重讀完成的時間。

| 組別 | 開機數 | 初次取樣前可讀 | 初次取樣前變更 | 兩次之間變更 | 間隔範圍 | 中位數 |
|---|---|---|---|---|---|---|
| 464–471，原始行為 | 16 | 16 次 | 每次 1 | 全為 0 | 1.506–3.910 ms | 3.6055 ms |
| 472–479，首次請求後才提示 | 16 | 0 次 | 每次 1 | 全為 0 | 248.097–252.242 ms | 248.142 ms |

診斷版的 32 次負載檢查都通過，仍能在舊版看到很短的取樣間隔。這項測量辨認出啟動干擾來源，無法逐一還原先前每次失敗的排程。臨時量測程式未納入正式核心。

- 464 映像 SHA-256 `11f6fe1f4371e079b734c77c3011accabbce62104e1cf8602a39ae533b406e79`
- mglru-ringd-cold0 符合序列 `462412214b0ae875c0847915491a7b904a86086049f0d6af45ac498c475da42a`
- mglru-ringd-cold1 符合序列 `c6b7aa4c3d218b9a6da7f49d990d02638b611f86864e33b05fc704fbca5ab793`

- 465 映像 SHA-256 `11f6fe1f4371e079b734c77c3011accabbce62104e1cf8602a39ae533b406e79`
- mglru-ringd-cold0 符合序列 `407901a560b39299a8fa6c4a78728af0715f973e7f3a2bc9ce135c0b4ca0c0ab`
- mglru-ringd-cold1 符合序列 `e5abb59ca644b79ffe850f864ea33cce487f1f22154cecab723c4db35b82781d`

- 466 映像 SHA-256 `11f6fe1f4371e079b734c77c3011accabbce62104e1cf8602a39ae533b406e79`
- mglru-ringd-cold0 符合序列 `1b4736f4a721041e68efbff85d6fb3563fc319a34831fec7c5c8793fcd72f374`
- mglru-ringd-cold1 符合序列 `b43f54aeb30e4ac6ae98bf8207e7203b79e62bfa4e222768de3077231982a267`

- 467 映像 SHA-256 `11f6fe1f4371e079b734c77c3011accabbce62104e1cf8602a39ae533b406e79`
- mglru-ringd-cold0 符合序列 `0c3761c29d3e978c1991a549bb9db2479d9ce994a0c5805a93547bc55bc77aa1`
- mglru-ringd-cold1 符合序列 `359cf8e78379e734e2745a62ac9e4f3a455b2ba382ed451c10b3fe313786d0b1`

- 468 映像 SHA-256 `11f6fe1f4371e079b734c77c3011accabbce62104e1cf8602a39ae533b406e79`
- mglru-ringd-cold0 符合序列 `18ba6a0d1f1d336312f0857df2ebb780039c03d8904349361660797a176549ce`
- mglru-ringd-cold1 符合序列 `44e927193c25be38f1790fcfd02e8a0cc18625b8943495f4161c6ffa395e22d8`

- 469 映像 SHA-256 `11f6fe1f4371e079b734c77c3011accabbce62104e1cf8602a39ae533b406e79`
- mglru-ringd-cold0 符合序列 `f3138f21aa187ac168b062e7f960472ab6e40142ea98b0886f807a7136e62507`
- mglru-ringd-cold1 符合序列 `6db258dbaf85e83b5136050d2a0807f0cfee956669a16c6ee91402d284ebc26b`

- 470 映像 SHA-256 `11f6fe1f4371e079b734c77c3011accabbce62104e1cf8602a39ae533b406e79`
- mglru-ringd-cold0 符合序列 `c62b4f76dcc4837ed45535ba3cf470f3c15fb224bc27dd1d73d678e9b2b00c74`
- mglru-ringd-cold1 符合序列 `4aeefbe2ab135d106f557d4285543546378429bdfd31a255c82e21edf3f1d2e2`

- 471 映像 SHA-256 `11f6fe1f4371e079b734c77c3011accabbce62104e1cf8602a39ae533b406e79`
- mglru-ringd-cold0 符合序列 `cec871886b7f6b19524fd50331349bcac3d5332c5aa58cee0794ca253cbfa136`
- mglru-ringd-cold1 符合序列 `8078afbfed5fa8ec8e46e89b72cb01cad126f5406f6c7fa1fc47e15a6b24f0e8`

- 472 映像 SHA-256 `8a509f85dee023a2731c4154e551ae34324cb20101fcbf24207a7a1cdfca02c7`
- mglru-ringd-cold0 符合序列 `fa5e6fcdc62a0d675e5aaae09debb0988baa142a3e7a43b46972549e1a6a535e`
- mglru-ringd-cold1 符合序列 `3165f7ea38e0539620ec5fc7cc23583260c401cdcf5a142b9c5a6ea318894db7`

- 473 映像 SHA-256 `8a509f85dee023a2731c4154e551ae34324cb20101fcbf24207a7a1cdfca02c7`
- mglru-ringd-cold0 符合序列 `1e2f62e0540a25c466ad825c929c42b38f3bd6d46644734f191dab6cf907413b`
- mglru-ringd-cold1 符合序列 `d61825e188ca496ec427ab1be6d92362e6cd25d0abf497a3f5c3bf6544b59ba8`

- 474 映像 SHA-256 `8a509f85dee023a2731c4154e551ae34324cb20101fcbf24207a7a1cdfca02c7`
- mglru-ringd-cold0 符合序列 `a89385cf4bf9aaca7987b03b19d7455bd74a38cfc1aadbd3a266375924e6e2eb`
- mglru-ringd-cold1 符合序列 `358f91e2dd400c2b64159967318d9e3b26e9aaeefb5b8822a05ecd658f11d658`

- 475 映像 SHA-256 `8a509f85dee023a2731c4154e551ae34324cb20101fcbf24207a7a1cdfca02c7`
- mglru-ringd-cold0 符合序列 `b1d49d5a478302f81cca68ff9182a9610b22ec1dacbaec8aefd51e43f1e43056`
- mglru-ringd-cold1 符合序列 `cc75f554110deeb709e575394ae2b3acf9d302eb12692fc702a79b1a489c9a28`

- 476 映像 SHA-256 `8a509f85dee023a2731c4154e551ae34324cb20101fcbf24207a7a1cdfca02c7`
- mglru-ringd-cold0 符合序列 `8d3da9ac66188d8b147804ae14577284374dcd7790b2e37ad6646cfff50b9c88`
- mglru-ringd-cold1 符合序列 `032793b8dc934eb6f129dfd35f367a7f68a9ee3692a63ab1c7cc48451d4bce0f`

- 477 映像 SHA-256 `8a509f85dee023a2731c4154e551ae34324cb20101fcbf24207a7a1cdfca02c7`
- mglru-ringd-cold0 符合序列 `5cec5ba37d4e62792748969cdae2b258303ed81a582231480446256ed63c12f4`
- mglru-ringd-cold1 符合序列 `90f967efa1dbe61044f89335f8b9e0583d267fdaf04bdc9a2767645d0a21858f`

- 478 映像 SHA-256 `8a509f85dee023a2731c4154e551ae34324cb20101fcbf24207a7a1cdfca02c7`
- mglru-ringd-cold0 符合序列 `50baec77eeac07a105960e5495be8c2612bd791b0747f4543a5a028681f3c065`
- mglru-ringd-cold1 符合序列 `4edc0e73e538fa17304322d31120edbc73126bebb46d397240e940d41619cb39`

- 479 映像 SHA-256 `8a509f85dee023a2731c4154e551ae34324cb20101fcbf24207a7a1cdfca02c7`
- mglru-ringd-cold0 符合序列 `3f8c3f2fdb449fe9b6961e29387f95c23770cc572b805c29def51e2fcd575e8c`
- mglru-ringd-cold1 符合序列 `ac8ca8826ad85eafd7a0727c5e9ab5427227406dd46985d8aba7bd97789ec592`

### 480–488 · 移除臨時量測後的回歸

第 480 組兩次開機各通過 24 項核心測試。第一份清單請求之前無空佇列提示，發生撤權仍立即報告。若初次請求碰上失效中的範圍而得到 EAGAIN，已發生的變更仍可用來提示重試。

- 480 映像 SHA-256 `efaf11658dc48d77d8555bb84b99c763aa8bd60d126309148da08525a511de44`，符合序列 `29bcb5a2e34e2b6a499e9ad540757767bebaa68d5baf0b219d80db6f01adfe50`

- 480 映像 SHA-256 `efaf11658dc48d77d8555bb84b99c763aa8bd60d126309148da08525a511de44`，符合序列 `b852bfac7fc2456a47db25e993a1d438dea1e903fa4c7dd4883cc8eaa93be81e`

第 481–488 組用不含臨時診斷程式的映像重新啟動 16 次，沿用相同的兩方向 initramfs。不再要求開環時刻的變更提前觸發取樣。每次皆觀察到 512、128、128、128 個 young，合計 32 波實收 1,024 個冷檔案頁，沒有誤收熱頁或匿名頁。這不保證在其他負載或排程下永遠不會漏樣。

- 481 映像 SHA-256 `20b77fb7473c86aa23492112f4f6b9174e87f5d21b4cdc6b607a499676ca2331`
- mglru-ringd-cold0 符合序列 `3a6e47cf9a2857611ec6901d9cb6dd2bbc7b5acde0bf2c141156b88bbcddd671`
- mglru-ringd-cold1 符合序列 `894cfcab6f830bdb67d865d6aea26aa6199b5c182ac12c79dd97c7685c88e047`

- 482 映像 SHA-256 `20b77fb7473c86aa23492112f4f6b9174e87f5d21b4cdc6b607a499676ca2331`
- mglru-ringd-cold0 符合序列 `8545fb2d2360fe0cbd44578f234a181091546ee14c1e21df34bf850aed3dec93`
- mglru-ringd-cold1 符合序列 `622086927c1158be8389327b2eb61e35f0dc1850399c45b3fd93a8d2456662b6`

- 483 映像 SHA-256 `20b77fb7473c86aa23492112f4f6b9174e87f5d21b4cdc6b607a499676ca2331`
- mglru-ringd-cold0 符合序列 `161560b47e604b16fc8552b621b5be02aa746ea39ce8aa797498f27766dac2aa`
- mglru-ringd-cold1 符合序列 `b4c2486c3f21ed90674b85bb8b5eeca242541edaf86ee093d7489486a6ee9c95`

- 484 映像 SHA-256 `20b77fb7473c86aa23492112f4f6b9174e87f5d21b4cdc6b607a499676ca2331`
- mglru-ringd-cold0 符合序列 `7d67aefc8a433d45cf3980b3d35464b1bdd5bb261ff1aa797a80a416b94d8493`
- mglru-ringd-cold1 符合序列 `01bb23864ff75625adcaeb6f2067ecbb5e6c1cd9ecdf313f1e130307ca35c813`

- 485 映像 SHA-256 `20b77fb7473c86aa23492112f4f6b9174e87f5d21b4cdc6b607a499676ca2331`
- mglru-ringd-cold0 符合序列 `d6bc16168f3c25784cdc3ec19c2a065132ab185d50d9f9bf576463fc07411b51`
- mglru-ringd-cold1 符合序列 `2b1e491f766348f0cab22b46665ede3ded4d672a928c464315217e7f0d0caee7`

- 486 映像 SHA-256 `20b77fb7473c86aa23492112f4f6b9174e87f5d21b4cdc6b607a499676ca2331`
- mglru-ringd-cold0 符合序列 `9b5b7bc5b58a160008841a15544afe60bc2285961a9ead6bcb74a46e8884e72a`
- mglru-ringd-cold1 符合序列 `345db939624e66620a8accc1e81848b9bb0ea1c625656cf09e7bb09a09e804ae`

- 487 映像 SHA-256 `20b77fb7473c86aa23492112f4f6b9174e87f5d21b4cdc6b607a499676ca2331`
- mglru-ringd-cold0 符合序列 `c57879ab1208dcdfb304786b3de9890524ab70873a3cb3df9134c9d779632518`
- mglru-ringd-cold1 符合序列 `e670bb8796d9ea51c5e1b2a01a85264d7480e71cea65e54d89beb6a0e6c3f4ad`

- 488 映像 SHA-256 `20b77fb7473c86aa23492112f4f6b9174e87f5d21b4cdc6b607a499676ca2331`
- mglru-ringd-cold0 符合序列 `85c6c915c87ac15ee218b55f8a4f6f054d334716159e1e741641c627d4ccd8ce`
- mglru-ringd-cold1 符合序列 `71e4dfa089d63529b7f84d9fae34b318aa76f09e5d9a0cb61fb76578a1f5370f`

### 489–490 · 使用者程式只登記匿名頁與取消過期待選批次

第 463 組把雙區間衝突的錯誤碼判錯。修正為要求 EXDEV 後，兩個映像分別在開啟和關閉鎖偵錯的客體重跑。根群組、錯誤的區間、非擁有者、重複啟用及啟用後追加檔案區間均被拒絕。單次清單與共享環首輪各有 64 個匿名頁，沒有檔案頁。重讀第 3、27、58 號位置後，只有這三個位置再次呈現 young。

一次提名四頁，清除登記範圍外兩頁時沒有通知。清除範圍內未提名的第 60、61 號位置時，select 只有 exceptfds 就緒，poll 只有 POLLPRI，四個提名頁都還在。取消後只有一筆 ECANCELED，第二次取消回傳 ENOENT。刷新後刪除兩筆，重新提名和取消成功。撤權後觀察到 HUP 與 ERR。剩餘 62 頁內容正確，配額事件、OOM、實收均為零。這兩組只測授權、通知和取消，沒有觸發匿名回收。

兩個執行檔皆以 C11 靜態嚴格編譯重建並逐位元組比對。獨立驗證器對每份序列分別拒絕 47 個反例，包括逐筆移除或重複、篡改計數、改動通知位元及插入核心警告。

- 489 映像 SHA-256 `0149bbe9610e2684fa0b6e5007eebbbe8121567e326d2a35a50fd47c71aab153`，符合序列 `1d86f80e2bb80db1bf2da9001564f6d80bb336e72b7a5e0dd0abe44c5ff2ef1f`
- 490 映像 SHA-256 `20b77fb7473c86aa23492112f4f6b9174e87f5d21b4cdc6b607a499676ca2331`，符合序列 `c1164c986bddc4d7eb25972b711ce986e4ab6ed5b0f98055fdd7af4466426edb`

### 491 · 常駐程序的匿名交換、再提名與背景模式

AGY-60 增加 --mode anon 與 --mode bg，預設仍為檔案配額回收。匿名模式可用 --drain-ms 指定寫出後的再次提名時點。以第二次實際送出的順序解析實收位圖，等待期間不刷新清單。背景模式只選未標為 active 的合格檔案頁。

一般編譯及 ASan／UBSan 各通過環函式庫 3,143 項、常駐程序 503 項、舊版政策程序 425 項與世代模型 22,630 項。另通過 126 個 Python 測試、三個非法參數與三個實際描述符邊界對照。第 491 組用新程式重跑原有兩方向，兩次各實收 64 個冷檔案頁。這次只在線上驗證預設模式。兩個新模式的離線事件由測試模型產生，仍須先跑實際匿名配額或背景壓力才能判斷效果。

- 491 映像 SHA-256 `0149bbe9610e2684fa0b6e5007eebbbe8121567e326d2a35a50fd47c71aab153`
- mglru-ringd-cold0 符合序列 `0dba5aaea90e7effad6716d35e43dd884be5ccd4a071d74aa339efd1081c43c0`
- mglru-ringd-cold1 符合序列 `cf7c150d3068f1d5ef52136ed70a2fb5ff86f82ae871d8e6006c5aaf1ad4e1b4`

### 492–493 · 配對基準初次試跑

第 492 組因兩個 C 編譯警告中止。第 493 組在仍有字串截斷警告時以單一靜態執行檔做診斷。未修改核心及實驗核心的原生 MGLRU 都移除 107 個冷檔案頁。使用者模式的逐頁駐留和常駐程序都記錄 128 頁，群組的即時 pgsteal_direct 只增加 96，且程式在子程序回報就緒前就檢查群組，隔離判定失敗。三次都能完整讀回，這批資料不可用於比較效能。核心記帳早於 DONE，但 memory.stat 讀取時可能還未彙總所有 CPU 的增量。尚須分開測量延後值。

### 494–495、497–498、500 · 背景匿名提名與同輪掃描額度

新增 UP_RING_ARM_BG_SWAP。只有相同記憶體群組、相同節點的 kswapd 能取用。整批必須放得進本輪非活躍匿名頁的掃描額度。檔案與活躍匿名頁額度都不能借用。沿用既有權限、交換餘量、頁表身分與近期存取複查。寫出、當次實收與後續 DRAIN 各自記錄。

第 494 組兩次各通過 27 項核心測試。第 495 組兩次共 16 次交換快取讀回。審查發現迴圈前先扣掉整份非活躍匿名額度會跳過同輪的活躍匿名掃描。當額度較大時又可能在第一次比例檢查前多掃一批。

- 494 映像 SHA-256 `3467610b56b92c8a43ff229a81475e846716e2d41ed4ee33d7da51e73423b39d`，符合序列 `8cfb59468aa8169b6bf1cdea2b6b77b56c664f1928200c67aacb89b31230ecd3`

- 494 映像 SHA-256 `3467610b56b92c8a43ff229a81475e846716e2d41ed4ee33d7da51e73423b39d`，符合序列 `77b8b64223c615f558ac614ac3a4a433b17b70162f7836bef209b938f3c2496f`
- 495 映像 SHA-256 `3467610b56b92c8a43ff229a81475e846716e2d41ed4ee33d7da51e73423b39d`，符合序列 `ee4a34c2caa61c5cd253eccb2368c12efde78e29ede7b1e5d12cc892e9502b79`
- 495 映像 SHA-256 `3467610b56b92c8a43ff229a81475e846716e2d41ed4ee33d7da51e73423b39d`，符合序列 `f59504b16f5b39acd426faff0236a03c08768fc9622dd0a1f3d40d9287738be7`

改成保留迴圈入口及原始目標，只在對應清單第一批扣除實際交給 LRU 檢查的數量。掃過 7 頁時，原本 32 頁的一批只餘 25 頁交給原生路徑。下一批及其他清單不扣。第 497 組兩次各 28 項通過，涵蓋類別、額度 31 與 32 的邊界、取消、掃描扣抵與模擬寫出後的再提名資格。第 498 組再驗 16 次真實交換和讀回，核心測試仍以模擬的已接手狀態起步。第 500 組兩方向檔案直接配額與共享環回歸都通過。背景匿名頁的實際壓力仍待驗證。

- 497 映像 SHA-256 `ac73d168becf2ee33c535cad56c8dff3c563080371cff5e507e5a11ff5224de1`，符合序列 `5a1418be549925337b2a84748ff1dd3e7d38ec01855e4d07caad745365575c36`

- 497 映像 SHA-256 `ac73d168becf2ee33c535cad56c8dff3c563080371cff5e507e5a11ff5224de1`，符合序列 `4230d9b4b56d3e7abab10bdd870b140e4ff0adb802c6e983ec7eda7390aab631`
- 498 映像 SHA-256 `ac73d168becf2ee33c535cad56c8dff3c563080371cff5e507e5a11ff5224de1`，符合序列 `9131c002678167e1581d7e9b1c33aa068aa468113acce8c88dd6dba544a315e7`
- 498 映像 SHA-256 `ac73d168becf2ee33c535cad56c8dff3c563080371cff5e507e5a11ff5224de1`，符合序列 `14533da4a6501e096506d1432ff5b7e17193cb67c65c0b4b2034f6b459fc6cee`

- 500 映像 SHA-256 `409c8201ac77c0562b6fdfbe05777911b61cee39df8d44c4806d2a7c0a5ebe72`
- mglru-ring 符合序列 `d58d053148641092f391a3326a99d3a795a4ce058a373d2a5685dad39f63d223`
- mglru-ringd-cold0 符合序列 `06a49c5732e13c3d483860609bc1adbc77f60cb2e2f8b296cc6fe6907e200c53`
- mglru-ringd-cold1 符合序列 `471b66fa629d40734ff5eb2bdadc1c2974891a30203715508cd773a19739ee71`

### 499 · 獨立常駐程序與背景檔案回收

AGY-62 在同一群組內準備 7,936 個未映射的檔案快取頁，再登記 256 個檔案頁與 256 個匿名頁。兩種方向先用 memory.max 觸發直接回收，各掃描並回收 58 頁。待處理的背景提名沒有被取用，最後各由常駐程序逾時取消一次。

第二輪由客體根群組調整水位。兩個方向各有 32 個提名冷檔案頁由 kswapd 移除。登記範圍內沒有其他頁被移除，逐頁讀回正確，直接掃描、直接回收、配額事件及 OOM 皆為零。群組背景掃描與實收各 3,430 頁，其中原生額外實收各 3,398 頁。這裡只驗證已提名的一批。實驗特別準備了大量未映射頁面，不能用這個比例推算其他工作集的政策覆蓋率。

初稿無法編譯，已修正結構暫值取址和登記欄位。嚴格 C11 靜態編譯通過，AGY-62a 獨立驗證器通過 32 個離線檢查與兩份實際開機序列。

- 499 mglru-bg-cold0 映像 SHA-256 `409c8201ac77c0562b6fdfbe05777911b61cee39df8d44c4806d2a7c0a5ebe72`，符合序列 `3e38729c24c39762bbb26de9030fcb367352f21f1eb8dd16cb1b9637e2d227b1`
- 499 mglru-bg-cold1 映像 SHA-256 `409c8201ac77c0562b6fdfbe05777911b61cee39df8d44c4806d2a7c0a5ebe72`，符合序列 `d5cf979fcb9fa45c7e492ed885453fa83bcef1a40683b2d1cc19b70195ffb277`

### 496、501–507 · 無關頁面被清除後的交換快取再提名

第 496、501 組在兩種冷熱配置各做兩次實際配額回收。每次提名 32 頁，核心提交 32 頁交換寫入，當次實收都是零。原生另回收檔案頁，後續 DRAIN 都收到 ESTALE。第 501 組方向 0 有七個待處理頁在二次核對前已離開快取，沒有計入政策實收。停用群組交換的兩次負對照都回傳 ENOSPC，沒有匿名頁換出。

原本任何登記範圍內的失效通知都會使整張收據失效。現在完成前仍逐筆核對解除映射次數。成功發布後，核心在同一把鎖下保存至多 32 個待處理位置。無關的 CLEAR 會使頁面清單失效，但通知結束後可以再次提交 DRAIN。任一待處理位置發生重疊，或收到其他類型的區間失效，整張收據都作廢。這項檢查持續到實際移除時。原本兩次頁表核對、獨占標記、交換項目、資料頁身分、引用與乾淨狀態檢查均保留。

第 502 組兩方向的 DRAIN 都不再回報 ESTALE，實際隔離和回收仍為零。測試按預期拒絕兩份結果。第 503 組兩次各 30 項核心測試通過，含交錯通知及跨頁失效。第 504 組連續 16 次真實交換測試，在收到完成紀錄後建立並清除相鄰匿名頁，仍能清除目標交換快取、保留交換頁表項目、拒絕重送及完整讀回。這個核心測試模擬已接手的請求，沒有由常駐程序啟動。

第 505、507 組分別使用初稿和交付版負載，透過臨時核心計數核對。四次各有 32 個交換項目符合且各僅一份交換引用，但具獨占標記的頁數都是零。四次都沒有實收，保留失敗。臨時計數已移除。第 506 組使用移除診斷後的映像，兩方向背景檔案回歸各實收指定 32 頁，原生額外回收分別為 1,831 和 3,398 頁。

- 496 mglru-swap-cold0 映像 SHA-256 `cb83d1118e04fc3d5f3209ee9de9bb1dda76009fd3810a81b1d1961e464d27f5`，符合序列 `24d7d61c86a715952d4bfb26910920c66c29fffb2d88f2ea4db9df03f082baf1`
- 496 mglru-swap-cold1 映像 SHA-256 `cb83d1118e04fc3d5f3209ee9de9bb1dda76009fd3810a81b1d1961e464d27f5`，符合序列 `4b1245545b5e48d5413f689b559fe16c10dbbd861ac2e3ccd1f2d49c3545adb3`
- 496 mglru-swap-noswap 映像 SHA-256 `cb83d1118e04fc3d5f3209ee9de9bb1dda76009fd3810a81b1d1961e464d27f5`，符合序列 `b46bc33ec554cdb0cbcc651af3918d9b9cccd01586684ab6b1b2bbbd55a41234`
- 501 mglru-swap-cold0 映像 SHA-256 `409c8201ac77c0562b6fdfbe05777911b61cee39df8d44c4806d2a7c0a5ebe72`，符合序列 `adbf1b429f95d2575a870ff47bf90b71659e6401af03224202a90f867bf9cd1f`
- 501 mglru-swap-cold1 映像 SHA-256 `409c8201ac77c0562b6fdfbe05777911b61cee39df8d44c4806d2a7c0a5ebe72`，符合序列 `64e393e72219b6e49f23e00df240c62d21cd895e3075d4281640aa53fcb800f2`
- 501 mglru-swap-noswap 映像 SHA-256 `409c8201ac77c0562b6fdfbe05777911b61cee39df8d44c4806d2a7c0a5ebe72`，符合序列 `a313bb038a170faea114ac87349939f48e073add9dd44176666c4206ebb55c0b`
- 502 mglru-swap-cold0 映像 SHA-256 `04ae875cb0542cf38ff0bd1cd4230a4b49c80a9da9d0dce4e54e75684cbe3cb5`，未通過序列 `667d5f1229f20d69e28f2043df66bb8468136316f337992e9ae9104540e0a704`
- 502 mglru-swap-cold1 映像 SHA-256 `04ae875cb0542cf38ff0bd1cd4230a4b49c80a9da9d0dce4e54e75684cbe3cb5`，未通過序列 `e6afe29f330cffa136e267535a3921bf3a81656cd252dc90168d17ce02747187`
- 502 mglru-swap-noswap 映像 SHA-256 `04ae875cb0542cf38ff0bd1cd4230a4b49c80a9da9d0dce4e54e75684cbe3cb5`，符合序列 `ce156e00ce2519f684c385f8c63bffab6cc1453a28a73829623e9098da6b0e39`
- 505 mglru-swap-cold0 映像 SHA-256 `bc452ec0eb97fbf8b384ec1ec11ce356f4a3c68a80d6b0db80b273e9a9fcff0d`，未通過序列 `3c56f4af5768a9deaedc10dacc605605940df04da56073374a8705ccbdc7cd74`
- 505 mglru-swap-cold1 映像 SHA-256 `bc452ec0eb97fbf8b384ec1ec11ce356f4a3c68a80d6b0db80b273e9a9fcff0d`，未通過序列 `6dc9ac2ca9d975a2a7678899088e8b6d3054361372b21261351881271509951f`
- 507 mglru-swap-cold0 映像 SHA-256 `bc452ec0eb97fbf8b384ec1ec11ce356f4a3c68a80d6b0db80b273e9a9fcff0d`，未通過序列 `8622888f86b44a0810440a87c1dad9b59df7bfec2852719886ed43da2e60645a`
- 507 mglru-swap-cold1 映像 SHA-256 `bc452ec0eb97fbf8b384ec1ec11ce356f4a3c68a80d6b0db80b273e9a9fcff0d`，未通過序列 `ee53c7e530012344179d57a8e0b3d0936eb77ba4af4122955d44e85fefaf4009`

- 503 映像 SHA-256 `b5bd44d171d44fac6bc959a47ada478d7ca11b77c9d5eac09447e3a2de7fee1d`，符合序列 `b49107a07bb8b42b5813ec0c8e11d87654cddadf1c34960b6e1b7c4d8dc5eb31`

- 503 映像 SHA-256 `b5bd44d171d44fac6bc959a47ada478d7ca11b77c9d5eac09447e3a2de7fee1d`，符合序列 `8160689d53ea7fc9f061112ee3bd3185a7c425ff19fd789bcd3649a12aa4a97b`
- 504 映像 SHA-256 `b5bd44d171d44fac6bc959a47ada478d7ca11b77c9d5eac09447e3a2de7fee1d`，符合序列 `f33e502b48640fe723a07ca0157319cc476edce59baaf9a474c01f01723fe3fc`
- 504 映像 SHA-256 `b5bd44d171d44fac6bc959a47ada478d7ca11b77c9d5eac09447e3a2de7fee1d`，符合序列 `b26f484d23306b8c9f1eb609f791a55750c6d98e5f8eb5d86db32738c1ca52cf`
- 506 mglru-bg-cold0 映像 SHA-256 `3e9428bd49da1dfbb3b9cd767127aa780f371b1605593745a849a8c3dbb269e2`，符合序列 `35b247431b538da800641e06a13d75a73af48a562d301a5416fe9d82f48bec8f`
- 506 mglru-bg-cold1 映像 SHA-256 `3e9428bd49da1dfbb3b9cd767127aa780f371b1605593745a849a8c3dbb269e2`，符合序列 `97942f9510d5d5be2bdb093212f6999a333160badbfe903a09afead0c759a447`

### 508–520 · 交換快取暫存引用與讀回計數延遲

**獨占資格。** 第 507、508 組共用診斷映像與常駐程序。負載只增加 MADV_DONTFORK，避免啟動常駐程序時讓子程序繼承匿名測試區間。兩方向獨占頁數均由 0 增至 32。第 508 組二次實收 28 和 6 頁。第 509 組移除獨占計數後為 22 和 31。交換引用數為一的條件無法單獨證明獨占。

**釋放前的額外引用。** 第 510 組在二次提名前試過排空所有 CPU 的 LRU 暫存批次。兩方向實收 32 和 28，其餘 4 頁已由原生路徑釋放。此做法需要跨 CPU 同步，後續移除。第 511 組方向 1 有 32 頁隔離，28 頁在移除前有額外引用，只釋放 4 頁。第 512 組讓核心在完成前把匿名頁放回原來的 LRU，兩方向實收 32 和 31，方向 1 有一頁帶額外引用。

第 514 組進一步讓共享環的匿名提名在送出交換寫入時不主動要求完成後移到隊尾，避免這個步驟在另一個 CPU 的暫存批次保留引用。兩方向額外引用皆為零，二次實收各 32。原生路徑與檔案提名仍採原有做法。即使常駐程序沒有送出 DRAIN，這批匿名頁也不會由本次寫入要求旋轉到隊尾。原生重掃仍可能重新要求旋轉。批次放回活躍頁會推進 nonresident_age，對重取距離的影響尚未量測。

**計數延遲。** 方向 1 的讀回統計反覆低於已移除頁數。診斷版在格式化 memory.stat 之後額外彙總並記下差異，未替換已格式化的值。第 512 組 pswpin 由 9 到 31，第 514 組由 9 到 32。兩次都保留第一次讀值造成的失敗。已移除臨時診斷和強制彙總。

**配對試跑。** 第 513 組在兩個冷熱方向對照上游原生、實驗樹原生與使用者政策。六次啟動共用同一個負載執行檔，各完成 2,048 次操作和 144 頁壓力，兩個方向各自的工作摘要一致。常駐程序就緒和結束前的群組檢查都符合。兩方向記錄的使用者實收為 128 和 96 頁。現有配對驗證器拒絕新的延後取樣欄位，這組不納入效能比較。

**移除診斷後的結果。** 第 515 組兩次各 30 項核心測試通過。第 516 組 16 次核心交換與讀回通過。第 517 組兩方向各有 32 頁寫出、配額回收當下實收零頁、DRAIN 實收 32 頁。兩次在 DRAIN 前後的 memory.current 都減少 131,072 位元組，另有 40 個檔案頁由原生路徑回收。完整資料及熱區符合。方向 1 的即時 pswpin 為 23，嚴格驗證未通過。停用交換與兩個檔案配額對照通過。

第 518、519 組保留負載結束碼，在程序退出後另外讀取統計，三秒後再讀一次。兩組各方向都實收 32 個指定冷頁，兩組方向 1 都因負載內讀到 23 而失敗。程序退出後和三秒後均為 32。停用交換兩次均為零。第 519 組另換用擴充中的常駐程序。第 520 組以該程序跑原有背景檔案模式，各實收 32 個提名冷頁及 1,831 個原生額外頁。未驗證背景匿名模式。後續應在讀回後、程序退出前保留即時及延後統計，並以固定的觀察時間核對缺口。

- 508 mglru-swap-cold0 映像 SHA-256 `bc452ec0eb97fbf8b384ec1ec11ce356f4a3c68a80d6b0db80b273e9a9fcff0d`，符合序列 `39543978ba8bd37bd494a8a0291e9cc2dcf23f3584b13e5fe746e2a72b4eeeb0`
- 508 mglru-swap-cold1 映像 SHA-256 `bc452ec0eb97fbf8b384ec1ec11ce356f4a3c68a80d6b0db80b273e9a9fcff0d`，未通過序列 `cc907367097b8b8d2b5d370daee28fd7ae84ad1e1a9f49910591277e684587f0`
- 509 mglru-swap-cold0 映像 SHA-256 `3e9428bd49da1dfbb3b9cd767127aa780f371b1605593745a849a8c3dbb269e2`，符合序列 `d5f39e831af8b28e742ccb6d1a257f822c16674d6d0f2571ebceca326f7c2a9b`
- 509 mglru-swap-cold1 映像 SHA-256 `3e9428bd49da1dfbb3b9cd767127aa780f371b1605593745a849a8c3dbb269e2`，未通過序列 `c6ad2b8a691b2eafdadb63cc36d53928c5227ebd1c9ad2f91cfa95f4545bbf1c`
- 509 mglru-swap-noswap 映像 SHA-256 `3e9428bd49da1dfbb3b9cd767127aa780f371b1605593745a849a8c3dbb269e2`，符合序列 `ed8006b76040120d7709c3402a9a796c27ba14df595fd772c9088b9b1107f529`
- 510 mglru-swap-cold0 映像 SHA-256 `9aa6b3cf7e9a35d542f384f8fd5bccf2394c0fd95bfe621362996eb4b03cd43f`，符合序列 `2eb18efc675594943eb29ef4d3f12e69d2a5c420ed5d465fdda296358f40debc`
- 510 mglru-swap-cold1 映像 SHA-256 `9aa6b3cf7e9a35d542f384f8fd5bccf2394c0fd95bfe621362996eb4b03cd43f`，未通過序列 `f25c35dad06c1e4ee592815bd5dbef458b430a52e0961e26553ad799f96f24dc`
- 510 mglru-swap-noswap 映像 SHA-256 `9aa6b3cf7e9a35d542f384f8fd5bccf2394c0fd95bfe621362996eb4b03cd43f`，符合序列 `549af6182524f69d2f7b1fe232542106b67dfdd7fd966252fdb5a41f01bd0526`
- 511 mglru-swap-cold0 映像 SHA-256 `cb37b71209f55ad818ec09091b55e3bf8b0bb9b107decefbeae6b265b806c6db`，符合序列 `670e72831d452f27ca8d694aa38198c4c1d9d5d21b236e7ff353a86f2dd0e7cc`
- 511 mglru-swap-cold1 映像 SHA-256 `cb37b71209f55ad818ec09091b55e3bf8b0bb9b107decefbeae6b265b806c6db`，未通過序列 `8393d4baf1abd0303842ea6a018ecd124fa34b9618e22b4d5a94c1060a529db3`
- 512 mglru-swap-cold0 映像 SHA-256 `fbe4b674eaa2d869d316684471371465002fdf5d998579d36c88a1b059fdd53e`，符合序列 `bcbcd6cadfac471cff9431f9ed0e92c72504f83714410c84cee6ca0bf4a02744`
- 512 mglru-swap-cold1 映像 SHA-256 `fbe4b674eaa2d869d316684471371465002fdf5d998579d36c88a1b059fdd53e`，未通過序列 `8864f5a59da6072b987a1bdbb32bd0a625a97714ea70277a14b240be11298f13`
- 514 mglru-swap-cold0 映像 SHA-256 `84d3ca61574a2938f187b28bcc489b8d854cbc54d02d85863a62f3ef43c1a9f3`，符合序列 `375e7c68ee94da0a4e91fd8722df691cc2ae11ec67835005e763d93b14676fb0`
- 514 mglru-swap-cold1 映像 SHA-256 `84d3ca61574a2938f187b28bcc489b8d854cbc54d02d85863a62f3ef43c1a9f3`，未通過序列 `09720f5a0ad0010ef863b39cb320d1a97cd6141eca7c0ba9e3564c9f6effb8ce`
- 518 mglru-swap-cold0 映像 SHA-256 `4100bc32f19ba0e0b9f3a26f916093c12d5e9f3a813e059d0cabb31e42bbc1f7`，符合序列 `76fe281920ca9f6be064bc928d69c3008da0c9a8f94231fac74dca8f3e8e0026`
- 518 mglru-swap-cold1 映像 SHA-256 `4100bc32f19ba0e0b9f3a26f916093c12d5e9f3a813e059d0cabb31e42bbc1f7`，未通過序列 `50ad2ac7821320bbc83a52e28f67024c618d7a9cb011ba18dfc59c4db0ef8c4b`
- 518 mglru-swap-noswap 映像 SHA-256 `4100bc32f19ba0e0b9f3a26f916093c12d5e9f3a813e059d0cabb31e42bbc1f7`，符合序列 `b70969d46b6477646d854fc4ca5cc59719e8ef0d178d0dff15640ddbfa1ec1cd`

- 515 映像 SHA-256 `84bb4272ef7337fe0ebd8a9fac135c69a6e0caf5b29cfb5c965eb2266027055c`，符合序列 `bd73a72a9788e862271df628897474a1a2b78363d196ea78c468feb1a2960655`

- 515 映像 SHA-256 `84bb4272ef7337fe0ebd8a9fac135c69a6e0caf5b29cfb5c965eb2266027055c`，符合序列 `9305d263c3f9f152fdd3074792bb15de3adbfda54417ee50dda9e0bbb25d604d`
- 516 映像 SHA-256 `84bb4272ef7337fe0ebd8a9fac135c69a6e0caf5b29cfb5c965eb2266027055c`，符合序列 `b11e5c4c23a6d8fc9ce4eb26402e93d6c8764cf32d0a36e36f587685cc0f409d`
- 516 映像 SHA-256 `84bb4272ef7337fe0ebd8a9fac135c69a6e0caf5b29cfb5c965eb2266027055c`，符合序列 `45d019d57ac8c166b10a4cf80850f442e45026a45cbe809e38e325919196b00c`

- 517 映像 SHA-256 `4100bc32f19ba0e0b9f3a26f916093c12d5e9f3a813e059d0cabb31e42bbc1f7`
- mglru-ringd-cold0 符合序列 `98219dd2f399ba0f83fdf577a70df9e3b6dafd0998910d376b928798f0360bff`
- mglru-ringd-cold1 符合序列 `4981d91628fac73357bdcb702bdfa469c50ee3338506850ed761f6f75f557c36`
- mglru-swap-cold0 符合序列 `686ba11603a9311bfde80064e92445cd16d67c9a15febebe33e6e75905262c85`
- mglru-swap-cold1 失敗序列 `cdadd543ba81af77b8913a76813d6ce2185b457f70858978c1afd9b39425b719`
- mglru-swap-noswap 符合序列 `4dc131263f04199a47770b082791902156c8e179b01d0fe83f13cceda48a76ff`
- 519 mglru-swap-cold0 映像 SHA-256 `4100bc32f19ba0e0b9f3a26f916093c12d5e9f3a813e059d0cabb31e42bbc1f7`，符合序列 `790bddc805811fca7ea9806e2a773372ff1e2dae1adb47901f7bccc18f06711a`
- 519 mglru-swap-cold1 映像 SHA-256 `4100bc32f19ba0e0b9f3a26f916093c12d5e9f3a813e059d0cabb31e42bbc1f7`，未通過序列 `8eed85d7c75061c6abc3059aea546f3b9664b60473b71395ba5a5faa8348c073`
- 519 mglru-swap-noswap 映像 SHA-256 `4100bc32f19ba0e0b9f3a26f916093c12d5e9f3a813e059d0cabb31e42bbc1f7`，符合序列 `abca3481e09de3090196615fbd37cff06f1d8177b97d4f03ae36fe8301a03547`
- 520 mglru-bg-cold0 映像 SHA-256 `4100bc32f19ba0e0b9f3a26f916093c12d5e9f3a813e059d0cabb31e42bbc1f7`，符合序列 `134d58648986dcfeead9caa0d805fbc98a065532f3967c30aaeed9f4aa1c7edf`
- 520 mglru-bg-cold1 映像 SHA-256 `4100bc32f19ba0e0b9f3a26f916093c12d5e9f3a813e059d0cabb31e42bbc1f7`，符合序列 `90d9dc3f1be3c58fef188dbac65ff6e1f46ed7eebd692497fe55d2b083df0175`

### 521–525 · 突發壓力與四批預先提名

第 521 組把四波各 32 頁的間隔降為零，兩個方向分別確認使用者提名的 96 與 128 頁。後者的 pgsteal 即時為 96，延後為 128。第 522 組改成單波 128 頁，兩個方向的常駐程序各只來得及提供 32 頁。pgsteal 與確認數的差額為 101 及 331，方向 1 有 256 次重大缺頁。原生的方向 0 只收 107 頁，未達該單波可比較門檻。各方向的三種模式都完成 2,048 次操作，資料一致。負載分波方式改變會改變工作摘要，兩組不能互作效能對照。

新增可選的 `UP_RING_ARM_FILE_RUN`。同一份清單一次發布一至四個互斥的檔案頁命令，成功才整批消耗 SQ，預留相同數量的 CQ。每次造訪吻合的直接回收 LRU 向量至多領一批。每批保留自己的 DONE，已解除映射但仍留在快取的頁面不能列為實收。若世代變化無法完全由這批實際移除的映射解釋，尾批以 ESTALE 結清。單一登記與十秒期限涵蓋整列。在途取消回報 EBUSY，逾時由在途執行者結清其餘命令。

第 523 組兩次開機各 36 項 KUnit 全數通過，含不合法尾批、索引回繞、FIFO、取消、執行中逾時、額外失效及失敗結果。第 525 組兩次各八輪實際交換及讀回通過。

第 524 組先用獨立診斷程序固定選擇冷半區內遞增的邏輯頁，單波 192 頁，兩個方向各四筆 DONE，每筆 32 頁全部實收。既有單批各實收 32 頁。四批在群組仍分別有 41、307 頁的額外回收，方向 0 未達配對壓力門檻。本組驗證核心能連續採用外部清單，尚未驗證四批由 MGLRU 選出。

- 521 distro-cold0 映像 SHA-256 `20b77fb7473c86aa23492112f4f6b9174e87f5d21b4cdc6b607a499676ca2331`，序列 SHA-256 `0008b8472e0c9ff59c755caac233cd5ee923275e4faf8c988c53c7628c89e94f`
- 521 distro-cold1 映像 SHA-256 `20b77fb7473c86aa23492112f4f6b9174e87f5d21b4cdc6b607a499676ca2331`，序列 SHA-256 `abef1cdcfc1429a669a29cea7b9b33307f7d03e6e2a97748faf1c94a71363ade`
- 521 stock-cold0 映像 SHA-256 `cfe8f5eaa338770b1b181f4d55c3aa3457752d9861801c2861c521b6ad6ee3b4`，序列 SHA-256 `2bca04ceb36604afcc422161e74e2afd2f15b8880f0b7d63fc2fab4b9f073e20`
- 521 stock-cold1 映像 SHA-256 `cfe8f5eaa338770b1b181f4d55c3aa3457752d9861801c2861c521b6ad6ee3b4`，序列 SHA-256 `7f1a5613ab4e2e4d0555ec989d1c939487f2328eafbc6ff4b3e17c5de4c4dd9c`
- 521 user-cold0 映像 SHA-256 `20b77fb7473c86aa23492112f4f6b9174e87f5d21b4cdc6b607a499676ca2331`，序列 SHA-256 `fffc0997e41f0d570d551af6fb74bd5643c7a178b7bfa9b00eb5ba4ff0f7694d`
- 521 user-cold1 映像 SHA-256 `20b77fb7473c86aa23492112f4f6b9174e87f5d21b4cdc6b607a499676ca2331`，序列 SHA-256 `ce986f291e354d92897142622ecb85746b6219e5083c01d52f561856ed174000`
- 522 distro-cold0 映像 SHA-256 `20b77fb7473c86aa23492112f4f6b9174e87f5d21b4cdc6b607a499676ca2331`，序列 SHA-256 `03fa45f906cb79953757ac0862d2106eeab4aafc9a851b04c90f5bde18e11b56`
- 522 distro-cold1 映像 SHA-256 `20b77fb7473c86aa23492112f4f6b9174e87f5d21b4cdc6b607a499676ca2331`，序列 SHA-256 `65040644f7843471a663118a7da91d2bd8bf21646de63018a7537728b79a7236`
- 522 stock-cold0 映像 SHA-256 `cfe8f5eaa338770b1b181f4d55c3aa3457752d9861801c2861c521b6ad6ee3b4`，序列 SHA-256 `736be3deee4e4a6a295583bc3ecfd99526d57f313fbb13a006318112dac86114`
- 522 stock-cold1 映像 SHA-256 `cfe8f5eaa338770b1b181f4d55c3aa3457752d9861801c2861c521b6ad6ee3b4`，序列 SHA-256 `91cac6f6556a12e0765ff5f6005d4f53d3a765c951859eacdfc150535542e23d`
- 522 user-cold0 映像 SHA-256 `20b77fb7473c86aa23492112f4f6b9174e87f5d21b4cdc6b607a499676ca2331`，序列 SHA-256 `602b48368dc9aea3b5be4cc9747eeb356fd903a6b14b703822e240862e62526d`
- 522 user-cold1 映像 SHA-256 `20b77fb7473c86aa23492112f4f6b9174e87f5d21b4cdc6b607a499676ca2331`，序列 SHA-256 `c4621a7d8acba61980a5241773288d42b251a8b7aa88f7a7dee4df5a44ce2d5e`
- 524 run-cold0 映像 SHA-256 `5836e2fed390c775ac8fe2fd7c360ace8aa3ecc7b2945cb81327c414f4b09196`，序列 SHA-256 `58c2e138b962a8d9d2071c64e1da3f357b3ef75f677d480b9d707b7e7924ce2e`
- 524 run-cold1 映像 SHA-256 `5836e2fed390c775ac8fe2fd7c360ace8aa3ecc7b2945cb81327c414f4b09196`，序列 SHA-256 `54f8ec9f26fff502d447bc6acb279c502a3c6960da4f221ff6a052fa7af17405`
- 524 single-cold0 映像 SHA-256 `5836e2fed390c775ac8fe2fd7c360ace8aa3ecc7b2945cb81327c414f4b09196`，序列 SHA-256 `360ae1399e9317804e5b4d0581f6c7cc77316427053ee1b7ad2317ed567910cd`
- 524 single-cold1 映像 SHA-256 `5836e2fed390c775ac8fe2fd7c360ace8aa3ecc7b2945cb81327c414f4b09196`，序列 SHA-256 `decce4d608a801724e885cc3d0cab34ca44c404a6f96ee07691a52f8dc35ea99`

- 523 映像 SHA-256 `eb8782bdcc2ae8afe837cf12c96d322f0cb6e008417954f3a78b03af3816de36`，符合序列 `02a33bd7c1eff860e248d26419a34a057a686cb1f188251fda098939ccc38814`

- 523 映像 SHA-256 `eb8782bdcc2ae8afe837cf12c96d322f0cb6e008417954f3a78b03af3816de36`，符合序列 `77ab66d84d1a92524e32add63fa6df706ab514700d8bc923e5de833456fd04bf`
- 525 映像 SHA-256 `eb8782bdcc2ae8afe837cf12c96d322f0cb6e008417954f3a78b03af3816de36`，符合序列 `4c08df15b4308e7f280f9ad532c6fa69669376b9c6c1f4fdb477433b081aa0ba`
- 525 映像 SHA-256 `eb8782bdcc2ae8afe837cf12c96d322f0cb6e008417954f3a78b03af3816de36`，符合序列 `886d60d59233573669a270bd640bdd1813346c0df150443b54eca360d29bf514`

### 526 · 在讀回程序存活期間核對交換統計

同一個測試程序先逐位元組驗證，保留讀回即時快照，再由群組外的父程序固定等待 2,400 ms，重新開啟 memory.stat 取樣後才允許退出。兩個冷熱方向的即時 pswpin 分別為 32、23，延後為 32、32，兩者都確認 32 頁冷匿名頁 DRAIN，直接回收當下的匿名實收為零。停用交換前後均為零。原生仍另收 40、40、48 個檔案頁。這不是交換 I/O 耗時。檔案 daemon 兩方向對照也通過。離線 126 項、交換驗證器六組正例與 45 組反例符合預期。此組使用提交前的單批 daemon 與含預設關閉診斷點的實驗核心，未開啟追蹤。

- 526 映像 SHA-256 `01029c52e6369fa35d4c7dbce8f7116940585cbbf866d7a2d10e4e31fb05dd38`
- mglru-ringd-cold0 符合序列 `2640ea417695a62fcba0ccd7c67d0429c1504f2428cf4ee5332230c2ad78867a`
- mglru-ringd-cold1 符合序列 `ae314627d1b0e5e62abaa5a3f7fa9421e3ff3b8dee60ebdf3fa4f61c1eb92f40`
- mglru-swap-cold0 符合序列 `799ca7935e1bc0a15800dca8da1609a0eb0466af283aa3585ec4e3a420cb4084`
- mglru-swap-cold1 符合序列 `f36b259f5c7fc0a602b0c356483cefafe97c9913e9060385d4a8d8157c6a9001`
- mglru-swap-noswap 符合序列 `8aa2f0469c12f03a28ef9a3e5c80a76e53ed21ec7904072b6a422766279be10a`

### 521–522 · 配對驗證器重播

將基準程式與驗證器的即時、延後統計及退出狀態對齊。重播上列 12 份原始紀錄，要求唯一的 PAIR_EXIT 0。第 521 組針對上游核心及實驗樹的原生政策，兩個方向均通過程式的可比性檢查。第 522 組的兩組雙向核對都以狀態 3 拒絕，原因為 cold0(native_insufficient_pressure)。保留即時值的測試可辨認第 521 組方向 1 的 96 → 128。負載在檔案映射使用 MADV_RANDOM，會影響原生核心對該 VMA 的近期存取判定，不能外推到一般工作負載。
