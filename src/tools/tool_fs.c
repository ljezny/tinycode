/* tool_fs.c - read_file, write_file, edit_file, list_dir */
#include "tools.h"
#include "../compat.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define MAX_LINE_CHARS 2000
#define DEFAULT_LIMIT 2000
#define MAX_READ_OUTPUT (256 * 1024)

static int need_str(const json_value *in, const char *key, const char **val, buf_t *out)
{
    *val = json_get_str(in, key, NULL);
    if (!*val) {
        buf_printf(out, "Error: missing required string parameter '%s'", key);
        return -1;
    }
    return 0;
}

int tool_read_file(const json_value *in, buf_t *out)
{
    const char *p;
    char *path, *data;
    size_t len, i, check;
    long offset = (long)json_get_num(in, "offset", 1);
    long limit = (long)json_get_num(in, "limit", DEFAULT_LIMIT);
    long lineno = 1, shown = 0, total;
    const char *s, *end;

    if (need_str(in, "path", &p, out)) return -1;
    path = tool_path(p);
    if (tc_is_dir(path)) {
        buf_printf(out, "Error: %s is a directory (use list_dir)", p);
        free(path);
        return -1;
    }
    data = tc_read_file(path, &len);
    if (!data) {
        buf_printf(out, "Error: cannot read %s: %s", p, strerror(errno));
        free(path);
        return -1;
    }
    free(path);
    check = len < 8192 ? len : 8192;
    for (i = 0; i < check; i++) {
        if (data[i] == 0) {
            buf_printf(out, "Error: %s appears to be a binary file (%lu bytes)", p,
                       (unsigned long)len);
            free(data);
            return -1;
        }
    }
    if (len == 0) {
        buf_puts(out, "(empty file)");
        free(data);
        return 0;
    }
    if (offset < 1) offset = 1;
    if (limit < 1) limit = DEFAULT_LIMIT;
    s = data;
    end = data + len;
    while (s < end) {
        const char *nl = memchr(s, '\n', (size_t)(end - s));
        const char *le = nl ? nl : end;
        if (lineno >= offset && shown < limit && out->len < MAX_READ_OUTPUT) {
            size_t ll = (size_t)(le - s);
            if (ll && s[ll - 1] == '\r') ll--;
            buf_printf(out, "%6ld\t", lineno);
            if (ll > MAX_LINE_CHARS) {
                buf_append(out, s, MAX_LINE_CHARS);
                buf_puts(out, "... [line truncated]");
            } else {
                buf_append(out, s, ll);
            }
            buf_putc(out, '\n');
            shown++;
        }
        lineno++;
        s = nl ? nl + 1 : end;
    }
    total = lineno - 1;
    if (offset > total) {
        buf_printf(out, "(file has only %ld lines)", total);
    } else if (offset + shown - 1 < total) {
        buf_printf(out, "... (%ld more lines; use offset=%ld to continue)",
                   total - (offset + shown - 1), offset + shown);
    }
    free(data);
    return 0;
}

int tool_write_file(const json_value *in, buf_t *out)
{
    const char *p, *content;
    char *path;
    int existed;
    if (need_str(in, "path", &p, out) || need_str(in, "content", &content, out)) return -1;
    path = tool_path(p);
    existed = tc_file_exists(path);
    tc_mkdirs_for(path);
    if (json_get_bool(in, "append", 0)) {
        FILE *f = fopen(path, "ab");
        size_t n = strlen(content);
        long total;
        if (!f || (n && fwrite(content, 1, n, f) != n)) {
            buf_printf(out, "Error: cannot append to %s: %s", p, strerror(errno));
            if (f) fclose(f);
            free(path);
            return -1;
        }
        total = ftell(f);
        fclose(f);
        free(path);
        buf_printf(out, "Appended %lu bytes to %s (now %ld bytes)", (unsigned long)n, p, total);
        return 0;
    }
    if (tc_write_file(path, content, strlen(content)) != 0) {
        buf_printf(out, "Error: cannot write %s: %s", p, strerror(errno));
        free(path);
        return -1;
    }
    free(path);
    buf_printf(out, "%s %s (%lu bytes)", existed ? "Overwrote" : "Created", p,
               (unsigned long)strlen(content));
    return 0;
}

static size_t count_occ(const char *hay, size_t hlen, const char *needle, size_t nlen)
{
    size_t c = 0, i = 0;
    if (nlen == 0 || nlen > hlen) return 0;
    while (i + nlen <= hlen) {
        if (memcmp(hay + i, needle, nlen) == 0) {
            c++;
            i += nlen;
        } else {
            i++;
        }
    }
    return c;
}

int tool_edit_file(const json_value *in, buf_t *out)
{
    const char *p, *olds, *news;
    char *path, *data;
    size_t len, olen, nlen, occ, i;
    int all = json_get_bool(in, "replace_all", 0);
    buf_t nb;

    if (need_str(in, "path", &p, out) || need_str(in, "old_string", &olds, out) ||
        need_str(in, "new_string", &news, out))
        return -1;
    olen = strlen(olds);
    nlen = strlen(news);
    if (olen == 0) {
        buf_puts(out, "Error: old_string must not be empty (use write_file to create files)");
        return -1;
    }
    if (strcmp(olds, news) == 0) {
        buf_puts(out, "Error: old_string and new_string are identical");
        return -1;
    }
    path = tool_path(p);
    data = tc_read_file(path, &len);
    if (!data) {
        buf_printf(out, "Error: cannot read %s: %s", p, strerror(errno));
        free(path);
        return -1;
    }
    occ = count_occ(data, len, olds, olen);
    if (occ == 0) {
        buf_printf(out, "Error: old_string not found in %s. Re-read the file and copy the "
                        "text exactly (including indentation).", p);
        free(data);
        free(path);
        return -1;
    }
    if (occ > 1 && !all) {
        buf_printf(out, "Error: old_string occurs %lu times in %s. Add surrounding context "
                        "to make it unique, or set replace_all=true.",
                   (unsigned long)occ, p);
        free(data);
        free(path);
        return -1;
    }
    buf_init(&nb);
    i = 0;
    while (i < len) {
        if (i + olen <= len && memcmp(data + i, olds, olen) == 0) {
            buf_append(&nb, news, nlen);
            i += olen;
            if (!all) {
                buf_append(&nb, data + i, len - i);
                break;
            }
        } else {
            buf_putc(&nb, data[i]);
            i++;
        }
    }
    if (tc_write_file(path, buf_str(&nb), nb.len) != 0) {
        buf_printf(out, "Error: cannot write %s: %s", p, strerror(errno));
        buf_free(&nb);
        free(data);
        free(path);
        return -1;
    }
    buf_printf(out, "Edited %s (%lu replacement%s)", p, (unsigned long)(all ? occ : 1),
               (all && occ > 1) ? "s" : "");
    buf_free(&nb);
    free(data);
    free(path);
    return 0;
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

int tool_list_dir(const json_value *in, buf_t *out)
{
    const char *p = json_get_str(in, "path", ".");
    char *path = tool_path(*p ? p : ".");
    DIR *d = opendir(path);
    struct dirent *e;
    char **names = NULL;
    size_t n = 0, cap = 0, i;

    if (!d) {
        buf_printf(out, "Error: cannot open directory %s: %s", p, strerror(errno));
        free(path);
        return -1;
    }
    while ((e = readdir(d)) != NULL) {
        char full[4096];
        buf_t nm;
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if (strcmp(e->d_name, ".git") == 0) continue;
        snprintf(full, sizeof full, "%s/%s", path, e->d_name);
        buf_init(&nm);
        buf_puts(&nm, e->d_name);
        if (tc_is_dir(full)) buf_putc(&nm, '/');
        if (n == cap) {
            cap = cap ? cap * 2 : 64;
            names = (char **)xrealloc(names, cap * sizeof *names);
        }
        names[n++] = buf_detach(&nm);
    }
    closedir(d);
    free(path);
    if (n) qsort(names, n, sizeof *names, cmp_str);
    for (i = 0; i < n; i++) {
        if (i < 1000) {
            buf_puts(out, names[i]);
            buf_putc(out, '\n');
        }
        free(names[i]);
    }
    if (n > 1000) buf_printf(out, "... (%lu more entries)\n", (unsigned long)(n - 1000));
    if (n == 0) buf_puts(out, "(empty directory)");
    free(names);
    return 0;
}
