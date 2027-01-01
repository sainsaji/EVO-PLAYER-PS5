/*
 * evo_net.h — Non-blocking HTTP/REST client and network task queue for EVO Player.
 *
 * Implements a lightweight, thread-safe HTTP/REST client over standard BSD sockets.
 * All asynchronous requests execute on a background worker thread and pump their
 * completion callbacks on the main UI thread via evo_net_poll(), preventing network
 * latency from dropping frames on the 60fps UI loop.
 *
 * Sizing Limits and Boundaries:
 *   - EVO_NET_MAX_HOST (256): Maximum host name length including null terminator.
 *   - EVO_NET_MAX_PATH (2048): Maximum path and query string buffer size. Provider
 *     catalog queries (e.g. Emby /Items with item fields and tokens) routinely
 *     exceed 256 characters; truncation is strictly treated as an error (-13).
 *   - EVO_NET_MAX_URL (2048): Maximum complete URL length.
 *   - EVO_NET_MAX_REDIRECTS (5): Maximum number of redirect hops followed.
 *   - EVO_NET_MAX_BODY (8 MiB): Hard response body cap to protect memory on
 *     constrained platforms (PS5). Provider media streams NEVER route through
 *     evo_net; this networking client is strictly for JSON metadata, M3U8/M3U
 *     playlists, and UI bundle files. Responses exceeding this cap return -17.
 *
 * Redirect Behavior:
 *   - Follows up to EVO_NET_MAX_REDIRECTS (5) HTTP redirects (301, 302, 303, 307, 308).
 *   - Location header parsed case-insensitively.
 *   - Supports absolute (http://, https://) and root-relative (/path) targets.
 *   - Status 303, and status 301/302 on a POST request, automatically switch the method
 *     to GET and drop the request payload. Status 307 and 308 preserve method and body.
 *   - Insecure downgrades from HTTPS to HTTP are strictly rejected (-15) to prevent
 *     accidental credential/token leakage.
 *
 * Chunked Transfer Decoding:
 *   - Responses with 'Transfer-Encoding: chunked' are transparently decoded in-place.
 *   - Chunk extensions and trailing headers are handled according to RFC specifications.
 *   - Any malformed chunk stream is treated as an error (-16) rather than returning a
 *     partial, corrupted payload to the caller.
 *
 * Connection Lifecycle:
 *   - Requests specify 'Connection: close'. To prevent rogue or misconfigured servers
 *     from stalling the client for the full timeout window (6 seconds), response reading
 *     terminates as soon as 'Content-Length' bytes have been received.
 *
 * Asynchronous Return Codes (evo_net_request_async):
 *    0 (EVO_NET_ASYNC_OK)        : Request successfully enqueued onto worker queue.
 *   -1 (EVO_NET_ASYNC_ERR_INIT)  : Network worker thread initialization failed.
 *   -2 (EVO_NET_ASYNC_ERR_MEM)   : Memory allocation failed for request or headers.
 *   -3 (EVO_NET_ASYNC_ERR_FULL)  : Request queue is full (EVO_NET_MAX_QUEUE reached);
 *                                  rejected immediately to prevent stalling caller thread.
 *   -4 (EVO_NET_ASYNC_ERR_ARG)   : Invalid argument (NULL parameter, or URL/method too long).
 *
 * Synchronous Return Codes (evo_net_http_get_sync, evo_net_http_post_sync):
 *    0 (EVO_NET_OK)              : Success (HTTP status 2xx or 3xx resolved).
 *   -1 (EVO_NET_ERR_INVALID_URL) : Invalid or unsupported URL scheme (not http/https).
 *   -2 (EVO_NET_ERR_DNS)         : DNS host resolution failed.
 *   -3 (EVO_NET_ERR_CONNECT)     : Socket connection to host failed.
 *   -4 (EVO_NET_ERR_SEND_HDR)    : Failed to transmit HTTP request headers.
 *   -5 (EVO_NET_ERR_SEND_BODY)   : Failed to transmit HTTP request body.
 *   -6 (EVO_NET_ERR_MEM)         : Memory allocation failed for response buffer.
 *   -7 (EVO_NET_ERR_REALLOC)     : Memory reallocation failed expanding response buffer.
 *   -8 (EVO_NET_ERR_HTTP)        : HTTP error status received (status < 200 or status >= 400).
 *  -10 (EVO_NET_ERR_SSL_CTX)     : SSL context initialization failed or OpenSSL unavailable.
 *  -11 (EVO_NET_ERR_SSL_NEW)     : SSL session allocation failed.
 *  -12 (EVO_NET_ERR_SSL_CONN)    : SSL handshake failed.
 *  -13 (EVO_NET_ERR_TOO_LONG)    : URL, host, or path exceeded maximum allowed size.
 *  -14 (EVO_NET_ERR_REDIRECTS)   : Exceeded maximum allowed redirect hops (5).
 *  -15 (EVO_NET_ERR_DOWNGRADE)   : Insecure redirect downgrade (HTTPS to HTTP) rejected.
 *  -16 (EVO_NET_ERR_CHUNKED)     : Malformed HTTP chunked-transfer encoding stream.
 *  -17 (EVO_NET_ERR_BODY_LIMIT)  : Response body exceeded hard limit (EVO_NET_MAX_BODY).
 *  -18 (EVO_NET_ERR_TRUNCATED)   : The connection closed before the announced end of the body.
 */
#ifndef EVO_NET_H
#define EVO_NET_H

#include <stddef.h>
#include <netdb.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EVO_NET_MAX_HOST        256
#define EVO_NET_MAX_PATH        2048
#define EVO_NET_MAX_URL         2048
#define EVO_NET_MAX_REDIRECTS   5
#define EVO_NET_MAX_BODY        (64 * 1024 * 1024)

/* evo_net_request_async return codes */
#define EVO_NET_ASYNC_OK         0
#define EVO_NET_ASYNC_ERR_INIT  -1
#define EVO_NET_ASYNC_ERR_MEM   -2
#define EVO_NET_ASYNC_ERR_FULL  -3
#define EVO_NET_ASYNC_ERR_ARG   -4

/* Synchronous HTTP return codes */
#define EVO_NET_OK               0
#define EVO_NET_ERR_INVALID_URL -1
#define EVO_NET_ERR_DNS         -2
#define EVO_NET_ERR_CONNECT     -3
#define EVO_NET_ERR_SEND_HDR    -4
#define EVO_NET_ERR_SEND_BODY   -5
#define EVO_NET_ERR_MEM         -6
#define EVO_NET_ERR_REALLOC     -7
#define EVO_NET_ERR_HTTP        -8
#define EVO_NET_ERR_SSL_CTX    -10
#define EVO_NET_ERR_SSL_NEW    -11
#define EVO_NET_ERR_SSL_CONN   -12
#define EVO_NET_ERR_TOO_LONG   -13
#define EVO_NET_ERR_REDIRECTS  -14
#define EVO_NET_ERR_DOWNGRADE  -15
#define EVO_NET_ERR_CHUNKED    -16
#define EVO_NET_ERR_BODY_LIMIT -17
#define EVO_NET_ERR_TRUNCATED  -18

typedef void (*evo_net_cb)(int success, int status_code, const char *body, size_t body_len, void *user_data);

/*
 * Connects to the first address in `list` that answers, and returns the socket
 * (blocking, with EVO_NET_TIMEOUT_SEC read/write timeouts) or -1.
 *
 * Each address gets at most `per_addr_timeout_ms`. connect() to an address that
 * silently drops packets honours neither O_NONBLOCK nor SO_SNDTIMEO on this
 * console: it sits in the kernel's SYN retry for about 75 s (hardware,
 * 2026-09-30 and 2026-11-03). So the connect runs on its own detached thread and
 * the caller stops waiting at the deadline. That stall used to hold evo_net's
 * single worker thread - and every request queued behind it.
 *
 * An address that timed out is remembered for five minutes and tried after the
 * ones that have not, so only the first request to a host pays for it.
 */
int evo_net_connect_list(const struct addrinfo *list, int per_addr_timeout_ms);

#ifndef NO_OPENSSL
struct ssl_ctx_st;
struct ssl_ctx_st *evo_net_get_ssl_ctx(void);
#endif

/* One address, the same bounded connect: a connected blocking socket (no
 * timeouts set), or -1 with errno set; *timed_out (may be NULL) says the
 * deadline ran out. For callers outside evo_net (FTP, the server probes). */
int evo_net_connect_addr(const struct addrinfo *rp, int timeout_ms, int *timed_out);

/* Initialize background network worker and request queue. */
int  evo_net_init(void);

/* Shutdown background network worker and clean up. */
void evo_net_shutdown(void);

/*
 * Pump completed network callbacks on the calling (main/UI) thread.
 * Call this once per frame in the main render/event loop.
 */
void evo_net_poll(void);

/*
 * Asynchronous HTTP/REST request. Returns 0 on queued, negative on error.
 * Callback is invoked on the main thread during evo_net_poll().
 */
int  evo_net_request_async(const char *method,
                           const char *url,
                           const char *post_data,
                           const char **headers,
                           int header_count,
                           evo_net_cb callback,
                           void *user_data);

/*
 * Same as evo_net_request_async, for a picture (poster, backdrop, icon). It runs on
 * its own workers, so it never delays a page request, and a page request never
 * waits behind it.
 */
/* The same, with a long read timeout (EVO_NET_SLOW_TIMEOUT_SEC): for requests
 * whose server thinks before it answers - an addon's stream lookup. */
int  evo_net_request_async_slow(const char *method, const char *url,
                                const char *post_data, const char **headers,
                                int header_count, evo_net_cb callback, void *user_data);

int  evo_net_request_async_image(const char *method,
                                 const char *url,
                                 const char *post_data,
                                 const char **headers,
                                 int header_count,
                                 evo_net_cb callback,
                                 void *user_data);

/*
 * Same as evo_net_request_async, but the request runs on FFmpeg's HTTP client
 * (the network path the player streams through), which is what the Jelly5
 * Jellyfin client uses. Falls back to evo_net's own HTTP code where FFmpeg is
 * not linked (host test builds). 4xx/5xx arrive as status with success = 0.
 */
int  evo_net_request_async_avio(const char *method,
                                const char *url,
                                const char *post_data,
                                const char **headers,
                                int header_count,
                                evo_net_cb callback,
                                void *user_data);

/*
 * Why a request failed. An evo_net_cb only receives success and the HTTP
 * status, so a DNS failure, a refused connection, a TLS error and a reply over
 * the size cap all arrived as the same bare "success = 0".
 *
 *   evo_net_callback_error(): the EVO_NET_ERR_* of the request whose callback is
 *       running now (0 when it succeeded). Meaningful only inside the callback.
 *   evo_net_describe_failure(): that code as a sentence for the screen, led by
 *       the host name ("cf.example.ink: could not find the server ..."). Never
 *       includes the path or query, which carry the login.
 *   evo_net_last_failure(): the sentence for the most recent failed request that
 *       was not an image, if it failed within max_age_ms; 1 if filled. For a
 *       screen whose own callback only knows "it did not load".
 */
int  evo_net_callback_error(void);
void evo_net_describe_failure(int err, int status, const char *url, char *out, size_t cap);
int  evo_net_last_failure(char *out, size_t cap, int max_age_ms);

/*
 * The best available reason for "that did not work", for a screen to show in
 * place of its generic text: the pending evo_error (stream open, playlist load)
 * if there is one, else the last failed network request from the last 5 s.
 * Returns 1 and fills out, or 0 and leaves it untouched - keep the generic text.
 */
int  evo_failure_reason(char *out, size_t cap);

/*
 * Synchronous HTTP GET request. Blocks calling thread.
 * Caller must free(*out_body) if allocated.
 */
int  evo_net_http_get_sync(const char *url,
                           const char **headers,
                           int header_count,
                           char **out_body,
                           size_t *out_len,
                           int *out_status);

/*
 * Synchronous HTTP POST request with JSON or form payload. Blocks calling thread.
 * Caller must free(*out_body) if allocated.
 */
int  evo_net_http_post_sync(const char *url,
                            const char *post_data,
                            const char **headers,
                            int header_count,
                            char **out_body,
                            size_t *out_len,
                            int *out_status);

/*
 * LAN discovery of an Emby or Jellyfin server: the "who is <product>?" UDP
 * broadcast on port 7359 both servers answer. Runs on its own thread for at
 * most ~1.5 s; poll it once a frame. `product` is "EmbyServer" or
 * "JellyfinServer".
 */
void evo_net_discover_start(const char *product);

/* 0 = still looking, 1 = found (addr = "http://<ip>:<port>"), -1 = nothing
 * answered. A result is returned once. */
int  evo_net_discover_poll(char *addr, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* EVO_NET_H */
