/**
 * @file main.c
 * @brief Entry point for the esp32-ddnsupdater application.
 *
 * RESPONSIBILITIES OF main.c:
 * ────────────────────────────
 *   In a well-structured Zephyr project, main.c should:
 *     1. Initialize application modules
 *     2. Register global callbacks if needed
 *     3. Log the startup
 *     4. Return (or enter a loop if it has its own work)
 *
 *   main.c should NOT:
 *     - Contain business logic (that belongs in wifi.c, ddns.c, etc.)
 *     - Define helper functions that belong to a module
 *     - Grow beyond ~50 lines
 *
 * INITIALIZATION ORDER:
 * ─────────────────────
 *   1. wifi_init() — Registers network callbacks. The WiFi thread is
 *                    already running (created with K_THREAD_DEFINE,
 *                    so it starts before main()).
 *
 *   2. ddns_init() — Schedules the first DDNS check via k_work_delayable.
 *                    The work will wait until the network is ready.
 *
 *   3. return 0    — main() can return. Threads and works continue
 *                    running independently. The Zephyr kernel does not
 *                    stop when main() returns.
 *
 * THREAD/WORK DIAGRAM:
 * ─────────────────────
 *
 *   ┌────────────┐
 *   │  main()    │ → wifi_init() → ddns_init() → return 0
 *   └────────────┘
 *
 *   ┌─────────────────┐
 *   │  wifi_thread     │ → connect → DHCP → wait disconnect → reconnect
 *   │  (K_THREAD_DEF)  │   (lives forever, suspends with k_sem)
 *   └─────────────────┘
 *
 *   ┌──────────────────────┐
 *   │  system workqueue     │ → ddns_work_handler() every N seconds
 *   │  (k_work_delayable)   │   (no own thread, shares the system wq)
 *   └──────────────────────┘
 *
 *   ┌──────────────────────┐
 *   │  net_mgmt thread      │ → on_wifi_event() / on_ipv4_event()
 *   │  (Zephyr internal)    │   (async callbacks, not created by us)
 *   └──────────────────────┘
 *
 * REQUIRED CONFIGURATION:
 * ───────────────────────
 *   Before building, make sure you have a credentials.conf with:
 *     CONFIG_DDNS_WIFI_SSID="YourNetwork"
 *     CONFIG_DDNS_WIFI_PASS="YourPassword"
 *     CONFIG_DDNS_DOMAIN="yourhost.duckdns.org"
 *     CONFIG_DDNS_TOKEN="your-token-uuid"
 */

/* ── Includes ────────────────────────────────────────────────────────────── */

#include "wifi.h"
#include "ddns.h"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

/* ── Log module ──────────────────────────────────────────────────────────── */

LOG_MODULE_REGISTER(main, CONFIG_DDNS_LOG_LEVEL);

/* ── Entry point ─────────────────────────────────────────────────────────── */

/**
 * @brief Application entry point.
 *
 * In Zephyr, main() runs on the "main thread" with the priority and
 * stack size defined by CONFIG_MAIN_STACK_SIZE.
 *
 * After returning, the main thread terminates, but the kernel keeps
 * running with the other threads and works we have created.
 */
int main(void)
{
    LOG_INF("═══════════════════════════════════════════");
    LOG_INF("  DDNS Updater");
    LOG_INF("═══════════════════════════════════════════");
    LOG_INF("Domain: %s", CONFIG_DDNS_DOMAIN);
    LOG_INF("Check interval: %d seconds", CONFIG_DDNS_CHECK_INTERVAL_SEC);

    /* Step 1: Initialize WiFi module.
     * Registers net_mgmt callbacks. The wifi_thread is already running
     * (K_THREAD_DEFINE starts it before main).
     */
    wifi_init();

    /* Step 2: Initialize DDNS module.
     * Schedules the first k_work_delayable. If the network is not ready
     * when it fires, it simply reschedules itself.
     */
    ddns_init();

    LOG_INF("Initialization complete — main() exiting");
    LOG_INF("WiFi thread and DDNS work are running independently");

    /* Return 0. The main thread ends here, but:
     *   - wifi_thread keeps running (K_THREAD_DEFINE)
     *   - ddns_work fires periodically (k_work_delayable)
     *   - net_mgmt callbacks remain active
     *
     * The Zephyr kernel keeps everything alive as long as there are
     * active threads.
     */
    return 0;
}
