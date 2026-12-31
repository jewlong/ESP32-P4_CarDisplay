#pragma once

#include <stdbool.h>
#include "bsp_display.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize non-blocking UDP multi-touch snapshot sender (Port CONFIG_NAV_TOUCH_UDP_PORT).
 */
esp_err_t nav_touch_tx_init(void);

/**
 * @brief Send an active multi-touch snapshot (1..5 points with GT911 track_id) via UDP.
 *        Preempts any pending release retransmission burst.
 */
void nav_touch_tx_send_frame(const bsp_touch_frame_t *frame);

/**
 * @brief Send a finger-release snapshot (count=0) immediately and arm 2 retransmits (10ms spacing).
 */
void nav_touch_tx_send_release(void);

/**
 * @brief Send a FLAG_CANCEL snapshot immediately and arm 2 retransmits (10ms spacing).
 *        Thread-safe (callable from Core 0 gesture task or Core 1 timeout exit).
 */
void nav_touch_tx_send_cancel(void);

/**
 * @brief Drive pending non-blocking release/cancel retransmits; call every vehicle_hooks loop.
 */
void nav_touch_tx_tick(void);

/**
 * @brief Returns true if release/cancel retransmissions are still pending (keeps 10ms poll cadence).
 */
bool nav_touch_tx_has_pending(void);

#ifdef __cplusplus
}
#endif
