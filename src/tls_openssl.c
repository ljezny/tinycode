/* tls_openssl.c - optional OpenSSL backend (make TLS=openssl) */
#include "tls.h"
#include "net.h"
#include "compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

struct tls_conn {
    SSL *ssl;
    int fd;
};

static SSL_CTX *ctx = NULL;
static char ca_path_used[1024];

const char *tls_backend(void) { return "openssl"; }
const char *tls_ca_path(void) { return ca_path_used; }

int tls_global_init(const char *ca_path, char *err, size_t errlen)
{
    const char *path;
    if (ctx) return 0;
    SSL_library_init();
    SSL_load_error_strings();
    ctx = SSL_CTX_new(SSLv23_client_method());
    if (!ctx) {
        snprintf(err, errlen, "SSL_CTX_new failed");
        return -1;
    }
    SSL_CTX_set_options(ctx, SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3 | SSL_OP_NO_TLSv1 |
                             SSL_OP_NO_TLSv1_1);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    path = tls_find_ca_file(ca_path);
    if (path && SSL_CTX_load_verify_locations(ctx, path, NULL) == 1) {
        tc_strlcpy(ca_path_used, path, sizeof ca_path_used);
    } else if (SSL_CTX_set_default_verify_paths(ctx) != 1) {
        snprintf(err, errlen, "cannot load CA certificates");
        return -1;
    }
    return 0;
}

static int wait_for(tls_conn *c, int rc, int timeout_ms)
{
    int e = SSL_get_error(c->ssl, rc);
    if (e == SSL_ERROR_WANT_READ) return net_wait(c->fd, 0, timeout_ms);
    if (e == SSL_ERROR_WANT_WRITE) return net_wait(c->fd, 1, timeout_ms);
    if (e == SSL_ERROR_ZERO_RETURN) return 0;
    return -1;
}

tls_conn *tls_connect(int fd, const char *host, int timeout_ms, char *err, size_t errlen)
{
    tls_conn *c;
    X509_VERIFY_PARAM *param;
    if (!ctx && tls_global_init(NULL, err, errlen) != 0) return NULL;
    c = (tls_conn *)xcalloc(1, sizeof *c);
    c->fd = fd;
    c->ssl = SSL_new(ctx);
    SSL_set_fd(c->ssl, fd);
    SSL_set_tlsext_host_name(c->ssl, host);
    param = SSL_get0_param(c->ssl);
    X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
    X509_VERIFY_PARAM_set1_host(param, host, 0);
    for (;;) {
        int rc = SSL_connect(c->ssl);
        int w;
        if (rc == 1) return c;
        w = wait_for(c, rc, timeout_ms);
        if (w == 1) continue;
        if (w == NET_EINTR) snprintf(err, errlen, "interrupted");
        else if (w == NET_ETIME) snprintf(err, errlen, "TLS handshake timed out");
        else {
            long vr = SSL_get_verify_result(c->ssl);
            if (vr != X509_V_OK)
                snprintf(err, errlen, "TLS handshake with %s failed: %s", host,
                         X509_verify_cert_error_string(vr));
            else
                snprintf(err, errlen, "TLS handshake with %s failed: %s", host,
                         ERR_reason_error_string(ERR_get_error()));
        }
        SSL_free(c->ssl);
        free(c);
        return NULL;
    }
}

long tls_read(tls_conn *c, void *buf, size_t n, int timeout_ms)
{
    for (;;) {
        int rc, w;
        if (SSL_pending(c->ssl) == 0) {
            w = net_wait(c->fd, 0, timeout_ms);
            if (w != 1) return w;
        }
        rc = SSL_read(c->ssl, buf, (int)n);
        if (rc > 0) return rc;
        w = wait_for(c, rc, timeout_ms);
        if (w == 1) continue;
        return w;
    }
}

long tls_write(tls_conn *c, const void *buf, size_t n, int timeout_ms)
{
    size_t done = 0;
    while (done < n) {
        int rc = SSL_write(c->ssl, (const char *)buf + done, (int)(n - done));
        int w;
        if (rc > 0) {
            done += (size_t)rc;
            continue;
        }
        w = wait_for(c, rc, timeout_ms);
        if (w == 1) continue;
        return w == 0 ? -1 : w;
    }
    return (long)n;
}

void tls_close(tls_conn *c)
{
    if (!c) return;
    SSL_free(c->ssl);
    free(c);
}
