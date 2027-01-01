#include "nav_wifi.h"

#include <stdatomic.h>
#include <string.h>
#include "esp_check.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"
#include "lwip/ip4_addr.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "nav_wifi";

#define NAV_WIFI_NVS_NAMESPACE      "nav_wifi"
#define NAV_WIFI_RECONNECT_MIN_MS   1000U
#define NAV_WIFI_RECONNECT_MAX_MS   10000U

static atomic_bool s_connected = false;
static atomic_uint_fast32_t s_gw_ip_be = 0;
static atomic_bool s_has_ssid = false;
static uint32_t s_backoff_ms = NAV_WIFI_RECONNECT_MIN_MS;
static TimerHandle_t s_reconnect_timer = NULL;

static void reconnect_timer_cb(TimerHandle_t timer)
{
    (void)timer;
    if (atomic_load(&s_has_ssid) && !atomic_load(&s_connected)) {
        ESP_LOGI(TAG, "Reconnecting to smartphone hotspot...");
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "esp_wifi_connect() returned %s", esp_err_to_name(err));
        }
    }
}

static void schedule_reconnect(void)
{
    if (!s_reconnect_timer || !atomic_load(&s_has_ssid)) {
        return;
    }
    uint32_t delay_ms = s_backoff_ms;
    s_backoff_ms = (s_backoff_ms < NAV_WIFI_RECONNECT_MAX_MS)
                       ? (s_backoff_ms * 2U)
                       : NAV_WIFI_RECONNECT_MAX_MS;
    if (s_backoff_ms > NAV_WIFI_RECONNECT_MAX_MS) {
        s_backoff_ms = NAV_WIFI_RECONNECT_MAX_MS;
    }
    xTimerChangePeriod(s_reconnect_timer, pdMS_TO_TICKS(delay_ms), 0);
    xTimerStart(s_reconnect_timer, 0);
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base == WIFI_EVENT) {
        switch (event_id) {
        case WIFI_EVENT_STA_START:
            if (atomic_load(&s_has_ssid)) {
                ESP_LOGI(TAG, "Wi-Fi STA started; connecting to hotspot...");
                esp_wifi_connect();
            }
            break;
        case WIFI_EVENT_STA_DISCONNECTED: {
            const wifi_event_sta_disconnected_t *disc =
                (const wifi_event_sta_disconnected_t *)event_data;
            atomic_store(&s_connected, false);
            atomic_store(&s_gw_ip_be, 0);
            ESP_LOGW(TAG, "Hotspot disconnected (reason=%u); retry in %u ms",
                     disc ? (unsigned)disc->reason : 0U, (unsigned)s_backoff_ms);
            schedule_reconnect();
            break;
        }
        default:
            break;
        }
    } else if (event_base == IP_EVENT) {
        if (event_id == IP_EVENT_STA_GOT_IP) {
            const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)event_data;
            uint32_t gw_be = ev->ip_info.gw.addr;
            atomic_store(&s_gw_ip_be, gw_be);
            atomic_store(&s_connected, gw_be != 0);
            s_backoff_ms = NAV_WIFI_RECONNECT_MIN_MS;

            wifi_ap_record_t ap_info = {0};
            int8_t rssi = 0;
            if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
                rssi = ap_info.rssi;
            }
            ESP_LOGI(TAG, "Connected! IP=" IPSTR " GW=" IPSTR " RSSI=%d dBm | free_internal=%u bytes",
                     IP2STR(&ev->ip_info.ip), IP2STR(&ev->ip_info.gw), (int)rssi,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        } else if (event_id == IP_EVENT_STA_LOST_IP) {
            atomic_store(&s_connected, false);
            atomic_store(&s_gw_ip_be, 0);
            ESP_LOGW(TAG, "Lost IP address from hotspot");
        }
    }
}

static void load_hotspot_credentials(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    memset(ssid, 0, ssid_len);
    memset(pass, 0, pass_len);

    bool loaded_nvs = false;
    nvs_handle_t nvs = 0;
    if (nvs_open(NAV_WIFI_NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        size_t s_len = ssid_len;
        if (nvs_get_str(nvs, "ssid", ssid, &s_len) == ESP_OK && ssid[0] != '\0') {
            size_t p_len = pass_len;
            (void)nvs_get_str(nvs, "pass", pass, &p_len);
            loaded_nvs = true;
            ESP_LOGI(TAG, "Loaded hotspot SSID '%s' from NVS", ssid);
        }
        nvs_close(nvs);
    }

    if (!loaded_nvs) {
        size_t s_copy = strnlen(CONFIG_NAV_WIFI_SSID, ssid_len - 1U);
        memcpy(ssid, CONFIG_NAV_WIFI_SSID, s_copy);
        ssid[s_copy] = '\0';
        size_t p_copy = strnlen(CONFIG_NAV_WIFI_PASSWORD, pass_len - 1U);
        memcpy(pass, CONFIG_NAV_WIFI_PASSWORD, p_copy);
        pass[p_copy] = '\0';
        if (ssid[0] != '\0') {
            ESP_LOGI(TAG, "Using compile-time Kconfig hotspot SSID '%s'", ssid);
        }
    }
}

esp_err_t nav_wifi_start(void)
{
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init failed: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_event_loop_create_default failed: %s", esp_err_to_name(err));
        return err;
    }

    esp_netif_t *sta_netif = esp_netif_create_default_wifi_sta();
    ESP_RETURN_ON_FALSE(sta_netif != NULL, ESP_ERR_NO_MEM, TAG, "create default wifi sta failed");

    s_reconnect_timer = xTimerCreate("nav_wifi_reconn", pdMS_TO_TICKS(NAV_WIFI_RECONNECT_MIN_MS),
                                     pdFALSE, NULL, reconnect_timer_cb);
    ESP_RETURN_ON_FALSE(s_reconnect_timer != NULL, ESP_ERR_NO_MEM, TAG, "create reconnect timer failed");

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "esp_wifi_init failed (check ESP32-C6 slave firmware)");

    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(
                            WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL),
                        TAG, "register WIFI_EVENT failed");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(
                            IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL),
                        TAG, "register IP_EVENT_STA_GOT_IP failed");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(
                            IP_EVENT, IP_EVENT_STA_LOST_IP, &wifi_event_handler, NULL, NULL),
                        TAG, "register IP_EVENT_STA_LOST_IP failed");

    char ssid[33] = {0};
    char pass[65] = {0};
    load_hotspot_credentials(ssid, sizeof(ssid), pass, sizeof(pass));

    wifi_config_t wifi_cfg = {0};
    if (ssid[0] != '\0') {
        size_t s_copy = strnlen(ssid, sizeof(wifi_cfg.sta.ssid) - 1U);
        memcpy(wifi_cfg.sta.ssid, ssid, s_copy);
        wifi_cfg.sta.ssid[s_copy] = '\0';
        size_t p_copy = strnlen(pass, sizeof(wifi_cfg.sta.password) - 1U);
        memcpy(wifi_cfg.sta.password, pass, p_copy);
        wifi_cfg.sta.password[p_copy] = '\0';
        wifi_cfg.sta.threshold.authmode = (pass[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        wifi_cfg.sta.pmf_cfg.capable = true;
        wifi_cfg.sta.pmf_cfg.required = false;
        atomic_store(&s_has_ssid, true);
    } else {
        atomic_store(&s_has_ssid, false);
        ESP_LOGW(TAG, "NAV_WIFI_SSID is empty; set via menuconfig or NVS '%s' to auto-connect",
                 NAV_WIFI_NVS_NAMESPACE);
    }

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "esp_wifi_set_mode failed");
    if (atomic_load(&s_has_ssid)) {
        ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg), TAG, "esp_wifi_set_config failed");
    }
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start failed");

    /* Disable Wi-Fi modem power save to prevent 100-300ms latency spikes during pan/pinch */
    err = esp_wifi_set_ps(WIFI_PS_NONE);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_ps(WIFI_PS_NONE) returned %s", esp_err_to_name(err));
    }

    /* Limit ESP32-C6 max TX power to curb RF burst current spikes on automotive 5V rails */
    err = esp_wifi_set_max_tx_power((int8_t)CONFIG_NAV_WIFI_MAX_TX_POWER_QDBM);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_max_tx_power(%d) returned %s",
                 CONFIG_NAV_WIFI_MAX_TX_POWER_QDBM, esp_err_to_name(err));
    } else {
        int8_t actual_qdbm = 0;
        if (esp_wifi_get_max_tx_power(&actual_qdbm) == ESP_OK) {
            ESP_LOGI(TAG, "Wi-Fi max TX power set: req=%d (%.2f dBm), actual=%d (%.2f dBm)",
                     CONFIG_NAV_WIFI_MAX_TX_POWER_QDBM,
                     (float)CONFIG_NAV_WIFI_MAX_TX_POWER_QDBM * 0.25f,
                     (int)actual_qdbm, (float)actual_qdbm * 0.25f);
        } else {
            ESP_LOGI(TAG, "Wi-Fi max TX power set: req=%d (%.2f dBm)",
                     CONFIG_NAV_WIFI_MAX_TX_POWER_QDBM,
                     (float)CONFIG_NAV_WIFI_MAX_TX_POWER_QDBM * 0.25f);
        }
    }

    return ESP_OK;
}

bool nav_wifi_is_connected(void)
{
    return atomic_load(&s_connected);
}

bool nav_wifi_get_gateway_ip(uint32_t *out_ip_be)
{
    if (!atomic_load(&s_connected)) {
        return false;
    }
    uint32_t ip = (uint32_t)atomic_load(&s_gw_ip_be);
    if (ip == 0) {
        return false;
    }
    if (out_ip_be) {
        *out_ip_be = ip;
    }
    return true;
}
