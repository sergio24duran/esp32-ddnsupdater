/**
 * @file ddns.h
 * @brief DDNS update module using k_work_delayable.
 *
 * k_work_delayable PATTERN (KEY CONCEPT):
 * ────────────────────────────────────────
 *   Instead of using a dedicated thread with k_sleep() in an infinite
 *   loop (which permanently reserves stack memory), this module uses
 *   k_work_delayable on the system workqueue.
 *
 *   Advantages:
 *     - Does NOT reserve its own stack → uses the system workqueue stack
 *     - The work runs ONLY when scheduled, freeing resources when done
 *     - Lower RAM usage (important on microcontrollers)
 *     - Standard pattern in the Zephyr and Linux kernels
 *
 *   Caveat:
 *     - The handler runs on the system workqueue → it must NOT block for
 *       too long or it will block other pending works.
 *     - For long-running tasks, use a dedicated work queue.
 *
 * USAGE:
 * ──────
 *   ddns_init();   // Call once from main(). Schedules the first check.
 *                  // After that, it reschedules itself automatically.
 */

#ifndef DDNS_H
#define DDNS_H

/**
 * @brief Initialize the DDNS module and schedule the first check.
 *
 * Configures the k_work_delayable and schedules the first execution.
 * Subsequent executions are rescheduled automatically from the handler.
 *
 * Requirements:
 *   - wifi_init() must have been called first.
 *   - Credentials (CONFIG_DDNS_*) must be configured.
 */
void ddns_init(void);

#endif /* DDNS_H */
