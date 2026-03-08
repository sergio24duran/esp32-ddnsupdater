/**
 * @file wifi.c
 * @brief WiFi management module implementation.
 *
 * WiFi THREAD ARCHITECTURE:
 * ─────────────────────────
 *   The wifi_thread has two phases:
 *
 *   Phase 1 — Initial connection:
 *     Attempts to connect to the AP with exponential backoff.
 *     Once connected, starts DHCP.
 *
 *   Phase 2 — Reconnection monitor:
 *     Waits indefinitely for a disconnection event.
 *     When one occurs, goes back to Phase 1 logic.
 *
 * CALLBACKS vs THREAD:
 * ────────────────────
 *   The callbacks (on_wifi_event, on_ipv4_event) run in the context of
 *   Zephyr's net_mgmt thread — NOT in our wifi_thread. That is why we
 *   use k_event to communicate: callbacks do post(), and wifi_thread
 *   does wait().
 *
 * EXPONENTIAL BACKOFF:
 * ────────────────────
 *   Instead of retrying every 5 seconds:
 *     Attempt 1: wait 5s
 *     Attempt 2: wait 10s
 *     Attempt 3: wait 20s
 *     Attempt 4: wait 40s
 *     Attempt 5+: wait 60s (cap)
 *
 *   This avoids flooding the AP with connection requests when there is
 *   a persistent issue (e.g., router rebooting).
 */

/* ── Includes ────────────────────────────────────────────────────────────── */

#include "wifi.h"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/dhcpv4.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/wifi_mgmt.h>

#include <errno.h>

/* ── Log module ──────────────────────────────────────────────────────────── */

LOG_MODULE_REGISTER(wifi, CONFIG_DDNS_LOG_LEVEL);

/* ── Global k_event ──────────────────────────────────────────────────────── */

K_EVENT_DEFINE(net_events);

/* ── Internal semaphores ─────────────────────────────────────────────────── */
/*
 * These semaphores are INTERNAL to the WiFi module (static). They are used
 * to synchronize wifi_thread with net_mgmt callbacks.
 *
 * - s_wifi_conn_sem:   signals that the connection result arrived
 * - s_wifi_reconn_sem: signals that a disconnection occurred
 */
static K_SEM_DEFINE(s_wifi_conn_sem, 0, 1);
static K_SEM_DEFINE(s_wifi_reconn_sem, 0, 1);

/* ── net_mgmt callbacks ──────────────────────────────────────────────────── */

static struct net_mgmt_event_callback s_wifi_cb;
static struct net_mgmt_event_callback s_ipv4_cb;

/**
 * @brief Callback for WiFi events (connect/disconnect).
 *
 * CONTEXT: Runs in Zephyr's net_mgmt thread, NOT in wifi_thread.
 * Therefore we only perform quick, thread-safe operations (k_event_post,
 * k_sem_give). No blocking, I/O, or long operations.
 */
static void on_wifi_event(struct net_mgmt_event_callback *cb,
                          uint64_t event, struct net_if *iface)
{
    ARG_UNUSED(cb);
    ARG_UNUSED(iface);

    switch (event) {
    case NET_EVENT_WIFI_CONNECT_RESULT:
        LOG_INF("WiFi connected to '%s'", CONFIG_DDNS_WIFI_SSID);
        k_event_post(&net_events, NET_EVT_WIFI_CONNECTED);
        k_sem_give(&s_wifi_conn_sem);
        break;

    case NET_EVENT_WIFI_DISCONNECT_RESULT:
        LOG_WRN("WiFi disconnected");
        /* Clear BOTH flags: losing WiFi means losing IP too. */
        k_event_set(&net_events, 0);
        k_sem_give(&s_wifi_reconn_sem);
        break;

    default:
        break;
    }
}

/**
 * @brief Callback for IPv4 events (address assigned by DHCP).
 *
 * Fires when DHCPv4 obtains a lease. Logs the assigned IP and
 * activates the NET_EVT_IPV4_READY flag.
 */
static void on_ipv4_event(struct net_mgmt_event_callback *cb,
                          uint64_t event, struct net_if *iface)
{
    ARG_UNUSED(cb);

    if (event != NET_EVENT_IPV4_ADDR_ADD) {
        return;
    }

    if (iface->config.ip.ipv4) {
        char addr_str[NET_IPV4_ADDR_LEN];
        const struct in_addr *addr =
            &iface->config.ip.ipv4->unicast[0].ipv4.address.in_addr;

        net_addr_ntop(AF_INET, addr, addr_str, sizeof(addr_str));
        LOG_INF("IPv4 address assigned: %s", addr_str);
    }

    /* Add the IPV4_READY flag without clearing WIFI_CONNECTED.
     * k_event_post ORs with existing flags. */
    k_event_post(&net_events, NET_EVT_IPV4_READY);
}

/* ── Exponential backoff ─────────────────────────────────────────────────── */

/**
 * @brief Calculate a bounded exponential backoff delay.
 *
 * @param failures  Number of consecutive failures (0 = no failure).
 * @param base_sec  Base delay in seconds.
 * @param max_sec   Maximum delay in seconds (cap).
 * @return Delay in seconds.
 */
static uint32_t backoff_sec(unsigned int failures, uint32_t base_sec,
                            uint32_t max_sec)
{
    if (failures == 0) {
        return base_sec;
    }

    uint32_t delay = base_sec;
    for (unsigned int i = 1; i < failures && delay < max_sec; i++) {
        delay *= 2;
    }

    return (delay > max_sec) ? max_sec : delay;
}

/* ── Connection logic ────────────────────────────────────────────────────── */

/**
 * @brief Attempt a WiFi connection and wait for the result.
 *
 * @param iface  Network interface to use.
 * @return 0 if connected, negative on failure or timeout.
 */
static int wifi_try_connect(struct net_if *iface)
{
    struct wifi_connect_req_params params = {
        .ssid        = (const uint8_t *)CONFIG_DDNS_WIFI_SSID,
        .ssid_length = sizeof(CONFIG_DDNS_WIFI_SSID) - 1,
        .psk         = (const uint8_t *)CONFIG_DDNS_WIFI_PASS,
        .psk_length  = sizeof(CONFIG_DDNS_WIFI_PASS) - 1,
        .security    = WIFI_SECURITY_TYPE_PSK,
        .channel     = WIFI_CHANNEL_ANY,
    };

    LOG_INF("Connecting to WiFi '%s'...", CONFIG_DDNS_WIFI_SSID);

    int ret = net_mgmt(NET_REQUEST_WIFI_CONNECT, iface,
                       &params, sizeof(params));
    if (ret == -EALREADY) {
        LOG_INF("WiFi already connected — skipping");
        return 0;
    }
    if (ret < 0) {
        LOG_ERR("WiFi connect request failed: %d", ret);
        return ret;
    }

    /* Wait for the on_wifi_event callback to signal the result */
    if (k_sem_take(&s_wifi_conn_sem,
                   K_SECONDS(CONFIG_DDNS_WIFI_CONNECT_TIMEOUT_SEC)) != 0) {
        LOG_WRN("WiFi connection timed out");
        return -ETIMEDOUT;
    }

    return 0;
}

/**
 * @brief Connection loop with retries and exponential backoff.
 *
 * Keeps trying to connect until successful. Waits with exponential
 * backoff between attempts to avoid flooding the AP.
 *
 * @param iface  Network interface.
 */
static void wifi_connect_loop(struct net_if *iface)
{
    unsigned int failures = 0;

    while (true) {
        if (wifi_try_connect(iface) == 0) {
            break;
        }

        failures++;
        uint32_t delay = backoff_sec(failures,
                                     CONFIG_DDNS_WIFI_RETRY_BASE_SEC,
                                     CONFIG_DDNS_WIFI_RETRY_MAX_SEC);
        LOG_INF("WiFi retry in %u seconds (attempt %u)", delay, failures);
        k_sleep(K_SECONDS(delay));
    }
}

/* ── WiFi thread ─────────────────────────────────────────────────────────── */

/** WiFi thread stack size (4 KB, reserved at compile time). */
#define WIFI_STACK_SIZE  4096

/** WiFi thread priority (7 = low cooperative). */
#define WIFI_PRIORITY    7

/**
 * @brief WiFi thread entry point.
 *
 * Phase 1: Connect to the AP + start DHCP.
 * Phase 2: Monitor disconnections and reconnect automatically.
 */
static void wifi_thread_fn(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    struct net_if *iface = net_if_get_default();

    /* ── Phase 1: Initial connection ──────────────────────────────────── */
    LOG_INF("WiFi thread started — attempting initial connection");
    wifi_connect_loop(iface);

#if defined(CONFIG_NET_DHCPV4)
    LOG_INF("Starting DHCPv4 client...");
    net_dhcpv4_start(iface);
#endif

    /* ── Phase 2: Reconnection monitor ────────────────────────────────── */
    /* Clear stale signals from the reconnection semaphore. */
    k_sem_reset(&s_wifi_reconn_sem);

    /* k_sem_take with K_FOREVER: thread SUSPENDS (no CPU usage)
     * until on_wifi_event posts s_wifi_reconn_sem. */
    while (true) {
        k_sem_take(&s_wifi_reconn_sem, K_FOREVER);

        LOG_WRN("WiFi lost — starting reconnection...");
        wifi_connect_loop(iface);

#if defined(CONFIG_NET_DHCPV4)
        LOG_INF("Restarting DHCPv4 after reconnection...");
        net_dhcpv4_start(iface);
#endif
    }
}

/* Static thread definition — starts automatically at boot */
K_THREAD_DEFINE(wifi_tid, WIFI_STACK_SIZE,
                wifi_thread_fn, NULL, NULL, NULL,
                WIFI_PRIORITY, 0, 0);

/* ── Public API ──────────────────────────────────────────────────────────── */

void wifi_init(void)
{
    net_mgmt_init_event_callback(&s_wifi_cb, on_wifi_event,
                                 NET_EVENT_WIFI_CONNECT_RESULT |
                                 NET_EVENT_WIFI_DISCONNECT_RESULT);
    net_mgmt_add_event_callback(&s_wifi_cb);

    net_mgmt_init_event_callback(&s_ipv4_cb, on_ipv4_event,
                                 NET_EVENT_IPV4_ADDR_ADD);
    net_mgmt_add_event_callback(&s_ipv4_cb);

    LOG_INF("WiFi module initialized — event callbacks registered");
}

bool wifi_is_ready(void)
{
    return k_event_wait(&net_events, NET_EVT_READY, false,
                        K_NO_WAIT) == NET_EVT_READY;
}

int wifi_wait_ready(k_timeout_t timeout)
{
    uint32_t result = k_event_wait(&net_events, NET_EVT_READY,
                                   false, timeout);
    return (result == NET_EVT_READY) ? 0 : -EAGAIN;
}
