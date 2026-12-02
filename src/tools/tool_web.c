/* tool_web.c - GitHub search/read and web_fetch (read-only, network) */
#include "tools.h"
#include "../compat.h"
#include "../http.h"
#include "../pdf.h"
#include "../inflate.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define WEB_TIMEOUT 30000
#define FETCH_MAX (16 * 1024 * 1024) /* large enough for PDFs */
#define DEFAULT_CHARS 20000

/* ---------------- configuration ---------------- */

static char gh_token[256];
static int gh_token_tried = 0;

void web_set_github_token(const char *t)
{
    tc_strlcpy(gh_token, t ? t : "", sizeof gh_token);
    gh_token_tried = 1;
}

static const char *api_base(void)
{
    const char *e = getenv("TINYCODE_GITHUB_API");
    return e && *e ? e : "https://api.github.com";
}

static const char *raw_base(void)
{
    const char *e = getenv("TINYCODE_GITHUB_RAW");
    return e && *e ? e : "https://raw.githubusercontent.com";
}

/* Run "gh auth token" and capture stdout (no shell). */
static void token_from_gh(void)
{
    int pfd[2];
    pid_t pid;
    char buf[256];
    size_t n = 0;
    if (pipe(pfd) != 0) return;
    pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return;
    }
    if (pid == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, 0);
            dup2(dn, 2);
            close(dn);
        }
        dup2(pfd[1], 1);
        close(pfd[0]);
        close(pfd[1]);
        execlp("gh", "gh", "auth", "token", (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    for (;;) {
        ssize_t r = read(pfd[0], buf + n, sizeof buf - 1 - n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        n += (size_t)r;
        if (n >= sizeof buf - 1) break;
    }
    close(pfd[0]);
    waitpid(pid, NULL, 0);
    buf[n] = 0;
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) buf[--n] = 0;
    if (n > 10 && !strchr(buf, ' ')) tc_strlcpy(gh_token, buf, sizeof gh_token);
}

static const char *github_token(void)
{
    if (!gh_token_tried) {
        const char *e = getenv("GITHUB_TOKEN");
        gh_token_tried = 1;
        if (!e || !*e) e = getenv("GH_TOKEN");
        if (e && *e) tc_strlcpy(gh_token, e, sizeof gh_token);
        else token_from_gh();
    }
    return gh_token;
}

/* ---------------- helpers ---------------- */

static int gh_get(const char *url, const char *accept, int need_token, http_response *resp,
                  buf_t *out)
{
    char auth[300], acc[160], err[512];
    const char *hdrs[5];
    int nh = 0, rc;
    const char *tok;
    http_response_init(resp);
    tok = github_token();
    snprintf(acc, sizeof acc, "Accept: %s", accept ? accept : "application/vnd.github+json");
    hdrs[nh++] = acc;
    hdrs[nh++] = "X-GitHub-Api-Version: 2022-11-28";
    if (tok[0]) {
        snprintf(auth, sizeof auth, "Authorization: Bearer %s", tok);
        hdrs[nh++] = auth;
    } else if (need_token) {
        buf_puts(out, "Error: this needs a GitHub token. Log in with `gh auth login`, or set "
                      "GITHUB_TOKEN (or github_token in ~/.tinycode/config).");
        return -1;
    }
    hdrs[nh] = NULL;
    rc = http_get_follow(url, hdrs, resp, FETCH_MAX, NULL, 0, WEB_TIMEOUT, err, sizeof err);
    if (rc != 0) {
        buf_printf(out, "Error: request failed: %s", err);
        return -1;
    }
    if (resp->status != 200) {
        char perr[64];
        json_value *j = json_parse(buf_str(&resp->body), resp->body.len, perr, sizeof perr);
        buf_printf(out, "Error: GitHub returned HTTP %d: %s", resp->status,
                   j ? json_get_str(j, "message", "") : "");
        if (resp->status == 403 || resp->status == 429)
            buf_puts(out, " (rate limit? a GitHub token raises the limits)");
        if (resp->status == 401) buf_puts(out, " (token invalid? check `gh auth status`)");
        json_free(j);
        return -1;
    }
    return 0;
}

/* "owner/repo", "https://github.com/owner/repo(.git)(/...)" -> owner/repo */
int github_repo_name(const char *in, char *out, size_t outlen)
{
    const char *p = in;
    size_t n;
    char tmp[256];
    if (tc_strcasecmp_prefix(p, "https://github.com/")) p += 19;
    else if (tc_strcasecmp_prefix(p, "http://github.com/")) p += 18;
    else if (tc_strcasecmp_prefix(p, "github.com/")) p += 11;
    tc_strlcpy(tmp, p, sizeof tmp);
    p = strchr(tmp, '/');
    if (!p || p == tmp) return -1;
    p = strchr(p + 1, '/');
    n = p ? (size_t)(p - tmp) : strlen(tmp);
    tmp[n] = 0;
    if (n > 4 && !strcmp(tmp + n - 4, ".git")) tmp[n - 4] = 0;
    if (!strchr(tmp, '/') || strchr(tmp, ' ') || strchr(tmp, '?')) return -1;
    tc_strlcpy(out, tmp, outlen);
    return 0;
}

/* ---------------- github_search_code ---------------- */

int tool_github_search_code(const json_value *in, buf_t *out)
{
    const char *q = json_get_str(in, "query", NULL);
    const char *lang = json_get_str(in, "language", NULL);
    const char *repo = json_get_str(in, "repo", NULL);
    int limit = (int)json_get_num(in, "limit", 10);
    buf_t url, query;
    http_response resp;
    json_value *j, *items, *it;
    char perr[64];
    int rc, shown = 0;

    if (!q || !*q) {
        buf_puts(out, "Error: missing required string parameter 'query'");
        return -1;
    }
    if (limit < 1) limit = 1;
    if (limit > 30) limit = 30;
    buf_init(&query);
    buf_puts(&query, q);
    if (lang && *lang) buf_printf(&query, " language:%s", lang);
    if (repo && *repo) {
        char r[256];
        if (github_repo_name(repo, r, sizeof r) == 0) buf_printf(&query, " repo:%s", r);
    }
    buf_init(&url);
    buf_printf(&url, "%s/search/code?per_page=%d&q=", api_base(), limit);
    url_encode(&url, query.p);
    rc = gh_get(url.p, "application/vnd.github.text-match+json", 1, &resp, out);
    buf_free(&url);
    if (rc != 0) {
        buf_free(&query);
        http_response_free(&resp);
        return -1;
    }
    j = json_parse(buf_str(&resp.body), resp.body.len, perr, sizeof perr);
    http_response_free(&resp);
    if (!j) {
        buf_printf(out, "Error: invalid response: %s", perr);
        buf_free(&query);
        return -1;
    }
    items = json_get(j, "items");
    buf_printf(out, "%ld results for: %s\n", (long)json_get_num(j, "total_count", 0), query.p);
    for (it = items ? items->u.kids.head : NULL; it; it = it->next) {
        json_value *tm = json_get(it, "text_matches"), *m;
        int frags = 0;
        buf_printf(out, "\n%s  %s\n", json_get_str(json_get(it, "repository"), "full_name", "?"),
                   json_get_str(it, "path", "?"));
        for (m = tm ? tm->u.kids.head : NULL; m && frags < 2; m = m->next, frags++) {
            const char *f = json_get_str(m, "fragment", "");
            const char *l;
            int lines = 0;
            for (l = f; *l && lines < 8;) {
                const char *nl = strchr(l, '\n');
                size_t n = nl ? (size_t)(nl - l) : strlen(l);
                if (n > 200) n = 200;
                buf_printf(out, "    | %.*s\n", (int)n, l);
                lines++;
                if (!nl) break;
                l = nl + 1;
            }
        }
        shown++;
    }
    if (!shown) buf_puts(out, "No matches. Try fewer or different terms.\n");
    else buf_puts(out, "\nRead a file with github_read {repo, path}.\n");
    json_free(j);
    buf_free(&query);
    return 0;
}

/* ---------------- github_search_repos ---------------- */

int tool_github_search_repos(const json_value *in, buf_t *out)
{
    const char *q = json_get_str(in, "query", NULL);
    const char *lang = json_get_str(in, "language", NULL);
    const char *sort = json_get_str(in, "sort", "stars");
    int limit = (int)json_get_num(in, "limit", 10);
    buf_t url, query;
    http_response resp;
    json_value *j, *it;
    char perr[64];

    if (!q || !*q) {
        buf_puts(out, "Error: missing required string parameter 'query'");
        return -1;
    }
    if (limit < 1) limit = 1;
    if (limit > 30) limit = 30;
    buf_init(&query);
    buf_puts(&query, q);
    if (lang && *lang) buf_printf(&query, " language:%s", lang);
    buf_init(&url);
    buf_printf(&url, "%s/search/repositories?per_page=%d&sort=", api_base(), limit);
    url_encode(&url, strcmp(sort, "updated") == 0 ? "updated" : "stars");
    buf_puts(&url, "&q=");
    url_encode(&url, query.p);
    buf_free(&query);
    if (gh_get(url.p, NULL, 0, &resp, out) != 0) {
        buf_free(&url);
        http_response_free(&resp);
        return -1;
    }
    buf_free(&url);
    j = json_parse(buf_str(&resp.body), resp.body.len, perr, sizeof perr);
    http_response_free(&resp);
    if (!j) {
        buf_printf(out, "Error: invalid response: %s", perr);
        return -1;
    }
    buf_printf(out, "%ld repositories\n", (long)json_get_num(j, "total_count", 0));
    for (it = json_get(j, "items") ? json_get(j, "items")->u.kids.head : NULL; it; it = it->next) {
        const char *desc = json_get_str(it, "description", "");
        buf_printf(out, "\n%s  ★%ld  %s  updated %.10s\n", json_get_str(it, "full_name", "?"),
                   (long)json_get_num(it, "stargazers_count", 0),
                   json_get_str(it, "language", "-"), json_get_str(it, "pushed_at", ""));
        if (desc && *desc) buf_printf(out, "    %.300s\n", desc);
    }
    json_free(j);
    return 0;
}

/* ---------------- github_read ---------------- */

static void numbered(buf_t *out, const char *data, size_t len, long offset, long limit)
{
    long lineno = 1, shown = 0;
    const char *s = data, *end = data + len;
    if (offset < 1) offset = 1;
    if (limit < 1) limit = 2000;
    while (s < end) {
        const char *nl = memchr(s, '\n', (size_t)(end - s));
        const char *le = nl ? nl : end;
        if (lineno >= offset && shown < limit) {
            size_t ll = (size_t)(le - s);
            if (ll > 2000) ll = 2000;
            buf_printf(out, "%6ld\t%.*s\n", lineno, (int)ll, s);
            shown++;
        }
        lineno++;
        s = nl ? nl + 1 : end;
    }
    if (offset + shown - 1 < lineno - 1)
        buf_printf(out, "... (%ld more lines; use offset=%ld)\n", lineno - 1 - (offset + shown - 1),
                   offset + shown);
}

int tool_github_read(const json_value *in, buf_t *out)
{
    const char *repo_in = json_get_str(in, "repo", NULL);
    const char *path = json_get_str(in, "path", "");
    const char *ref = json_get_str(in, "ref", "");
    char repo[256];
    buf_t url;
    http_response resp;
    json_value *j;
    char perr[64];
    size_t i;

    if (!repo_in || github_repo_name(repo_in, repo, sizeof repo) != 0) {
        buf_puts(out, "Error: 'repo' must be owner/name, e.g. antirez/linenoise");
        return -1;
    }
    while (*path == '/') path++;
    buf_init(&url);
    buf_printf(&url, "%s/repos/%s/contents/", api_base(), repo);
    for (i = 0; path[i]; i++) { /* keep slashes, encode the rest */
        char c[2] = {path[i], 0};
        if (path[i] == '/') buf_putc(&url, '/');
        else url_encode(&url, c);
    }
    if (*ref) {
        buf_puts(&url, "?ref=");
        url_encode(&url, ref);
    }
    if (gh_get(url.p, NULL, 0, &resp, out) != 0) {
        buf_free(&url);
        http_response_free(&resp);
        return -1;
    }
    buf_free(&url);
    j = json_parse(buf_str(&resp.body), resp.body.len, perr, sizeof perr);
    http_response_free(&resp);
    if (!j) {
        buf_printf(out, "Error: invalid response: %s", perr);
        return -1;
    }
    if (j->type == JSON_ARRAY) { /* directory listing */
        json_value *e;
        buf_printf(out, "%s/%s%s\n", repo, path, *ref ? "" : "");
        for (e = j->u.kids.head; e; e = e->next) {
            int dir = !strcmp(json_get_str(e, "type", ""), "dir");
            buf_printf(out, "%s%s", json_get_str(e, "name", "?"), dir ? "/\n" : "");
            if (!dir) buf_printf(out, "  (%ld bytes)\n", (long)json_get_num(e, "size", 0));
        }
        json_free(j);
        return 0;
    }
    {
        const char *type = json_get_str(j, "type", "");
        const char *dl = json_get_str(j, "download_url", NULL);
        long size = (long)json_get_num(j, "size", 0);
        char err[512], raw[2048];
        const char *hdrs[] = {NULL};
        int rc;
        if (strcmp(type, "file") != 0 || !dl) {
            buf_printf(out, "Error: %s is a %s, not a file", path, *type ? type : "unknown entry");
            json_free(j);
            return -1;
        }
        if (getenv("TINYCODE_GITHUB_RAW") && *getenv("TINYCODE_GITHUB_RAW")) {
            /* tests: rewrite the download host */
            const char *p = strstr(dl, "://");
            p = p ? strchr(p + 3, '/') : NULL;
            snprintf(raw, sizeof raw, "%s%s", raw_base(), p ? p : "/");
        } else {
            tc_strlcpy(raw, dl, sizeof raw);
        }
        json_free(j);
        http_response_init(&resp);
        rc = http_get_follow(raw, hdrs, &resp, FETCH_MAX, NULL, 0, WEB_TIMEOUT, err, sizeof err);
        if (rc != 0 || resp.status != 200) {
            if (rc != 0) buf_printf(out, "Error: download failed: %s", err);
            else buf_printf(out, "Error: download returned HTTP %d", resp.status);
            http_response_free(&resp);
            return -1;
        }
        if (memchr(buf_str(&resp.body), 0, resp.body.len < 8192 ? resp.body.len : 8192)) {
            buf_printf(out, "Error: %s is a binary file (%ld bytes)", path, size);
            http_response_free(&resp);
            return -1;
        }
        buf_printf(out, "%s/%s (%ld bytes)\n", repo, path, size);
        numbered(out, buf_str(&resp.body), resp.body.len, (long)json_get_num(in, "offset", 1),
                 (long)json_get_num(in, "limit", 2000));
        http_response_free(&resp);
        return 0;
    }
}

/* ---------------- web_fetch ---------------- */

static int tag_is(const char *t, const char *name)
{
    size_t n = strlen(name);
    if (*t == '/') t++;
    return tc_strcasecmp_prefix(t, name) &&
           (t[n] == '>' || t[n] == ' ' || t[n] == '/' || t[n] == '\t' || t[n] == '\n');
}

static void put_utf8cp(buf_t *b, unsigned long cp)
{
    char t[4];
    if (cp < 0x80) buf_putc(b, (char)cp);
    else if (cp < 0x800) {
        t[0] = (char)(0xC0 | (cp >> 6)); t[1] = (char)(0x80 | (cp & 0x3F));
        buf_append(b, t, 2);
    } else if (cp < 0x10000) {
        t[0] = (char)(0xE0 | (cp >> 12)); t[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        t[2] = (char)(0x80 | (cp & 0x3F));
        buf_append(b, t, 3);
    } else {
        t[0] = (char)(0xF0 | (cp >> 18)); t[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        t[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); t[3] = (char)(0x80 | (cp & 0x3F));
        buf_append(b, t, 4);
    }
}

/* Very small HTML -> text: drops script/style, keeps block structure, decodes entities. */
void html_to_text(const char *h, size_t len, buf_t *out)
{
    const char *p = h, *end = h + len;
    static const char *const blocks[] = {"p", "div", "br", "li", "tr", "h1", "h2", "h3", "h4",
                                         "h5", "h6", "pre", "section", "article", "header",
                                         "footer", "table", "ul", "ol", "blockquote", "hr",
                                         "dt", "dd", "title", NULL};
    int in_pre = 0, space = 0;
    while (p < end) {
        if (*p == '<') {
            const char *t = p + 1, *close;
            int k;
            if (end - p > 4 && !strncmp(p, "<!--", 4)) {
                const char *e = strstr(p + 4, "-->");
                p = e ? e + 3 : end;
                continue;
            }
            if (tag_is(t, "script") || tag_is(t, "style") || tag_is(t, "noscript") ||
                tag_is(t, "svg")) {
                const char *name = tag_is(t, "script") ? "</script" : tag_is(t, "style")
                                   ? "</style" : tag_is(t, "svg") ? "</svg" : "</noscript";
                const char *e = p;
                size_t nl = strlen(name);
                while (e < end && !(e + nl <= end && tc_strcasecmp_prefix(e, name))) e++;
                e = e < end ? memchr(e, '>', (size_t)(end - e)) : NULL;
                p = e ? e + 1 : end;
                continue;
            }
            close = memchr(p, '>', (size_t)(end - p));
            if (!close) break;
            if (tag_is(t, "pre")) in_pre = *t != '/';
            for (k = 0; blocks[k]; k++)
                if (tag_is(t, blocks[k])) {
                    if (out->len && out->p[out->len - 1] != '\n') buf_putc(out, '\n');
                    if (tag_is(t, "li") && *t != '/') buf_puts(out, "- ");
                    if (t[0] == 'h' && t[1] >= '1' && t[1] <= '6' && *t != '/') buf_puts(out, "# ");
                    space = 0;
                    break;
                }
            p = close + 1;
            continue;
        }
        if (*p == '&') {
            const char *semi = memchr(p, ';', (size_t)(end - p) < 10 ? (size_t)(end - p) : 10);
            if (semi) {
                size_t n = (size_t)(semi - p - 1);
                const char *e = p + 1;
                unsigned long cp = 0;
                if (*e == '#') {
                    cp = (e[1] == 'x' || e[1] == 'X') ? strtoul(e + 2, NULL, 16)
                                                      : strtoul(e + 1, NULL, 10);
                } else if (n == 3 && !strncmp(e, "amp", 3)) cp = '&';
                else if (n == 2 && !strncmp(e, "lt", 2)) cp = '<';
                else if (n == 2 && !strncmp(e, "gt", 2)) cp = '>';
                else if (n == 4 && !strncmp(e, "quot", 4)) cp = '"';
                else if (n == 4 && !strncmp(e, "apos", 4)) cp = '\'';
                else if (n == 4 && !strncmp(e, "nbsp", 4)) cp = ' ';
                if (cp) {
                    if (cp == ' ' && !in_pre) {
                        if (!space && out->len && out->p[out->len - 1] != '\n') buf_putc(out, ' ');
                        space = 1;
                    } else {
                        put_utf8cp(out, cp);
                        space = 0;
                    }
                    p = semi + 1;
                    continue;
                }
            }
        }
        if (!in_pre && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) {
            if (!space && out->len && out->p[out->len - 1] != '\n') buf_putc(out, ' ');
            space = 1;
            p++;
            continue;
        }
        buf_putc(out, *p++);
        space = 0;
    }
    /* collapse 3+ newlines */
    {
        buf_t c;
        size_t i, nl = 0;
        buf_init(&c);
        for (i = 0; i < out->len; i++) {
            if (out->p[i] == '\n') {
                if (++nl > 2) continue;
            } else nl = 0;
            buf_putc(&c, out->p[i]);
        }
        buf_free(out);
        *out = c;
    }
}

/* ---------------- Stack Exchange questions through the public API ----------------
   The sites answer everything that is not a browser with a Cloudflare challenge (HTTP 403,
   "Just a moment..."). Their API is made for programs and serves the same content. */

static const char *se_base(void)
{
    const char *e = getenv("TINYCODE_STACKEXCHANGE_API");
    return e && *e ? e : "https://api.stackexchange.com";
}

int web_gunzip(const char *in, size_t len, buf_t *out)
{
    const unsigned char *p = (const unsigned char *)in;
    size_t i = 10;
    int flg;
    if (len < 18 || p[0] != 0x1f || p[1] != 0x8b) {
        buf_append(out, in, len);
        return 0;
    }
    flg = p[3];
    if (flg & 4) { /* FEXTRA */
        if (i + 2 > len) return -1;
        i += 2 + (size_t)(p[i] | (p[i + 1] << 8));
    }
    if (flg & 8) { /* FNAME */
        while (i < len && p[i]) i++;
        i++;
    }
    if (flg & 16) { /* FCOMMENT */
        while (i < len && p[i]) i++;
        i++;
    }
    if (flg & 2) i += 2; /* FHCRC */
    if (i >= len) return -1;
    return inflate_raw(p + i, len - i, FETCH_MAX, out) == INFLATE_ERROR ? -1 : 0;
}

int web_se_question(const char *url, char *site, size_t sitelen, char *id, size_t idlen)
{
    static const char *const sites[] = {"stackoverflow.com", "superuser.com", "serverfault.com",
                                        "askubuntu.com", "mathoverflow.net", "stackapps.com",
                                        NULL};
    const char *h = strstr(url, "://"), *e, *p;
    char host[128];
    size_t n, hl;
    int i, known = 0;
    if (!h) return 0;
    h += 3;
    if (tc_strcasecmp_prefix(h, "www.")) h += 4;
    e = h + strcspn(h, "/:?#");
    n = (size_t)(e - h);
    if (n == 0 || n >= sizeof host || n >= sitelen) return 0;
    for (hl = 0; hl < n; hl++) host[hl] = (char)(h[hl] >= 'A' && h[hl] <= 'Z' ? h[hl] + 32 : h[hl]);
    host[n] = 0;
    if (n > 18 && !strcmp(host + n - 18, ".stackexchange.com")) known = 1;
    for (i = 0; sites[i] && !known; i++) {
        size_t sl = strlen(sites[i]);
        if (!strcmp(host, sites[i]) ||
            (n > sl && host[n - sl - 1] == '.' && !strcmp(host + n - sl, sites[i])))
            known = 1; /* also meta.stackoverflow.com and the like */
    }
    if (!known || *e != '/') return 0;
    if (!strncmp(e, "/questions/", 11)) p = e + 11;
    else if (!strncmp(e, "/q/", 3)) p = e + 3;
    else return 0;
    for (n = 0; p[n] >= '0' && p[n] <= '9'; n++) ;
    if (n == 0 || n >= idlen) return 0;
    memcpy(id, p, n);
    id[n] = 0;
    tc_strlcpy(site, host, sitelen);
    return 1;
}

static json_value *se_get(const char *path, char *err, size_t errlen)
{
    const char *hdrs[] = {"Accept: application/json", NULL};
    char url[512], final[2048];
    http_response resp;
    json_value *j = NULL;
    buf_t body;
    snprintf(url, sizeof url, "%s%s", se_base(), path);
    http_response_init(&resp);
    if (http_get_follow(url, hdrs, &resp, FETCH_MAX, final, sizeof final, WEB_TIMEOUT, err,
                        errlen) != 0) {
        http_response_free(&resp);
        return NULL;
    }
    buf_init(&body);
    if (resp.status != 200)
        snprintf(err, errlen, "the Stack Exchange API returned HTTP %d", resp.status);
    else if (web_gunzip(buf_str(&resp.body), resp.body.len, &body) != 0)
        snprintf(err, errlen, "the Stack Exchange API sent data that cannot be unpacked");
    else
        j = json_parse(buf_str(&body), body.len, err, errlen);
    buf_free(&body);
    http_response_free(&resp);
    return j;
}

static void se_html(const char *html, buf_t *out)
{
    buf_t t;
    size_t n;
    buf_init(&t);
    html_to_text(html, strlen(html), &t);
    n = t.len;
    while (n && (t.p[n - 1] == '\n' || t.p[n - 1] == ' ')) n--;
    buf_append(out, buf_str(&t), n);
    buf_free(&t);
}

/* Question and its answers (best first) as text. 0 = ok. */
static int se_fetch(const char *site, const char *id, buf_t *out, char *err, size_t errlen)
{
    char path[300];
    json_value *q, *a;
    const json_value *item, *x;
    int n = 0;
    snprintf(path, sizeof path, "/2.3/questions/%s?site=%s&filter=withbody", id, site);
    q = se_get(path, err, errlen);
    item = q ? json_get(q, "items") : NULL;
    item = item && item->type == JSON_ARRAY ? item->u.kids.head : NULL;
    if (!item) {
        if (q) snprintf(err, errlen, "question %s was not found on %s", id, site);
        json_free(q);
        return -1;
    }
    se_html(json_get_str(item, "title", "?"), out);
    buf_printf(out, "\nScore: %d | Answers: %d | Tags:", (int)json_get_num(item, "score", 0),
               (int)json_get_num(item, "answer_count", 0));
    x = json_get(item, "tags");
    for (x = x && x->type == JSON_ARRAY ? x->u.kids.head : NULL; x; x = x->next)
        buf_printf(out, " %s", json_str(x, ""));
    buf_puts(out, "\n\n");
    se_html(json_get_str(item, "body", ""), out);
    buf_puts(out, "\n");
    json_free(q);
    snprintf(path, sizeof path, "/2.3/questions/%s/answers?site=%s&filter=withbody&sort=votes"
                                "&order=desc&pagesize=10", id, site);
    a = se_get(path, err, errlen);
    x = a ? json_get(a, "items") : NULL;
    for (x = x && x->type == JSON_ARRAY ? x->u.kids.head : NULL; x; x = x->next) {
        buf_printf(out, "\n--- Answer %d (score %d%s) ---\n", ++n,
                   (int)json_get_num(x, "score", 0),
                   json_get_bool(x, "is_accepted", 0) ? ", accepted" : "");
        se_html(json_get_str(x, "body", ""), out);
        buf_puts(out, "\n");
    }
    if (!a) buf_printf(out, "\n(the answers could not be loaded: %s)\n", err);
    json_free(a);
    return 0;
}

int tool_web_fetch(const json_value *in, buf_t *out)
{
    const char *url = json_get_str(in, "url", NULL);
    long start = (long)json_get_num(in, "start", 0);
    long maxc = (long)json_get_num(in, "max_chars", DEFAULT_CHARS);
    char final[2048], err[512];
    const char *hdrs[] = {"Accept: text/html,text/plain,application/json,*/*;q=0.8", NULL};
    http_response resp;
    buf_t text;
    char *clean;
    size_t clen;
    int rc, html;

    if (!url || !*url) {
        buf_puts(out, "Error: missing required string parameter 'url'");
        return -1;
    }
    if (!tc_strcasecmp_prefix(url, "http://") && !tc_strcasecmp_prefix(url, "https://")) {
        buf_puts(out, "Error: url must start with http:// or https://");
        return -1;
    }
    if (maxc < 500) maxc = 500;
    if (maxc > 100000) maxc = 100000;
    if (start < 0) start = 0;
    http_response_init(&resp);
    {
        char site[128], qid[24];
        if (web_se_question(url, site, sizeof site, qid, sizeof qid)) {
            buf_init(&text);
            if (se_fetch(site, qid, &text, err, sizeof err) == 0) {
                clean = utf8_sanitize(buf_str(&text), text.len, &clen);
                buf_free(&text);
                buf_printf(out, "URL: %s\nSource: Stack Exchange API (question and its best "
                                "answers)\nLength: %lu characters\n\n", url, (unsigned long)clen);
                goto emit;
            }
            buf_free(&text); /* the API failed: try the page itself */
        }
    }
    rc = http_get_follow(url, hdrs, &resp, FETCH_MAX, final, sizeof final, WEB_TIMEOUT, err,
                         sizeof err);
    if (rc != 0) {
        buf_printf(out, "Error: fetching %s failed: %s", url, err);
        http_response_free(&resp);
        return -1;
    }
    if (resp.status < 200 || resp.status >= 300) {
        buf_printf(out, "Error: %s returned HTTP %d", final, resp.status);
        if (resp.status == 403 && strstr(buf_str(&resp.body), "challenges.cloudflare.com"))
            buf_puts(out, " - the site lets only browsers in (Cloudflare challenge). Do not "
                          "retry this URL; look for the same content elsewhere (web_search, "
                          "an official API or documentation).");
        http_response_free(&resp);
        return -1;
    }
    if (strstr(resp.content_type, "application/pdf") ||
        pdf_is_pdf(buf_str(&resp.body), resp.body.len)) {
        /* PDF: extract the text (pages parameter like read_file) */
        int first = 0, last = 0, np;
        const char *pg = json_get_str(in, "pages", NULL);
        buf_t t;
        if (pg && *pg && pdf_parse_pages(pg, &first, &last) != 0) {
            buf_printf(out, "Error: invalid pages \"%s\" (use e.g. \"3\" or \"2-5\")", pg);
            http_response_free(&resp);
            return -1;
        }
        if (resp.truncated) {
            buf_printf(out, "Error: %s is a PDF larger than the download limit", final);
            http_response_free(&resp);
            return -1;
        }
        buf_init(&t);
        np = pdf_to_text(buf_str(&resp.body), resp.body.len, first, last, &t, err, sizeof err);
        if (np < 0) {
            buf_printf(out, "Error: %s is a PDF and its text could not be extracted: %s", final,
                       err);
            buf_free(&t);
            http_response_free(&resp);
            return -1;
        }
        clean = utf8_sanitize(buf_str(&t), t.len, &clen);
        buf_free(&t);
        buf_printf(out, "URL: %s\nPDF, %d pages (extracted text only, no OCR; use pages "
                        "\"a-b\" for a range)\nLength: %lu characters\n\n", final, np,
                   (unsigned long)clen);
        goto emit;
    }
    if (memchr(buf_str(&resp.body), 0, resp.body.len < 4096 ? resp.body.len : 4096)) {
        buf_printf(out, "Error: %s is binary content (%s)", final, resp.content_type);
        http_response_free(&resp);
        return -1;
    }
    buf_init(&text);
    html = strstr(resp.content_type, "html") != NULL ||
           (!resp.content_type[0] && strstr(buf_str(&resp.body), "<html"));
    if (html) html_to_text(buf_str(&resp.body), resp.body.len, &text);
    else buf_append(&text, buf_str(&resp.body), resp.body.len);
    clean = utf8_sanitize(buf_str(&text), text.len, &clen);
    buf_free(&text);
    buf_printf(out, "URL: %s\n", final);
    if (resp.content_type[0]) buf_printf(out, "Content-Type: %s\n", resp.content_type);
    buf_printf(out, "Length: %lu characters%s\n\n", (unsigned long)clen,
               resp.truncated ? " (download truncated at 16 MB)" : "");
emit:
    if ((size_t)start >= clen) {
        buf_printf(out, "(start=%ld is past the end)", start);
    } else {
        size_t n = clen - (size_t)start;
        if (n > (size_t)maxc) n = (size_t)maxc;
        buf_append(out, clean + start, n);
        if ((size_t)start + n < clen)
            buf_printf(out, "\n\n... (%lu more characters; call again with start=%lu)",
                       (unsigned long)(clen - start - n), (unsigned long)(start + n));
    }
    free(clean);
    http_response_free(&resp);
    return 0;
}

/* ---------------- download ---------------- */

int tool_download(const json_value *in, buf_t *out)
{
    const char *url = json_get_str(in, "url", NULL), *p = json_get_str(in, "path", NULL);
    const char *hdrs[] = {NULL};
    char final[2048], err[512];
    char *path;
    http_response resp;
    int rc;
    if (!url || !*url || !p || !*p) {
        buf_puts(out, "Error: 'url' and 'path' are required");
        return -1;
    }
    if (!tc_strcasecmp_prefix(url, "http://") && !tc_strcasecmp_prefix(url, "https://")) {
        buf_puts(out, "Error: url must start with http:// or https://");
        return -1;
    }
    http_response_init(&resp);
    rc = http_get_follow(url, hdrs, &resp, 20 * 1024 * 1024, final, sizeof final, 120000, err,
                         sizeof err);
    if (rc != 0 || resp.status < 200 || resp.status >= 300) {
        if (rc != 0) buf_printf(out, "Error: download failed: %s", err);
        else buf_printf(out, "Error: %s returned HTTP %d", final, resp.status);
        http_response_free(&resp);
        return -1;
    }
    if (resp.truncated) {
        buf_printf(out, "Error: %s is larger than 20 MB", final);
        http_response_free(&resp);
        return -1;
    }
    path = tool_path(p);
    tc_mkdirs_for(path);
    if (tc_write_file(path, buf_str(&resp.body), resp.body.len) != 0) {
        buf_printf(out, "Error: cannot write %s: %s", p, strerror(errno));
        free(path);
        http_response_free(&resp);
        return -1;
    }
    buf_printf(out, "Saved %s (%lu bytes, %s) from %s", p, (unsigned long)resp.body.len,
               resp.content_type[0] ? resp.content_type : "unknown type", final);
    free(path);
    http_response_free(&resp);
    return 0;
}

/* ---------------- web search (DuckDuckGo, no key) ---------------- */

static const char *ddg_url(int lite)
{
    const char *e = getenv(lite ? "TINYCODE_DDG_LITE" : "TINYCODE_DDG_HTML");
    if (e && *e) return e;
    return lite ? "https://lite.duckduckgo.com/lite/" : "https://html.duckduckgo.com/html/";
}

static int hexv(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* href of a result: unwrap //duckduckgo.com/l/?uddg=<encoded>&rut=... */
static void ddg_target(const char *href, size_t n, buf_t *out)
{
    buf_t h;
    const char *u, *e;
    buf_init(&h);
    html_to_text(href, n, &h); /* &amp; -> & */
    u = strstr(buf_str(&h), "uddg=");
    if (u) {
        u += 5;
        e = strchr(u, '&');
        if (!e) e = u + strlen(u);
        while (u < e) {
            if (*u == '%' && u + 2 < e && hexv(u[1]) >= 0 && hexv(u[2]) >= 0) {
                buf_putc(out, (char)(hexv(u[1]) * 16 + hexv(u[2])));
                u += 3;
            } else {
                buf_putc(out, *u == '+' ? ' ' : *u);
                u++;
            }
        }
    } else {
        const char *s = buf_str(&h);
        while (*s == ' ' || *s == '\n') s++;
        if (s[0] == '/' && s[1] == '/') buf_puts(out, "https:");
        buf_puts(out, s);
    }
    buf_free(&h);
}

/* text inside an element: from the '>' after pos to the closing tag 'end' */
static void inner_text(const char *pos, const char *limit, const char *end, buf_t *out)
{
    const char *gt = strchr(pos, '>'), *close;
    buf_t t;
    const char *s;
    int sp = 0;
    if (!gt || gt >= limit) return;
    gt++;
    close = strstr(gt, end);
    if (!close || close > limit) close = limit;
    buf_init(&t);
    html_to_text(gt, (size_t)(close - gt), &t);
    for (s = buf_str(&t); *s; s++) { /* collapse whitespace */
        if (*s == ' ' || *s == '\n' || *s == '\t' || *s == '\r') {
            sp = out->len > 0;
            continue;
        }
        if (sp) buf_putc(out, ' ');
        sp = 0;
        buf_putc(out, *s);
    }
    buf_free(&t);
}

/* Parse DuckDuckGo html or lite results; returns count. */
int ddg_parse(const char *html, int lite, int max, buf_t *out)
{
    const char *link = lite ? "class='result-link'" : "class=\"result__a\"";
    const char *snip = lite ? "class='result-snippet'" : "class=\"result__snippet\"";
    const char *p = html;
    int n = 0;
    while (n < max && (p = strstr(p, link)) != NULL) {
        const char *a = p, *next, *href, *hend, *sn;
        buf_t url, title, text;
        while (a > html && strncmp(a, "<a", 2) != 0) a--;
        next = strstr(p + 1, link);
        if (!next) next = p + strlen(p);
        buf_init(&url);
        buf_init(&title);
        buf_init(&text);
        href = strstr(a, "href=");
        if (href && href < p + strlen(link) + 400) {
            char q = href[5];
            href += 6;
            hend = strchr(href, q);
            if (hend) ddg_target(href, (size_t)(hend - href), &url);
        }
        inner_text(p, next, "</a>", &title);
        sn = strstr(p, snip);
        if (sn && sn < next) inner_text(sn, next, lite ? "</td>" : "</a>", &text);
        if (url.len && title.len && !strstr(url.p, "duckduckgo.com/y.js") &&
            !strstr(url.p, "ad_provider")) {
            n++;
            buf_printf(out, "%d. %s\n   %s\n", n, title.p, url.p);
            if (text.len) buf_printf(out, "   %s\n", text.p);
        }
        buf_free(&url);
        buf_free(&title);
        buf_free(&text);
        p = next;
    }
    return n;
}

int tool_web_search(const json_value *in, buf_t *out)
{
    static long long last_ms;
    const char *q = json_get_str(in, "query", NULL);
    int count = (int)json_get_num(in, "count", 8), lite, n = 0, blocked = 0;
    const char *hdrs[] = {"Content-Type: application/x-www-form-urlencoded",
                          "Accept: text/html", NULL};
    char err[512];
    buf_t body, res;
    if (!q || !*q) {
        buf_puts(out, "Error: missing required string parameter 'query'");
        return -1;
    }
    if (count < 1) count = 1;
    if (count > 20) count = 20;
    buf_init(&body);
    buf_puts(&body, "q=");
    url_encode(&body, q);
    buf_init(&res);
    for (lite = 0; lite < 2 && n == 0; lite++) {
        http_response resp;
        int rc;
        /* DuckDuckGo answers bursts with a captcha: keep >= 1.5 s between searches */
        long long now = tc_now_ms();
        if (last_ms && now - last_ms < 1500) tc_sleep_ms((int)(1500 - (now - last_ms)));
        last_ms = tc_now_ms();
        http_response_init(&resp);
        resp.max_body = 2 * 1024 * 1024;
        rc = http_request("POST", ddg_url(lite), hdrs, body.p, body.len, NULL, NULL, &resp,
                          WEB_TIMEOUT, err, sizeof err);
        if (rc != 0) {
            buf_printf(&res, "%s: %s; ", lite ? "lite" : "html", err);
        } else if (resp.status == 200) {
            n = ddg_parse(buf_str(&resp.body), lite, count, out);
            if (n == 0 && strstr(buf_str(&resp.body), "anomaly")) blocked = 1;
        } else {
            if (resp.status == 202 || resp.status == 403 || resp.status == 429) blocked = 1;
            buf_printf(&res, "%s: HTTP %d; ", lite ? "lite" : "html", resp.status);
        }
        http_response_free(&resp);
    }
    buf_free(&body);
    if (n == 0) {
        int failed = blocked || res.len > 0;
        if (blocked)
            buf_printf(out, "Error: DuckDuckGo is rate limiting automated searches right now "
                            "(captcha). Wait a minute and retry with fewer searches, or use "
                            "github_search_code/github_search_repos and web_fetch of known "
                            "documentation URLs.");
        else if (res.len)
            buf_printf(out, "Error: web search failed (%s)", res.p);
        else
            buf_printf(out, "No results for \"%s\". Try fewer or different words.", q);
        buf_free(&res);
        return failed ? -1 : 0;
    }
    buf_free(&res);
    buf_printf(out, "\n(%d results from DuckDuckGo for \"%s\". Read a page with web_fetch; "
                    "snippets can be outdated.)", n, q);
    return 0;
}
