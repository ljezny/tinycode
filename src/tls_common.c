/* tls_common.c - helpers shared by the TLS backends */
#include "tls.h"
#include "compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *tls_find_ca_file(const char *preferred)
{
    static char found[1024];
    const char *env;
    static const char *const sys[] = {
        "/etc/ssl/cert.pem",                    /* macOS 10.6+, BSD */
        "/etc/ssl/certs/ca-certificates.crt",   /* Debian/Ubuntu */
        "/etc/pki/tls/certs/ca-bundle.crt",     /* Fedora/RHEL */
        "/etc/ssl/ca-bundle.pem",               /* openSUSE */
        "/usr/local/etc/openssl/cert.pem",
        "/opt/local/share/curl/curl-ca-bundle.crt", /* MacPorts */
        NULL
    };
    const char *exe = tc_exe_dir();
    int i;

    if (preferred && *preferred && tc_file_exists(preferred)) {
        tc_strlcpy(found, preferred, sizeof found);
        return found;
    }
    env = getenv("TINYCODE_CA_FILE");
    if (!env || !*env) env = getenv("SSL_CERT_FILE");
    if (env && *env && tc_file_exists(env)) {
        tc_strlcpy(found, env, sizeof found);
        return found;
    }
    if (exe && *exe) {
        static const char *const rel[] = {
            "/certs/cacert.pem", "/../certs/cacert.pem",
            "/../share/tinycode/cacert.pem", "/cacert.pem", NULL
        };
        for (i = 0; rel[i]; i++) {
            snprintf(found, sizeof found, "%s%s", exe, rel[i]);
            if (tc_file_exists(found)) return found;
        }
    }
    env = getenv("HOME");
    if (env) {
        snprintf(found, sizeof found, "%s/.tinycode/cacert.pem", env);
        if (tc_file_exists(found)) return found;
    }
    for (i = 0; sys[i]; i++) {
        if (tc_file_exists(sys[i])) {
            tc_strlcpy(found, sys[i], sizeof found);
            return found;
        }
    }
    return NULL;
}
