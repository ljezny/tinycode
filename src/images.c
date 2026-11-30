/* images.c - image attachments for vision models */
#include "images.h"
#include "compat.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

const char *image_mime(const unsigned char *d, size_t n)
{
    if (n >= 8 && memcmp(d, "\x89PNG\r\n\x1a\n", 8) == 0) return "image/png";
    if (n >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF) return "image/jpeg";
    if (n >= 6 && (memcmp(d, "GIF87a", 6) == 0 || memcmp(d, "GIF89a", 6) == 0))
        return "image/gif";
    if (n >= 12 && memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "WEBP", 4) == 0)
        return "image/webp";
    return NULL;
}

int image_has_ext(const char *path)
{
    static const char *const ext[] = {".png", ".jpg", ".jpeg", ".gif", ".webp", NULL};
    size_t pl = strlen(path);
    int i;
    for (i = 0; ext[i]; i++) {
        size_t el = strlen(ext[i]);
        if (pl > el && tc_strcasecmp_prefix(path + pl - el, ext[i])) return 1;
    }
    return 0;
}

int image_file_ok(const char *path)
{
    unsigned char head[16];
    int fd = open(path, O_RDONLY);
    ssize_t n;
    if (fd < 0) return 0;
    n = read(fd, head, sizeof head);
    close(fd);
    return n > 0 && image_mime(head, (size_t)n) != NULL;
}

void base64_encode(buf_t *out, const unsigned char *d, size_t n)
{
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i;
    char q[4];
    buf_reserve(out, (n + 2) / 3 * 4);
    for (i = 0; i + 2 < n; i += 3) {
        unsigned long v = ((unsigned long)d[i] << 16) | ((unsigned long)d[i + 1] << 8) | d[i + 2];
        q[0] = tbl[(v >> 18) & 63];
        q[1] = tbl[(v >> 12) & 63];
        q[2] = tbl[(v >> 6) & 63];
        q[3] = tbl[v & 63];
        buf_append(out, q, 4);
    }
    if (i < n) {
        unsigned long v = (unsigned long)d[i] << 16;
        if (i + 1 < n) v |= (unsigned long)d[i + 1] << 8;
        q[0] = tbl[(v >> 18) & 63];
        q[1] = tbl[(v >> 12) & 63];
        q[2] = i + 1 < n ? tbl[(v >> 6) & 63] : '=';
        q[3] = '=';
        buf_append(out, q, 4);
    }
}

/* Run argv without a shell; returns exit status or -1. */
static int run_cmd(char *const argv[], const char *stdout_path)
{
    pid_t pid = fork();
    int st;
    if (pid < 0) return -1;
    if (pid == 0) {
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) {
            dup2(fd, 0);
            dup2(fd, 2);
            if (!stdout_path) dup2(fd, 1);
            close(fd);
        }
        if (stdout_path) {
            int o = open(stdout_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (o < 0) _exit(126);
            dup2(o, 1);
            close(o);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static char *tmp_path(const char *suffix)
{
    const char *dir = getenv("TMPDIR");
    char p[1024];
    unsigned char r[6];
    if (!dir || !*dir) dir = "/tmp";
    if (tc_random(r, sizeof r) != 0) memset(r, 7, sizeof r);
    snprintf(p, sizeof p, "%s/tinycode-%02x%02x%02x%02x%02x%02x%s", dir, r[0], r[1], r[2],
             r[3], r[4], r[5], suffix);
    return xstrdup(p);
}

json_value *image_block_load(const char *path, char *info, size_t infolen,
                             char *err, size_t errlen)
{
    size_t len;
    unsigned char *data = (unsigned char *)tc_read_file(path, &len);
    const char *mime;
    json_value *blk, *src;
    buf_t b64;
    int resized = 0;

    if (!data) {
        snprintf(err, errlen, "cannot read %s: %s", path, strerror(errno));
        return NULL;
    }
    mime = image_mime(data, len);
    if (!mime) {
        snprintf(err, errlen, "%s is not a PNG, JPEG, GIF or WebP image", path);
        free(data);
        return NULL;
    }
    if (len > IMAGE_MAX_BYTES) {
        /* downscale with sips (macOS, also 10.4) */
        char *out = tmp_path(".jpg");
        char *argv[10];
        argv[0] = (char *)"sips";
        argv[1] = (char *)"-Z";
        argv[2] = (char *)"1600";
        argv[3] = (char *)"-s";
        argv[4] = (char *)"format";
        argv[5] = (char *)"jpeg";
        argv[6] = (char *)path;
        argv[7] = (char *)"--out";
        argv[8] = out;
        argv[9] = NULL;
        free(data);
        data = NULL;
        if (run_cmd(argv, NULL) == 0) data = (unsigned char *)tc_read_file(out, &len);
        unlink(out);
        free(out);
        if (!data || len > IMAGE_MAX_BYTES || !(mime = image_mime(data, len))) {
            snprintf(err, errlen, "%s is too large (max %d KB) and could not be downscaled",
                     path, IMAGE_MAX_BYTES / 1024);
            free(data);
            return NULL;
        }
        resized = 1;
    }
    buf_init(&b64);
    base64_encode(&b64, data, len);
    free(data);
    blk = json_object();
    json_set(blk, "type", json_string("image"));
    src = json_object();
    json_set(src, "type", json_string("base64"));
    json_set(src, "media_type", json_string(mime));
    json_set(src, "data", json_stringn(b64.p, b64.len));
    json_set(blk, "source", src);
    buf_free(&b64);
    if (info)
        snprintf(info, infolen, "%s, %lu KB%s", mime + 6, (unsigned long)((len + 1023) / 1024),
                 resized ? ", downscaled" : "");
    return blk;
}

/* Next whitespace-separated token with shell-like unquoting. */
static const char *next_token(const char *s, buf_t *tok)
{
    buf_reset(tok);
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    if (!*s) return NULL;
    while (*s && *s != ' ' && *s != '\t' && *s != '\n' && *s != '\r') {
        if (*s == '\\' && s[1]) {
            buf_putc(tok, s[1]);
            s += 2;
        } else if (*s == '\'' || *s == '"') {
            char q = *s++;
            while (*s && *s != q) buf_putc(tok, *s++);
            if (*s) s++;
        } else {
            buf_putc(tok, *s++);
        }
    }
    return s;
}

int image_extract(const char *text, json_value *blocks, buf_t *notes)
{
    buf_t tok;
    const char *s = text;
    int count = 0;
    buf_init(&tok);
    while ((s = next_token(s, &tok)) != NULL) {
        char *p = tok.p ? tok.p : (char *)"";
        size_t l;
        int at = 0;
        char *path;
        if (*p == '@') {
            p++;
            at = 1;
        }
        /* strip trailing punctuation like "image.png," or "(shot.png)" */
        l = strlen(p);
        while (l && strchr(",;:!?)]}.", p[l - 1])) p[--l] = 0;
        while (*p == '(' || *p == '[') p++;
        if (!*p || (!at && !image_has_ext(p))) continue;
        if (strncmp(p, "file://", 7) == 0) p += 7;
        if (p[0] == '~' && p[1] == '/' && getenv("HOME")) {
            buf_t full;
            buf_init(&full);
            buf_puts(&full, getenv("HOME"));
            buf_puts(&full, p + 1);
            path = buf_detach(&full);
        } else {
            path = xstrdup(p);
        }
        if (tc_file_exists(path) && !tc_is_dir(path) && image_file_ok(path) && count < 20) {
            char info[128], err[512];
            json_value *blk = image_block_load(path, info, sizeof info, err, sizeof err);
            if (blk) {
                json_push(blocks, blk);
                count++;
                if (notes) buf_printf(notes, "[image #%d: %s (%s)]\n", count, path, info);
            } else if (notes) {
                buf_printf(notes, "[image skipped: %s]\n", err);
            }
        }
        free(path);
    }
    buf_free(&tok);
    return count;
}

int image_from_clipboard(const char *path, char *err, size_t errlen)
{
    int rc = -1;
    size_t len = 0;
    char *data;
    unlink(path);
#ifdef __APPLE__
    {
        buf_t script;
        char *argv[8];
        buf_init(&script);
        /* write the clipboard as PNG (TIFF fallback for old systems) */
        buf_printf(&script,
                   "set f to open for access POSIX file \"%s\" with write permission\n"
                   "try\n"
                   "  write (the clipboard as \xC2\xAB" "class PNGf\xC2\xBB) to f\n"
                   "on error\n"
                   "  close access f\n"
                   "  error \"no image\"\n"
                   "end try\n"
                   "close access f\n", path);
        argv[0] = (char *)"osascript";
        argv[1] = (char *)"-e";
        argv[2] = script.p;
        argv[3] = NULL;
        rc = run_cmd(argv, NULL);
        buf_free(&script);
    }
#else
    {
        char *xclip[] = {(char *)"xclip", (char *)"-selection", (char *)"clipboard",
                         (char *)"-t", (char *)"image/png", (char *)"-o", NULL};
        char *wl[] = {(char *)"wl-paste", (char *)"--type", (char *)"image/png", NULL};
        rc = run_cmd(wl, path);
        if (rc != 0) rc = run_cmd(xclip, path);
    }
#endif
    data = rc == 0 ? tc_read_file(path, &len) : NULL;
    if (!data || !image_mime((unsigned char *)data, len)) {
        free(data);
        unlink(path);
        snprintf(err, errlen, "no image in the clipboard");
        return -1;
    }
    free(data);
    return 0;
}
