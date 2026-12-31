#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const uint8_t *data;
    size_t len;
    uint32_t seq;
    int64_t rx_ts_us;
    int slot_idx;
} nav_jpeg_frame_t;

typedef struct {
    uint32_t rx_frames;
    uint32_t dropped_frames;
    uint32_t rx_bytes;
    bool tcp_connected;
} nav_stream_stats_t;

/**
 * @brief Allocate 3 x 256 KB DMA-aligned PSRAM buffers (triple-buffered Depth-1)
 *        and start the Core 0 MJPEG receiver task (initially inactive).
 */
esp_err_t nav_stream_init(void);

/**
 * @brief Activate or deactivate TCP MJPEG reception.
 *        Deactivating immediately shuts down any active socket so the task idles cleanly.
 */
void nav_stream_set_active(bool active);
bool nav_stream_is_active(void);
bool nav_stream_is_tcp_connected(void);

/**
 * @brief Non-blocking acquire of the latest complete Baseline JPEG frame for Core 1 HW decode.
 *        Must be paired with nav_stream_release_latest().
 */
bool nav_stream_acquire_latest(nav_jpeg_frame_t *out);
void nav_stream_release_latest(const nav_jpeg_frame_t *frame);

/**
 * @brief Atomically read and reset interval counters (rx_frames, dropped_frames, rx_bytes).
 */
void nav_stream_take_stats(nav_stream_stats_t *out);

#ifdef __cplusplus
}
#endif
