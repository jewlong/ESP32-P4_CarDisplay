# ESP32-P4 Wi-Fi / BLE 車載應用與 Android 導航整合規劃

本文件整理 **Guition JC1060P470C（ESP32-P4 + ESP32-C6）** 在 A 柱盲點螢幕專案中，無線能力（Wi-Fi 6 / BLE）的延伸應用方向與 Android 手機導航整合評估。

> **核心原則**：主盲點鏡頭影像管線維持 **有線 USB 2.0 UVC -> 硬體 JPEG 解碼 -> PPA SRM -> MIPI-DSI**（目標延遲 < 80 ms），不走 Wi-Fi 影像串流；板載 ESP32-C6 提供的 Wi-Fi 6 / BLE 用於輔助設定、免拆機維護、車載資訊整合與導航延伸。

---

## 一、Wi-Fi / BLE 推薦應用方向

### 1. 免拆機維護與設定（最推薦）
* **手機網頁設定介面（SoftAP + Web UI）**
  * 由螢幕開啟 Wi-Fi 熱點（可設定為觸控或按鍵觸發開啟），使用手機瀏覽器直接調整：
    * ROI 裁切區域與縮放倍率
    * 左右鏡像翻轉
    * 背光亮度 / 日夜模式門檻
    * 輔助線位置
  * 設定值直接寫入 NVS，避免裝車後還需拆機接電腦改碼。
* **Wi-Fi OTA 無線韌體更新**
  * 螢幕固定在 A 柱並完成隱藏走線後，可透過手機瀏覽器上傳 `.bin`（Web OTA）或連線家用 Wi-Fi 更新韌體。
* **無線除錯與即時效能遙測（WebSocket / Telnet Log）**
  * 實車路測時透過 Wi-Fi 在手機或筆電即時監看 FPS、USB UVC 掉幀率、JPEG/PPA 耗時與系統日誌，無需在車內拉 UART 線。

### 2. 車載資訊與智慧聯動（進階功能）
* **OBD-II 車輛資訊讀取（Wi-Fi / BLE ELM327）**
  * 讀取車速、電瓶電壓、水溫、檔位等資訊，以輕量 OSD 疊加在畫面角落。
  * 可搭配自動化邏輯（例如：低速或停車時自動喚醒/調整視角、高速巡航降低亮度）。
* **畫面快照 / 事件備份下載**
  * 透過觸控或按鍵將當前 JPEG 畫面存至 SD 卡或 Flash，事後用手機連上螢幕 Wi-Fi 網頁瀏覽與下載。
* **回家自動聯動（MQTT / Home Assistant）**
  * 偵測到連上家中車庫 Wi-Fi 時，在螢幕角落跳出「開啟車庫門 / 庭院燈」快捷觸控鍵，或透過 MQTT 自動觸發智慧家庭情境。
* **自動日夜亮度切換（NTP 校時）**
  * 連上手機熱點或家用 Wi-Fi 時同步時間，依日出日落時段自動切換日間高亮度與夜間防眩光模式。

### 3. 硬體架構與效能隔離注意事項
1. **硬體分工**：ESP32-P4 本身無內建 Wi-Fi/藍牙射頻，此開發板是透過板載 **ESP32-C6** 經 SDIO 搭配 `esp_hosted` + `esp_wifi_remote` 提供 Wi-Fi 6 與 BLE 能力。
2. **避免干擾主影像管線**：
   * 平時行車建議預設**關閉 Wi-Fi**（降溫、省電、零干擾），僅在進入「設定/維護模式」或特定需求時啟用。
   * 若行車中需常駐連線（例如 OBD-II 或 BLE 導航提示），網路任務優先權須低於 `UVC -> JPEG -> PPA -> MIPI-DSI` 管線，並做好雙核任務分配。

---

## 二、Android 手機導航整合方案評估

| 方案 | 呈現方式 | 傳輸介面 | 技術可行性 | 盲點畫面影響 | 推薦程度 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **方案 1：Turn-by-Turn 疊加** | 轉彎箭頭、距離、路名、ETA（HUD/OSD 風格） | BLE / Wi-Fi | **高** | 極低（可直接疊加於盲點畫面角落） | ⭐⭐⭐⭐⭐ 最推薦 |
| **方案 2：MJPEG 地圖投屏** | 完整 Google Maps / 測速 App 畫面 | Wi-Fi | **中高** | 中（切換模式或分割顯示，5–10 FPS 即可流暢） | ⭐⭐⭐ 視需求選用 |
| **方案 3：原生 Android Auto** | 原生車機介面 | USB AOAP / Wi-Fi P2P + BT | **極低（不建議）** | 高 | ❌ 不建議 |

### 方案 1：Turn-by-Turn 導航提示疊加（最推薦）
* **原理**：Android 端安裝輕量轉發 App（透過 `NotificationListenerService` 讀取 Google Maps 通知列導航資訊），經由 **BLE**（不佔手機 Wi-Fi、最省電）或 Wi-Fi 傳送轉彎代碼、距離、路名與 ETA 至 ESP32-P4。
* **優點**：
  * 資料量極小（數十 bytes），完全不影響 USB UVC 盲點顯示效能與延遲。
  * 可直接作為 OSD 疊加在盲點影像角落，行車時同時掌握盲點與下一個路口提示。
  * 手機可自由**切換其他 App 或直接鎖屏關閉螢幕**，Google Maps 通知列的導航資訊仍會持續更新（需將轉發 App 加入電池最佳化白名單）。

### 方案 2：完整地圖畫面投放（Android 轉 MJPEG -> ESP32-P4 硬解）

> **正式設計文件與實作狀態**：完整系統架構、雙核分工、協定定義與分階段驗證計畫請見 [wifi_mjpeg_nav_mirroring.md](./designs/wifi_mjpeg_nav_mirroring.md)。**Phase 1 ESP32-P4 接收端韌體已實作**（含 `partitions.csv`、Slot 0/1 SDMMC 共存與暫停 SD 錄影、GT911 多點 `track_id` 與三指切換、Depth-1 三緩衝 HTTP MJPEG / Binary TCP 接收、UDP 多點觸控發送及 `tools/nav_bench_sim.py` 模擬腳本）。

#### 2-1. 標準作法（`MediaProjection` 主螢幕擷取）
* **原理**：Android 端利用 `MediaProjection` 擷取主螢幕畫面並壓縮為 **MJPEG**，經 Wi-Fi 串流至 ESP32-P4；ESP32-P4 利用**硬體 JPEG 解碼器 + PPA 縮放**輸出至 1024×600 螢幕。
* **特點與限制**：
  * 導航地圖僅需 5–10 FPS 即足夠流暢，能發揮 ESP32-P4 硬體 JPEG 解碼優勢。
  * **不支援切 App 與關螢幕**：切換至其他 App 時，投屏畫面會跟著切換（Android 14+ 雖有單一 App 錄製，但地圖退至背景後系統會暫停渲染）；按電源鍵關閉螢幕後，主螢幕停止繪製，投屏端會黑屏或停格。較適合搭配車上閒置備用機使用。
  * 若需從螢幕反向觸控操作手機，Android 端需額外開啟無障礙權限（Accessibility Service）。
  * 需在手機端常駐轉流 App 且螢幕常亮，手機較耗電與發熱。

#### 2-2. 進階作法：Shizuku / ADB 獨立虛擬螢幕（類似 `scrcpy` 原理）
若希望以**主力手機**投放完整 Google Maps，同時保留「手機自由切其他 App」與「關閉手機實體螢幕省電」能力，可參考開源專案 `scrcpy`（v3.0+ `--new-display` / `--turn-screen-off`）的原理，透過 **Shizuku** 在免 Root 手機上取得 **ADB（`shell` / UID 2000）等級權限**來實作。

* **為何需要 Shizuku / ADB 權限**：
  * 一般 Android App 受限於沙盒，無法建立可執行第三方 App 的獨立虛擬螢幕、無法在不休眠的前提下關閉實體螢幕，也無法跨螢幕注入觸控事件。
  * **Shizuku** 利用 Android 11+ 內建的「無線偵錯」，於本機啟動一個 `shell` 權限背景服務，讓投屏 App **免接電腦、免 Root** 即可呼叫系統隱藏 API（Hidden APIs）。
* **運作架構（手機端 -> ESP32-P4）**：
  ```text
  [Android 手機]
    ├── 主螢幕（實體面板）：自由使用其他 App，或單獨關閉面板背光（偽息屏）
    └── 獨立虛擬螢幕 (1024×600, VirtualDisplay via Shizuku)
          ├── 前景運行 Google Maps / 測速 App（原生橫向比例、不被暫停）
          ├── ImageReader 擷取畫面 (5–10 FPS) ──► 壓縮為 JPEG (MJPEG)
          └── 經 Wi-Fi (TCP/UDP) 串流 ──► [ESP32-P4 硬體 JPEG 解碼 -> MIPI-DSI 1024×600]
                                                │
          ◄── GT911 觸控座標回傳 ────────────────┘
              (Shizuku 呼叫 InputManager 指定 virtualDisplayId 注入觸控)
  ```
  1. **原生 1024×600 虛擬螢幕**：透過 `DisplayManager` 建立 `1024×600` 的 `VirtualDisplay`，與 JC1060P470C 面板 1:1 匹配；Google Maps 會自動切換為橫向寬螢幕排版，無黑邊且不需額外縮放。
  2. **獨立背景前景化**：透過指定 `displayId` 啟動 Google Maps（等同 `am start --display <id>`），地圖在虛擬螢幕中維持前景活躍狀態，手機主螢幕可獨立操作其他 App。
  3. **MJPEG 輸出（不可直接照搬 `scrcpy` 串流）**：`scrcpy` 輸出為 H.264/H.265，而 ESP32-P4 無 H.264 硬體解碼器；但可參考 `scrcpy-server` 的虛擬螢幕與輸入控制邏輯，將輸出端由 `MediaCodec (H.264)` 改為 `ImageReader -> JPEG`。
  4. **實體螢幕偽息屏**：透過反射呼叫 `SurfaceControl.setDisplayPowerMode(physicalDisplayToken, POWER_MODE_OFF)`，僅關閉手機實體面板電源（省電、降溫、防 AMOLED 烙印），不讓系統鎖屏休眠，虛擬螢幕持續渲染輸出。
  5. **獨立反向觸控（選配）**：ESP32-P4 回傳 GT911 觸控座標，手機端以 `InputManager.injectInputEvent()` 帶入 `virtualDisplayId` 精準操作虛擬螢幕中的地圖，不干擾手機主螢幕。
* **實車使用限制與注意事項**：
  * **重開機需重啟 Shizuku**：手機重開機後無線偵錯會關閉，需手動重新啟動一次 Shizuku（未重開機前，日常上下車不需重設）。
  * **廠商 ROM 相容性差異**：Pixel 與三星（One UI）相容性最佳；小米（HyperOS/MIUI）、OPPO、Vivo 等 ROM 常封鎖 ADB 模擬輸入或魔改關屏 API，需於開發者選項額外開啟「USB 偵錯（安全設定）」等權限且須實機驗證。
  * **Android 版本維護成本**：Android 14 / 15 持續變動 `SurfaceControl` / `DisplayControl` 等 Hidden API 簽名，需以 Java Reflection 做版本適配。
  * **Google Maps 單實例特性**：若在手機主螢幕再次開啟 Google Maps，系統會將地圖實例從虛擬螢幕拉回主螢幕。

#### 2-3. 「切 App / 關螢幕」能力與替代作法總覽

| 實作方式 | 切換其他 App | 關閉手機螢幕 | 適用情境與限制 |
| :--- | :---: | :---: | :--- |
| **標準 `MediaProjection`**（方案 2-1） | ❌ 畫面會跟著切 | ❌ 黑屏 / 停格 | 開發最簡單，適合搭配車上閒置備用機。 |
| **Shizuku 獨立虛擬螢幕**（方案 2-2） | ✅ 可以 | ⚠️ 可「偽息屏」 | 體驗最接近 Android Auto，免 Root，但開發與 ROM 適配門檻高。 |
| **自寫離屏繪圖 App**（MapLibre / OSM） | ✅ 可以 | ✅ 可以 | 背景 Service 直接離屏渲染地圖轉 JPEG，完全不受螢幕狀態影響，但無 Google Maps 即時路況。 |
| **Turn-by-Turn 通知轉發**（方案 1） | ✅ 可以 | ✅ 可以 | 最穩定省電，適合主力手機日常通勤使用。 |

### 方案 3：原生 Android Auto（不建議）
* **關鍵硬體限制**：ESP32-P4 內建的是 **H.264 硬體編碼器（Encoder）**，**沒有 H.264 硬體解碼器（Decoder）**。Android Auto 輸出為 H.264 視訊流，靠 ESP32-P4 純軟體解碼 1024×600 會有嚴重掉幀與卡頓。
* **協定複雜度**：Android Auto 需實作藍牙交握、Wi-Fi Direct / USB AOAP、TLS 加密通道、Protobuf 與音訊/觸控框架，ESP-IDF 目前缺乏現成原生套件，較適合 Linux/Android 車機平台。
