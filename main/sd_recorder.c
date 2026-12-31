#include "sd_recorder.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "driver/gpio.h"
#include "driver/jpeg_encode.h"
#include "driver/sdmmc_host.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "sdmmc_cmd.h"

static const char *TAG = "sd_recorder";

/* ============================================================================
 * Guition JC1060P470C_I_W_Y (ESP32-P4) SDMMC 4-bit Pinout & Power Control
 * ============================================================================ */
#define SD_REC_MOUNT_POINT          "/sdcard"
#define SD_REC_DIR                  "/sdcard/REC"
#define SD_REC_PIN_CLK              GPIO_NUM_43
#define SD_REC_PIN_CMD              GPIO_NUM_44
#define SD_REC_PIN_D0               GPIO_NUM_39
#define SD_REC_PIN_D1               GPIO_NUM_40
#define SD_REC_PIN_D2               GPIO_NUM_41
#define SD_REC_PIN_D3               GPIO_NUM_42
#define SD_REC_LDO_CHAN_ID          4

/* Recording parameters */
#define SD_REC_SEGMENT_SEC          60          /* 1-minute segments per camera */
#define SD_REC_SYNC_INTERVAL_US     10000000LL  /* Patch AVI header & fsync every 10s (reduces FAT churn) */
#define SD_REC_MIN_FREE_MB          256U        /* Loop-delete oldest files below this free threshold */
#define SD_REC_MOUNT_RETRY_MS       5000        /* Retry SD mount if no card inserted at boot */

/* PSRAM zero-copy frame slot pool (40 slots * 192 KB = 7.5 MB in 32 MB PSRAM) */
#define SD_REC_POOL_SLOTS           40
#define SD_REC_MAX_FRAME_BYTES      (192U * 1024U)

/* HW JPEG encoder settings for MIPI-CSI RGB565 -> MJPEG */
#define SD_REC_CSI_JPEG_QUALITY     65
#define SD_REC_CSI_PIXEL_REVERSE    false
#define SD_REC_CSI_FRAME_DIV        1           /* 1 = full FPS, 2 = half FPS */

#define SD_REC_TASK_CORE            0
#define SD_REC_TASK_PRIO            3           /* Below USB/CSI/Compositor so live view never stalls */
#define SD_REC_TASK_STACK           8192

typedef enum {
    REC_CAM_USB = 0,
    REC_CAM_CSI = 1,
    REC_CAM_COUNT = 2,
} rec_cam_id_t;

typedef struct {
    uint8_t *buf;           /* Cache-line / DMA2D-aligned PSRAM buffer (jpeg_alloc_encoder_mem) */
    size_t capacity;
    size_t len;
    uint32_t width;
    uint32_t height;
    int64_t ts_us;
    rec_cam_id_t cam;
} rec_slot_t;

/* ============================================================================
 * Minimal Power-Loss-Resilient MJPEG AVI 1.0 Writer (224-byte fixed header)
 * ============================================================================ */
#define AVI_HEADER_SIZE             224U
#define AVI_MOVI_LIST_OFFSET        212U

typedef struct {
    FILE *fp;
    char path[64];
    uint32_t seq;
    uint32_t width;
    uint32_t height;
    uint32_t frame_count;
    uint32_t movi_data_bytes;   /* Bytes written after "movi" FourCC */
    uint32_t max_frame_bytes;
    int64_t open_ts_us;
    int64_t last_sync_ts_us;
} avi_writer_t;

static inline void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static inline void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void build_avi_header(uint8_t hdr[AVI_HEADER_SIZE], const avi_writer_t *w, int64_t now_us)
{
    memset(hdr, 0, AVI_HEADER_SIZE);

    uint32_t fps = 30U;
    uint32_t usec_per_frame = 33333U;
    if (w->frame_count >= 5U && now_us > w->open_ts_us) {
        int64_t elapsed_us = now_us - w->open_ts_us;
        int64_t avg_us = elapsed_us / (int64_t)w->frame_count;
        if (avg_us >= 10000 && avg_us <= 200000) { /* 5..100 fps sanity clamp */
            usec_per_frame = (uint32_t)avg_us;
            fps = (uint32_t)((1000000LL + (avg_us / 2)) / avg_us);
            if (fps < 1U) fps = 1U;
        }
    }

    uint32_t riff_size = (AVI_HEADER_SIZE - 8U) + w->movi_data_bytes;
    uint32_t movi_list_size = 4U + w->movi_data_bytes; /* "movi" + chunks */
    uint32_t max_bps = (w->max_frame_bytes > 0U) ? (w->max_frame_bytes * fps) : (128U * 1024U * fps);

    /* RIFF header (0..11) */
    memcpy(hdr + 0, "RIFF", 4);
    put_le32(hdr + 4, riff_size);
    memcpy(hdr + 8, "AVI ", 4);

    /* LIST 'hdrl' (12..211, size = 192 bytes after size field -> 196 including 'hdrl') */
    memcpy(hdr + 12, "LIST", 4);
    put_le32(hdr + 16, 192U);
    memcpy(hdr + 20, "hdrl", 4);

    /* 'avih' MainAVIHeader (24..87, 8 + 56 bytes) */
    memcpy(hdr + 24, "avih", 4);
    put_le32(hdr + 28, 56U);
    put_le32(hdr + 32, usec_per_frame);         /* dwMicroSecPerFrame */
    put_le32(hdr + 36, max_bps);                /* dwMaxBytesPerSec */
    put_le32(hdr + 40, 0U);                     /* dwPaddingGranularity */
    put_le32(hdr + 44, 0U);                     /* dwFlags (no idx1 required) */
    put_le32(hdr + 48, w->frame_count);         /* dwTotalFrames */
    put_le32(hdr + 52, 0U);                     /* dwInitialFrames */
    put_le32(hdr + 56, 1U);                     /* dwStreams */
    put_le32(hdr + 60, w->max_frame_bytes);     /* dwSuggestedBufferSize */
    put_le32(hdr + 64, w->width);               /* dwWidth */
    put_le32(hdr + 68, w->height);              /* dwHeight */

    /* LIST 'strl' (88..211, 8 + 116 bytes) */
    memcpy(hdr + 88, "LIST", 4);
    put_le32(hdr + 92, 116U);
    memcpy(hdr + 96, "strl", 4);

    /* 'strh' AVIStreamHeader (100..163, 8 + 56 bytes) */
    memcpy(hdr + 100, "strh", 4);
    put_le32(hdr + 104, 56U);
    memcpy(hdr + 108, "vids", 4);               /* fccType */
    memcpy(hdr + 112, "MJPG", 4);               /* fccHandler */
    put_le32(hdr + 116, 0U);                    /* dwFlags */
    put_le16(hdr + 120, 0U);                    /* wPriority */
    put_le16(hdr + 122, 0U);                    /* wLanguage */
    put_le32(hdr + 124, 0U);                    /* dwInitialFrames */
    put_le32(hdr + 128, usec_per_frame);        /* dwScale */
    put_le32(hdr + 132, 1000000U);              /* dwRate */
    put_le32(hdr + 136, 0U);                    /* dwStart */
    put_le32(hdr + 140, w->frame_count);        /* dwLength */
    put_le32(hdr + 144, w->max_frame_bytes);    /* dwSuggestedBufferSize */
    put_le32(hdr + 148, 0xFFFFFFFFU);           /* dwQuality */
    put_le32(hdr + 152, 0U);                    /* dwSampleSize */
    put_le16(hdr + 156, 0U);                    /* rcFrame.left */
    put_le16(hdr + 158, 0U);                    /* rcFrame.top */
    put_le16(hdr + 160, (uint16_t)w->width);    /* rcFrame.right */
    put_le16(hdr + 162, (uint16_t)w->height);   /* rcFrame.bottom */

    /* 'strf' BITMAPINFOHEADER (164..211, 8 + 40 bytes) */
    memcpy(hdr + 164, "strf", 4);
    put_le32(hdr + 168, 40U);
    put_le32(hdr + 172, 40U);                   /* biSize */
    put_le32(hdr + 176, w->width);              /* biWidth */
    put_le32(hdr + 180, w->height);             /* biHeight */
    put_le16(hdr + 184, 1U);                    /* biPlanes */
    put_le16(hdr + 186, 24U);                   /* biBitCount */
    memcpy(hdr + 188, "MJPG", 4);               /* biCompression */
    put_le32(hdr + 192, w->width * w->height * 3U); /* biSizeImage */

    /* LIST 'movi' (212..223) */
    memcpy(hdr + AVI_MOVI_LIST_OFFSET, "LIST", 4);
    put_le32(hdr + AVI_MOVI_LIST_OFFSET + 4U, movi_list_size);
    memcpy(hdr + AVI_MOVI_LIST_OFFSET + 8U, "movi", 4);
}

static bool avi_sync_header(avi_writer_t *w, int64_t now_us)
{
    if (!w->fp) {
        return false;
    }
    uint8_t hdr[AVI_HEADER_SIZE];
    build_avi_header(hdr, w, now_us);

    if (fseek(w->fp, 0, SEEK_SET) != 0) {
        return false;
    }
    if (fwrite(hdr, 1, AVI_HEADER_SIZE, w->fp) != AVI_HEADER_SIZE) {
        return false;
    }
    if (fseek(w->fp, 0, SEEK_END) != 0) {
        return false;
    }
    fflush(w->fp);
    fsync(fileno(w->fp));
    w->last_sync_ts_us = now_us;
    return true;
}

static void avi_close(avi_writer_t *w, int64_t now_us)
{
    if (!w->fp) {
        return;
    }
    avi_sync_header(w, now_us);
    fclose(w->fp);
    ESP_LOGI(TAG, "Closed segment %s (%u frames, %u KB)",
             w->path, (unsigned)w->frame_count,
             (unsigned)((w->movi_data_bytes + AVI_HEADER_SIZE) / 1024U));
    memset(w, 0, sizeof(*w));
}

static bool avi_open(avi_writer_t *w, rec_cam_id_t cam, uint32_t seq,
                     uint32_t width, uint32_t height, int64_t now_us)
{
    memset(w, 0, sizeof(*w));
    const char prefix = (cam == REC_CAM_USB) ? 'U' : 'F';
    snprintf(w->path, sizeof(w->path), "%s/%c%06u.AVI", SD_REC_DIR, prefix, (unsigned)seq);

    w->fp = fopen(w->path, "wb");
    if (!w->fp) {
        ESP_LOGE(TAG, "Failed to open %s (errno=%d)", w->path, errno);
        return false;
    }

    w->seq = seq;
    w->width = width;
    w->height = height;
    w->open_ts_us = now_us;
    w->last_sync_ts_us = now_us;

    uint8_t hdr[AVI_HEADER_SIZE];
    build_avi_header(hdr, w, now_us);
    if (fwrite(hdr, 1, AVI_HEADER_SIZE, w->fp) != AVI_HEADER_SIZE) {
        ESP_LOGE(TAG, "Failed to write initial AVI header to %s", w->path);
        fclose(w->fp);
        w->fp = NULL;
        return false;
    }

    ESP_LOGI(TAG, "Opened segment %s (%ux%u MJPEG)",
             w->path, (unsigned)width, (unsigned)height);
    return true;
}

static bool avi_write_frame(avi_writer_t *w, const uint8_t *jpeg, size_t len, int64_t now_us)
{
    if (!w->fp || !jpeg || len == 0) {
        return false;
    }

    uint8_t chunk_hdr[8];
    memcpy(chunk_hdr, "00dc", 4);
    put_le32(chunk_hdr + 4, (uint32_t)len);

    if (fwrite(chunk_hdr, 1, 8, w->fp) != 8) {
        return false;
    }
    if (fwrite(jpeg, 1, len, w->fp) != len) {
        return false;
    }

    uint32_t pad = (uint32_t)(len & 1U);
    if (pad) {
        uint8_t zero = 0;
        if (fwrite(&zero, 1, 1, w->fp) != 1) {
            return false;
        }
    }

    w->frame_count++;
    w->movi_data_bytes += 8U + (uint32_t)len + pad;
    if ((uint32_t)len > w->max_frame_bytes) {
        w->max_frame_bytes = (uint32_t)len;
    }

    if ((now_us - w->last_sync_ts_us) >= SD_REC_SYNC_INTERVAL_US) {
        if (!avi_sync_header(w, now_us)) {
            return false;
        }
    }
    return true;
}

/* ============================================================================
 * Recorder Global State
 * ============================================================================ */
static rec_slot_t s_slots[SD_REC_POOL_SLOTS];
static QueueHandle_t s_free_queue = NULL;
static QueueHandle_t s_write_queue = NULL;
static jpeg_encoder_handle_t s_jpeg_enc = NULL;
static SemaphoreHandle_t s_submit_mutex = NULL;
static SemaphoreHandle_t s_pause_ack_sem = NULL;
static SemaphoreHandle_t s_resume_sem = NULL;

static sdmmc_card_t *s_sd_card = NULL;
static sd_pwr_ctrl_handle_t s_pwr_ctrl = NULL;
static avi_writer_t s_writers[REC_CAM_COUNT];

static atomic_bool s_sd_mounted = false;
static atomic_bool s_recording = false;
static atomic_bool s_paused = false;
static atomic_bool s_allow_remount = true;
static atomic_uint_fast32_t s_written_frames[REC_CAM_COUNT] = {0, 0};
static atomic_uint_fast32_t s_dropped_frames[REC_CAM_COUNT] = {0, 0};
static atomic_uint_fast32_t s_segment_seq = 0;
static atomic_uint_fast32_t s_free_mb = 0;
static atomic_uint_fast32_t s_total_mb = 0;
#if SD_REC_CSI_FRAME_DIV > 1
static atomic_uint_fast32_t s_csi_frame_div_cnt = 0;
#endif

/* ============================================================================
 * SD Card Mount / Space Management / Loop Deletion
 * ============================================================================ */
static bool query_sd_space_mb(uint32_t *out_free_mb, uint32_t *out_total_mb)
{
    FATFS *fs = NULL;
    DWORD fre_clust = 0;
    FRESULT res = f_getfree("0:", &fre_clust, &fs);
    if (res != FR_OK || !fs) {
        return false;
    }

    uint64_t sector_sz = 512ULL;
#if FF_MAX_SS != FF_MIN_SS
    sector_sz = (uint64_t)fs->ssize;
#endif
    uint64_t total_bytes = (uint64_t)(fs->n_fatent - 2U) * (uint64_t)fs->csize * sector_sz;
    uint64_t free_bytes = (uint64_t)fre_clust * (uint64_t)fs->csize * sector_sz;

    uint32_t total_mb = (uint32_t)(total_bytes / (1024ULL * 1024ULL));
    uint32_t free_mb = (uint32_t)(free_bytes / (1024ULL * 1024ULL));

    atomic_store(&s_total_mb, total_mb);
    atomic_store(&s_free_mb, free_mb);
    if (out_free_mb) *out_free_mb = free_mb;
    if (out_total_mb) *out_total_mb = total_mb;
    return true;
}

static bool parse_rec_filename_seq(const char *name, uint32_t *out_seq)
{
    if (!name) {
        return false;
    }
    char c0 = (char)toupper((unsigned char)name[0]);
    if (c0 != 'U' && c0 != 'F') {
        return false;
    }
    const char *dot = strrchr(name, '.');
    if (!dot || strcasecmp(dot, ".AVI") != 0) {
        return false;
    }
    char *endp = NULL;
    unsigned long val = strtoul(name + 1, &endp, 10);
    if (endp != dot || val == 0) {
        return false;
    }
    *out_seq = (uint32_t)val;
    return true;
}

static uint32_t scan_next_sequence_number(void)
{
    DIR *dir = opendir(SD_REC_DIR);
    if (!dir) {
        return 1U;
    }
    uint32_t max_seq = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        uint32_t seq = 0;
        if (parse_rec_filename_seq(ent->d_name, &seq) && seq > max_seq) {
            max_seq = seq;
        }
    }
    closedir(dir);
    return max_seq + 1U;
}

static void ensure_loop_free_space(void)
{
    uint32_t free_mb = 0;
    if (!query_sd_space_mb(&free_mb, NULL)) {
        return;
    }
    if (free_mb >= SD_REC_MIN_FREE_MB) {
        return;
    }

    for (int attempt = 0; attempt < 16 && free_mb < SD_REC_MIN_FREE_MB; attempt++) {
        DIR *dir = opendir(SD_REC_DIR);
        if (!dir) {
            break;
        }

        uint32_t oldest_seq = UINT32_MAX;
        char oldest_path[288] = {0};

        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            uint32_t seq = 0;
            if (!parse_rec_filename_seq(ent->d_name, &seq)) {
                continue;
            }
            char candidate[288];
            int n = snprintf(candidate, sizeof(candidate), "%s/%s", SD_REC_DIR, ent->d_name);
            if (n <= 0 || (size_t)n >= sizeof(candidate)) {
                continue;
            }

            /* Never delete a currently open recording file */
            if ((s_writers[REC_CAM_USB].fp && strcmp(candidate, s_writers[REC_CAM_USB].path) == 0) ||
                (s_writers[REC_CAM_CSI].fp && strcmp(candidate, s_writers[REC_CAM_CSI].path) == 0)) {
                continue;
            }

            if (seq < oldest_seq) {
                oldest_seq = seq;
                memcpy(oldest_path, candidate, (size_t)n + 1U);
            }
        }
        closedir(dir);

        if (oldest_path[0] == '\0') {
            ESP_LOGW(TAG, "Low SD space (%u MB free) and no older segments left to recycle",
                     (unsigned)free_mb);
            break;
        }

        if (unlink(oldest_path) == 0) {
            ESP_LOGI(TAG, "Loop recycled oldest segment: %s (free was %u MB)",
                     oldest_path, (unsigned)free_mb);
        } else {
            ESP_LOGW(TAG, "Failed to delete %s (errno=%d)", oldest_path, errno);
            break;
        }

        if (!query_sd_space_mb(&free_mb, NULL)) {
            break;
        }
    }
}

static esp_err_t mount_sdcard(void)
{
    if (!s_pwr_ctrl) {
        const sd_pwr_ctrl_ldo_config_t ldo_cfg = {
            .ldo_chan_id = SD_REC_LDO_CHAN_ID,
        };
        esp_err_t ldo_err = sd_pwr_ctrl_new_on_chip_ldo(&ldo_cfg, &s_pwr_ctrl);
        if (ldo_err != ESP_OK) {
            ESP_LOGW(TAG, "sd_pwr_ctrl_new_on_chip_ldo(ch=%d) failed: %s",
                     SD_REC_LDO_CHAN_ID, esp_err_to_name(ldo_err));
            return ldo_err;
        }
    }

    const esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 6,
        .allocation_unit_size = 64 * 1024,
        .disk_status_check_enable = false,
    };

    sdmmc_slot_config_t slot_cfg = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_cfg.width = 4;
    slot_cfg.clk = SD_REC_PIN_CLK;
    slot_cfg.cmd = SD_REC_PIN_CMD;
    slot_cfg.d0 = SD_REC_PIN_D0;
    slot_cfg.d1 = SD_REC_PIN_D1;
    slot_cfg.d2 = SD_REC_PIN_D2;
    slot_cfg.d3 = SD_REC_PIN_D3;
    slot_cfg.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    /*
     * Use conservative 20 MHz (SDMMC_FREQ_DEFAULT) 4-bit clock for signal integrity on
     * Guition JC1060P470C_I_W_Y (avoids 40 MHz D0-D3 bit-flips / FAT directory corruption),
     * with 10 MHz fallback for older/finicky cards.
     */
    const int freqs_khz[2] = { SDMMC_FREQ_DEFAULT, 10000 };
    esp_err_t err = ESP_FAIL;

    for (int i = 0; i < 2; i++) {
        sdmmc_host_t host = SDMMC_HOST_DEFAULT();
        host.slot = SDMMC_HOST_SLOT_0;
        host.max_freq_khz = freqs_khz[i];
        host.pwr_ctrl_handle = s_pwr_ctrl;
        /* Deinit ONLY Slot 0 on unmount/failure so Slot 1 (ESP-Hosted Wi-Fi) is never torn down */
        host.flags |= SDMMC_HOST_FLAG_DEINIT_ARG;
        host.deinit_p = &sdmmc_host_deinit_slot;

        err = esp_vfs_fat_sdmmc_mount(SD_REC_MOUNT_POINT, &host, &slot_cfg, &mount_cfg, &s_sd_card);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "SD card mounted @ %d kHz (4-bit SDMMC)", freqs_khz[i]);
            break;
        }
        ESP_LOGW(TAG, "SD mount @ %d kHz failed: %s", freqs_khz[i], esp_err_to_name(err));
    }

    if (err != ESP_OK) {
        return err;
    }

    /* Ensure recording directory exists */
    struct stat st = {0};
    if (stat(SD_REC_DIR, &st) != 0) {
        if (mkdir(SD_REC_DIR, 0775) != 0 && errno != EEXIST) {
            ESP_LOGE(TAG, "Failed to create %s (errno=%d)", SD_REC_DIR, errno);
            esp_vfs_fat_sdcard_unmount(SD_REC_MOUNT_POINT, s_sd_card);
            s_sd_card = NULL;
            return ESP_FAIL;
        }
    }

    uint32_t free_mb = 0, total_mb = 0;
    query_sd_space_mb(&free_mb, &total_mb);
    uint32_t next_seq = scan_next_sequence_number();
    atomic_store(&s_segment_seq, next_seq);

    ESP_LOGI(TAG, "SD ready: '%s' | total=%u MB, free=%u MB | next segment=%06u",
             s_sd_card->cid.name, (unsigned)total_mb, (unsigned)free_mb, (unsigned)next_seq);
    return ESP_OK;
}

static void unmount_sdcard(int64_t now_us, bool skip_host_deinit)
{
    atomic_store(&s_recording, false);
    for (int i = 0; i < REC_CAM_COUNT; i++) {
        avi_close(&s_writers[i], now_us);
    }
    if (s_sd_card && !skip_host_deinit) {
        esp_vfs_fat_sdcard_unmount(SD_REC_MOUNT_POINT, s_sd_card);
        s_sd_card = NULL;
    }
    atomic_store(&s_sd_mounted, false);
}

static void drain_write_queue_to_free(void)
{
    rec_slot_t *drain = NULL;
    while (xQueueReceive(s_write_queue, &drain, 0) == pdTRUE) {
        if (drain) {
            xQueueSend(s_free_queue, &drain, portMAX_DELAY);
        }
    }
}

/* ============================================================================
 * Background SD Writer Task (Core 0, low priority)
 * ============================================================================ */
static void sd_writer_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "SD loop recorder task started on Core %d (auto-record ON, %ds segments)",
             xPortGetCoreID(), SD_REC_SEGMENT_SEC);

    int64_t last_stats_us = esp_timer_get_time();

    while (1) {
        /* 0. Handle pause request (Navigation Mode): drop queued frames, close AVI files, idle */
        if (atomic_load(&s_paused)) {
            drain_write_queue_to_free();
            int64_t now_us = esp_timer_get_time();
            for (int i = 0; i < REC_CAM_COUNT; i++) {
                avi_close(&s_writers[i], now_us);
            }
            if (s_pause_ack_sem) {
                xSemaphoreGive(s_pause_ack_sem);
            }
            while (atomic_load(&s_paused)) {
                xSemaphoreTake(s_resume_sem, pdMS_TO_TICKS(100));
            }
            continue;
        }

        /* 1. Mount SD card if not yet mounted (only when background remount is allowed) */
        if (!atomic_load(&s_sd_mounted)) {
            if (!atomic_load(&s_allow_remount)) {
                vTaskDelay(pdMS_TO_TICKS(250));
                continue;
            }
            if (mount_sdcard() == ESP_OK) {
                ensure_loop_free_space();
                atomic_store(&s_sd_mounted, true);
                if (!atomic_load(&s_paused)) {
                    atomic_store(&s_recording, true);
                }
                ESP_LOGI(TAG, "Dual-camera auto loop recording ACTIVE");
            } else {
                vTaskDelay(pdMS_TO_TICKS(SD_REC_MOUNT_RETRY_MS));
                continue;
            }
        }

        /* 2. Receive next compressed MJPEG frame from either USB or CSI camera */
        rec_slot_t *slot = NULL;
        if (xQueueReceive(s_write_queue, &slot, pdMS_TO_TICKS(250)) != pdTRUE) {
            if (atomic_load(&s_paused)) {
                continue;
            }
            /* Periodic idle sync in case a camera paused/disconnected */
            int64_t now_us = esp_timer_get_time();
            for (int i = 0; i < REC_CAM_COUNT; i++) {
                if (s_writers[i].fp &&
                    (now_us - s_writers[i].last_sync_ts_us) >= SD_REC_SYNC_INTERVAL_US) {
                    avi_sync_header(&s_writers[i], now_us);
                }
            }
            continue;
        }

        if (!slot) {
            /* NULL sentinel used to wake task immediately on pause */
            continue;
        }

        if (atomic_load(&s_paused)) {
            xQueueSend(s_free_queue, &slot, portMAX_DELAY);
            continue;
        }

        const rec_cam_id_t cam = slot->cam;
        avi_writer_t *w = &s_writers[cam];
        const int64_t now_us = slot->ts_us;
        bool io_ok = true;

        /* Rotate segment on time limit or resolution change */
        bool need_rotate = (!w->fp) ||
                           (w->width != slot->width) ||
                           (w->height != slot->height) ||
                           ((now_us - w->open_ts_us) >= ((int64_t)SD_REC_SEGMENT_SEC * 1000000LL));

        if (need_rotate) {
            if (w->fp) {
                avi_close(w, now_us);
            }
            ensure_loop_free_space();
            uint32_t seq = (uint32_t)atomic_fetch_add(&s_segment_seq, 1);
            io_ok = avi_open(w, cam, seq, slot->width, slot->height, now_us);
        }

        if (io_ok) {
            io_ok = avi_write_frame(w, slot->buf, slot->len, now_us);
        }

        /* Return slot immediately to free pool */
        xQueueSend(s_free_queue, &slot, portMAX_DELAY);

        if (io_ok) {
            atomic_fetch_add(&s_written_frames[cam], 1);
        } else {
            bool allow_remount = atomic_load(&s_allow_remount);
            ESP_LOGE(TAG, "SD write error on cam=%d; %s",
                     (int)cam, allow_remount ? "remounting card..." : "recording stopped (Wi-Fi coex active)");
            unmount_sdcard(now_us, !allow_remount);
            drain_write_queue_to_free();
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        /* 3. 5-second recorder telemetry */
        if ((now_us - last_stats_us) >= 5000000LL) {
            last_stats_us = now_us;
            uint32_t free_mb = 0;
            query_sd_space_mb(&free_mb, NULL);
            ESP_LOGI(TAG, "[REC] usb_wr=%u (drop=%u) | csi_wr=%u (drop=%u) | free=%u MB | q_free=%u/%u",
                     (unsigned)atomic_load(&s_written_frames[REC_CAM_USB]),
                     (unsigned)atomic_load(&s_dropped_frames[REC_CAM_USB]),
                     (unsigned)atomic_load(&s_written_frames[REC_CAM_CSI]),
                     (unsigned)atomic_load(&s_dropped_frames[REC_CAM_CSI]),
                     (unsigned)free_mb,
                     (unsigned)uxQueueMessagesWaiting(s_free_queue),
                     (unsigned)SD_REC_POOL_SLOTS);
        }
    }
}

/* ============================================================================
 * Public API
 * ============================================================================ */
esp_err_t sd_recorder_start(void)
{
    s_free_queue = xQueueCreate(SD_REC_POOL_SLOTS, sizeof(rec_slot_t *));
    s_write_queue = xQueueCreate(SD_REC_POOL_SLOTS + 2, sizeof(rec_slot_t *));
    s_submit_mutex = xSemaphoreCreateMutex();
    s_pause_ack_sem = xSemaphoreCreateBinary();
    s_resume_sem = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_free_queue && s_write_queue && s_submit_mutex &&
                        s_pause_ack_sem && s_resume_sem,
                        ESP_ERR_NO_MEM, TAG, "sync/queue alloc failed");

    /* Allocate cache-line & DMA2D-aligned PSRAM frame pool (shared zero-copy with HW JPEG encoder) */
    const jpeg_encode_memory_alloc_cfg_t enc_mem_cfg = {
        .buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER,
    };
    for (int i = 0; i < SD_REC_POOL_SLOTS; i++) {
        size_t alloc_sz = 0;
        s_slots[i].buf = (uint8_t *)jpeg_alloc_encoder_mem(SD_REC_MAX_FRAME_BYTES, &enc_mem_cfg, &alloc_sz);
        ESP_RETURN_ON_FALSE(s_slots[i].buf != NULL, ESP_ERR_NO_MEM, TAG,
                            "PSRAM slot %d alloc failed", i);
        s_slots[i].capacity = alloc_sz;
        rec_slot_t *ptr = &s_slots[i];
        xQueueSend(s_free_queue, &ptr, portMAX_DELAY);
    }

    ESP_LOGI(TAG, "Allocated %d PSRAM recorder slots (%u KB each, total %.1f MB)",
             SD_REC_POOL_SLOTS,
             (unsigned)(s_slots[0].capacity / 1024U),
             (float)(SD_REC_POOL_SLOTS * s_slots[0].capacity) / (1024.0f * 1024.0f));

    /* Initialize ESP32-P4 HW JPEG encoder engine (shares codec mutex safely with HW JPEG decoder) */
    const jpeg_encode_engine_cfg_t enc_eng_cfg = {
        .intr_priority = 0,
        .timeout_ms = 100,
    };
    ESP_RETURN_ON_ERROR(jpeg_new_encoder_engine(&enc_eng_cfg, &s_jpeg_enc),
                        TAG, "jpeg_new_encoder_engine failed");

    /* Synchronous one-shot boot mount on Slot 0 BEFORE Slot 1 ESP-Hosted Wi-Fi starts */
    if (mount_sdcard() == ESP_OK) {
        ensure_loop_free_space();
        atomic_store(&s_sd_mounted, true);
        atomic_store(&s_recording, true);
        ESP_LOGI(TAG, "Dual-camera auto loop recording ACTIVE (boot mount)");
    } else {
        ESP_LOGW(TAG, "No SD card mounted at boot");
    }

    BaseType_t ok = xTaskCreatePinnedToCore(
        sd_writer_task, "sd_recorder", SD_REC_TASK_STACK,
        NULL, SD_REC_TASK_PRIO, NULL, SD_REC_TASK_CORE);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "create sd_recorder task failed");

    return ESP_OK;
}

bool sd_recorder_is_recording(void)
{
    return atomic_load(&s_recording) && !atomic_load(&s_paused);
}

void sd_recorder_set_remount_allowed(bool allowed)
{
    atomic_store(&s_allow_remount, allowed);
    ESP_LOGI(TAG, "SD Slot 0 background remount %s", allowed ? "ENABLED" : "DISABLED (Wi-Fi coex)");
}

esp_err_t sd_recorder_set_paused(bool paused, uint32_t wait_ms)
{
    if (!s_submit_mutex || !s_write_queue) {
        atomic_store(&s_paused, paused);
        return ESP_OK;
    }

    if (paused) {
        if (atomic_load(&s_paused)) {
            return ESP_OK;
        }

        atomic_store(&s_paused, true);
        atomic_store(&s_recording, false);

        /* Barrier: wait for any in-flight HW JPEG encode or queue submit on Core 0 to finish */
        xSemaphoreTake(s_submit_mutex, portMAX_DELAY);
        xSemaphoreGive(s_submit_mutex);

        /* Short-circuit immediately when no SD card is mounted */
        if (!atomic_load(&s_sd_mounted)) {
            return ESP_OK;
        }

        /* Clear stale ACK and wake sd_writer_task immediately via NULL sentinel */
        xSemaphoreTake(s_pause_ack_sem, 0);
        rec_slot_t *sentinel = NULL;
        xQueueSend(s_write_queue, &sentinel, 0);

        if (wait_ms > 0) {
            if (xSemaphoreTake(s_pause_ack_sem, pdMS_TO_TICKS(wait_ms)) != pdTRUE) {
                ESP_LOGW(TAG, "Timed out (%u ms) waiting for SD writer pause; reverting",
                         (unsigned)wait_ms);
                atomic_store(&s_paused, false);
                if (atomic_load(&s_sd_mounted)) {
                    atomic_store(&s_recording, true);
                }
                xSemaphoreGive(s_resume_sem);
                return ESP_ERR_TIMEOUT;
            }
        }
        ESP_LOGI(TAG, "SD loop recorder PAUSED (HW JPEG & Slot 0 idle)");
        return ESP_OK;
    } else {
        if (!atomic_load(&s_paused)) {
            return ESP_OK;
        }
        atomic_store(&s_paused, false);
        if (atomic_load(&s_sd_mounted)) {
            atomic_store(&s_recording, true);
        }
        xSemaphoreGive(s_resume_sem);
        ESP_LOGI(TAG, "SD loop recorder RESUMED");
        return ESP_OK;
    }
}

void sd_recorder_submit_usb_mjpeg(const uint8_t *jpeg_data, size_t jpeg_len,
                                  uint32_t width, uint32_t height)
{
    if (!atomic_load(&s_recording) || atomic_load(&s_paused) ||
        !s_submit_mutex || !jpeg_data || jpeg_len == 0 || width == 0 || height == 0) {
        return;
    }

    if (xSemaphoreTake(s_submit_mutex, 0) != pdTRUE) {
        return;
    }

    if (!atomic_load(&s_recording) || atomic_load(&s_paused)) {
        xSemaphoreGive(s_submit_mutex);
        return;
    }

    rec_slot_t *slot = NULL;
    if (xQueueReceive(s_free_queue, &slot, 0) != pdTRUE) {
        atomic_fetch_add(&s_dropped_frames[REC_CAM_USB], 1);
        xSemaphoreGive(s_submit_mutex);
        return;
    }

    if (jpeg_len > slot->capacity) {
        xQueueSend(s_free_queue, &slot, 0);
        atomic_fetch_add(&s_dropped_frames[REC_CAM_USB], 1);
        xSemaphoreGive(s_submit_mutex);
        return;
    }

    memcpy(slot->buf, jpeg_data, jpeg_len);
    slot->len = jpeg_len;
    slot->width = width;
    slot->height = height;
    slot->ts_us = esp_timer_get_time();
    slot->cam = REC_CAM_USB;

    if (xQueueSend(s_write_queue, &slot, 0) != pdTRUE) {
        xQueueSend(s_free_queue, &slot, 0);
        atomic_fetch_add(&s_dropped_frames[REC_CAM_USB], 1);
    }

    xSemaphoreGive(s_submit_mutex);
}

void sd_recorder_submit_csi_rgb565(const void *rgb565_data, uint32_t width, uint32_t height)
{
    if (!atomic_load(&s_recording) || atomic_load(&s_paused) ||
        !s_submit_mutex || !s_jpeg_enc || !rgb565_data || width == 0 || height == 0) {
        return;
    }

#if SD_REC_CSI_FRAME_DIV > 1
    uint32_t cnt = (uint32_t)atomic_fetch_add(&s_csi_frame_div_cnt, 1);
    if ((cnt % SD_REC_CSI_FRAME_DIV) != 0U) {
        return;
    }
#endif

    if (xSemaphoreTake(s_submit_mutex, 0) != pdTRUE) {
        return;
    }

    if (!atomic_load(&s_recording) || atomic_load(&s_paused)) {
        xSemaphoreGive(s_submit_mutex);
        return;
    }

    rec_slot_t *slot = NULL;
    if (xQueueReceive(s_free_queue, &slot, 0) != pdTRUE) {
        atomic_fetch_add(&s_dropped_frames[REC_CAM_CSI], 1);
        xSemaphoreGive(s_submit_mutex);
        return;
    }

    const jpeg_encode_cfg_t enc_cfg = {
        .width = width,
        .height = height,
        .src_type = JPEG_ENCODE_IN_FORMAT_RGB565,
        .sub_sample = JPEG_DOWN_SAMPLING_YUV420,
        .image_quality = SD_REC_CSI_JPEG_QUALITY,
        .pixel_reverse = SD_REC_CSI_PIXEL_REVERSE,
    };

    uint32_t out_len = 0;
    const uint32_t in_size = width * height * 2U;
    esp_err_t err = jpeg_encoder_process(
        s_jpeg_enc, &enc_cfg,
        (const uint8_t *)rgb565_data, in_size,
        slot->buf, (uint32_t)slot->capacity,
        &out_len);

    if (err != ESP_OK || out_len == 0) {
        xQueueSend(s_free_queue, &slot, 0);
        atomic_fetch_add(&s_dropped_frames[REC_CAM_CSI], 1);
        xSemaphoreGive(s_submit_mutex);
        return;
    }

    slot->len = out_len;
    slot->width = width;
    slot->height = height;
    slot->ts_us = esp_timer_get_time();
    slot->cam = REC_CAM_CSI;

    if (xQueueSend(s_write_queue, &slot, 0) != pdTRUE) {
        xQueueSend(s_free_queue, &slot, 0);
        atomic_fetch_add(&s_dropped_frames[REC_CAM_CSI], 1);
    }

    xSemaphoreGive(s_submit_mutex);
}

void sd_recorder_get_stats(sd_recorder_stats_t *out_stats)
{
    if (!out_stats) {
        return;
    }
    out_stats->sd_mounted = atomic_load(&s_sd_mounted);
    out_stats->recording = atomic_load(&s_recording);
    out_stats->usb_written_frames = (uint32_t)atomic_load(&s_written_frames[REC_CAM_USB]);
    out_stats->usb_dropped_frames = (uint32_t)atomic_load(&s_dropped_frames[REC_CAM_USB]);
    out_stats->csi_written_frames = (uint32_t)atomic_load(&s_written_frames[REC_CAM_CSI]);
    out_stats->csi_dropped_frames = (uint32_t)atomic_load(&s_dropped_frames[REC_CAM_CSI]);
    out_stats->segment_seq = (uint32_t)atomic_load(&s_segment_seq);
    out_stats->free_mb = (uint32_t)atomic_load(&s_free_mb);
    out_stats->total_mb = (uint32_t)atomic_load(&s_total_mb);
}
