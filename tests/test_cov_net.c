/*
 * tests/test_cov_net.c - evo_net's HTTP client against a local stub server
 * (tests/test_http_stub.c): request building, Content-Length and chunked
 * bodies, redirects (absolute, root-relative, segment-relative), keep-alive
 * reuse and the retry on a connection the server closed, error codes, failure
 * text, and the async queue with evo_net_poll.
 *
 * Everything talks to 127.0.0.1; nothing leaves the machine.
 */
#include "evo_net.h"
#include "test_http_stub.h"
#include "evo_hls_variants.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); goto out; } } while (0)

static char s_big[100 * 1024 + 128];

static const char CHUNKED[] =
    "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
    "5\r\nhello\r\n6;ext=1\r\n world\r\n0\r\nX-Trailer: 1\r\n\r\n";

static stub_route s_routes[] = {
    { "GET",  "/ok",        "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello", 0, 0 },
    { "POST", "/post",      "HTTP/1.1 201 Created\r\nContent-Length: 2\r\n\r\nok", 0, 0 },
    { "GET",  "/chunked",   CHUNKED, 0, 0 },
    { "GET",  "/badchunk",  "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\nzz\r\nxx\r\n", 0, 1 },
    { "GET",  "/missing",   "HTTP/1.1 404 Not Found\r\nContent-Length: 4\r\n\r\nnope", 0, 0 },
    { "GET",  "/empty",     "HTTP/1.1 204 No Content\r\n\r\n", 0, 0 },
    { "GET",  "/abs",       NULL, 0, 0 },   /* filled in with the port */
    { "GET",  "/root",      "HTTP/1.1 302 Found\r\nLocation: /ok\r\nContent-Length: 0\r\n\r\n", 0, 0 },
    { "GET",  "/dir/page",  "HTTP/1.1 301 Moved\r\nLocation: sub/x\r\nContent-Length: 0\r\n\r\n", 0, 0 },
    { "GET",  "/dir/sub/x", "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nsub", 0, 0 },
    { "GET",  "/q/page",    "HTTP/1.1 307 Temporary\r\nLocation: rel\r\nContent-Length: 0\r\n\r\n", 0, 0 },
    { "GET",  "/q/rel",     "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nrel", 0, 0 },
    { "GET",  "/top",       "HTTP/1.1 302 Found\r\nLocation: top2\r\nContent-Length: 0\r\n\r\n", 0, 0 },
    { "GET",  "/top2",      "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\ntop2", 0, 0 },
    { "POST", "/see-other", "HTTP/1.1 303 See Other\r\nLocation: /as-get\r\nContent-Length: 0\r\n\r\n", 0, 0 },
    { "GET",  "/as-get",    "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nget", 0, 0 },
    { "GET",  "/loop",      "HTTP/1.1 302 Found\r\nLocation: /loop\r\nContent-Length: 0\r\n\r\n", 0, 0 },
    { "GET",  "/to-https",  "HTTP/1.1 302 Found\r\nLocation: https://127.0.0.1:1/x\r\nContent-Length: 0\r\n\r\n", 0, 0 },
    { "GET",  "/old",       "HTTP/1.0 200 OK\r\n\r\nold body", 0, 1 },
    { "GET",  "/lf",        "HTTP/1.1 200 OK\nContent-Length: 2\n\nhi", 0, 0 },
    { "GET",  "/huge",      "HTTP/1.1 200 OK\r\nContent-Length: 99999999999\r\n\r\n", 0, 1 },
    { "GET",  "/big",       s_big, 0, 0 },
    { "GET",  "/drop",      "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\ndrop", 0, 1 },
    { "GET",  "/pic.jpg",   "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n", 0, 0 },
    { "GET",  "/fail",      "HTTP/1.1 500 Oops\r\nContent-Length: 0\r\n\r\n", 0, 0 },
    { "GET",  "/live/master.m3u8",
      "HTTP/1.1 200 OK\r\nContent-Length: 78\r\n\r\n"
      "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=900000,RESOLUTION=1280x720\n720/index.m3u8\n", 0, 0 },
    /* #394: appended, so the indices above stay put. */
    { "GET",  "/cut",       "HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n\r\n"
                            "0123456789012345678901234567890123456789012345678901234567890123456789"
                            "012345678901234567890123456789", 0, 1 },
    { "GET",  "/cutchunk",  "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n", 0, 1 },
    { "GET",  "/away",      NULL, 0, 0 },   /* filled in with the port: to "localhost" */
};
#define ROUTE_AWAY ((int)(sizeof s_routes / sizeof s_routes[0]) - 1)
static char s_away_resp[256];

static char s_abs_resp[256];

static int get(const char *url, char **body, size_t *len, int *status)
{
    return evo_net_http_get_sync(url, NULL, 0, body, len, status);
}

static void net_sync(int port)
{
    char url[3000], req[8192];
    char *body = NULL;
    size_t len = 0;
    int status = 0, rc, conns;

    TEST_START("Net: sync GET/POST, chunked, redirects, keep-alive");

    snprintf(url, sizeof url, "http://127.0.0.1:%d/ok", port);
    {
        const char *hdrs[] = { "X-Test: 1", NULL };
        rc = evo_net_http_get_sync(url, hdrs, 2, &body, &len, &status);
    }
    TEST_ASSERT(rc == EVO_NET_OK && status == 200 && len == 5 && !strcmp(body, "hello"), "plain GET");
    free(body); body = NULL;
    stub_last_request(req, sizeof req);
    TEST_ASSERT(strstr(req, "GET /ok HTTP/1.1\r\n") && strstr(req, "X-Test: 1\r\n"), "request line and header");
    {
        char host[64];
        snprintf(host, sizeof host, "Host: 127.0.0.1:%d\r\n", port);
        TEST_ASSERT(strstr(req, host) != NULL, "Host header carries the port");
    }

    /* Keep-alive: the next request to the same server reuses the socket. */
    conns = stub_connections();
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_OK && stub_connections() == conns, "connection reused");
    free(body); body = NULL;

    /* POST: JSON content type by default, the caller's when given. */
    snprintf(url, sizeof url, "http://127.0.0.1:%d/post", port);
    rc = evo_net_http_post_sync(url, "{\"a\":1}", NULL, 0, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_OK && status == 201 && !strcmp(body, "ok"), "POST");
    free(body); body = NULL;
    stub_last_request(req, sizeof req);
    TEST_ASSERT(strstr(req, "Content-Type: application/json\r\n") && strstr(req, "Content-Length: 7\r\n") &&
                strstr(req, "\r\n\r\n{\"a\":1}"), "POST head and body");
    {
        const char *hdrs[] = { "Content-Type: text/plain" };
        rc = evo_net_http_post_sync(url, "", hdrs, 1, &body, &len, &status);
    }
    TEST_ASSERT(rc == EVO_NET_OK, "empty POST");
    free(body); body = NULL;
    stub_last_request(req, sizeof req);
    TEST_ASSERT(!strstr(req, "application/json") && strstr(req, "Content-Length: 0\r\n"), "caller content type kept");

    /* Chunked body, with an extension and a trailer. */
    snprintf(url, sizeof url, "http://127.0.0.1:%d/chunked", port);
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_OK && len == 11 && !strcmp(body, "hello world"), "dechunked");
    free(body); body = NULL;

    snprintf(url, sizeof url, "http://127.0.0.1:%d/badchunk", port);
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_ERR_CHUNKED && body == NULL, "malformed chunks");

    /* HTTP errors still hand back the body and status. */
    snprintf(url, sizeof url, "http://127.0.0.1:%d/missing", port);
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_ERR_HTTP && status == 404 && body && !strcmp(body, "nope"), "404");
    free(body); body = NULL;

    snprintf(url, sizeof url, "http://127.0.0.1:%d/empty", port);
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_OK && status == 204 && len == 0, "204 has no body");
    free(body); body = NULL;

    /* Redirects. */
    snprintf(url, sizeof url, "http://127.0.0.1:%d/abs", port);
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_OK && !strcmp(body, "hello"), "absolute Location");
    free(body); body = NULL;
    snprintf(url, sizeof url, "http://127.0.0.1:%d/root", port);
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_OK && !strcmp(body, "hello"), "root-relative Location");
    free(body); body = NULL;
    snprintf(url, sizeof url, "http://127.0.0.1:%d/dir/page", port);
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_OK && !strcmp(body, "sub"), "segment-relative Location");
    free(body); body = NULL;
    snprintf(url, sizeof url, "http://127.0.0.1:%d/q/page?a=b/c", port);
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_OK && !strcmp(body, "rel"), "slash in the query is not a segment");
    free(body); body = NULL;
    snprintf(url, sizeof url, "http://127.0.0.1:%d/top", port);
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_OK && !strcmp(body, "top2"), "relative from the root");
    free(body); body = NULL;
    snprintf(url, sizeof url, "http://127.0.0.1:%d/see-other", port);
    rc = evo_net_http_post_sync(url, "x=1", NULL, 0, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_OK && !strcmp(body, "get"), "303 turns POST into GET");
    free(body); body = NULL;
    snprintf(url, sizeof url, "http://127.0.0.1:%d/loop", port);
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_ERR_REDIRECTS, "redirect loop stops");
    snprintf(url, sizeof url, "http://127.0.0.1:%d/to-https", port);
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_ERR_CONNECT, "followed to https (port 1 refuses)");

    /* #394: a login goes only to the host it was given for. */
    {
        const char *hdrs[] = { "X-Emby-Token: secret", "Authorization: Basic eA==", "X-Test: 2" };
        snprintf(url, sizeof url, "http://127.0.0.1:%d/root", port);
        rc = evo_net_http_get_sync(url, hdrs, 3, &body, &len, &status);
        TEST_ASSERT(rc == EVO_NET_OK && !strcmp(body, "hello"), "same-host redirect");
        free(body); body = NULL;
        stub_last_request(req, sizeof req);
        TEST_ASSERT(strstr(req, "X-Emby-Token: secret") && strstr(req, "Authorization: Basic"),
                    "same host keeps the login");
        snprintf(url, sizeof url, "http://127.0.0.1:%d/away", port);
        rc = evo_net_http_get_sync(url, hdrs, 3, &body, &len, &status);
        TEST_ASSERT(rc == EVO_NET_OK && !strcmp(body, "hello"), "redirect to another host");
        free(body); body = NULL;
        stub_last_request(req, sizeof req);
        TEST_ASSERT(strstr(req, "Host: localhost:") && !strstr(req, "X-Emby-Token") &&
                    !strstr(req, "Authorization") && strstr(req, "X-Test: 2\r\n"),
                    "another host gets no login, other headers kept");
    }
    /* #394: a reply cut off before its end is an error, not a short success. */
    snprintf(url, sizeof url, "http://127.0.0.1:%d/cut", port);
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_ERR_TRUNCATED && body == NULL, "cut-off Content-Length body");
    snprintf(url, sizeof url, "http://127.0.0.1:%d/cutchunk", port);
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_ERR_TRUNCATED && body == NULL, "chunked body without its last chunk");
    {
        char msg[200];
        evo_net_describe_failure(EVO_NET_ERR_TRUNCATED, 0, url, msg, sizeof msg);
        TEST_ASSERT(strstr(msg, "closed before the reply was complete") != NULL, "described");
    }

    /* Old and odd servers. */
    snprintf(url, sizeof url, "http://127.0.0.1:%d/old", port);
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_OK && !strcmp(body, "old body"), "HTTP/1.0, read to close");
    free(body); body = NULL;
    snprintf(url, sizeof url, "http://127.0.0.1:%d/lf", port);
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_OK && !strcmp(body, "hi"), "bare LF head");
    free(body); body = NULL;
    snprintf(url, sizeof url, "http://127.0.0.1:%d/huge", port);
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_ERR_BODY_LIMIT, "declared body over the cap");
    snprintf(url, sizeof url, "http://127.0.0.1:%d/big", port);
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_OK && len == 100 * 1024 && body[0] == 'B' && body[len - 1] == 'B', "buffer grows");
    free(body); body = NULL;

    /* The server closes a kept connection: the next request retries fresh. */
    snprintf(url, sizeof url, "http://127.0.0.1:%d/drop", port);
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_OK && !strcmp(body, "drop"), "drop served");
    free(body); body = NULL;
    usleep(100 * 1000);
    conns = stub_connections();
    snprintf(url, sizeof url, "http://127.0.0.1:%d/ok", port);
    rc = get(url, &body, &len, &status);
    TEST_ASSERT(rc == EVO_NET_OK && !strcmp(body, "hello"), "retried after the server closed");
    TEST_ASSERT(stub_connections() == conns + 1, "on a new connection");
    free(body); body = NULL;

    /* Bad addresses. */
    TEST_ASSERT(get("ftp://127.0.0.1/x", &body, &len, &status) == EVO_NET_ERR_INVALID_URL, "scheme");
    TEST_ASSERT(get("http:///x", &body, &len, &status) == EVO_NET_ERR_INVALID_URL, "empty host");
    TEST_ASSERT(get("http://:80/x", &body, &len, &status) == EVO_NET_ERR_INVALID_URL, "empty host with port");
    TEST_ASSERT(get(NULL, &body, &len, &status) == EVO_NET_ERR_TOO_LONG, "NULL url");
    memset(url, 'a', sizeof url);
    memcpy(url, "http://", 7);
    url[2500] = '\0';
    TEST_ASSERT(get(url, &body, &len, &status) == EVO_NET_ERR_TOO_LONG, "url too long");
    memset(url, 'h', 400);
    memcpy(url, "http://", 7);
    snprintf(url + 300, 50, "/x");
    TEST_ASSERT(get(url, &body, &len, &status) == EVO_NET_ERR_TOO_LONG, "host too long");
    TEST_ASSERT(get("http://127.0.0.1:1/x", &body, &len, &status) == EVO_NET_ERR_CONNECT, "refused");
    snprintf(url, sizeof url, "https://127.0.0.1:%d/ok", port);
    TEST_ASSERT(get(url, &body, &len, &status) == EVO_NET_ERR_SSL_CTX, "no TLS on the host");
    TEST_PASS();
out:
    free(body);
}

static void net_describe(void)
{
    char out[256];

    TEST_START("Net: failure text for every error code");
    evo_net_describe_failure(EVO_NET_ERR_DNS, 0, "http://example.test/x", out, sizeof out);
    TEST_ASSERT(strstr(out, "example.test") && strstr(out, "name lookup"), "dns");
    evo_net_describe_failure(EVO_NET_ERR_HTTP, 401, "http://h/x", out, sizeof out);
    TEST_ASSERT(strstr(out, "HTTP 401") && strstr(out, "refused"), "401");
    evo_net_describe_failure(EVO_NET_ERR_HTTP, 404, "http://h/x", out, sizeof out);
    TEST_ASSERT(strstr(out, "not found"), "404");
    evo_net_describe_failure(EVO_NET_ERR_HTTP, 429, "http://h/x", out, sizeof out);
    TEST_ASSERT(strstr(out, "too many requests"), "429");
    evo_net_describe_failure(EVO_NET_ERR_HTTP, 503, "http://h/x", out, sizeof out);
    TEST_ASSERT(strstr(out, "server has a problem"), "5xx");
    evo_net_describe_failure(EVO_NET_ERR_HTTP, 418, NULL, out, sizeof out);
    TEST_ASSERT(strstr(out, "HTTP 418 (error)"), "other status, no url");
    {
        static const int codes[] = {
            EVO_NET_ERR_INVALID_URL, EVO_NET_ERR_CONNECT, EVO_NET_ERR_SEND_HDR, EVO_NET_ERR_SEND_BODY,
            EVO_NET_ERR_MEM, EVO_NET_ERR_REALLOC, EVO_NET_ERR_SSL_CTX, EVO_NET_ERR_SSL_NEW,
            EVO_NET_ERR_SSL_CONN, EVO_NET_ERR_TOO_LONG, EVO_NET_ERR_REDIRECTS, EVO_NET_ERR_DOWNGRADE,
            EVO_NET_ERR_CHUNKED, EVO_NET_ERR_BODY_LIMIT, -99
        };
        for (size_t i = 0; i < sizeof codes / sizeof codes[0]; i++) {
            out[0] = '\0';
            evo_net_describe_failure(codes[i], 0, "http://h/x", out, sizeof out);
            TEST_ASSERT(strncmp(out, "h: ", 3) == 0 && strlen(out) > 5, "every code has words");
        }
    }
    evo_net_describe_failure(-99, 0, "http://h/x", out, sizeof out);
    TEST_ASSERT(strstr(out, "network error -99"), "unknown code");
    evo_net_describe_failure(0, 0, "x", NULL, 0);   /* no buffer: no crash */
    TEST_PASS();
out:
    ;
}

/* ---- async ---- */

typedef struct { int done, ok, status, err; char body[64]; } async_res;

static void on_done(int success, int status, const char *body, size_t len, void *ud)
{
    async_res *r = ud;
    r->done = 1;
    r->ok = success;
    r->status = status;
    r->err = evo_net_callback_error();
    snprintf(r->body, sizeof r->body, "%.*s", (int)len, body ? body : "");
}

static int wait_all(async_res *r, int n)
{
    for (int t = 0; t < 500; t++) {
        int all = 1;
        evo_net_poll();
        for (int i = 0; i < n; i++) if (!r[i].done) all = 0;
        if (all) return 1;
        usleep(10 * 1000);
    }
    return 0;
}

static void net_async(int port)
{
    char url[256], why[256];
    async_res r[5];
    char longurl[2100];

    TEST_START("Net: async queue, poll, callback error, last failure");
    memset(r, 0, sizeof r);

    TEST_ASSERT(evo_net_init() == 0, "init");
    TEST_ASSERT(evo_net_init() == 0, "init twice");

    snprintf(url, sizeof url, "http://127.0.0.1:%d/ok", port);
    TEST_ASSERT(evo_net_request_async("GET", url, NULL, NULL, 0, on_done, &r[0]) == EVO_NET_ASYNC_OK, "queue ok");
    {
        const char *hdrs[] = { "X-A: 1", "X-B: 2" };
        snprintf(url, sizeof url, "http://127.0.0.1:%d/post", port);
        TEST_ASSERT(evo_net_request_async_slow("POST", url, "{}", hdrs, 2, on_done, &r[1]) == EVO_NET_ASYNC_OK, "queue slow");
    }
    snprintf(url, sizeof url, "http://127.0.0.1:%d/fail", port);
    TEST_ASSERT(evo_net_request_async_avio("GET", url, NULL, NULL, 0, on_done, &r[2]) == EVO_NET_ASYNC_OK, "queue avio");
    snprintf(url, sizeof url, "http://127.0.0.1:%d/pic.jpg?w=300", port);
    TEST_ASSERT(evo_net_request_async_image("GET", url, NULL, NULL, 0, on_done, &r[3]) == EVO_NET_ASYNC_OK, "queue image");

    memset(longurl, 'a', sizeof longurl - 1);
    longurl[sizeof longurl - 1] = '\0';
    TEST_ASSERT(evo_net_request_async("GET", longurl, NULL, NULL, 0, on_done, &r[4]) == EVO_NET_ASYNC_ERR_ARG, "long url");
    TEST_ASSERT(evo_net_request_async(NULL, url, NULL, NULL, 0, on_done, &r[4]) == EVO_NET_ASYNC_ERR_ARG, "no method");
    TEST_ASSERT(evo_net_request_async("AVERYLONGMETHODNAME", url, NULL, NULL, 0, on_done, &r[4]) == EVO_NET_ASYNC_ERR_ARG, "long method");

    TEST_ASSERT(wait_all(r, 4), "all four complete");
    TEST_ASSERT(r[0].ok && r[0].status == 200 && !strcmp(r[0].body, "hello") && r[0].err == 0, "async GET");
    TEST_ASSERT(r[1].ok && r[1].status == 201 && !strcmp(r[1].body, "ok"), "async POST");
    TEST_ASSERT(!r[2].ok && r[2].status == 500 && r[2].err == EVO_NET_ERR_HTTP, "async failure");
    TEST_ASSERT(!r[3].ok && r[3].status == 404, "image failure");

    /* The last failure is the server error, not the missing poster. */
    TEST_ASSERT(evo_net_last_failure(why, sizeof why, 60000) && strstr(why, "HTTP 500"), "last failure text");
    TEST_ASSERT(evo_net_last_failure(NULL, 0, 60000), "last failure without a buffer");

    evo_net_shutdown();
    evo_net_shutdown();   /* twice is harmless */
    TEST_PASS();
    return;
out:
    evo_net_shutdown();
}

/* evo_hls_variants_fetch: the master playlist over the async queue. */
typedef struct { int done, count; char first[64]; } hls_res;

static void on_variants(int count, const evo_stream_choice_t *v, void *ud)
{
    hls_res *r = (hls_res *)ud;
    r->count = count;
    if (count > 0 && v) snprintf(r->first, sizeof r->first, "%s|%s", v[0].label, v[0].url);
    r->done = 1;
}

static void net_hls_fetch(int port)
{
    char url[256];
    hls_res r[2];
    TEST_START("Net: HLS master fetched over the async queue");
    memset(r, 0, sizeof r);
    TEST_ASSERT(evo_net_init() == 0, "init");
    TEST_ASSERT(evo_hls_variants_fetch(NULL, on_variants, &r[0]) == -1 &&
                evo_hls_variants_fetch("", on_variants, &r[0]) == -1 &&
                evo_hls_variants_fetch("http://h/m.m3u8", NULL, NULL) == -1, "bad args");
    snprintf(url, sizeof url, "http://127.0.0.1:%d/live/master.m3u8", port);
    TEST_ASSERT(evo_hls_variants_fetch(url, on_variants, &r[0]) == 0, "queued");
    snprintf(url, sizeof url, "http://127.0.0.1:%d/missing", port);
    TEST_ASSERT(evo_hls_variants_fetch(url, on_variants, &r[1]) == 0, "queued 404");
    for (int t = 0; t < 500 && !(r[0].done && r[1].done); t++) {
        evo_net_poll();
        usleep(10 * 1000);
    }
    TEST_ASSERT(r[0].done && r[0].count == 1, "one variant");
    snprintf(url, sizeof url, "720p|http://127.0.0.1:%d/live/720/index.m3u8", port);
    TEST_ASSERT(strcmp(r[0].first, url) == 0, "label and resolved url");
    TEST_ASSERT(r[1].done && r[1].count == 0, "404 gives none");
    TEST_PASS();
out:
    evo_net_shutdown();
}

/* LAN discovery: a fake server on UDP 7359 answers the "who is" broadcast
 * (Linux loops a local broadcast back). Only the scheme and port come from
 * its reply; the host is where the reply came from. */
static int s_disc_fd = -1;
static char s_disc_asked[64];

static void *disc_responder(void *arg)
{
    const char *reply = (const char *)arg;
    struct pollfd pfd = { s_disc_fd, POLLIN, 0 };
    if (poll(&pfd, 1, 3000) != 1) return NULL;
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    ssize_t n = recvfrom(s_disc_fd, s_disc_asked, sizeof s_disc_asked - 1, 0, (struct sockaddr *)&from, &fl);
    if (n <= 0) return NULL;
    s_disc_asked[n] = 0;
    sendto(s_disc_fd, reply, strlen(reply), 0, (struct sockaddr *)&from, fl);
    return NULL;
}

static int disc_wait(char *addr, size_t cap)
{
    int rc = 0;
    for (int t = 0; t < 400 && (rc = evo_net_discover_poll(addr, cap)) == 0; t++) usleep(10 * 1000);
    return rc;
}

static void net_discover(void)
{
    char addr[128] = "";
    pthread_t th;
    int started = 0;
    TEST_START("Net: LAN discovery over UDP 7359");
    s_disc_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(7359);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    TEST_ASSERT(s_disc_fd >= 0 && bind(s_disc_fd, (struct sockaddr *)&a, sizeof a) == 0, "bind 7359");

    TEST_ASSERT(pthread_create(&th, NULL, disc_responder,
                               (void *)"{\"Name\":\"x\",\"Address\":\"https://10.255.255.1:8920\",\"Id\":\"1\"}") == 0,
                "responder");
    started = 1;
    evo_net_discover_start("JellyfinServer");
    evo_net_discover_start("ignored while running");
    TEST_ASSERT(disc_wait(addr, sizeof addr) == 1, "found");
    pthread_join(th, NULL);
    started = 0;
    TEST_ASSERT(strcmp(s_disc_asked, "who is JellyfinServer?") == 0, "asked by product");
    TEST_ASSERT(strncmp(addr, "https://", 8) == 0 && strstr(addr, "10.255.255.1") == NULL &&
                strcmp(addr + strlen(addr) - 5, ":8920") == 0, "scheme and port from the reply, host from the sender");
    TEST_ASSERT(evo_net_discover_poll(addr, sizeof addr) == -1, "taken: idle");

    /* No Address at all: the defaults. */
    TEST_ASSERT(pthread_create(&th, NULL, disc_responder, (void *)"{\"Name\":\"emby\"}") == 0, "responder 2");
    started = 1;
    evo_net_discover_start(NULL);
    TEST_ASSERT(disc_wait(addr, sizeof addr) == 1, "found 2");
    pthread_join(th, NULL);
    started = 0;
    TEST_ASSERT(strncmp(addr, "http://", 7) == 0 && strcmp(addr + strlen(addr) - 5, ":8096") == 0, "defaults");

    /* Nobody answers. */
    close(s_disc_fd);
    s_disc_fd = -1;
    evo_net_discover_start("EmbyServer");
    TEST_ASSERT(disc_wait(addr, sizeof addr) == -1, "none found");
    TEST_PASS();
out:
    if (started) pthread_join(th, NULL);
    if (s_disc_fd >= 0) close(s_disc_fd);
    s_disc_fd = -1;
}

void test_cov_net(void)
{
    int port;

    {
        static const char head[] = "HTTP/1.1 200 OK\r\nContent-Length: 102400\r\n\r\n";
        size_t h = sizeof head - 1;
        memcpy(s_big, head, h);
        memset(s_big + h, 'B', 100 * 1024);
        s_big[h + 100 * 1024] = '\0';
    }

    port = stub_start(s_routes, (int)(sizeof s_routes / sizeof s_routes[0]));
    if (port <= 0) {
        TEST_START("Net: stub server");
        TEST_FAIL("could not start the stub server");
        return;
    }
    snprintf(s_abs_resp, sizeof s_abs_resp,
             "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:%d/ok\r\nContent-Length: 0\r\n\r\n", port);
    s_routes[6].resp = s_abs_resp;
    snprintf(s_away_resp, sizeof s_away_resp,
             "HTTP/1.1 302 Found\r\nLocation: http://localhost:%d/ok\r\nContent-Length: 0\r\n\r\n", port);
    s_routes[ROUTE_AWAY].resp = s_away_resp;

    net_sync(port);
    net_describe();
    net_discover();
    net_hls_fetch(port);
    net_async(port);
    stub_stop();
}
