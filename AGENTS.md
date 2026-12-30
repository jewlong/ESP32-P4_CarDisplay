# Project Rules: A-Pillar Blind-Spot Display (ESP32-P4)

## Target Hardware
- Board: Guition `JC1060P470C_I_W_Y` (`SKU: 10153004-V3 (2643)`, PCB date code `2637`)
- MCU / Memory: ESP32-P4 + ESP32-C6, 16MB Flash, 32MB PSRAM
- Display: 7-inch 1024x600 MIPI-DSI, JD9165 driver IC (2026 revised panel batch)
- Touch: GT911 capacitive touch (I2C)
- Known V1.0 schematic pins (verify against V3 board/factory zip before locking):
  - LCD Reset: `GPIO 0`
  - LCD Backlight (active high / PWM): `GPIO 23`
  - GT911 I2C: `GPIO 7` / `GPIO 8`, INT: `GPIO 21`

## Build & Verification Rules
- Target framework: ESP-IDF >= 5.4 (`idf.py set-target esp32p4`)
- Before writing code or flashing, inspect connected chip revision via `esptool.py chip_id` and match `menuconfig` silicon revision (v1.x vs v3.x batches exist in market).
- Do NOT blindly assume old V1 JD9165 init commands work on the V3/2637 panel; check local Guition factory zip or verified 2026 V2/V3 init table first.
- Always check the actual installed headers under `managed_components/` (especially `espressif/usb_host_uvc`, `esp_driver_jpeg`, `esp_driver_ppa`) before finalizing API signatures.
- After editing C/CMake/sdkconfig files, run `idf.py build` to verify zero compile/link errors.
- Ask before flashing (`idf.py flash`), erasing flash, or modifying global ESP-IDF paths.

## Architecture & Performance Constraints
- Use wired USB 2.0 High-Speed UVC (no Wi-Fi streaming) for minimum latency (< 80 ms target).
- Hardware-accelerated pipeline only: `usb_host_uvc` -> hardware JPEG decode -> PPA SRM (ROI crop + scale + mirror) -> MIPI-DSI double-buffered Framebuffer.
- Frame queue depth MUST be 1 (drop stale frame, keep newest only) to prevent latency accumulation.
- PSRAM buffers used by JPEG/PPA MUST satisfy hardware cache-line/DMA alignment.