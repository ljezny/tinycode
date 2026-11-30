/* http.c - minimal HTTP/1.1 client with keep-alive */
#include "http.h"
#include "net.h"
#include "tls.h"
#include "compat.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    ST_STATUS, ST_HEADERS, ST_BODY_LEN, ST_BODY_EOF, ST_CHUNK_SIZE,
    ST_CHUNK_DATA, ST_CHUNK_CRLF, ST_TRAILER, ST_DONE
};

/* ---------------- URL ---------------- */

int http_parse_url(const char *url, http_url *u)
{
    const char *p, *host, *hend, *pathp;
    size_t hl;
    memset(u, 0, sizeof *u);
    if (tc_strcasecmp_prefix(url, "https://")) {
        u->https = 1;
        u->port = 443;
        p = url + 8;
    } else if (tc_strcasecmp_prefix(url, "http://")) {
        u->port = 80;
        p = url + 7;
    } else {
        return -1;
    }
    host = p;
    pathp = strchr(p, '/');
    hend = pathp ? pathp : p + strlen(p);
    if (*host == '[') { /* IPv6 literal */
        const char *rb = memchr(host, ']', (size_t)(hend - host));
        if (!rb) return -1;
        hl = (size_t)(rb - host - 1);
        if (hl == 0 || hl >= sizeof u->host) return -1;
        memcpy(u->host, host + 1, hl);
        u->host[hl] = 0;
        if (rb[1] == ':') u->port = atoi(rb + 2);
    } else {
        const char *colon = memchr(host, ':', (size_t)(hend - host));
        const char *he = colon ? colon : hend;
        hl = (size_t)(he - host);
        if (hl == 0 || hl >= sizeof u->host) return -1;
        memcpy(u->host, host, hl);
        u->host[hl] = 0;
        if (colon) u->port = atoi(colon + 1);
    }
    if (u->port <= 0 || u->port > 65535) return -1;
    tc_strlcpy(u->path, pathp ? pathp : "/", sizeof u->path);
    return 0;
}

/* ---------------- parser ---------------- */

void http_parser_init(http_parser *p, int head_request, http_body_cb sink, void *ud)
{
    memset(p, 0, sizeof *p);
    buf_init(&p->line);
    p->state = ST_STATUS;
    p->content_length = -1;
    p->no_body = head_request;
    p->sink = sink;
    p->sink_ud = ud;
}

void http_parser_free(http_parser *p)
{
    buf_free(&p->line);
}

static void trim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) s[--n] = 0;
}

static int deliver(http_parser *p, const char *d, size_t n)
{
    if (n && p->sink && !p->aborted) {
        if (p->sink(p->sink_ud, d, n)) p->aborted = 1;
    }
    return p->aborted ? -1 : 0;
}

static void headers_done(http_parser *p)
{
    if (p->no_body || (p->status >= 100 && p->status < 200) || p->status == 204 ||
        p->status == 304) {
        if (p->status >= 100 && p->status < 200 && !p->no_body) {
            /* interim response: wait for the real one */
            p->state = ST_STATUS;
            p->chunked = 0;
            p->content_length = -1;
            return;
        }
        p->state = ST_DONE;
        p->done = 1;
    } else if (p->chunked) {
        p->state = ST_CHUNK_SIZE;
    } else if (p->content_length >= 0) {
        p->remaining = p->content_length;
        p->state = p->remaining ? ST_BODY_LEN : ST_DONE;
        if (!p->remaining) p->done = 1;
    } else {
        p->state = ST_BODY_EOF;
        p->conn_close = 1;
    }
}

static int header_line(http_parser *p, char *line)
{
    if (p->state == ST_STATUS) {
        /* HTTP/1.1 200 OK */
        if (strncmp(line, "HTTP/1.", 7) != 0) return -1;
        p->http10 = line[7] == '0';
        if (p->http10) p->conn_close = 1;
        line = strchr(line, ' ');
        if (!line) return -1;
        p->status = atoi(line + 1);
        if (p->status < 100 || p->status > 999) return -1;
        p->state = ST_HEADERS;
        return 0;
    }
    if (p->state == ST_TRAILER) {
        if (*line == 0) {
            p->state = ST_DONE;
            p->done = 1;
        }
        return 0;
    }
    if (*line == 0) {
        headers_done(p);
        return 0;
    }
    {
        char *colon = strchr(line, ':'), *val;
        if (!colon) return 0;
        *colon = 0;
        val = colon + 1;
        while (*val == ' ' || *val == '\t') val++;
        trim(val);
        if (tc_strcasecmp_prefix(line, "content-length") && strlen(line) == 14)
            p->content_length = atoll(val);
        else if (tc_strcasecmp_prefix(line, "transfer-encoding") && strlen(line) == 17) {
            char *q;
            for (q = val; *q; q++) *q = (char)tolower((unsigned char)*q);
            if (strstr(val, "chunked")) p->chunked = 1;
        } else if (tc_strcasecmp_prefix(line, "connection") && strlen(line) == 10) {
            if (tc_strcasecmp_prefix(val, "close")) p->conn_close = 1;
            else if (tc_strcasecmp_prefix(val, "keep-alive")) p->conn_close = 0;
        } else if (tc_strcasecmp_prefix(line, "content-type") && strlen(line) == 12)
            tc_strlcpy(p->content_type, val, sizeof p->content_type);
        else if (tc_strcasecmp_prefix(line, "retry-after") && strlen(line) == 11)
            tc_strlcpy(p->retry_after, val, sizeof p->retry_after);
        else if (tc_strcasecmp_prefix(line, "location") && strlen(line) == 8)
            tc_strlcpy(p->location, val, sizeof p->location);
    }
    return 0;
}

int http_parser_feed(http_parser *p, const char *data, size_t n)
{
    size_t i = 0;
    while (i < n && !p->done) {
        switch (p->state) {
        case ST_STATUS:
        case ST_HEADERS:
        case ST_CHUNK_SIZE:
        case ST_CHUNK_CRLF:
        case ST_TRAILER: {
            const char *nl = memchr(data + i, '\n', n - i);
            size_t take = nl ? (size_t)(nl - (data + i)) + 1 : n - i;
            buf_append(&p->line, data + i, take);
            i += take;
            if (p->line.len > 65536) return -1;
            if (!nl) break;
            /* strip CRLF */
            p->line.len--;
            if (p->line.len && p->line.p[p->line.len - 1] == '\r') p->line.len--;
            p->line.p[p->line.len] = 0;
            if (p->state == ST_CHUNK_SIZE) {
                char *end;
                long long sz = strtoll(p->line.p, &end, 16);
                if (end == p->line.p || sz < 0) return -1;
                if (sz == 0) p->state = ST_TRAILER;
                else {
                    p->remaining = sz;
                    p->state = ST_CHUNK_DATA;
                }
            } else if (p->state == ST_CHUNK_CRLF) {
                if (p->line.len != 0) return -1;
                p->state = ST_CHUNK_SIZE;
            } else {
                if (header_line(p, p->line.p)) return -1;
            }
            buf_reset(&p->line);
            break;
        }
        case ST_BODY_LEN:
        case ST_CHUNK_DATA: {
            size_t take = n - i;
            if ((long long)take > p->remaining) take = (size_t)p->remaining;
            if (deliver(p, data + i, take)) return 0;
            i += take;
            p->remaining -= (long long)take;
            if (p->remaining == 0) {
                if (p->state == ST_BODY_LEN) {
                    p->state = ST_DONE;
                    p->done = 1;
                } else {
                    p->state = ST_CHUNK_CRLF;
                }
            }
            break;
        }
        case ST_BODY_EOF:
            if (deliver(p, data + i, n - i)) return 0;
            i = n;
            break;
        default:
            i = n;
            break;
        }
    }
    return 0;
}

int http_parser_eof(http_parser *p)
{
    if (p->done) return 0;
    if (p->state == ST_BODY_EOF) {
        p->state = ST_DONE;
        p->done = 1;
        return 0;
    }
    return -1;
}

/* ---------------- connection cache ---------------- */

typedef struct {
    int fd;
    tls_conn *tls;
    char key[300];
} conn_t;

static conn_t cached = { -1, NULL, "" };

static void conn_close(conn_t *c)
{
    if (c->tls) tls_close(c->tls);
    if (c->fd >= 0) net_close(c->fd);
    c->fd = -1;
    c->tls = NULL;
    c->key[0] = 0;
}

void http_close_all(void)
{
    conn_close(&cached);
}

static long conn_write(conn_t *c, const char *d, size_t n, int tmo)
{
    if (c->tls) return tls_write(c->tls, d, n, tmo);
    return net_write_all(c->fd, d, n, tmo);
}

static long conn_read(conn_t *c, char *d, size_t n, int tmo)
{
    if (c->tls) return tls_read(c->tls, d, n, tmo);
    return net_read(c->fd, d, n, tmo);
}

static int conn_open(conn_t *c, const http_url *u, int tmo, char *err, size_t errlen)
{
    c->fd = net_connect(u->host, u->port, tmo < 30000 ? tmo : 30000, err, errlen);
    if (c->fd < 0) return tc_interrupted ? HTTP_EINTR : -1;
    if (u->https) {
        c->tls = tls_connect(c->fd, u->host, tmo, err, errlen);
        if (!c->tls) {
            net_close(c->fd);
            c->fd = -1;
            return tc_interrupted ? HTTP_EINTR : -1;
        }
    }
    snprintf(c->key, sizeof c->key, "%d|%s|%d", u->https, u->host, u->port);
    return 0;
}

void http_response_init(http_response *r)
{
    memset(r, 0, sizeof *r);
    buf_init(&r->body);
}

void http_response_free(http_response *r)
{
    buf_free(&r->body);
}

typedef struct {
    http_parser *p;
    http_response *resp;
    http_body_cb cb;
    void *ud;
} sink_ctx;

static int sink(void *ud, const char *d, size_t n)
{
    sink_ctx *s = (sink_ctx *)ud;
    size_t max = s->resp->max_body ? s->resp->max_body : 1024 * 1024;
    if (s->cb && s->p->status >= 200 && s->p->status < 300)
        return s->cb(s->ud, d, n);
    if (s->resp->body.len < max) {
        if (s->resp->body.len + n > max) n = max - s->resp->body.len;
        buf_append(&s->resp->body, d, n);
    } else {
        s->resp->truncated = 1;
    }
    return 0;
}

static int do_request(conn_t *c, int reused, const http_url *u, const char *req,
                      size_t reqlen, const char *body, size_t body_len, int head,
                      http_body_cb cb, void *ud, http_response *resp, int tmo,
                      char *err, size_t errlen, int *retryable)
{
    http_parser p;
    sink_ctx sc;
    char rbuf[16384];
    long r;
    size_t received = 0;
    int rc = 0;

    *retryable = 0;
    r = conn_write(c, req, reqlen, tmo);
    if (r >= 0 && body_len) r = conn_write(c, body, body_len, tmo);
    if (r < 0) {
        if (r == NET_EINTR) return HTTP_EINTR;
        *retryable = reused;
        snprintf(err, errlen, "send failed");
        return r == NET_ETIME ? HTTP_ETIME : -1;
    }
    sc.resp = resp;
    sc.cb = cb;
    sc.ud = ud;
    http_parser_init(&p, head, sink, &sc);
    sc.p = &p;
    while (!p.done) {
        r = conn_read(c, rbuf, sizeof rbuf, tmo);
        if (r == NET_EINTR) { rc = HTTP_EINTR; break; }
        if (r == NET_ETIME) {
            snprintf(err, errlen, "timed out waiting for %s", u->host);
            rc = HTTP_ETIME;
            break;
        }
        if (r <= 0) {
            if (r == 0 && http_parser_eof(&p) == 0) break;
            if (received == 0) *retryable = reused;
            snprintf(err, errlen, "connection to %s closed unexpectedly", u->host);
            rc = -1;
            break;
        }
        received += (size_t)r;
        if (http_parser_feed(&p, rbuf, (size_t)r) != 0) {
            snprintf(err, errlen, "malformed HTTP response from %s", u->host);
            rc = -1;
            break;
        }
        if (p.aborted) {
            rc = HTTP_EINTR;
            break;
        }
    }
    resp->status = p.status;
    tc_strlcpy(resp->content_type, p.content_type, sizeof resp->content_type);
    tc_strlcpy(resp->retry_after, p.retry_after, sizeof resp->retry_after);
    tc_strlcpy(resp->location, p.location, sizeof resp->location);
    if (rc != 0 || p.conn_close || !p.done) conn_close(c);
    http_parser_free(&p);
    return rc;
}

int http_request(const char *method, const char *url, const char *const *headers,
                 const char *body, size_t body_len, http_body_cb cb, void *ud,
                 http_response *resp, int timeout_ms, char *err, size_t errlen)
{
    http_url u;
    buf_t req;
    char key[300];
    int attempt, rc = -1, head = strcmp(method, "HEAD") == 0;

    err[0] = 0;
    if (http_parse_url(url, &u) != 0) {
        snprintf(err, errlen, "invalid URL: %s", url);
        return -1;
    }
    buf_init(&req);
    buf_printf(&req, "%s %s HTTP/1.1\r\n", method, u.path);
    if ((u.https && u.port == 443) || (!u.https && u.port == 80))
        buf_printf(&req, "Host: %s\r\n", u.host);
    else
        buf_printf(&req, "Host: %s:%d\r\n", u.host, u.port);
    buf_printf(&req, "User-Agent: tinycode/%s\r\n", TC_VERSION);
    buf_puts(&req, "Connection: keep-alive\r\n");
    if (body || strcmp(method, "POST") == 0 || strcmp(method, "PUT") == 0)
        buf_printf(&req, "Content-Length: %lu\r\n", (unsigned long)body_len);
    for (; headers && *headers; headers++) buf_printf(&req, "%s\r\n", *headers);
    buf_puts(&req, "\r\n");

    snprintf(key, sizeof key, "%d|%s|%d", u.https, u.host, u.port);
    for (attempt = 0; attempt < 2; attempt++) {
        int reused = 0, retryable = 0;
        if (cached.fd >= 0 && strcmp(cached.key, key) == 0) {
            reused = 1;
        } else {
            conn_close(&cached);
            rc = conn_open(&cached, &u, timeout_ms, err, errlen);
            if (rc != 0) break;
        }
        buf_reset(&resp->body);
        rc = do_request(&cached, reused, &u, req.p, req.len, body, body_len, head, cb,
                        ud, resp, timeout_ms, err, errlen, &retryable);
        if (rc == 0 || !retryable) break;
        conn_close(&cached); /* stale keep-alive connection: retry fresh */
        err[0] = 0;
    }
    buf_free(&req);
    return rc;
}

void url_encode(buf_t *out, const char *s)
{
    static const char hex[] = "0123456789ABCDEF";
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            buf_putc(out, (char)c);
        } else {
            buf_putc(out, '%');
            buf_putc(out, hex[c >> 4]);
            buf_putc(out, hex[c & 15]);
        }
    }
}

int http_get_follow(const char *url, const char *const *headers, http_response *resp,
                    size_t max_body, char *final_url, size_t final_len, int timeout_ms,
                    char *err, size_t errlen)
{
    char cur[2048];
    int hop, rc = -1;
    tc_strlcpy(cur, url, sizeof cur);
    for (hop = 0; hop < 6; hop++) {
        http_response_free(resp);
        http_response_init(resp);
        resp->max_body = max_body;
        rc = http_request("GET", cur, headers, NULL, 0, NULL, NULL, resp, timeout_ms, err, errlen);
        if (rc != 0) break;
        if ((resp->status == 301 || resp->status == 302 || resp->status == 303 ||
             resp->status == 307 || resp->status == 308) && resp->location[0]) {
            char next[2048];
            if (tc_strcasecmp_prefix(resp->location, "http://") ||
                tc_strcasecmp_prefix(resp->location, "https://")) {
                tc_strlcpy(next, resp->location, sizeof next);
            } else if (resp->location[0] == '/' && resp->location[1] == '/') {
                snprintf(next, sizeof next, "%s%s",
                         tc_strcasecmp_prefix(cur, "https") ? "https:" : "http:", resp->location);
            } else {
                http_url u;
                if (http_parse_url(cur, &u) != 0) break;
                if (resp->location[0] == '/')
                    snprintf(next, sizeof next, "%s://%s:%d%s", u.https ? "https" : "http",
                             u.host, u.port, resp->location);
                else {
                    char base[2048], *sl;
                    tc_strlcpy(base, cur, sizeof base);
                    sl = strrchr(base + 8, '/');
                    if (sl) sl[1] = 0;
                    snprintf(next, sizeof next, "%s%s", base, resp->location);
                }
            }
            tc_strlcpy(cur, next, sizeof cur);
            continue;
        }
        break;
    }
    if (hop >= 6 && rc == 0) {
        snprintf(err, errlen, "too many redirects");
        rc = -1;
    }
    if (final_url) tc_strlcpy(final_url, cur, final_len);
    return rc;
}
