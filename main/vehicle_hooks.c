#include "vehicle_hooks.h"

#include <stdlib.h>
#include "bsp_display.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "video_pipeline.h"

static const char *TAG = "vehicle_hooks";

#define TOUCH_POLL_MS               25
#define GESTURE_DEADZONE_PX         18
#define SWIPE_MODE_SWITCH_PX        80

typedef enum {
    GESTURE_AXIS_NONE = 0,
    GESTURE_AXIS_HORIZ,
    GESTURE_AXIS_VERT,
} gesture_axis_t;

static uint8_t s_user_active_bl_pct = 85;
static bool s_turn_signal_awake = true;

#if VEHICLE_TURN_SIGNAL_ENABLE
static bool turn_signal_is_active(void)
{
    int lvl = gpio_get_level(VEHICLE_TURN_SIGNAL_GPIO);
    return VEHICLE_TURN_SIGNAL_ACTIVE_LOW ? (lvl == 0) : (lvl != 0);
}
#endif

static void apply_target_backlight(uint8_t target_pct)
{
    uint8_t cur = bsp_display_get_backlight();
    if (cur == target_pct) {
        return;
    }
    /* Smooth step ramp (max 5% per 25ms tick) to avoid harsh brightness jumps at night */
    if (target_pct > cur) {
        uint8_t next = (uint8_t)((target_pct - cur > 5U) ? (cur + 5U) : target_pct);
        bsp_display_set_backlight(next);
    } else {
        uint8_t next = (uint8_t)((cur - target_pct > 5U) ? (cur - 5U) : target_pct);
        bsp_display_set_backlight(next);
    }
}

static void vehicle_hooks_task(void *arg)
{
    bool touch_ready = (bool)(uintptr_t)arg;
    bool prev_touch = false;
    bool horiz_switched = false;
    uint16_t start_x = 0, start_y = 0;
    uint8_t start_bl = s_user_active_bl_pct;
    gesture_axis_t axis = GESTURE_AXIS_NONE;

#if VEHICLE_TURN_SIGNAL_ENABLE
    int64_t last_signal_us = 0;
    s_turn_signal_awake = false;
    ESP_LOGI(TAG, "Turn-signal optocoupler hook ENABLED on GPIO %d (active_%s, hold=%d ms, idle=%d%%)",
             VEHICLE_TURN_SIGNAL_GPIO,
             VEHICLE_TURN_SIGNAL_ACTIVE_LOW ? "LOW" : "HIGH",
             VEHICLE_TURN_HOLD_MS, VEHICLE_BL_IDLE_PCT);
#else
    s_turn_signal_awake = true;
    ESP_LOGI(TAG, "Turn-signal hook compiled in STANDBY (set VEHICLE_TURN_SIGNAL_ENABLE=1 when wired)");
#endif

    while (1) {
        /* (a) Turn-signal optocoupler polling with retriggerable blinker hold timer */
#if VEHICLE_TURN_SIGNAL_ENABLE
        int64_t now_us = esp_timer_get_time();
        if (turn_signal_is_active()) {
            last_signal_us = now_us;
            if (!s_turn_signal_awake) {
                s_turn_signal_awake = true;
                ESP_LOGI(TAG, "Turn signal ACTIVE -> waking backlight to %u%%", s_user_active_bl_pct);
            }
        } else if (s_turn_signal_awake &&
                   (now_us - last_signal_us) >= ((int64_t)VEHICLE_TURN_HOLD_MS * 1000LL)) {
            s_turn_signal_awake = false;
            ESP_LOGI(TAG, "Turn signal IDLE -> dimming backlight to %u%%", VEHICLE_BL_IDLE_PCT);
        }
#endif

        /* (b) GT911 touch swipe handling */
        if (touch_ready) {
            uint16_t x = 0, y = 0;
            bool touched = bsp_touch_read_point(&x, &y);

            if (touched && !prev_touch) {
                /* Finger down */
                start_x = x;
                start_y = y;
                start_bl = s_user_active_bl_pct;
                horiz_switched = false;
                axis = GESTURE_AXIS_NONE;
            } else if (touched && prev_touch) {
                int dx = (int)x - (int)start_x;
                int dy = (int)y - (int)start_y;

                if (axis == GESTURE_AXIS_NONE) {
                    if (abs(dx) >= GESTURE_DEADZONE_PX || abs(dy) >= GESTURE_DEADZONE_PX) {
                        axis = (abs(dx) >= abs(dy)) ? GESTURE_AXIS_HORIZ : GESTURE_AXIS_VERT;
                    }
                }

                if (axis == GESTURE_AXIS_VERT) {
                    /* Vertical swipe: drag up (dy < 0) = brighter, drag down (dy > 0) = dimmer */
                    int delta_pct = (-dy * 90) / 450;
                    int new_bl = (int)start_bl + delta_pct;
                    if (new_bl < VEHICLE_BL_MIN_PCT) {
                        new_bl = VEHICLE_BL_MIN_PCT;
                    } else if (new_bl > VEHICLE_BL_MAX_PCT) {
                        new_bl = VEHICLE_BL_MAX_PCT;
                    }
                    s_user_active_bl_pct = (uint8_t)new_bl;
                    if (s_turn_signal_awake) {
                        bsp_display_set_backlight(s_user_active_bl_pct);
                    }
                } else if (axis == GESTURE_AXIS_HORIZ && !horiz_switched) {
                    /* Horizontal swipe: cycle USB_ONLY <-> SIDE_BY_SIDE <-> FRONT_ONLY once per swipe */
                    if (dx <= -SWIPE_MODE_SWITCH_PX) {
                        video_view_mode_t m = video_pipeline_cycle_view_mode(+1);
                        horiz_switched = true;
                        ESP_LOGI(TAG, "[Touch] Swipe LEFT -> View mode: %s",
                                 video_pipeline_view_mode_name(m));
                    } else if (dx >= SWIPE_MODE_SWITCH_PX) {
                        video_view_mode_t m = video_pipeline_cycle_view_mode(-1);
                        horiz_switched = true;
                        ESP_LOGI(TAG, "[Touch] Swipe RIGHT -> View mode: %s",
                                 video_pipeline_view_mode_name(m));
                    }
                }
            } else if (!touched && prev_touch) {
                /* Finger released: log final adjusted value */
                if (axis == GESTURE_AXIS_VERT) {
                    ESP_LOGI(TAG, "[Touch] Vertical swipe -> Backlight = %u%%", s_user_active_bl_pct);
                }
                horiz_switched = false;
                axis = GESTURE_AXIS_NONE;
            }

            prev_touch = touched;
        }

        /* Apply smooth backlight target (especially when turn-signal hook transitions) */
        uint8_t target_bl = s_turn_signal_awake ? s_user_active_bl_pct : VEHICLE_BL_IDLE_PCT;
        apply_target_backlight(target_bl);

        vTaskDelay(pdMS_TO_TICKS(TOUCH_POLL_MS));
    }
}

esp_err_t vehicle_hooks_start(uint8_t initial_active_bl_pct)
{
    s_user_active_bl_pct = initial_active_bl_pct;

#if VEHICLE_TURN_SIGNAL_ENABLE
    const gpio_config_t in_cfg = {
        .pin_bit_mask = 1ULL << VEHICLE_TURN_SIGNAL_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = VEHICLE_TURN_SIGNAL_ACTIVE_LOW ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE,
        .pull_down_en = VEHICLE_TURN_SIGNAL_ACTIVE_LOW ? GPIO_PULLDOWN_DISABLE : GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&in_cfg), TAG, "Turn-signal GPIO config failed");
#endif

    bool touch_ready = false;
#if VEHICLE_TOUCH_GESTURES_ENABLE
    if (bsp_touch_init_hook() == ESP_OK) {
        touch_ready = true;
    } else {
        ESP_LOGW(TAG, "GT911 touch unavailable; gesture hook disabled");
    }
#endif

    /* Run low-priority vehicle/touch task on Core 0 so Core 1 stays dedicated to JPEG+PPA */
    BaseType_t ok = xTaskCreatePinnedToCore(
        vehicle_hooks_task, "vehicle_hooks", 4096,
        (void *)(uintptr_t)touch_ready, 3, NULL, 0);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "create vehicle_hooks task failed");

    return ESP_OK;
}
