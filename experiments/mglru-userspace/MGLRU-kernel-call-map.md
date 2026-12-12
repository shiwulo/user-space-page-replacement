# Linux 7.0.0-44: MGLRU 呼叫關係與 user-space 邊界

依據：numa3 的 Ubuntu source 套件 linux-source-7.0.0=7.0.0-44.44；
執行中的宿主 uname 為 7.0.0-44-generic。CONFIG_LRU_GEN、CONFIG_LRU_GEN_ENABLED、
CONFIG_LRU_GEN_WALKS_MMU 均啟用。下列行號對應 kernel/linux-source-7.0.0/。
這是源碼靜態追蹤，不是所有設定、負載都會走到的動態 trace。MGLRU 是 built-in MM，
不是可拔掉的 LKM。分析期間沒有修改這份核心原始碼或換掉回收路徑。

## 呼叫 MGLRU 的路徑與目的

- 配頁慢路徑：mm/page_alloc.c:4470、4483、4910，頁框不足且允許 direct reclaim，
  由配置者執行 try_to_free_pages()；同檔 :4554 喚醒 kswapd 作背景回收。
  mm/vmscan.c:6533、6311、6188、6006 是 common reclaim 入口。root/global reclaim
  從 shrink_node() 分派給 lru_gen_shrink_node()；kswapd 另在 :6669 做 aging，
  其背景回收仍經 kswapd_shrink_node() :6844 → shrink_node()。
- memcg：mm/memcontrol.c:2107、2430、4457、4512 是壓力、charge 或 limit 相關回收；
  :4646 是 memory.reclaim 主動測試入口，經 vmscan.c:user_proactive_reclaim() :7714、
  try_to_free_mem_cgroup_pages() :6618。非 root reclaim 從 shrink_lruvec() :5739
  分派到 lru_gen_shrink_lruvec()。前者涉及記憶體配額和公平性，不是委由 daemon 決定。
- fork/exec/exit/scheduler：kernel/fork.c:2697 新 mm 加入；:1195 移除；
  fs/exec.c:887–889 加入並標記使用；kernel/sched/core.c:5303 切換時標記 mm 使用；
  memcontrol.c:4240、kernel/exit.c:470 觸發 mm 的 memcg 歸屬整理。
  目的為維護 aging 要走訪的 mm 清單和避免掃不活躍 mm，不是選 victim。
- page fault、file cache、swap cache：mm/memory.c:6557、6649–6662 標記 fault context，
  影響 folio 入列策略；mm/filemap.c:988、2841 與 mm/swap_state.c:523 路徑呼叫
  workingset_refault 或 folio_mark_accessed。前者向 workingset.c:232–324、545
  提供淘汰後又回來的回饋，後者由 mm/swap.c:455–461 累積 access tier，
  不等同每次 CPU load 都會呼叫。
- rmap：mm/rmap.c:972 → vmscan.c:lru_gen_look_around() :4196；
  reverse map 找到 PTE 時在已持有 PTL 下順便看相鄰 PTE、清 accessed、提升近期使用頁。
- 狀態管理：mm/mm_init.c:1770 與 mm/mmzone.c:93 初始化 node / lruvec；
  mm/memcontrol.c:3756、3830、3911、3952、3964 維護 memcg 狀態。
  另有 cgroup v1 softlimit 相容路徑 (mm/memcontrol-v1.c:184–186)。
  debugfs lru_gen 的 + / - 指令在 vmscan.c:5439–5521 觸發 aging 或回收指定世代，
  不能回覆某一個 folio 的 victim token。

## MGLRU 使用的資料與呼叫外部子系統的目的

| 部分 | 資料／外部機制 | 目的 |
|---|---|---|
| aging | mm_struct、VMA、PTE/PMD；try_to_inc_max_seq → walk_mm → walk_page_range；walk_pte_range 使用 PTE lock、ptep_clear_young_notify、讀 dirty | 找近期使用者，更新世代；同步 MMU notifier。不能把 PTE/鎖交給 daemon。 |
| generation / candidate | folio flags、folio->lru、folio residency/type/zone/refs，lruvec->lrugen.folios、min_seq/max_seq；lru_lock 下選擇、移動和統計。見 vmscan.c:4430–4740 和 include/linux/mm_inline.h:220–300 | 維護核心 LRU 容器與回收資格；可以把策略分數和排序移出，不移這些容器。 |
| memcg / NUMA | mem_cgroup_lruvec、lruvec_pgdat、mem_cgroup_calculate_protection、memcg refs、RCU；shrink_many() :4914 依 memcg 代次巡訪 | 決定這次允許回收的 cgroup/node/zone，保護 memory.min/low 與已有的公平性。 |
| 取出與真正回收 | isolate_folio、shrink_folio_list、folio_trylock、folio_maybe_dma_pinned | 驗證尚存活且可隔離，處理與其他核心競爭。收到 token 不代表真的回收到頁。 |
| rmap / swap / 寫回 | try_to_unmap :1370、folio_alloc_swap :1301、swap_writeout :647、wake flusher :4867、pageout / mapping eviction 與 workingset shadow | 正確撤銷映射、保存匿名或髒資料、發出 IO，供後續 refault，不可移入 daemon。 |
| 其他配套 | shrink_slab :4895、NUMA demotion 可走 migrate_pages :1052、PGSCAN/PGSTEAL、tracepoints | slab shrinker 回收的是其他快取，不是 folio 選頁；demotion 是可選回收途徑。記帳與診斷留在 kernel。 |

## 隨機 baseline 的邊界

第一版不讀 PEBS/IBS，不傳 kernel 指標、不公開 struct folio。Kernel 先提供
指定非 root memcg + node 的有限候選窗口，回傳序號與不透明的會話 token；
daemon 用固定可記錄 seed，對當次合格窗口均勻任選一個，回傳 token。
不聲稱對全系統所有 resident 頁均勻；不同候選窗口要分開標誌。

Kernel 重新核對 session、scope、代號生命週期及 eligibility，在 lru_lock 下隔離，
交給既有 shrink_folio_list。請求、回覆和選中的 token 要各有 trace ID，
成功隔離與真正釋放分別統計。呼叫者不持鎖跨到 user space；不允許 direct reclaim
無限期等待。先在 guest 用指定的 memory.reclaim 做可控重現，涵蓋「合法回覆、
回覆過期、daemon 被殺」；等待或 fallback 的行為驗過後才考慮一般 alloc slow path。
只靠先前的 process_madvise smoke 尚不能宣稱接管了 MGLRU 的 victim selection。

