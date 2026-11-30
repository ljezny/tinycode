/* sse.h - incremental Server-Sent Events parser */
#ifndef TC_SSE_H
#define TC_SSE_H

#include <stddef.h>
#include "buf.h"

/* Return nonzero to stop parsing. */
typedef int (*sse_event_cb)(void *ud, const char *event, const char *data, size_t len);

typedef struct {
    buf_t line;
    buf_t event;
    buf_t data;
    int has_data;
    int stopped;
    sse_event_cb cb;
    void *ud;
} sse_parser;

void sse_init(sse_parser *p, sse_event_cb cb, void *ud);
void sse_free(sse_parser *p);
/* Returns nonzero if the callback asked to stop. */
int sse_feed(sse_parser *p, const char *data, size_t n);
/* Flush a pending event at end of stream. */
int sse_finish(sse_parser *p);

#endif
