# Stage 9 Implementation Readiness Report

*   **Target Document:** `Docs/designs/wifi_mjpeg_nav_mirroring.md`
*   **Reviewed Scope:** `DetailedRange = lines 299..449` (using `FeatureRange = lines 1..298` as context)
*   **Reviewers:** `egm-implementation-readiness`, `egm-codebase-details`, `egm-style` (direct parallel dispatch against workspace `ESP-IDF 5.5.6`)
*   **Verdict:** **NOT READY (FAIL)** — **10 🔴 Blockers**, **8 🟡 Majors**, **6 🟢 Nits**

--------------------------------------------------------------------------------

## 🔴 Blockers（必須修正才能動工）

### B1. `jpeg_alloc_decoder_mem()` API 簽名錯誤（無法編譯）
*   **Sources:** `egm-codebase-details`, `egm-implementation-readiness`
*   **Locations:** Doc L184, L391 vs. `main/video_pipeline.c:838-845`
*   **Issue:** 文件寫為 2 參數 `jpeg_alloc_decoder_mem(262144, JPEG_DEC_ALLOC_INPUT_BUFFER)`，但 ESP-IDF v5.5.6 實際簽名為 3 參數：`jpeg_alloc_decoder_mem(size_t size, const jpeg_decode_memory_alloc_cfg_t *mem_cfg, size_t *allocated_size)`。
*   **Required Fix:** 改為傳入 `&in_mem_cfg`（`{.buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER}`）與 `&alloc_sz`，並以 `alloc_sz` 記錄實際容量。

### B2. `nav_stream.c` 2-Buffer Ping-Pong 存在 DMA 覆寫競態，且缺結構定義與 HTTP／斷線處理規格
*   **Sources:** `egm-codebase-details`, `egm-implementation-readiness`
*   **Locations:** Doc L175, L184, L260, L386–395 vs. `main/csi_camera.c:25, 36-38, 90-103`
*   **Issue:**
    1. 僅 2 塊 256 KB 緩衝區時，Core 1 DMA 正在解碼 `A`、且 `B` 存有完整未讀最新幀，Core 0 無第 3 塊緩衝可收下一幀，寫入 `B` 會撕裂幀或於掉包時餓死 Core 1。
    2. 省略 `nav_jpeg_frame_t` 與 `nav_stream_stats_t` 結構定義。
    3. Phase 1 HTTP 使用 `GET <path> HTTP/1.1` 漏 `Host:` 且可能觸發 `Transfer-Encoding: chunked`；單純掃描 `0xFF 0xD8..0xFF 0xD9` 會被 EXIF 縮圖或 `APPn` 中繼位元組提前截斷。
    4. `SO_RCVTIMEO = 2000 ms` 與預設阻塞 `connect()` 會卡住 `nav_stream_set_active(false)`。
*   **Required Fix:**
    1. 改為 **3 × 256 KB（768 KB PSRAM）三緩衝狀態機**（`rx_idx` / `ready_idx` / `reading_idx`），同步更新 Section 7 PSRAM 預算。
    2. 明確給出 `nav_jpeg_frame_t` 與 `nav_stream_stats_t` 結構與回傳型別。
    3. HTTP 改發 `GET <path> HTTP/1.0\r\nHost: <gw>:<port>\r\n\r\n`，優先解析 multipart `Content-Length:`（備援為跳過 `APPn`/`COM` 長度的 JPEG 標記解析器），並定義超長幀（`> 256 KB`）丟棄重同步與 Binary TCP 壞 `magic` 斷線 500 ms 重試規則。
    4. 改用非阻塞 `connect()` + `select()`（≤ 500 ms）與 `SO_RCVTIMEO = 250 ms`（或 mutex 保護下 `shutdown(s_sock, SHUT_RDWR)`）確保即時中止。

### B3. SDMMC 共用控制器卸載摧毀 Slot 1 Wi-Fi 與開機雙次 `sdmmc_host_init()` 衝突
*   **Sources:** `egm-codebase-details`
*   **Locations:** Doc L152–153, L336–340, L377 vs. `main/sd_recorder.c:535-545, 571-583, 596-604, 660-671`
*   **Issue:**
    1. `main/sd_recorder.c:571-583` 的 `unmount_sdcard()` 呼叫 `esp_vfs_fat_sdcard_unmount()`，因 `SDMMC_HOST_DEFAULT()` 綁定 `sdmmc_host_deinit`，寫入錯誤卸載 SD 卡會**直接關閉整個共用 SDMMC 控制器，立即殺死 Slot 1 `esp_hosted` Wi-Fi**。
    2. 先掛載 Slot 0 再啟動 `esp_hosted`（Slot 1）會於 ESP-IDF 5.5 觸發重複 `sdmmc_host_init()` 回傳 `ESP_ERR_INVALID_STATE`。
    3. `sd_recorder_start()` 若同步呼叫 `mount_sdcard()` 卻未在建立 `sd_writer_task` 前先設 `s_sd_mounted = true` / `s_recording = true`，背景任務會立即重複掛載。
*   **Required Fix:**
    1. 明確採用 `espressif/esp_hosted` 官方 ESP32-P4 `host_sdcard_with_hosted` 雙槽共存初始化順序（確認 `sdmmc_host_init()` 唯一擁有者，並以 `SDMMC_HOST_FLAG_DEINIT_ARG` + `sdmmc_host_deinit_slot` 或停用 `host.deinit` 防止誤關控制器）。
    2. `s_allow_remount == false` 遇到寫入錯誤時，僅執行 `avi_close()` 並清除 `s_recording` / `s_sd_mounted`，**禁止呼叫 `sdmmc_host_deinit()`**。
    3. 同步掛載成功後於 spawn `sd_writer_task` 前設好 `s_sd_mounted = true`、`s_recording = true` 並呼叫 `ensure_loop_free_space()`。

### B4. `sd_recorder_set_paused(true, 500)` 存在進行中硬體 JPEG 編碼競態、佇列排空未定與無卡 500 ms 停頓
*   **Sources:** `egm-codebase-details`, `egm-implementation-readiness`, `egm-style`
*   **Locations:** Doc L336–340, L357 vs. `main/sd_recorder.c:50, 596-608, 752-793`; `main/csi_camera.c:86-88`
*   **Issue:**
    1. `csi_capture_task`（Core 0 prio 5）可能已通過 `s_paused` 檢查正在執行 `jpeg_encoder_process()`（最長 100 ms），暫停函式未等待其結束即放行 Nav 解碼。
    2. L340 保留「寫完或立即歸還 slot」未拍板（寫完 40 格 ~7.5 MB + `fsync()` 會超過 500 ms），且 `sd_writer_task` 閒置時會在 `xQueueReceive(..., 250 ms)` 延遲反應。
    3. 無 SD 卡（`!s_sd_mounted`）時 `sd_writer_task` 未檢查 `s_paused` 會導致每次切入導航空等 500 ms；亦未同步將 `s_recording` 設為 `false` 或定義逾時回復行為。
*   **Required Fix:**
    1. 新增 `s_submit_mutex` 包覆 `s_paused` 檢查 + `jpeg_encoder_process()` + `xQueueSend(s_write_queue)`；`sd_recorder_set_paused(true, wait_ms)` 先設 `s_paused = true`、`s_recording = false`，再鎖放一次 `s_submit_mutex` 確保無進行中硬體編碼。
    2. 拍板採**立即丟棄排空**（將 `s_write_queue` 未寫入 slot 全部歸還 `s_free_queue` 後立即 `avi_close()`），並以送入 `NULL` sentinel 喚醒 `sd_writer_task`；若 `!s_sd_mounted` 則短路立即回傳 `ESP_OK`；若逾時則回復 `s_paused = false` 並中止切換至 Nav。

### B5. GT911 `bsp_touch_read_points()` 混淆「無新掃描」與「手指放開」，100 Hz 輪詢將打斷拖曳與雙指縮放
*   **Sources:** `egm-codebase-details`, `egm-implementation-readiness`
*   **Locations:** Doc L158, L347–348, L367–371 vs. `main/bsp_display.c:387-419`
*   **Issue:** 既有 `bsp_touch_read_point()` 在 `(status & 0x80) == 0`（GT911 尚未完成新掃描）與 `touch_cnt == 0`（手指放開）時皆回傳 `false`。在 100 Hz（10 ms）輪詢下會頻繁把「尚未掃描完成」誤判為放開，造成拖曳中狂發 `ACTION_UP`；且 L348 未明確指出 `(status & 0x80) != 0` 但 `count == 0` 或 `> 5` 時仍必須寫入 `0x814E = 0x00`（否則 GT911 永久停止更新）。
*   **Required Fix:** 鎖定 `bool bsp_touch_read_points(bsp_touch_frame_t *out)` 為**新樣本語意**：僅於 I2C 錯誤或 `(status & 0x80) == 0` 回傳 `false`（呼叫端保留上一狀態不做轉換）；`(status & 0x80) != 0` 時**一律清除 `0x814E = 0x00`**、將有效點數寫入 `out->count`（`0..5`，超過 5 歸 0）並回傳 `true`。

### B6. `build_ppa_srm_viewport()` Row Stride 斜切與 `768×450` 1/16 量化裁切破壞觸控對齊
*   **Sources:** `egm-codebase-details`, `egm-implementation-readiness`
*   **Locations:** Doc L177, L242, L251, L359, L408 vs. `main/video_pipeline.c:319-324, 352-421`
*   **Issue:**
    1. ESP32-P4 硬體 JPEG 解碼輸出 row stride 為 `padded_w = (w + 15) & ~15`。現有 `build_ppa_srm_viewport()` 設 `srm->in.pic_w = src_w`，會使 Phase 1 非 16 倍數寬度（如 Note 20 20:9）斜切；若改傳 `(1024, 608)` 則觸發中心裁切 `by = 4`，上下偏移 4 px 並偏移觸控 Y 座標。
    2. `768×450 → 1024×600` 經 PPA 1/16 向上量化為 `22/16 = 1.375`，會中心裁切掉 `24×14 px` 地圖邊緣並造成觸控座標錯位；且動態改 `VirtualDisplay` 解析度會觸發 Google Maps 重新配置閃爍。
*   **Required Fix:**
    1. 新增專用 `build_ppa_srm_nav_viewport(srm, src_buf, padded_w, padded_h, active_w, active_h, dst_fb)`：設 `in.pic_w = padded_w`、`in.pic_h = padded_h`、`block_offset_x/y = 0`、`block_w = active_w`、`block_h = active_h`，採等比 contain/fit 縮放（`floorf` 量化）。
    2. Phase 2 固定 `VirtualDisplay` 為 `1024×600`；頻寬降級時僅降品質（`Q=60–65`），或於 JNI 降採樣至可 1/16 精確縮放的 **`512×300`**（`scale = 2.0`，零裁切、精確 1:1 觸控）。

### B7. `video_pipeline.c` 遺漏 Step 1 排除 `VIDEO_VIEW_NAV_MAP`、`s_rgb565_buf` 跨核 Use-After-Free 與 `s_usb_decoded_valid` 殘影
*   **Sources:** `egm-codebase-details`, `egm-implementation-readiness`
*   **Locations:** Doc L358–359 vs. `main/video_pipeline.c:64, 319-344, 482-484, 677-719, 756`
*   **Issue:**
    1. `video_compositor_task()` Step 1（`video_pipeline.c:678`）目前僅判斷 `mode != VIDEO_VIEW_FRONT_ONLY`，計畫遺漏將 `VIDEO_VIEW_NAV_MAP` 納入排除，會把殘留 UVC 幀解入 `s_rgb565_buf`。
    2. Core 0 `uvc_manager_task` 熱插拔時會於 `s_uvc_stream_mutex` 下 `free(s_rgb565_buf)`，Core 1 Nav 分支未加鎖將導致 DMA Use-After-Free。
    3. Nav 覆寫 `s_rgb565_buf` 後未清除 `s_usb_decoded_valid = false`，切回 `SIDE_BY_SIDE` 時左半邊會閃現扭曲的殘留地圖畫面。
*   **Required Fix:** 更新 `video_pipeline.c:678` 同時排除 `VIDEO_VIEW_NAV_MAP`；Nav 分支以 `s_uvc_stream_mutex` 包覆 `ensure_hw_decode_buffers()` + `jpeg_decoder_process()` + `ppa_do_scale_rotate_mirror()`；進入導航或解碼導航幀時強制設 `s_usb_decoded_valid = false`。

### B8. 跨核模式切換競態、3 秒逾時遺漏恢復 SD 錄影與假逾時，以及 `CONFIG_NAV_MIRROR_ENABLE=n` 無法編譯
*   **Sources:** `egm-codebase-details`, `egm-implementation-readiness`
*   **Locations:** Doc L330, L355–360, L367–371, L377, L431 vs. `main/video_pipeline.c:812-816, 914-937`; `main/CMakeLists.txt`
*   **Issue:**
    1. Core 0（三指切換）與 Core 1（3 秒逾時）缺少互斥鎖序列化；且 L360 逾時分支漏掉 `nav_touch_tx_send_cancel()`、`nav_stream_set_active(false)` 與 `sd_recorder_set_paused(false, 0)`，將使 SD 錄影永久卡在暫停狀態。
    2. 未在每次進入 `VIDEO_VIEW_NAV_MAP` 時重設 `s_last_nav_frame_us = esp_timer_get_time()`（第二次進導航會立刻誤判逾時），也未於 `video_pipeline_start()` 初始化 `s_last_camera_mode`。
    3. 僅 `app_main.c` 檢查 `CONFIG_NAV_MIRROR_ENABLE`，`CMakeLists.txt`、`video_pipeline.c`、`vehicle_hooks.c` 皆無條件編譯／呼叫 `nav_*`，導致驗證計畫的 `=n` 回滾建置失敗。
*   **Required Fix:** 新增 `s_nav_mode_mutex` 與冪等 `video_pipeline_set_nav_mode(bool enable)` 統一供三指與逾時呼叫，進導航時重設 `s_last_nav_frame_us` 與 `s_nav_enter_ts_us`；在 `CMakeLists.txt`（`if(CONFIG_NAV_MIRROR_ENABLE)`）與所有呼叫點加上 `#if CONFIG_NAV_MIRROR_ENABLE` 守衛與無操作（no-op）備案。

### B9. 缺少可建置分階段順序（Phasing & Checkpoints）與精確建置／腳位識別字
*   **Sources:** `egm-implementation-readiness`, `egm-codebase-details`, `egm-style`
*   **Locations:** Doc L299–424 (esp. L318, L324, L330) vs. `dependencies.lock:173`, `main/CMakeLists.txt:12-30`
*   **Issue:**
    1. 16 項檔案為扁平列表，且 Items 8–10 依賴尚未建立的 Items 11–13，未切分成每階段可獨立建置驗證的 Checkpoint。
    2. `sdkconfig.defaults` 未逐腳對應 GPIO 14–19 訊號（`CLK=18, CMD=19, D0..D3=14..17, RST=54`）與具體 `CONFIG_ESP_HOSTED_*` / `CONFIG_LWIP_*` 鍵值；`CMakeLists.txt` 未寫明實際元件名（`esp_wifi_remote`, `esp_hosted`）；`idf_component.yml` 未標註本專案鎖定 ESP-IDF `5.5.6` 與版本策略。
*   **Required Fix:** 將 16 項檔案重組為 6 個順序可建置階段（Phase 1A 基礎隔離 → 1B 網路與串流模組 → 1C 管線整合與雙開關驗證 → 1.5 PC `scrcpy` 閘門 → 2A Android Server/JNI → 2B Launcher/Fallback 與文件），並補齊所有具體腳位對應、Kconfig 鍵值與 CMake `REQUIRES` 名稱。

### B10. Phase 2 Android 端建置、Shizuku IPC、JNI `rowStride`、`SETTLE` 留幀與 `MotionEvent` 合成缺口
*   **Sources:** `egm-implementation-readiness`, `egm-codebase-details`, `egm-style`
*   **Locations:** Doc L403–417
*   **Issue:**
    1. 缺少 Gradle 檔案清單、`AndroidManifest.xml`（API 33、`FOREGROUND_SERVICE_MEDIA_PROJECTION`、`ShizukuProvider`）與 Shizuku SDK 版本。
    2. 未鎖定 Shizuku 啟動與控制介面（`Shizuku.bindUserService()` + AIDL `INavServerService.aidl`）、上游 `scrcpy-server` 鎖定版本（`v3.x`）與 `libjpeg-turbo` 取得路徑。
    3. `jpeg_turbo_bridge.c` 漏傳 `Image.Plane.getRowStride()` 當作 `tjCompress2()` `pitch`（Gralloc padding 會導致斜切 JPEG）。
    4. 手指放開後 Google Maps 停止重繪，`ImageReader` 不會產出新幀——`AdaptiveJpegStreamer` 必須保留最後一張 RGBA 幀以重編 `Q=90` 關鍵幀；且 L408 寫「放開 400 ms 後補送」與規格「放開後 400 ms 內顯示」矛盾（應於無觸控 250 ms 後觸發）。
    5. 缺少 `MediaProjection` 降級之 `1024×600` `VirtualDisplay` 建立規則、Android 13 foreground service 啟動順序，以及 `UdpTouchInjector` 的 `downTime` / `PointerProperties` / 單包多點變化序列化邏輯。
*   **Required Fix:** 補齊 Phase 2 Android 明確專案結構、AIDL 契約、完整 JNI 簽名 `compressRgbaToJpeg(ByteBuffer srcRgba, int w, int h, int rowStride, int quality, ByteBuffer dstJpeg)`、RGBA 留幀 + 250 ms 觸發 `SETTLE`、明確降級 `MediaProjection` 流程與 `MotionEvent` 差分演算法。

--------------------------------------------------------------------------------

## 🟡 Majors（建議於實作前補齊）

### M1. `vehicle_hooks.c` 漏呼叫 `nav_touch_tx_tick()`、重複呼叫 `send_cancel()`、`SWITCH_LOCKED` 死鎖與斷訊退回殘留拖曳
*   **Sources:** `egm-codebase-details`, `egm-implementation-readiness`, `egm-style`
*   **Locations:** Doc L357, L367–371, L399–401 vs. `main/vehicle_hooks.c:49-151`
*   **Fix:** 每次迴圈呼叫 `nav_touch_tx_tick()` 並新增 `nav_touch_tx_has_pending()` 維持 8–10 ms 輪詢直到 3 次重傳完成；移除 `vehicle_hooks.c` 重複的 `nav_touch_tx_send_cancel()`（統一由 `video_pipeline_set_nav_mode(false)` 單一呼叫並在 `nav_touch_tx.c` 加 mutex）；`SWITCH_LOCKED` 改用 `esp_timer_get_time()` 計時（收到 `count == 0` 後經過 50 ms 解鎖）；若外部逾時退出 Nav 時仍在 `NAV_FORWARDING`，自動轉入 `SWITCH_LOCKED` 防止手指變背光/視角滑動。

### M2. `partitions.csv` 偏移對齊溢位（`0x12000 > 0x10000`）與 Section 7 漏列 `otadata`
*   **Sources:** `egm-codebase-details`, `egm-implementation-readiness`, `egm-style`
*   **Locations:** Doc L191, L306
*   **Fix:** 補上 `otadata`（8 KB）至 Section 7，並在 Item 1 給出明確 64 KB 對齊 CSV 表格（`nvs` `0x9000` `0x6000`、`otadata` `0xf000` `0x2000`、`phy_init` `0x11000` `0x1000`、`factory` `0x20000` `0x400000`、`ota_0` `0x420000` `0x400000`、`ota_1` `0x820000` `0x400000`）。

### M3. Kconfig `choice` 巨集誤用
*   **Sources:** `egm-codebase-details`
*   **Locations:** Doc L312, L392
*   **Fix:** Kconfig `choice` 不會產生 `CONFIG_NAV_STREAM_PROTOCOL` 值巨集；L392 改為 `#if CONFIG_NAV_PROTO_HTTP_MJPEG` / `#elif CONFIG_NAV_PROTO_BIN_TCP`。

### M4. `app_main.c` 缺 NVS 抹除重試、`esp_netif`/`esp_event` 初始化歸屬與非致命 Wi-Fi 啟動
*   **Sources:** `egm-codebase-details`, `egm-implementation-readiness`
*   **Locations:** Doc L377, L383 vs. `main/app_main.c:48-51`
*   **Fix:** 變更分割表首次開機可能觸發 `ESP_ERR_NVS_NO_FREE_PAGES` / `ESP_ERR_NVS_NEW_VERSION_FOUND`，須於 `app_main.c` 執行標準 erase-and-reinit；在 `nav_wifi_start()` 呼叫 `esp_netif_init()` + `esp_event_loop_create_default()`；將 `nav_wifi_start()` 設為**非致命**（ESP32-C6 異常時記錄警告並停用導航切換，不阻斷盲點畫面）。

### M5. `nav_wifi.c` 憑證來源衝突、空 SSID 防護、`WIFI_PS_NONE` 與斷線清閘道 IP
*   **Sources:** `egm-codebase-details`, `egm-implementation-readiness`
*   **Locations:** Doc L171, L312, L383
*   **Fix:** 鎖定 Phase 1/2 僅讀 Kconfig 憑證（NVS 鍵值移至 Future Improvements）或明確定義 NVS `"nav_wifi"` namespace；SSID 為空時跳過連線並記錄提示；強制呼叫 `esp_wifi_set_ps(WIFI_PS_NONE)` 避免 100–300 ms 省電延遲尖峰；以 `atomic_uint_fast32_t` 存放閘道 IP 並於斷線／`IP_EVENT_STA_LOST_IP` 清零。

### M6. `video_compositor_task` 缺 `jpeg_decoder_get_info()` 邊界與釋放保護、0 ms 不可見橫幅與初始連線寬限期
*   **Sources:** `egm-codebase-details`, `egm-implementation-readiness`, `egm-style`
*   **Locations:** Doc L359–360 vs. `main/video_pipeline.c:672-675`; `main/bsp_display.h:76`
*   **Fix:** 驗證 `jpeg_decoder_get_info() == ESP_OK` 且尺寸介於 `[16..1920] × [16..1088]`，所有錯誤路徑一律 `goto release` 歸還 slot；明確區分首次進導航連線寬限期（如 10 s）與收幀後斷訊逾時（3 s）；CPU 繪製 320×80 紅底斷訊橫幅時以 `bsp_display_present(disp, true)` 顯示並維持 1000 ms 再切回鏡頭。

### M7. Verification Plan 缺少測試腳本清單、客觀通過門檻與 4 項邊界測試
*   **Sources:** `egm-implementation-readiness`, `egm-style`
*   **Locations:** Doc L427–445
*   **Fix:** 將 `tools/nav_bench_sim.py` (Create) 納入 Target Files；L430 改為依 `esptool.py chip_id` 動態核對 `CONFIG_ESP32P4_REV_MIN_*`；L432 加上 `>= 64 KB` 內部 SRAM 門檻；L436 改為 60–80 cm 駕駛視距客觀路名辨識標準；補齊 4 項邊界測試（壞 `magic`/超長幀回復、導航中 USB UVC 熱插拔、雙指同時落地/放開、拖曳中三指觸發 `FLAG_CANCEL` ×3）。

### M8. 文件內殘留未定義內部代號 `(B1)`–`(M5)`
*   **Sources:** `egm-style`
*   **Locations:** Doc L341, L349, L361, L372, L378, L384, L401, L411, L417
*   **Fix:** 移除未定義的 `(B1)`–`(M5)` 標籤（或改為引用本文件 `The Problem #1`–`#5`）。

--------------------------------------------------------------------------------

## 🟢 Nits（細部打磨）

1.  **N1（L367, L370, L400）**：`vehicle_hooks.c` 10 ms 迴圈會把 8 ms 重傳量化成 10 ms，並讓 `apply_target_backlight()` 斜率快 2.5 倍；統一改為 10 ms 重傳（或重傳中用 8 ms delay）並以 25 ms 計時器節流背光斜率。
2.  **N2（L158, L348）**：在 100 Hz 導航模式下，建議先檢查 `BSP_TOUCH_INT_GPIO`（`GPIO_NUM_21`）再讀 I2C0，減少與共用 100 kHz OV02C10 ISP AE/AG 的匯流排爭用。
3.  **N3（L392–394, L400）**：`nav_stream.c` 補註 `stack 6144 bytes` 並把 `video_pipeline_notify_nav_frame()` 拉至 HTTP/TCP 共用路徑；`nav_touch_tx.c` 明確採用小端序打包與 `gw_ip == 0` 提前返回。
4.  **N4（L312）**：`main/Kconfig.projbuild` 補齊全部欄位型別、`choice` 預設值 `NAV_PROTO_HTTP_MJPEG`、`depends on NAV_MIRROR_ENABLE` 與數值 `range`。
5.  **N5（L286, L422）**：`Docs/WIFI_APPLICATIONS.md` 指定更新目標小節（`### 方案 2`），並在 `Additional Resources` 補註 `concepts_brief.md` 內手勢與本定稿之差異。
6.  **N6（L359, L372, L378, L391, L401, L407, L422, L425, L437）**：移除主觀修飾語（`徹底`、`強制落實`、`永不`、`最低延遲`、`精簡改造`、`最終拍板`），統一使用 `→`、`↔` 與 80 連字號分隔線。
