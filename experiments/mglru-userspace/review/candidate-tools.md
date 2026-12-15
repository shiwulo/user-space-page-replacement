# 候選核心與工具封裝

I1 盤點核對 10 份列出相同候選 bzImage 與 vmlinux 的清單。逐份重算核心、initrd、loader 和 BPF 物件的 SHA-256，再讀取封裝內的對應成員。9 份另列 guest init，1 份沿用另一份映像。按內容去重後得到 9 個 initrd、9 個 loader、5 個 BPF 物件與 5 個 guest init。這些是工具版本數，無法推得執行次數。

另核對兩個 G7/G8 診斷封裝與 A0、R0。這四個 initrd 互異，均無上述 loader 與 BPF 組合。G7/G8 兩版及 R0 的 reclaim-rpc-test 相同，R0 的基礎測試來源與候選相符。R0 主機 runner 可回對其清單，A0 和 G7/G8 的主機 runner 只取得這次盤點時的摘要。各診斷仍分開判讀。

## 在受控目錄重驗單一封裝

由已有的獨立清單提供 JSON 物件，每個值為 64 字元小寫十六進位 SHA-256。必填鍵為 `initrd.cpio.gz`、`upager_verify_v1` 及 `upager_verify_v1.bpf.o`。若清單有 `init` 或 `a1-fixture`，也應列入。只在本地保存輸入與輸出。

```sh
umask 077
python3 -B -m unittest test_initrd
python3 -B check_initrd.py "$image" "$roles" > members.json
```

工具只在記憶體讀取 gzip 加單一 newc，壓縮前後各限 16 MiB，不執行成員。核對 init 可執行、loader 為可執行的 x86-64 ELF、BPF 為 EM_BPF 可重定位物件。對 init 的字串搜尋僅作提示。這次用此工具重驗 10 份封裝，成員摘要與本機盤點逐項一致。

I2 仍須選定正式版本並事前固定建置、回退映像、工具與相依函式庫、啟動命令及驗證器，再由同次開機確認 CPU 範圍、端點與實際載入身分。既有摘要無法證明事前凍結、附掛成功、零遺失或正式 B 通過。
