#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void *data;         /* DMA-accessible PSRAM RGB565 buffer */
    uint32_t width;
    uint32_t height;
    int buf_index;      /* Internal V4L2 buffer index */
} csi_frame_t;

typedef void (*csi_frame_ready_cb_t)(void *ctx);

/**
 * @brief Auto-detect and start the onboard MIPI-CSI front camera via esp_video (V4L2 + ISP -> RGB565).
 *        Non-fatal: returns ESP_ERR_NOT_FOUND / error if no CSI sensor is detected so USB-only mode keeps running.
 */
esp_err_t csi_camera_start(csi_frame_ready_cb_t on_frame_cb, void *cb_ctx);

/**
 * @brief Returns true if the MIPI-CSI front camera initialized and is streaming.
 */
bool csi_camera_is_ready(void);

/**
 * @brief Borrow the latest captured MIPI-CSI RGB565 frame for hardware PPA reading.
 *        Must be paired with csi_camera_release_frame() when PPA finishes.
 *
 * @return true if a valid frame is available, false if no frame has been captured yet.
 */
bool csi_camera_acquire_latest(csi_frame_t *out_frame);

/**
 * @brief Release a frame previously borrowed with csi_camera_acquire_latest().
 */
void csi_camera_release_frame(const csi_frame_t *frame);

/**
 * @brief Atomically read and reset the CSI received-frame counter (for 1s telemetry).
 */
uint32_t csi_camera_take_rx_count(void);

#ifdef __cplusplus
}
#endif
