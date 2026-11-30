/* tls_bearssl.c - TLS 1.2 via vendored BearSSL (default; works on PowerPC) */
#include "tls.h"
#include "net.h"
#include "compat.h"
#include "buf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bearssl.h"

struct tls_conn {
    br_ssl_client_context sc;
    br_x509_minimal_context xc;
    br_sslio_context ioc;
    int fd;
    int timeout_ms;
    int last_net_err;   /* NET_EINTR / NET_ETIME / -1 from low-level I/O */
    unsigned char iobuf[BR_SSL_BUFSIZE_BIDI];
};

static br_x509_trust_anchor *tas = NULL;
static size_t num_tas = 0, cap_tas = 0;
static char ca_path_used[1024];

const char *tls_backend(void) { return "bearssl"; }
const char *tls_ca_path(void) { return ca_path_used; }

static void *dupmem(const void *p, size_t n)
{
    void *q = xmalloc(n ? n : 1);
    if (n) memcpy(q, p, n);
    return q;
}

static void append_cb(void *ctx, const void *data, size_t len)
{
    buf_append((buf_t *)ctx, data, len);
}

static void add_anchor(const unsigned char *der, size_t len)
{
    br_x509_decoder_context dc;
    br_x509_pkey *pk;
    br_x509_trust_anchor *ta;
    buf_t dn;

    buf_init(&dn);
    br_x509_decoder_init(&dc, append_cb, &dn);
    br_x509_decoder_push(&dc, der, len);
    pk = br_x509_decoder_get_pkey(&dc);
    if (!pk || dn.len == 0) {
        buf_free(&dn);
        return;
    }
    if (num_tas == cap_tas) {
        cap_tas = cap_tas ? cap_tas * 2 : 64;
        tas = (br_x509_trust_anchor *)xrealloc(tas, cap_tas * sizeof *tas);
    }
    ta = &tas[num_tas];
    memset(ta, 0, sizeof *ta);
    ta->dn.len = dn.len;
    ta->dn.data = (unsigned char *)buf_detach(&dn);
    ta->flags = br_x509_decoder_isCA(&dc) ? BR_X509_TA_CA : 0;
    ta->pkey.key_type = pk->key_type;
    if (pk->key_type == BR_KEYTYPE_RSA) {
        ta->pkey.key.rsa.n = (unsigned char *)dupmem(pk->key.rsa.n, pk->key.rsa.nlen);
        ta->pkey.key.rsa.nlen = pk->key.rsa.nlen;
        ta->pkey.key.rsa.e = (unsigned char *)dupmem(pk->key.rsa.e, pk->key.rsa.elen);
        ta->pkey.key.rsa.elen = pk->key.rsa.elen;
    } else if (pk->key_type == BR_KEYTYPE_EC) {
        ta->pkey.key.ec.curve = pk->key.ec.curve;
        ta->pkey.key.ec.q = (unsigned char *)dupmem(pk->key.ec.q, pk->key.ec.qlen);
        ta->pkey.key.ec.qlen = pk->key.ec.qlen;
    } else {
        free(ta->dn.data);
        return;
    }
    num_tas++;
}

static int load_pem(const char *data, size_t len)
{
    br_pem_decoder_context pc;
    buf_t der;
    int in_cert = 0;

    buf_init(&der);
    br_pem_decoder_init(&pc);
    while (len > 0) {
        size_t n = br_pem_decoder_push(&pc, data, len);
        data += n;
        len -= n;
        switch (br_pem_decoder_event(&pc)) {
        case BR_PEM_BEGIN_OBJ:
            buf_reset(&der);
            in_cert = strcmp(br_pem_decoder_name(&pc), "CERTIFICATE") == 0 ||
                      strcmp(br_pem_decoder_name(&pc), "X509 CERTIFICATE") == 0;
            br_pem_decoder_setdest(&pc, in_cert ? append_cb : NULL,
                                   in_cert ? &der : NULL);
            break;
        case BR_PEM_END_OBJ:
            if (in_cert && der.len) add_anchor((unsigned char *)der.p, der.len);
            in_cert = 0;
            break;
        case BR_PEM_ERROR:
            buf_free(&der);
            return -1;
        default:
            break;
        }
    }
    buf_free(&der);
    return 0;
}

int tls_global_init(const char *ca_path, char *err, size_t errlen)
{
    const char *path;
    char *data;
    size_t len;

    if (num_tas) return 0;
    path = tls_find_ca_file(ca_path);
    if (!path) {
        snprintf(err, errlen,
                 "no CA bundle found (put cacert.pem next to the binary, in "
                 "~/.tinycode/, or set TINYCODE_CA_FILE)");
        return -1;
    }
    data = tc_read_file(path, &len);
    if (!data) {
        snprintf(err, errlen, "cannot read CA bundle %s", path);
        return -1;
    }
    load_pem(data, len);
    free(data);
    if (num_tas == 0) {
        snprintf(err, errlen, "no usable certificates in %s", path);
        return -1;
    }
    tc_strlcpy(ca_path_used, path, sizeof ca_path_used);
    return 0;
}

static int low_read(void *ctx, unsigned char *buf, size_t len)
{
    tls_conn *c = (tls_conn *)ctx;
    long r = net_read(c->fd, buf, len, c->timeout_ms);
    if (r > 0) return (int)r;
    c->last_net_err = r == 0 ? -1 : (int)r;
    return -1;
}

static int low_write(void *ctx, const unsigned char *buf, size_t len)
{
    tls_conn *c = (tls_conn *)ctx;
    long r;
    int w = net_wait(c->fd, 1, c->timeout_ms);
    if (w != 1) {
        c->last_net_err = w;
        return -1;
    }
    r = net_write_all(c->fd, buf, len, c->timeout_ms);
    if (r > 0) return (int)r;
    c->last_net_err = (int)r;
    return -1;
}

static const char *br_err_text(int e)
{
    switch (e) {
    case BR_ERR_X509_EXPIRED:
        return "certificate expired or not yet valid - check the system clock/date";
    case BR_ERR_X509_NOT_TRUSTED:
        return "certificate not trusted (CA bundle outdated?)";
    case BR_ERR_X509_BAD_SERVER_NAME:
        return "certificate does not match host name";
    case BR_ERR_BAD_VERSION:
    case BR_ERR_UNSUPPORTED_VERSION:
        return "server requires an unsupported TLS version";
    case BR_ERR_BAD_CIPHER_SUITE:
        return "no common cipher suite";
    case BR_ERR_IO:
        return "I/O error";
    default:
        return "TLS error";
    }
}

tls_conn *tls_connect(int fd, const char *host, int timeout_ms, char *err, size_t errlen)
{
    tls_conn *c;
    unsigned char seed[32];
    int e;

    if (!num_tas && tls_global_init(NULL, err, errlen) != 0) return NULL;
    c = (tls_conn *)xcalloc(1, sizeof *c);
    c->fd = fd;
    c->timeout_ms = timeout_ms;
    br_ssl_client_init_full(&c->sc, &c->xc, tas, num_tas);
    br_ssl_engine_set_buffer(&c->sc.eng, c->iobuf, sizeof c->iobuf, 1);
    if (tc_random(seed, sizeof seed) == 0)
        br_ssl_engine_inject_entropy(&c->sc.eng, seed, sizeof seed);
    if (!br_ssl_client_reset(&c->sc, host, 0)) {
        snprintf(err, errlen, "TLS init failed (%d)", br_ssl_engine_last_error(&c->sc.eng));
        free(c);
        return NULL;
    }
    br_sslio_init(&c->ioc, &c->sc.eng, low_read, c, low_write, c);
    /* flush runs the engine until it accepts application data, i.e. until
       the handshake has completed (or failed). */
    br_sslio_flush(&c->ioc);
    e = br_ssl_engine_last_error(&c->sc.eng);
    if ((br_ssl_engine_current_state(&c->sc.eng) & BR_SSL_CLOSED) || e != 0) {
        if (c->last_net_err == NET_EINTR) snprintf(err, errlen, "interrupted");
        else if (c->last_net_err == NET_ETIME) snprintf(err, errlen, "TLS handshake timed out");
        else snprintf(err, errlen, "TLS handshake with %s failed: %s (BearSSL error %d)",
                      host, br_err_text(e), e);
        free(c);
        return NULL;
    }
    return c;
}

long tls_read(tls_conn *c, void *buf, size_t n, int timeout_ms)
{
    int r;
    c->timeout_ms = timeout_ms;
    c->last_net_err = 0;
    r = br_sslio_read(&c->ioc, buf, n);
    if (r > 0) return r;
    if (c->last_net_err == NET_EINTR || c->last_net_err == NET_ETIME)
        return c->last_net_err;
    if (br_ssl_engine_last_error(&c->sc.eng) == 0) return 0; /* closed */
    return -1;
}

long tls_write(tls_conn *c, const void *buf, size_t n, int timeout_ms)
{
    c->timeout_ms = timeout_ms;
    c->last_net_err = 0;
    if (br_sslio_write_all(&c->ioc, buf, n) < 0 || br_sslio_flush(&c->ioc) < 0) {
        if (c->last_net_err == NET_EINTR || c->last_net_err == NET_ETIME)
            return c->last_net_err;
        return -1;
    }
    return (long)n;
}

void tls_close(tls_conn *c)
{
    if (!c) return;
    free(c);
}
