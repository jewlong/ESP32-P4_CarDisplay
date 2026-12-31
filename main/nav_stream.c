#include "nav_stream.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#include "driver/jpeg_decode.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_netif_ip_addr.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "nav_wifi.h"
#include "sdkconfig.h"
#include "video_pipeline.h"

static const char *TAG = "nav_stream";

#define NAV_STREAM_NUM_BUFS         3
#define NAV_STREAM_MAX_FRAME_BYTES  (256U * 1024U)
#define NAV_STREAM_TASK_CORE        0
#define NAV_STREAM_TASK_PRIO        4
#define NAV_STREAM_TASK_STACK       8192
#define NAV_STREAM_CONNECT_TMO_MS   600
#define NAV_STREAM_RECV_TMO_MS      250
#define NAV_STREAM_RETRY_MS         500

#if CONFIG_NAV_PROTO_BIN_TCP
/* Phase 2 Binary TCP magic: little-endian "MJPG" */
#define NAV_BIN_MAGIC               0x47504A4DU

static inline uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}
#endif

typedef struct {
    uint8_t *buf;
    size_t capacity;
    size_t len;
    uint32_t seq;
    int64_t rx_ts_us;
} nav_buf_slot_t;

static nav_buf_slot_t s_slots[NAV_STREAM_NUM_BUFS];
static portMUX_TYPE s_buf_mux = portMUX_INITIALIZER_UNLOCKED;
/* Triple-buffer indices: always pairwise distinct when >= 0 */
static int s_rx_idx = 0;
static int s_ready_idx = -1;
static int s_reading_idx = -1;

static atomic_bool s_active = false;
static atomic_bool s_tcp_connected = false;
static atomic_uint_fast32_t s_rx_frames = 0;
static atomic_uint_fast32_t s_dropped_frames = 0;
static atomic_uint_fast32_t s_rx_bytes = 0;

static SemaphoreHandle_t s_sock_mutex = NULL;
static int s_sock = -1;
static SemaphoreHandle_t s_wake_sem = NULL;

static void publish_rx_frame(size_t frame_len, uint32_t seq)
{
    int64_t now_us = esp_timer_get_time();
    s_slots[s_rx_idx].len = frame_len;
    s_slots[s_rx_idx].seq = seq;
    s_slots[s_rx_idx].rx_ts_us = now_us;

    bool dropped = false;
    taskENTER_CRITICAL(&s_buf_mux);
    int finished = s_rx_idx;
    if (s_ready_idx >= 0) {
        /* Overwrite/recycle unread stale frame (strict Depth-1) */
        s_rx_idx = s_ready_idx;
        s_ready_idx = finished;
        dropped = true;
    } else {
        s_ready_idx = finished;
        /* Pick the unique 3rd slot not equal to s_ready_idx or s_reading_idx */
        for (int i = 0; i < NAV_STREAM_NUM_BUFS; i++) {
            if (i != s_ready_idx && i != s_reading_idx) {
                s_rx_idx = i;
                break;
            }
        }
    }
    taskEXIT_CRITICAL(&s_buf_mux);

    atomic_fetch_add(&s_rx_frames, 1);
    atomic_fetch_add(&s_rx_bytes, (uint32_t)frame_len);
    if (dropped) {
        atomic_fetch_add(&s_dropped_frames, 1);
    }

    video_pipeline_notify_nav_frame();
}

static void clear_ready_frame(void)
{
    taskENTER_CRITICAL(&s_buf_mux);
    s_ready_idx = -1;
    taskEXIT_CRITICAL(&s_buf_mux);
}

static void close_active_socket(void)
{
    xSemaphoreTake(s_sock_mutex, portMAX_DELAY);
    if (s_sock >= 0) {
        shutdown(s_sock, SHUT_RDWR);
        close(s_sock);
        s_sock = -1;
    }
    xSemaphoreGive(s_sock_mutex);
    atomic_store(&s_tcp_connected, false);
}

/* Non-blocking TCP connect with bounded select() timeout so deactivation never stalls */
static int connect_tcp_nonblocking(uint32_t gw_ip_be, uint16_t port)
{
    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (sock < 0) {
        return -1;
    }

    int flags = fcntl(sock, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(sock, F_SETFL, flags | O_NONBLOCK);
    }

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = gw_ip_be;

    int rc = connect(sock, (struct sockaddr *)&addr, sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        close(sock);
        return -1;
    }

    if (rc < 0) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(sock, &wfds);
        struct timeval tv = {
            .tv_sec = NAV_STREAM_CONNECT_TMO_MS / 1000,
            .tv_usec = (NAV_STREAM_CONNECT_TMO_MS % 1000) * 1000,
        };
        int sel = select(sock + 1, NULL, &wfds, NULL, &tv);
        if (sel <= 0 || !atomic_load(&s_active)) {
            close(sock);
            return -1;
        }
        int so_err = 0;
        socklen_t err_len = sizeof(so_err);
        if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_err, &err_len) < 0 || so_err != 0) {
            close(sock);
            return -1;
        }
    }

    /* Restore blocking mode with bounded 250ms recv timeout */
    if (flags >= 0) {
        fcntl(sock, F_SETFL, flags & ~O_NONBLOCK);
    }
    struct timeval rcv_tv = {
        .tv_sec = NAV_STREAM_RECV_TMO_MS / 1000,
        .tv_usec = (NAV_STREAM_RECV_TMO_MS % 1000) * 1000,
    };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &rcv_tv, sizeof(rcv_tv));
    int nodelay = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    /* Enable TCP keepalive so half-open Wi-Fi drops are detected during static screens */
    int keepalive = 1;
    int keepidle = 5;
    int keepintvl = 2;
    int keepcnt = 3;
    setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive));
    setsockopt(sock, IPPROTO_TCP, TCP_KEEPIDLE, &keepidle, sizeof(keepidle));
    setsockopt(sock, IPPROTO_TCP, TCP_KEEPINTVL, &keepintvl, sizeof(keepintvl));
    setsockopt(sock, IPPROTO_TCP, TCP_KEEPCNT, &keepcnt, sizeof(keepcnt));

    return sock;
}

#if CONFIG_NAV_PROTO_BIN_TCP
static bool recv_exact(int sock, uint8_t *dst, size_t len)
{
    size_t got = 0;
    while (got < len) {
        if (!atomic_load(&s_active) || !nav_wifi_is_connected()) {
            return false;
        }
        ssize_t r = recv(sock, dst + got, len - got, 0);
        if (r > 0) {
            got += (size_t)r;
        } else if (r == 0) {
            return false; /* Peer closed */
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                continue; /* Re-check s_active every 250ms */
            }
            return false;
        }
    }
    return true;
}
#endif

#if CONFIG_NAV_PROTO_HTTP_MJPEG
/* Small buffered reader for Phase 1 HTTP multipart MJPEG parsing (supports chunked TE) */
typedef struct {
    int sock;
    uint8_t buf[4096];
    size_t pos;
    size_t len;
    bool chunked;
    size_t chunk_rem;
    bool chunk_need_crlf;
} http_reader_t;

static http_reader_t s_http_reader;

static bool str_contains_ci(const char *haystack, const char *needle)
{
    size_t nlen = strlen(needle);
    if (nlen == 0) {
        return true;
    }
    for (const char *p = haystack; *p != '\0'; p++) {
        if (strncasecmp(p, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

static int http_read_raw_byte(http_reader_t *r)
{
    while (r->pos >= r->len) {
        if (!atomic_load(&s_active) || !nav_wifi_is_connected()) {
            return -1;
        }
        ssize_t n = recv(r->sock, r->buf, sizeof(r->buf), 0);
        if (n > 0) {
            r->pos = 0;
            r->len = (size_t)n;
        } else if (n == 0) {
            return -1;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                continue;
            }
            return -1;
        }
    }
    return (int)r->buf[r->pos++];
}

static bool http_read_raw_exact(http_reader_t *r, uint8_t *dst, size_t count)
{
    size_t done = 0;
    while (done < count) {
        if (r->pos < r->len) {
            size_t avail = r->len - r->pos;
            size_t chunk = (avail < (count - done)) ? avail : (count - done);
            if (dst) {
                memcpy(dst + done, r->buf + r->pos, chunk);
            }
            r->pos += chunk;
            done += chunk;
        } else {
            if (!atomic_load(&s_active) || !nav_wifi_is_connected()) {
                return false;
            }
            ssize_t n = recv(r->sock, r->buf, sizeof(r->buf), 0);
            if (n > 0) {
                r->pos = 0;
                r->len = (size_t)n;
            } else if (n == 0) {
                return false;
            } else {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                    continue;
                }
                return false;
            }
        }
    }
    return true;
}

static bool http_chunk_refill(http_reader_t *r)
{
    if (r->chunk_need_crlf) {
        int c = http_read_raw_byte(r);
        if (c < 0) {
            return false;
        }
        if (c == '\r') {
            c = http_read_raw_byte(r);
            if (c < 0) {
                return false;
            }
        }
        if (c != '\n') {
            return false;
        }
        r->chunk_need_crlf = false;
    }

    char sz_line[32];
    size_t i = 0;
    while (1) {
        int c = http_read_raw_byte(r);
        if (c < 0) {
            return false;
        }
        if (c == '\n') {
            if (i > 0 && sz_line[i - 1] == '\r') {
                i--;
            }
            sz_line[i] = '\0';
            break;
        }
        if (i + 1U < sizeof(sz_line)) {
            sz_line[i++] = (char)c;
        }
    }

    char *endptr = NULL;
    unsigned long chunk_sz = strtoul(sz_line, &endptr, 16);
    if (endptr == sz_line || chunk_sz == 0) {
        return false; /* 0-length terminator or malformed chunk header */
    }
    r->chunk_rem = (size_t)chunk_sz;
    r->chunk_need_crlf = true;
    return true;
}

static int http_read_byte(http_reader_t *r)
{
    if (!r->chunked) {
        return http_read_raw_byte(r);
    }
    if (r->chunk_rem == 0 && !http_chunk_refill(r)) {
        return -1;
    }
    int c = http_read_raw_byte(r);
    if (c < 0) {
        return -1;
    }
    r->chunk_rem--;
    return c;
}

static bool http_read_exact(http_reader_t *r, uint8_t *dst, size_t count)
{
    if (!r->chunked) {
        return http_read_raw_exact(r, dst, count);
    }
    size_t done = 0;
    while (done < count) {
        if (r->chunk_rem == 0 && !http_chunk_refill(r)) {
            return false;
        }
        size_t take = (r->chunk_rem < (count - done)) ? r->chunk_rem : (count - done);
        if (!http_read_raw_exact(r, dst ? (dst + done) : NULL, take)) {
            return false;
        }
        r->chunk_rem -= take;
        done += take;
    }
    return true;
}

static bool http_read_line(http_reader_t *r, char *line, size_t max_len)
{
    size_t i = 0;
    while (1) {
        int c = http_read_byte(r);
        if (c < 0) {
            return false;
        }
        if (c == '\n') {
            if (i > 0 && line[i - 1] == '\r') {
                i--;
            }
            line[i] = '\0';
            return true;
        }
        if (i + 1U < max_len) {
            line[i++] = (char)c;
        }
    }
}

/* Marker-length-aware fallback JPEG scanner (immune to EXIF thumbnails before SOS) */
static bool http_read_jpeg_by_markers(http_reader_t *r, uint8_t *dst, size_t cap, size_t *out_len)
{
    /* Wait for SOI (0xFF 0xD8) */
    int prev = 0;
    while (1) {
        int c = http_read_byte(r);
        if (c < 0) {
            return false;
        }
        if (prev == 0xFF && c == 0xD8) {
            break;
        }
        prev = c;
    }

    size_t pos = 0;
    dst[pos++] = 0xFF;
    dst[pos++] = 0xD8;
    bool in_entropy = false;

    while (1) {
        int b = http_read_byte(r);
        if (b < 0) {
            return false;
        }
        if (pos < cap) {
            dst[pos++] = (uint8_t)b;
        }

        if (b != 0xFF) {
            continue;
        }

        /* Skip fill 0xFF bytes */
        int m = 0;
        do {
            m = http_read_byte(r);
            if (m < 0) {
                return false;
            }
            if (pos < cap) {
                dst[pos++] = (uint8_t)m;
            }
        } while (m == 0xFF);

        if (m == 0x00) {
            continue; /* Byte-stuffed 0xFF inside entropy data */
        }
        if (m == 0xD9) {
            /* EOI */
            if (pos <= cap) {
                *out_len = pos;
                return true;
            }
            *out_len = 0; /* Oversized frame dropped cleanly */
            return true;
        }
        if (m >= 0xD0 && m <= 0xD7) {
            continue; /* RSTn restart marker (no length) */
        }
        if (m == 0x01) {
            continue; /* TEM */
        }

        if (!in_entropy) {
            /* Marker with 2-byte big-endian segment length (includes the 2 length bytes) */
            int hi = http_read_byte(r);
            int lo = http_read_byte(r);
            if (hi < 0 || lo < 0) {
                return false;
            }
            if (pos + 2U <= cap) {
                dst[pos++] = (uint8_t)hi;
                dst[pos++] = (uint8_t)lo;
            } else {
                pos += 2U;
            }
            uint16_t seg_len = (uint16_t)((hi << 8) | lo);
            if (seg_len < 2U) {
                return false;
            }
            size_t payload = (size_t)seg_len - 2U;
            if (pos + payload <= cap) {
                if (!http_read_exact(r, dst + pos, payload)) {
                    return false;
                }
            } else {
                if (!http_read_exact(r, NULL, payload)) {
                    return false;
                }
            }
            pos += payload;
            if (m == 0xDA) {
                in_entropy = true; /* SOS: entropy-coded scan follows */
            }
        }
    }
}

static void run_http_mjpeg_session(int sock, uint32_t gw_ip_be)
{
    esp_ip4_addr_t gw = {.addr = gw_ip_be};
    char req[256];
    int req_len = snprintf(req, sizeof(req),
                           "GET %s HTTP/1.0\r\n"
                           "Host: " IPSTR ":%d\r\n"
                           "Connection: close\r\n\r\n",
                           CONFIG_NAV_HTTP_PATH, IP2STR(&gw), CONFIG_NAV_HTTP_PORT);
    if (req_len <= 0 || send(sock, req, (size_t)req_len, 0) != req_len) {
        return;
    }

    s_http_reader.sock = sock;
    s_http_reader.pos = 0;
    s_http_reader.len = 0;
    s_http_reader.chunked = false;
    s_http_reader.chunk_rem = 0;
    s_http_reader.chunk_need_crlf = false;
    http_reader_t *reader = &s_http_reader;
    char line[160];
    bool is_chunked = false;

    /* Read HTTP response status + top-level headers until empty line */
    if (!http_read_line(reader, line, sizeof(line))) {
        return;
    }
    if (strstr(line, "200") == NULL) {
        ESP_LOGW(TAG, "HTTP MJPEG unexpected status: %s", line);
        return;
    }
    while (http_read_line(reader, line, sizeof(line))) {
        if (line[0] == '\0') {
            break;
        }
        if (strncasecmp(line, "Transfer-Encoding:", 18) == 0 &&
            str_contains_ci(line + 18, "chunked")) {
            is_chunked = true;
        }
    }
    reader->chunked = is_chunked;

    ESP_LOGI(TAG, "HTTP MJPEG stream ACTIVE (" IPSTR ":%d%s, chunked=%d)",
             IP2STR(&gw), CONFIG_NAV_HTTP_PORT, CONFIG_NAV_HTTP_PATH, (int)is_chunked);

    uint32_t seq = 0;
    while (atomic_load(&s_active) && nav_wifi_is_connected()) {
        /* Scan multipart part headers until blank line; capture Content-Length if present */
        int content_len = -1;
        bool saw_boundary_or_hdr = false;
        while (http_read_line(reader, line, sizeof(line))) {
            if (line[0] == '\0') {
                if (saw_boundary_or_hdr) {
                    break;
                }
                continue;
            }
            saw_boundary_or_hdr = true;
            if (strncasecmp(line, "Content-Length:", 15) == 0) {
                const char *p = line + 15;
                while (*p == ' ' || *p == '\t') {
                    p++;
                }
                content_len = atoi(p);
            }
        }
        if (!saw_boundary_or_hdr) {
            break;
        }

        uint8_t *dst = s_slots[s_rx_idx].buf;
        size_t cap = s_slots[s_rx_idx].capacity;

        if (content_len > 0) {
            if ((size_t)content_len <= cap) {
                if (!http_read_exact(reader, dst, (size_t)content_len)) {
                    break;
                }
                if (content_len >= 4 && dst[0] == 0xFF && dst[1] == 0xD8) {
                    publish_rx_frame((size_t)content_len, ++seq);
                }
            } else {
                ESP_LOGW(TAG, "Dropping oversized HTTP JPEG (%d > %u bytes)",
                         content_len, (unsigned)cap);
                if (!http_read_exact(reader, NULL, (size_t)content_len)) {
                    break;
                }
            }
        } else {
            size_t flen = 0;
            if (!http_read_jpeg_by_markers(reader, dst, cap, &flen)) {
                break;
            }
            if (flen >= 4) {
                publish_rx_frame(flen, ++seq);
            }
        }
    }
}
#endif /* CONFIG_NAV_PROTO_HTTP_MJPEG */

#if CONFIG_NAV_PROTO_BIN_TCP
static void run_bin_tcp_session(int sock, uint32_t gw_ip_be)
{
    esp_ip4_addr_t gw = {.addr = gw_ip_be};
    ESP_LOGI(TAG, "Binary TCP MJPEG stream ACTIVE (" IPSTR ":%d)",
             IP2STR(&gw), CONFIG_NAV_BIN_TCP_PORT);

    while (atomic_load(&s_active) && nav_wifi_is_connected()) {
        uint8_t hdr[12];
        if (!recv_exact(sock, hdr, sizeof(hdr))) {
            break;
        }
        uint32_t magic = get_le32(hdr + 0);
        uint32_t seq = get_le32(hdr + 4);
        uint32_t payload_len = get_le32(hdr + 8);

        size_t cap = s_slots[s_rx_idx].capacity;
        if (magic != NAV_BIN_MAGIC || payload_len < 4U || payload_len > cap) {
            ESP_LOGW(TAG, "Binary TCP framing error (magic=0x%08X len=%u cap=%u); reconnecting",
                     (unsigned)magic, (unsigned)payload_len, (unsigned)cap);
            break;
        }

        uint8_t *dst = s_slots[s_rx_idx].buf;
        if (!recv_exact(sock, dst, payload_len)) {
            break;
        }

        if (dst[0] == 0xFF && dst[1] == 0xD8) {
            publish_rx_frame(payload_len, seq);
        }
    }
}
#endif /* CONFIG_NAV_PROTO_BIN_TCP */

static void nav_stream_rx_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Navigation stream RX task started on Core %d", xPortGetCoreID());

    while (1) {
        if (!atomic_load(&s_active)) {
            xSemaphoreTake(s_wake_sem, pdMS_TO_TICKS(200));
            continue;
        }

        uint32_t gw_ip_be = 0;
        if (!nav_wifi_get_gateway_ip(&gw_ip_be)) {
            vTaskDelay(pdMS_TO_TICKS(NAV_STREAM_RETRY_MS));
            continue;
        }

#if CONFIG_NAV_PROTO_HTTP_MJPEG
        const uint16_t port = (uint16_t)CONFIG_NAV_HTTP_PORT;
#elif CONFIG_NAV_PROTO_BIN_TCP
        const uint16_t port = (uint16_t)CONFIG_NAV_BIN_TCP_PORT;
#endif

        int sock = connect_tcp_nonblocking(gw_ip_be, port);
        if (sock < 0) {
            vTaskDelay(pdMS_TO_TICKS(NAV_STREAM_RETRY_MS));
            continue;
        }

        xSemaphoreTake(s_sock_mutex, portMAX_DELAY);
        if (!atomic_load(&s_active)) {
            close(sock);
            xSemaphoreGive(s_sock_mutex);
            continue;
        }
        s_sock = sock;
        xSemaphoreGive(s_sock_mutex);
        atomic_store(&s_tcp_connected, true);

#if CONFIG_NAV_PROTO_HTTP_MJPEG
        run_http_mjpeg_session(sock, gw_ip_be);
#elif CONFIG_NAV_PROTO_BIN_TCP
        run_bin_tcp_session(sock, gw_ip_be);
#endif

        close_active_socket();
        if (atomic_load(&s_active)) {
            vTaskDelay(pdMS_TO_TICKS(NAV_STREAM_RETRY_MS));
        }
    }
}

esp_err_t nav_stream_init(void)
{
    s_sock_mutex = xSemaphoreCreateMutex();
    s_wake_sem = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_sock_mutex && s_wake_sem, ESP_ERR_NO_MEM, TAG, "sync alloc failed");

    const jpeg_decode_memory_alloc_cfg_t in_mem_cfg = {
        .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER,
    };
    for (int i = 0; i < NAV_STREAM_NUM_BUFS; i++) {
        size_t alloc_sz = 0;
        s_slots[i].buf = (uint8_t *)jpeg_alloc_decoder_mem(
            NAV_STREAM_MAX_FRAME_BYTES, &in_mem_cfg, &alloc_sz);
        ESP_RETURN_ON_FALSE(s_slots[i].buf != NULL, ESP_ERR_NO_MEM, TAG,
                            "Failed to allocate nav PSRAM buffer %d", i);
        s_slots[i].capacity = alloc_sz;
        s_slots[i].len = 0;
    }

    ESP_LOGI(TAG, "Allocated %d x %u KB DMA-aligned PSRAM nav buffers (total %u KB)",
             NAV_STREAM_NUM_BUFS,
             (unsigned)(s_slots[0].capacity / 1024U),
             (unsigned)((NAV_STREAM_NUM_BUFS * s_slots[0].capacity) / 1024U));

    BaseType_t ok = xTaskCreatePinnedToCore(
        nav_stream_rx_task, "nav_stream_rx", NAV_STREAM_TASK_STACK,
        NULL, NAV_STREAM_TASK_PRIO, NULL, NAV_STREAM_TASK_CORE);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "create nav_stream_rx task failed");

    return ESP_OK;
}

void nav_stream_set_active(bool active)
{
    bool prev = atomic_exchange(&s_active, active);
    if (active && !prev) {
        clear_ready_frame();
        if (s_wake_sem) {
            xSemaphoreGive(s_wake_sem);
        }
        ESP_LOGI(TAG, "Navigation stream ACTIVATED");
    } else if (!active && prev) {
        clear_ready_frame();
        close_active_socket();
        ESP_LOGI(TAG, "Navigation stream DEACTIVATED");
    }
}

bool nav_stream_is_active(void)
{
    return atomic_load(&s_active);
}

bool nav_stream_is_tcp_connected(void)
{
    return atomic_load(&s_tcp_connected);
}

bool nav_stream_acquire_latest(nav_jpeg_frame_t *out)
{
    if (!out) {
        return false;
    }

    bool ok = false;
    taskENTER_CRITICAL(&s_buf_mux);
    if (s_ready_idx >= 0 && s_reading_idx < 0) {
        s_reading_idx = s_ready_idx;
        s_ready_idx = -1;
        out->data = s_slots[s_reading_idx].buf;
        out->len = s_slots[s_reading_idx].len;
        out->seq = s_slots[s_reading_idx].seq;
        out->rx_ts_us = s_slots[s_reading_idx].rx_ts_us;
        out->slot_idx = s_reading_idx;
        ok = true;
    }
    taskEXIT_CRITICAL(&s_buf_mux);
    return ok;
}

void nav_stream_release_latest(const nav_jpeg_frame_t *frame)
{
    if (!frame) {
        return;
    }
    taskENTER_CRITICAL(&s_buf_mux);
    if (frame->slot_idx == s_reading_idx) {
        s_reading_idx = -1;
    }
    taskEXIT_CRITICAL(&s_buf_mux);
}

void nav_stream_take_stats(nav_stream_stats_t *out)
{
    if (!out) {
        return;
    }
    out->rx_frames = (uint32_t)atomic_exchange(&s_rx_frames, 0);
    out->dropped_frames = (uint32_t)atomic_exchange(&s_dropped_frames, 0);
    out->rx_bytes = (uint32_t)atomic_exchange(&s_rx_bytes, 0);
    out->tcp_connected = atomic_load(&s_tcp_connected);
}
