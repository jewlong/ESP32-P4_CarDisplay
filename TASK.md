# Task: ESP32-P4 USB UVC A-Pillar Blind-Spot Display

## Goal
Build a low-latency ESP-IDF project (`apillar_p4_uvc`) on Guition `JC1060P470C_I_W_Y` (V3 / 2637) that reads a USB 2.0 High-Speed UVC camera (MJPEG) and outputs a cropped, scaled, optionally mirrored live view to the 1024x600 MIPI-DSI screen for driver-side A-pillar blind-spot assistance.

## Files to Create / Maintain
- `sdkconfig.defaults` — 16MB Flash, 32MB PSRAM (200MHz), L2 Cache tuning, performance optimization, USB Host High-Speed bias.
- `main/idf_component.yml` — `idf >= 5.4.0`, `espressif/usb_host_uvc` (2.x), `espressif/esp_lcd_jd9165`.
- `main/CMakeLists.txt` — Register sources and required drivers (`esp_driver_jpeg`, `esp_driver_ppa`, `esp_driver_ledc`, `esp_lcd`, `usb_host_uvc`).
- `main/bsp_display.h` / `main/bsp_display.c` — MIPI-DSI init (2026 V2/V3 JD9165 sequence), double Framebuffer management, `GPIO 23` LEDC PWM backlight control, optional GT911 touch hooks.
- `main/video_pipeline.h` / `main/video_pipeline.c` — USB Host + UVC stream open, depth-1 latest-frame queue, HW JPEG decode to RGB565, PPA SRM (ROI crop, scale to 1024x600, `mirror_x`), draw to DSI panel. Pin USB task and video processing task to separate cores.
- `main/app_main.c` — Boot sequence, display init, backlight bring-up, start video pipeline, optional FPS/latency logging.

## Milestones & Acceptance Criteria
1. **M1 — Environment & Board Audit**
   - Verify ESP-IDF version, confirm `ESP32-P4` chip revision (if hardware connected), and locate/check V3/2026 JD9165 init sequence and exact pinout.
   - Pass: Config report printed; `idf.py set-target esp32p4` succeeds.
2. **M2 — Display Bring-Up**
   - Implement `bsp_display.c` to turn on `GPIO 23` backlight PWM and cycle solid R/G/B colors on 1024x600 MIPI-DSI.
   - Pass: `idf.py build` passes; no white screen or vertical noise band on real panel.
3. **M3 — USB UVC Enumeration & Descriptor Probe**
   - Bring up `usb_host_uvc` on the native USB HS OTG port, log all supported MJPEG resolutions & FPS of the attached camera.
   - Pass: Camera enumerates cleanly; chosen resolution/FPS (prefer 1280x720@30fps, fallback to highest supported 16-pixel-aligned MJPEG mode) opens without format error.
4. **M4 — Full Hardware Pipeline**
   - Connect `UVC -> HW JPEG -> PPA SRM -> MIPI-DSI` with depth-1 frame queue and live ROI/mirror config constants.
   - Add runtime UART stats: FPS and decode+PPA time (ms).
   - Pass: `idf.py build` succeeds cleanly; smooth low-latency preview confirmed on hardware.
5. **M5 — Vehicle Integration Hooks (Optional, after M4 passes)**
   - Add compile-time or config hooks for: (a) turn-signal optocoupler GPIO waking/dimming `GPIO 23` backlight PWM; (b) GT911 vertical swipe for brightness and horizontal swipe for PPA `block_offset_x`.

## Deliverable Format
- After each milestone, return a short digest: files changed, build result, verified API assumptions, and exact next command for me to run/flash.