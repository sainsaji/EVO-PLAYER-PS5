/*
 * tests/test_http_stub.c - see test_http_stub.h.
 */
#define _GNU_SOURCE
#include "test_http_stub.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#define STUB_MAX_CONN 16
#define STUB_BUF      (256 * 1024)

static const stub_route *s_routes;
static int               s_route_count;
static int               s_listen = -1;
static volatile int      s_stop;
static pthread_t         s_thread;
static int               s_thread_up;
static pthread_mutex_t   s_mx = PTHREAD_MUTEX_INITIALIZER;
static int               s_requests;
static int               s_connections;
static char              s_last[8192];

typedef struct {
    int    fd;
    char  *buf;
    size_t len;
} stub_conn;

static stub_conn s_conn[STUB_MAX_CONN];

static void conn_close(stub_conn *c)
{
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->len = 0;
}

static const stub_route *find_route(const char *method, const char *path)
{
    size_t plen = strcspn(path, "?");
    for (int i = 0; i < s_route_count; i++) {
        const stub_route *r = &s_routes[i];
        if (r->method && strcasecmp(r->method, method) != 0) continue;
        size_t rl = strlen(r->path);
        if (rl && r->path[rl - 1] == '*') {
            if (plen >= rl - 1 && strncmp(path, r->path, rl - 1) == 0) return r;
        } else if (rl == plen && strncmp(path, r->path, plen) == 0) {
            return r;
        }
    }
    return NULL;
}

static void send_all(int fd, const char *p, size_t n)
{
    while (n > 0) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w <= 0) return;
        p += w;
        n -= (size_t)w;
    }
}

/* Answers every complete request in the buffer. 0 = keep the connection. */
static int serve(stub_conn *c)
{
    for (;;) {
        c->buf[c->len] = '\0';
        char *hend = strstr(c->buf, "\r\n\r\n");
        if (!hend) return 0;
        size_t head = (size_t)(hend - c->buf) + 4;
        size_t body = 0;
        const char *cl = strcasestr(c->buf, "\r\nContent-Length:");
        if (cl && cl < hend) body = (size_t)strtoul(cl + 17, NULL, 10);
        if (c->len < head + body) return 0;

        char method[16] = {0}, path[2048] = {0};
        sscanf(c->buf, "%15s %2047s", method, path);

        pthread_mutex_lock(&s_mx);
        size_t keep = head + body < sizeof s_last - 1 ? head + body : sizeof s_last - 1;
        memcpy(s_last, c->buf, keep);
        s_last[keep] = '\0';
        s_requests++;
        pthread_mutex_unlock(&s_mx);

        const stub_route *r = find_route(method, path);
        int close_after = 0;
        if (r) {
            send_all(c->fd, r->resp, r->resp_len ? r->resp_len : strlen(r->resp));
            close_after = r->close_after;
        } else {
            const char *nf = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";
            send_all(c->fd, nf, strlen(nf));
        }

        memmove(c->buf, c->buf + head + body, c->len - head - body);
        c->len -= head + body;
        if (close_after) return 1;
    }
}

static void *stub_thread(void *arg)
{
    (void)arg;
    while (!s_stop) {
        struct pollfd pf[STUB_MAX_CONN + 1];
        int map[STUB_MAX_CONN + 1];
        int n = 0;
        pf[n].fd = s_listen; pf[n].events = POLLIN; map[n++] = -1;
        for (int i = 0; i < STUB_MAX_CONN; i++) {
            if (s_conn[i].fd < 0) continue;
            pf[n].fd = s_conn[i].fd; pf[n].events = POLLIN; map[n++] = i;
        }
        if (poll(pf, (nfds_t)n, 50) <= 0) continue;

        for (int k = 0; k < n; k++) {
            if (!(pf[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            if (map[k] < 0) {
                int fd = accept(s_listen, NULL, NULL);
                if (fd < 0) continue;
                int slot = -1;
                for (int i = 0; i < STUB_MAX_CONN; i++) if (s_conn[i].fd < 0) { slot = i; break; }
                if (slot < 0) { close(fd); continue; }
                s_conn[slot].fd = fd;
                s_conn[slot].len = 0;
                pthread_mutex_lock(&s_mx);
                s_connections++;
                pthread_mutex_unlock(&s_mx);
                continue;
            }
            stub_conn *c = &s_conn[map[k]];
            if (c->len >= STUB_BUF - 1) { conn_close(c); continue; }
            ssize_t r = recv(c->fd, c->buf + c->len, STUB_BUF - 1 - c->len, 0);
            if (r <= 0) { conn_close(c); continue; }
            c->len += (size_t)r;
            if (serve(c)) conn_close(c);
        }
    }
    return NULL;
}

int stub_start(const stub_route *routes, int count)
{
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    int one = 1;

    stub_stop();
    s_routes = routes;
    s_route_count = count;
    s_requests = s_connections = 0;
    s_last[0] = '\0';
    for (int i = 0; i < STUB_MAX_CONN; i++) {
        s_conn[i].fd = -1;
        s_conn[i].len = 0;
        if (!s_conn[i].buf) s_conn[i].buf = malloc(STUB_BUF);
        if (!s_conn[i].buf) return -1;
    }

    s_listen = socket(AF_INET, SOCK_STREAM, 0);
    if (s_listen < 0) return -1;
    setsockopt(s_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    if (bind(s_listen, (struct sockaddr *)&a, sizeof a) != 0 ||
        listen(s_listen, 16) != 0 ||
        getsockname(s_listen, (struct sockaddr *)&a, &al) != 0) {
        close(s_listen);
        s_listen = -1;
        return -1;
    }
    s_stop = 0;
    if (pthread_create(&s_thread, NULL, stub_thread, NULL) != 0) {
        close(s_listen);
        s_listen = -1;
        return -1;
    }
    s_thread_up = 1;
    return ntohs(a.sin_port);
}

void stub_stop(void)
{
    if (s_thread_up) {
        s_stop = 1;
        pthread_join(s_thread, NULL);
        s_thread_up = 0;
    }
    for (int i = 0; i < STUB_MAX_CONN; i++) {
        if (s_conn[i].buf) {
            conn_close(&s_conn[i]);
            free(s_conn[i].buf);
            s_conn[i].buf = NULL;
        }
    }
    if (s_listen >= 0) close(s_listen);
    s_listen = -1;
}

int stub_requests(void)
{
    pthread_mutex_lock(&s_mx);
    int n = s_requests;
    pthread_mutex_unlock(&s_mx);
    return n;
}

int stub_connections(void)
{
    pthread_mutex_lock(&s_mx);
    int n = s_connections;
    pthread_mutex_unlock(&s_mx);
    return n;
}

void stub_last_request(char *out, size_t cap)
{
    if (!out || !cap) return;
    pthread_mutex_lock(&s_mx);
    snprintf(out, cap, "%s", s_last);
    pthread_mutex_unlock(&s_mx);
}
