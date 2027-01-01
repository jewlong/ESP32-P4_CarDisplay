#include "bsp_display.h"

#include <stdio.h>
#include <string.h>
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "esp_cache.h"
#include "esp_check.h"
#include "esp_lcd_jd9165.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_io.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "bsp_display";

/* LEDC PWM configuration for GPIO 23 backlight (active high) */
#define BSP_BL_LEDC_MODE        LEDC_LOW_SPEED_MODE
#define BSP_BL_LEDC_TIMER       LEDC_TIMER_0
#define BSP_BL_LEDC_CHANNEL     LEDC_CHANNEL_0
#define BSP_BL_LEDC_DUTY_RES    LEDC_TIMER_10_BIT
#define BSP_BL_LEDC_MAX_DUTY    ((1U << BSP_BL_LEDC_DUTY_RES) - 1U)
#define BSP_BL_LEDC_FREQ_HZ     5000

static esp_ldo_channel_handle_t s_mipi_phy_ldo = NULL;
static esp_lcd_dsi_bus_handle_t s_dsi_bus = NULL;
static esp_lcd_panel_io_handle_t s_dbi_io = NULL;
static uint8_t s_bl_percent = 0;

/* GT911 I2C handles */
static i2c_master_bus_handle_t s_touch_i2c_bus = NULL;
static i2c_master_dev_handle_t s_gt911_dev = NULL;

#if BSP_LCD_USE_CUSTOM_INIT_CMDS
/*
 * Verified 2026 V2/V3 ("New Panel") JD9165 vendor initialization sequence
 * for Guition JC1060P470C_I_W_Y (1024x600, 2-lane MIPI-DSI, RGB565).
 * Note: esp_lcd_panel_reset() already waits 120 ms after releasing GPIO 0 RST.
 */
static const jd9165_lcd_init_cmd_t s_jd9165_custom_init_cmds[] = {
    {0x30, (uint8_t[]){0x00}, 1, 0},
    {0xF7, (uint8_t[]){0x49, 0x61, 0x02, 0x00}, 4, 0},
    {0x30, (uint8_t[]){0x01}, 1, 0},
    {0x04, (uint8_t[]){0x0C}, 1, 0},
    {0x05, (uint8_t[]){0x08}, 1, 0},
    {0x0B, (uint8_t[]){0x11}, 1, 0}, /* 2-lane MIPI-DSI */
    {0x20, (uint8_t[]){0x04}, 1, 0},
    {0x1F, (uint8_t[]){0x05}, 1, 0},
    {0x23, (uint8_t[]){0x38}, 1, 0},
    {0x28, (uint8_t[]){0x18}, 1, 0},
    {0x29, (uint8_t[]){0x29}, 1, 0},
    {0x2A, (uint8_t[]){0x01}, 1, 0},
    {0x2B, (uint8_t[]){0x29}, 1, 0},
    {0x2C, (uint8_t[]){0x01}, 1, 0},
    {0x30, (uint8_t[]){0x02}, 1, 0},
    {0x00, (uint8_t[]){0x05}, 1, 0},
    {0x01, (uint8_t[]){0x22}, 1, 0},
    {0x02, (uint8_t[]){0x08}, 1, 0},
    {0x03, (uint8_t[]){0x12}, 1, 0},
    {0x04, (uint8_t[]){0x16}, 1, 0},
    {0x05, (uint8_t[]){0x64}, 1, 0},
    {0x06, (uint8_t[]){0x00}, 1, 0},
    {0x07, (uint8_t[]){0x00}, 1, 0},
    {0x08, (uint8_t[]){0x78}, 1, 0},
    {0x09, (uint8_t[]){0x00}, 1, 0},
    {0x0A, (uint8_t[]){0x04}, 1, 0},
    {0x0B, (uint8_t[]){0x16, 0x17, 0x0B, 0x0D, 0x0D, 0x0D, 0x11, 0x10, 0x07, 0x07, 0x09}, 11, 0},
    {0x0C, (uint8_t[]){0x09, 0x1E, 0x1E, 0x1C, 0x1C, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D}, 11, 0},
    {0x0D, (uint8_t[]){0x0A, 0x05, 0x0B, 0x0D, 0x0D, 0x0D, 0x11, 0x10, 0x06, 0x06, 0x08}, 11, 0},
    {0x0E, (uint8_t[]){0x08, 0x1F, 0x1F, 0x1D, 0x1D, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D}, 11, 0},
    {0x0F, (uint8_t[]){0x0A, 0x05, 0x0D, 0x0B, 0x0D, 0x0D, 0x11, 0x10, 0x1D, 0x1D, 0x1F}, 11, 0},
    {0x10, (uint8_t[]){0x1F, 0x08, 0x08, 0x06, 0x06, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D}, 11, 0},
    {0x11, (uint8_t[]){0x16, 0x17, 0x0D, 0x0B, 0x0D, 0x0D, 0x11, 0x10, 0x1C, 0x1C, 0x1E}, 11, 0},
    {0x12, (uint8_t[]){0x1E, 0x09, 0x09, 0x07, 0x07, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D}, 11, 0},
    {0x13, (uint8_t[]){0x00, 0x00, 0x00, 0x00}, 4, 0},
    {0x14, (uint8_t[]){0x00, 0x00, 0x41, 0x41}, 4, 0},
    {0x15, (uint8_t[]){0x00, 0x00, 0x00, 0x00}, 4, 0},
    {0x17, (uint8_t[]){0x00}, 1, 0},
    {0x18, (uint8_t[]){0x85}, 1, 0},
    {0x19, (uint8_t[]){0x06, 0x09}, 2, 0},
    {0x1A, (uint8_t[]){0x05, 0x08}, 2, 0},
    {0x1B, (uint8_t[]){0x0A, 0x04}, 2, 0},
    {0x26, (uint8_t[]){0x00}, 1, 0},
    {0x27, (uint8_t[]){0x00}, 1, 0},
    {0x30, (uint8_t[]){0x06}, 1, 0},
    {0x12, (uint8_t[]){0x3F, 0x25, 0x27, 0x35, 0x1D, 0x1B, 0x1B, 0x1A, 0x18, 0x0A, 0x2A, 0x21, 0x19, 0x30}, 14, 0},
    {0x13, (uint8_t[]){0x3F, 0x26, 0x27, 0x35, 0x1E, 0x1C, 0x1C, 0x1A, 0x18, 0x0B, 0x2A, 0x21, 0x19, 0x30}, 14, 0},
    {0x30, (uint8_t[]){0x0A}, 1, 0},
    {0x02, (uint8_t[]){0x4F}, 1, 0},
    {0x0B, (uint8_t[]){0x40}, 1, 0},
    {0x30, (uint8_t[]){0x0D}, 1, 0},
    {0x0D, (uint8_t[]){0x04}, 1, 0},
    {0x10, (uint8_t[]){0x05}, 1, 0},
    {0x11, (uint8_t[]){0x0C}, 1, 0},
    {0x12, (uint8_t[]){0x05}, 1, 0},
    {0x13, (uint8_t[]){0x0C}, 1, 0},
    {0x30, (uint8_t[]){0x00}, 1, 0},
    {0x3A, (uint8_t[]){0x55}, 1, 0}, /* COLMOD: 16-bit RGB565 */
    {0x20, NULL, 0, 0},              /* INVOFF */
    {0x11, NULL, 0, 120},            /* SLPOUT + 120 ms */
    {0x29, NULL, 0, 20},             /* DISPON + 20 ms */
};
#endif

static esp_err_t bsp_backlight_init(void)
{
    const ledc_timer_config_t timer_cfg = {
        .speed_mode = BSP_BL_LEDC_MODE,
        .duty_resolution = BSP_BL_LEDC_DUTY_RES,
        .timer_num = BSP_BL_LEDC_TIMER,
        .freq_hz = BSP_BL_LEDC_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer_cfg), TAG, "LEDC timer config failed");

    const ledc_channel_config_t chan_cfg = {
        .gpio_num = BSP_LCD_BL_GPIO,
        .speed_mode = BSP_BL_LEDC_MODE,
        .channel = BSP_BL_LEDC_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = BSP_BL_LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
    };
    ESP_RETURN_ON_ERROR(ledc_channel_config(&chan_cfg), TAG, "LEDC channel config failed");

    ESP_LOGI(TAG, "Backlight PWM initialized on GPIO %d (5 kHz, 10-bit)", BSP_LCD_BL_GPIO);
    return ESP_OK;
}

esp_err_t bsp_display_set_backlight(uint8_t percent)
{
    if (percent > 100) {
        percent = 100;
    }
    uint32_t duty = (BSP_BL_LEDC_MAX_DUTY * percent) / 100U;
    ESP_RETURN_ON_ERROR(ledc_set_duty(BSP_BL_LEDC_MODE, BSP_BL_LEDC_CHANNEL, duty),
                        TAG, "ledc_set_duty failed");
    ESP_RETURN_ON_ERROR(ledc_update_duty(BSP_BL_LEDC_MODE, BSP_BL_LEDC_CHANNEL),
                        TAG, "ledc_update_duty failed");
    s_bl_percent = percent;
    return ESP_OK;
}

uint8_t bsp_display_get_backlight(void)
{
    return s_bl_percent;
}

esp_err_t bsp_display_init(bsp_display_t *disp)
{
    ESP_RETURN_ON_FALSE(disp != NULL, ESP_ERR_INVALID_ARG, TAG, "disp is NULL");
    memset(disp, 0, sizeof(*disp));

    /* 1. Initialize backlight PWM (off until first valid frame is ready) */
    ESP_RETURN_ON_ERROR(bsp_backlight_init(), TAG, "Backlight init failed");

    /* 2. Power on ESP32-P4 internal MIPI-DSI PHY LDO (2.5V on LDO_VO3) */
    const esp_ldo_channel_config_t ldo_cfg = {
        .chan_id = BSP_MIPI_DSI_PHY_PWR_LDO_CHAN,
        .voltage_mv = BSP_MIPI_DSI_PHY_PWR_LDO_VOLTAGE_MV,
    };
    ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&ldo_cfg, &s_mipi_phy_ldo),
                        TAG, "Acquire MIPI PHY LDO failed");
    ESP_LOGI(TAG, "MIPI-DSI PHY LDO channel %d enabled (%d mV)",
             BSP_MIPI_DSI_PHY_PWR_LDO_CHAN, BSP_MIPI_DSI_PHY_PWR_LDO_VOLTAGE_MV);

    /* 3. Create 2-lane MIPI-DSI bus (750 Mbps/lane) */
    const esp_lcd_dsi_bus_config_t bus_cfg = JD9165_PANEL_BUS_DSI_2CH_CONFIG();
    ESP_RETURN_ON_ERROR(esp_lcd_new_dsi_bus(&bus_cfg, &s_dsi_bus),
                        TAG, "Create MIPI-DSI bus failed");

    /* 4. Create MIPI-DBI command IO */
    const esp_lcd_dbi_io_config_t dbi_cfg = JD9165_PANEL_IO_DBI_CONFIG();
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_dbi(s_dsi_bus, &dbi_cfg, &s_dbi_io),
                        TAG, "Create MIPI-DBI IO failed");

    /* 5. Configure MIPI-DPI video timing (2026 V2/V3 1024x600@~60Hz, double-buffered RGB565) */
    const esp_lcd_dpi_panel_config_t dpi_cfg = {
        .virtual_channel = 0,
        .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
        .dpi_clock_freq_mhz = 52.0f,
        .in_color_format = LCD_COLOR_FMT_RGB565,
        .num_fbs = BSP_LCD_FB_NUM,
        .video_timing = {
            .h_size = BSP_LCD_H_RES,
            .v_size = BSP_LCD_V_RES,
            .hsync_pulse_width = 24,
            .hsync_back_porch = 136,
            .hsync_front_porch = 160,
            .vsync_pulse_width = 2,
            .vsync_back_porch = 21,
            .vsync_front_porch = 12,
        },
        .flags = {
            .use_dma2d = false,
        },
    };

    jd9165_vendor_config_t vendor_cfg = {
#if BSP_LCD_USE_CUSTOM_INIT_CMDS
        .init_cmds = s_jd9165_custom_init_cmds,
        .init_cmds_size = sizeof(s_jd9165_custom_init_cmds) / sizeof(s_jd9165_custom_init_cmds[0]),
#else
        .init_cmds = NULL,
        .init_cmds_size = 0,
#endif
        .mipi_config = {
            .dsi_bus = s_dsi_bus,
            .dpi_config = &dpi_cfg,
        },
    };

    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = BSP_LCD_RST_GPIO,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = BSP_LCD_BITS_PER_PIXEL,
        .vendor_config = &vendor_cfg,
    };

    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_jd9165(s_dbi_io, &panel_cfg, &disp->panel),
                        TAG, "Create JD9165 panel failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(disp->panel), TAG, "JD9165 reset failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(disp->panel), TAG, "JD9165 init failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(disp->panel, true), TAG, "JD9165 disp_on failed");

    /* 6. Retrieve driver-allocated double framebuffers in PSRAM */
    ESP_RETURN_ON_ERROR(
        esp_lcd_dpi_panel_get_frame_buffer(disp->panel, BSP_LCD_FB_NUM, &disp->fb[0], &disp->fb[1]),
        TAG, "Get DPI framebuffers failed");

    disp->back_fb_idx = 0;

    ESP_LOGI(TAG, "JD9165 1024x600 MIPI-DSI ready (RST=GPIO%d, FB0=%p, FB1=%p, %u bytes each)",
             BSP_LCD_RST_GPIO, disp->fb[0], disp->fb[1], (unsigned)BSP_LCD_FB_SIZE_BYTES);
    return ESP_OK;
}

void *bsp_display_get_back_fb(const bsp_display_t *disp)
{
    if (!disp) {
        return NULL;
    }
    return disp->fb[disp->back_fb_idx];
}

esp_err_t bsp_display_present(bsp_display_t *disp, bool cpu_wrote_buffer)
{
    ESP_RETURN_ON_FALSE(disp && disp->panel, ESP_ERR_INVALID_ARG, TAG, "invalid disp");

    void *fb = disp->fb[disp->back_fb_idx];
    if (cpu_wrote_buffer) {
        ESP_RETURN_ON_ERROR(
            esp_cache_msync(fb, BSP_LCD_FB_SIZE_BYTES,
                            ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED),
            TAG, "Framebuffer cache sync failed");
    }

    ESP_RETURN_ON_ERROR(
        esp_lcd_panel_draw_bitmap(disp->panel, 0, 0, BSP_LCD_H_RES, BSP_LCD_V_RES, fb),
        TAG, "esp_lcd_panel_draw_bitmap failed");

    disp->back_fb_idx ^= 1U;
    return ESP_OK;
}

esp_err_t bsp_display_fill_solid_rgb565(bsp_display_t *disp, uint16_t rgb565)
{
    ESP_RETURN_ON_FALSE(disp && disp->panel, ESP_ERR_INVALID_ARG, TAG, "invalid disp");

    uint16_t *fb = (uint16_t *)bsp_display_get_back_fb(disp);
    const size_t pixel_count = (size_t)BSP_LCD_H_RES * BSP_LCD_V_RES;
    const uint32_t pair = ((uint32_t)rgb565 << 16) | (uint32_t)rgb565;
    uint32_t *fb32 = (uint32_t *)fb;
    const size_t pair_count = pixel_count / 2U;

    for (size_t i = 0; i < pair_count; i++) {
        fb32[i] = pair;
    }

    return bsp_display_present(disp, true);
}

static const uint8_t *get_glyph_5x7(char c)
{
    static const uint8_t k_space[7] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t k_colon[7] = {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00};
    static const uint8_t k_dash[7]  = {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00};
    static const uint8_t k_digits[10][7] = {
        {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, /* 0 */
        {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}, /* 1 */
        {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, /* 2 */
        {0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E}, /* 3 */
        {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, /* 4 */
        {0x1F, 0x10, 0x10, 0x1E, 0x01, 0x01, 0x1E}, /* 5 */
        {0x0E, 0x10, 0x10, 0x1E, 0x11, 0x11, 0x0E}, /* 6 */
        {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}, /* 7 */
        {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, /* 8 */
        {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x01, 0x0E}, /* 9 */
    };
    static const uint8_t k_alpha[26][7] = {
        {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, /* A */
        {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}, /* B */
        {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}, /* C */
        {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}, /* D */
        {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, /* E */
        {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}, /* F */
        {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0E}, /* G */
        {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, /* H */
        {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, /* I */
        {0x07, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0C}, /* J */
        {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, /* K */
        {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}, /* L */
        {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}, /* M */
        {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}, /* N */
        {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, /* O */
        {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}, /* P */
        {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}, /* Q */
        {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}, /* R */
        {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}, /* S */
        {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, /* T */
        {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, /* U */
        {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}, /* V */
        {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}, /* W */
        {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}, /* X */
        {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}, /* Y */
        {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}, /* Z */
    };

    if (c >= 'a' && c <= 'z') {
        c = (char)(c - 'a' + 'A');
    }
    if (c >= 'A' && c <= 'Z') {
        return k_alpha[c - 'A'];
    }
    if (c >= '0' && c <= '9') {
        return k_digits[c - '0'];
    }
    if (c == ':') {
        return k_colon;
    }
    if (c == '-') {
        return k_dash;
    }
    return k_space;
}

esp_err_t bsp_display_draw_banner_text(bsp_display_t *disp,
                                       const char *text,
                                       uint16_t bg_rgb565,
                                       uint16_t fg_rgb565,
                                       uint16_t border_rgb565)
{
    ESP_RETURN_ON_FALSE(disp && disp->panel && text, ESP_ERR_INVALID_ARG, TAG, "invalid arg");

    uint16_t *fb = (uint16_t *)bsp_display_get_back_fb(disp);
    ESP_RETURN_ON_FALSE(fb != NULL, ESP_ERR_INVALID_STATE, TAG, "back_fb is NULL");

    memset(fb, 0, BSP_LCD_FB_SIZE_BYTES);

    const uint32_t scale = 5U;
    const uint32_t char_w = 5U * scale;
    const uint32_t char_h = 7U * scale;
    const uint32_t char_gap = scale;
    const uint32_t stride = char_w + char_gap;

    size_t len = strlen(text);
    const size_t max_chars = (BSP_LCD_H_RES - 80U) / stride;
    if (len > max_chars) {
        len = max_chars;
    }

    const uint32_t text_w = (len > 0) ? ((uint32_t)len * stride - char_gap) : 0U;
    const uint32_t pad_x = 40U;
    const uint32_t pad_y = 32U;
    uint32_t bw = text_w + pad_x * 2U;
    if (bw < 440U) {
        bw = 440U;
    }
    if (bw > BSP_LCD_H_RES - 32U) {
        bw = BSP_LCD_H_RES - 32U;
    }
    const uint32_t bh = char_h + pad_y * 2U;
    const uint32_t x0 = (BSP_LCD_H_RES - bw) / 2U;
    const uint32_t y0 = (BSP_LCD_V_RES - bh) / 2U;
    const uint32_t border = 5U;

    for (uint32_t y = y0; y < y0 + bh; y++) {
        uint16_t *row = fb + y * BSP_LCD_H_RES;
        bool y_edge = (y < y0 + border) || (y >= y0 + bh - border);
        for (uint32_t x = x0; x < x0 + bw; x++) {
            bool x_edge = (x < x0 + border) || (x >= x0 + bw - border);
            row[x] = (y_edge || x_edge) ? border_rgb565 : bg_rgb565;
        }
    }

    const uint32_t tx0 = x0 + (bw - text_w) / 2U;
    const uint32_t ty0 = y0 + (bh - char_h) / 2U;

    for (size_t i = 0; i < len; i++) {
        const uint8_t *glyph = get_glyph_5x7(text[i]);
        const uint32_t cx = tx0 + (uint32_t)i * stride;
        for (uint32_t r = 0; r < 7U; r++) {
            uint8_t bits = glyph[r];
            for (uint32_t c = 0; c < 5U; c++) {
                if ((bits & (1U << (4U - c))) == 0U) {
                    continue;
                }
                const uint32_t px0 = cx + c * scale;
                const uint32_t py0 = ty0 + r * scale;
                for (uint32_t dy = 0; dy < scale; dy++) {
                    uint16_t *row = fb + (py0 + dy) * BSP_LCD_H_RES;
                    for (uint32_t dx = 0; dx < scale; dx++) {
                        row[px0 + dx] = fg_rgb565;
                    }
                }
            }
        }
    }

    return bsp_display_present(disp, true);
}

esp_err_t bsp_i2c_init(void)
{
    if (s_touch_i2c_bus != NULL) {
        return ESP_OK;
    }

    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = BSP_TOUCH_I2C_SDA_GPIO,
        .scl_io_num = BSP_TOUCH_I2C_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_touch_i2c_bus),
                        TAG, "Shared I2C0 master bus init failed");

    /* Diagnostic scan of shared I2C0 bus (helps identify MIPI-CSI camera sensor & touch) */
    char found[128] = {0};
    size_t pos = 0;
    for (uint16_t addr = 0x08; addr <= 0x77; addr++) {
        if (i2c_master_probe(s_touch_i2c_bus, addr, 15) == ESP_OK) {
            int n = snprintf(found + pos, sizeof(found) - pos, "%s0x%02X",
                             (pos > 0) ? ", " : "", (unsigned)addr);
            if (n > 0 && pos + (size_t)n < sizeof(found)) {
                pos += (size_t)n;
            }
        }
    }
    ESP_LOGI(TAG, "Shared I2C0 bus ready (SDA=GPIO%d, SCL=GPIO%d); detected: [%s]",
             BSP_TOUCH_I2C_SDA_GPIO, BSP_TOUCH_I2C_SCL_GPIO,
             (pos > 0) ? found : "none");
    return ESP_OK;
}

i2c_master_bus_handle_t bsp_i2c_get_bus_handle(void)
{
    return s_touch_i2c_bus;
}

esp_err_t bsp_touch_init_hook(void)
{
    /* GT911 reset strap sequence: INT low + RST low->high selects I2C address 0x5D */
    gpio_config_t rst_cfg = {
        .pin_bit_mask = (1ULL << BSP_TOUCH_RST_GPIO) | (1ULL << BSP_TOUCH_INT_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&rst_cfg), TAG, "GT911 GPIO config failed");

    gpio_set_level(BSP_TOUCH_INT_GPIO, 0);
    gpio_set_level(BSP_TOUCH_RST_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(15));
    gpio_set_level(BSP_TOUCH_RST_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(55));

    /* Switch INT pin back to input */
    gpio_set_direction(BSP_TOUCH_INT_GPIO, GPIO_MODE_INPUT);

    ESP_RETURN_ON_ERROR(bsp_i2c_init(), TAG, "Shared I2C0 init failed");

    /* Probe 0x5D first, fallback to 0x14 */
    uint16_t addr = 0x5D;
    if (i2c_master_probe(s_touch_i2c_bus, 0x5D, 50) != ESP_OK) {
        if (i2c_master_probe(s_touch_i2c_bus, 0x14, 50) == ESP_OK) {
            addr = 0x14;
        } else {
            ESP_LOGW(TAG, "GT911 not detected at 0x5D or 0x14");
            return ESP_ERR_NOT_FOUND;
        }
    }

    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = 400000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_touch_i2c_bus, &dev_cfg, &s_gt911_dev),
                        TAG, "Add GT911 I2C device failed");

    /* Read 4-byte GT911 Product ID at 0x8140 */
    const uint8_t reg_pid[2] = {0x81, 0x40};
    uint8_t pid[4] = {0};
    if (i2c_master_transmit_receive(s_gt911_dev, reg_pid, sizeof(reg_pid), pid, sizeof(pid), 50) == ESP_OK) {
        ESP_LOGI(TAG, "GT911 touch ready at 0x%02X (PID='%.4s', SDA=GPIO%d, SCL=GPIO%d)",
                 addr, (const char *)pid, BSP_TOUCH_I2C_SDA_GPIO, BSP_TOUCH_I2C_SCL_GPIO);
    } else {
        ESP_LOGI(TAG, "GT911 touch ready at 0x%02X", addr);
    }
    return ESP_OK;
}

bool bsp_touch_read_points(bsp_touch_frame_t *out)
{
    if (!s_gt911_dev || !out) {
        return false;
    }

    const uint8_t reg_status[2] = {0x81, 0x4E};
    uint8_t status = 0;
    if (i2c_master_transmit_receive(s_gt911_dev, reg_status, sizeof(reg_status),
                                    &status, 1, 20) != ESP_OK) {
        return false;
    }

    if ((status & 0x80U) == 0U) {
        return false; /* No new sample ready yet; caller retains previous state */
    }

    out->count = 0;
    uint8_t touch_cnt = status & 0x0FU;

    if (touch_cnt > 0 && touch_cnt <= BSP_TOUCH_MAX_POINTS) {
        const uint8_t reg_pts[2] = {0x81, 0x4F};
        uint8_t buf[BSP_TOUCH_MAX_POINTS * 8] = {0};
        const size_t read_len = (size_t)touch_cnt * 8U;

        if (i2c_master_transmit_receive(s_gt911_dev, reg_pts, sizeof(reg_pts),
                                        buf, read_len, 20) == ESP_OK) {
            uint8_t valid = 0;
            for (uint8_t i = 0; i < touch_cnt; i++) {
                const uint8_t *p = &buf[i * 8U];
                uint8_t tid = p[0];
                uint16_t rx = (uint16_t)p[1] | ((uint16_t)p[2] << 8);
                uint16_t ry = (uint16_t)p[3] | ((uint16_t)p[4] << 8);
                uint16_t rsz = (uint16_t)p[5] | ((uint16_t)p[6] << 8);
                if (rx >= BSP_LCD_H_RES) {
                    rx = BSP_LCD_H_RES - 1U;
                }
                if (ry >= BSP_LCD_V_RES) {
                    ry = BSP_LCD_V_RES - 1U;
                }
                out->pts[valid].track_id = tid;
                out->pts[valid].x = rx;
                out->pts[valid].y = ry;
                out->pts[valid].size = rsz;
                valid++;
            }
            out->count = valid;
        }
    }

    /* Always clear buffer status register (0x814E = 0x00) whenever status & 0x80 was set */
    const uint8_t clear_cmd[3] = {0x81, 0x4E, 0x00};
    i2c_master_transmit(s_gt911_dev, clear_cmd, sizeof(clear_cmd), 20);
    return true;
}

bool bsp_touch_read_point(uint16_t *x, uint16_t *y)
{
    if (!x || !y) {
        return false;
    }
    bsp_touch_frame_t frame = {0};
    if (!bsp_touch_read_points(&frame) || frame.count == 0) {
        return false;
    }
    *x = frame.pts[0].x;
    *y = frame.pts[0].y;
    return true;
}
