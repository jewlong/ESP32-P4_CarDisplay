# ESP32-P4 Wi-Fi MJPEG Google Maps 導航投屏與反向觸控

* **Author:** User / EGM Brainstorm
* **Date:** 2026-12-31

## Overview

本方案目標是在無原廠車載導航的車輛上，利用既有的 **Guition JC1060P470C（ESP32-P4 + 板載 ESP32-C6、7 吋 1024×600 MIPI-DSI 面板、GT911 電容觸控）**，透過連接主力手機 **Samsung Galaxy Note 20（Android 13 / One UI 5.1）** 開啟的行動熱點，將完整 Google Maps 畫面以 **Wi-Fi MJPEG** 串流至 ESP32-P4 硬體解碼顯示。

專案採分階段驗證與演進策略：
1. **Phase 1（ESP32-P4 接收端驗證）**：不寫手機 App，先以現成開源 `MediaProjection` MJPEG 投屏 App（如 ScreenStream）打通 `ESP32-C6 Wi-Fi -> ESP32-P4 硬體 JPEG 解碼 -> PPA -> 1024×600 MIPI-DSI` 管線，確認路名可讀性與 ESP32-C6 / SDMMC / 硬體解碼器共存穩定度。
2. **Phase 1.5（選配快速驗證閘門）**：在投入 Phase 2 手機端開發前，建議先用電腦跑 15 分鐘標準 `scrcpy v3.x`（`--new-display=1024x600/160` + 實體熄屏），提前確認 Note 20 One UI 5.1 運行 Google Maps 不會黑屏或凍結。
3. **Phase 2（主力手機日常版）**：以 Shizuku / ADB（`shell` UID 2000，優先改造 `scrcpy-server` 並搭配 JNI `libjpeg-turbo`）建立原生 `1024×600` 獨立虛擬螢幕運行 Google Maps，支援手機主螢幕自由切換其他 App、實體 OLED 面板偽息屏、動態畫質/FPS 調整，以及由 ESP32-P4 GT911 反向注入多點觸控（流暢拖曳與雙指縮放）；當手機於戶外重開機無法重啟 Shizuku 時，退回標準 `MediaProjection` **純顯示**投屏。

導航畫面與既有 USB 2.0 UVC 盲點攝影機採互斥模式：透過**螢幕上／下邊緣 40 px 滑動或角落固定觸控按鈕**切換；進入導航模式時暫停 UVC 解碼與 SD 錄影，將單一硬體 JPEG 引擎與 SDMMC 控制器完整讓給 Wi-Fi MJPEG 導航串流。

---

## Analysis

經過 6 個 Goldfish 審查視角對照現行程式碼（`main/video_pipeline.c`、`main/sd_recorder.c`、`main/csi_camera.c`、`main/vehicle_hooks.c`、`main/bsp_display.c`、`sdkconfig.defaults`）後，識別出以下阻塞級風險與架構瓶頸：

### 1. 阻塞級問題（Blockers — 動工前必須決策）

#### B1. 單一硬體 JPEG 引擎爭搶：只暫停 UVC 解碼無法釋放硬體編解碼器
* **現況事實**：ESP32-P4 全晶片只有**一組實體硬體 JPEG 引擎**（編碼與解碼互斥共用）。現行韌體已啟用雙鏡頭行車紀錄器循環錄影：`main/csi_camera.c:87` 在每一幀前鏡頭 MIPI-CSI 畫面（`SD_REC_CSI_FRAME_DIV = 1`，約 30 fps）都會呼叫 `sd_recorder_submit_csi_rgb565()`，透過 `main/sd_recorder.c:696-700`（`jpeg_new_encoder_engine`）在 Core 0 持續執行硬體 JPEG 編碼。
* **風險**：假設只暫停 USB UVC 解碼（註：USB UVC 錄影 `main/video_pipeline.c:213` 是直接存相機送來的 MJPEG 位元組，不佔用硬體 JPEG 引擎），MIPI-CSI 錄影仍會以 30 fps 持續搶佔硬體 JPEG 引擎，導致 Core 1 的 Wi-Fi 地圖解碼出現互斥鎖等待、拖曳延遲暴增或 CSI 錄影掉幀。此外 `s_jpeg_dec` 目前為 `main/video_pipeline.c:57` 內部 `static` 變數，Wi-Fi MJPEG 解碼必須整合進 `video_compositor_task` 或透過明確仲裁器共用。

#### B2. SDMMC 控制器共用衝突與當機風險（Slot 0 microSD vs Slot 1 ESP32-C6 Wi-Fi）
* **現況事實**：`main/sd_recorder.c:536-543` 將 microSD 掛載於 `SDMMC_HOST_SLOT_0`（GPIO 39–44），且在無記憶卡或寫入錯誤時，每 5 秒（`SD_REC_MOUNT_RETRY_MS = 5000`，`sd_recorder.c:612, 662`）會重試呼叫 `esp_vfs_fat_sdmmc_mount()`。而 JC1060P470C 板載 ESP32-C6 走 **`SDMMC_HOST_SLOT_1`**（GPIO 14–19，EN/RST=GPIO 54）。
* **風險**：ESP32-P4 的 Slot 0 與 Slot 1 共用**同一組 SDMMC 主控制器**。在 ESP-IDF 5.x 中，當 Slot 1 的 `esp_hosted` SDIO 運作時，Slot 0 反覆執行 `sdmmc_card_init()` / 重新掛載會觸發匯流排重設或控制器爭搶錯誤，導致 `sdio_read_task` 逾時斷線或系統 Panic。常態雙鏡頭 AVI 寫入與 Wi-Fi 高頻率收圖也會競爭 SDMMC DMA 頻寬與 Core 0 CPU。
* **對應措施**：改為開機初始化一次（Wi-Fi 運作期間禁止 5 秒盲目重新 init 記憶卡，改用輕量狀態檢查或硬體 CD 偵測），並在 Phase 1 同步壓測 Slot 0 錄影 + Slot 1 Wi-Fi 吞吐。

#### B3. 手勢衝突與行車安全隱患：「上下滑動切換」同時破壞地圖拖曳與既有背光控制
* **現況事實**：`main/vehicle_hooks.c:99-128` 目前已將**上下滑動**綁定為**調整背光亮度**，**左右滑動**綁定為**切換 3 種攝影機視角**（`USB_ONLY <-> SIDE_BY_SIDE <-> FRONT_ONLY`）。
* **風險**：在 Google Maps 導航模式下，單指上下左右拖曳本身就是地圖平移操作。若全域上下滑動用來切換模式，使用者往南北拖曳地圖時會誤跳回盲點畫面；反之變換車道想緊急切出盲點鏡頭時，也可能誤觸成拖曳地圖，造成行車安全風險。
* **對應建議**：
  1. **硬體觸發優先**：接通程式已預留的 `VEHICLE_TURN_SIGNAL_GPIO`（`GPIO_NUM_5`，`main/vehicle_hooks.h:16`）或加裝實體按鍵，打方向燈或按下按鍵時立即強制切入盲點鏡頭，訊號結束延時 `VEHICLE_TURN_HOLD_MS` 後自動切回導航。
  2. **觸控備案**：將模式切換手勢嚴格限縮於**螢幕最上／最下緣 40 px 邊緣滑動區**或角落固定熱區（避開地圖拖曳區域），並將背光滑動限縮於攝影機模式或單側邊緣。

#### B4. 既有 GT911 驅動僅支援單點輪詢，無法直接支撐多指縮放
* **現況事實**：`main/bsp_display.c:387-419`（`bsp_touch_read_point`）僅從 `0x8150` 讀取 4 bytes（單一觸控點 X/Y），忽略多點數量與 GT911 硬體 `track_id`（`0x814F + 8*i`）；且 `main/vehicle_hooks.c:13` 採 40 Hz 輪詢（`TOUCH_POLL_MS = 25` ms），未啟用 `BSP_TOUCH_INT_GPIO`（`GPIO_NUM_21`）。另外 GT911 與前鏡頭 OV02C10 共用 `I2C0`（GPIO 7/8）。
* **風險**：Android `InputManager.injectInputEvent(MotionEvent)` 要穩定支援雙指縮放，必須具備：
  * 依 GT911 `track_id` 對應穩定的 `pointerId`（否則先放開第一指會造成 ID 互換、地圖瞬間跳動或觸控卡死）。
  * 完整的狀態轉移（`ACTION_DOWN` → `ACTION_POINTER_DOWN` → `ACTION_MOVE` → `ACTION_POINTER_UP` → `ACTION_UP`），以及連線中斷時自動補發 `ACTION_CANCEL` 的看門狗機制。
  * 改為中斷觸發或觸控期間提高取樣至 80–100 Hz，並透過**獨立低延遲連線**（獨立 `TCP_NODELAY` Socket 或 UDP）傳送觸控封包，避免被 120 KB 的 MJPEG 影像封包排隊阻塞（Head-of-Line Blocking）。

---

### 2. 主要效能與工程風險（Majors）

#### M1. 頻寬、路名清晰度與跟手 FPS 的三難平衡
* **量化估算**：ESP32-P4 與 ESP32-C6 經 SDIO 的實測吞吐在實驗室上限約 30–36 Mbps（受限於 C6 單核 160 MHz 封包處理），在車內 2.4 GHz 環境搭配 Note 20 熱點省電與 SD 寫入下，持續可用頻寬約 **15–25 Mbps（1.8–3.0 MB/s）**。
* Google Maps 細小路名與線條在 JPEG 品質低於 Q=80 時會明顯模糊產生振鈴雜訊；`1024×600` 清晰文字（Q=85, 4:2:0）單幀約 **100–140 KB**，換算上限約 **10–16 fps**。此幀率在定速巡航導航足夠，但拖曳與雙指縮放時會有 150–200 ms 延遲感與頓挫。
* **硬體解碼細節**：
  * ESP32-P4 硬體 JPEG 解碼器僅支援 **Baseline Sequential JPEG**（不支援 Progressive JPEG）。
  * 因 `600` 非 `16` 的倍數，硬體解碼 `1024×600` 輸出實際為 `1024×608`（1,245,184 bytes），不可直接寫入 `1024×600` Framebuffer（1,228,800 bytes），須沿用 `main/video_pipeline.c:319` 作法，先解入 16-px 對齊的 `s_rgb565_buf`，再由 PPA SRM 裁切輸出至 `back_fb`（約 3–4 ms）。
  * 面板為 16-bit RGB565，需在 Phase 1 實測 Google Maps 日間與夜間配色是否存在低對比色階問題。
* **建議解法（動態品質／幀率自適應）**：
  * **巡航／靜止狀態**：維持 5–8 fps（或畫面有變化才送）、高畫質 **Q=85–90**，確保路名清晰並降低 Note 20 發熱。
  * **觸控拖曳／縮放期間（含放開後 400 ms 緩衝）**：動態降為 **Q=60–65**（或降至 `768×450` 由 ESP32-P4 PPA 硬體放大），將幀率拉升至 **20–25 fps** 換取跟手感，手指離開後立刻補送一張 **Q=90 清晰關鍵幀**。

#### M2. Phase 1 無法驗證 Phase 2 最關鍵的 4 個風險
* ScreenStream（`MediaProjection`）僅能驗證 ESP32-C6 Wi-Fi 穩定度、硬體 JPEG 解碼與基本畫面輸出；無法驗證：
  1. Samsung Note 20（One UI 5.1）建立 `VirtualDisplay` + `POWER_MODE_OFF` 時，Google Maps OpenGL 渲染是否黑屏或暫停。
  2. 原生 `1024×600` 橫向排版（Note 20 主螢幕為 20:9 `2400×1080`，ScreenStream 會出現黑邊或裁切，無法真實反映最終字體大小）。
  3. 雙指觸控反控延遲。
  4. Note 20 同時開 4G/5G + 熱點 + GPS + 雙螢幕渲染 + JPEG 壓縮的散熱降頻狀況。
* **解法**：在 Phase 1 與 Phase 2 之間插入 **Phase 1.5（15 分鐘 PC `scrcpy` 實測閘門）**，用電腦直接驗證 Note 20 的 `scrcpy --new-display=1024x600/160 --start-app=com.google.android.apps.maps` 與熄屏功能，通過後再動工寫 Phase 2。

#### M3. UVC 暫停與恢復應沿用既有「零拆流」模式
* 重新拆建 USB UVC 串流耗時 500–2500 ms 且會中斷 USB 行車紀錄錄影。`main/video_pipeline.c:218` 在 `VIDEO_VIEW_FRONT_ONLY` 模式下已實作「維持 USB 串流與錄影、僅於 `uvc_frame_cb()` 提前返回跳過解碼」的作法。
* 新增 `VIDEO_VIEW_NAV_MAP` 至 `video_view_mode_t`（`main/video_pipeline.h:12`）並沿用同一模式，切回盲點鏡頭可在 **< 33 ms（1 幀內）**恢復畫面。

#### M4. Note 20 熱點、Shizuku 與退回機制的實戰細節
* **Shizuku 戶外重開機悖論**：無線偵錯需連上外部 Wi-Fi 才能啟動 Shizuku，但 Note 20 開熱點時無法同時以 Wi-Fi Client 連外部網路。（補救設計：ESP32-P4 可提供一鍵「Shizuku 救援 SoftAP」模式，讓 Note 20 短暫連上 10 秒重啟 Shizuku 後，再切回手機熱點。）
* **退回 `MediaProjection` 的能力降級**：標準 `MediaProjection` 每次啟動需點系統確認彈窗、無法關閉實體螢幕，且 Android `AccessibilityService` 無法提供連續即時的雙指縮放。因此退回模式應明確定義為**純顯示（View-only）主螢幕鏡像**。
* **虛擬螢幕 DPI 與單實例拉回**：建立 `1024×600` `VirtualDisplay` 時必須顯式指定密度為 **160–200 DPI**（繼承 Note 20 原生 ~420 DPI 會導致按鈕過大佔滿螢幕）；且開車時若在手機主螢幕誤點 Google Maps，會把實例從虛擬螢幕拉回主螢幕。
* **動態閘道 IP**：Android 13 / One UI 5.1 行動熱點子網可能浮動，ESP32-P4 不可寫死 `192.168.43.1`，應直接讀取 `esp_netif_get_ip_info()` 的 `ip_info.gw`。
* **避免 Java GC 卡頓**：Phase 2 手機端不可用 `Bitmap.compress()`（每幀配置 ~2.4 MB 造成 GC 停頓），應透過 JNI 呼叫 **`libjpeg-turbo`** 直接壓縮 `ImageReader` 的 `RGBA_8888` 緩衝區（Note 20 約 3–5 ms/幀）。

#### M5. ESP32-P4 專案目前缺少的 Wi-Fi 基礎設施前置條件
* **ESP32-C6 韌體版本匹配**：`esp_hosted` 需板載 ESP32-C6 燒錄相容的 slave 韌體，出廠預載版本常不相容，需確認燒錄或 OTA 流程。
* **Flash 分割表（`partitions.csv`）**：目前專案尚未定義自訂分割表，加入 `esp_hosted` + `esp_wifi_remote` + `lwIP` 後極可能超出預設 1 MB app 分區，須先建立 16 MB 自訂分割表（例如 4 MB app 分區）。
* **內部 SRAM 稽核**：`sdkconfig.defaults:44` 將 FatFS 緩衝區保留於內部 SRAM（`CONFIG_FATFS_ALLOC_PREFER_EXTRAM=n`），而 `esp_hosted` SDIO DMA 與 lwIP 同樣吃內部 SRAM（若把 SDIO 任務堆疊移至 PSRAM 會導致吞吐腰斬），啟用 Wi-Fi 前後須檢查 `MALLOC_CAP_INTERNAL` 剩餘量。
* **車載 5V 供電餘裕**：7 吋背光 + ESP32-P4 + USB UVC + MIPI-CSI + SD 寫入 + ESP32-C6 Wi-Fi TX 尖峰電流容易造成弱供電掉壓或 USB 斷線，車充降壓模組需具備穩定 5V / ≥3A 輸出能力。

---

## Goals vs. Non-Goals

* **In-Scope Goals:**
  * Phase 1：於 ESP32-P4 打通 `ESP32-C6 STA（連 Note 20 熱點）-> MJPEG 接收 -> 硬體 JPEG 解碼 -> PPA -> 1024×600 MIPI-DSI`，以現成 App 驗證路名可讀性與雙槽 SDMMC 穩定性。
  * Phase 1.5：以 PC `scrcpy v3.x` 驗證 Note 20（Android 13 / One UI 5.1）在 `1024×600` 虛擬螢幕 + 實體熄屏下運行 Google Maps 的相容性。
  * Phase 2：以 Shizuku（優先基於 `scrcpy-server` 改造輸出 `libjpeg-turbo` MJPEG）實作原生 `1024×600` 獨立虛擬螢幕、實體偽息屏、自適應 JPEG/FPS、以及 GT911 多點觸控反控（含拖曳與雙指縮放）。
  * Phase 2 降級退回：戶外重開機無法重啟 Shizuku 時，退回標準 `MediaProjection` 純顯示（View-only）投屏。
  * 模式互斥與快速回切：導航模式與盲點鏡頭互斥（透過螢幕上／下邊緣 40 px 滑動或角落固定按鈕切換），切回盲點鏡頭維持 `< 80 ms` 延遲約束；無信號逾時（> 3 秒）自動提示或退回盲點畫面。

* **Out-of-Scope Non-Goals:**
  * 盲點攝影機影像辨識（行人／車輛偵測自動切換畫面）— 已明確取消。
  * 導航模式期間持續執行 SD 雙鏡頭錄影（改為進入導航時暫停 SD 錄影以釋放硬體 JPEG 與 SDMMC 資源）。
  * `MediaProjection` 退回模式下的無障礙反向觸控與 ESP32-P4 Shizuku 救援 SoftAP。
  * 原生 Android Auto（H.264 硬解協定）— ESP32-P4 無 H.264 硬體解碼器。
  * 導航與盲點同屏雙路即時解碼分割顯示。
  * 跨廠牌手機通用商業化封裝（目前聚焦個人 Note 20 主力機，不追求一鍵零設定消費者體驗）。

---

## Alternatives Weighed

| 候選方案 | 優點 | 拒絕或保留原因 |
| :--- | :--- | :--- |
| **從零撰寫 Shizuku Android App（自行實作全部 Hidden API 反射）** | 程式碼完全自主、不依賴外部專案。 | 需重踩 Android 13 / One UI 5.1 的 `SurfaceControl`、`DisplayManager`、`InputManager` 反射坑；相較直接改造 `scrcpy-server` 的虛擬螢幕與輸入層（僅將 `MediaCodec` 換成 `ImageReader + libjpeg-turbo`）開發成本高出數倍，故拒絕從零重寫。 |
| **手機 USB 有線連接 ESP32-P4 替代 Wi-Fi** | 延遲更低、無 2.4 GHz 干擾且可同時充電。 | ESP32-P4 僅有 1 組 USB 2.0 HS OTG 介面，已被 UVC 盲點攝影機佔用；外接 USB Hub 會危及 UVC 等時傳輸穩定度與 `< 80 ms` 目標，故拒絕。 |
| **純 BLE Turn-by-Turn 通知疊加（不投完整地圖）** | 資料量極小、無頻寬與 JPEG 爭搶、鎖屏與重開機完全不受影響、可疊加於盲點畫面角落。 | 無法滿足使用者「無原廠導航，需在 7 吋大螢幕看完整地圖與操作 Google Maps」的核心需求；但可保留作為未來安全補強或比 `MediaProjection` 更穩的降級備案。 |
| **另購獨立無線 Android Auto Linux 車機螢幕（約 $50 USD）** | 原生 60 fps H.264 Android Auto，零 Shizuku/熱點負擔，完全不干擾 ESP32-P4 盲點與行車紀錄器。 | 需在車內加裝第二塊實體螢幕，不符合使用者欲複用既有 7 吋 A 柱螢幕的前提；僅作為 Phase 1.5 若 Note 20 相容性失敗時的務實備選基準。 |

---

## Key Decisions & Staging for Next Steps

以下為本次 Brainstorm 已拍板的關鍵決策，將直接帶入 `/egm-draft` 正式設計文件：

1. **導航模式暫停 SD 錄影並解除 Slot 0 盲目重試（已拍板 — 解決 B1 / B2）**：
   * 進入導航模式（`VIDEO_VIEW_NAV_MAP`）時，**暫停 SD 錄影（包含 MIPI-CSI 硬體 JPEG 編碼與 SD 卡寫入）**並沿用既有零拆流機制跳過 UVC 解碼，使單一硬體 JPEG 引擎與 SDMMC 控制器專供 Wi-Fi MJPEG 導航串流，切回盲點鏡頭時立即恢復解碼與錄影。
   * 修改 `main/sd_recorder.c` 的 `SD_REC_MOUNT_RETRY_MS` 5 秒重試掛載邏輯，避免在 Slot 1（ESP32-C6 Wi-Fi）運作期間對 Slot 0 反覆執行 `sdmmc_card_init()` / 重新掛載造成 SDMMC 匯流排異常。
2. **非衝突模式切換手勢（已拍板 — 解決 B3）**：
   * 捨棄全域上下滑動切換，改採**螢幕上／下邊緣 40 px 滑動**或**角落固定觸控按鈕**在導航模式與盲點攝影機之間切換。
   * 導航模式下中央畫布完全讓給 Google Maps 拖曳與雙指縮放；攝影機模式維持既有 `main/vehicle_hooks.c` 的背光與視角切換手勢。`GPIO_NUM_5` 方向燈／實體按鍵保留為日後選配延伸。
3. **GT911 多點觸控升級與觸控自適應畫質／FPS（已拍板 — 解決 B4 / M1）**：
   * 升級 `main/bsp_display.c` 讀取完整 GT911 多點座標與硬體 `track_id`，搭配獨立低延遲連線（`TCP_NODELAY` 或 UDP）與 `ACTION_CANCEL` 看門狗支援雙指縮放與拖曳。
   * Phase 2 採用自適應串流：巡航靜止時輸出高畫質 **Q=85–90 @ 5–8 fps** 確保路名清晰；觸控拖曳／縮放期間動態降為 **Q=60–65（或降解析度由 PPA 放大）@ 20–25 fps** 換取跟手感，放開手指後補送一張高畫質關鍵幀。
4. **戶外重開機降級邊界（已拍板 — 解決 M4）**：
   * Note 20 於戶外重開機且無外部 Wi-Fi 可重啟 Shizuku 時，退回標準 `MediaProjection` **純顯示（View-only）**投屏，不實作無障礙手勢反控，也不將 ESP32-P4 Shizuku 救援 SoftAP 列為必選需求。
5. **進入 `/egm-draft` 與實作前的硬體前置核對（Staging Items）**：
   * 建立 16 MB 自訂 `partitions.csv`、確認板載 ESP32-C6 slave 韌體與 `esp_hosted` 版本匹配、稽核內部 SRAM 剩餘量，並確認車用 5V 供電模組可支撐 ≥3A 尖峰電流。
   * Phase 2 動工前建議執行 15 分鐘 PC `scrcpy v3.x`（`--new-display=1024x600/160` + 熄屏）驗證 Note 20 One UI 5.1 與 Google Maps 相容性。
