/* repomap.c - compact map of a project: source files and their top-level definitions.
   No ctags: simple per-language line patterns, good enough to orient a model. */
#include "repomap.h"
#include "compat.h"
#include "tools/tools.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define RM_MAX_FILES 4000
#define RM_MAX_FILE_BYTES (512 * 1024)

static const char *const SRC_EXT[] = {
    "c", "h", "cc", "cpp", "cxx", "hpp", "hh", "m", "mm", "py", "js", "jsx", "mjs",
    "ts", "tsx", "go", "rs", "java", "kt", "swift", "cs", "rb", "php", "sh", "lua",
    "pl", "scala", "dart", "ex", "exs", "zig", "vue", "svelte", NULL};

static const char *const SKIP_DIRS[] = {
    "vendor", "third_party", "thirdparty", "external", "deps", "build", "dist", "out",
    "target", "bin", "obj", "venv", "env", "site-packages", "Pods", "DerivedData",
    "coverage", "plans", "research", NULL};

static int is_ident(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '_' || c == '$';
}

static const char *file_ext(const char *path)
{
    const char *slash = strrchr(path, '/'), *dot = strrchr(path, '.');
    if (!dot || (slash && dot < slash) || dot == path || (slash && dot == slash + 1))
        return "";
    return dot + 1;
}

static int is_source(const char *path)
{
    const char *e = file_ext(path);
    int i;
    for (i = 0; SRC_EXT[i]; i++)
        if (strcmp(e, SRC_EXT[i]) == 0) return 1;
    return 0;
}

/* copy identifier starting at s into out; returns its length */
static size_t ident_at(const char *s, const char *end, char *out, size_t outlen)
{
    size_t n = 0;
    while (s + n < end && is_ident(s[n])) n++;
    if (n >= outlen) n = outlen - 1;
    memcpy(out, s, n);
    out[n] = 0;
    return n;
}

/* "kw name": if line (after optional leading words in mods) starts with kw followed by
   space, return pointer to the name, else NULL. */
static const char *after_kw(const char *s, const char *end, const char *kw)
{
    size_t k = strlen(kw);
    if ((size_t)(end - s) > k && memcmp(s, kw, k) == 0 && (s[k] == ' ' || s[k] == '\t')) {
        s += k;
        while (s < end && (*s == ' ' || *s == '\t')) s++;
        return s;
    }
    return NULL;
}

static const char *skip_words(const char *s, const char *end, const char *const *words)
{
    int again = 1;
    while (again) {
        int i;
        again = 0;
        for (i = 0; words[i]; i++) {
            const char *p = after_kw(s, end, words[i]);
            if (p) {
                s = p;
                again = 1;
                break;
            }
        }
    }
    return s;
}

static const char *const C_NOT_FUNC[] = {"if", "for", "while", "switch", "return", "else",
                                         "do", "sizeof", "case", "goto", NULL};

/* C-like function definition starting at column 0: "type name(args)" without ';' */
static int c_func(const char *s, const char *end, char *name, size_t namelen)
{
    const char *paren, *p, *q;
    int i;
    if (s >= end || !(is_ident(*s) || *s == '*')) return 0;
    if (*s == '#') return 0;
    for (paren = s; paren < end && *paren != '('; paren++)
        if (*paren == '=' || *paren == ';' || *paren == '"' || *paren == '{') return 0;
    if (paren >= end) return 0;
    {
        int depth = 0;
        for (p = paren; p < end; p++) depth += (*p == '(') - (*p == ')');
        for (p = end - 1; p > paren && (*p == ' ' || *p == '\t' || *p == '\r'); p--) {}
        /* "type name(a," continuing on the next line is a definition (or a
           multi-line prototype - acceptable); otherwise ';' or ',' ends a declaration */
        if (depth <= 0 && (*p == ';' || *p == ',')) return 0;
    }
    q = paren;
    while (q > s && (q[-1] == ' ' || q[-1] == '\t')) q--;
    p = q;
    while (p > s && is_ident(p[-1])) p--;
    if (p == q) return 0;
    if (p == s) return 0; /* no return type: a call or macro use */
    ident_at(p, q, name, namelen);
    for (i = 0; C_NOT_FUNC[i]; i++)
        if (strcmp(name, C_NOT_FUNC[i]) == 0) return 0;
    if (strncmp(s, "typedef", 7) == 0) return 0;
    return 1;
}

static void add_sym(buf_t *out, int *count, int max, const char *name, int line,
                    int with_lines)
{
    if (!*name) return;
    if (max >= 0 && *count >= max) {
        (*count)++;
        return;
    }
    if (*count) buf_puts(out, ", ");
    buf_puts(out, name);
    if (with_lines) buf_printf(out, ":%d", line);
    (*count)++;
}

int repomap_symbols(const char *ext, const char *text, size_t len, int with_lines,
                    int max, buf_t *out)
{
    static const char *const JS_MODS[] = {"export", "default", "async", "declare",
                                          "abstract", NULL};
    static const char *const GEN_MODS[] = {"public", "private", "protected", "internal",
        "static", "final", "abstract", "sealed", "open", "override", "partial", "data",
        "pub", "pub(crate)", "async", "unsafe", "export", "inline", NULL};
    const char *s = text, *tend = text + len;
    int line = 0, count = 0;
    int is_c = 0, is_hdr = 0, lang = 0;
    enum { L_C = 1, L_PY, L_JS, L_GO, L_RS, L_GEN, L_SH, L_RB };
    if (!strcmp(ext, "h") || !strcmp(ext, "hpp") || !strcmp(ext, "hh")) is_hdr = 1;
    if (is_hdr || !strcmp(ext, "c") || !strcmp(ext, "cc") || !strcmp(ext, "cpp") ||
        !strcmp(ext, "cxx") || !strcmp(ext, "m") || !strcmp(ext, "mm"))
        is_c = 1, lang = L_C;
    else if (!strcmp(ext, "py")) lang = L_PY;
    else if (!strcmp(ext, "js") || !strcmp(ext, "jsx") || !strcmp(ext, "mjs") ||
             !strcmp(ext, "ts") || !strcmp(ext, "tsx") || !strcmp(ext, "vue") ||
             !strcmp(ext, "svelte"))
        lang = L_JS;
    else if (!strcmp(ext, "go")) lang = L_GO;
    else if (!strcmp(ext, "rs")) lang = L_RS;
    else if (!strcmp(ext, "sh")) lang = L_SH;
    else if (!strcmp(ext, "rb")) lang = L_RB;
    else lang = L_GEN;
    (void)is_c;
    while (s < tend) {
        const char *e = memchr(s, '\n', (size_t)(tend - s));
        const char *p;
        char name[96];
        if (!e) e = tend;
        line++;
        name[0] = 0;
        switch (lang) {
        case L_C:
            if (is_hdr) {
                /* "} name;" closing a typedef, "typedef ... name;" one-liners */
                if (s[0] == '}' && s + 1 < e) {
                    p = s + 1;
                    while (p < e && (*p == ' ' || *p == '\t')) p++;
                    ident_at(p, e, name, sizeof name);
                } else if (!strncmp(s, "struct ", 7) || !strncmp(s, "class ", 6)) {
                    p = s + (s[0] == 's' ? 7 : 6);
                    if (memchr(p, ';', (size_t)(e - p)) == NULL) ident_at(p, e, name, sizeof name);
                }
            } else if (!c_func(s, e, name, sizeof name) ||
                       (max >= 0 && !strncmp(s, "static ", 7))) {
                name[0] = 0; /* limited map: only the file's public functions */
            }
            break;
        case L_PY:
            if ((p = after_kw(s, e, "def")) || (p = after_kw(s, e, "class")) ||
                (p = after_kw(s, e, "async def")))
                ident_at(p, e, name, sizeof name);
            else if (!strncmp(s, "    def ", 8))
                ident_at(s + 8, e, name, sizeof name);
            break;
        case L_JS:
            p = skip_words(s, e, JS_MODS);
            {
                const char *q;
                if ((q = after_kw(p, e, "function")) || (q = after_kw(p, e, "function*")) ||
                    (q = after_kw(p, e, "class")) || (q = after_kw(p, e, "interface")) ||
                    (q = after_kw(p, e, "type")) || (q = after_kw(p, e, "enum")))
                    ident_at(q, e, name, sizeof name);
                else if (p != s && ((q = after_kw(p, e, "const")) || (q = after_kw(p, e, "let"))))
                    ident_at(q, e, name, sizeof name); /* exported const */
            }
            break;
        case L_GO:
            if ((p = after_kw(s, e, "func"))) {
                if (*p == '(') { /* method: func (r *T) Name( */
                    p = memchr(p, ')', (size_t)(e - p));
                    if (p) {
                        p++;
                        while (p < e && *p == ' ') p++;
                    }
                }
                if (p) ident_at(p, e, name, sizeof name);
            } else if ((p = after_kw(s, e, "type"))) {
                ident_at(p, e, name, sizeof name);
            }
            break;
        case L_RS:
            p = skip_words(s, e, GEN_MODS);
            {
                const char *q;
                if ((q = after_kw(p, e, "fn")) || (q = after_kw(p, e, "struct")) ||
                    (q = after_kw(p, e, "enum")) || (q = after_kw(p, e, "trait")) ||
                    (q = after_kw(p, e, "mod")))
                    ident_at(q, e, name, sizeof name);
                else if (s[0] != ' ' && (q = after_kw(p, e, "impl")))
                    ident_at(q, e, name, sizeof name);
                else if (!strncmp(s, "    ", 4)) {
                    p = skip_words(s + 4, e, GEN_MODS);
                    if ((q = after_kw(p, e, "fn"))) ident_at(q, e, name, sizeof name);
                }
            }
            break;
        case L_SH:
            if ((p = after_kw(s, e, "function"))) {
                ident_at(p, e, name, sizeof name);
            } else {
                size_t n = ident_at(s, e, name, sizeof name);
                p = s + n;
                while (p < e && *p == ' ') p++;
                if (!(n && p + 1 < e && p[0] == '(' && p[1] == ')')) name[0] = 0;
            }
            break;
        case L_RB:
            p = s;
            while (p < e && *p == ' ') p++;
            if (p - s <= 2) {
                const char *q;
                if ((q = after_kw(p, e, "def")) || (q = after_kw(p, e, "class")) ||
                    (q = after_kw(p, e, "module")))
                    ident_at(q, e, name, sizeof name);
            }
            break;
        default: { /* Java, Kotlin, C#, Swift, PHP, Scala, Dart...: up to 4 spaces */
            const char *q;
            p = s;
            while (p < e && (*p == ' ' || *p == '\t') && p - s < 8) p++;
            if (p - s > 4 || p >= e || *p == '/' || *p == '*') break;
            p = skip_words(p, e, GEN_MODS);
            if ((q = after_kw(p, e, "class")) || (q = after_kw(p, e, "interface")) ||
                (q = after_kw(p, e, "struct")) || (q = after_kw(p, e, "enum")) ||
                (q = after_kw(p, e, "protocol")) || (q = after_kw(p, e, "object")) ||
                (q = after_kw(p, e, "trait")) || (q = after_kw(p, e, "func")) ||
                (q = after_kw(p, e, "fun")) || (q = after_kw(p, e, "function")) ||
                (q = after_kw(p, e, "def")))
                ident_at(q, e, name, sizeof name);
            break;
        }
        }
        if (name[0] && !(name[0] >= '0' && name[0] <= '9'))
            add_sym(out, &count, max, name, line, with_lines);
        s = e < tend ? e + 1 : tend;
    }
    if (max >= 0 && count > max) buf_printf(out, ", ... (+%d)", count - max);
    return count;
}

int repomap_is_source(const char *path) { return is_source(path); }

/* ---- .gitignore (simple subset: names, dir/, *.ext, path/prefix) ---- */
typedef struct {
    char **pat;
    int n;
} ignore_t;

static void ignore_load(ignore_t *ig, const char *root)
{
    char path[1024];
    char *t, *s;
    size_t len;
    memset(ig, 0, sizeof *ig);
    snprintf(path, sizeof path, "%s/.gitignore", root);
    t = tc_read_file(path, &len);
    if (!t) return;
    s = t;
    while (*s) {
        char *e = strchr(s, '\n');
        size_t n;
        if (e) *e = 0;
        n = strlen(s);
        while (n && (s[n - 1] == ' ' || s[n - 1] == '\r' || s[n - 1] == '/')) s[--n] = 0;
        if (*s == '/') s++;
        if (*s && *s != '#' && *s != '!' && ig->n < 200) {
            ig->pat = (char **)xrealloc(ig->pat, (size_t)(ig->n + 1) * sizeof *ig->pat);
            ig->pat[ig->n++] = xstrdup(s);
        }
        if (!e) break;
        s = e + 1;
    }
    free(t);
}

static void ignore_free(ignore_t *ig)
{
    int i;
    for (i = 0; i < ig->n; i++) free(ig->pat[i]);
    free(ig->pat);
}

static int ignored(const ignore_t *ig, const char *rel)
{
    const char *base = strrchr(rel, '/');
    int i;
    base = base ? base + 1 : rel;
    for (i = 0; i < ig->n; i++) {
        const char *p = ig->pat[i];
        size_t n = strlen(p);
        if (strchr(p, '/')) {
            if (!strncmp(rel, p, n) && (rel[n] == 0 || rel[n] == '/')) return 1;
            if (glob_match(p, rel)) return 1;
        } else if (glob_match(p, base)) {
            return 1;
        }
    }
    return 0;
}

/* ---- walk ---- */
typedef struct {
    ignore_t ig;
    char **files;
    int n;
    const char *prefix; /* sub dir relative to root, "" for all */
} collect_t;

static int collect_cb(void *ud, const char *path, int is_dir)
{
    collect_t *c = (collect_t *)ud;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    (void)is_dir;
    if (c->n >= RM_MAX_FILES) return 1;
    /* walk_tree reports the directory first but cannot be told to skip it, so filter
       by every path component */
    {
        const char *s = path;
        while (*s) {
            const char *e = strchr(s, '/');
            size_t n = e ? (size_t)(e - s) : strlen(s);
            int i;
            if (e || is_dir) { /* a directory component */
                if (s[0] == '.') return is_dir ? 2 : 0;
                for (i = 0; SKIP_DIRS[i]; i++)
                    if (strlen(SKIP_DIRS[i]) == n && !strncmp(s, SKIP_DIRS[i], n))
                        return is_dir ? 2 : 0;
            }
            if (!e) break;
            s = e + 1;
        }
    }
    if (is_dir) return ignored(&c->ig, path) ? 2 : 0;
    if (base[0] == '.') return 0;
    if (!is_source(path) || ignored(&c->ig, path)) return 0;
    {
        /* any ignored parent directory */
        char tmp[1024];
        char *sl;
        tc_strlcpy(tmp, path, sizeof tmp);
        while ((sl = strrchr(tmp, '/')) != NULL) {
            *sl = 0;
            if (ignored(&c->ig, tmp)) return 0;
        }
    }
    c->files = (char **)xrealloc(c->files, (size_t)(c->n + 1) * sizeof *c->files);
    c->files[c->n++] = xstrdup(path);
    return 0;
}

static int cmp_path(const void *a, const void *b)
{
    const char *x = *(const char *const *)a, *y = *(const char *const *)b;
    /* files of a directory before its subdirectories */
    int dx = (int)(strchr(x, '/') != NULL), dy = (int)(strchr(y, '/') != NULL);
    if (dx != dy) return dx - dy;
    return strcmp(x, y);
}

static void render(collect_t *c, const char *root, int max_syms, int with_lines, buf_t *out)
{
    int i;
    for (i = 0; i < c->n; i++) {
        char full[2048];
        size_t len = 0;
        struct stat st;
        buf_puts(out, c->files[i]);
        if (max_syms != 0) {
            snprintf(full, sizeof full, "%s/%s", root, c->files[i]);
            if (stat(full, &st) == 0 && st.st_size <= RM_MAX_FILE_BYTES) {
                char *t = tc_read_file(full, &len);
                if (t) {
                    buf_t syms;
                    buf_init(&syms);
                    if (repomap_symbols(file_ext(c->files[i]), t, len, with_lines, max_syms,
                                        &syms) > 0) {
                        buf_puts(out, ": ");
                        buf_append(out, syms.p, syms.len);
                    }
                    buf_free(&syms);
                    free(t);
                }
            }
        }
        buf_putc(out, '\n');
    }
}

static void render_dirs(collect_t *c, buf_t *out)
{
    int i, j;
    char cur[1024] = "";
    int count = 0;
    for (i = 0; i <= c->n; i++) {
        char dir[1024] = ".";
        if (i < c->n) {
            const char *sl = strrchr(c->files[i], '/');
            if (sl) {
                size_t n = (size_t)(sl - c->files[i]);
                if (n >= sizeof dir) n = sizeof dir - 1;
                memcpy(dir, c->files[i], n);
                dir[n] = 0;
            }
        }
        if (i == c->n || strcmp(dir, cur) != 0) {
            if (count) {
                buf_printf(out, "%s/ (%d source files: ", cur, count);
                for (j = i - count; j < i && j < i - count + 6; j++) {
                    const char *b = strrchr(c->files[j], '/');
                    buf_printf(out, "%s%s", j > i - count ? ", " : "", b ? b + 1 : c->files[j]);
                }
                buf_puts(out, count > 6 ? ", ...)\n" : ")\n");
            }
            tc_strlcpy(cur, dir, sizeof cur);
            count = 0;
        }
        count++;
    }
}

int repomap_build(const char *root, const char *sub, size_t budget, int with_lines,
                  buf_t *out)
{
    collect_t c;
    char start[2048];
    static const int LEVELS[] = {-1, 24, 12, 6, 3, 0};
    int i, li;
    if (!root || !*root) root = ".";
    memset(&c, 0, sizeof c);
    ignore_load(&c.ig, root);
    if (sub && *sub && strcmp(sub, ".") != 0) {
        snprintf(start, sizeof start, "%s/%s", root, sub);
        c.prefix = sub;
    } else {
        tc_strlcpy(start, root, sizeof start);
        c.prefix = "";
    }
    walk_tree(start, collect_cb, &c);
    if (c.prefix[0]) { /* make paths relative to root again */
        for (i = 0; i < c.n; i++) {
            buf_t b;
            buf_init(&b);
            buf_printf(&b, "%s/%s", c.prefix, c.files[i]);
            free(c.files[i]);
            c.files[i] = buf_detach(&b);
        }
    }
    qsort(c.files, (size_t)c.n, sizeof *c.files, cmp_path);
    for (li = 0; li < (int)(sizeof LEVELS / sizeof LEVELS[0]); li++) {
        buf_t tmp;
        buf_init(&tmp);
        render(&c, root, LEVELS[li], with_lines, &tmp);
        if (tmp.len <= budget || budget == 0) {
            buf_append(out, tmp.p ? tmp.p : "", tmp.len);
            buf_free(&tmp);
            goto done;
        }
        buf_free(&tmp);
    }
    {
        buf_t tmp;
        buf_init(&tmp);
        render_dirs(&c, &tmp);
        tool_truncate(&tmp, budget);
        buf_append(out, tmp.p ? tmp.p : "", tmp.len);
        buf_free(&tmp);
    }
done:
    for (i = 0; i < c.n; i++) free(c.files[i]);
    free(c.files);
    ignore_free(&c.ig);
    return c.n;
}

/* tool: repo_map {path?} */
int tool_repo_map(const json_value *in, buf_t *out)
{
    const char *sub = json_get_str(in, "path", "");
    int n;
    if (sub[0] == '/' || strstr(sub, "..")) {
        buf_puts(out, "Error: path must be a subdirectory of the project");
        return -1;
    }
    while (sub[0] == '.' && sub[1] == '/') sub += 2;
    n = repomap_build(".", sub, (size_t)tool_output_limit(), 1, out);
    if (n == 0) {
        buf_puts(out, "No source files found");
        return 0;
    }
    buf_printf(out, "[%d source files; vendor/build/hidden and .gitignore'd dirs skipped]\n", n);
    return 0;
}
