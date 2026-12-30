#include <stdio.h>
#include "bsp_display.h"
#include "esp_chip_info.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "sd_recorder.h"
#include "vehicle_hooks.h"
#include "video_pipeline.h"

static const char *TAG = "apillar_main";

/* ============================================================================
 * A-Pillar Blind-Spot Display Live View Configuration (M4)
 * - Set ROI_WIDTH/HEIGHT to 0 for automatic full-screen 1:1 aspect crop
 *   (1168x684 -> 1022x598 @ 0.875x on 1280x720 source).
 * - Set MIRROR_X to true for rear-view / blind-spot mirror orientation.
 * ============================================================================ */
#define CONFIG_LIVE_BACKLIGHT_PCT   85
#define CONFIG_LIVE_ROI_OFFSET_X    0
#define CONFIG_LIVE_ROI_OFFSET_Y    0
#define CONFIG_LIVE_ROI_WIDTH       0
#define CONFIG_LIVE_ROI_HEIGHT      0
#define CONFIG_LIVE_MIRROR_X        false
#define CONFIG_FRONT_MIRROR_X       false
/* Boot view mode: VIDEO_VIEW_SIDE_BY_SIDE / VIDEO_VIEW_USB_ONLY / VIDEO_VIEW_FRONT_ONLY */
#define CONFIG_INITIAL_VIEW_MODE    VIDEO_VIEW_SIDE_BY_SIDE

#define RGB565_BLACK                0x0000

static bsp_display_t s_display;

void app_main(void)
{
    esp_chip_info_t chip_info;
    esp_chip_info(&chip_info);

    ESP_LOGI(TAG, "=== apillar_p4_uvc M5 Full Pipeline + Vehicle Hooks ===");
    ESP_LOGI(TAG, "ESP32-P4 rev v%d.%d, cores=%d, PSRAM=%u MB (free %u bytes)",
             chip_info.revision / 100, chip_info.revision % 100, chip_info.cores,
             (unsigned)(esp_psram_get_size() / (1024U * 1024U)),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    /* 1. Initialize 1024x600 MIPI-DSI panel (clear both framebuffers to black) */
    ESP_ERROR_CHECK(bsp_display_init(&s_display));
    ESP_ERROR_CHECK(bsp_display_fill_solid_rgb565(&s_display, RGB565_BLACK));
    ESP_ERROR_CHECK(bsp_display_fill_solid_rgb565(&s_display, RGB565_BLACK));
    ESP_ERROR_CHECK(bsp_display_set_backlight(CONFIG_LIVE_BACKLIGHT_PCT));

    /* 2. Start dual-camera SD card auto loop recorder (non-fatal if no SD card inserted) */
    if (sd_recorder_start() != ESP_OK) {
        ESP_LOGW(TAG, "SD loop recorder init failed; continuing live display without recording");
    }

    /* 3. Start dual-camera (USB UVC + MIPI-CSI front) -> HW JPEG/ISP -> PPA SRM -> MIPI-DSI pipeline */
    const video_pipeline_config_t pipe_cfg = {
        .display = &s_display,
        .enable_display_output = true,
        .initial_view_mode = CONFIG_INITIAL_VIEW_MODE,
        .roi_offset_x = CONFIG_LIVE_ROI_OFFSET_X,
        .roi_offset_y = CONFIG_LIVE_ROI_OFFSET_Y,
        .roi_width = CONFIG_LIVE_ROI_WIDTH,
        .roi_height = CONFIG_LIVE_ROI_HEIGHT,
        .mirror_x = CONFIG_LIVE_MIRROR_X,
        .front_mirror_x = CONFIG_FRONT_MIRROR_X,
    };
    ESP_ERROR_CHECK(video_pipeline_start(&pipe_cfg));

    /* 4. Start M5 vehicle hooks (GT911 swipe gestures + optional turn-signal backlight hook) */
    ESP_ERROR_CHECK(vehicle_hooks_start(CONFIG_LIVE_BACKLIGHT_PCT));
}
