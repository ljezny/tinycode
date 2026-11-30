/* buf.h - growable byte buffer */
#ifndef TC_BUF_H
#define TC_BUF_H

#include <stddef.h>

#if defined(__GNUC__)
#define TC_PRINTF(a, b) __attribute__((format(printf, a, b)))
#else
#define TC_PRINTF(a, b)
#endif

typedef struct {
    char *p;     /* always NUL-terminated when non-NULL */
    size_t len;
    size_t cap;
} buf_t;

void buf_init(buf_t *b);
void buf_free(buf_t *b);
void buf_reset(buf_t *b);
void buf_reserve(buf_t *b, size_t extra);
void buf_append(buf_t *b, const void *data, size_t n);
void buf_puts(buf_t *b, const char *s);
void buf_putc(buf_t *b, char c);
void buf_printf(buf_t *b, const char *fmt, ...) TC_PRINTF(2, 3);
/* Remove first n bytes. */
void buf_consume(buf_t *b, size_t n);
/* Returns the string (never NULL) and leaves b empty; caller frees. */
char *buf_detach(buf_t *b);
const char *buf_str(const buf_t *b);

#endif
