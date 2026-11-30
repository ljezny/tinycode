/* compat.c - portability helpers */
#include "compat.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

volatile sig_atomic_t tc_interrupted = 0;

static void oom(void)
{
    fputs("tinycode: out of memory\n", stderr);
    abort();
}

void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) oom();
    return p;
}

void *xcalloc(size_t n, size_t m)
{
    void *p = calloc(n ? n : 1, m ? m : 1);
    if (!p) oom();
    return p;
}

void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) oom();
    return q;
}

char *xstrdup(const char *s)
{
    return xstrndup(s, strlen(s));
}

char *xstrndup(const char *s, size_t n)
{
    size_t l = 0;
    char *p;
    while (l < n && s[l]) l++;
    p = (char *)xmalloc(l + 1);
    memcpy(p, s, l);
    p[l] = 0;
    return p;
}

size_t tc_strlcpy(char *dst, const char *src, size_t size)
{
    size_t l = strlen(src);
    if (size) {
        size_t c = l < size - 1 ? l : size - 1;
        memcpy(dst, src, c);
        dst[c] = 0;
    }
    return l;
}

int tc_strcasecmp_prefix(const char *s, const char *prefix)
{
    while (*prefix) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix))
            return 0;
        s++;
        prefix++;
    }
    return 1;
}

long long tc_now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

void tc_sleep_ms(long ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
        if (tc_interrupted) break;
    }
}

char *tc_read_file(const char *path, size_t *len_out)
{
    FILE *f = fopen(path, "rb");
    char *buf;
    size_t cap = 8192, len = 0, n;
    if (!f) return NULL;
    buf = (char *)xmalloc(cap + 1);
    while ((n = fread(buf + len, 1, cap - len, f)) > 0) {
        len += n;
        if (len == cap) {
            cap *= 2;
            buf = (char *)xrealloc(buf, cap + 1);
        }
    }
    if (ferror(f)) {
        fclose(f);
        free(buf);
        return NULL;
    }
    fclose(f);
    buf[len] = 0;
    if (len_out) *len_out = len;
    return buf;
}

int tc_write_file(const char *path, const char *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    if (len && fwrite(data, 1, len, f) != len) {
        fclose(f);
        return -1;
    }
    return fclose(f) == 0 ? 0 : -1;
}

int tc_mkdirs_for(const char *path)
{
    char *p = xstrdup(path), *s;
    int rc = 0;
    for (s = p + 1; *s; s++) {
        if (*s == '/') {
            *s = 0;
            if (mkdir(p, 0755) != 0 && errno != EEXIST) {
                rc = -1;
                *s = '/';
                break;
            }
            *s = '/';
        }
    }
    free(p);
    return rc;
}

int tc_is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

int tc_file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

int tc_random(void *buf, size_t n)
{
    int fd = open("/dev/urandom", O_RDONLY);
    size_t got = 0;
    if (fd < 0) return -1;
    while (got < n) {
        ssize_t r = read(fd, (char *)buf + got, n - got);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            close(fd);
            return -1;
        }
        got += (size_t)r;
    }
    close(fd);
    return 0;
}

static char exe_dir[1024];

void tc_set_argv0(const char *argv0)
{
    char cand[1024], real[PATH_MAX];
    char *slash;
    cand[0] = 0;
    exe_dir[0] = 0;
    if (!argv0 || !*argv0) return;
    if (strchr(argv0, '/')) {
        tc_strlcpy(cand, argv0, sizeof cand);
    } else {
        /* search PATH like the shell did */
        const char *path = getenv("PATH");
        while (path && *path) {
            const char *colon = strchr(path, ':');
            size_t dl = colon ? (size_t)(colon - path) : strlen(path);
            if (dl > 0 && dl + strlen(argv0) + 2 < sizeof cand) {
                memcpy(cand, path, dl);
                cand[dl] = '/';
                strcpy(cand + dl + 1, argv0);
                if (access(cand, X_OK) == 0) break;
            }
            cand[0] = 0;
            path = colon ? colon + 1 : NULL;
        }
    }
    if (!cand[0]) return;
    /* follow symlinks so data files next to the real binary are found */
    if (realpath(cand, real)) tc_strlcpy(cand, real, sizeof cand);
    slash = strrchr(cand, '/');
    if (!slash) return;
    if (slash == cand) slash++;
    *slash = 0;
    tc_strlcpy(exe_dir, cand, sizeof exe_dir);
}

const char *tc_exe_dir(void)
{
    return exe_dir;
}
