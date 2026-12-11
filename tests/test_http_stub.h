/*
 * tests/test_http_stub.h - a tiny HTTP/1.1 server on 127.0.0.1 for host tests.
 *
 * It answers canned responses from a route table on its own thread, so the
 * real client code (evo_net's execute_http, the cast receiver's sidx fetch)
 * runs against a socket without any network. Keep-alive works: a connection
 * stays open unless the route says close_after.
 */
#ifndef TEST_HTTP_STUB_H
#define TEST_HTTP_STUB_H

#include <stddef.h>

typedef struct {
    const char *method;     /* NULL = any method */
    const char *path;       /* path without the query; a trailing '*' matches a prefix */
    const char *resp;       /* the whole raw response, status line included */
    size_t      resp_len;   /* 0 = strlen(resp) (set it for binary bodies) */
    int         close_after;/* close the connection after this response */
} stub_route;

/* Starts the server; returns its port, or -1. Routes must outlive the server. */
int  stub_start(const stub_route *routes, int count);
void stub_stop(void);

int  stub_requests(void);      /* requests answered since stub_start */
int  stub_connections(void);   /* connections accepted since stub_start */

/* The last request as received (head and body), NUL-terminated. */
void stub_last_request(char *out, size_t cap);

#endif
