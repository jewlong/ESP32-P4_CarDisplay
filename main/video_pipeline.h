#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "bsp_display.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VIDEO_VIEW_USB_ONLY = 0,         /* Full-screen 1024x600 USB UVC camera */
    VIDEO_VIEW_SIDE_BY_SIDE = 1,     /* Left 512x600 USB UVC + Right 512x600 Front MIPI-CSI */
    VIDEO_VIEW_FRONT_ONLY = 2,       /* Full-screen 1024x600 Front MIPI-CSI camera */
    VIDEO_VIEW_CAMERA_MODE_COUNT = 3,/* Number of camera-only view modes */
    VIDEO_VIEW_NAV_MAP = 3,          /* Full-screen 1024x600 Wi-Fi MJPEG Navigation Map */
    VIDEO_VIEW_MODE_COUNT = 4,
} video_view_mode_t;

typedef struct {
    bsp_display_t *display; /* Display handle */
    bool enable_display_output;
    video_view_mode_t initial_view_mode;
    /* USB camera ROI / Mirror configuration */
    uint32_t roi_offset_x;
    uint32_t roi_offset_y;
    uint32_t roi_width;     /* 0 = auto aspect-preserving full fit */
    uint32_t roi_height;    /* 0 = auto aspect-preserving full fit */
    bool mirror_x;          /* USB camera horizontal mirror */
    bool front_mirror_x;    /* Front MIPI-CSI camera horizontal mirror */
} video_pipeline_config_t;

/**
 * @brief Start USB 2.0 High-Speed Host + UVC driver (Core 0),
 *        onboard MIPI-CSI front camera (Core 0, non-fatal if absent),
 *        and hardware JPEG + PPA SRM compositor task (Core 1).
 */
esp_err_t video_pipeline_start(const video_pipeline_config_t *cfg);

/**
 * @brief Thread-safe runtime view mode control (Camera views and mutually exclusive Nav Map).
 */
void video_pipeline_set_view_mode(video_view_mode_t mode);
video_view_mode_t video_pipeline_cycle_view_mode(int delta);
video_view_mode_t video_pipeline_get_view_mode(void);
const char *video_pipeline_view_mode_name(video_view_mode_t mode);

/**
 * @brief Thread-safe idempotent Navigation Mode enter/exit and toggle.
 *        Handles deterministic arbitration (pause/resume SD recorder & nav stream, send CANCEL).
 */
video_view_mode_t video_pipeline_set_nav_mode(bool enable);
video_view_mode_t video_pipeline_toggle_nav_mode(void);
bool video_pipeline_is_nav_mode(void);
void video_pipeline_set_nav_available(bool available);
void video_pipeline_notify_nav_frame(void);

/**
 * @brief Thread-safe runtime update of PPA SRM horizontal ROI offset.
 */
void video_pipeline_set_roi_offset_x(uint32_t offset_x);
uint32_t video_pipeline_get_roi_offset_x(void);
uint32_t video_pipeline_get_max_roi_offset_x(void);

/**
 * @brief Thread-safe runtime toggle of PPA SRM horizontal mirror.
 */
void video_pipeline_set_mirror_x(bool mirror_x);

#ifdef __cplusplus
}
#endif
