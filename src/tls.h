/* tls.h - TLS abstraction. Backends: tls_bearssl.c, tls_openssl.c, tls_none.c */
#ifndef TC_TLS_H
#define TC_TLS_H

#include <stddef.h>

typedef struct tls_conn tls_conn;

/* Name of the compiled-in backend ("bearssl", "openssl", "none"). */
const char *tls_backend(void);
/* Load CA bundle (path may be NULL = search defaults). 0 on success. */
int tls_global_init(const char *ca_path, char *err, size_t errlen);
/* Path of the CA bundle in use (or "" if system default). */
const char *tls_ca_path(void);
/* Handshake over a connected socket. On failure returns NULL (fd untouched). */
tls_conn *tls_connect(int fd, const char *host, int timeout_ms, char *err, size_t errlen);
/* Return bytes read, 0 = clean EOF, <0 = error (NET_EINTR / NET_ETIME / -1). */
long tls_read(tls_conn *c, void *buf, size_t n, int timeout_ms);
long tls_write(tls_conn *c, const void *buf, size_t n, int timeout_ms);
/* Close TLS session (does not close the fd). */
void tls_close(tls_conn *c);

/* Shared helper: find a CA bundle on disk. Returns static path or NULL. */
const char *tls_find_ca_file(const char *preferred);

#endif
