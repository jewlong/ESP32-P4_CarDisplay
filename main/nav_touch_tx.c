#include "nav_touch_tx.h"

#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "nav_wifi.h"
#include "sdkconfig.h"

static const char *TAG = "nav_touch_tx";

/* Wire format: [magic:2 LE "TC"][flags:1][count:1][seq:4 LE][count * 6B points] (max 38B) */
#define NAV_TOUCH_MAGIC             0x4354U
#define NAV_TOUCH_FLAG_CANCEL       (1U << 0)
#define NAV_TOUCH_FLAG_ACTIVE       (1U << 1)
#define NAV_TOUCH_MAX_PKT_BYTES     (8U + BSP_TOUCH_MAX_POINTS * 6U)
#define NAV_TOUCH_RETX_COUNT        2       /* 1 initial + 2 retries = 3 packets total */
#define NAV_TOUCH_RETX_INTERVAL_US  10000LL /* 10 ms spacing matching 100 Hz tick */

static int s_udp_sock = -1;
static SemaphoreHandle_t s_tx_mutex = NULL;
static uint32_t s_seq = 0;

/* Non-blocking retransmit state for terminal release/cancel packets */
static uint8_t s_retx_pkt[8];
static uint8_t s_retx_remaining = 0;
static int64_t s_retx_next_us = 0;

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

static void udp_send_raw_locked(const uint8_t *pkt, size_t len)
{
    if (s_udp_sock < 0) {
        return;
    }
    uint32_t gw_ip_be = 0;
    if (!nav_wifi_get_gateway_ip(&gw_ip_be)) {
        return;
    }

    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons((uint16_t)CONFIG_NAV_TOUCH_UDP_PORT);
    dst.sin_addr.s_addr = gw_ip_be;

    (void)sendto(s_udp_sock, pkt, len, MSG_DONTWAIT,
                 (const struct sockaddr *)&dst, sizeof(dst));
}

static void send_terminal_locked(uint8_t flags)
{
    s_seq++;
    put_le16(s_retx_pkt + 0, NAV_TOUCH_MAGIC);
    s_retx_pkt[2] = flags;
    s_retx_pkt[3] = 0; /* count = 0 */
    put_le32(s_retx_pkt + 4, s_seq);

    udp_send_raw_locked(s_retx_pkt, sizeof(s_retx_pkt));
    s_retx_remaining = NAV_TOUCH_RETX_COUNT;
    s_retx_next_us = esp_timer_get_time() + NAV_TOUCH_RETX_INTERVAL_US;
}

esp_err_t nav_touch_tx_init(void)
{
    s_tx_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_tx_mutex != NULL, ESP_ERR_NO_MEM, TAG, "mutex alloc failed");

    s_udp_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    ESP_RETURN_ON_FALSE(s_udp_sock >= 0, ESP_FAIL, TAG, "UDP socket create failed");

    int flags = fcntl(s_udp_sock, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(s_udp_sock, F_SETFL, flags | O_NONBLOCK);
    }

    ESP_LOGI(TAG, "UDP multi-touch sender ready (target port %d)", CONFIG_NAV_TOUCH_UDP_PORT);
    return ESP_OK;
}

void nav_touch_tx_send_frame(const bsp_touch_frame_t *frame)
{
    if (!s_tx_mutex || !frame || frame->count == 0) {
        return;
    }

    uint8_t cnt = frame->count;
    if (cnt > BSP_TOUCH_MAX_POINTS) {
        cnt = BSP_TOUCH_MAX_POINTS;
    }

    uint8_t pkt[NAV_TOUCH_MAX_PKT_BYTES];

    xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    /* Preempt any pending release/cancel retransmit when a new touch arrives */
    s_retx_remaining = 0;
    s_seq++;

    put_le16(pkt + 0, NAV_TOUCH_MAGIC);
    pkt[2] = NAV_TOUCH_FLAG_ACTIVE;
    pkt[3] = cnt;
    put_le32(pkt + 4, s_seq);

    for (uint8_t i = 0; i < cnt; i++) {
        uint8_t *p = pkt + 8U + (size_t)i * 6U;
        p[0] = frame->pts[i].track_id;
        p[1] = 0;
        put_le16(p + 2, frame->pts[i].x);
        put_le16(p + 4, frame->pts[i].y);
    }

    udp_send_raw_locked(pkt, 8U + (size_t)cnt * 6U);
    xSemaphoreGive(s_tx_mutex);
}

void nav_touch_tx_send_release(void)
{
    if (!s_tx_mutex) {
        return;
    }
    xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    send_terminal_locked(0);
    xSemaphoreGive(s_tx_mutex);
}

void nav_touch_tx_send_cancel(void)
{
    if (!s_tx_mutex) {
        return;
    }
    xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    send_terminal_locked(NAV_TOUCH_FLAG_CANCEL);
    xSemaphoreGive(s_tx_mutex);
}

void nav_touch_tx_tick(void)
{
    if (!s_tx_mutex) {
        return;
    }
    xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    if (s_retx_remaining > 0) {
        int64_t now_us = esp_timer_get_time();
        if (now_us >= s_retx_next_us) {
            udp_send_raw_locked(s_retx_pkt, sizeof(s_retx_pkt));
            s_retx_remaining--;
            s_retx_next_us = now_us + NAV_TOUCH_RETX_INTERVAL_US;
        }
    }
    xSemaphoreGive(s_tx_mutex);
}

bool nav_touch_tx_has_pending(void)
{
    if (!s_tx_mutex) {
        return false;
    }
    xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    bool pending = (s_retx_remaining > 0);
    xSemaphoreGive(s_tx_mutex);
    return pending;
}
