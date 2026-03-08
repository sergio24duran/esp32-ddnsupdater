/**
 * @file http.h
 * @brief Minimalist HTTP/1.0 client for Zephyr.
 *
 * This module provides a generic function to perform HTTP GET requests
 * to any server. It is independent of the business logic (DDNS, WiFi,
 * etc.) and can be reused in other projects.
 *
 * ARCHITECTURE:
 * ─────────────
 *   main.c ──→ wifi.c (connection)
 *          ──→ ddns.c (DDNS logic) ──→ http.c (HTTP transport)
 *
 * LIMITATIONS:
 * ────────────
 *   - HTTP/1.0 only (no TLS). For HTTPS, enable
 *     CONFIG_NET_SOCKETS_SOCKOPT_TLS and switch to port 443.
 *   - GET method only. POST/PUT are not implemented.
 *   - No chunked transfer encoding (HTTP/1.0 does not use it).
 *
 * USAGE EXAMPLE:
 * ──────────────
 *   char response[512];
 *   int ret = http_get("api.ipify.org", "/", response, sizeof(response),
 *                      10000);
 *   if (ret == 0) {
 *       const char *body = http_find_body(response);
 *       if (body) {
 *           printk("Body: %s\n", body);
 *       }
 *   }
 */

#ifndef HTTP_H
#define HTTP_H

#include <stddef.h>

/**
 * @brief Perform an HTTP/1.0 GET request and store the full response.
 *
 * Resolves @p host via DNS, opens a TCP socket to port 80, sends a GET
 * request, reads the entire response (headers + body) until the server
 * closes the connection, and stores it in @p response.
 *
 * HTTP/1.0 is used intentionally: the server closes the connection after
 * sending the response, eliminating the need to parse Content-Length
 * or handle chunked encoding.
 *
 * @param host          Hostname to connect to (e.g., "api.ipify.org").
 * @param path          Request path (e.g., "/" or "/update?domains=...").
 * @param response      Output buffer for the complete HTTP response.
 * @param resp_len      Size of the @p response buffer in bytes.
 * @param timeout_ms    recv() timeout in milliseconds.
 *
 * @retval 0            Success — the response is in @p response.
 * @retval -ENOMEM      HTTP request does not fit in the internal buffer.
 * @retval -EHOSTUNREACH DNS could not resolve @p host.
 * @retval -ETIMEDOUT   recv() exceeded the timeout.
 * @retval -ENODATA     Server sent an empty response.
 * @retval -errno       Other socket error.
 */
int http_get(const char *host, const char *path,
             char *response, size_t resp_len,
             int timeout_ms);

/**
 * @brief Locate the body within a complete HTTP response.
 *
 * Searches for the "\r\n\r\n" separator (RFC 7230) between headers
 * and body. Falls back to "\n\n" for non-standard servers.
 *
 * @param response  Null-terminated HTTP response.
 *
 * @return Pointer to the first byte of the body, or NULL if the
 *         header separator was not found.
 */
const char *http_find_body(const char *response);

/**
 * @brief Remove trailing CR, LF, and spaces from a string.
 *
 * Modifies the string in-place. Useful for cleaning HTTP responses
 * with trailing whitespace.
 *
 * @param s  Null-terminated string to clean.
 */
void http_trim_right(char *s);

#endif /* HTTP_H */
