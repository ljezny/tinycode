/* tool_fs.c - read_file, write_file, edit_file, list_dir */
#include "tools.h"
#include "../compat.h"
#include "../pdf.h"
#include "../repomap.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define MAX_LINE_CHARS 2000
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

static int read_symbol(const char *p, const char *sym, const char *data, size_t len, buf_t *out);
static int read_outline(const char *p, const char *data, size_t len, buf_t *out);
static int is_markdown(const char *p);
static int md_is_long(const char *data, size_t len);
static long md_show(const char *data, size_t len, long first, long last, buf_t *out);
static int read_md_outline(const char *p, const char *data, size_t len, buf_t *out);
static int read_md_section(const char *p, const char *sym, const char *data, size_t len,
                           buf_t *out);
static long count_lines(const char *data, size_t len);

/* Append lines offset.. (at most limit) of text with cat -n style numbers. */
static void number_lines(const char *data, size_t len, long offset, long limit, buf_t *out)
{
    long lineno = 1, shown = 0, total;
    const char *s = data, *end = data + len;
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
}

static int has_pdf_ext(const char *p)
{
    size_t n = strlen(p);
    return n > 4 && p[n - 4] == '.' && (p[n - 3] | 0x20) == 'p' && (p[n - 2] | 0x20) == 'd' &&
           (p[n - 1] | 0x20) == 'f';
}

/* PDF: extract the text (optionally of some pages) and number its lines. */
static int read_pdf(const json_value *in, const char *p, const char *data, size_t len,
                    long offset, long limit, buf_t *out)
{
    int first = 0, last = 0, total;
    const char *spec = json_get_str(in, "pages", NULL);
    char err[256];
    buf_t txt;
    if (spec && *spec) {
        if (pdf_parse_pages(spec, &first, &last) != 0) {
            buf_printf(out, "Error: invalid pages '%s' (use e.g. \"3\" or \"2-5\")", spec);
            return -1;
        }
    } else {
        double pn = json_get_num(in, "pages", 0);
        if (pn >= 1) first = last = (int)pn;
    }
    buf_init(&txt);
    total = pdf_to_text(data, len, first, last, &txt, err, sizeof err);
    if (total < 0) {
        buf_printf(out, "Error: cannot extract text from %s: %s", p, err);
        buf_free(&txt);
        return -1;
    }
    if (first > total) {
        buf_printf(out, "Error: %s has only %d page%s", p, total, total == 1 ? "" : "s");
        buf_free(&txt);
        return -1;
    }
    if (first < 1) first = 1;
    if (last < 1 || last > total) last = total;
    buf_printf(out, "[PDF, %d page%s; text of page%s %d", total, total == 1 ? "" : "s",
               first == last ? "" : "s", first);
    if (last != first) buf_printf(out, "-%d", last);
    buf_puts(out, " (extracted text only, no OCR; use pages=\"N-M\" for a range)]\n");
    number_lines(txt.p ? txt.p : "", txt.len, offset, limit, out);
    buf_free(&txt);
    return 0;
}

int tool_read_file(const json_value *in, buf_t *out)
{
    const char *p;
    char *path, *data;
    size_t len, i, check;
    long offset = (long)json_get_num(in, "offset", 1);
    long limit = (long)json_get_num(in, "limit", tool_read_lines());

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
    if (offset < 1) offset = 1;
    if (limit < 1) limit = tool_read_lines();
    if ((len >= 5 && memcmp(data, "%PDF-", 5) == 0) || (has_pdf_ext(p) && pdf_is_pdf(data, len))) {
        int rc = read_pdf(in, p, data, len, offset, limit, out);
        free(data);
        return rc;
    }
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
    {
        const char *sym = json_get_str(in, "symbol", NULL);
        if (sym && *sym) {
            int rc = is_markdown(p) ? read_md_section(p, sym, data, len, out)
                                    : read_symbol(p, sym, data, len, out);
            free(data);
            return rc;
        }
        if (!json_get(in, "offset") && !json_get(in, "limit") &&
            (read_outline(p, data, len, out) || read_md_outline(p, data, len, out))) {
            free(data);
            return 0;
        }
    }
    if (!json_get(in, "limit") && tool_outline_lines() > 0 && repomap_is_source(p) &&
        count_lines(data, len) > tool_outline_lines() && limit > 80) {
        number_lines(data, len, offset, 80, out); /* a part, not the rest of a long file */
        if (out->len && out->p[out->len - 1] == ')')
            buf_puts(out, " - or read a definition by name with symbol");
    } else if (is_markdown(p) && md_is_long(data, len)) {
        long total = count_lines(data, len), want = offset + limit - 1, last;
        if (want > total) want = total;
        if (offset > total) {
            buf_printf(out, "(file has only %ld lines)", total);
        } else {
            last = md_show(data, len, offset, want, out);
            if (last < total)
                buf_printf(out, "... (%ld more lines; use offset=%ld to continue, or read a "
                                "section by its heading with symbol)", total - last, last + 1);
        }
    } else if (tool_outline_lines() > 0 && repomap_is_source(p) &&
               count_lines(data, len) > tool_outline_lines() && limit > tool_outline_lines()) {
        /* a range asked for is a part too: no more than a file that is returned whole */
        number_lines(data, len, offset, tool_outline_lines(), out);
        if (out->len && out->p[out->len - 1] == ')')
            buf_printf(out, " - one read returns at most %ld lines of a long file: read on "
                            "only if you need it, or a definition by name with symbol",
                       tool_outline_lines());
    } else {
        number_lines(data, len, offset, limit, out);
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
    if (!strncmp(content, "[tinycode: ", 11)) {
        buf_puts(out, "Error: that is a note tinycode left in place of old file content, not "
                      "content. Write the real content of the file.");
        return -1;
    }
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

/* remember: one bullet into the "## Notes" section of TINYCODE.md (created when missing;
   the section when missing is added at the end). */
int tool_remember(const json_value *in, buf_t *out)
{
    static const char HEAD[] = "## Notes";
    const char *note, *p, *e, *sec = NULL, *at;
    char *data;
    size_t len = 0, i;
    buf_t item, nb;
    if (need_str(in, "note", &note, out)) return -1;
    while (*note == ' ' || *note == '\n' || *note == '\t' || *note == '-') note++;
    e = note + strlen(note);
    while (e > note && (e[-1] == ' ' || e[-1] == '\n' || e[-1] == '\t' || e[-1] == '\r')) e--;
    if (e == note) {
        buf_puts(out, "Error: the note is empty.");
        return -1;
    }
    buf_init(&item); /* "- note"; further lines indented so they stay in the bullet */
    buf_puts(&item, "- ");
    for (p = note; p < e; p++) {
        if (*p == '\r') continue;
        buf_putc(&item, *p);
        if (*p == '\n') buf_puts(&item, "  ");
    }
    data = tc_read_file(TC_MEMORY_FILE, &len);
    if (data && strstr(data, buf_str(&item))) {
        buf_printf(out, "Already in %s.", TC_MEMORY_FILE);
        buf_free(&item);
        free(data);
        return 0;
    }
    /* the Notes section: a line that is exactly the heading */
    for (p = data; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : p + strlen(p)) {
        size_t l = strcspn(p, "\r\n");
        if (l == sizeof HEAD - 1 && !strncmp(p, HEAD, l)) sec = p;
    }
    buf_init(&nb);
    if (sec) { /* insert at the end of the section: before the next heading or the end */
        at = data + len;
        for (p = strchr(sec, '\n'); p; p = strchr(p + 1, '\n'))
            if (p[1] == '#') {
                at = p + 1;
                break;
            }
        i = (size_t)(at - data);
        while (i > 0 && (data[i - 1] == '\n' || data[i - 1] == '\r')) i--; /* blank lines */
        buf_append(&nb, data, i);
        buf_printf(&nb, "\n%s\n", buf_str(&item));
        if (*at) buf_printf(&nb, "\n%s", at);
    } else {
        if (data && len) {
            buf_append(&nb, data, len);
            buf_puts(&nb, data[len - 1] == '\n' ? "\n" : "\n\n");
        } else {
            buf_puts(&nb, "# Project notes\n\n");
        }
        buf_printf(&nb, "%s\n\n%s\n", HEAD, buf_str(&item));
    }
    free(data);
    if (tc_write_file(TC_MEMORY_FILE, buf_str(&nb), nb.len) != 0) {
        buf_printf(out, "Error: cannot write %s: %s", TC_MEMORY_FILE, strerror(errno));
        buf_free(&item);
        buf_free(&nb);
        return -1;
    }
    buf_printf(out, "Saved to %s (section %s). It is part of your instructions from now on.",
               TC_MEMORY_FILE, HEAD);
    buf_free(&item);
    buf_free(&nb);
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

/* Lines first..last of text with the numbers read_file prints, without a trailer. */
static void show_lines(const char *data, size_t len, long first, long last, buf_t *out)
{
    long lineno = 1;
    const char *s = data, *end = data + len;
    while (s < end && lineno <= last) {
        const char *nl = memchr(s, '\n', (size_t)(end - s));
        const char *le = nl ? nl : end;
        if (lineno >= first) {
            size_t ll = (size_t)(le - s);
            if (ll && s[ll - 1] == '\r') ll--;
            buf_printf(out, "%6ld\t", lineno);
            if (ll > 300) {
                buf_append(out, s, 300);
                buf_puts(out, "... [line truncated]");
            } else {
                buf_append(out, s, ll);
            }
            buf_putc(out, '\n');
        }
        lineno++;
        s = nl ? nl + 1 : end;
    }
}


static const char *path_ext(const char *p)
{
    const char *slash = strrchr(p, '/'), *dot = strrchr(p, '.');
    return dot && (!slash || dot > slash) ? dot + 1 : "";
}

static long count_lines(const char *data, size_t len)
{
    long n = 0;
    size_t i;
    for (i = 0; i < len; i++)
        if (data[i] == '\n') n++;
    if (len && data[len - 1] != '\n') n++;
    return n;
}

/* start of line n (1-based) of text, or its end */
static const char *line_at(const char *data, size_t len, long n)
{
    const char *s = data, *end = data + len;
    while (n > 1 && s < end) {
        const char *nl = memchr(s, '\n', (size_t)(end - s));
        if (!nl) return end;
        s = nl + 1;
        n--;
    }
    return s;
}

static int line_indent(const char *s, const char *end)
{
    int n = 0;
    while (s < end && (*s == ' ' || *s == '\t')) n += *s == '\t' ? 4 : 1, s++;
    return s < end && *s != '\n' && *s != '\r' ? n : -1; /* -1: a blank line */
}

/* Last line of the definition that starts at line `from`: the matching closing brace when
   it opens one within three lines, otherwise the line before the next one that is not
   indented deeper (Python, Ruby). At most 400 lines. */
static long def_end(const char *data, size_t len, long from, long total)
{
    const char *end = data + len, *s = line_at(data, len, from), *p;
    int ind = line_indent(s, end), depth = 0, opened = 0;
    long line = from, last = from;
    for (p = s; p < end && line < from + 400; p++) {
        if (*p == '{') depth++, opened = 1;
        else if (*p == '}' && opened && --depth == 0) return line;
        else if (*p == '\n') {
            line++;
            if (!opened && line > from + 3) break;
        }
    }
    if (opened) return line < total ? line : total;
    for (line = from + 1, p = line_at(data, len, from + 1); p < end && line < from + 400; line++) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        int li = line_indent(p, end);
        if (li >= 0 && li <= ind) break;
        if (li >= 0) last = line;
        p = nl ? nl + 1 : end;
    }
    return last;
}

static int read_one_symbol(const char *p, const char *sym, const char *data, size_t len,
                           buf_t *out);

/* read_file symbol=...: the lines of one definition, or of several ("load,play") */
static int read_symbol(const char *p, const char *sym, const char *data, size_t len, buf_t *out)
{
    const char *s = sym;
    int found = 0, asked = 0;
    while (*s) {
        const char *e = s + strcspn(s, ",; ");
        char name[96];
        size_t n = (size_t)(e - s);
        if (n && n < sizeof name && asked < 8) {
            memcpy(name, s, n);
            name[n] = 0;
            if (n > 2 && name[n - 1] == ')' && name[n - 2] == '(') name[n - 2] = 0; /* play() */
            if (asked++) buf_puts(out, "\n");
            if (read_one_symbol(p, name, data, len, out) == 0) found++;
        }
        s = e + strspn(e, ",; ");
    }
    return found ? 0 : -1;
}

static int read_one_symbol(const char *p, const char *sym, const char *data, size_t len,
                           buf_t *out)
{
    buf_t syms;
    const char *s;
    size_t sl = strlen(sym);
    long total = count_lines(data, len), first = 0, others[8];
    int nother = 0, i;
    buf_init(&syms);
    repomap_symbols(path_ext(p), data, len, 1, -1, &syms);
    for (s = buf_str(&syms); s && *s;) {
        const char *e = strchr(s, ','), *colon;
        size_t n = e ? (size_t)(e - s) : strlen(s);
        colon = memchr(s, ':', n);
        if (colon && (size_t)(colon - s) == sl && !memcmp(s, sym, sl)) {
            long ln = atol(colon + 1);
            if (!first) first = ln;
            else if (nother < 8) others[nother++] = ln;
        }
        if (!e) break;
        s = e + 1;
        while (*s == ' ') s++;
    }
    if (!first) {
        buf_printf(out, "Error: no definition named '%s' in %s.", sym, p);
        if (syms.len) buf_printf(out, " It has: %s", buf_str(&syms));
        buf_free(&syms);
        return -1;
    }
    buf_free(&syms);
    {
        long from = first, to = def_end(data, len, first, total);
        while (from > 1 && first - from < 12) { /* the comment right above belongs to it */
            const char *l = line_at(data, len, from - 1), *le = data + len;
            while (l < le && (*l == ' ' || *l == '\t')) l++;
            if (l < le && (*l == '/' || *l == '*' || *l == '#' || *l == '@')) from--;
            else break;
        }
        {
            long cap = tool_outline_lines();
            if (cap > 0 && to - from + 1 > cap) { /* one read stays small: a part of it */
                buf_printf(out, "[%s, definition %s: lines %ld-%ld of %ld - %ld lines, too "
                                "long for one read. Its first %ld lines:]\n", p, sym, from, to,
                           total, to - from + 1, cap);
                show_lines(data, len, from, from + cap - 1, out);
                buf_printf(out, "(the definition goes on to line %ld: read the part you need "
                                "with offset/limit, e.g. offset=%ld)\n", to, from + cap);
            } else {
                buf_printf(out, "[%s, definition %s: lines %ld-%ld of %ld]\n", p, sym, from, to,
                           total);
                show_lines(data, len, from, to, out);
            }
        }
        if (nother) {
            buf_printf(out, "(the name is also defined at line%s", nother > 1 ? "s" : "");
            for (i = 0; i < nother; i++) buf_printf(out, "%s %ld", i ? "," : "", others[i]);
            buf_puts(out, " - read those with offset/limit)");
        }
    }
    return 0;
}

/* ---- documents: a long Markdown file is read as its headings, then section by section ---- */

#define MD_MAX 64

typedef struct {
    long from, to;      /* lines, the heading included */
    int level;
    const char *title;  /* in the file's text */
    size_t tlen;
} md_sec;

static int is_markdown(const char *p)
{
    const char *e = path_ext(p);
    return e && (!strcasecmp(e, "md") || !strcasecmp(e, "markdown"));
}

/* The headings ("#".."######", outside code fences) and the lines each section takes: up
   to the next heading of the same or a higher level. */
static int md_sections(const char *data, size_t len, md_sec *sec, long *total)
{
    const char *s = data, *end = data + len;
    long lineno = 1;
    int n = 0, fence = 0, i, k;
    while (s < end) {
        const char *nl = memchr(s, '\n', (size_t)(end - s));
        const char *le = nl ? nl : end, *t = s;
        if (le - s >= 3 && (!memcmp(s, "```", 3) || !memcmp(s, "~~~", 3))) fence = !fence;
        if (!fence && *t == '#') {
            int lv = 0;
            while (t < le && *t == '#') { t++; lv++; }
            if (lv <= 6 && t < le && *t == ' ' && n < MD_MAX) {
                const char *b = le;
                while (t < le && *t == ' ') t++;
                while (b > t && (b[-1] == ' ' || b[-1] == '\r' || b[-1] == '#')) b--;
                sec[n].from = lineno;
                sec[n].to = 0;
                sec[n].level = lv;
                sec[n].title = t;
                sec[n].tlen = (size_t)(b - t);
                n++;
            }
        }
        lineno++;
        s = nl ? nl + 1 : end;
    }
    *total = lineno - 1;
    for (i = 0; i < n; i++) {
        sec[i].to = *total;
        for (k = i + 1; k < n; k++)
            if (sec[k].level <= sec[i].level) { sec[i].to = sec[k].from - 1; break; }
    }
    return n;
}

static size_t md_room(void) { return (size_t)tool_outline_lines() * 60; } /* 49k: 7.7 kB */

/* Lines first..last, numbered and whole (prose has long lines), as long as they fit. */
static long md_show(const char *data, size_t len, long first, long last, buf_t *out)
{
    const char *s = data, *end = data + len;
    size_t start = out->len, room = md_room();
    long lineno = 1, shown = 0;
    while (s < end && lineno <= last) {
        const char *nl = memchr(s, '\n', (size_t)(end - s));
        const char *le = nl ? nl : end;
        if (lineno >= first) {
            size_t ll = (size_t)(le - s);
            if (ll && s[ll - 1] == '\r') ll--;
            if (shown && out->len - start + ll > room) break;
            buf_printf(out, "%6ld\t", lineno);
            buf_append(out, s, ll > MAX_LINE_CHARS ? MAX_LINE_CHARS : ll);
            buf_putc(out, '\n');
            shown++;
        }
        lineno++;
        s = nl ? nl + 1 : end;
    }
    return first + shown - 1; /* the last line shown */
}

static int md_is_long(const char *data, size_t len)
{
    long max = tool_outline_lines();
    return max > 0 && (count_lines(data, len) > max || len > md_room());
}

/* A long document read without a range: its headings. 0 when it is not one to outline. */
static int read_md_outline(const char *p, const char *data, size_t len, buf_t *out)
{
    md_sec sec[MD_MAX];
    long total;
    int n, i;
    if (!is_markdown(p) || !md_is_long(data, len)) return 0;
    n = md_sections(data, len, sec, &total);
    if (n < 2) return 0;
    buf_printf(out, "[%s has %ld lines - too long to return whole. This is its outline: every "
                    "heading with the lines its section takes. None of the text is shown.]\n",
               p, total);
    if (sec[0].from > 1) buf_printf(out, "1-%ld\t(text before the first heading)\n", sec[0].from - 1);
    for (i = 0; i < n; i++) {
        buf_printf(out, "%ld-%ld\t", sec[i].from, sec[i].to);
        buf_append(out, "######", (size_t)sec[i].level);
        buf_printf(out, " %.*s\n", (int)(sec[i].tlen > 120 ? 120 : sec[i].tlen), sec[i].title);
    }
    {
        const md_sec *ex = &sec[n - 1];
        buf_printf(out, "Read the sections you need by their heading, several in one call "
                        "separated by ';' - e.g. read_file(path=\"%s\", symbol=\"%.*s\"). Do "
                        "not read the document from its start to its end.",
                   p, (int)(ex->tlen > 80 ? 80 : ex->tlen), ex->title);
    }
    return 1;
}

/* read_file symbol=... of a document: the sections with those headings. */
static int read_md_section(const char *p, const char *sym, const char *data, size_t len,
                           buf_t *out)
{
    md_sec sec[MD_MAX];
    long total;
    int n = md_sections(data, len, sec, &total), found = 0, asked = 0, i, pass;
    const char *s = sym;
    while (*s) {
        const char *e = s + strcspn(s, ";"), *a = s, *b = e;
        int hit = -1;
        while (a < b && (*a == ' ' || *a == '#')) a++;
        while (b > a && b[-1] == ' ') b--;
        for (pass = 0; pass < 2 && hit < 0 && b > a; pass++) /* the heading, then a part of it */
            for (i = 0; i < n && hit < 0; i++) {
                size_t wl = (size_t)(b - a), k;
                if (pass == 0 && sec[i].tlen == wl && !strncasecmp(sec[i].title, a, wl)) hit = i;
                for (k = 0; pass == 1 && hit < 0 && k + wl <= sec[i].tlen; k++)
                    if (!strncasecmp(sec[i].title + k, a, wl)) hit = i;
            }
        if (b > a && asked++ < 8) {
            if (out->len) buf_puts(out, "\n");
            if (hit < 0) {
                buf_printf(out, "Error: no section '%.*s' in %s. Its headings:", (int)(b - a), a, p);
                for (i = 0; i < n; i++)
                    buf_printf(out, "%s %.*s", i ? ";" : "", (int)sec[i].tlen, sec[i].title);
            } else {
                long last;
                buf_printf(out, "[%s, section %.*s: lines %ld-%ld of %ld]\n", p,
                           (int)sec[hit].tlen, sec[hit].title, sec[hit].from, sec[hit].to, total);
                last = md_show(data, len, sec[hit].from, sec[hit].to, out);
                if (last < sec[hit].to)
                    buf_printf(out, "(the section goes on to line %ld: read on with "
                                    "offset=%ld only if you need it)\n", sec[hit].to, last + 1);
                found++;
            }
        }
        s = *e ? e + 1 : e;
    }
    return found ? 0 : -1;
}


/* A long source file read without a range: its definitions, not its text. Returns 0 when the file is not one to outline. */
static int read_outline(const char *p, const char *data, size_t len, buf_t *out)
{
    buf_t syms;
    long total, max = tool_outline_lines();
    int n;
    if (max <= 0 || !repomap_is_source(p)) return 0;
    total = count_lines(data, len);
    if (total <= max) return 0;
    buf_init(&syms);
    n = repomap_symbols(path_ext(p), data, len, 0, -1, &syms);
    if (n <= 0 || syms.len > 6000) {
        buf_free(&syms);
        return 0;
    }
    buf_printf(out, "[%s has %ld lines - too long to return whole. This is its outline: every "
                    "definition with the lines it takes. None of the code is shown.]\n", p, total);
    {   /* "from-to<TAB>the line that opens it": the model sees what there is and what is
           large before it asks for any of it */
        buf_t wl, list;
        const char *q;
        buf_init(&wl);
        buf_init(&list);
        repomap_symbols(path_ext(p), data, len, 1, -1, &wl);
        for (q = buf_str(&wl); q && *q;) {
            const char *e = strchr(q, ','), *colon;
            size_t sn = e ? (size_t)(e - q) : strlen(q);
            colon = memchr(q, ':', sn);
            if (colon) {
                long from = atol(colon + 1), to = def_end(data, len, from, total);
                const char *l = line_at(data, len, from), *le;
                size_t ll;
                le = memchr(l, '\n', (size_t)(data + len - l));
                ll = le ? (size_t)(le - l) : (size_t)(data + len - l);
                if (ll && l[ll - 1] == '\r') ll--;
                if (ll > 120) ll = 120;
                buf_printf(&list, "%ld-%ld\t%.*s", from, to, (int)ll, l);
                if (to - from + 1 > max)
                    buf_printf(&list, "   <- %ld lines: read it in parts", to - from + 1);
                buf_putc(&list, '\n');
            }
            if (!e) break;
            q = e + 1;
            while (*q == ' ') q++;
        }
        if (list.len && list.len < 16000)
            buf_puts(out, buf_str(&list));
        else
            buf_printf(out, "Definitions: %s\n", buf_str(&syms));
        buf_free(&wl);
        buf_free(&list);
    }
    {   /* a ready call with real names: the last two definitions, never seen in the head */
        const char *all = buf_str(&syms), *b = all + syms.len, *a;
        char ex[200];
        int commas = 0;
        for (a = b; a > all; a--)
            if (a[-1] == ',' && ++commas == 2) break;
        while (*a == ' ') a++;
        snprintf(ex, sizeof ex, "%.*s", (int)(b - a < 190 ? b - a : 190), a);
        {   /* "x, y" -> "x,y" */
            char *sp;
            while ((sp = strstr(ex, ", ")) != NULL) memmove(sp + 1, sp + 2, strlen(sp + 2) + 1);
        }
        buf_printf(out, "Read the definitions you need by name, several in one call - e.g. "
                        "read_file(path=\"%s\", symbol=\"%s\") - or a few lines with "
                        "offset/limit. Do not read the file from its start to its end.",
                   p, ex);
    }
    buf_free(&syms);
    return 1;
}

/* One line of text starting at s: its end, and its part without the surrounding blanks. */
static const char *line_trim(const char *s, const char *end, const char **ts, size_t *tn)
{
    const char *nl = memchr(s, '\n', (size_t)(end - s));
    const char *le = nl ? nl : end, *a = s, *b = le;
    while (a < b && (*a == ' ' || *a == '\t')) a++;
    while (b > a && (b[-1] == ' ' || b[-1] == '\t' || b[-1] == '\r')) b--;
    *ts = a;
    *tn = (size_t)(b - a);
    return le;
}

static void indent_words(const char *s, const char *ts, buf_t *out)
{
    long sp = 0, tab = 0;
    for (; s < ts; s++) {
        if (*s == '\t') tab++;
        else sp++;
    }
    if (!sp && !tab) buf_puts(out, "no indentation");
    else if (tab && sp) buf_printf(out, "%ld tabs and %ld spaces", tab, sp);
    else if (tab) buf_printf(out, "%ld tab%s", tab, tab == 1 ? "" : "s");
    else buf_printf(out, "%ld space%s", sp, sp == 1 ? "" : "s");
}

/* old_string is not in the file: show the place that looks most like it and the first line
   that differs, so that the model corrects its text instead of guessing or rewriting the
   whole file. */
static void explain_miss(const char *data, size_t len, const char *olds, size_t olen,
                         buf_t *out)
{
    const char *dend = data + len, *oend = olds + olen;
    const char *o1 = olds, *ot, *s, *best = NULL;
    size_t on = 0, bestn = 0;
    long lineno = 1, bestline = 0, olines = 1, k;
    int exact = 0;
    const char *q;

    while (o1 < oend) { /* the first line of old_string that is not blank */
        const char *le = line_trim(o1, oend, &ot, &on);
        if (on) break;
        o1 = le < oend ? le + 1 : oend;
    }
    if (o1 >= oend || !on) return;
    for (q = o1; q < oend; q++)
        if (*q == '\n' && q + 1 < oend) olines++;
    (void)exact;
    (void)bestn;
    {   /* 1. a line of old_string that the file has exactly, the rarer the better: the
           text around it is the place the model means, even when it wrote the first
           line from memory */
        const char *ol = o1;
        long k, bestcount = 0;
        for (k = 0; ol < oend && k < 40; k++) {
            const char *lt, *le = line_trim(ol, oend, &lt, &on);
            if (on >= (k ? 6 : 1)) {
                long count = 0, first = 0;
                lineno = 1;
                for (s = data; s < dend; lineno++) {
                    const char *ts;
                    size_t tn;
                    const char *fe = line_trim(s, dend, &ts, &tn);
                    if (tn == on && !memcmp(ts, lt, on) && !count++) first = lineno;
                    s = fe < dend ? fe + 1 : dend;
                }
                if (count && (!bestcount || count < bestcount)) {
                    bestcount = count;
                    bestline = first - k < 1 ? 1 : first - k;
                    if (count == 1 || k == 0) break; /* the first line decides */
                }
            }
            ol = le < oend ? le + 1 : oend;
        }
        line_trim(o1, oend, &ot, &on);
    }
    if (!bestline) { /* 2. the line most like the first one (longest common subsequence) */
        size_t bests = 0, m = on > 160 ? 160 : on;
        lineno = 1;
        for (s = data; s < dend; lineno++) {
            const char *ts;
            size_t tn, i, j, n, row[161];
            const char *fe = line_trim(s, dend, &ts, &tn);
            n = tn > 160 ? 160 : tn;
            if (m >= 8 && n * 10 >= m * 6 && m * 10 >= n * 6) {
                for (j = 0; j <= m; j++) row[j] = 0;
                for (i = 0; i < n; i++) {
                    size_t diag = 0;
                    for (j = 0; j < m; j++) {
                        size_t up = row[j + 1];
                        row[j + 1] = ts[i] == ot[j] ? diag + 1
                                   : (row[j] > up ? row[j] : up);
                        diag = up;
                    }
                }
                if (row[m] > bests && row[m] * 10 >= (m > n ? m : n) * 7) {
                    bests = row[m];
                    bestline = lineno;
                }
            }
            s = fe < dend ? fe + 1 : dend;
        }
    }
    if (bestline) {
        lineno = 1;
        for (s = data; s < dend && lineno < bestline; lineno++) {
            const char *nl = memchr(s, '\n', (size_t)(dend - s));
            s = nl ? nl + 1 : dend;
        }
        best = s;
    }
    if (!best) {
        buf_printf(out, "\nNo line of old_string is in the file (its first line: \"%.*s\"): "
                        "it was written from memory. Read that place of the file first "
                        "(read_file with offset and limit, or with the name of the "
                        "definition) and copy the lines from the result.",
                   on > 120 ? 120 : (int)on, ot);
        return;
    }
    buf_printf(out, "\nThe closest place starts at line %ld - this is what the file has "
                    "there:\n", bestline);
    show_lines(data, len, bestline, bestline + (olines > 12 ? 12 : olines) - 1, out);
    s = best; /* the first line that differs */
    q = o1;
    for (k = 0; s < dend && q < oend; k++) {
        const char *ft, *qt;
        size_t fn, qn;
        const char *fe = line_trim(s, dend, &ft, &fn), *qe = line_trim(q, oend, &qt, &qn);
        size_t fl = (size_t)(fe - s), ql = (size_t)(qe - q);
        if (fl && s[fl - 1] == '\r') fl--;
        if (ql && q[ql - 1] == '\r') ql--;
        if (fl != ql || memcmp(s, q, fl)) {
            buf_printf(out, "First difference, line %ld: ", bestline + k);
            if (fn == qn && !memcmp(ft, qt, fn) && (size_t)(ft - s) + fn == fl &&
                (size_t)(qt - q) + qn == ql) {
                buf_puts(out, "only the indentation - the file has ");
                indent_words(s, ft, out);
                buf_puts(out, ", old_string has ");
                indent_words(q, qt, out);
                buf_puts(out, ".");
            } else if (fn == qn && !memcmp(ft, qt, fn)) {
                buf_puts(out, "only blanks at the end of the line.");
            } else {
                buf_printf(out, "old_string has \"%.*s\".", qn > 200 ? 200 : (int)qn, qt);
            }
            buf_puts(out, " Copy the lines above exactly.");
            return;
        }
        s = fe < dend ? fe + 1 : dend;
        q = qe < oend ? qe + 1 : oend;
    }
    buf_puts(out, "old_string goes on past what the file has there. Copy the lines above "
                  "exactly.");
}

int tool_edit_file(const json_value *in, buf_t *out)
{
    const char *p, *olds, *news;
    char *path, *data;
    size_t len, olen, nlen, occ, i, at = 0;
    long l1 = 1, l2, total = 1;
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
        explain_miss(data, len, olds, olen, out);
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
            if (!at) at = nb.len + 1; /* where the first replacement starts, plus one */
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
    /* the place as it is now, with its new line numbers: the model's older read of the
       file is out of date from here on */
    at = at ? at - 1 : 0;
    for (i = 0; i < nb.len; i++)
        if (nb.p[i] == '\n') {
            if (i < at) l1++;
            if (i + 1 < nb.len) total++;
        }
    l2 = l1;
    for (i = 0; i + 1 < nlen; i++)
        if (news[i] == '\n') l2++;
    if (l2 - l1 > 30) l2 = l1 + 30;
    l1 = l1 > 3 ? l1 - 3 : 1;
    l2 = l2 + 3 > total ? total : l2 + 3;
    buf_printf(out, ". The file has %ld lines now; lines %ld-%ld%s:\n", total, l1, l2,
               all && occ > 1 ? " (the first place)" : "");
    show_lines(nb.p, nb.len, l1, l2, out);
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
