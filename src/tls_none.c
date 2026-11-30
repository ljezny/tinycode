/* tls_none.c - no TLS support (make TLS=none); https:// URLs fail.
   Use a plain-http endpoint (e.g. Ollama in the LAN) or a local TLS proxy. */
#include "tls.h"

#include <stdio.h>

const char *tls_backend(void) { return "none"; }
const char *tls_ca_path(void) { return ""; }

int tls_global_init(const char *ca_path, char *err, size_t errlen)
{
    (void)ca_path;
    snprintf(err, errlen, "built without TLS support (TLS=none)");
    return -1;
}

tls_conn *tls_connect(int fd, const char *host, int timeout_ms, char *err, size_t errlen)
{
    (void)fd; (void)host; (void)timeout_ms;
    snprintf(err, errlen, "https is not supported: built with TLS=none");
    return NULL;
}

long tls_read(tls_conn *c, void *buf, size_t n, int timeout_ms)
{
    (void)c; (void)buf; (void)n; (void)timeout_ms;
    return -1;
}

long tls_write(tls_conn *c, const void *buf, size_t n, int timeout_ms)
{
    (void)c; (void)buf; (void)n; (void)timeout_ms;
    return -1;
}

void tls_close(tls_conn *c) { (void)c; }
