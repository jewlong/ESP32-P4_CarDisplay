#include "video_pipeline.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "csi_camera.h"
#include "driver/jpeg_decode.h"
#include "driver/ppa.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sd_recorder.h"
#include "sdkconfig.h"
#include "usb/usb_host.h"
#include "usb/uvc_host.h"
#if CONFIG_NAV_MIRROR_ENABLE
#include "nav_stream.h"
#include "nav_touch_tx.h"
#endif

static const char *TAG = "video_pipeline";

#define USB_HOST_TASK_CORE          0
#define UVC_DRIVER_TASK_CORE        0
#define UVC_MANAGER_TASK_CORE       0
#define VIDEO_PROC_TASK_CORE        1

#define PREF_MJPEG_W                1280U
#define PREF_MJPEG_H                720U
#define PREF_MJPEG_FPS              30.0f

/* Zero-copy UVC MJPEG frame buffers allocated via jpeg_alloc_decoder_mem */
#define UVC_NUM_FRAME_BUFFERS       4
#define UVC_MJPEG_BUF_SIZE          (256U * 1024U)

#define SPLIT_HALF_W                (BSP_LCD_H_RES / 2U)
#define RGB565_BLACK                0x0000

typedef struct {
    uint8_t dev_addr;
    uint8_t uvc_stream_index;
    size_t frame_info_num;
} uvc_connect_msg_t;

static video_pipeline_config_t s_cfg;
static QueueHandle_t s_connect_queue = NULL;
static SemaphoreHandle_t s_disconnect_sem = NULL;
static SemaphoreHandle_t s_frame_ready_sem = NULL;
static SemaphoreHandle_t s_uvc_stream_mutex = NULL;
static SemaphoreHandle_t s_nav_mode_mutex = NULL;
static uvc_host_stream_hdl_t s_stream_hdl = NULL;

/* Depth-1 latest-frame slot for UVC (drop stale frame, keep newest only) */
static portMUX_TYPE s_frame_mux = portMUX_INITIALIZER_UNLOCKED;
static uvc_host_frame_t *s_latest_frame = NULL;
static bool s_stream_active = false;

/* Hardware JPEG decoder & PPA SRM handles + DMA-aligned PSRAM buffers */
static jpeg_decoder_handle_t s_jpeg_dec = NULL;
static ppa_client_handle_t s_ppa_srm = NULL;
static uint8_t *s_uvc_user_fbs[UVC_NUM_FRAME_BUFFERS] = {0};
static size_t s_uvc_user_fb_size = 0;
static uint8_t *s_rgb565_buf = NULL;
static size_t s_rgb565_buf_size = 0;
static uint32_t s_usb_src_w = 0;
static uint32_t s_usb_src_h = 0;
static bool s_usb_decoded_valid = false;

/* Runtime telemetry counters */
static atomic_uint_fast32_t s_rx_frames = 0;
static atomic_uint_fast32_t s_dropped_frames = 0;
static atomic_uint_fast32_t s_overflow_cnt = 0;
static atomic_uint_fast32_t s_underflow_cnt = 0;
static atomic_uint_fast32_t s_xfer_err_cnt = 0;

/* Live runtime-adjustable parameters & view mode */
static atomic_int s_view_mode = VIDEO_VIEW_SIDE_BY_SIDE;
static atomic_int s_last_camera_mode = VIDEO_VIEW_SIDE_BY_SIDE;
static atomic_bool s_view_mode_dirty = true;
static atomic_bool s_nav_available = false;
#if CONFIG_NAV_MIRROR_ENABLE
static atomic_int_fast64_t s_nav_enter_ts_us = 0;
static atomic_int_fast64_t s_nav_last_frame_ts_us = 0;
static atomic_bool s_nav_received_any = false;
#endif
static atomic_uint_fast32_t s_live_roi_offset_x = 0;
static atomic_uint_fast32_t s_live_max_roi_offset_x = 112;
static atomic_bool s_live_roi_x_initialized = false;
static atomic_bool s_live_mirror_x = false;

const char *video_pipeline_view_mode_name(video_view_mode_t mode)
{
    switch (mode) {
    case VIDEO_VIEW_USB_ONLY:       return "USB_ONLY";
    case VIDEO_VIEW_SIDE_BY_SIDE:   return "SIDE_BY_SIDE";
    case VIDEO_VIEW_FRONT_ONLY:     return "FRONT_ONLY";
    case VIDEO_VIEW_NAV_MAP:        return "NAV_MAP";
    default:                        return "UNKNOWN";
    }
}

static const char *uvc_fmt_to_str(enum uvc_host_stream_format fmt)
{
    switch (fmt) {
    case UVC_VS_FORMAT_MJPEG:   return "MJPEG";
    case UVC_VS_FORMAT_YUY2:    return "YUY2";
    case UVC_VS_FORMAT_H264:    return "H264";
    case UVC_VS_FORMAT_H265:    return "H265";
    case UVC_VS_FORMAT_NV12:    return "NV12";
    default:                    return "DEFAULT/OTHER";
    }
}

static float interval_to_fps(uint32_t interval_100ns)
{
    if (interval_100ns == 0) {
        return 0.0f;
    }
    return 10000000.0f / (float)interval_100ns;
}

static void on_csi_frame_ready(void *ctx)
{
    (void)ctx;
    if (atomic_load(&s_view_mode) == VIDEO_VIEW_NAV_MAP) {
        return;
    }
    if (s_frame_ready_sem) {
        xSemaphoreGive(s_frame_ready_sem);
    }
}

static void usb_host_lib_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "USB Host library task started on Core %d", xPortGetCoreID());
    while (1) {
        uint32_t event_flags = 0;
        esp_err_t err = usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "usb_host_lib_handle_events err=%s", esp_err_to_name(err));
            continue;
        }
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

static void uvc_driver_event_cb(const uvc_host_driver_event_data_t *event, void *user_ctx)
{
    (void)user_ctx;
    if (!event) {
        return;
    }
    if (event->type == UVC_HOST_DRIVER_EVENT_DEVICE_CONNECTED) {
        uvc_connect_msg_t msg = {
            .dev_addr = event->device_connected.dev_addr,
            .uvc_stream_index = event->device_connected.uvc_stream_index,
            .frame_info_num = event->device_connected.frame_info_num,
        };
        ESP_LOGI(TAG, "UVC device connected: addr=%u, stream_idx=%u, frame_modes=%u",
                 msg.dev_addr, msg.uvc_stream_index, (unsigned)msg.frame_info_num);
        if (s_connect_queue) {
            xQueueOverwrite(s_connect_queue, &msg);
        }
    }
}

static void uvc_stream_event_cb(const uvc_host_stream_event_data_t *event, void *user_ctx)
{
    (void)user_ctx;
    if (!event) {
        return;
    }
    switch (event->type) {
    case UVC_HOST_TRANSFER_ERROR:
        atomic_fetch_add(&s_xfer_err_cnt, 1);
        break;
    case UVC_HOST_DEVICE_DISCONNECTED:
        ESP_LOGW(TAG, "UVC device disconnected");
        if (s_disconnect_sem) {
            xSemaphoreGive(s_disconnect_sem);
        }
        if (s_frame_ready_sem) {
            xSemaphoreGive(s_frame_ready_sem);
        }
        break;
    case UVC_HOST_FRAME_BUFFER_OVERFLOW:
        atomic_fetch_add(&s_overflow_cnt, 1);
        break;
    case UVC_HOST_FRAME_BUFFER_UNDERFLOW:
        atomic_fetch_add(&s_underflow_cnt, 1);
        break;
    default:
        break;
    }
}

/*
 * Depth-1 latest-frame handoff (runs on Core 0 UVC driver task):
 * - If Front-Only mode is active, return immediately to avoid unnecessary work.
 * - Otherwise drop any previous unprocessed frame and wake Core 1 compositor.
 */
static bool uvc_frame_cb(const uvc_host_frame_t *frame, void *user_ctx)
{
    (void)user_ctx;
    if (!frame || !frame->data || frame->data_len == 0) {
        return true;
    }

    atomic_fetch_add(&s_rx_frames, 1);

    /* Always feed USB MJPEG stream to SD loop recorder regardless of current display view mode */
    if (s_stream_active && s_usb_src_w > 0 && s_usb_src_h > 0) {
        sd_recorder_submit_usb_mjpeg(frame->data, frame->data_len, s_usb_src_w, s_usb_src_h);
    }

    if (!s_cfg.enable_display_output || !s_stream_active) {
        return true;
    }
    int cur_mode = atomic_load(&s_view_mode);
    if (cur_mode == VIDEO_VIEW_FRONT_ONLY || cur_mode == VIDEO_VIEW_NAV_MAP) {
        return true;
    }

    uvc_host_frame_t *stale = NULL;
    taskENTER_CRITICAL(&s_frame_mux);
    if (s_stream_active) {
        stale = s_latest_frame;
        s_latest_frame = (uvc_host_frame_t *)frame;
    } else {
        taskEXIT_CRITICAL(&s_frame_mux);
        return true;
    }
    taskEXIT_CRITICAL(&s_frame_mux);

    if (stale) {
        uvc_host_frame_return(s_stream_hdl, stale);
        atomic_fetch_add(&s_dropped_frames, 1);
    }

    xSemaphoreGive(s_frame_ready_sem);
    return false;
}

static float pick_best_fps_for_mode(const uvc_host_frame_info_t *info, float target_fps)
{
    if (info->interval_type == 0) {
        float max_fps = interval_to_fps(info->interval_min);
        float min_fps = interval_to_fps(info->interval_max);
        if (target_fps >= min_fps && target_fps <= max_fps) {
            return target_fps;
        }
        return (max_fps > 0.0f) ? max_fps : interval_to_fps(info->default_interval);
    }

    size_t count = info->interval_type;
    if (count > CONFIG_UVC_INTERVAL_ARRAY_SIZE) {
        count = CONFIG_UVC_INTERVAL_ARRAY_SIZE;
    }

    float best_fps = 0.0f;
    float best_diff = 1e9f;
    for (size_t i = 0; i < count; i++) {
        float fps = interval_to_fps(info->interval[i]);
        if (fps <= 0.0f) {
            continue;
        }
        float diff = fabsf(fps - target_fps);
        if (diff < best_diff) {
            best_diff = diff;
            best_fps = fps;
        }
    }

    if (best_fps <= 0.0f) {
        best_fps = interval_to_fps(info->default_interval);
    }
    return best_fps;
}

static bool probe_and_select_mjpeg_mode(const uvc_connect_msg_t *msg,
                                        uvc_host_stream_format_t *out_fmt)
{
    size_t list_size = msg->frame_info_num;
    if (list_size == 0) {
        if (uvc_host_get_frame_list(msg->dev_addr, msg->uvc_stream_index, NULL, &list_size) != ESP_OK ||
            list_size == 0) {
            ESP_LOGE(TAG, "Failed to query UVC frame list size");
            return false;
        }
    }

    uvc_host_frame_info_t *list = calloc(list_size, sizeof(uvc_host_frame_info_t));
    if (!list) {
        ESP_LOGE(TAG, "No memory for UVC frame list (%u entries)", (unsigned)list_size);
        return false;
    }

    esp_err_t err = uvc_host_get_frame_list(msg->dev_addr, msg->uvc_stream_index,
                                            (uvc_host_frame_info_t (*)[])list, &list_size);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uvc_host_get_frame_list failed: %s", esp_err_to_name(err));
        free(list);
        return false;
    }

    bool found_preferred = false;
    bool found_fallback = false;
    uvc_host_stream_format_t fallback_fmt = {0};
    uint64_t fallback_score = 0;

    for (size_t i = 0; i < list_size; i++) {
        const uvc_host_frame_info_t *fi = &list[i];
        if (fi->format != UVC_VS_FORMAT_MJPEG) {
            continue;
        }

        if (fi->h_res == PREF_MJPEG_W && fi->v_res == PREF_MJPEG_H) {
            out_fmt->format = UVC_VS_FORMAT_MJPEG;
            out_fmt->h_res = fi->h_res;
            out_fmt->v_res = fi->v_res;
            out_fmt->fps = pick_best_fps_for_mode(fi, PREF_MJPEG_FPS);
            found_preferred = true;
        }

        if ((fi->h_res % 16U) == 0U && (fi->v_res % 16U) == 0U) {
            float fps = pick_best_fps_for_mode(fi, PREF_MJPEG_FPS);
            uint64_t pixels = (uint64_t)fi->h_res * (uint64_t)fi->v_res;
            uint64_t score = ((fps >= 25.0f) ? (1ULL << 40) : 0ULL) + pixels;
            if (!found_fallback || score > fallback_score) {
                fallback_score = score;
                fallback_fmt.format = UVC_VS_FORMAT_MJPEG;
                fallback_fmt.h_res = fi->h_res;
                fallback_fmt.v_res = fi->v_res;
                fallback_fmt.fps = fps;
                found_fallback = true;
            }
        }
    }

    free(list);

    if (found_preferred) {
        ESP_LOGI(TAG, "Selected preferred MJPEG mode: %ux%u @ %.1f fps",
                 out_fmt->h_res, out_fmt->v_res, out_fmt->fps);
        return true;
    }
    if (found_fallback) {
        *out_fmt = fallback_fmt;
        ESP_LOGI(TAG, "Selected fallback 16px-aligned MJPEG mode: %ux%u @ %.1f fps",
                 out_fmt->h_res, out_fmt->v_res, out_fmt->fps);
        return true;
    }

    ESP_LOGE(TAG, "No 16-pixel-aligned MJPEG mode found");
    return false;
}

static esp_err_t ensure_hw_decode_buffers(uint32_t src_w, uint32_t src_h)
{
    uint32_t padded_w = (src_w + 15U) & ~15U;
    uint32_t padded_h = (src_h + 15U) & ~15U;
    size_t needed = (size_t)padded_w * (size_t)padded_h * 2U; /* RGB565 */

    if (s_rgb565_buf && s_rgb565_buf_size >= needed) {
        return ESP_OK;
    }

    if (s_rgb565_buf) {
        free(s_rgb565_buf);
        s_rgb565_buf = NULL;
        s_rgb565_buf_size = 0;
    }

    const jpeg_decode_memory_alloc_cfg_t out_mem_cfg = {
        .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER,
    };
    s_rgb565_buf = (uint8_t *)jpeg_alloc_decoder_mem(needed, &out_mem_cfg, &s_rgb565_buf_size);
    ESP_RETURN_ON_FALSE(s_rgb565_buf != NULL, ESP_ERR_NO_MEM, TAG,
                        "Failed to allocate %u-byte JPEG RGB565 output buffer", (unsigned)needed);

    ESP_LOGI(TAG, "HW JPEG RGB565 decode buffer ready: %p (%u bytes, %ux%u)",
             s_rgb565_buf, (unsigned)s_rgb565_buf_size, (unsigned)padded_w, (unsigned)padded_h);
    return ESP_OK;
}

/*
 * Build aspect-ratio-preserving PPA SRM config for any source RGB565 buffer
 * into an arbitrary destination viewport (dst_x, dst_y, dst_w, dst_h) inside 1024x600 FB.
 * Uses 1/16 quantized scale factors guaranteed to stay strictly within viewport bounds.
 */
static void build_ppa_srm_viewport(ppa_srm_oper_config_t *srm,
                                   void *src_buf, uint32_t src_w, uint32_t src_h,
                                   void *dst_fb,
                                   uint32_t dst_x, uint32_t dst_y,
                                   uint32_t dst_w, uint32_t dst_h,
                                   bool mirror_x,
                                   bool apply_custom_usb_roi)
{
    uint32_t bx = 0, by = 0, bw = src_w, bh = src_h;
    float scale = 1.0f;

    if (apply_custom_usb_roi && s_cfg.roi_width > 0 && s_cfg.roi_height > 0) {
        bx = s_cfg.roi_offset_x;
        by = s_cfg.roi_offset_y;
        bw = s_cfg.roi_width;
        bh = s_cfg.roi_height;
        if (bx >= src_w) bx = 0;
        if (by >= src_h) by = 0;
        if (bx + bw > src_w) bw = src_w - bx;
        if (by + bh > src_h) bh = src_h - by;

        float sx = floorf(((float)dst_w / (float)bw) * 16.0f) / 16.0f;
        float sy = floorf(((float)dst_h / (float)bh) * 16.0f) / 16.0f;
        scale = fminf(sx, sy);
        if (scale < (1.0f / 16.0f)) {
            scale = 1.0f / 16.0f;
        }
    } else {
        /* Aspect-preserving center-crop ("cover") quantized to 1/16 PPA SRM step */
        float min_s = fmaxf((float)dst_w / (float)src_w, (float)dst_h / (float)src_h);
        scale = ceilf(min_s * 16.0f) / 16.0f;
        if (scale < (1.0f / 16.0f)) {
            scale = 1.0f / 16.0f;
        }
        if (scale > 15.9375f) {
            scale = 15.9375f;
        }

        bw = (uint32_t)floorf((float)dst_w / scale);
        bh = (uint32_t)floorf((float)dst_h / scale);
        if (bw > src_w) bw = src_w;
        if (bh > src_h) bh = src_h;
        bw &= ~1U;
        bh &= ~1U;
        if (bw < 2U) bw = 2U;
        if (bh < 2U) bh = 2U;

        while (bw > 2U && (uint32_t)((float)bw * scale) > dst_w) {
            bw -= 2U;
        }
        while (bh > 2U && (uint32_t)((float)bh * scale) > dst_h) {
            bh -= 2U;
        }

        bx = ((src_w - bw) / 2U) & ~1U;
        by = ((src_h - bh) / 2U) & ~1U;

        if (apply_custom_usb_roi) {
            uint32_t max_ox = (src_w > bw) ? (src_w - bw) : 0U;
            atomic_store(&s_live_max_roi_offset_x, max_ox);
            bool expected = false;
            if (atomic_compare_exchange_strong(&s_live_roi_x_initialized, &expected, true)) {
                atomic_store(&s_live_roi_offset_x, bx);
            } else {
                bx = (uint32_t)atomic_load(&s_live_roi_offset_x);
                if (bx > max_ox) {
                    bx = max_ox;
                }
            }
        }
    }

    uint32_t out_w = (uint32_t)((float)bw * scale);
    uint32_t out_h = (uint32_t)((float)bh * scale);
    if (out_w > dst_w) out_w = dst_w;
    if (out_h > dst_h) out_h = dst_h;

    uint32_t out_ox = dst_x + ((dst_w - out_w) / 2U);
    uint32_t out_oy = dst_y + ((dst_h - out_h) / 2U);

    memset(srm, 0, sizeof(*srm));
    srm->in.buffer = src_buf;
    srm->in.pic_w = src_w;
    srm->in.pic_h = src_h;
    srm->in.block_w = bw;
    srm->in.block_h = bh;
    srm->in.block_offset_x = bx;
    srm->in.block_offset_y = by;
    srm->in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;

    srm->out.buffer = dst_fb;
    srm->out.buffer_size = BSP_LCD_FB_SIZE_BYTES;
    srm->out.pic_w = BSP_LCD_H_RES;
    srm->out.pic_h = BSP_LCD_V_RES;
    srm->out.block_offset_x = out_ox;
    srm->out.block_offset_y = out_oy;
    srm->out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;

    srm->rotation_angle = PPA_SRM_ROTATION_ANGLE_0;
    srm->scale_x = scale;
    srm->scale_y = scale;
    srm->mirror_x = mirror_x;
    srm->mirror_y = false;
    srm->rgb_swap = false;
    srm->byte_swap = false;
    srm->alpha_update_mode = PPA_ALPHA_NO_CHANGE;
    srm->mode = PPA_TRANS_MODE_BLOCKING;
}

#if CONFIG_NAV_MIRROR_ENABLE
/*
 * Dedicated PPA SRM config for Navigation MJPEG buffers:
 * - Uses 16-px / 8-px padded decoder stride (padded_w, padded_h) as in.pic_w/pic_h
 * - Crops strictly inside (0, 0, active_w, active_h) so padding rows are never displayed
 * - Uses exact 1.0x for 1024x600, 2.0x for 512x300, or aspect-preserving contain/fit
 *   quantized to 1/16 step so no Google Maps UI elements are clipped.
 */
static void build_ppa_srm_nav_viewport(ppa_srm_oper_config_t *srm,
                                       void *src_buf,
                                       uint32_t padded_w, uint32_t padded_h,
                                       uint32_t active_w, uint32_t active_h,
                                       void *dst_fb)
{
    uint32_t bw = active_w & ~1U;
    uint32_t bh = active_h & ~1U;
    if (bw < 2U) bw = 2U;
    if (bh < 2U) bh = 2U;

    float scale = 1.0f;
    if (bw == BSP_LCD_H_RES && bh == BSP_LCD_V_RES) {
        scale = 1.0f;
    } else if (bw == 512U && bh == 300U) {
        scale = 2.0f;
    } else {
        float sx = (float)BSP_LCD_H_RES / (float)bw;
        float sy = (float)BSP_LCD_V_RES / (float)bh;
        /* Ceil to 1/16 PPA step so landscape frames fill the 1024px width cleanly (<6% edge trim) */
        scale = ceilf(fminf(sx, sy) * 16.0f) / 16.0f;
        if (scale < (1.0f / 16.0f)) {
            scale = 1.0f / 16.0f;
        }
        if (scale > 15.9375f) {
            scale = 15.9375f;
        }
        uint32_t max_bw = (uint32_t)floorf((float)BSP_LCD_H_RES / scale) & ~1U;
        uint32_t max_bh = (uint32_t)floorf((float)BSP_LCD_V_RES / scale) & ~1U;
        if (max_bw >= 2U && bw > max_bw) {
            bw = max_bw;
        }
        if (max_bh >= 2U && bh > max_bh) {
            bh = max_bh;
        }
        while (bw > 2U && (uint32_t)((float)bw * scale) > BSP_LCD_H_RES) {
            bw -= 2U;
        }
        while (bh > 2U && (uint32_t)((float)bh * scale) > BSP_LCD_V_RES) {
            bh -= 2U;
        }
    }

    uint32_t bx = (active_w > bw) ? (((active_w - bw) / 2U) & ~1U) : 0U;
    uint32_t by = (active_h > bh) ? (((active_h - bh) / 2U) & ~1U) : 0U;

    uint32_t out_w = (uint32_t)((float)bw * scale);
    uint32_t out_h = (uint32_t)((float)bh * scale);
    if (out_w > BSP_LCD_H_RES) out_w = BSP_LCD_H_RES;
    if (out_h > BSP_LCD_V_RES) out_h = BSP_LCD_V_RES;

    uint32_t out_ox = (BSP_LCD_H_RES - out_w) / 2U;
    uint32_t out_oy = (BSP_LCD_V_RES - out_h) / 2U;

    memset(srm, 0, sizeof(*srm));
    srm->in.buffer = src_buf;
    srm->in.pic_w = padded_w;
    srm->in.pic_h = padded_h;
    srm->in.block_w = bw;
    srm->in.block_h = bh;
    srm->in.block_offset_x = bx;
    srm->in.block_offset_y = by;
    srm->in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;

    srm->out.buffer = dst_fb;
    srm->out.buffer_size = BSP_LCD_FB_SIZE_BYTES;
    srm->out.pic_w = BSP_LCD_H_RES;
    srm->out.pic_h = BSP_LCD_V_RES;
    srm->out.block_offset_x = out_ox;
    srm->out.block_offset_y = out_oy;
    srm->out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;

    srm->rotation_angle = PPA_SRM_ROTATION_ANGLE_0;
    srm->scale_x = scale;
    srm->scale_y = scale;
    srm->mirror_x = false;
    srm->mirror_y = false;
    srm->rgb_swap = false;
    srm->byte_swap = false;
    srm->alpha_update_mode = PPA_ALPHA_NO_CHANGE;
    srm->mode = PPA_TRANS_MODE_BLOCKING;
}

static void draw_nav_signal_lost_banner(bsp_display_t *disp)
{
    if (!disp) {
        return;
    }
    uint16_t *fb = (uint16_t *)bsp_display_get_back_fb(disp);
    if (!fb) {
        return;
    }
    const size_t total_px = (size_t)BSP_LCD_H_RES * BSP_LCD_V_RES;
    memset(fb, 0, total_px * sizeof(uint16_t));

    /* Centered 320x80 red banner with 4-px white border */
    const uint32_t bw = 320U;
    const uint32_t bh = 80U;
    const uint32_t x0 = (BSP_LCD_H_RES - bw) / 2U;
    const uint32_t y0 = (BSP_LCD_V_RES - bh) / 2U;
    const uint16_t color_red = 0xC000;
    const uint16_t color_white = 0xFFFF;

    for (uint32_t y = y0; y < y0 + bh; y++) {
        uint16_t *row = fb + y * BSP_LCD_H_RES;
        bool y_border = (y < y0 + 4U) || (y >= y0 + bh - 4U);
        for (uint32_t x = x0; x < x0 + bw; x++) {
            bool x_border = (x < x0 + 4U) || (x >= x0 + bw - 4U);
            row[x] = (y_border || x_border) ? color_white : color_red;
        }
    }
    bsp_display_present(disp, true);
}
#endif /* CONFIG_NAV_MIRROR_ENABLE */

/*
 * Core 0 task: manages USB UVC camera hot-plug, descriptor negotiation, open, and clean disconnect.
 * Decoupled from Core 1 compositor so MIPI-CSI front camera runs smoothly even when USB is unplugged.
 */
static void uvc_manager_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "UVC manager task started on Core %d; waiting for USB camera...", xPortGetCoreID());

    while (1) {
        uvc_connect_msg_t msg;
        if (xQueueReceive(s_connect_queue, &msg, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        xSemaphoreTake(s_disconnect_sem, 0);

        uvc_host_stream_format_t chosen_fmt = {0};
        if (!probe_and_select_mjpeg_mode(&msg, &chosen_fmt)) {
            continue;
        }

        xSemaphoreTake(s_uvc_stream_mutex, portMAX_DELAY);
        esp_err_t buf_err = ensure_hw_decode_buffers(chosen_fmt.h_res, chosen_fmt.v_res);
        xSemaphoreGive(s_uvc_stream_mutex);
        if (buf_err != ESP_OK) {
            continue;
        }

        const uvc_host_stream_config_t stream_cfg = {
            .event_cb = uvc_stream_event_cb,
            .frame_cb = uvc_frame_cb,
            .user_ctx = NULL,
            .usb = {
                .dev_addr = msg.dev_addr,
                .vid = UVC_HOST_ANY_VID,
                .pid = UVC_HOST_ANY_PID,
                .uvc_stream_index = msg.uvc_stream_index,
            },
            .vs_format = chosen_fmt,
            .advanced = {
                .number_of_frame_buffers = UVC_NUM_FRAME_BUFFERS,
                .frame_size = s_uvc_user_fb_size,
                .frame_heap_caps = 0,
                .number_of_urbs = 4,
                .urb_size = 16 * 1024,
                .user_frame_buffers = s_uvc_user_fbs,
            },
        };

        uvc_host_stream_hdl_t hdl = NULL;
        esp_err_t err = uvc_host_stream_open(&stream_cfg, pdMS_TO_TICKS(5000), &hdl);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "uvc_host_stream_open failed: %s", esp_err_to_name(err));
            continue;
        }

        uvc_host_stream_format_t actual_fmt = {0};
        uvc_host_stream_format_get(hdl, &actual_fmt);
        ESP_LOGI(TAG, "UVC stream opened: %s %ux%u @ %.1f fps (mirror_x=%d)",
                 uvc_fmt_to_str(actual_fmt.format),
                 actual_fmt.h_res, actual_fmt.v_res, actual_fmt.fps,
                 (int)s_cfg.mirror_x);

        atomic_store(&s_rx_frames, 0);
        atomic_store(&s_dropped_frames, 0);
        atomic_store(&s_overflow_cnt, 0);
        atomic_store(&s_underflow_cnt, 0);
        atomic_store(&s_xfer_err_cnt, 0);

        xSemaphoreTake(s_uvc_stream_mutex, portMAX_DELAY);
        s_stream_hdl = hdl;
        s_usb_src_w = actual_fmt.h_res;
        s_usb_src_h = actual_fmt.v_res;
        s_usb_decoded_valid = false;
        taskENTER_CRITICAL(&s_frame_mux);
        s_latest_frame = NULL;
        s_stream_active = true;
        taskEXIT_CRITICAL(&s_frame_mux);
        xSemaphoreGive(s_uvc_stream_mutex);

        err = uvc_host_stream_start(hdl);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "uvc_host_stream_start failed: %s", esp_err_to_name(err));
            xSemaphoreTake(s_uvc_stream_mutex, portMAX_DELAY);
            taskENTER_CRITICAL(&s_frame_mux);
            s_stream_active = false;
            taskEXIT_CRITICAL(&s_frame_mux);
            s_stream_hdl = NULL;
            xSemaphoreGive(s_uvc_stream_mutex);
            uvc_host_stream_close(hdl);
            continue;
        }

        ESP_LOGI(TAG, "USB UVC stream RUNNING");

        /* Block until camera disconnects */
        xSemaphoreTake(s_disconnect_sem, portMAX_DELAY);

        ESP_LOGW(TAG, "Closing UVC stream after disconnect...");
        uvc_host_stream_stop(hdl);

        xSemaphoreTake(s_uvc_stream_mutex, portMAX_DELAY);
        uvc_host_frame_t *leftover = NULL;
        taskENTER_CRITICAL(&s_frame_mux);
        s_stream_active = false;
        leftover = s_latest_frame;
        s_latest_frame = NULL;
        taskEXIT_CRITICAL(&s_frame_mux);
        if (leftover) {
            uvc_host_frame_return(hdl, leftover);
        }
        s_usb_decoded_valid = false;
        s_stream_hdl = NULL;
        xSemaphoreGive(s_uvc_stream_mutex);

        uvc_host_stream_close(hdl);
        atomic_store(&s_view_mode_dirty, true);
        if (s_frame_ready_sem) {
            xSemaphoreGive(s_frame_ready_sem);
        }
        ESP_LOGI(TAG, "UVC stream closed; waiting for camera re-plug");
    }
}

/*
 * Core 1 task: HW JPEG decode (USB) + PPA SRM compositor (USB / Side-by-Side / Front CSI) -> MIPI-DSI.
 */
static void video_compositor_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Video compositor task started on Core %d (initial mode: %s)",
             xPortGetCoreID(),
             video_pipeline_view_mode_name((video_view_mode_t)atomic_load(&s_view_mode)));

    const jpeg_decode_cfg_t jpeg_cfg = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR, /* Little-endian RGB565 */
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };

    uint32_t disp_frames = 0;
    uint32_t jpeg_frames = 0;
    uint32_t jpeg_err_cnt = 0;
    uint32_t ppa_err_cnt = 0;
    int64_t jpeg_us_accum = 0;
    int64_t ppa_us_accum = 0;
    int64_t stats_ts_us = esp_timer_get_time();
#if CONFIG_NAV_MIRROR_ENABLE
    uint32_t last_nav_w = 0;
    uint32_t last_nav_h = 0;
    int64_t last_nav_err_log_us = 0;
#endif

    while (1) {
        xSemaphoreTake(s_frame_ready_sem, pdMS_TO_TICKS(100));

        const video_view_mode_t mode = (video_view_mode_t)atomic_load(&s_view_mode);

        /* Clear both framebuffers once on mode switch so no stale pixels remain in empty/border areas */
        if (atomic_exchange(&s_view_mode_dirty, false) && s_cfg.display) {
            bsp_display_fill_solid_rgb565(s_cfg.display, RGB565_BLACK);
            bsp_display_fill_solid_rgb565(s_cfg.display, RGB565_BLACK);
#if CONFIG_NAV_MIRROR_ENABLE
            last_nav_w = 0;
            last_nav_h = 0;
#endif
        }

        /* Step 1: Decode newest USB UVC MJPEG frame if needed by current view mode */
        bool usb_updated = false;
        if (s_cfg.enable_display_output &&
            mode != VIDEO_VIEW_FRONT_ONLY &&
            mode != VIDEO_VIEW_NAV_MAP) {
            xSemaphoreTake(s_uvc_stream_mutex, portMAX_DELAY);
            uvc_host_frame_t *frame = NULL;
            taskENTER_CRITICAL(&s_frame_mux);
            frame = s_latest_frame;
            s_latest_frame = NULL;
            taskEXIT_CRITICAL(&s_frame_mux);

            if (frame && s_stream_hdl && s_rgb565_buf) {
                const int64_t t0 = esp_timer_get_time();
                uint32_t decoded_bytes = 0;
                esp_err_t jerr = jpeg_decoder_process(
                    s_jpeg_dec, &jpeg_cfg,
                    frame->data, (uint32_t)frame->data_len,
                    s_rgb565_buf, (uint32_t)s_rgb565_buf_size,
                    &decoded_bytes);
                uvc_host_frame_return(s_stream_hdl, frame);
                const int64_t t1 = esp_timer_get_time();

                if (jerr == ESP_OK) {
                    s_usb_decoded_valid = true;
                    usb_updated = true;
                    jpeg_frames++;
                    jpeg_us_accum += (t1 - t0);
                } else {
                    jpeg_err_cnt++;
                }
            } else if (frame && s_stream_hdl) {
                uvc_host_frame_return(s_stream_hdl, frame);
            }
            xSemaphoreGive(s_uvc_stream_mutex);
        } else {
            /* Discard any queued UVC frame immediately when in Front-Only mode */
            xSemaphoreTake(s_uvc_stream_mutex, portMAX_DELAY);
            uvc_host_frame_t *frame = NULL;
            taskENTER_CRITICAL(&s_frame_mux);
            frame = s_latest_frame;
            s_latest_frame = NULL;
            taskEXIT_CRITICAL(&s_frame_mux);
            if (frame && s_stream_hdl) {
                uvc_host_frame_return(s_stream_hdl, frame);
            }
            xSemaphoreGive(s_uvc_stream_mutex);
        }

        /* Step 2: Composite onto MIPI-DSI back framebuffer via HW PPA SRM */
        if (s_cfg.enable_display_output && s_cfg.display) {
            void *back_fb = bsp_display_get_back_fb(s_cfg.display);
            bool rendered_any = false;
            const int64_t tp0 = esp_timer_get_time();

            if (mode == VIDEO_VIEW_USB_ONLY) {
                if (usb_updated && s_usb_decoded_valid && s_rgb565_buf) {
                    ppa_srm_oper_config_t srm_cfg;
                    build_ppa_srm_viewport(&srm_cfg,
                                           s_rgb565_buf, s_usb_src_w, s_usb_src_h,
                                           back_fb, 0, 0, BSP_LCD_H_RES, BSP_LCD_V_RES,
                                           atomic_load(&s_live_mirror_x), true);
                    if (ppa_do_scale_rotate_mirror(s_ppa_srm, &srm_cfg) == ESP_OK) {
                        rendered_any = true;
                    } else {
                        ppa_err_cnt++;
                    }
                }
            } else if (mode == VIDEO_VIEW_FRONT_ONLY) {
                csi_frame_t csi_frame;
                if (csi_camera_acquire_latest(&csi_frame)) {
                    ppa_srm_oper_config_t srm_cfg;
                    build_ppa_srm_viewport(&srm_cfg,
                                           csi_frame.data, csi_frame.width, csi_frame.height,
                                           back_fb, 0, 0, BSP_LCD_H_RES, BSP_LCD_V_RES,
                                           s_cfg.front_mirror_x, false);
                    if (ppa_do_scale_rotate_mirror(s_ppa_srm, &srm_cfg) == ESP_OK) {
                        rendered_any = true;
                    } else {
                        ppa_err_cnt++;
                    }
                    csi_camera_release_frame(&csi_frame);
                }
            } else if (mode == VIDEO_VIEW_SIDE_BY_SIDE) {
                /* Left half (0..511, 512x600): USB blind-spot camera */
                if (s_usb_decoded_valid && s_rgb565_buf) {
                    ppa_srm_oper_config_t srm_left;
                    build_ppa_srm_viewport(&srm_left,
                                           s_rgb565_buf, s_usb_src_w, s_usb_src_h,
                                           back_fb, 0, 0, SPLIT_HALF_W, BSP_LCD_V_RES,
                                           atomic_load(&s_live_mirror_x), false);
                    if (ppa_do_scale_rotate_mirror(s_ppa_srm, &srm_left) == ESP_OK) {
                        rendered_any = true;
                    } else {
                        ppa_err_cnt++;
                    }
                }

                /* Right half (512..1023, 512x600): Onboard MIPI-CSI front camera */
                csi_frame_t csi_frame;
                if (csi_camera_acquire_latest(&csi_frame)) {
                    ppa_srm_oper_config_t srm_right;
                    build_ppa_srm_viewport(&srm_right,
                                           csi_frame.data, csi_frame.width, csi_frame.height,
                                           back_fb, SPLIT_HALF_W, 0, SPLIT_HALF_W, BSP_LCD_V_RES,
                                           s_cfg.front_mirror_x, false);
                    if (ppa_do_scale_rotate_mirror(s_ppa_srm, &srm_right) == ESP_OK) {
                        rendered_any = true;
                    } else {
                        ppa_err_cnt++;
                    }
                    csi_camera_release_frame(&csi_frame);
                }
            }
#if CONFIG_NAV_MIRROR_ENABLE
            else if (mode == VIDEO_VIEW_NAV_MAP) {
                nav_jpeg_frame_t nav_frame = {0};
                if (nav_stream_acquire_latest(&nav_frame)) {
                    jpeg_decode_picture_info_t info = {0};
                    esp_err_t ierr = jpeg_decoder_get_info(nav_frame.data, (uint32_t)nav_frame.len, &info);
                    if (ierr == ESP_OK &&
                        info.width >= 16U && info.width <= 2560U &&
                        info.height >= 16U && info.height <= 2560U) {
                        uint32_t align_x = 16U;
                        uint32_t align_y = 16U;
                        if (info.sample_method == JPEG_DOWN_SAMPLING_YUV422) {
                            align_x = 16U;
                            align_y = 8U;
                        } else if (info.sample_method == JPEG_DOWN_SAMPLING_YUV444 ||
                                   info.sample_method == JPEG_DOWN_SAMPLING_GRAY) {
                            align_x = 8U;
                            align_y = 8U;
                        }
                        uint32_t padded_w = (info.width + align_x - 1U) & ~(align_x - 1U);
                        uint32_t padded_h = (info.height + align_y - 1U) & ~(align_y - 1U);

                        if (info.width != last_nav_w || info.height != last_nav_h) {
                            ESP_LOGI(TAG, "Nav JPEG resolution: %ux%u (padded %ux%u, sample=%d)",
                                     (unsigned)info.width, (unsigned)info.height,
                                     (unsigned)padded_w, (unsigned)padded_h,
                                     (int)info.sample_method);
                            bsp_display_fill_solid_rgb565(s_cfg.display, RGB565_BLACK);
                            bsp_display_fill_solid_rgb565(s_cfg.display, RGB565_BLACK);
                            back_fb = bsp_display_get_back_fb(s_cfg.display);
                            last_nav_w = info.width;
                            last_nav_h = info.height;
                        }

                        xSemaphoreTake(s_uvc_stream_mutex, portMAX_DELAY);
                        s_usb_decoded_valid = false;
                        if (ensure_hw_decode_buffers(padded_w, padded_h) == ESP_OK && s_rgb565_buf) {
                            const int64_t t0 = esp_timer_get_time();
                            uint32_t decoded_bytes = 0;
                            esp_err_t jerr = jpeg_decoder_process(
                                s_jpeg_dec, &jpeg_cfg,
                                nav_frame.data, (uint32_t)nav_frame.len,
                                s_rgb565_buf, (uint32_t)s_rgb565_buf_size,
                                &decoded_bytes);
                            const int64_t t1 = esp_timer_get_time();

                            if (jerr == ESP_OK) {
                                jpeg_frames++;
                                jpeg_us_accum += (t1 - t0);
                                atomic_store(&s_nav_last_frame_ts_us, t1);
                                atomic_store(&s_nav_received_any, true);

                                ppa_srm_oper_config_t srm_nav;
                                build_ppa_srm_nav_viewport(&srm_nav,
                                                           s_rgb565_buf,
                                                           padded_w, padded_h,
                                                           info.width, info.height,
                                                           back_fb);
                                if (ppa_do_scale_rotate_mirror(s_ppa_srm, &srm_nav) == ESP_OK) {
                                    rendered_any = true;
                                } else {
                                    ppa_err_cnt++;
                                }
                            } else {
                                jpeg_err_cnt++;
                                if (t1 - last_nav_err_log_us >= 2000000LL) {
                                    last_nav_err_log_us = t1;
                                    ESP_LOGW(TAG, "Nav HW JPEG decode failed: %s (%ux%u, len=%u)",
                                             esp_err_to_name(jerr),
                                             (unsigned)info.width, (unsigned)info.height,
                                             (unsigned)nav_frame.len);
                                }
                            }
                        } else {
                            jpeg_err_cnt++;
                        }
                        xSemaphoreGive(s_uvc_stream_mutex);
                    } else {
                        jpeg_err_cnt++;
                        int64_t now_us = esp_timer_get_time();
                        if (now_us - last_nav_err_log_us >= 2000000LL) {
                            last_nav_err_log_us = now_us;
                            ESP_LOGW(TAG, "Nav JPEG header rejected: ierr=%s %ux%u len=%u head=%02X %02X %02X %02X",
                                     esp_err_to_name(ierr),
                                     (unsigned)info.width, (unsigned)info.height,
                                     (unsigned)nav_frame.len,
                                     nav_frame.len > 0 ? nav_frame.data[0] : 0,
                                     nav_frame.len > 1 ? nav_frame.data[1] : 0,
                                     nav_frame.len > 2 ? nav_frame.data[2] : 0,
                                     nav_frame.len > 3 ? nav_frame.data[3] : 0);
                        }
                    }
                    nav_stream_release_latest(&nav_frame);
                } else {
                    /*
                     * Check initial-connect grace period vs post-frame signal-loss watchdog.
                     * While TCP is alive after receiving at least one frame, static screens
                     * (e.g. ScreenStream pausing frame pushes when UI is idle) do NOT time out;
                     * TCP keepalive detects silent Wi-Fi drops, after which the 3s countdown runs.
                     */
                    int64_t now_us = esp_timer_get_time();
                    bool got_any = atomic_load(&s_nav_received_any);
                    if (got_any && nav_stream_is_tcp_connected()) {
                        atomic_store(&s_nav_last_frame_ts_us, now_us);
                    } else {
                        int64_t ref_us = got_any ? atomic_load(&s_nav_last_frame_ts_us)
                                                 : atomic_load(&s_nav_enter_ts_us);
                        int64_t limit_us = got_any
                                               ? ((int64_t)CONFIG_NAV_SIGNAL_LOSS_TIMEOUT_MS * 1000LL)
                                               : ((int64_t)CONFIG_NAV_INITIAL_CONNECT_GRACE_MS * 1000LL);
                        if (ref_us > 0 && (now_us - ref_us) >= limit_us) {
                            ESP_LOGW(TAG, "Navigation signal timeout (%s, %lld ms); returning to camera",
                                     got_any ? "stream lost" : "initial connect",
                                     (long long)((now_us - ref_us) / 1000LL));
                            draw_nav_signal_lost_banner(s_cfg.display);
                            vTaskDelay(pdMS_TO_TICKS(800));
                            video_pipeline_set_nav_mode(false);
                        }
                    }
                }
            }
#endif /* CONFIG_NAV_MIRROR_ENABLE */

            if (rendered_any) {
                const int64_t tp1 = esp_timer_get_time();
                bsp_display_present(s_cfg.display, false);
                disp_frames++;
                ppa_us_accum += (tp1 - tp0);
            }
        }

        /* Step 3: 1-second runtime telemetry */
        const int64_t now_us = esp_timer_get_time();
        if (now_us - stats_ts_us >= 1000000LL) {
            float dt_s = (float)(now_us - stats_ts_us) / 1000000.0f;
            stats_ts_us = now_us;

            uint32_t usb_rx = (uint32_t)atomic_exchange(&s_rx_frames, 0);
            uint32_t usb_drop = (uint32_t)atomic_exchange(&s_dropped_frames, 0);
            uint32_t csi_rx = csi_camera_take_rx_count();
            uint32_t ovf = (uint32_t)atomic_exchange(&s_overflow_cnt, 0);
            uint32_t udf = (uint32_t)atomic_exchange(&s_underflow_cnt, 0);

            float disp_fps = (float)disp_frames / dt_s;
            float usb_fps = (float)usb_rx / dt_s;
            float csi_fps = (float)csi_rx / dt_s;
            float avg_jpeg_ms = (jpeg_frames > 0) ? ((float)jpeg_us_accum / (float)jpeg_frames / 1000.0f) : 0.0f;
            float avg_ppa_ms = (disp_frames > 0) ? ((float)ppa_us_accum / (float)disp_frames / 1000.0f) : 0.0f;

#if CONFIG_NAV_MIRROR_ENABLE
            if (mode == VIDEO_VIEW_NAV_MAP) {
                nav_stream_stats_t ns = {0};
                nav_stream_take_stats(&ns);
                float nav_rx_fps = (float)ns.rx_frames / dt_s;
                float nav_kbps = ((float)ns.rx_bytes * 8.0f) / (dt_s * 1000.0f);
                ESP_LOGI(TAG, "[NAV_MAP] disp=%.1f fps | rx=%.1f (drop=%u) %.0f kbps tcp=%d | jpeg=%.1fms ppa=%.1fms | jerr=%u perr=%u",
                         disp_fps, nav_rx_fps, (unsigned)ns.dropped_frames, nav_kbps,
                         (int)ns.tcp_connected, avg_jpeg_ms, avg_ppa_ms,
                         (unsigned)jpeg_err_cnt, (unsigned)ppa_err_cnt);
            } else
#endif
            {
                ESP_LOGI(TAG, "[%s] disp=%.1f fps | usb=%.1f (drop=%u) csi=%.1f | jpeg=%.1fms ppa=%.1fms | jerr=%u perr=%u ovf=%u udf=%u",
                         video_pipeline_view_mode_name(mode),
                         disp_fps, usb_fps, (unsigned)usb_drop, csi_fps,
                         avg_jpeg_ms, avg_ppa_ms,
                         (unsigned)jpeg_err_cnt, (unsigned)ppa_err_cnt,
                         (unsigned)ovf, (unsigned)udf);
            }

            disp_frames = 0;
            jpeg_frames = 0;
            jpeg_err_cnt = 0;
            ppa_err_cnt = 0;
            jpeg_us_accum = 0;
            ppa_us_accum = 0;
        }
    }
}

esp_err_t video_pipeline_start(const video_pipeline_config_t *cfg)
{
    ESP_RETURN_ON_FALSE(cfg != NULL, ESP_ERR_INVALID_ARG, TAG, "cfg is NULL");
    s_cfg = *cfg;
    atomic_store(&s_live_mirror_x, cfg->mirror_x);
    atomic_store(&s_live_roi_x_initialized, false);

    video_view_mode_t init_mode = cfg->initial_view_mode;
    if (init_mode >= VIDEO_VIEW_CAMERA_MODE_COUNT) {
        init_mode = VIDEO_VIEW_SIDE_BY_SIDE;
    }
    atomic_store(&s_view_mode, (int)init_mode);
    atomic_store(&s_last_camera_mode, (int)init_mode);
    atomic_store(&s_view_mode_dirty, true);

    s_connect_queue = xQueueCreate(1, sizeof(uvc_connect_msg_t));
    s_disconnect_sem = xSemaphoreCreateBinary();
    s_frame_ready_sem = xSemaphoreCreateBinary();
    s_uvc_stream_mutex = xSemaphoreCreateMutex();
    s_nav_mode_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_connect_queue && s_disconnect_sem && s_frame_ready_sem &&
                        s_uvc_stream_mutex && s_nav_mode_mutex,
                        ESP_ERR_NO_MEM, TAG, "sync alloc failed");

    /* 1. Initialize HW JPEG decoder engine */
    const jpeg_decode_engine_cfg_t jpeg_eng_cfg = {
        .intr_priority = 0,
        .timeout_ms = 100,
    };
    ESP_RETURN_ON_ERROR(jpeg_new_decoder_engine(&jpeg_eng_cfg, &s_jpeg_dec),
                        TAG, "jpeg_new_decoder_engine failed");

    /* Allocate DMA/cache-line aligned MJPEG input buffers shared zero-copy with UVC */
    const jpeg_decode_memory_alloc_cfg_t in_mem_cfg = {
        .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER,
    };
    for (int i = 0; i < UVC_NUM_FRAME_BUFFERS; i++) {
        size_t alloc_sz = 0;
        s_uvc_user_fbs[i] = (uint8_t *)jpeg_alloc_decoder_mem(UVC_MJPEG_BUF_SIZE, &in_mem_cfg, &alloc_sz);
        ESP_RETURN_ON_FALSE(s_uvc_user_fbs[i] != NULL, ESP_ERR_NO_MEM, TAG,
                            "alloc UVC/JPEG input buffer %d failed", i);
        s_uvc_user_fb_size = alloc_sz;
    }
    ESP_LOGI(TAG, "Allocated %d DMA-aligned MJPEG buffers (%u bytes each)",
             UVC_NUM_FRAME_BUFFERS, (unsigned)s_uvc_user_fb_size);

    /* 2. Register HW PPA SRM client (maximum 128B burst for lowest latency) */
    const ppa_client_config_t ppa_cfg = {
        .oper_type = PPA_OPERATION_SRM,
        .max_pending_trans_num = 1,
        .data_burst_length = PPA_DATA_BURST_LENGTH_128,
    };
    ESP_RETURN_ON_ERROR(ppa_register_client(&ppa_cfg, &s_ppa_srm),
                        TAG, "ppa_register_client(SRM) failed");

    /* 3. Auto-detect and start onboard MIPI-CSI front camera (non-fatal if absent) */
    if (csi_camera_start(on_csi_frame_ready, NULL) != ESP_OK) {
        ESP_LOGW(TAG, "Front MIPI-CSI camera not active; USB UVC mode remains available");
    }

    /* 4. Install USB Host Library on native ESP32-P4 USB 2.0 High-Speed OTG */
    const usb_host_config_t host_cfg = {
        .skip_phy_setup = false,
        .root_port_unpowered = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
        .peripheral_map = 0,
    };
    ESP_RETURN_ON_ERROR(usb_host_install(&host_cfg), TAG, "usb_host_install failed");

    BaseType_t ok = xTaskCreatePinnedToCore(
        usb_host_lib_task, "usb_host_lib", 4096, NULL, 5, NULL, USB_HOST_TASK_CORE);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "create usb_host_lib task failed");

    /* 5. Install UVC Host class driver pinned to Core 0 */
    const uvc_host_driver_config_t uvc_cfg = {
        .driver_task_stack_size = 5 * 1024,
        .driver_task_priority = 6,
        .xCoreID = UVC_DRIVER_TASK_CORE,
        .create_background_task = true,
        .event_cb = uvc_driver_event_cb,
        .user_ctx = NULL,
    };
    ESP_RETURN_ON_ERROR(uvc_host_install(&uvc_cfg), TAG, "uvc_host_install failed");

    /* 6. Start Core 0 UVC hot-plug manager task */
    ok = xTaskCreatePinnedToCore(
        uvc_manager_task, "uvc_mgr", 4096, NULL, 4, NULL, UVC_MANAGER_TASK_CORE);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "create uvc_mgr task failed");

    /* 7. Start Core 1 dual-camera compositor task */
    ok = xTaskCreatePinnedToCore(
        video_compositor_task, "video_comp", 8192, NULL, 6, NULL, VIDEO_PROC_TASK_CORE);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "create video_comp task failed");

    ESP_LOGI(TAG, "Dual-camera HW pipeline initialized (USB/UVC+CSI=Core 0, JPEG+PPA+DSI=Core 1)");
    return ESP_OK;
}

void video_pipeline_set_nav_available(bool available)
{
    atomic_store(&s_nav_available, available);
}

void video_pipeline_notify_nav_frame(void)
{
    if (atomic_load(&s_view_mode) == VIDEO_VIEW_NAV_MAP && s_frame_ready_sem) {
        xSemaphoreGive(s_frame_ready_sem);
    }
}

bool video_pipeline_is_nav_mode(void)
{
    return atomic_load(&s_view_mode) == VIDEO_VIEW_NAV_MAP;
}

video_view_mode_t video_pipeline_set_nav_mode(bool enable)
{
#if !CONFIG_NAV_MIRROR_ENABLE
    (void)enable;
    return (video_view_mode_t)atomic_load(&s_view_mode);
#else
    if (!s_nav_mode_mutex) {
        return (video_view_mode_t)atomic_load(&s_view_mode);
    }

    xSemaphoreTake(s_nav_mode_mutex, portMAX_DELAY);
    video_view_mode_t cur = (video_view_mode_t)atomic_load(&s_view_mode);

    if (enable) {
        if (cur == VIDEO_VIEW_NAV_MAP) {
            xSemaphoreGive(s_nav_mode_mutex);
            return cur;
        }
        if (!atomic_load(&s_nav_available)) {
            ESP_LOGW(TAG, "Navigation mode unavailable (Wi-Fi/stream init failed)");
            xSemaphoreGive(s_nav_mode_mutex);
            return cur;
        }

        /* 1. Save active camera mode and switch view mode so UVC/CSI skip decode & wake */
        if (cur < VIDEO_VIEW_CAMERA_MODE_COUNT) {
            atomic_store(&s_last_camera_mode, (int)cur);
        }
        atomic_store(&s_view_mode, (int)VIDEO_VIEW_NAV_MAP);
        atomic_store(&s_view_mode_dirty, true);

        /* 2. Pause SD recorder so single HW JPEG engine & SDMMC controller are completely idle */
        esp_err_t perr = sd_recorder_set_paused(true, 500);
        if (perr != ESP_OK) {
            ESP_LOGW(TAG, "Aborting Nav switch: sd_recorder_set_paused failed (%s)",
                     esp_err_to_name(perr));
            video_view_mode_t restore = (video_view_mode_t)atomic_load(&s_last_camera_mode);
            atomic_store(&s_view_mode, (int)restore);
            atomic_store(&s_view_mode_dirty, true);
            if (s_frame_ready_sem) {
                xSemaphoreGive(s_frame_ready_sem);
            }
            xSemaphoreGive(s_nav_mode_mutex);
            return restore;
        }

        /* 3. Reset signal-loss timers and activate TCP MJPEG stream */
        int64_t now_us = esp_timer_get_time();
        atomic_store(&s_nav_enter_ts_us, now_us);
        atomic_store(&s_nav_last_frame_ts_us, now_us);
        atomic_store(&s_nav_received_any, false);
        nav_stream_set_active(true);

        if (s_frame_ready_sem) {
            xSemaphoreGive(s_frame_ready_sem);
        }
        ESP_LOGI(TAG, "View mode changed: %s -> NAV_MAP", video_pipeline_view_mode_name(cur));
        xSemaphoreGive(s_nav_mode_mutex);
        return VIDEO_VIEW_NAV_MAP;
    } else {
        if (cur != VIDEO_VIEW_NAV_MAP) {
            xSemaphoreGive(s_nav_mode_mutex);
            return cur;
        }

        /* 1. Cancel any active remote touch gesture and stop TCP MJPEG reception */
        nav_touch_tx_send_cancel();
        nav_stream_set_active(false);

        /* 2. Restore saved camera view immediately (UVC & CSI never tore down -> <33ms return) */
        video_view_mode_t restore = (video_view_mode_t)atomic_load(&s_last_camera_mode);
        if (restore >= VIDEO_VIEW_CAMERA_MODE_COUNT) {
            restore = VIDEO_VIEW_SIDE_BY_SIDE;
        }
        atomic_store(&s_view_mode, (int)restore);
        atomic_store(&s_view_mode_dirty, true);
        if (s_frame_ready_sem) {
            xSemaphoreGive(s_frame_ready_sem);
        }

        /* 3. Resume dual-camera SD loop recording */
        sd_recorder_set_paused(false, 0);

        ESP_LOGI(TAG, "View mode changed: NAV_MAP -> %s", video_pipeline_view_mode_name(restore));
        xSemaphoreGive(s_nav_mode_mutex);
        return restore;
    }
#endif /* CONFIG_NAV_MIRROR_ENABLE */
}

video_view_mode_t video_pipeline_toggle_nav_mode(void)
{
    return video_pipeline_set_nav_mode(!video_pipeline_is_nav_mode());
}

void video_pipeline_set_view_mode(video_view_mode_t mode)
{
    if (mode >= VIDEO_VIEW_MODE_COUNT) {
        return;
    }
    if (mode == VIDEO_VIEW_NAV_MAP) {
        (void)video_pipeline_set_nav_mode(true);
        return;
    }
    if (video_pipeline_is_nav_mode()) {
        atomic_store(&s_last_camera_mode, (int)mode);
        (void)video_pipeline_set_nav_mode(false);
        return;
    }
    int prev = atomic_exchange(&s_view_mode, (int)mode);
    atomic_store(&s_last_camera_mode, (int)mode);
    if (prev != (int)mode) {
        atomic_store(&s_view_mode_dirty, true);
        if (s_frame_ready_sem) {
            xSemaphoreGive(s_frame_ready_sem);
        }
        ESP_LOGI(TAG, "View mode changed: %s -> %s",
                 video_pipeline_view_mode_name((video_view_mode_t)prev),
                 video_pipeline_view_mode_name(mode));
    }
}

video_view_mode_t video_pipeline_cycle_view_mode(int delta)
{
    int cur = atomic_load(&s_view_mode);
    if (cur == VIDEO_VIEW_NAV_MAP) {
        return VIDEO_VIEW_NAV_MAP;
    }
    int next = (cur + delta) % (int)VIDEO_VIEW_CAMERA_MODE_COUNT;
    if (next < 0) {
        next += (int)VIDEO_VIEW_CAMERA_MODE_COUNT;
    }
    video_pipeline_set_view_mode((video_view_mode_t)next);
    return (video_view_mode_t)next;
}

video_view_mode_t video_pipeline_get_view_mode(void)
{
    return (video_view_mode_t)atomic_load(&s_view_mode);
}

void video_pipeline_set_roi_offset_x(uint32_t offset_x)
{
    uint32_t max_ox = (uint32_t)atomic_load(&s_live_max_roi_offset_x);
    if (offset_x > max_ox) {
        offset_x = max_ox;
    }
    atomic_store(&s_live_roi_offset_x, offset_x);
    atomic_store(&s_live_roi_x_initialized, true);
}

uint32_t video_pipeline_get_roi_offset_x(void)
{
    return (uint32_t)atomic_load(&s_live_roi_offset_x);
}

uint32_t video_pipeline_get_max_roi_offset_x(void)
{
    return (uint32_t)atomic_load(&s_live_max_roi_offset_x);
}

void video_pipeline_set_mirror_x(bool mirror_x)
{
    atomic_store(&s_live_mirror_x, mirror_x);
}
