# ESP32 DDNS Updater — Zephyr RTOS

Dynamic DNS (DDNS) update client for [DuckDNS](https://www.duckdns.org), running on Zephyr RTOS on an ESP32. Detects changes in the device's public IP and automatically updates the DNS record on DuckDNS.

## Table of Contents

- [Overview](#overview)
- [Architecture](#architecture)
- [Project Structure](#project-structure)
- [Prerequisites](#prerequisites)
- [Configuration](#configuration)
- [Building](#building)
- [Flashing](#flashing)
- [Monitoring](#monitoring)
- [Kconfig Options](#kconfig-options)
- [Module Details](#module-details)
- [Flow Diagrams](#flow-diagrams)
- [Error Handling and Backoff](#error-handling-and-backoff)

---

## Overview

The firmware autonomously performs the following tasks:

1. **Connects to WiFi** with retries and exponential backoff.
2. **Obtains a local IP** via DHCPv4.
3. **Queries the public IP** of the device through `api.ipify.org`.
4. **Compares** the current public IP with the last known one.
5. **Updates DuckDNS** only if the IP changed, avoiding unnecessary traffic.
6. **Repeats** the cycle periodically (configurable, default every 60 seconds).
7. **Reconnects automatically** if the WiFi connection is lost.

Once flashed and powered, the device keeps the DuckDNS domain pointing to its current public IP without any human intervention.

---

## Architecture

The application uses three Zephyr concurrency mechanisms:

```
┌────────────┐
│  main()    │ → wifi_init() → ddns_init() → return 0
└────────────┘

┌─────────────────┐
│  wifi_thread     │ → connect → DHCP → wait disconnect → reconnect
│  (K_THREAD_DEF)  │   (lives forever, suspends with k_sem)
└─────────────────┘

┌──────────────────────┐
│  system workqueue     │ → ddns_work_handler() every N seconds
│  (k_work_delayable)   │   (no own thread, shares the system wq)
└──────────────────────┘

┌──────────────────────┐
│  net_mgmt thread      │ → on_wifi_event() / on_ipv4_event()
│  (Zephyr internal)    │   (async callbacks, not created by us)
└──────────────────────┘
```

### Inter-thread Communication

A global `k_event` (`net_events`) is used as an atomic flag bitmap:

| Bit    | Flag                    | Meaning                              |
|--------|-------------------------|--------------------------------------|
| BIT(0) | `NET_EVT_WIFI_CONNECTED`| WiFi layer (L2) associated with AP   |
| BIT(1) | `NET_EVT_IPV4_READY`    | DHCP assigned an IPv4 address (L3)   |

Both flags must be active for the network to be operational (`NET_EVT_READY`). The `net_mgmt` callbacks publish the flags, and the DDNS module checks them before each HTTP request.

---

## Project Structure

```
esp32-ddnsupdater/
├── CMakeLists.txt          # Build system — source list and includes
├── Kconfig                 # Declaration of all CONFIG_DDNS_* options
├── prj.conf                # Base config (networking, logging, WiFi)
├── overlay-debug.conf      # Overlay for development (DBG logs, short interval)
├── credentials.conf        # WiFi and DuckDNS credentials (GITIGNORED)
├── credentials.conf.example# Template for credentials
├── boards/
│   └── esp_wrover_kit.conf # Board-specific config for ESP-WROVER-KIT
├── inc/                    # Public headers
│   ├── wifi.h              # WiFi API: wifi_init(), wifi_is_ready(), flags
│   ├── http.h              # HTTP API: http_get(), http_find_body()
│   └── ddns.h              # DDNS API: ddns_init()
└── src/                    # Implementations
    ├── main.c              # Entry point — initializes modules and returns
    ├── wifi.c              # WiFi thread, net_mgmt callbacks, DHCP
    ├── http.c              # HTTP/1.0 client with BSD sockets
    └── ddns.c              # DDNS logic: query IP, update DuckDNS
```

---

## Prerequisites

- **Zephyr RTOS** (v4.x) with a configured workspace.
- **West** (v0.14+) as the meta-build tool.
- **Zephyr SDK** (v0.17+) with the `xtensa-espressif_esp32` toolchain.
- **Supported board**: `esp_wrover_kit/esp32/procpu` (or any other ESP32 with WiFi).
- **DuckDNS account** with a domain and token configured at [duckdns.org](https://www.duckdns.org).

---

## Configuration

### 1. Create `credentials.conf`

This file contains secrets and **must not be committed** to the repository (it is already in `.gitignore`).

```ini
# credentials.conf — WiFi and DuckDNS credentials
CONFIG_DDNS_WIFI_SSID="YourWiFiNetwork"
CONFIG_DDNS_WIFI_PASS="YourWPA2Password"
CONFIG_DDNS_DOMAIN="yourhost.duckdns.org"
CONFIG_DDNS_TOKEN="xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx"
```

### 2. Review `prj.conf`

The base configuration is ready to use. Parameters you may want to adjust:

| Option                           | Default | Description                         |
|----------------------------------|---------|-------------------------------------|
| `CONFIG_DDNS_CHECK_INTERVAL_SEC` | 60      | Seconds between IP checks           |
| `CONFIG_DDNS_LOG_LEVEL`          | 3 (INF) | Log level for the app modules       |

---

## Building

All examples below assume you are running from the project root directory (where `CMakeLists.txt` is located). Adjust paths if building from elsewhere.

### Basic build (production)

```bash
west build -p -b esp_wrover_kit/esp32/procpu . \
  --build-dir build \
  -- -DEXTRA_CONF_FILE="credentials.conf"
```

### Build with debug overlay

Enables `DBG` logs in all modules and reduces the check interval to 10 seconds:

```bash
west build -p -b esp_wrover_kit/esp32/procpu . \
  --build-dir build \
  -- -DOVERLAY_CONFIG="overlay-debug.conf" \
     -DEXTRA_CONF_FILE="credentials.conf"
```

### Building from an external directory

If you are building from outside the project directory (e.g., from a Zephyr workspace root), specify the full source path:

```bash
west build -p -b esp_wrover_kit/esp32/procpu /path/to/esp32-ddnsupdater \
  --build-dir /path/to/esp32-ddnsupdater/build \
  -- -DEXTRA_CONF_FILE="credentials.conf"
```

### Override individual options from CLI

Any Kconfig option can be overridden without editing files:

```bash
west build -p -b esp_wrover_kit/esp32/procpu . \
  --build-dir build \
  -- -DEXTRA_CONF_FILE="credentials.conf" \
     -DCONFIG_DDNS_CHECK_INTERVAL_SEC=30 \
     -DCONFIG_DDNS_LOG_LEVEL=4
```

### Applying `.conf` files at build time

Zephyr supports several mechanisms to apply configuration overlays:

| Mechanism | Flag | When to use |
|-----------|------|-------------|
| **EXTRA_CONF_FILE** | `-- -DEXTRA_CONF_FILE="file.conf"` | Additional `.conf` files merged on top of `prj.conf`. Use for credentials or feature toggles. Multiple files can be separated with `;`. |
| **OVERLAY_CONFIG** | `-- -DOVERLAY_CONFIG="overlay.conf"` | Same as EXTRA_CONF_FILE but conventionally used for debug/feature overlays. Also supports `;`-separated lists. |
| **Direct -D flags** | `-- -DCONFIG_XXX=value` | Override a single Kconfig symbol directly from the command line. Highest priority. |
| **boards/ directory** | Automatic | Files in `boards/` matching the board name are applied automatically (e.g., `boards/esp_wrover_kit.conf` for `-b esp_wrover_kit/esp32/procpu`). |

**Priority order** (lowest to highest):

```
Kconfig defaults  <  prj.conf  <  boards/<board>.conf  <  OVERLAY_CONFIG / EXTRA_CONF_FILE  <  CLI -D flags
```

### Interactive menuconfig

To explore and modify all options graphically:

```bash
west build -t menuconfig --build-dir build
```

Application options are under the **"DDNS Updater"** menu.

---

## Flashing

Flash the built firmware to the ESP32:

```bash
west flash --build-dir build --esp-device /dev/ttyUSB0
```

If `--esp-device` is omitted, West will try to auto-detect the serial port. Specify it explicitly if you have multiple USB-serial devices connected.

---

## Monitoring

View real-time UART logs from the ESP32:

```bash
west espressif monitor -p /dev/ttyUSB0
```

Press `Ctrl+]` to exit the monitor.

### Typical production output (`LOG_LEVEL=3`, INF)

```
[00:00:00.100] <inf> main: ═══════════════════════════════════════════
[00:00:00.100] <inf> main:   DDNS Updater
[00:00:00.100] <inf> main: ═══════════════════════════════════════════
[00:00:00.100] <inf> main: Domain: myhost.duckdns.org
[00:00:00.100] <inf> main: Check interval: 60 seconds
[00:00:00.100] <inf> wifi: WiFi module initialized — event callbacks registered
[00:00:00.100] <inf> ddns: DDNS module initialized — first check in 5 seconds
[00:00:00.100] <inf> main: Initialization complete — main() exiting
[00:00:00.200] <inf> wifi: WiFi thread started — attempting initial connection
[00:00:00.200] <inf> wifi: Connecting to WiFi 'MyNetwork'...
[00:00:03.500] <inf> wifi: WiFi connected to 'MyNetwork'
[00:00:03.500] <inf> wifi: Starting DHCPv4 client...
[00:00:04.200] <inf> wifi: IPv4 address assigned: 192.168.1.42
[00:00:05.000] <inf> ddns: Public IP: 203.0.113.10
[00:00:05.000] <inf> ddns: IP changed: '(none)' -> '203.0.113.10'
[00:00:05.500] <inf> ddns: Updating DuckDNS for 'myhost.duckdns.org'...
[00:00:06.000] <inf> ddns: DuckDNS accepted the update (OK)
[00:01:06.000] <inf> ddns: Public IP unchanged (203.0.113.10)
```

---

## Kconfig Options

All options are declared in the `Kconfig` file and accessible via `menuconfig`, `.conf` files, or CLI.

### Credentials

| Option               | Type   | Default | Description                              |
|----------------------|--------|---------|------------------------------------------|
| `DDNS_WIFI_SSID`     | string | `""`    | 2.4 GHz WiFi network SSID               |
| `DDNS_WIFI_PASS`     | string | `""`    | WPA2 password for the WiFi network       |
| `DDNS_DOMAIN`        | string | `""`    | DuckDNS domain (e.g., `myhost.duckdns.org`) |
| `DDNS_TOKEN`         | string | `""`    | DuckDNS API UUID token                   |

### Operational Parameters

| Option                        | Type | Default | Range      | Description                                |
|-------------------------------|------|---------|------------|--------------------------------------------|
| `DDNS_CHECK_INTERVAL_SEC`     | int  | 60      | 5–3600     | Seconds between public IP queries          |
| `DDNS_LOG_LEVEL`              | int  | 3       | 0–4        | Log level (0=OFF, 1=ERR, 2=WRN, 3=INF, 4=DBG) |

### Advanced Network Parameters

| Option                          | Type | Default | Range       | Description                                    |
|---------------------------------|------|---------|-------------|------------------------------------------------|
| `DDNS_WIFI_RETRY_BASE_SEC`      | int  | 5       | 1–30        | Base delay between WiFi retries                |
| `DDNS_WIFI_RETRY_MAX_SEC`       | int  | 60      | 10–600      | Maximum delay between WiFi retries             |
| `DDNS_WIFI_CONNECT_TIMEOUT_SEC` | int  | 15      | 5–60        | WiFi connection timeout per attempt            |
| `DDNS_SOCKET_RECV_TIMEOUT_MS`   | int  | 10000   | 1000–30000  | HTTP recv() timeout in milliseconds            |
| `DDNS_BACKOFF_MAX_SEC`          | int  | 300     | 30–3600     | Max backoff on IP fetch or DuckDNS failure     |

---

## Module Details

### main.c

Application entry point. Its only responsibilities:

1. Call `wifi_init()` to register network event callbacks.
2. Call `ddns_init()` to schedule the first DDNS check.
3. Return. The main thread terminates, but the Zephyr kernel keeps running with active threads and works.

### wifi.c

Manages the complete WiFi connection. Contains:

- **wifi_thread** (created with `K_THREAD_DEFINE`, 4 KB stack, priority 7): Permanent thread that handles initial connection and monitors disconnections. Suspends with `k_sem_take(K_FOREVER)` when idle.
- **on_wifi_event()**: `net_mgmt` callback that fires on WiFi connect/disconnect. Publishes flags to `net_events` and signals semaphores.
- **on_ipv4_event()**: Callback that fires when DHCP assigns an IPv4. Logs the local IP and activates `NET_EVT_IPV4_READY`.
- **wifi_connect_loop()**: Retry loop with exponential backoff (5s, 10s, 20s, 40s, 60s cap).
- **wifi_is_ready()**: Non-blocking network state check.
- **wifi_wait_ready()**: Blocking wait with timeout until WiFi + IPv4 are ready.

### http.c

Generic HTTP/1.0 client, independent of business logic. Features:

- Uses **HTTP/1.0** intentionally: the server closes the connection after the response, eliminating the need to parse `Content-Length` or chunked encoding.
- **DNS** resolution via `zsock_getaddrinfo`.
- Configurable **timeout** on `recv()` to prevent indefinite blocking.
- **Partial send** handling (send loop until complete).
- **goto-cleanup** pattern for resource management (socket, addrinfo).
- Helpers: `http_find_body()` to separate headers from body, `http_trim_right()` to clean whitespace.

**Limitations**: HTTP only (no TLS), GET only, no chunked encoding.

### ddns.c

DDNS business logic. Uses a `k_work_delayable` on the system workqueue (no own thread, saving 4 KB of RAM). Cycle:

1. Check that the network is ready (`wifi_is_ready()`).
2. Fetch the public IP from `api.ipify.org`.
3. Compare with the last known IP (`s_last_ip`).
4. If changed, update DuckDNS via `GET /update?domains=...&token=...&ip=...`.
5. Reschedule the next check with `k_work_reschedule()`.

If any step fails, a failure counter is incremented and exponential backoff is applied.

---

## Flow Diagrams

### WiFi Connection

```
wifi_thread starts
      │
      ▼
┌─────────────────┐
│ wifi_try_connect│ ◄── exponential backoff between retries
│ (send request)  │
└────────┬────────┘
         │
    connected?
    /        \
  NO          YES
   │           │
   ▼           ▼
 sleep()   net_dhcpv4_start()
 retry         │
               ▼
         k_sem_take(K_FOREVER)  ◄── thread suspended, 0 CPU
               │
          disconnected?
               │
               ▼
         reconnect
```

### DDNS Cycle

```
ddns_work_handler() executed by system workqueue
      │
      ▼
  network ready?  ──NO──► reschedule in CHECK_INTERVAL_SEC
      │
     YES
      │
      ▼
  fetch_public_ip()
      │
   success?  ──NO──► s_failures++, backoff, reschedule
      │
     YES
      │
      ▼
  IP changed?  ──NO──► "IP unchanged", reschedule normally
      │
     YES
      │
      ▼
  update_duckdns()
      │
   success?  ──NO──► s_failures++, backoff, reschedule
      │
     YES
      │
      ▼
  save IP, s_failures=0, reschedule normally
```

---

## Error Handling and Backoff

The application implements exponential backoff in two contexts:

### WiFi Retries

When the WiFi connection fails repeatedly:

| Attempt | Delay                          |
|---------|--------------------------------|
| 1       | `WIFI_RETRY_BASE_SEC` (5s)     |
| 2       | 10s                            |
| 3       | 20s                            |
| 4       | 40s                            |
| 5+      | `WIFI_RETRY_MAX_SEC` (60s)     |

### DDNS Retries

When the public IP query or DuckDNS update fails:

| Failure | Delay                               |
|---------|-------------------------------------|
| 0       | `CHECK_INTERVAL_SEC` (60s)          |
| 1       | 60s (base)                          |
| 2       | 120s                                |
| 3       | 240s                                |
| 4+      | `BACKOFF_MAX_SEC` (300s)            |

The failure counter resets to 0 after any successful operation.

---

## Configuration Files

| File                  | Purpose                                                 | When applied            |
|-----------------------|---------------------------------------------------------|-------------------------|
| `prj.conf`            | Base config: networking, logging, WiFi, check interval  | Always                  |
| `credentials.conf`    | SSID, password, DuckDNS domain, token                   | With `-DEXTRA_CONF_FILE`|
| `overlay-debug.conf`  | DBG logs, short interval (10s), DHCP and DNS debug      | With `-DOVERLAY_CONFIG` |
| `Kconfig`             | Declaration of all `CONFIG_DDNS_*` options               | Always (schema)         |

### What `overlay-debug.conf` enables

- `CONFIG_DDNS_LOG_LEVEL=4` (DBG in wifi, ddns, http, main)
- `CONFIG_LOG_DEFAULT_LEVEL=4` (global DBG)
- `CONFIG_NET_LOG=y` (Zephyr network stack logs)
- `CONFIG_NET_DHCPV4_LOG_LEVEL_DBG=y` (DHCP lease/renewal details)
- `CONFIG_DNS_RESOLVER_LOG_LEVEL_DBG=y` (DNS resolution details)
- `CONFIG_DDNS_CHECK_INTERVAL_SEC=10` (check every 10s for fast iteration)
