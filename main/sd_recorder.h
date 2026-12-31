#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool sd_mounted;
    bool recording;
    uint32_t usb_written_frames;
    uint32_t usb_dropped_frames;
    uint32_t csi_written_frames;
    uint32_t csi_dropped_frames;
    uint32_t segment_seq;
    uint32_t free_mb;
    uint32_t total_mb;
} sd_recorder_stats_t;

/**
 * @brief Initialize PSRAM frame pool, HW JPEG encoder (for MIPI-CSI RGB565),
 *        and start the background SDMMC 4-bit auto-mount + dual-camera loop recorder task.
 *        Non-fatal if no SD card is inserted at boot (retries in background).
 */
esp_err_t sd_recorder_start(void);

/**
 * @brief Returns true if SD card is mounted and auto loop recording is active.
 */
bool sd_recorder_is_recording(void);

/**
 * @brief Pause or resume dual-camera SD loop recording (used during Navigation Mode).
 *        When pausing, blocks until any in-flight HW JPEG encode completes, drains queued
 *        frames back to the free pool, and flushes/closes open AVI segments so both the
 *        HW JPEG engine and SDMMC controller are completely idle.
 *
 * @param paused   true to pause recording, false to resume
 * @param wait_ms  Maximum wait time in ms for SD writer to acknowledge pause (0 = no wait)
 * @return ESP_OK on success, ESP_ERR_TIMEOUT if SD writer did not pause within wait_ms
 */
esp_err_t sd_recorder_set_paused(bool paused, uint32_t wait_ms);

/**
 * @brief Enable or disable background Slot 0 SD remount retries.
 *        Must be set false before initializing ESP-Hosted SDIO on Slot 1 so Slot 0
 *        never re-initializes or tears down the shared SDMMC host controller.
 */
void sd_recorder_set_remount_allowed(bool allowed);

/**
 * @brief Non-blocking submission of a compressed USB UVC MJPEG frame to the SD recorder.
 *        Drops frame immediately if SD writer queue is full (never blocks live display).
 */
void sd_recorder_submit_usb_mjpeg(const uint8_t *jpeg_data, size_t jpeg_len,
                                  uint32_t width, uint32_t height);

/**
 * @brief Non-blocking submission of a raw MIPI-CSI RGB565 frame (DMA-aligned PSRAM buffer).
 *        Hardware-encodes RGB565 -> JPEG directly into a free PSRAM recorder slot.
 *        Skips encoding immediately if SD writer queue is full (never blocks live display).
 */
void sd_recorder_submit_csi_rgb565(const void *rgb565_data, uint32_t width, uint32_t height);

/**
 * @brief Read current recorder status and counters.
 */
void sd_recorder_get_stats(sd_recorder_stats_t *out_stats);

#ifdef __cplusplus
}
#endif
