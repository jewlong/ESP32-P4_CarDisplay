#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize ESP32-C6 Wi-Fi STA (via esp_hosted / esp_wifi_remote) and
 *        auto-connect to the configured smartphone Mobile Hotspot.
 *        Reads credentials from NVS namespace "nav_wifi" ("ssid"/"pass") first,
 *        falling back to CONFIG_NAV_WIFI_SSID / CONFIG_NAV_WIFI_PASSWORD.
 *        Non-fatal when SSID is empty (stays idle without reconnect loop).
 */
esp_err_t nav_wifi_start(void);

/**
 * @brief Returns true when Wi-Fi STA has an IP address from the smartphone hotspot.
 */
bool nav_wifi_is_connected(void);

/**
 * @brief Get the smartphone hotspot gateway IPv4 address (network byte order / big-endian).
 *
 * @param[out] out_ip_be  Gateway IPv4 address in network byte order (suitable for sin_addr.s_addr)
 * @return true if connected and gateway IP is valid (non-zero), false otherwise.
 */
bool nav_wifi_get_gateway_ip(uint32_t *out_ip_be);

#ifdef __cplusplus
}
#endif
