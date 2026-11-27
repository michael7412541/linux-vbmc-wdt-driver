# Linux Driver & Firmware 關鍵知識與面試完全指南 (`vbmc_guardian`)

這份指南專門對應本專案程式碼，一步一步帶你掌握 **伺服器 BMC、工控 IPC、IC 廠 BSP 與系統廠 Linux Driver / Firmware 工程師** 面試最常考的 8 大核心觀念與實戰問答。

---

## 第一章：為什麼這個專案能精準打中面試官？

多數初學者的 Linux Driver 練習只停留在「`insmod` 印出 `Hello World`」或單純讀寫一個全域變數的 `chardev`。
而在真實的 **BMC（如 AST2600 / OpenBMC）或嵌入式 SoC** 韌體開發中，工程師每天處理的是：
1. **暫存器操作（MMIO Register Map、Bitwise 操作、W1C 中斷狀態清除、Magic Key 防誤觸機制）**
2. **Linux 裝置模型（Platform Bus 與 Device Tree 硬體描述分離）**
3. **中斷上下文與非同步處理（Top-Half 原子環境 vs Bottom-Half Workqueue 排程環境）**
4. **Race Condition 與同步鎖選擇（`spin_lock_irqsave` vs `mutex`）**
5. **User-space 與 Kernel-space 高效通訊（`ioctl`、`sysfs`、`debugfs`、以及零輪詢消耗的 `poll` + `wait_queue`）**
6. **硬體保護閉迴路（Watchdog Keepalive 餵狗機制與過溫自動全速風扇保護）**

本專案在**不需要購買實體開發板**的前提下，於 Kernel 內部實作了一顆行為擬真的 16-Register 虛擬 BMC 監控晶片，並在 GitHub Actions 雲端真實 Ubuntu Kernel 中完成編譯與 `insmod` 動態掛載驗證。

---

## 第二章：八大核心技術逐步拆解（對照程式碼）

### 1. 硬體暫存器抽象與 W1C / Magic Key（`driver/vbmc_regs.h`、`vbmc_writel_locked`）
- **MMIO (Memory-Mapped I/O)**：真實晶片會把控制暫存器映射到實體記憶體位址（例如 `0x1e78a000`）。CPU 不能直接用一般指標亂讀寫（會被編譯器最佳化重排或 Cache 吃掉），必須透過 `devm_ioremap_resource()` 映射成 `void __iomem *`，並用 `ioread32()` / `iowrite32()` 存取。
- **Write-1-to-Clear (W1C)**：見 `VBMC_REG_IRQ_STATUS`（`priv->sim_regs[...] &= ~val`）。
  - *為什麼硬體中斷暫存器都設計成 W1C 而不是直接覆寫 `0`？*
  - **關鍵答案**：如果採用「讀出 -> 清掉某個 bit -> 寫回 (Read-Modify-Write)」，在「讀出後、寫回前」的極短時間內若硬體剛好又觸發另一個新的中斷 bit，CPU 寫回舊值就會把新發生的中斷覆蓋吃掉（Race Condition）！設計成 **寫 `1` 只清除對應的 bit，寫 `0` 的 bit 完全不受影響**，軟體只要單次寫入 `ack_mask` 就能安全清除已處理的中斷。
- **Watchdog Magic Key**：見 `VBMC_REG_WDT_KEY`。為了防止程式指標亂跳（Runaway Pointer）意外改寫看門狗倒數時間或誤餵狗，真實 SoC 規定必須先寫入特定解鎖碼 `0x5A5AA5A5` 才能修改 `WDT_LOAD`，寫入 `0x76543210` 才能重新載入倒數計數器。

### 2. Platform Driver 與 Device Tree 綁定（`vbmc_probe`、`dts/vbmc-guardian-overlay.dts`）
- 早期 Linux 核心充斥大量寫死硬體位址的 C 檔；現代嵌入式 Linux 採用 **Device Tree (`.dts`)** 描述硬體位址（`reg`）、中斷號與參數（如 `timeout-sec`）。
- 驅動程式透過 `of_match_table` 宣告 `.compatible = "acme,vbmc-guardian"`。當 Kernel 解析完 DTB 發現相符字串，就會自動呼叫 `vbmc_probe()`。
- **雙模技巧**：在沒有該 Device Tree 節點的 x86_64 PC 上，`vbmc_module_init()` 會透過 `platform_device_register_simple()` 自動註冊一個同名虛擬裝置，觸發相同的 `vbmc_probe()` 流程。

### 3. `devm_*` 資源託管機制（Managed Device Resources）
- 在 `vbmc_probe()` 中我們使用 `devm_kzalloc()`、`devm_ioremap_resource()`、`devm_watchdog_register_device()`。
- 傳統 `kzalloc()` 若在 `probe` 中途失敗或 `remove` 卸載時漏寫 `kfree()`，就會造成 Kernel Memory Leak。`devm_*` 把資源生命週期綁定在 `struct device` 上，只要 `probe` 失敗回傳負數錯誤碼或模組卸載，Kernel 會自動依反序釋放記憶體。

### 4. Top-Half（Timer / 中斷上下文）vs Bottom-Half（Workqueue 程序上下文）
- **Top-Half (`vbmc_timer_cb`)**：執行於 **SoftIRQ（Atomic Context 原子上下文）**。
  - **鐵律**：絕對**不能睡眠（Cannot Sleep）**！因此不能呼叫 `mutex_lock()`、`msleep()`、`copy_to_user()` 或耗時 I/O。
  - 它的職責只有：快速更新硬體狀態、栓鎖（Latch）中斷旗標、呼叫 `wake_up_interruptible()` 喚醒等待佇列，以及呼叫 `schedule_work(&priv->alert_work)` 把後續任務交給 Bottom-Half。
- **Bottom-Half (`vbmc_alert_work_fn`)**：由 Kernel 背景執行緒（`kworker`）在 **Process Context（程序上下文）** 執行，允許睡眠或執行較複雜的韌體保護策略（例如偵測到 `TEMP_CRIT` 立即強制開啟 `VBMC_CTRL_FAN_BOOST` 100% 緊急風扇轉速）。

### 5. `spin_lock_irqsave` vs `mutex` 同步鎖選擇
- **`priv->reg_lock` (`spinlock_t`)**：因為暫存器同時會被 User-space 系統呼叫（Process Context）與 `vbmc_timer_cb`（SoftIRQ Atomic Context）存取！如果 Process Context 拿著一般鎖時被 Timer 中斷搶佔，Timer 又想拿同一把鎖就會發生 **Deadlock（死結）**。因此必須使用 `spin_lock_irqsave()`（禁用本地中斷並自旋等待），且臨界區（Critical Section）必須極短、不可睡眠。
- **`priv->ioctl_lock` (`struct mutex`)**：專門用來序列化多個 User-space 行程同時呼叫 `ioctl` 的操作，在等待期間可讓出 CPU（Sleeping Lock）。

### 6. User-Kernel 四大介面比較与實作
| 介面 | 本專案實作位置 | 適用場景 |
| :--- | :--- | :--- |
| **CharDev + `ioctl`** | `/dev/vbmc0` (`vbmc_chr_ioctl`) | 結構化雙向控制與批量讀取（使用 `copy_from_user` / `copy_to_user` 安全跨界拷貝） |
| **`poll()` + Wait Queue** | `vbmc_chr_poll` + `event_wq` | **事件驅動通知**：Daemon 平時睡眠 0% CPU，硬體發中斷瞬間 `<1ms` 喚醒 |
| **Sysfs** | `/sys/devices/.../telemetry/*` | 單一數值屬性（遵循「一個檔案一個值」原則，方便 Shell 腳本監控） |
| **Debugfs (`seq_file`)** | `/sys/kernel/debug/vbmc_guardian/regdump` | 研發除錯專用（如整張 Hex Register Dump），不作為正式穩定 ABI |

### 7. `container_of` 巨集——Linux 物件導向的靈魂
在 C 語言沒有 `class` 繼承，Linux Kernel 將子元件（如 `struct work_struct alert_work`、`struct timer_list sim_timer`、`struct miscdevice miscdev`）直接內嵌在 `struct vbmc_priv` 裡。
當 Callback 只拿到成員指標 `struct work_struct *work` 時，利用編譯期欄位偏移量（`offsetof`）反推回外層大結構體位址：
```c
struct vbmc_priv *priv = container_of(work, struct vbmc_priv, alert_work);
```

### 8. 驅動卸載順序（Teardown Ordering）防範 Use-After-Free
見 `vbmc_teardown()`：
1. 先呼叫 `del_timer_sync(&priv->sim_timer)`：確保 Top-Half 計時器已經完全停止，不會再排入新的 Work。
2. 再呼叫 `cancel_work_sync(&priv->alert_work)`：確保已經排隊或正在執行的 Bottom-Half Work 完全跑完。
3. 最後註銷 `debugfs`、`sysfs`、`miscdevice`，最後由 `devm` 釋放 `priv` 記憶體。
*若順序顛倒先刪 Work 再刪 Timer，Timer 可能在最後一刻又 `schedule_work` 存取已釋放的記憶體，引發 Kernel Panic (Oops)！*

---

## 第三章：面試實戰 Top 8 必考問答題庫

1. **Q：為什麼在 `ioctl` 裡不能直接把 User-space 傳來的指標轉型取值（`*(int *)arg`），一定要用 `copy_from_user` / `copy_to_user`？**
   - **A**：第一是**安全性與權限檢查**（防止惡意程式傳入 Kernel 位址空間指標進行任意讀寫提權，以及現代 CPU SMAP/PAN 硬體防護會直接觸發 Fault）；第二是**分頁錯誤處理（Page Fault Handling）**，User-space 記憶體可能被 Swap 出去或尚未配置實體頁，`copy_from_user` 內部有 Exception Table 機制能安全處理 Page Fault 並回傳未拷貝位元組數（此時驅動回傳 `-EFAULT`），不會導致整個 Kernel Crash。

2. **Q：你的 BMC Daemon 是怎麼得知硬體過溫的？用 `while(1) { read(); sleep(1); }` 輪詢有什麼缺點？**
   - **A**：輪詢會在無事發生時浪費 CPU 與匯流排頻寬，且反應延遲高達 `sleep` 週期（例如 1 秒）。本專案實作了 `vbmc_chr_poll()` 搭配 `wait_queue_head_t`。`vbmc_daemon` 呼叫 `poll()` 後進入可中斷睡眠（`TASK_INTERRUPTIBLE`）；一旦硬體栓鎖新的 `IRQ_STATUS`，驅動呼叫 `wake_up_interruptible(&priv->event_wq)`，Daemon 會在微秒～毫秒等級立即被排程器喚醒讀取事件並以 W1C 清除中斷。

3. **Q：Spinlock 與 Mutex 差在哪？如果在 Spinlock 裡面呼叫 `copy_to_user()` 會發生什麼事？**
   - **A**：Mutex 拿不到鎖時會讓行程睡眠（Context Switch），只能用在 Process Context；Spinlock 拿不到鎖時會忙等（Busy-wait），可用於中斷/Timer 等 Atomic Context。**絕對不能在持有 Spinlock 時呼叫 `copy_to_user()`**！因為 User 記憶體若發生 Page Fault 需要讀磁碟/配置頁面時會觸發睡眠排程（`schedule()`），在禁用搶佔/中斷的 Spinlock 內睡眠會觸發 `BUG: scheduling while atomic` 甚至系統死鎖。所以 `vbmc_collect_telemetry()` 先在鎖內把暫存器快照到 Stack 區域變數，解鎖後才呼叫 `copy_to_user()`！

4. **Q：Linux Watchdog 的「Magic Close」是什麼？為什麼關閉 `/dev/watchdog` 不會預設停用看門狗？**
   - **A**：如果負責餵狗的 Daemon 因為 Segmentation Fault 當機，Linux Kernel 在清理死掉行程時會自動關閉所有開啟的 File Descriptor（觸發 `.release`）。如果關閉檔案就自動停用硬體看門狗，那 Daemon 崩潰後系統就失去保護了！因此支援 `WDIOF_MAGICCLOSE` 的看門狗規定：只有在 `close()` 前明確寫入大寫字元 `'V'`（或如我們 Daemon 捕捉 `SIGTERM` 明確設定 Timeout=0），才視為「正常停用」，否則看門狗會繼續倒數直到觸發系統重啟。

5. **Q：什麼是 Watchdog 的 Bark（預警中斷）與 Bite（咬死重置）？**
   - **A**：在伺服器 BMC 與車規系統中，如果看門狗直接硬體 Reset（Bite），RAM 裡當機瞬間的 Call Stack 與日誌就全沒了。因此硬體會在倒數歸零前幾秒（例如本專案 `VBMC_WDT_BARK_MARGIN_S = 3s`）先發送一個 **Bark 中斷（或 NMI）**，讓韌體有機會把 Crash Dump / SEL (System Event Log) 寫入非揮發記憶體，若仍無法恢復，倒數到 `0` 才觸發 **Bite** 重置系統。

---

## 第四章：履歷（Resume）專案描述範本

你可以直接將以下條列放入你的中/英文履歷：

**中文版：**
- **Linux 虛擬 BMC 硬體監控與看門狗驅動套件 (`vbmc_guardian`)**
  - 開發 Linux Kernel Platform Driver，支援 Device Tree (`of_match_table`) 綁定與 16 個模擬 MMIO 硬體暫存器（含 W1C 中斷狀態清除與 Watchdog Magic Key 保護機制）。
  - 設計 Top-Half (`timer_list` + `spin_lock_irqsave`) 與 Bottom-Half (`workqueue`) 分離架構，於偵測臨界過溫事件時自動觸發 100% 緊急風扇轉速保護。
  - 實作 `/dev/vbmc0` 字元裝置（`unlocked_ioctl`、`poll` 非同步等待佇列）、Linux Watchdog 子系統整合、`sysfs` 感測器節點與 `debugfs` (`seq_file`) 暫存器傾印介面。
  - 以 C 語言開發事件驅動 User-space 監控 Daemon (`poll` + Watchdog Keepalive) 與故障注入測試工具，並建置 GitHub Actions 於 Ubuntu 22.04/24.04 核心自動完成 `.ko` 編譯與動態掛載整合測試。

**English Version:**
- **Linux Virtual BMC Hardware Monitor & Watchdog Driver (`vbmc_guardian`)**
  - Developed an out-of-tree Linux `platform_driver` with Device Tree binding and a 64-byte MMIO register abstraction featuring Write-1-to-Clear (W1C) IRQ latching and magic-key watchdog protection.
  - Architected atomic top-half timer sampling (`spin_lock_irqsave`) paired with a bottom-half `workqueue` failsafe that autonomously engages 100% emergency fan boost upon critical thermal trips.
  - Exposed multi-layer kernel-userspace ABIs including a `miscdevice` character driver (`unlocked_ioctl`, zero-polling `poll()` via `wait_queue_head_t`), Linux Watchdog Core ops, `sysfs` telemetry attributes, and `debugfs` `seq_file` hex register dumps.
  - Built an event-driven C health monitor daemon, fault-injection CLI, and GitHub Actions CI pipeline executing automated `insmod`, `ioctl`, and `poll()` wakeup verification on live Ubuntu kernels.
