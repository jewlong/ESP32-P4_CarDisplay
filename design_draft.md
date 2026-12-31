# ESP32-P4 Wi-Fi MJPEG Google Maps 導航投屏與反向觸控設計文件

*   **Author:** User / EGM Draft
*   **Status:** Draft
*   **Date:** 2026-12-31

--------------------------------------------------------------------------------

## Overview

本文件定義在 **Guition JC1060P470C（ESP32-P4 + 板載 ESP32-C6、16 MB Flash、32 MB PSRAM、7 吋 1024×600 MIPI-DSI JD9165 面板與 GT911 電容觸控）** 上，新增 **Wi-Fi MJPEG Google Maps 導航投屏與反向觸控** 功能的系統設計。

現行韌體已實作有線 USB 2.0 High-Speed UVC 盲點攝影機、MIPI-CSI 前鏡頭與 microSD 雙鏡頭循環行車紀錄器。本功能利用板載 ESP32-C6（SDIO `esp_hosted`）連接主力手機 **Samsung Galaxy Note 20（Android 13 / One UI 5.1）** 的行動熱點，分三階段演進交付：

1.  **Phase 1（ESP32-P4 接收端驗證）**：不開發手機端程式，先以現成開源 `MediaProjection` MJPEG 投屏 App（如 ScreenStream）驗證 ESP32-P4 透過 ESP32-C6 接收 MJPEG、硬體 JPEG 解碼與 1024×600 顯示的路名可讀性與系統穩定度。
2.  **Phase 1.5（Note 20 虛擬螢幕相容性閘門）**：在開發 Phase 2 手機端前，以 PC 執行標準 `scrcpy v3.x`（`--new-display=1024x600/160` + 實體螢幕熄滅）實測 Note 20 One UI 5.1 運行 Google Maps 的相容性。
3.  **Phase 2（主力手機日常版）**：以 Shizuku / ADB（`shell` UID 2000）在手機端建立原生 `1024×600` 獨立虛擬螢幕運行 Google Maps，支援手機主螢幕自由切換其他 App、關閉實體 OLED 面板省電、觸控自適應畫質/FPS，以及由 ESP32-P4 GT911 反向注入多點觸控（拖曳平移與雙指縮放）；手機於戶外重開機無法重啟 Shizuku 時，退回標準 `MediaProjection` 純顯示投屏。

導航模式與既有盲點攝影機模式採嚴格互斥運作（透過三指輕點／滑動手勢切換）；進入導航模式時暫停 UVC 解碼與 SD 錄影，將 ESP32-P4 單一硬體 JPEG 引擎與 SDMMC 控制器讓給導航串流。

## The Problem

目標車輛沒有原廠車載導航螢幕，駕駛需要利用已安裝於 A 柱的 7 吋 1024×600 ESP32-P4 盲點顯示器來觀看並操作完整 Google Maps（含即時路況與路線規劃）。然而在既有硬體與韌體架構下，存在五項結構性障礙：

1.  **硬體不支援原生 Android Auto**：ESP32-P4 內建 H.264 硬體編碼器但沒有 H.264 硬體解碼器，無法流暢解碼 Android Auto 或標準 `scrcpy` 的 H.264 視訊流；必須改走 ESP32-P4 具備硬體解碼器的 **MJPEG** 格式。
2.  **單純手機主螢幕投屏不適合主力機日常使用**：標準 `MediaProjection` 擷取手機主螢幕，駕駛切換其他 App 會打斷地圖畫面，關閉手機螢幕則會導致投屏黑屏，且手機螢幕長亮耗電、發熱並有 OLED 烙印風險。
3.  **硬體資源與現行行車紀錄器衝突**：ESP32-P4 全晶片只有一組實體硬體 JPEG 引擎（目前由前鏡頭 MIPI-CSI 30 fps 錄影持續佔用），且 microSD（`SDMMC_HOST_SLOT_0`，目前含 5 秒重試掛載迴圈）與板載 ESP32-C6 Wi-Fi（`SDMMC_HOST_SLOT_1`）共用同一組 SDMMC 主控制器。若不進行資源隔離與重掛載控制，啟用 Wi-Fi 投屏會造成編解碼器爭搶或 SDMMC 匯流排當機。
4.  **既有觸控驅動與手勢無法支撐地圖操作**：`main/bsp_display.c` 的 GT911 驅動目前僅單點 40 Hz 輪詢且未讀取 `track_id`，無法支援 Android 雙指縮放；`main/vehicle_hooks.c` 既有的全域上下滑動（背光）與左右滑動（切換鏡頭視角）會與 Google Maps 地圖拖曳直接衝突。
5.  **Wi-Fi 頻寬與畫面需求拉扯**：ESP32-C6 經 SDIO 的持續吞吐約 15–25 Mbps，同時維持 1024×600 高畫質路名（Q≥85，單幀約 100–140 KB）與 20+ fps 流暢拖曳縮放會超出頻寬上限，需要依操作狀態動態調整壓縮品質與幀率。

## Goals

*   **Phase 1 接收端打通與可讀性驗證**：ESP32-P4 透過板載 ESP32-C6（STA 模式）自動連線 Note 20 行動熱點並指向動態閘道 IP，接收現成 App 的 MJPEG 串流並經硬體 JPEG 解碼 + PPA 輸出至 1024×600 MIPI-DSI 面板，Google Maps 路名與導航指示清晰可辨，且連續運作 30 分鐘不因 SDMMC 雙槽衝突斷線或當機。
*   **Phase 1.5 Note 20 硬體相容性確認**：在撰寫 Phase 2 手機端程式前，以 PC `scrcpy v3.x` 驗證 Note 20（Android 13 / One UI 5.1）在 `1024×600`、`160–200 DPI` 虛擬螢幕且實體螢幕熄滅狀態下，Google Maps 可連續正常渲染與操作至少 15 分鐘無黑屏凍結。
*   **Phase 2 獨立虛擬螢幕與實體偽息屏**：手機端透過 Shizuku 建立原生 `1024×600` 橫向虛擬螢幕運行 Google Maps，手機主螢幕可自由切換其他 App 或關閉實體 OLED 面板電源，不中斷 ESP32-P4 端地圖顯示。
*   **流暢多點反向觸控與自適應串流**：升級 ESP32-P4 GT911 驅動支援多點 `track_id` 追蹤與獨立低延遲觸控通道，支援 Google Maps 單指流暢拖曳與雙指縮放；巡航靜止時輸出高畫質（Q=85–90、5–8 fps）保路名清晰，觸控拖曳／縮放期間動態降畫質（Q=60–65 或降解析度由 PPA 放大）達 20–25 fps，放開手指後 400 ms 內補送高畫質關鍵幀。
*   **安全互斥切換與零拆流回切**：導航模式與攝影機模式採三指輕點／滑動互斥切換；進入導航時暫停 UVC 解碼與 SD 錄影以完整釋放硬體 JPEG 與 SDMMC 資源；切回盲點攝影機時於 1 幀內（`< 33 ms`）恢復顯示並維持 `< 80 ms` 端到端延遲目標；導航斷訊超過 3 秒顯示提示或自動切回盲點畫面。
*   **明確的戶外重開機降級行為**：當 Note 20 在戶外重開機導致 Shizuku 無法靠無線偵錯重啟時，可退回標準 `MediaProjection` 純顯示（View-only）主螢幕鏡像，維持基本看圖能力。

## Non-Goals

*   **盲點攝影機影像辨識自動切換**：不在 ESP32-P4 上執行行人／車輛偵測來自動切換導航與盲點畫面。
*   **導航模式下持續雙鏡頭 SD 錄影**：進入導航模式期間刻意暫停 SD 錄影，不追求同時雙鏡頭錄影與高頻寬 Wi-Fi MJPEG 解碼。
*   **`MediaProjection` 降級模式下的反向觸控或救援 SoftAP**：退回 `MediaProjection` 時僅提供純顯示，不實作 Android `AccessibilityService` 手勢模擬，也不在 ESP32-P4 實作 Shizuku 救援 SoftAP。
*   **原生 Android Auto 協定**：不實作 H.264 軟體解碼、AOAP/Wi-Fi P2P/Protobuf 等 Android Auto 協定棧。
*   **導航與盲點同屏分割顯示**：不支援同時解碼 USB UVC 與 Wi-Fi MJPEG 兩路影像並排輸出。
*   **跨廠牌手機消費者級零設定體驗**：聚焦個人 Samsung Note 20 主力機，不針對他牌 ROM（小米、OPPO、Vivo 等）或一鍵自動配對進行相容性封裝。

## Open Questions

*   **Question 1（板載 ESP32-C6 出廠韌體版本）**：Guition JC1060P470C 板載 ESP32-C6 預載的 `esp_hosted` slave 韌體版本尚未實機確認，需於 Phase 1 環境建置時檢查是否需要透過 ESP32-P4 OTA 或獨立 UART 燒錄對應版本。
*   **Question 2（Note 20 One UI 5.1 熄屏渲染相容性）**：Note 20 在 `VirtualDisplay` + `SurfaceControl.setDisplayPowerMode(POWER_MODE_OFF)` 組合下，Google Maps OpenGL 地圖圖層是否會受 Samsung 省電機制凍結，須由 Phase 1.5 PC `scrcpy v3.x` 實測確認。

## Critical User Journeys (CUJs)

### CUJ 1: Phase 1 接收端基準驗證（無自寫手機 App）

*   **Given**: ESP32-P4 已燒錄 Phase 1 韌體（已修改 Slot 0 SD 5 秒重試掛載邏輯並啟用 ESP32-C6 STA），Samsung Note 20 已開啟行動熱點並執行現成開源 MJPEG 投屏 App（如 ScreenStream）開啟 Google Maps。
*   **When**: 駕駛啟動 ESP32-P4 並切換進入導航模式。
*   **Then**: ESP32-P4 自動連上 Note 20 熱點並向熱點閘道 IP 拉取 MJPEG 串流，經硬體 JPEG 解碼與 PPA 輸出至 1024×600 螢幕；SD 錄影與 UVC 解碼暫停；螢幕上的 Google Maps 路名與轉彎指引清晰可辨，且持續運行 30 分鐘未發生 SDMMC 錯誤或 Wi-Fi 斷線崩潰。

### CUJ 2: Phase 2 日常啟動獨立虛擬螢幕導航與手機偽息屏

*   **Given**: Note 20 的 Shizuku 服務已啟動（出門前於 Wi-Fi 環境啟用過且手機未重開機），Note 20 開啟行動熱點維持 4G/5G 連線，ESP32-P4 處於攝影機畫面。
*   **When**: 駕駛在 Note 20 啟動 Phase 2 導航投屏服務（建立 `1024×600`、`160–200 DPI` 虛擬螢幕並開啟 Google Maps），並在 ESP32-P4 觸發切換至導航模式；接著在 Note 20 主螢幕切換至音樂／通訊 App 或啟動實體螢幕偽息屏。
*   **Then**: ESP32-P4 滿版顯示原生橫向排版的 Google Maps（無黑邊、路名清晰）；Note 20 主螢幕切換其他 App 或實體面板熄滅全黑後，ESP32-P4 上的導航畫面仍持續更新不中斷。

### CUJ 3: 導航中流暢拖曳與雙指縮放地圖

*   **Given**: ESP32-P4 正處於 Phase 2 導航模式，顯示高畫質巡航地圖（5–8 fps、Q=85–90）。
*   **When**: 駕駛在 7 吋螢幕中央區域單指拖曳查看前方路況，或以雙指捏合／展開縮放地圖，操作完成後放開手指。
*   **Then**: GT911 以多點 `track_id` 透過獨立低延遲通道即時回傳觸控事件，Note 20 精準注入 `VirtualDisplay`（不誤觸手機主螢幕）；拖曳／縮放期間手機端自動切換至低畫質高幀率模式（20–25 fps）維持跟手無明顯頓挫；放開手指後 400 ms 內自動補送高畫質關鍵幀，路名恢復清晰；且單指上下拖曳不會誤觸模式切換或背光調整。

### CUJ 4: 導航與盲點攝影機快速互斥切換及斷訊保護

*   **Given**: ESP32-P4 正處於導航模式，USB UVC 攝影機保持連線但跳過解碼、SD 錄影暫停。
*   **When**: (A) 駕駛以三指輕點／滑動切回盲點攝影機；或 (B) Note 20 斷線／熱點關閉超過 3 秒。
*   **Then**: (A) 系統立即切回先前的攝影機視角，USB UVC 畫面於 1 幀內（`< 33 ms`）恢復輸出並維持 `< 80 ms` 延遲目標，同時恢復 SD 循環錄影；(B) 超過 3 秒未收到新 MJPEG 幀時，系統不永久凍結在舊地圖，而是顯示斷訊提示並可一鍵或自動切回盲點攝影機，同時確保觸控端發送 `ACTION_CANCEL` 避免卡鍵。

### CUJ 5: 戶外手機重開機降級至標準 `MediaProjection` 純顯示

*   **Given**: Note 20 在無外部 Wi-Fi 的戶外環境意外重開機，導致 Shizuku 無法透過無線偵錯重新啟動。
*   **When**: 駕駛開啟 Note 20 行動熱點，改以標準 `MediaProjection` 模式啟動投屏，並將 ESP32-P4 切入導航模式。
*   **Then**: ESP32-P4 以同一套 MJPEG 接收與硬體解碼管線正常顯示 Note 20 主螢幕上的 Google Maps（純顯示模式，不啟用反向觸控），確保在無法使用 Shizuku 時仍可看圖導航。

## Technical Plan (Architecture)

### 1. 系統整體架構與雙核分工

```text
+-----------------------------------------------------------------------+
| Samsung Galaxy Note 20 (Android 13 / One UI 5.1)                      |
| [Mobile Hotspot (Gateway IP) + 4G/5G Cellular Data]                   |
|                                                                       |
|  Phase 1: ScreenStream (MediaProjection) -> HTTP MJPEG (:8080)        |
|  Phase 2: Shizuku UID 2000 (modified scrcpy-server + launcher)        |
|    ├── VirtualDisplay (1024x600 @ 160-200 DPI) -> Google Maps         |
|    ├── SurfaceControl.setDisplayPowerMode(POWER_MODE_OFF) [OLED off]  |
|    ├── ImageReader (RGBA_8888) -> JNI libjpeg-turbo (Adaptive Q/FPS)  |
|    │     └── Binary TCP Server (:5000) [12B hdr + Baseline JPEG]      |
|    └── UDP Touch Receiver (:5001) -> Snapshot Diff + 300ms Watchdog   |
|          └── InputManager.injectInputEvent(MotionEvent, vDisplayId)   |
|  Phase 2 Fallback (no Shizuku): MediaProjection -> same TCP :5000     |
|                                 (ignores UDP :5001, view-only)        |
+----------------------------+----------------------+-------------------+
                             | TCP (MJPEG)          ^ UDP (Touch Snapshots)
                             v                      |
+-----------------------------------------------------------------------+
| Guition JC1060P470C (ESP32-P4 + ESP32-C6 via SDMMC_HOST_SLOT_1 SDIO)  |
|                                                                       |
| [Core 0]                                                              |
|  ├── esp_hosted + esp_wifi_remote STA (auto-connects Note 20 Hotspot, |
|  │   targets dynamic ip_info.gw)                                      |
|  ├── nav_stream_rx_task (HTTP MJPEG / Binary TCP -> Depth-1 PSRAM     |
|  │   ping-pong buffers, drops stale unread frames)                    |
|  ├── vehicle_hooks_task (GT911 multi-touch burst read + track_id):    |
|  │   ├── Camera Mode: 1-finger V-swipe(BL)/H-swipe(View), 3-finger->Nav|
|  │   └── Nav Mode: 1-2 fingers -> UDP :5001 (100Hz), 3-finger->CANCEL |
|  │       + switch back to saved Camera Mode                           |
|  ├── usb_host / uvc / csi_capture (kept alive; skip decode & wake in  |
|  │   VIDEO_VIEW_NAV_MAP for <33ms zero-teardown return)               |
|  └── sd_writer_task (SDMMC_HOST_SLOT_0, boot-only mount; PAUSED in    |
|      VIDEO_VIEW_NAV_MAP to yield HW JPEG encoder & SDMMC controller)  |
|                                                                       |
| [Core 1]                                                              |
|  └── video_compositor_task (owns s_jpeg_dec, s_ppa_srm, s_rgb565_buf) |
|      ├── Camera Modes: existing UVC / CSI / Side-by-Side pipeline     |
|      └── VIDEO_VIEW_NAV_MAP:                                          |
|          nav PSRAM buf -> jpeg_decoder_get_info() -> HW JPEG decode   |
|          -> s_rgb565_buf (1024x608 padded) -> PPA SRM (1024x600)      |
|          -> MIPI-DSI back_fb -> bsp_display_present()                 |
|          (3s no-frame watchdog -> signal-lost banner / auto-return)   |
+-----------------------------------------------------------------------+
```

### 2. 模式切換與硬體資源仲裁（解決 B1、B2、M3）

1. **擴充視圖列舉與記憶前次鏡頭視角**：
   * 在 `main/video_pipeline.h` 的 `video_view_mode_t` 新增 `VIDEO_VIEW_NAV_MAP = 3`。
   * `video_pipeline_cycle_view_mode()` 僅在 3 種攝影機視角（`USB_ONLY`、`SIDE_BY_SIDE`、`FRONT_ONLY`）間循環並更新 `s_last_camera_mode`；新增 `video_pipeline_toggle_nav_mode()` 專供三指手勢在 `s_last_camera_mode` 與 `VIDEO_VIEW_NAV_MAP` 間互斥切換。
2. **確定性切換時序（無硬體 JPEG 引擎與 SDMMC 爭搶）**：
   * **Camera → Nav**：
     1. 切換 `s_view_mode = VIDEO_VIEW_NAV_MAP`，使 `uvc_frame_cb()` 與 `on_csi_frame_ready()` 立即跳過解碼排隊與 Core 1 喚醒（USB UVC 與 MIPI-CSI 維持串流不拆線）。
     2. 呼叫 `sd_recorder_set_paused(true)`：立即設定 `atomic_bool s_paused = true` 阻斷 `sd_recorder_submit_csi_rgb565()`（立刻停止 Core 0 呼叫 `s_jpeg_enc`）與 `sd_recorder_submit_usb_mjpeg()`，並等待 `sd_writer_task`（上限 500 ms）將佇列中剩餘幀寫完、同步 AVI 標頭並關閉當前分段檔案後進入閒置，徹底釋放單一硬體 JPEG 引擎與 SDMMC 控制器。
     3. 呼叫 `nav_stream_set_active(true)` 啟動接收與渲染。
   * **Nav → Camera**：
     1. 若有按壓中的觸控點，立即重送 3 次 UDP `FLAG_CANCEL` 封包並呼叫 `nav_stream_set_active(false)`。
     2. 將 `s_view_mode` 設回 `s_last_camera_mode` 並標記 `s_view_mode_dirty = true`；因 UVC 與 CSI 未曾拆流，下一個到來的鏡頭幀即可於 `< 33 ms` 內恢復畫面。
     3. 呼叫 `sd_recorder_set_paused(false)` 恢復雙鏡頭錄影（開啟新分段，不重新初始化 SD 卡）。
3. **SDMMC Slot 0 / Slot 1 初始化隔離**：
   * 在 `main/app_main.c` 開機順序中，先完成 `sd_recorder_start()` 對 `SDMMC_HOST_SLOT_0` 的**單次開機掛載嘗試**，再啟動 `nav_wifi_start()` 初始化 `SDMMC_HOST_SLOT_1` 上的 `esp_hosted` SDIO。
   * 一旦 Slot 1 Wi-Fi 啟用，將 `sd_recorder.c` 內的 `s_allow_remount` 設為 `false`，停用原本 `SD_REC_MOUNT_RETRY_MS`（5 秒）的 `mount_sdcard()` 迴圈；若寫入錯誤僅卸載並記錄警告，禁止在 Wi-Fi 運行期間重新呼叫 `sdmmc_card_init()` 重設共用 SDMMC 控制器。

### 3. GT911 多點觸控升級與三指切換狀態機（解決 B3、B4）

1. **多點 `track_id` 讀取（`main/bsp_display.h` / `main/bsp_display.c`）**：
   * 新增結構 `bsp_touch_point_t { uint8_t track_id; uint16_t x; uint16_t y; uint16_t size; }` 與 `bsp_touch_frame_t { uint8_t count; bsp_touch_point_t pts[5]; }`。
   * 新增 `bool bsp_touch_read_points(bsp_touch_frame_t *out)`：先讀 `0x814E` 狀態位元組，若 `status & 0x80` 且 `count = status & 0x0F` 介於 `1..5`，單次 I2C 突發讀取 `0x814F` 起 `8 * count` 位元組（每點 `[0]=track_id, [1..2]=x, [3..4]=y, [5..6]=size`），隨即寫 `0x814E = 0x00` 清除中斷旗標；於 400 kHz I2C0 讀取 2 指僅需約 0.4 ms，不阻塞共用的 OV02C10 SCCB。
2. **動態取樣頻率**：
   * 攝影機模式或導航模式無觸控時維持 `25 ms`（40 Hz）輪詢；導航模式偵測到接觸點時自動切換為 `10 ms`（100 Hz）取樣（並保留 `BSP_TOUCH_INT_GPIO = GPIO_NUM_21` 邊緣喚醒選項）直到全指放開。
3. **三指切換狀態機（零延遲透傳 + 安全中止）**：
   * **Camera Mode**：`count == 1` 維持既有背光／視角滑動；`count >= 3` 立即進入 `LOCKED` 狀態並切換至 `VIDEO_VIEW_NAV_MAP`，直到連續 50 ms `count == 0` 才解鎖。
   * **Navigation Mode**：
     * `count` 為 `1` 或 `2`：不加任何延遲緩衝，立即封裝 UDP 快照傳送給 Note 20（供 Google Maps 拖曳與雙指縮放）。
     * `count >= 3`：即使前 10–30 ms 已有 1–2 指先落地送出，仍立即連發 3 次帶 `FLAG_CANCEL` 的 UDP 封包取消 Google Maps 上的殘留手勢，同時切回 `s_last_camera_mode` 並進入 `LOCKED` 狀態直至所有手指離開螢幕。

### 4. 網路拓撲與雙階段傳輸協定（解決 M1、M4）

1. **熱點連線與動態閘道探索（`nav_wifi` 模組）**：
   * ESP32-P4 經 `esp_hosted` + `esp_wifi_remote` 以 Wi-Fi STA 連上 Note 20 行動熱點（SSID/密碼存放於 NVS 或編譯預設值，支援斷線自動指數退避重連）。
   * 收到 `IP_EVENT_STA_GOT_IP` 時，直接讀取 `event->ip_info.gw` 作為目標伺服器 IP，避免寫死 `192.168.43.1` 導致 Android 13 隨機熱點子網連線失敗。
2. **Phase 1 視訊協定（HTTP MJPEG，`NAV_PROTO_HTTP_MJPEG`）**：
   * 連線 `http://<gw>:8080/stream.mjpeg`（port/path 可設定以相容 ScreenStream 等現成 App）。
   * 採串流位元組狀態機掃描 `0xFF 0xD8`（SOI）至 `0xFF 0xD9`（EOI）直接寫入 DMA 對齊 PSRAM 緩衝區（跳過 multipart header 解析拷貝，上限 256 KB/幀）。
3. **Phase 2 視訊協定（Binary TCP，Port `5000`，`NAV_PROTO_BIN_TCP`）**：
   * 每幀前綴固定 12-byte 小端序標頭，後接完整 Baseline Sequential JPEG 位元組：
     ```text
     Offset  Size  Field
     0       4     magic       = 0x47504A4D ("MJPG")
     4       4     seq         = uint32 遞增幀序號
     8       4     payload_len = uint32 JPEG 長度 (1 .. 262144)
     12      N     jpeg_bytes  = Baseline DCT JPEG (4:2:0)
     ```
   * **Depth-1 最新幀緩衝**：配置 2 塊 256 KB DMA 對齊 PSRAM 緩衝區（`jpeg_alloc_decoder_mem(..., JPEG_DEC_ALLOC_INPUT_BUFFER)`），收完一幀即原子交換 `s_ready_slot` 並喚醒 Core 1；若 Core 1 尚未取走舊幀則直接覆寫未讀取的緩衝區，嚴格遵守 queue depth = 1 原則避免延遲累積。
4. **Phase 2 觸控協定（UDP，Port `5001`，ESP32-P4 → Note 20）**：
   * 固定緊湊封包（上限 38 bytes，單一 Wi-Fi 封包內送達）：
     ```text
     Offset  Size  Field
     0       2     magic   = 0x4354 ("TC")
     2       1     flags   = bit0: FLAG_CANCEL, bit1: FLAG_ACTIVE_TOUCH
     3       1     count   = 0..5 (有效觸控點數)
     4       4     seq     = uint32 遞增封包序號
     8       6*N   points[N]: { uint8 track_id; uint8 rsv; uint16 x; uint16 y; }
     ```
   * **UDP 遺失防護與看門狗**：
     * 觸控中每 10 ms 發送一次完整快照。
     * 手指全數離開（`prev_count > 0 && count == 0`）或觸發 `FLAG_CANCEL` 時，以相同 `seq` 間隔 8 ms 連續發送 **3 次**終止封包，大幅降低短促輕點（tap）遺失放開事件的機率。
     * Android 端比對 `seq` 丟棄重複與亂序封包，依前後快照的 `track_id` 集合差異合成合法的 `MotionEvent` 序列（`DOWN` / `POINTER_DOWN` / `MOVE` / `POINTER_UP` / `UP`）；若在仍有指標按壓時超過 **300 ms** 未收到新封包，看門狗自動注入 `ACTION_CANCEL` 清除狀態。

### 5. ESP32-P4 硬體解碼、對齊與斷訊保護

* **16-px 對齊與 PPA 輸出**：收到每幀導航 JPEG 時，先以 `jpeg_decoder_get_info()` 取得真實 `width × height`（支援 Phase 1 任意解析度與 Phase 2 `1024×600` 或降解析度 `768×450`），呼叫既有 `ensure_hw_decode_buffers(w, h)` 確保 `s_rgb565_buf` 滿足 16-px 補齊（如 `1024×608` = 1,245,184 bytes），解碼完成後以 `build_ppa_srm_viewport()`（`mirror_x = false`）將有效 `w × h` 區域透過 PPA SRM 輸出至 `1024×600` `back_fb` 並 `bsp_display_present(disp, false)`。
* **3 秒斷訊保護**：`video_compositor_task` 追蹤 `s_last_nav_frame_us`；若處於 `VIDEO_VIEW_NAV_MAP` 超過 3000 ms 未收到有效幀，清畫面顯示簡易斷訊提示並自動退回 `s_last_camera_mode`，避免駕駛誤信凍結的舊地圖。

### 6. Phase 2 Note 20 端架構與自適應畫質／FPS（解決 M1、M4）

1. **基於 `scrcpy-server` 改造（而非從零重寫）**：
   * 保留 `scrcpy-server` 已驗證的 Android 13 / One UI 5.1 反射封裝：`DisplayManager` 建立 `1024×600 @ 160 DPI` `VirtualDisplay`、`ActivityManager` 指定 `displayId` 啟動 `com.google.android.apps.maps`、`SurfaceControl.setDisplayPowerMode(POWER_MODE_OFF)` 熄滅實體 OLED、以及 `InputManager.injectInputEvent()` 注入目標 `virtualDisplayId`。
   * 將原本的 `MediaCodec`（H.264）管線替換為 `ImageReader (RGBA_8888, maxImages=2)` -> **JNI `libjpeg-turbo`**（`TJPF_RGBA`, `TJSAMP_420`, Baseline DCT，零 Java 層每幀配置以避免 GC 停頓）-> Binary TCP `:5000`。
2. **觸控驅動的自適應畫質／FPS 狀態機**：
   * `CRUISE`（無觸控 > 400 ms）：解析度 `1024×600`、**Q=88**、上限 **6–8 fps**（畫面無變化時不重複編碼），兼顧路名銳利度與 Note 20 散熱。
   * `INTERACTIVE`（收到 UDP `count > 0` 立即切換，放開後維持 400 ms）：切換為 **Q=62**（若實測 SDIO 頻寬低於 16 Mbps 則改採 `768×450` 由 ESP32-P4 PPA 硬體放大），上限拉升至 **22–25 fps** 以維持拖曳與雙指縮放流暢度。
   * `SETTLE`（離開 `INTERACTIVE` 瞬間）：強制觸發一張 **`1024×600`、Q=90** 關鍵幀，確保手指放開後 400 ms 內路名恢復清晰。
3. **戶外重開機降級路徑（View-Only `MediaProjection`）**：
   * 啟動器偵測 Shizuku Binder 不可用時，改以標準 `MediaProjection` 綁定同一套 `ImageReader -> JNI libjpeg-turbo -> Binary TCP :5000` 輸出（不監聽 UDP `:5001`），ESP32-P4 端無需任何額外切換邏輯即可直接顯示。

### 7. 記憶體、Flash 分割表與供電預算（解決 M5）

* **Flash 分割表（新增 `partitions.csv`，16 MB Flash）**：配置 `nvs`（24 KB）、`phy_init`（4 KB）、`factory`（4 MB）、`ota_0`（4 MB）、`ota_1`（4 MB），容納 `esp_hosted` + `esp_wifi_remote` + `lwIP` 韌體體積並保留 OTA 空間。
* **PSRAM 增量**：2 塊 256 KB 導航 RX 緩衝區（共 512 KB），解碼輸出直接複用既有 `s_rgb565_buf`（1.8 MB），相較 32 MB PSRAM 餘裕充足。
* **內部 SRAM 與供電稽核**：維持 `esp_hosted` SDIO DMA 與 lwIP 核心緩衝區位於內部 SRAM，開機與 Wi-Fi 連線後印出 `heap_caps_get_free_size(MALLOC_CAP_INTERNAL)` 監控；硬體端須配置穩定 5V / ≥3A 車用降壓供電以涵蓋 ESP32-C6 Wi-Fi TX 與 7 吋背光尖峰負載。

## Alternatives Considered

### Alternative A: 從零撰寫 Shizuku Android App（自行實作全部 Hidden API 反射）

*   **Pros**: 程式碼完全自主、不依賴上游 `scrcpy-server` 的版本結構。
*   **Cons**: 必須自行實作並除錯 Android 13 / One UI 5.1 的 `DisplayManager`、`SurfaceControl`（電源模式控制）與 `InputManager` 多點事件反射介面，開發與試錯工時大幅拉長。
*   **Reason for Rejection**: 直接基於開源 `scrcpy-server` 既有虛擬螢幕與輸入注入層進行改造（僅將輸出編碼從 `MediaCodec` 替換為 `ImageReader + JNI libjpeg-turbo`）能顯著降低 Android 隱藏 API 踩坑風險。

### Alternative B: 手機透過 USB 有線連接 ESP32-P4 替代 Wi-Fi

*   **Pros**: 傳輸延遲更低、不受車內 2.4 GHz 頻段干擾，且可同時幫 Note 20 充電。
*   **Cons**: ESP32-P4 全晶片僅具備 1 組 USB 2.0 High-Speed OTG 介面，已被有線 UVC 盲點攝影機佔用；透過外接 USB Hub 共享總線會危及 UVC 等時傳輸（Isochronous）穩定性與 `< 80 ms` 盲點延遲要求。
*   **Reason for Rejection**: 違反主盲點攝影機獨立有線低延遲的硬性約束，故改用板載 ESP32-C6 Wi-Fi 連接 Note 20 行動熱點。

### Alternative C: 純 BLE Turn-by-Turn 通知疊加（不投完整地圖）

*   **Pros**: 資料量僅數十 bytes、零頻寬與硬體 JPEG 爭搶、手機鎖屏或戶外重開機完全不受影響，且可直接作為 OSD 疊加在盲點影像角落。
*   **Cons**: 無法顯示完整路線地圖、周圍路網與即時塞車紅黃線，也無法在 7 吋大螢幕直接拖曳縮放或操作 Google Maps。
*   **Reason for Rejection**: 目標車輛無原廠導航螢幕，使用者明確要求在 7 吋面板觀看並操作完整 Google Maps；此方案保留於 Future Improvements 作為未來行車安全補強。

### Alternative D: 另購獨立無線 Android Auto Linux 車機螢幕（約 \$50 USD）

*   **Pros**: 原生 60 fps H.264 Android Auto、無須維護 Shizuku 或手機熱點，且完全不與 ESP32-P4 盲點顯示或行車紀錄器競爭資源。
*   **Cons**: 需在車內額外安裝第二塊實體螢幕，與複用既有 7 吋 A 柱顯示器的前提相悖。
*   **Reason for Rejection**: 不符合單螢幕整合目標；僅作為 Phase 1.5 若 Note 20 One UI 5.1 虛擬螢幕熄屏相容性失敗時的外部替代基準。

### Alternative E: 導航時於背景執行盲點影像辨識（行人偵測）自動切換鏡頭

*   **Pros**: 理論上可在不手動切換的情況下於偵測到側邊行人時自動切回盲點畫面。
*   **Cons**: ESP32-P4 無獨立 NPU，背景同時跑 Wi-Fi MJPEG 解碼、UVC 解碼與 CPU 推論會造成硬體資源爭搶；市區人行道行人將導致畫面頻繁誤觸閃切，而夜間／雨天或高速接近汽機車漏判則會造成安全誤導。
*   **Reason for Rejection**: 安全漏判與市區誤觸風險過高，於 Brainstorm 階段明確排除並改為手動互斥切換。

### Alternative F: 螢幕邊緣 40 px 滑動或固定角落按鈕切換模式

*   **Pros**: 邊緣滑動不遮擋地圖；固定角落按鈕單指點擊即命中且視覺明確。
*   **Cons**: 邊緣 40 px 滑動與 Google Maps 頂部搜尋列及底部行程卡片位置重疊，容易誤觸；固定角落按鈕則會永久遮蔽對應角落的 Google Maps 控制項並增加每幀 CPU 繪製與快取同步。
*   **Reason for Rejection**: 使用者選擇 **三指輕點／滑動切換**，在不遮蔽任何地圖角落且不與單指邊緣操作衝突的前提下，搭配立即補發 `FLAG_CANCEL` 避免殘留手勢。

### Alternative G: 獨立 `TCP_NODELAY` Socket 或單一多工 TCP 通道傳輸觸控事件

*   **Pros**: TCP 保證封包有序送達，斷線可由連線狀態直接偵測，單一多工 TCP 連線管理最單純。
*   **Cons**: 單一多工 TCP 會與下行 MJPEG 串流共用緩衝與 ACK 造成觸控延遲；即使獨立 `TCP_NODELAY` Socket 在 2.4 GHz 掉包時仍會因重傳造成拖曳短暫卡頓。
*   **Reason for Rejection**: 使用者選擇 **獨立 UDP 通道 + 完整手指狀態快照** 以追求最低拖曳延遲，並透過終止封包連發 3 次與 Android 端 300 ms `ACTION_CANCEL` 看門狗彌補 UDP 丟包風險。

--------------------------------------------------------------------------------

## Non-Functional Requirements

*   **Performance & Latency**:
    *   盲點攝影機切回恢復時間須 `< 33 ms`（零拆流，1 幀內恢復顯示），且維持既有 `< 80 ms` 端到端顯示延遲目標。
    *   導航巡航模式（`CRUISE`）維持 `5–8 fps`、`Q=85–90`（`1024×600` 路名可辨）；觸控拖曳／雙指縮放期間（`INTERACTIVE`）切至 `20–25 fps`、`Q=60–65`（或 `768×450` 由 PPA 放大），放開手指後 400 ms 內補送高畫質關鍵幀。
    *   導航幀緩衝嚴格維持 Depth-1（丟棄未解碼舊幀、只解最新幀），避免 Wi-Fi 抖動累積畫面延遲。
*   **Reliability & Hardware Safety**:
    *   Slot 0（microSD）僅於開機且 Slot 1（ESP32-C6 Wi-Fi）啟用前執行一次掛載；Wi-Fi 運作期間禁止呼叫 `sdmmc_card_init()` 重設共用 SDMMC 控制器。
    *   導航模式連續逾時 `> 3000 ms` 未收到新幀時，主動顯示斷訊提示並退回前次攝影機畫面，禁止無限凍結於舊地圖。
    *   UDP 觸控通道逾時 `> 300 ms` 仍處於按壓狀態時，Android 端必須自動注入 `ACTION_CANCEL` 防止地圖持續拖曳或卡鍵。
    *   硬體 5V 供電須滿足峰值 `≥ 3A`，避免 ESP32-C6 Wi-Fi TX 尖峰電流造成 USB UVC 掉線或系統重啟。
*   **Security & Local Network Scope**:
    *   導航串流與觸控埠（TCP `:5000` / `:8080`、UDP `:5001`）僅運作於 Note 20 行動熱點所構成的點對點區域網路內（WPA2/WPA3 保護），不對外網開放；熱點 SSID/密碼存於 ESP32-P4 NVS 或本機建置設定，不提交至版本控制。
*   **Rollout & Rollback**:
    *   以編譯期／NVS 功能開關（例如 `CONFIG_NAV_MIRROR_ENABLE`）隔離 Wi-Fi 導航模組；若 ESP32-C6 韌體異常或需退回純行車紀錄＋盲點模式，關閉開關即可完整恢復既有無 Wi-Fi 行為，且 `partitions.csv` 保留 `factory` + `ota_0` / `ota_1` 支援安全回滾。

### Additional Resources

*   [concepts_brief.md](./concepts_brief.md)：上游 EGM Brainstorm 多視角審查定稿與決策紀錄。
*   [Docs/WIFI_APPLICATIONS.md](./Docs/WIFI_APPLICATIONS.md)：ESP32-P4 Wi-Fi/BLE 應用規劃與方案 1–3 原始評估。
*   [AGENTS.md](./AGENTS.md)：Guition JC1060P470C 硬體腳位、建置驗證與低延遲管線約束。

### Future Improvements

*   **方向燈／實體按鍵硬體強制切盲點**：接通 [main/vehicle_hooks.h](./main/vehicle_hooks.h) 已預留的 `VEHICLE_TURN_SIGNAL_GPIO`（`GPIO_NUM_5`）光耦訊號，使導航期間打方向燈自動強制切入盲點鏡頭、熄燈延時後自動切回導航。
*   **BLE Turn-by-Turn OSD 混合備援**：在攝影機模式下於畫面角落疊加 BLE 導航轉彎箭頭與距離，兼顧看盲點時的路口提示，並作為比 `MediaProjection` 更省電的戶外重開機備援。
*   **Web UI 設定與 Wi-Fi OTA**：複用已打通的 ESP32-C6 Wi-Fi 堆疊，提供熱點 SSID/密碼網頁設定與免拆機 `.bin` OTA 韌體更新。

--------------------------------------------------------------------------------

## Detailed Implementation Plan

### Target Files to Create/Modify

#### 1. `./partitions.csv` (Create)

*   **Type / Scope**: ESP-IDF 16 MB Flash Partition Table
*   **Proposed Changes**: 定義自訂 16 MB 分割表：`nvs`（24 KB）、`otadata`（8 KB）、`phy_init`（4 KB）、`factory`（4 MB）、`ota_0`（4 MB）、`ota_1`（4 MB）。
*   **Rationale**: 加入 `esp_hosted`、`esp_wifi_remote` 與 `lwIP` 後韌體體積將超過預設 1 MB app 分區，並為後續 OTA 與回滾預留空間。

#### 2. `./main/Kconfig.projbuild` (Create)

*   **Type / Scope**: ESP-IDF Kconfig Menu
*   **Proposed Changes**: 新增 `"A-Pillar Navigation Mirroring"` 選單，包含 `NAV_MIRROR_ENABLE`（bool，預設 `y`）、`NAV_WIFI_SSID`（string，預設空字串）、`NAV_WIFI_PASSWORD`（string，預設空字串）、`NAV_STREAM_PROTOCOL`（choice：`NAV_PROTO_HTTP_MJPEG` / `NAV_PROTO_BIN_TCP`）、`NAV_HTTP_PORT`（預設 `8080`）、`NAV_HTTP_PATH`（預設 `"/stream.mjpeg"`）、`NAV_BIN_TCP_PORT`（預設 `5000`）、`NAV_TOUCH_UDP_PORT`（預設 `5001`）、`NAV_SIGNAL_LOSS_TIMEOUT_MS`（預設 `3000`）。
*   **Rationale**: 提供編譯期功能開關以支援快速回滾至無 Wi-Fi 版本，並避免將個人熱點密碼寫死於版控程式碼中。

#### 3. `./main/idf_component.yml` (Modify)

*   **Type / Scope**: ESP-IDF Component Manager Manifest
*   **Proposed Changes**: 新增 `espressif/esp_hosted` 與 `espressif/esp_wifi_remote` 相依套件（版本鎖定需與本機 ESP-IDF >= 5.4 及板載 ESP32-C6 slave 韌體相容）。
*   **Rationale**: 引入 ESP32-P4 透過 SDIO 驅動板載 ESP32-C6 的標準 `esp_wifi` 遠端控制與資料通道。

#### 4. `./sdkconfig.defaults` (Modify)

*   **Type / Scope**: ESP-IDF Default Build Configuration
*   **Proposed Changes**: 啟用自訂分割表（`CONFIG_PARTITION_TABLE_CUSTOM=y`、`CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions.csv"`）；設定 `esp_hosted` 使用 `SDMMC_HOST_SLOT_1` 與 Guition JC1060P470C 的 ESP32-C6 腳位（GPIO 14–19、EN/RST GPIO 54，燒錄前依原理圖實機核對）；保持 `esp_hosted` SDIO DMA 與 lwIP 核心緩衝區位於內部 SRAM，並調整 TCP receive window / recvmbox 參數以支撐 20+ Mbps 持續接收。
*   **Rationale**: 避免與 Slot 0 microSD 腳位衝突，並確保 SDIO Wi-Fi 吞吐不因緩衝區落入 PSRAM 而衰減。

#### 5. `./main/CMakeLists.txt` (Modify)

*   **Type / Scope**: Component Build Registration
*   **Proposed Changes**: 在 `SRCS` 加入 `"nav_wifi.c"`、`"nav_stream.c"`、`"nav_touch_tx.c"`；在 `REQUIRES` 加入 `esp_wifi`、`esp_netif`、`esp_event`、`nvs_flash`、`lwip`（以及 `esp_hosted` / `esp_wifi_remote` 對應元件名稱）。
*   **Rationale**: 將新增的導航網路、MJPEG 接收與 UDP 觸控模組納入建置與連結。

#### 6. `./main/sd_recorder.h` 與 `./main/sd_recorder.c` (Modify)

*   **Type / Scope**: Dual-Camera SD Loop Recorder (Core 0)
*   **Proposed Changes**:
    *   新增 API：`esp_err_t sd_recorder_set_paused(bool paused, uint32_t wait_ms)` 與 `void sd_recorder_set_remount_allowed(bool allowed)`。
    *   修改 `sd_recorder_start()`：在建立背景任務前先同步嘗試一次 `mount_sdcard()`，確保 Slot 0 掛載完成於 Slot 1 `esp_hosted` 初始化之前。
    *   新增 `atomic_bool s_paused` 與 `atomic_bool s_allow_remount`：`sd_recorder_submit_usb_mjpeg()` 與 `sd_recorder_submit_csi_rgb565()` 在 `s_paused == true` 時立即返回（即刻停止 Core 0 呼叫 `jpeg_encoder_process(s_jpeg_enc, ...)`）。
    *   修改 `sd_writer_task()`：進入暫停狀態時清出剩餘佇列（寫完或立即歸還 slot 至 `s_free_queue`）、對開啟中的 USB/CSI AVI 檔案執行 `avi_close()` 完整寫回標頭後發送 `s_paused_ack_sem` 並閒置等待解除暫停；在 `s_allow_remount == false` 時停用 `SD_REC_MOUNT_RETRY_MS`（5 秒）背景重試與寫入錯誤後的自動重掛載，僅卸載並記錄警告。
*   **Rationale**: 解決單一硬體 JPEG 引擎爭搶（B1）與雙槽共用 SDMMC 控制器重掛載當機風險（B2）。

#### 7. `./main/bsp_display.h` 與 `./main/bsp_display.c` (Modify)

*   **Type / Scope**: Display & GT911 Touch BSP Driver
*   **Proposed Changes**:
    *   新增常數 `BSP_TOUCH_MAX_POINTS = 5` 與結構 `bsp_touch_point_t { uint8_t track_id; uint16_t x; uint16_t y; uint16_t size; }`、`bsp_touch_frame_t { uint8_t count; bsp_touch_point_t pts[BSP_TOUCH_MAX_POINTS]; }`。
    *   新增 `bool bsp_touch_read_points(bsp_touch_frame_t *out)`：讀取 `0x814E` 狀態位元組，若 `status & 0x80` 且 `count = status & 0x0F` 為 `1..5`，以單次 I2C 突發讀取 `0x814F` 起 `8 * count` bytes 解析 `track_id` 與小端序 `x`、`y`、`size`（裁切於 `0..1023`、`0..599`），最後寫入 `0x814E = 0x00`。既有的 `bsp_touch_read_point()` 改為呼叫 `bsp_touch_read_points()` 的薄封裝。
*   **Rationale**: 提供多點座標與穩定硬體 `track_id`，支撐 Android 雙指縮放與三指模式切換（B4）。

#### 8. `./main/video_pipeline.h` 與 `./main/video_pipeline.c` (Modify)

*   **Type / Scope**: Core 0 Capture & Core 1 HW JPEG / PPA Compositor
*   **Proposed Changes**:
    *   在 `video_view_mode_t` 新增 `VIDEO_VIEW_NAV_MAP = 3`（區分 `VIDEO_VIEW_CAMERA_MODE_COUNT = 3` 與 `VIDEO_VIEW_MODE_COUNT = 4`），更新 `video_pipeline_view_mode_name()`。
    *   新增 API：`video_view_mode_t video_pipeline_toggle_nav_mode(void)`、`bool video_pipeline_is_nav_mode(void)`、`void video_pipeline_notify_nav_frame(void)`。
    *   維護 `atomic_int s_last_camera_mode`：`video_pipeline_cycle_view_mode()` 僅循環 3 種攝影機視角並更新 `s_last_camera_mode`；`video_pipeline_toggle_nav_mode()` 依確定性順序執行資源仲裁（Camera→Nav：`s_view_mode = VIDEO_VIEW_NAV_MAP` → `sd_recorder_set_paused(true, 500)` → `nav_stream_set_active(true)`；Nav→Camera：`nav_touch_tx_send_cancel()` → `nav_stream_set_active(false)` → 切回 `s_last_camera_mode` → `sd_recorder_set_paused(false, 0)`）。
    *   在 `uvc_frame_cb()` 與 `on_csi_frame_ready()` 中，當 `mode == VIDEO_VIEW_NAV_MAP` 時直接返回跳過排隊與 `s_frame_ready_sem` 喚醒（保持 USB UVC 與 MIPI-CSI 連線不拆流）。
    *   在 `video_compositor_task()` 新增 `VIDEO_VIEW_NAV_MAP` 分支：透過 `nav_stream_acquire_latest()` 取得最新導航 JPEG -> 呼叫 `jpeg_decoder_get_info()` 與 `ensure_hw_decode_buffers(w, h)`（16-px 對齊如 `1024×608`）-> `jpeg_decoder_process(s_jpeg_dec, ...)` -> `nav_stream_release_latest()` -> `build_ppa_srm_viewport(..., mirror_x=false, apply_custom_usb_roi=false)` -> `ppa_do_scale_rotate_mirror()` -> `bsp_display_present(s_cfg.display, false)`。
    *   在 `video_compositor_task()` 加入 3 秒斷訊監控：若處於 `VIDEO_VIEW_NAV_MAP` 超過 `CONFIG_NAV_SIGNAL_LOSS_TIMEOUT_MS` 未收到有效新幀，繪製斷訊提示色塊並自動切回 `s_last_camera_mode`；同時擴充 1 秒效能遙測日誌輸出導航 FPS、kbps 與解碼耗時。
*   **Rationale**: 由 Core 1 單一任務獨佔 `s_jpeg_dec`、`s_ppa_srm` 與 `s_rgb565_buf`，兼顧 `< 33 ms` 盲點回切速度與斷訊安全保護（B1、M1、M3）。

#### 9. `./main/vehicle_hooks.c` (Modify)

*   **Type / Scope**: Touch Gesture Router & Mode-Switch State Machine (Core 0)
*   **Proposed Changes**:
    *   改用 `bsp_touch_read_points(&frame)` 取代單點輪詢；在 `VIDEO_VIEW_NAV_MAP` 且有接觸或終止重傳期間改為 `10 ms`（100 Hz）取樣，其餘時間維持 `25 ms`（40 Hz）。
    *   實作狀態機（`IDLE` / `CAM_SWIPE` / `NAV_FORWARDING` / `SWITCH_LOCKED`）：
        *   任意非鎖定狀態偵測到 `frame.count >= 3`：若原為 `NAV_FORWARDING` 先呼叫 `nav_touch_tx_send_cancel()`，再呼叫 `video_pipeline_toggle_nav_mode()`，進入 `SWITCH_LOCKED` 直至連續 `>= 50 ms` `frame.count == 0` 才解鎖。
        *   `VIDEO_VIEW_NAV_MAP` 模式下：`count == 1 || count == 2` 零緩衝立即呼叫 `nav_touch_tx_send_frame(&frame)`；自按壓轉為 `count == 0` 時觸發 `nav_touch_tx_send_release()`（連發 3 次間隔 8 ms）。
        *   攝影機模式下：`count == 1` 維持既有上下滑動背光與左右滑動切換 3 種鏡頭視角。
*   **Rationale**: 徹底解除導航拖曳／雙指縮放與既有滑動手勢的衝突（B3、B4）。

#### 10. `./main/app_main.c` (Modify)

*   **Type / Scope**: Boot Orchestration
*   **Proposed Changes**: 依序執行 `nvs_flash_init()` → `bsp_display_init()` → `sd_recorder_start()`（先完成 Slot 0 單次掛載）→（若 `CONFIG_NAV_MIRROR_ENABLE`）`sd_recorder_set_remount_allowed(false)`、`nav_wifi_start()`、`nav_stream_init()`、`nav_touch_tx_init()` → `video_pipeline_start()` → `vehicle_hooks_start()`；於 `nav_wifi_start()` 前後印出 `heap_caps_get_free_size(MALLOC_CAP_INTERNAL)`。
*   **Rationale**: 強制落實 Slot 0 先於 Slot 1 初始化的硬體順序，並即時監控內部 SRAM 餘量（B2、M5）。

#### 11. `./main/nav_wifi.h` 與 `./main/nav_wifi.c` (Create)

*   **Type / Scope**: ESP32-C6 Wi-Fi STA Manager (Core 0)
*   **Proposed Changes**: 提供 `nav_wifi_start()`、`nav_wifi_is_connected()`、`nav_wifi_get_gateway_ip(uint32_t *out_ip_be)`；建立預設 Wi-Fi STA netif 連線至 Note 20 行動熱點，斷線採 1s→2s→4s→10s 指數退避自動重連，於 `IP_EVENT_STA_GOT_IP` 記錄動態 `ip_info.gw` 與連線 RSSI。
*   **Rationale**: 將 Wi-Fi 連線與 Android 13 動態熱點閘道 IP 探索獨立封裝（M4）。

#### 12. `./main/nav_stream.h` 與 `./main/nav_stream.c` (Create)

*   **Type / Scope**: Depth-1 MJPEG TCP Receiver (Core 0)
*   **Proposed Changes**:
    *   提供 `nav_stream_init()`、`nav_stream_set_active(bool active)`、`nav_stream_acquire_latest(nav_jpeg_frame_t *out)`、`nav_stream_release_latest(const nav_jpeg_frame_t *frame)`、`nav_stream_get_stats(nav_stream_stats_t *out)`。
    *   使用 `jpeg_alloc_decoder_mem(262144, JPEG_DEC_ALLOC_INPUT_BUFFER)` 配置 2 塊 256 KB DMA 對齊 PSRAM 緩衝區，以 `portMUX_TYPE` 實作 Depth-1 最新幀 ping-pong 交換（覆寫未讀舊幀、永不阻塞 Core 1）。
    *   Core 0 `nav_stream_rx_task`（prio 4, stack 6144）在 `active && nav_wifi_is_connected()` 時連線至 `<gateway_ip>`（`SO_RCVTIMEO = 2000 ms`），依 `CONFIG_NAV_STREAM_PROTOCOL` 執行：
        *   `NAV_PROTO_HTTP_MJPEG`（Phase 1）：發送 `GET <path> HTTP/1.1` 並以位元組狀態機掃描 `0xFF 0xD8`..`0xFF 0xD9` 直接寫入非使用中緩衝區。
        *   `NAV_PROTO_BIN_TCP`（Phase 2）：讀取 12-byte 小端序標頭（`magic=0x47504A4D`、`seq`、`payload_len`），驗證長度 `1..262144` 後完整讀入 JPEG 位元組並呼叫 `video_pipeline_notify_nav_frame()`。
*   **Rationale**: 單一接收模組同時支撐 Phase 1（ScreenStream）、Phase 2（Shizuku 虛擬螢幕）與 Phase 2 降級（`MediaProjection` 純顯示）。

#### 13. `./main/nav_touch_tx.h` 與 `./main/nav_touch_tx.c` (Create)

*   **Type / Scope**: Non-Blocking UDP Touch Snapshot Sender (Core 0)
*   **Proposed Changes**: 提供 `nav_touch_tx_init()`、`nav_touch_tx_send_frame(const bsp_touch_frame_t *frame)`、`nav_touch_tx_send_release()`、`nav_touch_tx_send_cancel()`、`nav_touch_tx_tick()`；以非阻塞 lwIP UDP Socket 指向 `<gateway_ip>:<CONFIG_NAV_TOUCH_UDP_PORT>`，封裝 38-byte 上限緊湊封包（`magic=0x4354`、`flags`、`count`、`seq`、`points[count]`），並在 `release`／`cancel` 時透過非阻塞狀態機以相同 `seq` 每 8 ms 補發共 3 次。
*   **Rationale**: 獨立於 TCP 視訊串流發送最低延遲的多點觸控快照，並緩解 UDP 終止封包遺失風險（B4）。

#### 14. `./android/nav_streamer/server/` (Create — Phase 2, after Phase 1.5 passes)

*   **Type / Scope**: Android Shizuku VirtualDisplay & JNI JPEG Server (Java + NDK C)
*   **Proposed Changes**:
    *   `NavServerMain.java`：基於上游 `scrcpy-server` 精簡改造，以 Shizuku `UID 2000` 建立 `1024×600`（`160–200 DPI`）`VirtualDisplay`、啟動 `com.google.android.apps.maps` 至 `virtualDisplayId`、綁定 `ImageReader(RGBA_8888, maxImages=2)`、並提供 `SurfaceControl.setDisplayPowerMode(POWER_MODE_OFF)` 切換。
    *   `AdaptiveJpegStreamer.java`：監聽 TCP `:5000`，以零配置直接緩衝呼叫 JNI `libjpeg-turbo`（`TJPF_RGBA`、`TJSAMP_420`、Baseline DCT）輸出 12-byte 標頭 + JPEG；依觸控活躍訊號執行 `CRUISE`（`Q=88`、`6–8 fps`、`1024×600`）、`INTERACTIVE`（`Q=62`、`22–25 fps`，頻寬 `< 16 Mbps` 時可切 `768×450`）與 `SETTLE`（放開 400 ms 後補送一張 `1024×600 Q=90` 關鍵幀）。
    *   `UdpTouchInjector.java`：監聽 UDP `:5001`，丟棄過期／重複 `seq`，比對前後快照 `track_id` 集合合成標準 Android `MotionEvent` 序列並呼叫 `InputManager.injectInputEvent()` 注入 `virtualDisplayId`；內建 `300 ms` 看門狗於按壓中斷訊時自動注入 `ACTION_CANCEL`。
    *   `jni/jpeg_turbo_bridge.c` 與 `CMakeLists.txt`：連結 `arm64-v8a` `libturbojpeg.so`，透過 `GetDirectBufferAddress()` 直接壓縮 `Image.Plane` 像素資料。
*   **Rationale**: 複用既有 Android 13 / One UI 5.1 反射層並消除 Java `Bitmap.compress()` GC 停頓（M1、M4）。

#### 15. `./android/nav_streamer/app/` (Create — Phase 2, after Phase 1.5 passes)

*   **Type / Scope**: Thin Android Launcher APK (Kotlin + Shizuku SDK)
*   **Proposed Changes**: `MainActivity.kt` 與 `NavForegroundService.kt`，提供啟動／停止、實體螢幕熄屏開關、DPI 選項（160/180/200）與連線狀態顯示；啟動時檢測 `Shizuku.pingBinder()`，可用時啟動 `NavServerMain` 完整模式，不可用時（戶外重開機）自動改走標準 `MediaProjection` 綁定同一套 `AdaptiveJpegStreamer` TCP `:5000` 輸出（關閉 UDP `:5001`，純顯示）。
*   **Rationale**: 提供單一入口控制與明確的戶外重開機純顯示降級路徑（M4）。

#### 16. `./Docs/WIFI_APPLICATIONS.md` (Modify)

*   **Type / Scope**: Project Architecture Documentation
*   **Proposed Changes**: 補上本正式設計文件連結，並將方案 2 的實作細節與三指切換／UDP 觸控／暫停 SD 錄影的最終拍板規格對齊。
*   **Rationale**: 保持專案文件與正式設計及實作同步。

---

### Verification Plan

*   **Compilation / Build**:
    *   實機執行 `esptool.py chip_id` 確認晶片版本與 `CONFIG_ESP32P4_REV_MIN_301=y` 一致。
    *   執行 `idf.py build` 驗證 `CONFIG_NAV_MIRROR_ENABLE=y` 與 `CONFIG_NAV_MIRROR_ENABLE=n`（回滾模式）皆零編譯與連結錯誤，且 `factory` 映像檔大小小於 4 MB。
    *   開機與 Wi-Fi 連線後檢查日誌中的 `MALLOC_CAP_INTERNAL` 剩餘內部 SRAM。
*   **Protocol & Bench Unit Verification**:
    *   在桌機以 Python 測試腳本模擬 HTTP MJPEG（Phase 1）與 Binary TCP `:5000`（Phase 2）發送不同品質（Q=62 / Q=88）與解析度（`1024×600` / `768×450`）之 Google Maps 截圖 Baseline JPEG，並開啟 UDP `:5001` 監聽腳本驗證：16-px 對齊解碼無溢位、Depth-1 丟棄舊幀、1–2 指 `track_id` 座標與放開 3 次重傳、三指觸發 `FLAG_CANCEL` ×3 與模式切換、以及斷流 3 秒後自動切回盲點畫面。
*   **Phase 1 Hardware Integration & Soak Test（Note 20 + ScreenStream）**:
    *   確認 ESP32-P4 自動連上 Note 20 熱點並解析動態閘道 IP；實測 Google Maps 日間與夜間配色在 16-bit RGB565 JD9165 面板上的路名可讀性。
    *   連續以三指手勢來回切換 `Camera <-> Nav` 20 次：確認每次進導航時 SD AVI 檔案正常封閉可播放（無損毀）、切回盲點鏡頭恢復延遲 `< 33 ms`、且在 30 分鐘持續串流壓力測試下零 SDMMC 匯流排逾時或斷線重啟。
    *   驗證「未插 SD 卡開機 + 啟用 Wi-Fi」不觸發 Slot 0 5 秒重試掛載異常。
*   **Phase 1.5 Compatibility Gate（PC `scrcpy v3.x` + Note 20）**:
    *   實作 Phase 2 Android 程式前，由電腦執行 `scrcpy --new-display=1024x600/160 --start-app=com.google.android.apps.maps` 並切換實體熄屏（`Alt+O`），在 Note 20 主螢幕切換其他 App 並操作 Google Maps 連續 15 分鐘，確認無黑屏或渲染凍結。
*   **Phase 2 End-to-End Verification（Note 20 Shizuku + GT911 + Fallback）**:
    *   驗證 `1024×600` 滿版橫向排版無黑邊、主螢幕切換其他 App 與實體 OLED 熄屏後 ESP32-P4 持續更新。
    *   驗證單指拖曳與雙指縮放（含先放第一指或先放第二指）無跳點卡鍵，觸控期間幀率提升至 `20–25 fps` 且放開後 400 ms 內畫面恢復 `Q=90` 清晰路名。
    *   拖曳中途強制關閉 Note 20 熱點：驗證 Android 300 ms 看門狗補發 `ACTION_CANCEL`，且 ESP32-P4 於 3 秒內退出凍結畫面回到盲點攝影機。
    *   無外部 Wi-Fi 環境重開機 Note 20（Shizuku 停止）：驗證啟動器自動退回標準 `MediaProjection` 純顯示，ESP32-P4 正常顯示地圖。

--------------------------------------------------------------------------------

*Drafted with EGM*
