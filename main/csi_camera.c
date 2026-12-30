#include "csi_camera.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include "bsp_display.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_video_device.h"
#include "esp_video_init.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "linux/videodev2.h"
#include "sd_recorder.h"

static const char *TAG = "csi_camera";

#define CSI_CAM_TASK_CORE       0
#define CSI_CAM_TASK_PRIO       5
#define CSI_CAM_TASK_STACK      4096
#define CSI_BUF_COUNT           4
#define CSI_SCCB_FREQ_HZ        100000

static int s_fd = -1;
static void *s_buffers[CSI_BUF_COUNT] = {0};
static uint32_t s_width = 0;
static uint32_t s_height = 0;
static bool s_ready = false;

static SemaphoreHandle_t s_buf_mutex = NULL;
static int s_held_idx = -1;     /* Most recent complete frame kept pinned for PPA */
static int s_pending_idx = -1;  /* Newer frame waiting while PPA is reading s_held_idx */
static bool s_ppa_reading = false;

static csi_frame_ready_cb_t s_on_frame_cb = NULL;
static void *s_cb_ctx = NULL;
static atomic_uint_fast32_t s_rx_frames = 0;

static void requeue_v4l2_buf_locked(int idx)
{
    if (idx < 0 || idx >= CSI_BUF_COUNT || s_fd < 0) {
        return;
    }
    struct v4l2_buffer qbuf;
    memset(&qbuf, 0, sizeof(qbuf));
    qbuf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    qbuf.memory = V4L2_MEMORY_MMAP;
    qbuf.index = (uint32_t)idx;
    if (ioctl(s_fd, VIDIOC_QBUF, &qbuf) != 0) {
        ESP_LOGW(TAG, "VIDIOC_QBUF(idx=%d) failed: errno=%d", idx, errno);
    }
}

static void csi_capture_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "MIPI-CSI capture task started on Core %d (%ux%u RGB565)",
             xPortGetCoreID(), (unsigned)s_width, (unsigned)s_height);

    while (1) {
        struct v4l2_buffer dqbuf;
        memset(&dqbuf, 0, sizeof(dqbuf));
        dqbuf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        dqbuf.memory = V4L2_MEMORY_MMAP;

        if (ioctl(s_fd, VIDIOC_DQBUF, &dqbuf) != 0) {
            if (errno != EAGAIN) {
                ESP_LOGW(TAG, "VIDIOC_DQBUF error: errno=%d", errno);
            }
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }

        int new_idx = (int)dqbuf.index;
        if (new_idx < 0 || new_idx >= CSI_BUF_COUNT) {
            continue;
        }

        atomic_fetch_add(&s_rx_frames, 1);

        /* Feed MIPI-CSI RGB565 frame to HW JPEG encoder for SD loop recording (non-blocking if SD busy) */
        if (s_buffers[new_idx]) {
            sd_recorder_submit_csi_rgb565(s_buffers[new_idx], s_width, s_height);
        }

        int to_requeue = -1;
        xSemaphoreTake(s_buf_mutex, portMAX_DELAY);
        if (s_ppa_reading) {
            /* PPA is currently reading s_held_idx: stash newer frame in s_pending_idx (drop older pending) */
            to_requeue = s_pending_idx;
            s_pending_idx = new_idx;
        } else {
            /* Promote immediately to s_held_idx and return the previous held frame */
            to_requeue = s_held_idx;
            s_held_idx = new_idx;
        }
        if (to_requeue >= 0) {
            requeue_v4l2_buf_locked(to_requeue);
        }
        xSemaphoreGive(s_buf_mutex);

        if (s_on_frame_cb) {
            s_on_frame_cb(s_cb_ctx);
        }
    }
}

esp_err_t csi_camera_start(csi_frame_ready_cb_t on_frame_cb, void *cb_ctx)
{
    s_on_frame_cb = on_frame_cb;
    s_cb_ctx = cb_ctx;

    /* Reuse shared I2C0 master bus (GPIO 7 SDA / GPIO 8 SCL) initialized in bsp_display */
    esp_err_t err = bsp_i2c_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Shared I2C0 init failed (%s); front CSI camera disabled", esp_err_to_name(err));
        return err;
    }

    i2c_master_bus_handle_t i2c_bus = bsp_i2c_get_bus_handle();
    const esp_video_init_csi_config_t csi_cfg = {
        .sccb_config = {
            .init_sccb = false,
            .i2c_handle = i2c_bus,
            .freq = CSI_SCCB_FREQ_HZ,
        },
        .reset_pin = GPIO_NUM_NC,
        .pwdn_pin = GPIO_NUM_NC,
        .dont_init_ldo = true, /* MIPI D-PHY LDO ch3 (2500mV) already powered by bsp_display_init() */
    };
    const esp_video_init_config_t video_cfg = {
        .csi = &csi_cfg,
    };

    err = esp_video_init_with_flags(&video_cfg,
                                    ESP_VIDEO_INIT_FLAGS_MIPI_CSI | ESP_VIDEO_INIT_FLAGS_ISP);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "No MIPI-CSI front camera detected (%s); continuing in USB-only mode",
                 esp_err_to_name(err));
        return err;
    }

    s_fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDONLY);
    if (s_fd < 0) {
        ESP_LOGW(TAG, "Failed to open %s (errno=%d); front CSI camera disabled",
                 ESP_VIDEO_MIPI_CSI_DEVICE_NAME, errno);
        return ESP_FAIL;
    }

    struct v4l2_capability cap;
    memset(&cap, 0, sizeof(cap));
    if (ioctl(s_fd, VIDIOC_QUERYCAP, &cap) == 0) {
        ESP_LOGI(TAG, "MIPI-CSI detected: driver='%s', card='%s', bus='%s'",
                 (const char *)cap.driver, (const char *)cap.card, (const char *)cap.bus_info);
    }

    /* Query sensor default format first to obtain its native resolution */
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(s_fd, VIDIOC_G_FMT, &fmt) != 0) {
        ESP_LOGE(TAG, "VIDIOC_G_FMT failed (errno=%d)", errno);
        close(s_fd);
        s_fd = -1;
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "MIPI-CSI default format: %ux%u fourcc=0x%08X",
             (unsigned)fmt.fmt.pix.width, (unsigned)fmt.fmt.pix.height,
             (unsigned)fmt.fmt.pix.pixelformat);

    /* Request ISP-converted RGB565 output directly in PSRAM for zero-CPU PPA compositing */
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_RGB565;
    if (ioctl(s_fd, VIDIOC_S_FMT, &fmt) != 0) {
        ESP_LOGE(TAG, "VIDIOC_S_FMT(RGB565) failed (errno=%d)", errno);
        close(s_fd);
        s_fd = -1;
        return ESP_FAIL;
    }

    s_width = fmt.fmt.pix.width;
    s_height = fmt.fmt.pix.height;
    ESP_LOGI(TAG, "MIPI-CSI configured: %ux%u RGB565 (sizeimage=%u bytes)",
             (unsigned)s_width, (unsigned)s_height, (unsigned)fmt.fmt.pix.sizeimage);

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = CSI_BUF_COUNT;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(s_fd, VIDIOC_REQBUFS, &req) != 0 || req.count < 2) {
        ESP_LOGE(TAG, "VIDIOC_REQBUFS(%d) failed (errno=%d, got=%u)",
                 CSI_BUF_COUNT, errno, (unsigned)req.count);
        close(s_fd);
        s_fd = -1;
        return ESP_FAIL;
    }

    for (uint32_t i = 0; i < req.count && i < CSI_BUF_COUNT; i++) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;

        if (ioctl(s_fd, VIDIOC_QUERYBUF, &buf) != 0) {
            ESP_LOGE(TAG, "VIDIOC_QUERYBUF(%u) failed", (unsigned)i);
            close(s_fd);
            s_fd = -1;
            return ESP_FAIL;
        }

        s_buffers[i] = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, s_fd, buf.m.offset);
        if (!s_buffers[i] || s_buffers[i] == MAP_FAILED) {
            ESP_LOGE(TAG, "mmap(%u, %u bytes) failed", (unsigned)i, (unsigned)buf.length);
            close(s_fd);
            s_fd = -1;
            return ESP_FAIL;
        }

        if (ioctl(s_fd, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGE(TAG, "Initial VIDIOC_QBUF(%u) failed", (unsigned)i);
            close(s_fd);
            s_fd = -1;
            return ESP_FAIL;
        }
    }

    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(s_fd, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "VIDIOC_STREAMON failed (errno=%d)", errno);
        close(s_fd);
        s_fd = -1;
        return ESP_FAIL;
    }

    s_buf_mutex = xSemaphoreCreateMutex();
    if (!s_buf_mutex) {
        close(s_fd);
        s_fd = -1;
        return ESP_ERR_NO_MEM;
    }

    s_held_idx = -1;
    s_pending_idx = -1;
    s_ppa_reading = false;
    s_ready = true;

    BaseType_t ok = xTaskCreatePinnedToCore(
        csi_capture_task, "csi_cam", CSI_CAM_TASK_STACK,
        NULL, CSI_CAM_TASK_PRIO, NULL, CSI_CAM_TASK_CORE);
    if (ok != pdPASS) {
        s_ready = false;
        close(s_fd);
        s_fd = -1;
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "MIPI-CSI front camera READY (%ux%u RGB565, %u buffers)",
             (unsigned)s_width, (unsigned)s_height, (unsigned)req.count);
    return ESP_OK;
}

bool csi_camera_is_ready(void)
{
    return s_ready;
}

bool csi_camera_acquire_latest(csi_frame_t *out_frame)
{
    if (!s_ready || !out_frame || !s_buf_mutex) {
        return false;
    }

    bool ok = false;
    xSemaphoreTake(s_buf_mutex, portMAX_DELAY);
    if (s_held_idx >= 0 && s_buffers[s_held_idx] != NULL) {
        s_ppa_reading = true;
        out_frame->data = s_buffers[s_held_idx];
        out_frame->width = s_width;
        out_frame->height = s_height;
        out_frame->buf_index = s_held_idx;
        ok = true;
    }
    xSemaphoreGive(s_buf_mutex);
    return ok;
}

void csi_camera_release_frame(const csi_frame_t *frame)
{
    if (!s_ready || !frame || !s_buf_mutex) {
        return;
    }

    xSemaphoreTake(s_buf_mutex, portMAX_DELAY);
    s_ppa_reading = false;
    if (s_pending_idx >= 0) {
        int old_idx = s_held_idx;
        s_held_idx = s_pending_idx;
        s_pending_idx = -1;
        if (old_idx >= 0) {
            requeue_v4l2_buf_locked(old_idx);
        }
    }
    xSemaphoreGive(s_buf_mutex);
}

uint32_t csi_camera_take_rx_count(void)
{
    return (uint32_t)atomic_exchange(&s_rx_frames, 0);
}
