/* inflate.h - small DEFLATE / zlib decoder (RFC 1950/1951), no dependencies */
#ifndef TC_INFLATE_H
#define TC_INFLATE_H

#include <stddef.h>
#include "buf.h"

#define INFLATE_OK 0       /* complete stream decoded */
#define INFLATE_PARTIAL 1  /* truncated/corrupt or limit reached; out has what was decoded */
#define INFLATE_ERROR (-1) /* nothing could be decoded */

/* Decode raw DEFLATE data, appending at most max_out bytes to out. */
int inflate_raw(const unsigned char *in, size_t len, size_t max_out, buf_t *out);

/* Decode a zlib stream (2-byte header, Adler-32 trailer is not checked). A missing or
   broken header falls back to raw DEFLATE. */
int inflate_zlib(const unsigned char *in, size_t len, size_t max_out, buf_t *out);

#endif
