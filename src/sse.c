/* sse.c - incremental Server-Sent Events parser */
#include "sse.h"

#include <string.h>

void sse_init(sse_parser *p, sse_event_cb cb, void *ud)
{
    memset(p, 0, sizeof *p);
    buf_init(&p->line);
    buf_init(&p->event);
    buf_init(&p->data);
    p->cb = cb;
    p->ud = ud;
}

void sse_free(sse_parser *p)
{
    buf_free(&p->line);
    buf_free(&p->event);
    buf_free(&p->data);
}

static int dispatch(sse_parser *p)
{
    int rc = 0;
    if (p->has_data || p->event.len) {
        rc = p->cb(p->ud, p->event.len ? p->event.p : "message", buf_str(&p->data),
                   p->data.len);
    }
    buf_reset(&p->event);
    buf_reset(&p->data);
    p->has_data = 0;
    if (rc) p->stopped = 1;
    return rc;
}

static int process_line(sse_parser *p, const char *line, size_t len)
{
    const char *colon, *val;
    size_t flen, vlen;
    if (len == 0) return dispatch(p);
    if (line[0] == ':') return 0; /* comment */
    colon = memchr(line, ':', len);
    flen = colon ? (size_t)(colon - line) : len;
    val = colon ? colon + 1 : line + len;
    vlen = colon ? len - flen - 1 : 0;
    if (vlen && *val == ' ') {
        val++;
        vlen--;
    }
    if (flen == 4 && memcmp(line, "data", 4) == 0) {
        if (p->has_data) buf_putc(&p->data, '\n');
        buf_append(&p->data, val, vlen);
        p->has_data = 1;
    } else if (flen == 5 && memcmp(line, "event", 5) == 0) {
        buf_reset(&p->event);
        buf_append(&p->event, val, vlen);
    }
    return 0;
}

int sse_feed(sse_parser *p, const char *data, size_t n)
{
    size_t i = 0;
    if (p->stopped) return 1;
    while (i < n) {
        const char *nl = memchr(data + i, '\n', n - i);
        size_t take = nl ? (size_t)(nl - (data + i)) : n - i;
        buf_append(&p->line, data + i, take);
        i += take;
        if (!nl) break;
        i++; /* skip \n */
        if (p->line.len && p->line.p[p->line.len - 1] == '\r') p->line.len--;
        if (process_line(p, buf_str(&p->line), p->line.len)) {
            buf_reset(&p->line);
            return 1;
        }
        buf_reset(&p->line);
    }
    return 0;
}

int sse_finish(sse_parser *p)
{
    if (p->stopped) return 1;
    if (p->line.len) {
        process_line(p, p->line.p, p->line.len);
        buf_reset(&p->line);
    }
    return dispatch(p);
}
