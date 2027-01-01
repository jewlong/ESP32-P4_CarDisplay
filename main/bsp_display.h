#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "esp_lcd_panel_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Guition JC1060P470C_I_W_Y (SKU: 10153004-V3, PCB 2637) Display Pinout
 * ============================================================================ */
#define BSP_LCD_H_RES               1024
#define BSP_LCD_V_RES               600
#define BSP_LCD_BITS_PER_PIXEL      16
#define BSP_LCD_FB_NUM              2
#define BSP_LCD_FB_SIZE_BYTES       ((size_t)BSP_LCD_H_RES * BSP_LCD_V_RES * (BSP_LCD_BITS_PER_PIXEL / 8))

/* Control GPIOs (V1.0 schematic defaults; adjust if V3 board differs) */
#define BSP_LCD_RST_GPIO            GPIO_NUM_0
#define BSP_LCD_BL_GPIO             GPIO_NUM_23

/* GT911 Capacitive Touch GPIOs (reserved for M5 gesture hooks) */
#define BSP_TOUCH_I2C_SDA_GPIO      GPIO_NUM_7
#define BSP_TOUCH_I2C_SCL_GPIO      GPIO_NUM_8
#define BSP_TOUCH_INT_GPIO          GPIO_NUM_21
#define BSP_TOUCH_RST_GPIO          GPIO_NUM_22

/* MIPI-DSI PHY LDO configuration on ESP32-P4 */
#define BSP_MIPI_DSI_PHY_PWR_LDO_CHAN       3
#define BSP_MIPI_DSI_PHY_PWR_LDO_VOLTAGE_MV 2500

/* Set to 1 to use the verified 2026 V2/V3 ("New Panel") JD9165 vendor init table */
#define BSP_LCD_USE_CUSTOM_INIT_CMDS        1

typedef struct {
    esp_lcd_panel_handle_t panel;
    void *fb[BSP_LCD_FB_NUM];
    uint8_t back_fb_idx;
} bsp_display_t;

/**
 * @brief Initialize MIPI-DSI PHY power, JD9165 1024x600 panel (double-buffered RGB565),
 *        and GPIO 23 LEDC PWM backlight (initially off).
 */
esp_err_t bsp_display_init(bsp_display_t *disp);

/**
 * @brief Set backlight brightness percentage (0..100) via LEDC PWM on GPIO 23.
 */
esp_err_t bsp_display_set_backlight(uint8_t percent);

/**
 * @brief Get current backlight brightness percentage (0..100).
 */
uint8_t bsp_display_get_backlight(void);

/**
 * @brief Return pointer to the current off-screen (back) RGB565 framebuffer.
 */
void *bsp_display_get_back_fb(const bsp_display_t *disp);

/**
 * @brief Present the current back framebuffer to the MIPI-DSI panel and swap buffers.
 *
 * @param disp              Display context
 * @param cpu_wrote_buffer  Set true if CPU wrote to the framebuffer (flushes cache C2M);
 *                          set false if DMA/PPA wrote directly to PSRAM.
 */
esp_err_t bsp_display_present(bsp_display_t *disp, bool cpu_wrote_buffer);

/**
 * @brief Fill the back framebuffer with a solid RGB565 color and present it.
 */
esp_err_t bsp_display_fill_solid_rgb565(bsp_display_t *disp, uint16_t rgb565);

/**
 * @brief Draw a centered color-coded banner with large 5x7-scaled uppercase ASCII text
 *        on a black background and present it immediately (for boot/diagnostic indicators).
 */
esp_err_t bsp_display_draw_banner_text(bsp_display_t *disp,
                                       const char *text,
                                       uint16_t bg_rgb565,
                                       uint16_t fg_rgb565,
                                       uint16_t border_rgb565);

/**
 * @brief Initialize shared board I2C0 master bus (SDA=GPIO7, SCL=GPIO8) if not already initialized,
 *        and log detected I2C device addresses for diagnostics (GT911 touch, MIPI-CSI camera, codec).
 */
esp_err_t bsp_i2c_init(void);

/**
 * @brief Return the shared board I2C0 master bus handle (NULL if not initialized).
 */
i2c_master_bus_handle_t bsp_i2c_get_bus_handle(void);

/**
 * @brief Initialize GT911 capacitive touch controller on shared I2C0 (SDA=GPIO7, SCL=GPIO8, INT=GPIO21, RST=GPIO22).
 */
esp_err_t bsp_touch_init_hook(void);

#define BSP_TOUCH_MAX_POINTS        5

typedef struct {
    uint8_t track_id;
    uint16_t x;
    uint16_t y;
    uint16_t size;
} bsp_touch_point_t;

typedef struct {
    uint8_t count;
    bsp_touch_point_t pts[BSP_TOUCH_MAX_POINTS];
} bsp_touch_frame_t;

/**
 * @brief Read a multi-touch sample from GT911 (sample-updated semantics).
 *
 * @param[out] out  Filled with 0..5 valid contact points (including hardware track_id)
 *                  when a new GT911 scan sample is available.
 * @return true ONLY when a new GT911 scan sample was ready (status & 0x80 != 0) and
 *         the status register was cleared. In that case out->count == 0 indicates genuine
 *         finger release. Returns false on I2C error or when no new scan is ready yet
 *         (caller MUST retain previous touch state).
 */
bool bsp_touch_read_points(bsp_touch_frame_t *out);

/**
 * @brief Poll primary touch point from GT911 (legacy single-point wrapper).
 *
 * @param[out] x  Touch X coordinate (0..BSP_LCD_H_RES-1)
 * @param[out] y  Touch Y coordinate (0..BSP_LCD_V_RES-1)
 * @return true if a new sample reported a finger touching the panel, false otherwise.
 */
bool bsp_touch_read_point(uint16_t *x, uint16_t *y);

#ifdef __cplusplus
}
#endif
