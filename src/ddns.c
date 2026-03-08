/**
 * @file ddns.c
 * @brief DuckDNS update module implementation.
 *
 * EXECUTION FLOW:
 * ────────────────
 *   1. ddns_init() schedules the first k_work_delayable.
 *   2. When the timer expires, ddns_work_handler() runs on the
 *      system workqueue.
 *   3. If the network is not ready → reschedule and return.
 *   4. If the network is ready:
 *      a) Fetch public IP from api.ipify.org
 *      b) If changed from the last known IP → update DuckDNS
 *      c) Reschedule the next check
 *   5. Goto 2.
 *
 * ERROR HANDLING:
 * ───────────────
 *   - If api.ipify.org or DuckDNS fail, a consecutive failure counter
 *     is incremented and exponential backoff is applied.
 *   - On success, the counter resets and the normal interval is used.
 */

/* ── Includes ────────────────────────────────────────────────────────────── */

#include "ddns.h"
#include "http.h"
#include "wifi.h"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/socket.h>

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/* ── Log module ──────────────────────────────────────────────────────────── */

LOG_MODULE_REGISTER(ddns, CONFIG_DDNS_LOG_LEVEL);

/* ── Constants ───────────────────────────────────────────────────────────── */

/** Buffer size for HTTP responses. */
#define HTTP_RESP_BUF_SIZE  512U

/** Maximum size of an IPv4 address as a string ("255.255.255.255\0"). */
#define IPV4_STR_LEN        16U

/* ── Module state ────────────────────────────────────────────────────────── */

/** Last known public IP. Compared with the new one to detect changes. */
static char s_last_ip[IPV4_STR_LEN];

/** Consecutive failure counter (for exponential backoff). */
static unsigned int s_failures;

/** The delayable work that is rescheduled periodically. */
static struct k_work_delayable s_ddns_work;

/* ── Helpers ─────────────────────────────────────────────────────────────── */

/**
 * @brief Validate that a string is a correct IPv4 address.
 */
static bool is_valid_ipv4(const char *s)
{
    struct in_addr tmp;
    return zsock_inet_pton(AF_INET, s, &tmp) == 1;
}

/**
 * @brief Check if a string contains "OK" (case-insensitive).
 *
 * DuckDNS responds "OK" if the update was successful, "KO" if not.
 */
static bool response_contains_ok(const char *s)
{
    if (!s) {
        return false;
    }
    for (; *s != '\0'; s++) {
        if ((*s == 'O' || *s == 'o') && (s[1] == 'K' || s[1] == 'k')) {
            return true;
        }
    }
    return false;
}

/**
 * @brief Calculate a bounded exponential backoff delay.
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

/* ── Business logic ──────────────────────────────────────────────────────── */

/**
 * @brief Fetch the device's public IP via api.ipify.org.
 *
 * api.ipify.org returns the public IP as plain text in the HTTP body.
 *
 * @param out_ip  Output buffer (minimum IPV4_STR_LEN bytes).
 * @param ip_len  Buffer size.
 * @return 0 on success, negative on error.
 */
static int fetch_public_ip(char *out_ip, size_t ip_len)
{
    char        resp_buf[HTTP_RESP_BUF_SIZE];
    const char *body;
    char        candidate[IPV4_STR_LEN];
    int         ret;

    ret = http_get("api.ipify.org", "/", resp_buf, sizeof(resp_buf),
                   CONFIG_DDNS_SOCKET_RECV_TIMEOUT_MS);
    if (ret != 0) {
        LOG_WRN("Could not reach api.ipify.org (err %d)", ret);
        return ret;
    }

    body = http_find_body(resp_buf);
    if (!body || body[0] == '\0') {
        LOG_WRN("api.ipify.org returned unexpected response");
        return -EPROTO;
    }

    strncpy(candidate, body, sizeof(candidate) - 1);
    candidate[sizeof(candidate) - 1] = '\0';
    http_trim_right(candidate);

    if (!is_valid_ipv4(candidate)) {
        LOG_WRN("api.ipify.org returned invalid IP: '%s'", candidate);
        return -EPROTO;
    }

    strncpy(out_ip, candidate, ip_len - 1);
    out_ip[ip_len - 1] = '\0';

    LOG_INF("Public IP: %s", out_ip);
    return 0;
}

/**
 * @brief Send an IP update to DuckDNS.
 *
 * DuckDNS exposes a simple HTTP API:
 *   GET /update?domains=DOMAIN&token=TOKEN&ip=IP
 *
 * Responds "OK" if the update was accepted.
 *
 * @param new_ip  IP to register on DuckDNS.
 * @return 0 if DuckDNS accepted, negative if rejected or error.
 */
static int update_duckdns(const char *new_ip)
{
    char        resp_buf[HTTP_RESP_BUF_SIZE];
    char        path[320];
    const char *body;
    int         ret;
    int         path_len;

    path_len = snprintf(path, sizeof(path),
                        "/update?domains=%s&token=%s&ip=%s",
                        CONFIG_DDNS_DOMAIN, CONFIG_DDNS_TOKEN, new_ip);
    if (path_len < 0 || (size_t)path_len >= sizeof(path)) {
        LOG_ERR("DuckDNS path too long (%d >= %zu)",
                path_len, sizeof(path));
        return -ENOMEM;
    }

    LOG_INF("Updating DuckDNS for '%s'...", CONFIG_DDNS_DOMAIN);
    LOG_DBG("DuckDNS path: %s", path);

    ret = http_get("www.duckdns.org", path, resp_buf, sizeof(resp_buf),
                   CONFIG_DDNS_SOCKET_RECV_TIMEOUT_MS);
    if (ret != 0) {
        LOG_WRN("Could not reach www.duckdns.org (err %d)", ret);
        return ret;
    }

    LOG_DBG("DuckDNS raw response:\n%s", resp_buf);

    body = http_find_body(resp_buf);

    if (response_contains_ok(body ? body : resp_buf)) {
        LOG_INF("DuckDNS accepted the update (OK)");
        return 0;
    }

    LOG_WRN("DuckDNS rejected update. Body: %s",
            body ? body : "(no body)");
    return -EPROTO;
}

/* ── Work handler (the heart of the module) ──────────────────────────────── */

/**
 * @brief k_work_delayable handler — runs periodically.
 */
static void ddns_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);

    char     current_ip[IPV4_STR_LEN] = {0};
    int      ret;
    uint32_t next_delay_sec;

    /* ── Step 1: Check that the network is ready ──────────────────────── */
    if (!wifi_is_ready()) {
        LOG_INF("Network not ready, will retry in %d seconds",
                CONFIG_DDNS_CHECK_INTERVAL_SEC);
        k_work_reschedule(&s_ddns_work,
                          K_SECONDS(CONFIG_DDNS_CHECK_INTERVAL_SEC));
        return;
    }

    /* ── Step 2: Fetch public IP ──────────────────────────────────────── */
    ret = fetch_public_ip(current_ip, sizeof(current_ip));
    if (ret != 0) {
        s_failures++;
        next_delay_sec = backoff_sec(s_failures,
                                     CONFIG_DDNS_CHECK_INTERVAL_SEC,
                                     CONFIG_DDNS_BACKOFF_MAX_SEC);
        LOG_WRN("IP fetch failed (err %d), retry in %us", ret,
                next_delay_sec);
        k_work_reschedule(&s_ddns_work, K_SECONDS(next_delay_sec));
        return;
    }

    /* ── Step 3: Check if it changed ──────────────────────────────────── */
    if (strcmp(current_ip, s_last_ip) == 0) {
        LOG_INF("Public IP unchanged (%s)", current_ip);
        s_failures = 0;
        k_work_reschedule(&s_ddns_work,
                          K_SECONDS(CONFIG_DDNS_CHECK_INTERVAL_SEC));
        return;
    }

    /* ── Step 4: Update DuckDNS ───────────────────────────────────────── */
    LOG_INF("IP changed: '%s' -> '%s'",
            s_last_ip[0] ? s_last_ip : "(none)", current_ip);

    ret = update_duckdns(current_ip);
    if (ret == 0) {
        strncpy(s_last_ip, current_ip, sizeof(s_last_ip) - 1);
        s_last_ip[sizeof(s_last_ip) - 1] = '\0';
        s_failures = 0;
        next_delay_sec = CONFIG_DDNS_CHECK_INTERVAL_SEC;
    } else {
        s_failures++;
        next_delay_sec = backoff_sec(s_failures,
                                     CONFIG_DDNS_CHECK_INTERVAL_SEC,
                                     CONFIG_DDNS_BACKOFF_MAX_SEC);
        LOG_WRN("DuckDNS update failed (err %d), retry in %us",
                ret, next_delay_sec);
    }

    /* ── Step 5: Reschedule the next check ────────────────────────────── */
    k_work_reschedule(&s_ddns_work, K_SECONDS(next_delay_sec));
}

/* ── Public API ──────────────────────────────────────────────────────────── */

void ddns_init(void)
{
    k_work_init_delayable(&s_ddns_work, ddns_work_handler);

    /* Schedule the first execution after 5 seconds.
     * Gives WiFi + DHCP time to complete before the first attempt. */
    k_work_schedule(&s_ddns_work, K_SECONDS(5));

    LOG_INF("DDNS module initialized — first check in 5 seconds");
}
