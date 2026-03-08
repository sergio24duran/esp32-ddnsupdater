/**
 * @file http.c
 * @brief Minimalist HTTP/1.0 client implementation.
 *
 * Each .c file in Zephyr can register its own log module with
 * LOG_MODULE_REGISTER(name, level). This allows:
 *   - Filtering logs by module in the output
 *   - Having different log levels per module
 *   - Identifying which module each message comes from
 */

/* ── Includes ────────────────────────────────────────────────────────────── */

#include "http.h"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/socket.h>

#include <errno.h>
#include <string.h>

/* ── Log module ──────────────────────────────────────────────────────────── */

LOG_MODULE_REGISTER(http, CONFIG_DDNS_LOG_LEVEL);

/* ── Internal constants ──────────────────────────────────────────────────── */

/** Standard HTTP port as a string (for zsock_getaddrinfo). */
#define HTTP_PORT "80"

/** Buffer size for the HTTP request (including headers). */
#define HTTP_REQUEST_BUF_SIZE 384

/* ── Helper functions (static = private to this file) ────────────────────── */

/**
 * @brief Receive data from a socket with explicit timeout via select().
 *
 * SO_RCVTIMEO is not supported on ESP32's socket offload shim
 * (zsock_setsockopt returns errno 109). Instead, we use zsock_select()
 * to wait with a timeout before each zsock_recv(), which works correctly
 * on lwIP (the underlying ESP32 implementation).
 *
 * @param sock       Socket descriptor.
 * @param buf        Destination buffer.
 * @param len        Maximum bytes to read.
 * @param timeout_ms Timeout in milliseconds. On expiry, errno = EAGAIN.
 * @return Bytes received, 0 if server closed, -1 on error/timeout.
 */
static ssize_t recv_with_timeout(int sock, void *buf, size_t len, int timeout_ms)
{
    zsock_fd_set rfds;
    ZSOCK_FD_ZERO(&rfds);
    ZSOCK_FD_SET(sock, &rfds);

    struct zsock_timeval tv = {
        .tv_sec  = timeout_ms / 1000,
        .tv_usec = (timeout_ms % 1000) * 1000,
    };

    int r = zsock_select(sock + 1, &rfds, NULL, NULL, &tv);
    if (r == 0) {
        errno = EAGAIN;
        return -1;
    }
    if (r < 0) {
        return -1;
    }

    return zsock_recv(sock, buf, len, 0);
}

/* ── Public API ──────────────────────────────────────────────────────────── */

const char *http_find_body(const char *response)
{
    /* RFC 7230: headers and body separated by CRLFCRLF */
    const char *body = strstr(response, "\r\n\r\n");
    if (body) {
        return body + 4;
    }

    /* Fallback: some servers use only LF */
    body = strstr(response, "\n\n");
    return body ? body + 2 : NULL;
}

void http_trim_right(char *s)
{
    int i = (int)strlen(s) - 1;

    while (i >= 0 && (s[i] == '\r' || s[i] == '\n' || s[i] == ' ')) {
        s[i--] = '\0';
    }
}

int http_get(const char *host, const char *path,
             char *response, size_t resp_len,
             int timeout_ms)
{
    struct zsock_addrinfo hints = {
        .ai_family   = AF_INET,
        .ai_socktype = SOCK_STREAM,
    };
    struct zsock_addrinfo *addr_list = NULL;
    char    request[HTTP_REQUEST_BUF_SIZE];
    int     sock = -1;
    int     ret;
    int     req_len;

    /* ── 1. Build the HTTP request ────────────────────────────────────── */
    req_len = snprintf(request, sizeof(request),
                       "GET %s HTTP/1.0\r\n"
                       "Host: %s\r\n"
                       "Connection: close\r\n"
                       "\r\n",
                       path, host);

    if (req_len < 0 || (size_t)req_len >= sizeof(request)) {
        LOG_ERR("HTTP request too large (%d >= %zu)", req_len,
                sizeof(request));
        return -ENOMEM;
    }

    /* ── 2. DNS resolution ────────────────────────────────────────────── */
    LOG_DBG("Resolving DNS for '%s'...", host);

    ret = zsock_getaddrinfo(host, HTTP_PORT, &hints, &addr_list);
    if (ret != 0) {
        LOG_ERR("DNS resolution failed for '%s': %d", host, ret);
        return -EHOSTUNREACH;
    }

    LOG_DBG("DNS resolved '%s' successfully", host);

    /* ── 3. Create TCP socket ─────────────────────────────────────────── */
    sock = zsock_socket(addr_list->ai_family,
                        addr_list->ai_socktype,
                        addr_list->ai_protocol);
    if (sock < 0) {
        LOG_ERR("socket() failed: %d", errno);
        ret = -errno;
        goto cleanup_addr;
    }

    /* ── 4. Connect to server ─────────────────────────────────────────── */
    ret = zsock_connect(sock, addr_list->ai_addr, addr_list->ai_addrlen);
    if (ret < 0) {
        LOG_ERR("connect() to '%s' failed: %d", host, errno);
        ret = -errno;
        goto cleanup_sock;
    }

    LOG_DBG("Connected to '%s':80", host);

    /* ── 5. Send the request ──────────────────────────────────────────── */
    size_t  total_sent = 0;
    ssize_t sent;

    while (total_sent < (size_t)req_len) {
        sent = zsock_send(sock, request + total_sent,
                          (size_t)req_len - total_sent, 0);
        if (sent < 0) {
            LOG_ERR("send() to '%s' failed: %d", host, errno);
            ret = -errno;
            goto cleanup_sock;
        }
        total_sent += (size_t)sent;
    }

    LOG_DBG("Sent %zu bytes to '%s'", total_sent, host);

    /* ── 6. Receive the complete response ─────────────────────────────── */
    size_t  total_recv = 0;
    ssize_t received;

    while (total_recv < resp_len - 1) {
        received = recv_with_timeout(sock, response + total_recv,
                                     resp_len - 1 - total_recv, timeout_ms);
        if (received < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                LOG_WRN("recv() timed out from '%s'", host);
                ret = -ETIMEDOUT;
                goto cleanup_sock;
            }
            LOG_ERR("recv() from '%s' failed: %d", host, errno);
            ret = -errno;
            goto cleanup_sock;
        }
        if (received == 0) {
            break; /* Server closed the connection — response complete */
        }
        total_recv += (size_t)received;
    }

    response[total_recv] = '\0';

    if (total_recv == 0) {
        LOG_WRN("Empty response from '%s'", host);
        ret = -ENODATA;
        goto cleanup_sock;
    }

    LOG_DBG("Received %zu bytes from '%s'", total_recv, host);
    ret = 0;

/* ── Cleanup ────────────────────────────────────────────────────────────── */
cleanup_sock:
    zsock_close(sock);
cleanup_addr:
    zsock_freeaddrinfo(addr_list);
    return ret;
}
