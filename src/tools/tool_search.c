/* tool_search.c - grep, glob, directory walking */
#include "tools.h"
#include "../compat.h"

#include <dirent.h>
#include <errno.h>
#include <fnmatch.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define MAX_GREP_MATCHES 200
#define MAX_GLOB_RESULTS 500
#define MAX_GREP_FILE (4 * 1024 * 1024)

static int skip_dir(const char *name)
{
    static const char *const skip[] = {".git", ".svn", ".hg", "node_modules",
                                       ".DS_Store", "__pycache__", NULL};
    int i;
    for (i = 0; skip[i]; i++)
        if (strcmp(name, skip[i]) == 0) return 1;
    return 0;
}

static int walk_rec(const char *dir, const char *rel, walk_cb cb, void *ud, int depth)
{
    DIR *d;
    struct dirent *e;
    if (depth > 64) return 0;
    d = opendir(dir);
    if (!d) return 0;
    while ((e = readdir(d)) != NULL) {
        char full[4096], r[4096];
        struct stat st;
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if (skip_dir(e->d_name)) continue;
        snprintf(full, sizeof full, "%s/%s", dir, e->d_name);
        if (*rel) snprintf(r, sizeof r, "%s/%s", rel, e->d_name);
        else tc_strlcpy(r, e->d_name, sizeof r);
        if (lstat(full, &st) != 0) continue;
        if (S_ISLNK(st.st_mode)) {
            if (stat(full, &st) != 0 || S_ISDIR(st.st_mode)) continue; /* no dir symlinks */
        }
        if (S_ISDIR(st.st_mode)) {
            int cr = cb(ud, r, 1);
            if (cr == 1) { closedir(d); return 1; }
            if (cr == 2) continue; /* skip this directory */
            if (walk_rec(full, r, cb, ud, depth + 1)) { closedir(d); return 1; }
        } else if (S_ISREG(st.st_mode)) {
            if (cb(ud, r, 0)) { closedir(d); return 1; }
        }
    }
    closedir(d);
    return 0;
}

int walk_tree(const char *root, walk_cb cb, void *ud)
{
    return walk_rec(root, "", cb, ud, 0);
}

/* Glob matching with '**' spanning directories; '*' and '?' stop at '/'. */
static int match_class(const char **pp, char c)
{
    const char *p = *pp + 1;
    int neg = 0, ok = 0;
    if (*p == '!' || *p == '^') {
        neg = 1;
        p++;
    }
    if (*p == ']') { /* literal ] first */
        if (c == ']') ok = 1;
        p++;
    }
    while (*p && *p != ']') {
        if (p[1] == '-' && p[2] && p[2] != ']') {
            if (c >= p[0] && c <= p[2]) ok = 1;
            p += 3;
        } else {
            if (c == *p) ok = 1;
            p++;
        }
    }
    if (*p != ']') return -1; /* malformed: treat '[' literally */
    *pp = p + 1;
    return neg ? !ok : ok;
}

int glob_match(const char *pat, const char *str)
{
    while (*pat) {
        if (pat[0] == '*' && pat[1] == '*') {
            const char *rest = pat + 2;
            const char *s;
            if (*rest == '/') {
                rest++;
                /* zero directories */
                if (glob_match(rest, str)) return 1;
                for (s = str; *s; s++)
                    if (*s == '/' && glob_match(rest, s + 1)) return 1;
                return 0;
            }
            for (s = str;; s++) {
                if (glob_match(rest, s)) return 1;
                if (!*s) return 0;
            }
        }
        if (*pat == '*') {
            const char *s;
            pat++;
            for (s = str;; s++) {
                if (glob_match(pat, s)) return 1;
                if (!*s || *s == '/') return 0;
            }
        }
        if (!*str) return 0;
        if (*pat == '?') {
            if (*str == '/') return 0;
            pat++;
            str++;
            continue;
        }
        if (*pat == '[') {
            const char *p = pat;
            int r = *str == '/' ? 0 : match_class(&p, *str);
            if (r == -1) {
                if (*str != '[') return 0;
                pat++;
                str++;
                continue;
            }
            if (!r) return 0;
            pat = p;
            str++;
            continue;
        }
        if (*pat == '\\' && pat[1]) pat++;
        if (*pat != *str) return 0;
        pat++;
        str++;
    }
    return *str == 0;
}

/* ---------------- glob ---------------- */

typedef struct {
    const char *pattern;
    int basename_only;
    char **res;
    size_t n, cap;
    int more;
} glob_ctx;

static int glob_cb(void *ud, const char *path, int is_dir)
{
    glob_ctx *g = (glob_ctx *)ud;
    const char *target = path;
    if (is_dir) return 0;
    if (g->basename_only) {
        const char *sl = strrchr(path, '/');
        target = sl ? sl + 1 : path;
    }
    if (!glob_match(g->pattern, target)) return 0;
    if (g->n >= MAX_GLOB_RESULTS) {
        g->more = 1;
        return 1;
    }
    if (g->n == g->cap) {
        g->cap = g->cap ? g->cap * 2 : 64;
        g->res = (char **)xrealloc(g->res, g->cap * sizeof *g->res);
    }
    g->res[g->n++] = xstrdup(path);
    return 0;
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

int tool_glob(const json_value *in, buf_t *out)
{
    const char *pat = json_get_str(in, "pattern", NULL);
    const char *p = json_get_str(in, "path", ".");
    char *root;
    glob_ctx g;
    size_t i;
    if (!pat || !*pat) {
        buf_puts(out, "Error: missing required string parameter 'pattern'");
        return -1;
    }
    root = tool_path(*p ? p : ".");
    if (!tc_is_dir(root)) {
        buf_printf(out, "Error: %s is not a directory", p);
        free(root);
        return -1;
    }
    memset(&g, 0, sizeof g);
    if (pat[0] == '.' && pat[1] == '/') pat += 2;
    g.pattern = pat;
    walk_tree(root, glob_cb, &g);
    free(root);
    if (g.n) qsort(g.res, g.n, sizeof *g.res, cmp_str);
    for (i = 0; i < g.n; i++) {
        if (strcmp(p, ".") != 0 && *p) buf_printf(out, "%s/%s\n", p, g.res[i]);
        else buf_printf(out, "%s\n", g.res[i]);
        free(g.res[i]);
    }
    free(g.res);
    if (g.more) buf_printf(out, "... (more than %d results; narrow the pattern)\n",
                           MAX_GLOB_RESULTS);
    if (g.n == 0) buf_puts(out, "No files matched.");
    return 0;
}

/* ---------------- grep ---------------- */

typedef struct {
    regex_t re;
    const char *root;
    const char *include;
    buf_t *out;
    int matches;
    int files;
} grep_ctx;

static void grep_file(grep_ctx *g, const char *full, const char *display)
{
    size_t len, i, check;
    char *data = tc_read_file(full, &len);
    char *s, *end;
    long lineno = 1;
    if (!data) return;
    if (len > MAX_GREP_FILE) {
        free(data);
        return;
    }
    check = len < 8192 ? len : 8192;
    for (i = 0; i < check; i++)
        if (data[i] == 0) {
            free(data);
            return;
        }
    g->files++;
    s = data;
    end = data + len;
    while (s < end && g->matches < MAX_GREP_MATCHES) {
        char *nl = memchr(s, '\n', (size_t)(end - s));
        char save = 0;
        if (nl) {
            save = *nl;
            *nl = 0;
        }
        if (regexec(&g->re, s, 0, NULL, 0) == 0) {
            size_t ll = strlen(s);
            buf_printf(g->out, "%s:%ld:", display, lineno);
            buf_append(g->out, s, ll > 300 ? 300 : ll);
            if (ll > 300) buf_puts(g->out, "...");
            buf_putc(g->out, '\n');
            g->matches++;
        }
        if (nl) *nl = save;
        lineno++;
        s = nl ? nl + 1 : end;
    }
    free(data);
}

static int grep_cb(void *ud, const char *path, int is_dir)
{
    grep_ctx *g = (grep_ctx *)ud;
    char full[4096], disp[4096];
    const char *base;
    if (is_dir) return 0;
    base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (g->include && !glob_match(g->include, base) && !glob_match(g->include, path))
        return 0;
    snprintf(full, sizeof full, "%s/%s", g->root, path);
    if (strcmp(g->root, ".") == 0) tc_strlcpy(disp, path, sizeof disp);
    else snprintf(disp, sizeof disp, "%s/%s", g->root, path);
    grep_file(g, full, disp);
    return g->matches >= MAX_GREP_MATCHES;
}

int tool_grep(const json_value *in, buf_t *out)
{
    const char *pat = json_get_str(in, "pattern", NULL);
    const char *p = json_get_str(in, "path", ".");
    grep_ctx g;
    char *root;
    int flags = REG_EXTENDED | REG_NOSUB, rc;
    if (!pat || !*pat) {
        buf_puts(out, "Error: missing required string parameter 'pattern'");
        return -1;
    }
    memset(&g, 0, sizeof g);
    if (json_get_bool(in, "ignore_case", 0)) flags |= REG_ICASE;
    rc = regcomp(&g.re, pat, flags);
    if (rc != 0) {
        char eb[256];
        regerror(rc, &g.re, eb, sizeof eb);
        buf_printf(out, "Error: invalid regex: %s", eb);
        return -1;
    }
    root = tool_path(*p ? p : ".");
    g.root = root;
    g.include = json_get_str(in, "include", NULL);
    if (g.include && !*g.include) g.include = NULL;
    g.out = out;
    if (tc_is_dir(root)) {
        walk_tree(root, grep_cb, &g);
    } else if (tc_file_exists(root)) {
        grep_file(&g, root, p);
    } else {
        buf_printf(out, "Error: %s does not exist", p);
        regfree(&g.re);
        free(root);
        return -1;
    }
    regfree(&g.re);
    free(root);
    if (g.matches >= MAX_GREP_MATCHES)
        buf_printf(out, "... (stopped after %d matches; refine the pattern)\n",
                   MAX_GREP_MATCHES);
    if (g.matches == 0) buf_puts(out, "No matches.");
    return 0;
}
