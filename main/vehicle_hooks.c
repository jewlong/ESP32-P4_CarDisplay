#include "vehicle_hooks.h"

#include <stdlib.h>
#include "bsp_display.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "video_pipeline.h"
#if CONFIG_NAV_MIRROR_ENABLE
#include "nav_touch_tx.h"
#endif

static const char *TAG = "vehicle_hooks";

#define TOUCH_POLL_IDLE_MS          25
#define TOUCH_POLL_NAV_ACTIVE_MS    10
#define BACKLIGHT_RAMP_PERIOD_US    25000LL
#define SWITCH_LOCK_RELEASE_US      50000LL
#define GESTURE_DEADZONE_PX         18
#define SWIPE_MODE_SWITCH_PX        80

typedef enum {
    GESTURE_AXIS_NONE = 0,
    GESTURE_AXIS_HORIZ,
    GESTURE_AXIS_VERT,
} gesture_axis_t;

typedef enum {
    TOUCH_STATE_IDLE = 0,
    TOUCH_STATE_CAM_SWIPE,
    TOUCH_STATE_NAV_FORWARDING,
    TOUCH_STATE_SWITCH_LOCKED,
} touch_state_t;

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
    touch_state_t state = TOUCH_STATE_IDLE;
    bool horiz_switched = false;
    uint16_t start_x = 0, start_y = 0;
    uint8_t start_bl = s_user_active_bl_pct;
    gesture_axis_t axis = GESTURE_AXIS_NONE;
    int64_t lock_released_ts_us = 0;
    int64_t last_bl_ramp_us = esp_timer_get_time();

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
        const int64_t now_us = esp_timer_get_time();

        /* (a) Turn-signal optocoupler polling with retriggerable blinker hold timer */
#if VEHICLE_TURN_SIGNAL_ENABLE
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

        /* (b) Drive pending UDP touch release/cancel retransmissions */
#if CONFIG_NAV_MIRROR_ENABLE
        nav_touch_tx_tick();
#endif

        const bool nav_mode = video_pipeline_is_nav_mode();

        /* Guard: if Core 1 timeout exited Nav Mode mid-drag, lock out until all fingers lift */
        if (state == TOUCH_STATE_NAV_FORWARDING && !nav_mode) {
            state = TOUCH_STATE_SWITCH_LOCKED;
            lock_released_ts_us = 0;
        }

        /* (c) GT911 multi-touch sample-updated state machine */
        if (touch_ready) {
            bsp_touch_frame_t frame = {0};
            const bool updated = bsp_touch_read_points(&frame);

            if (state == TOUCH_STATE_SWITCH_LOCKED) {
                if (updated) {
                    if (frame.count == 0) {
                        if (lock_released_ts_us == 0) {
                            lock_released_ts_us = now_us;
                        }
                    } else {
                        lock_released_ts_us = 0;
                    }
                }
                if (lock_released_ts_us != 0 &&
                    (now_us - lock_released_ts_us) >= SWITCH_LOCK_RELEASE_US) {
                    state = TOUCH_STATE_IDLE;
                    lock_released_ts_us = 0;
                    axis = GESTURE_AXIS_NONE;
                    horiz_switched = false;
                }
            } else if (updated) {
#if CONFIG_NAV_MIRROR_ENABLE
                /* 3-finger gesture toggles Navigation Mode <-> Saved Camera Mode immediately */
                if (frame.count >= 3) {
                    video_view_mode_t next = video_pipeline_toggle_nav_mode();
                    ESP_LOGI(TAG, "[Touch] 3-finger toggle -> View mode: %s",
                             video_pipeline_view_mode_name(next));
                    state = TOUCH_STATE_SWITCH_LOCKED;
                    lock_released_ts_us = 0;
                    axis = GESTURE_AXIS_NONE;
                    horiz_switched = false;
                } else if (nav_mode) {
                    if (frame.count >= 1) {
                        state = TOUCH_STATE_NAV_FORWARDING;
                        nav_touch_tx_send_frame(&frame);
                    } else if (state == TOUCH_STATE_NAV_FORWARDING) {
                        nav_touch_tx_send_release();
                        state = TOUCH_STATE_IDLE;
                    }
                } else
#endif /* CONFIG_NAV_MIRROR_ENABLE */
                {
                    /* Camera mode: single-finger vertical swipe = backlight, horizontal = cycle views */
                    if (frame.count == 1) {
                        uint16_t x = frame.pts[0].x;
                        uint16_t y = frame.pts[0].y;
                        if (state != TOUCH_STATE_CAM_SWIPE) {
                            state = TOUCH_STATE_CAM_SWIPE;
                            start_x = x;
                            start_y = y;
                            start_bl = s_user_active_bl_pct;
                            horiz_switched = false;
                            axis = GESTURE_AXIS_NONE;
                        } else {
                            int dx = (int)x - (int)start_x;
                            int dy = (int)y - (int)start_y;

                            if (axis == GESTURE_AXIS_NONE) {
                                if (abs(dx) >= GESTURE_DEADZONE_PX || abs(dy) >= GESTURE_DEADZONE_PX) {
                                    axis = (abs(dx) >= abs(dy)) ? GESTURE_AXIS_HORIZ : GESTURE_AXIS_VERT;
                                }
                            }

                            if (axis == GESTURE_AXIS_VERT) {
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
                        }
                    } else if (frame.count == 0 && state == TOUCH_STATE_CAM_SWIPE) {
                        if (axis == GESTURE_AXIS_VERT) {
                            ESP_LOGI(TAG, "[Touch] Vertical swipe -> Backlight = %u%%",
                                     s_user_active_bl_pct);
                        }
                        state = TOUCH_STATE_IDLE;
                        horiz_switched = false;
                        axis = GESTURE_AXIS_NONE;
                    }
                }
            }
        }

        /* Apply smooth backlight target at consistent 25ms cadence regardless of touch poll rate */
        if ((now_us - last_bl_ramp_us) >= BACKLIGHT_RAMP_PERIOD_US) {
            last_bl_ramp_us = now_us;
            uint8_t target_bl = s_turn_signal_awake ? s_user_active_bl_pct : VEHICLE_BL_IDLE_PCT;
            apply_target_backlight(target_bl);
        }

        bool fast_poll = (state == TOUCH_STATE_NAV_FORWARDING) ||
                         (state == TOUCH_STATE_SWITCH_LOCKED);
#if CONFIG_NAV_MIRROR_ENABLE
        if (nav_touch_tx_has_pending()) {
            fast_poll = true;
        }
#endif
        vTaskDelay(pdMS_TO_TICKS(fast_poll ? TOUCH_POLL_NAV_ACTIVE_MS : TOUCH_POLL_IDLE_MS));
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

    /* Run vehicle/touch task on Core 0 so Core 1 stays dedicated to JPEG+PPA */
    BaseType_t ok = xTaskCreatePinnedToCore(
        vehicle_hooks_task, "vehicle_hooks", 4096,
        (void *)(uintptr_t)touch_ready, 4, NULL, 0);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "create vehicle_hooks task failed");

    return ESP_OK;
}
