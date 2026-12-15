# G7/G8 候選的編譯後路徑

這份索引補充[候選指紋](candidate-inventory.md)與[原始呼叫清冊](M0-call-inventory-review.md)。依清單固定的候選版重算 12 個指紋，核對 84 個 Git 搜尋命中的來源檔與工作樹內容。檢視建置子目錄 1294 個物件，其中 16 個含相關符號，皆列入 vmlinux.a。另有一個 vDSO 註記物件經 nm 報告無符號。

## 物件與連結結果

[inventory_scope.py](inventory_scope.py) 列出 45 組待查的來源與目標。每一組都限定物件，保留編譯器產生的函式變體。同一來源鏈可能同時檢查經 helper 和直接抵達下游的分支，故這些數字不能當作執行覆蓋率。24 組物件檔分支在連結後的 vmlinux 都能再找到，包含 23 個 call 和 1 個 jmp。後者從 try_to_free_mem_cgroup_pages 轉到帶 context 的版本。靜態跳轉本身不能證明當次回收走了這條路。

| 路徑 | 物件與連結後均吻合 | 缺呼叫端獨立符號 | 缺目標獨立符號 |
|---|---:|---:|---:|
| memory.reclaim | 2 | 0 | 0 |
| memory.max 與 charge | 2 | 0 | 0 |
| memory.high | 2 | 0 | 0 |
| 配置慢路徑 | 1 | 2 | 0 |
| kswapd | 2 | 1 | 1 |
| node reclaim | 0 | 2 | 1 |
| 共用回收 | 5 | 2 | 2 |
| 原生 MGLRU 與 debugfs | 3 | 5 | 2 |
| 行程與群組生命週期 | 5 | 0 | 0 |
| rmap | 1 | 0 | 0 |
| workingset | 0 | 0 | 2 |
| classic | 1 | 0 | 1 |

若兩端都缺符號，優先記為缺呼叫端。候選設定未啟用 NUMA，開啟 MEMCG、SWAP、DEBUG_FS 和 LRU_GEN。來源中有 inline 宣告的 26 個名稱仍須查實際生成程式碼。尚無法從缺少獨立符號區分內聯、條件編譯、折疊或移除。尤其 shadow/refault 和 node 路徑仍未解決。5 個指定資料表回呼各有唯一重定位候選，分屬 memory.high、memory.max、memory.reclaim、memcg 離線與 debugfs 寫入，仍缺型別布局、註冊及執行證據。

## 重跑與邊界

在受控目錄保存輸出。工具使用 Python 3、Git、GNU nm、ar 及 objdump。執行前後均重算候選清單，另對選取的物件檔在反組譯前後重算指紋。這些物件沒有全部列在原清單中，仍缺完整建置重現證據。

```sh
umask 077
python3 -B -m unittest test_inventory
python3 -B check_inventory.py "$candidate" > inventory.json
```

跨物件分支要求有重定位、來源物件中的未定義符號與封存中唯一的外部定義。連結後另要求名稱唯一、長度非零、指令位於來源函式範圍、操作碼相同且目標名稱與入口位址相符。linked 記錄相對偏移，並未逐位元組比對整個函式。間接跳轉、動態修補及執行當時的路徑仍須核對。索引不含開機證明，不能替代 A1P 寬探或正式 B。

### 缺少獨立符號時可再核對的線索

在受控目錄以同一候選重跑。第二個命令會先重跑既有索引，再查三個物件、vmlinux、vmlinux.o 與 vmlinux.unstripped。輸出只留在當地。

```sh
umask 077
python3 -B -m unittest test_inline
python3 -B check_inline.py "$candidate" > inline.json
```

原來的 21 組缺口全數保留。六個 ELF 都未發現 DWARF 或 BTF 區段，未檢查外部分離除錯檔。內聯、最佳化消除與條件編譯仍待區分。工具只比對 x86-64 的具名函式與相關 .text 位置。對應指令和立即數相同仍無法證明參數資料流或實際執行。

- workingset_eviction 和 workingset_refault 各有兩處對 upager_native 的直接呼叫。物件與最終核心的相對偏移、目標、附近 ID 7 或 8 和動作立即數吻合。shrink_node 與 balance_pgdat 的特化版本只保留 ID 線索，參數位置可能已變。
- lru_gen_seq_write 可核對至 try_to_inc_max_seq 及 evict_folios 的直接呼叫。它們提供同一路徑上的其他位置，未還原缺少的中間函式。
- NUMA 與 JUMP_LABEL 均未啟用。標頭依賴、條件宣告與 lru_gen_caps 資料引用都不足以判斷執行時的分支選擇。

## 同物件編譯紀錄補查

在 G78 的既有編譯參數下加開 GCC 內聯、最佳化及最終 RTL 紀錄。兩個目錄各自重編 vmscan、page_alloc、workingset，三個物件均逐位元組吻合。內聯提示與原始樹輸出一致。RTL 內含編譯器宣告物件的執行期位址，僅將這些位址正規化後，兩次輸出一致。

以下分類只解釋先前缺獨立符號的 21 組假設。計數優先歸到目標內聯，避免雙端內聯重算。

- 11 組目標內聯，涵蓋 kswapd_shrink_node、shrink_zones、shrink_node_memcgs、lru_gen_shrink_node、lru_gen_age_node、run_cmd、run_aging、run_eviction、up_classic_scope 與 workingset 的兩個 MGLRU helper。三組兩端都被內聯。
- 6 組呼叫端內聯，仍能在最終 RTL 找到對下游的呼叫。vmscan.c 第 7007、6398 行抵達 shrink_node，第 6118 行抵達 shrink_lruvec，第 5559、5581 行分別抵達 try_to_inc_max_seq、evict_folios。page_alloc.c 第 4483 行由 __perform_reclaim 呼叫 try_to_free_pages。
- 1 組原始直呼假設須撤回。__alloc_pages_direct_reclaim 在 page_alloc.c 第 4510 行經 __perform_reclaim 才抵達 try_to_free_pages。編譯後兩層都併入配置慢路徑。
- 3 組受 NUMA 關閉影響。配置路徑的節點回收條件為假且只剩替代函式，兩個節點回收替代函式互不相呼，reclaim_store 路徑被條件編譯排除。

這些編譯證據不能證明某個負載實際走過分支，亦不能把內聯位置算成新增的獨立探針或正式 A1P 覆蓋。
