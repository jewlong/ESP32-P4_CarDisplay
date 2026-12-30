#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "driver/gpio.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * M5 Vehicle Integration Hooks (Compile-time Configuration)
 * ============================================================================ */

/* (a) Turn-signal optocoupler GPIO hook -> wakes/dims GPIO 23 backlight PWM */
#ifndef VEHICLE_TURN_SIGNAL_ENABLE
#define VEHICLE_TURN_SIGNAL_ENABLE      0           /* Set 1 when optocoupler is wired */
#endif
#define VEHICLE_TURN_SIGNAL_GPIO        GPIO_NUM_5  /* Expansion header GPIO for PC817/EL817 output */
#define VEHICLE_TURN_SIGNAL_ACTIVE_LOW  1           /* 1: optocoupler pulls LOW when 12V blink active */
#define VEHICLE_TURN_HOLD_MS            2500        /* Retriggerable hold across ~1.5 Hz blinker pulses */
#define VEHICLE_BL_IDLE_PCT             15          /* Dimmed brightness when turn signal is inactive (0 = off) */

/* (b) GT911 touch swipe hook -> vertical swipe = brightness, horizontal swipe = PPA block_offset_x */
#ifndef VEHICLE_TOUCH_GESTURES_ENABLE
#define VEHICLE_TOUCH_GESTURES_ENABLE   1           /* Enabled by default for immediate bench testing */
#endif
#define VEHICLE_BL_MIN_PCT              10
#define VEHICLE_BL_MAX_PCT              100

/**
 * @brief Start M5 vehicle integration hooks (GT911 gesture task + optional turn-signal backlight hook).
 */
esp_err_t vehicle_hooks_start(uint8_t initial_active_bl_pct);

#ifdef __cplusplus
}
#endif
