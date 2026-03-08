/**
 * @file wifi.h
 * @brief WiFi management module with automatic reconnection.
 *
 * This module encapsulates everything related to the WiFi connection:
 *   - Initial connection with retries and exponential backoff
 *   - Automatic reconnection on link loss
 *   - DHCP startup after each (re)connection
 *   - Network state signaling via k_event
 *
 * k_event PATTERN (KEY CONCEPT):
 * ──────────────────────────────
 *   k_event is an atomic flag bitmap. Each bit represents a state:
 *     BIT(0) = WIFI_CONNECTED
 *     BIT(1) = IPV4_READY
 *
 *   Advantages:
 *     - A single object instead of spinlock + semaphores
 *     - No helper functions needed — k_event_post/wait are sufficient
 *     - Allows waiting for MULTIPLE conditions simultaneously
 *     - Thread-safe by design (managed by the kernel)
 *
 * USAGE FROM OTHER MODULES:
 * ─────────────────────────
 *   // Wait until WiFi + IP are ready (blocking):
 *   wifi_wait_ready(K_FOREVER);
 *
 *   // Check if the network is ready (non-blocking):
 *   if (wifi_is_ready()) { ... }
 */

#ifndef WIFI_H
#define WIFI_H

#include <zephyr/kernel.h>
#include <stdbool.h>

/* ── Network event flags ──────────────────────────────────────────────── */

/** WiFi layer (L2) associated with the AP. */
#define NET_EVT_WIFI_CONNECTED  BIT(0)

/** DHCP assigned an IPv4 address (L3 ready). */
#define NET_EVT_IPV4_READY      BIT(1)

/** Combined mask: network fully operational. */
#define NET_EVT_READY           (NET_EVT_WIFI_CONNECTED | NET_EVT_IPV4_READY)

/**
 * @brief Global network state event.
 *
 * Published by the WiFi/IPv4 callbacks in wifi.c.
 * Consumed by ddns.c to know when HTTP requests can be made.
 */
extern struct k_event net_events;

/**
 * @brief Initialize the WiFi module and start the connection thread.
 *
 * Must be called once from main(). Registers the network event
 * callbacks and the wifi_thread starts connecting.
 */
void wifi_init(void);

/**
 * @brief Check if the network is fully ready (WiFi + IPv4).
 *
 * Non-blocking. Useful for quick checks before attempting network
 * operations.
 *
 * @retval true   WiFi connected AND IPv4 address assigned.
 * @retval false   One or both conditions are not met.
 */
bool wifi_is_ready(void);

/**
 * @brief Wait until the network is fully ready.
 *
 * Blocking. The calling thread is suspended until WiFi + IPv4
 * are available, or until the timeout expires.
 *
 * @param timeout  Maximum wait time (K_FOREVER for indefinite).
 *
 * @retval 0         Network ready.
 * @retval -EAGAIN   Timeout expired without the network being ready.
 */
int wifi_wait_ready(k_timeout_t timeout);

#endif /* WIFI_H */
