#include <stdio.h>
#include "bsp_display.h"
#include "esp_chip_info.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "sd_recorder.h"
#include "sdkconfig.h"
#include "vehicle_hooks.h"
#include "video_pipeline.h"
#if CONFIG_NAV_MIRROR_ENABLE
#include "nav_stream.h"
#include "nav_touch_tx.h"
#include "nav_wifi.h"
#endif

static const char *TAG = "apillar_main";

/* ============================================================================
 * A-Pillar Blind-Spot Display Live View Configuration (M4/M5 + Phase 1 Nav)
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
#define RGB565_WHITE                0xFFFF
#define RGB565_YELLOW               0xFFE0
#define RGB565_ORANGE               0xFD20
#define RGB565_RED                  0xF800
#define RGB565_PURPLE               0xA01F
#define RGB565_CYAN                 0x07FF
#define RGB565_DARK_BLUE            0x18E5
#define RGB565_LIGHT_GRAY           0xCE79
#define RGB565_SLATE_BORDER         0x4A69

#define ABNORMAL_RST_BANNER_MIN_MS  2500

typedef struct {
    const char *label;
    uint16_t bg;
    uint16_t fg;
    uint16_t border;
    bool abnormal;
} reset_banner_info_t;

static bsp_display_t s_display;

static reset_banner_info_t describe_reset_reason(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON:
        return (reset_banner_info_t){"BOOT: POWERON", RGB565_DARK_BLUE, RGB565_LIGHT_GRAY, RGB565_SLATE_BORDER, false};
    case ESP_RST_EXT:
        return (reset_banner_info_t){"BOOT: EXT", RGB565_DARK_BLUE, RGB565_LIGHT_GRAY, RGB565_SLATE_BORDER, false};
    case ESP_RST_SW:
        return (reset_banner_info_t){"BOOT: SW", RGB565_DARK_BLUE, RGB565_LIGHT_GRAY, RGB565_SLATE_BORDER, false};
    case ESP_RST_USB:
        return (reset_banner_info_t){"BOOT: USB", RGB565_DARK_BLUE, RGB565_LIGHT_GRAY, RGB565_SLATE_BORDER, false};
    case ESP_RST_JTAG:
        return (reset_banner_info_t){"BOOT: JTAG", RGB565_DARK_BLUE, RGB565_LIGHT_GRAY, RGB565_SLATE_BORDER, false};
    case ESP_RST_BROWNOUT:
        return (reset_banner_info_t){"RST: BROWNOUT", RGB565_YELLOW, RGB565_BLACK, RGB565_WHITE, true};
    case ESP_RST_PWR_GLITCH:
        return (reset_banner_info_t){"RST: PWR GLITCH", RGB565_ORANGE, RGB565_BLACK, RGB565_WHITE, true};
    case ESP_RST_PANIC:
        return (reset_banner_info_t){"RST: PANIC", RGB565_RED, RGB565_WHITE, RGB565_WHITE, true};
    case ESP_RST_INT_WDT:
        return (reset_banner_info_t){"RST: INT WDT", RGB565_PURPLE, RGB565_WHITE, RGB565_WHITE, true};
    case ESP_RST_TASK_WDT:
        return (reset_banner_info_t){"RST: TASK WDT", RGB565_PURPLE, RGB565_WHITE, RGB565_WHITE, true};
    case ESP_RST_WDT:
        return (reset_banner_info_t){"RST: WDT", RGB565_PURPLE, RGB565_WHITE, RGB565_WHITE, true};
    case ESP_RST_CPU_LOCKUP:
        return (reset_banner_info_t){"RST: CPU LOCKUP", RGB565_RED, RGB565_WHITE, RGB565_WHITE, true};
    case ESP_RST_SDIO:
        return (reset_banner_info_t){"RST: SDIO", RGB565_CYAN, RGB565_BLACK, RGB565_WHITE, true};
    case ESP_RST_EFUSE:
        return (reset_banner_info_t){"RST: EFUSE", RGB565_CYAN, RGB565_BLACK, RGB565_WHITE, true};
    case ESP_RST_DEEPSLEEP:
        return (reset_banner_info_t){"RST: DEEPSLEEP", RGB565_CYAN, RGB565_BLACK, RGB565_WHITE, true};
    default:
        return (reset_banner_info_t){"RST: UNKNOWN", RGB565_CYAN, RGB565_BLACK, RGB565_WHITE, true};
    }
}

static void init_nvs_safe(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition truncated/new (%s); erasing and reinitializing",
                 esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

void app_main(void)
{
    esp_chip_info_t chip_info;
    esp_chip_info(&chip_info);

    const esp_reset_reason_t rst_reason = esp_reset_reason();
    const reset_banner_info_t rst_banner = describe_reset_reason(rst_reason);

    ESP_LOGI(TAG, "=== apillar_p4_uvc M5 + Phase 1 Wi-Fi MJPEG Nav ===");
    if (rst_banner.abnormal) {
        ESP_LOGW(TAG, "Last reset reason: %s (code=%d)", rst_banner.label, (int)rst_reason);
    } else {
        ESP_LOGI(TAG, "Last reset reason: %s (code=%d)", rst_banner.label, (int)rst_reason);
    }
    ESP_LOGI(TAG, "ESP32-P4 rev v%d.%d, cores=%d, PSRAM=%u MB (free %u bytes), internal=%u bytes",
             chip_info.revision / 100, chip_info.revision % 100, chip_info.cores,
             (unsigned)(esp_psram_get_size() / (1024U * 1024U)),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

    /* 0. Initialize NVS (with erase-and-reinit recovery for custom partition table transition) */
    init_nvs_safe();

    /* 1. Initialize 1024x600 MIPI-DSI panel and show boot/reset-reason indicator */
    ESP_ERROR_CHECK(bsp_display_init(&s_display));
    ESP_ERROR_CHECK(bsp_display_fill_solid_rgb565(&s_display, RGB565_BLACK));
    ESP_ERROR_CHECK(bsp_display_draw_banner_text(&s_display, rst_banner.label,
                                                 rst_banner.bg, rst_banner.fg, rst_banner.border));
    ESP_ERROR_CHECK(bsp_display_set_backlight(CONFIG_LIVE_BACKLIGHT_PCT));
    const int64_t banner_shown_us = esp_timer_get_time();

    /* 2. Start dual-camera SD card auto loop recorder (synchronous one-shot Slot 0 boot mount) */
    if (sd_recorder_start() != ESP_OK) {
        ESP_LOGW(TAG, "SD loop recorder init failed; continuing live display without recording");
    }

    /* 3. Optional Phase 1/2 Wi-Fi MJPEG Navigation Mirroring (Slot 1 ESP32-C6 STA) */
#if CONFIG_NAV_MIRROR_ENABLE
    /* Lock Slot 0 background remount retries BEFORE initializing Slot 1 ESP-Hosted SDIO */
    sd_recorder_set_remount_allowed(false);

    ESP_LOGI(TAG, "Internal SRAM before nav_wifi_start: %u bytes",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    if (nav_wifi_start() == ESP_OK &&
        nav_stream_init() == ESP_OK &&
        nav_touch_tx_init() == ESP_OK) {
        video_pipeline_set_nav_available(true);
        ESP_LOGI(TAG, "Navigation mirroring READY (internal SRAM free: %u bytes)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    } else {
        video_pipeline_set_nav_available(false);
        ESP_LOGW(TAG, "Navigation mirroring unavailable; blind-spot display + dashcam continue normally");
    }
#else
    video_pipeline_set_nav_available(false);
#endif

    /* Hold abnormal reset banner long enough to read in-car (normal boot adds 0 ms delay) */
    if (rst_banner.abnormal) {
        int64_t elapsed_ms = (esp_timer_get_time() - banner_shown_us) / 1000LL;
        if (elapsed_ms < ABNORMAL_RST_BANNER_MIN_MS) {
            vTaskDelay(pdMS_TO_TICKS((uint32_t)(ABNORMAL_RST_BANNER_MIN_MS - elapsed_ms)));
        }
    }

    /* 4. Start dual-camera (USB UVC + MIPI-CSI front) + HW JPEG/PPA SRM compositor pipeline */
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

    /* 5. Start M5 vehicle hooks (GT911 multi-touch + 3-finger Nav toggle + optional turn-signal) */
    ESP_ERROR_CHECK(vehicle_hooks_start(CONFIG_LIVE_BACKLIGHT_PCT));
}
