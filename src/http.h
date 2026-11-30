/* http.h - minimal HTTP/1.1 client (http:// and https://), streaming bodies */
#ifndef TC_HTTP_H
#define TC_HTTP_H

#include <stddef.h>
#include "buf.h"

#define HTTP_EINTR  (-2)
#define HTTP_ETIME  (-3)

typedef struct {
    int https;
    char host[256];
    int port;
    char path[2048];
} http_url;

int http_parse_url(const char *url, http_url *u);

/* Body sink: return nonzero to abort the transfer. */
typedef int (*http_body_cb)(void *ud, const char *data, size_t n);

/* ---- incremental response parser (exposed for unit tests) ---- */
typedef struct {
    int state;
    int status;
    int http10;
    int conn_close;
    int chunked;
    int no_body;            /* response to HEAD, 1xx/204/304 */
    long long content_length;
    long long remaining;
    char content_type[128];
    char retry_after[32];
    char location[1024];
    buf_t line;
    int done;
    int aborted;
    http_body_cb sink;
    void *sink_ud;
} http_parser;

void http_parser_init(http_parser *p, int head_request, http_body_cb sink, void *ud);
void http_parser_free(http_parser *p);
/* Feed bytes. Returns 0 ok, -1 malformed response. Check p->done. */
int http_parser_feed(http_parser *p, const char *data, size_t n);
/* Connection closed by peer. Returns 0 if that legitimately ends the body. */
int http_parser_eof(http_parser *p);

/* ---- request ---- */
typedef struct {
    int status;
    char content_type[128];
    char retry_after[32];
    char location[1024];
    buf_t body;   /* body for non-2xx responses (or always if cb == NULL) */
    size_t max_body; /* 0 = 1 MB */
    int truncated;
} http_response;

void http_response_init(http_response *r);
void http_response_free(http_response *r);

/* headers: NULL-terminated list of "Name: value" strings.
   Returns 0 when a full response was received, HTTP_EINTR, HTTP_ETIME or -1. */
int http_request(const char *method, const char *url, const char *const *headers,
                 const char *body, size_t body_len, http_body_cb cb, void *ud,
                 http_response *resp, int timeout_ms, char *err, size_t errlen);

/* GET with up to 5 redirects; final URL in final_url. Body in resp->body (max_body). */
int http_get_follow(const char *url, const char *const *headers, http_response *resp,
                    size_t max_body, char *final_url, size_t final_len, int timeout_ms,
                    char *err, size_t errlen);
/* Percent-encode for a query string. */
void url_encode(buf_t *out, const char *s);

/* Drop any cached keep-alive connection. */
void http_close_all(void);

#endif
