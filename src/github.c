/* github.c - tinycode --github: watch the repository's issues and pull requests.
 *
 * tinycode asks GitHub (through the gh command, with the user's own login) for the open
 * issues that carry the label and for its own pull requests, and works on what is new:
 *   - a new issue, or a new comment in it      -> analysis, posted as a comment
 *   - the comment /implement                   -> a plan is made and run, the result is
 *                                                 committed, pushed and opened as a pull request
 *   - a comment or review on that pull request -> the changes are made and pushed
 * Git and GitHub are driven by fixed commands here; the model only gets the task and a
 * working copy (a git worktree of its own for every issue, .tinycode/work/issue-N).
 * Nothing is remembered locally: every comment tinycode writes starts with a hidden marker
 * saying which comment it answers, so the state can be read back from GitHub. Only issues
 * and comments written by the logged-in user count - the text is a task for the model. */
#include "github.h"

#include "agent.h"
#include "buf.h"
#include "compat.h"
#include "http.h"
#include "images.h"
#include "json.h"
#include "taskplan.h"
#include "config.h"
#include "ui.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define MARK "<!-- tinycode"
#define WORK ".tinycode/work"
#define BRANCH "tinycode/issue-"
#define MAX_ARGS 24

enum { ST_OK, ST_PARTIAL, ST_FAILED, ST_INTR };
enum { JOB_ANALYSE, JOB_PLAN };
enum { ACT_NONE, ACT_ANALYSE, ACT_IMPLEMENT };

typedef struct {
    config_t *cfg;
    char root[1024];   /* top of the repository tinycode was started in */
    char repo[256];    /* owner/name, for messages */
    char base[128];    /* default branch */
    char me[128];      /* login gh uses */
    char done[64][96]; /* work already tried by this process (never tried twice) */
    int ndone;
} gh_t;

static int g_quiet; /* hide the error output of the next commands */

/* ---------------- running git and gh ---------------- */

/* Run a command (NULL-terminated arguments) in cwd; its output goes to out, or nowhere.
   Returns the exit code, -1 when it could not be run. */
static int run(const char *cwd, buf_t *out, ...)
{
    char *argv[MAX_ARGS + 1];
    int fd[2] = {-1, -1}, st = 0, n = 0;
    pid_t pid;
    va_list ap;

    va_start(ap, out);
    while (n < MAX_ARGS && (argv[n] = va_arg(ap, char *)) != NULL) n++;
    va_end(ap);
    argv[n] = NULL;
    if (out && pipe(fd) != 0) return -1;
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    if (pid < 0) {
        if (out) {
            close(fd[0]);
            close(fd[1]);
        }
        return -1;
    }
    if (pid == 0) {
        int nul = open("/dev/null", O_RDWR);
        if (cwd && chdir(cwd) != 0) _exit(126);
        if (nul >= 0) dup2(nul, 0);
        if (out) {
            dup2(fd[1], 1);
            close(fd[0]);
            close(fd[1]);
        } else if (nul >= 0) {
            dup2(nul, 1);
        }
        if (g_quiet && nul >= 0) dup2(nul, 2);
        execvp(argv[0], argv);
        _exit(127);
    }
    if (out) {
        char tmp[4096];
        close(fd[1]);
        for (;;) {
            ssize_t r = read(fd[0], tmp, sizeof tmp);
            if (r > 0) buf_append(out, tmp, (size_t)r);
            else if (r < 0 && errno == EINTR) continue;
            else break;
        }
        close(fd[0]);
    }
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void trim(buf_t *b)
{
    while (b->len && strchr(" \t\r\n", b->p[b->len - 1])) b->p[--b->len] = 0;
}

/* Run a command that prints JSON and parse it; NULL when it fails. */
static json_value *parse_out(buf_t *out, int rc, const char *what)
{
    char err[160];
    json_value *j = NULL;
    if (rc == 0) j = json_parse(buf_str(out), out->len, err, sizeof err);
    if (!j && !tc_interrupted) ui_error("github: %s failed", what);
    buf_free(out);
    return j;
}

static const char *login_of(const json_value *o, const char *key)
{
    return json_get_str(json_get(o, key), "login", "");
}

/* ---------------- tinycode's own comments ---------------- */

static int marked(const char *body)
{
    return strstr(body, MARK) != NULL;
}

/* "seen=..." of a marked comment: the newest comment it answers ("" if none). */
static void seen_of(const char *body, char *out, size_t n)
{
    const char *p = strstr(body, MARK), *e = p ? strstr(p, "-->") : NULL, *s;
    size_t i = 0;
    out[0] = 0;
    s = p ? strstr(p, "seen=") : NULL;
    if (!s || !e || s > e) return;
    for (s += 5; *s && *s != ' ' && s < e && i + 1 < n; s++) out[i++] = *s;
    out[i] = 0;
}

/* The comment without the marker line. */
static const char *unmarked(const char *body)
{
    const char *p = strstr(body, MARK), *e = p ? strstr(p, "-->") : NULL;
    if (!e) return body;
    e += 3;
    while (*e == '\n' || *e == '\r' || *e == ' ') e++;
    return e;
}

static void later(char *best, size_t n, const char *t)
{
    if (strcmp(t, best) > 0) tc_strlcpy(best, t, n);
}

/* Post a comment to an issue or a pull request ("issue" / "pr"). */
static int post(gh_t *g, const char *what, int num, const char *seen, const char *text)
{
    char path[1200], nstr[16];
    buf_t b;
    int rc;
    buf_init(&b);
    if (seen && *seen) buf_printf(&b, MARK " seen=%s -->\n", seen);
    else buf_puts(&b, MARK " -->\n");
    buf_printf(&b, "**tinycode** (`%s`)\n\n%s\n", config_active(g->cfg)->model, text);
    snprintf(path, sizeof path, "%s/" WORK "/comment.md", g->root);
    snprintf(nstr, sizeof nstr, "%d", num);
    tc_mkdirs_for(path);
    rc = tc_write_file(path, b.p, b.len);
    buf_free(&b);
    if (rc == 0) rc = run(g->root, NULL, "gh", what, "comment", nstr, "--body-file", path, NULL);
    remove(path);
    if (rc != 0) ui_error("github: the comment to %s #%d could not be posted", what, num);
    return rc == 0 ? 0 : -1;
}

/* ---------------- work that was tried already ---------------- */

static int tried(gh_t *g, const char *key)
{
    int i;
    for (i = 0; i < g->ndone; i++)
        if (!strcmp(g->done[i], key)) return 1;
    if (g->ndone == 64) {
        memmove(g->done[0], g->done[1], sizeof g->done[0] * 63);
        g->ndone--;
    }
    tc_strlcpy(g->done[g->ndone++], key, sizeof g->done[0]);
    return 0;
}

/* ---------------- working copies ---------------- */

static void wt_path(gh_t *g, int issue, char *out, size_t n)
{
    snprintf(out, n, "%s/" WORK "/issue-%d", g->root, issue);
}

/* The working copy of an issue, on the branch tinycode/issue-N: made from the pull
   request's branch when there is one, else from the default branch. */
static int wt_prepare(gh_t *g, int issue, char *wt, size_t n)
{
    char br[64], ref[200];
    int rc = 0;
    wt_path(g, issue, wt, n);
    snprintf(br, sizeof br, BRANCH "%d", issue);
    run(g->root, NULL, "git", "fetch", "-q", "origin", NULL);
    g_quiet = 1;
    if (!tc_is_dir(wt)) {
        run(g->root, NULL, "git", "worktree", "prune", NULL);
        tc_mkdirs_for(wt);
        snprintf(ref, sizeof ref, "origin/%s", br);
        if (run(g->root, NULL, "git", "rev-parse", "-q", "--verify", ref, NULL) != 0)
            snprintf(ref, sizeof ref, "origin/%s", g->base);
        g_quiet = 0;
        rc = run(g->root, NULL, "git", "worktree", "add", "-q", "-B", br, wt, ref, NULL);
    } else {
        /* take what was pushed meanwhile, when that is possible without a merge */
        snprintf(ref, sizeof ref, "origin/%s", br);
        run(wt, NULL, "git", "merge", "-q", "--ff-only", ref, NULL);
        snprintf(ref, sizeof ref, "origin/%s", g->base);
        run(wt, NULL, "git", "merge", "-q", "--ff-only", ref, NULL);
    }
    g_quiet = 0;
    if (rc != 0) ui_error("github: the working copy %s could not be made", wt);
    return rc == 0 ? 0 : -1;
}

/* Commit everything in the working copy. 1 committed, 0 nothing to commit, -1 failed. */
static int commit_all(const char *wt, const char *msg, const char *body)
{
    run(wt, NULL, "git", "add", "-A", NULL);
    if (run(wt, NULL, "git", "diff", "--cached", "--quiet", NULL) == 0) return 0;
    if (body && *body)
        return run(wt, NULL, "git", "commit", "-q", "-m", msg, "-m", body, NULL) == 0 ? 1 : -1;
    return run(wt, NULL, "git", "commit", "-q", "-m", msg, NULL) == 0 ? 1 : -1;
}

static int push_branch(const char *wt, const char *br)
{
    char ref[200];
    snprintf(ref, sizeof ref, "HEAD:refs/heads/%s", br);
    return run(wt, NULL, "git", "push", "-q", "origin", ref, NULL);
}

/* Commits in HEAD that ref does not have (-1 when ref is unknown). */
static int ahead_of(const char *wt, const char *ref)
{
    char range[240];
    buf_t out;
    int n = -1;
    buf_init(&out);
    snprintf(range, sizeof range, "%s..HEAD", ref);
    g_quiet = 1;
    if (run(wt, &out, "git", "rev-list", "--count", range, NULL) == 0) n = atoi(buf_str(&out));
    g_quiet = 0;
    buf_free(&out);
    return n;
}

/* ---------------- one piece of work for the model ---------------- */

static void one_line(buf_t *out, const char *s, size_t max)
{
    size_t i;
    for (i = 0; s[i] && i < max; i++) buf_putc(out, s[i] == '\n' || s[i] == '\r' ? ' ' : s[i]);
    if (s[i]) buf_puts(out, "...");
}

/* The plan as a Markdown checklist; returns ST_OK when all of it is finished. */
static int plan_checklist(tplan_t *tp, buf_t *out)
{
    int i, st = ST_OK;
    if (!tp) {
        buf_puts(out, "No plan could be made for this.\n");
        return ST_FAILED;
    }
    if (tplan_is_open(tp) || tplan_blocked(tp)) st = ST_PARTIAL;
    buf_printf(out, "Plan **%s**: %d of %d steps done.\n\n", tp->title, tplan_done_count(tp),
               tp->n);
    for (i = 0; i < tp->n; i++) {
        const step_t *s = &tp->steps[i];
        int unfinished = s->status == STEP_SKIPPED && s->note &&
                         !strncmp(s->note, "NOT FINISHED", 12);
        if (unfinished) st = ST_PARTIAL;
        buf_printf(out, "- [%c] %d. %s", s->status == STEP_DONE ? 'x' : ' ', s->id, s->title);
        if (s->status != STEP_DONE && s->status != STEP_PENDING)
            buf_printf(out, " (%s)", tplan_status_name(s->status));
        if (s->note && *s->note) {
            buf_puts(out, ": ");
            one_line(out, s->note, 300);
        }
        buf_putc(out, '\n');
    }
    for (i = 0; i < tp->nreq; i++)
        if (tp->reqs[i].status == REQ_FAILED) {
            st = ST_PARTIAL;
            buf_printf(out, "- requirement %s is not verified: ", tp->reqs[i].id);
            one_line(out, tp->reqs[i].text, 200);
            buf_putc(out, '\n');
        }
    return st;
}

/* Open pull request of a branch: its URL to out ("" if none). */
static void pr_of(gh_t *g, const char *br, buf_t *out)
{
    buf_reset(out);
    run(g->root, out, "gh", "pr", "list", "--head", br, "--state", "open", "--json", "url",
        "--jq", ".[0].url", NULL);
    trim(out);
}

/* Write the description of the pull request (the plan and how far it is) to a file. */
static void pr_body(gh_t *g, int issue, const char *checklist, char *path, size_t n)
{
    buf_t b;
    buf_init(&b);
    buf_printf(&b, MARK " -->\nCloses #%d\n\n%s\n\n---\n*Made by tinycode %s with `%s`: one "
                   "commit for every step of the plan. Comment on this pull request or review "
                   "it, and tinycode makes the changes.*\n", issue, checklist, TC_VERSION,
               config_active(g->cfg)->model);
    snprintf(path, n, "%s/" WORK "/pr.md", g->root);
    tc_write_file(path, b.p, b.len);
    buf_free(&b);
}

/* A plan that runs shows in git: the plan itself is the first (empty) commit and opens
   the pull request as a draft, every step that changed something is a commit of its own,
   pushed at once, and the checklist in the pull request is kept up to date. */
typedef struct {
    gh_t *g;
    int issue;
    int owns_pr;        /* the work for the issue itself: it opens and describes the PR */
    const char *title;  /* of the issue */
    const char *wt;
} hook_t;

static void plan_hook(void *ctx, tplan_t *tp, const step_t *s)
{
    hook_t *h = ctx;
    gh_t *g = h->g;
    char br[64], ref[200], path[1200];
    buf_t m, list, url;
    int pushed = 1;

    snprintf(br, sizeof br, BRANCH "%d", h->issue);
    buf_init(&m);
    buf_init(&list);
    buf_init(&url);
    if (!s) {
        snprintf(ref, sizeof ref, "origin/%s", g->base);
        if (!h->owns_pr) goto out;
        if (ahead_of(h->wt, ref) <= 0) { /* a pull request needs a commit: the plan is it */
            plan_checklist(tp, &list);
            buf_printf(&m, "Plan: %s (#%d)", tp->title, h->issue);
            run(h->wt, NULL, "git", "commit", "-q", "--allow-empty", "-m", buf_str(&m), "-m",
                buf_str(&list), NULL);
            buf_reset(&list);
        }
    } else {
        buf_printf(&m, "Step %d: %s (#%d)", s->id, s->title, h->issue);
        if (commit_all(h->wt, buf_str(&m), s->note) != 1) pushed = 0;
    }
    if (pushed && push_branch(h->wt, br) != 0) {
        ui_error("github: git push failed - the commits stay in %s", h->wt);
        goto out;
    }
    if (!h->owns_pr) goto out;
    plan_checklist(tp, &list);
    pr_body(g, h->issue, buf_str(&list), path, sizeof path);
    pr_of(g, br, &url);
    if (url.len) {
        run(g->root, NULL, "gh", "pr", "edit", br, "--body-file", path, NULL);
    } else if (run(g->root, &url, "gh", "pr", "create", "--head", br, "--base", g->base,
                   "--title", h->title, "--body-file", path, "--draft", NULL) == 0) {
        trim(&url);
        buf_reset(&m);
        buf_printf(&m, "Working on it: %s (a draft for now). The plan is in the pull request; "
                       "every finished step is a commit there.", buf_str(&url));
        post(g, "issue", h->issue, "", buf_str(&m));
        ui_info("[github: issue #%d - %s]", h->issue, buf_str(&url));
    }
    remove(path);
out:
    buf_free(&m);
    buf_free(&list);
    buf_free(&url);
}

/* Keep the computer awake while pid lives (macOS). */
static pid_t keep_awake(pid_t pid)
{
    char p[24];
    pid_t c;
    if (access("/usr/bin/caffeinate", X_OK) != 0) return -1;
    snprintf(p, sizeof p, "%d", (int)pid);
    c = fork();
    if (c == 0) {
        execl("/usr/bin/caffeinate", "caffeinate", "-i", "-w", p, (char *)NULL);
        _exit(127);
    }
    return c;
}

/* Let the model work in the working copy wt, in a process of its own: JOB_ANALYSE is one
   answer with the reading tools only, JOB_PLAN makes a plan from the text and runs it (or
   goes on with the plan a stopped run left in the plans directory). The answer / what the
   plan did comes back in result. */
static int job(gh_t *g, int kind, const char *wt, const char *plans, const char *text,
               const char *type, const char *images, hook_t *hook, buf_t *result)
{
    char rpath[1200];
    pid_t pid, awake;
    int st = 0;
    char *r;

    snprintf(rpath, sizeof rpath, "%s.result", wt);
    remove(rpath);
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    if (pid < 0) return ST_FAILED;
    if (pid == 0) {
        static config_t cfg;
        static agent_t a;
        buf_t out;
        int code;
        cfg = *g->cfg;
        if (chdir(wt) != 0) _exit(ST_FAILED);
        buf_init(&out);
        if (kind == JOB_ANALYSE) {
            char *t;
            int rc;
            agent_init(&a, &cfg, 0, NULL);
            tc_strlcpy(a.only_groups, "read", sizeof a.only_groups);
            agent_update_tools(&a);
            while (images && *images) { /* sent with the task */
                char path[1200];
                size_t l = strcspn(images, "\n");
                snprintf(path, sizeof path, "%.*s", (int)l, images);
                if (*path) agent_attach_image(&a, path);
                images += l + (images[l] == '\n');
            }
            rc = agent_user_turn(&a, text);
            t = agent_last_text(&a);
            buf_puts(&out, t);
            trim(&out);
            code = rc == 0 && out.len ? ST_OK : ST_FAILED;
            free(t);
        } else {
            char latest[1100];
            tc_strlcpy(cfg.mode, "auto", sizeof cfg.mode);
            tc_strlcpy(cfg.plans_dir, plans, sizeof cfg.plans_dir);
            agent_init(&a, &cfg, 0, NULL);
            a.unattended = 1;
            a.plan_hook = plan_hook;
            a.hook_ctx = hook;
            if (tplan_latest(cfg.plans_dir, latest, sizeof latest) == 0 &&
                agent_plan_load(&a, "") == 0) {
                if (tplan_is_open(a.tp)) agent_plan_continue(&a); /* a stopped run goes on */
            } else {
                free(a.plan_task);
                a.plan_task = xstrdup(text);
                agent_set_plan_mode(&a, 1);
                a.plan_path[0] = 0;
                tc_strlcpy(a.plan_type, type, sizeof a.plan_type); /* "" = the model says */
                agent_user_turn(&a, text);
            }
            code = plan_checklist(a.tp, &out);
        }
        ui_end_response();
        if (tc_interrupted) code = ST_INTR;
        tc_write_file(rpath, buf_str(&out), out.len);
        fflush(stdout);
        fflush(stderr);
        http_close_all();
        _exit(code);
    }
    awake = keep_awake(pid);
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR) break;
    if (awake > 0) {
        kill(awake, SIGTERM);
        while (waitpid(awake, NULL, 0) < 0)
            if (errno != EINTR) break;
    }
    r = tc_read_file(rpath, NULL);
    if (r) buf_puts(result, r);
    free(r);
    remove(rpath);
    if (tc_interrupted) return ST_INTR;
    return WIFEXITED(st) && WEXITSTATUS(st) <= ST_INTR ? WEXITSTATUS(st) : ST_FAILED;
}

/* ---------------- issues ---------------- */

/* What an issue needs. seen: the newest of the user's comments (the answer is marked with
   it, so the same comment is never answered twice). */
static int issue_action(gh_t *g, const json_value *is, char *seen, size_t n)
{
    const json_value *c;
    char last[64] = "", s[64];
    int bot = 0, news = 0, impl = 0;
    for (c = json_get(is, "comments") ? json_get(is, "comments")->u.kids.head : NULL; c;
         c = c->next) {
        const char *body = json_get_str(c, "body", "");
        if (!marked(body)) continue;
        bot = 1;
        seen_of(body, s, sizeof s);
        later(last, sizeof last, s);
    }
    tc_strlcpy(seen, last[0] ? last : "0", n);
    for (c = json_get(is, "comments") ? json_get(is, "comments")->u.kids.head : NULL; c;
         c = c->next) {
        const char *body = json_get_str(c, "body", ""), *at = json_get_str(c, "createdAt", "");
        if (marked(body) || strcmp(login_of(c, "author"), g->me) != 0) continue;
        if (strcmp(at, last[0] ? last : "0") <= 0) continue;
        news++;
        later(seen, n, at);
        while (*body == ' ' || *body == '\n' || *body == '\r') body++;
        if (!strncmp(body, "/implement", 10)) impl = 1;
    }
    if (!bot && !impl) return ACT_ANALYSE; /* a new issue (with /implement: straight to work) */
    if (!news) return ACT_NONE;
    return impl ? ACT_IMPLEMENT : ACT_ANALYSE;
}

/* The issue and what was said in it, as text for the model. */
static void issue_text(gh_t *g, const json_value *is, buf_t *out)
{
    const json_value *c;
    buf_t d;
    buf_printf(out, "GitHub issue #%d of this project: %s\n\n", (int)json_get_num(is, "number", 0),
               json_get_str(is, "title", ""));
    buf_printf(out, "%.6000s\n", json_get_str(is, "body", ""));
    buf_init(&d);
    for (c = json_get(is, "comments") ? json_get(is, "comments")->u.kids.head : NULL; c;
         c = c->next) {
        const char *body = json_get_str(c, "body", "");
        int bot = marked(body);
        if (!bot && strcmp(login_of(c, "author"), g->me) != 0) continue;
        buf_printf(&d, "\n--- %s wrote:\n%.4000s\n", bot ? "tinycode (you, earlier)" : "the author",
                   unmarked(body));
    }
    if (d.len) {
        const char *s = buf_str(&d);
        buf_puts(out, "\nDiscussion in the issue so far:\n");
        if (d.len > 9000) {
            s += d.len - 9000;
            buf_puts(out, "[older comments left out]\n...");
        }
        buf_puts(out, s);
    }
    buf_free(&d);
}

/* ---------------- images in an issue ---------------- */

#define ISSUE_IMAGES 4 /* at most this many go to the model, the latest ones */

/* Does the model take images? Anthropic's do; an Ollama model says so in /api/show. */
static int model_sees_images(gh_t *g)
{
    profile_t *p = config_active(g->cfg);
    const char *hdrs[] = {"Content-Type: application/json", NULL};
    char url[700], err[256], perr[64];
    http_response resp;
    json_value *j, *c;
    buf_t req;
    int yes = 0;
    if (strstr(p->base_url, "anthropic.com")) return 1;
    snprintf(url, sizeof url, "%s/api/show", p->base_url);
    buf_init(&req);
    buf_puts(&req, "{\"model\":");
    json_write_string(&req, p->model, strlen(p->model));
    buf_putc(&req, '}');
    http_response_init(&resp);
    if (http_request("POST", url, hdrs, req.p, req.len, NULL, NULL, &resp, 10000, err,
                     sizeof err) == 0 && resp.status == 200 &&
        (j = json_parse(buf_str(&resp.body), resp.body.len, perr, sizeof perr)) != NULL) {
        for (c = json_get(j, "capabilities") ? json_get(j, "capabilities")->u.kids.head : NULL;
             c; c = c->next)
            if (c->type == JSON_STRING && !strcmp(c->u.str.s, "vision")) yes = 1;
        json_free(j);
    }
    http_response_free(&resp);
    buf_free(&req);
    return yes;
}

static int has_image_ref(const char *md)
{
    return strstr(md, "![") || strstr(md, "<img") || strstr(md, "user-attachments/assets");
}

/* The src of every <img> in GitHub's rendered HTML (private images there carry a short-lived
   signed address, so no login is needed to fetch them), appended to urls one per line. */
static int img_srcs(const char *html, const char *where, buf_t *urls)
{
    const char *p = html;
    int n = 0;
    while ((p = strstr(p, "<img")) != NULL) {
        const char *end = strchr(p, '>'), *src = strstr(p, " src=\"");
        p += 4;
        if (!end || !src || src > end) continue;
        src += 6;
        {
            const char *q = strchr(src, '"');
            buf_t u;
            if (!q || q > end || strncmp(src, "https://", 8) != 0) continue;
            buf_init(&u);
            for (; src < q; src++) { /* &amp; and friends in an attribute */
                if (!strncmp(src, "&amp;", 5)) { buf_putc(&u, '&'); src += 4; }
                else if (!strncmp(src, "&quot;", 6)) { buf_putc(&u, '"'); src += 5; }
                else if (*src == '\n' || *src == ' ') break;
                else buf_putc(&u, *src);
            }
            buf_printf(urls, "%s\t%s\n", where, buf_str(&u));
            buf_free(&u);
            n++;
        }
    }
    return n;
}

/* The images of the issue and of its author's comments, downloaded next to the working copy.
   paths gets the files (one per line), list a numbered description for the task. */
static int issue_images(gh_t *g, const json_value *is, const char *wt, buf_t *paths,
                        buf_t *list)
{
    int num = (int)json_get_num(is, "number", 0), n = 0, any = 0, k, total;
    const json_value *c;
    char api[200], dir[1200], perr[64];
    buf_t out, urls;
    json_value *j;

    any = has_image_ref(json_get_str(is, "body", ""));
    for (c = json_get(is, "comments") ? json_get(is, "comments")->u.kids.head : NULL; c;
         c = c->next)
        if (!marked(json_get_str(c, "body", "")) && !strcmp(login_of(c, "author"), g->me) &&
            has_image_ref(json_get_str(c, "body", "")))
            any = 1;
    if (!any) return 0;

    buf_init(&out);
    buf_init(&urls);
    snprintf(api, sizeof api, "repos/{owner}/{repo}/issues/%d", num);
    g_quiet = 1;
    if (run(g->root, &out, "gh", "api", api, "-H", "Accept: application/vnd.github.html+json",
            NULL) == 0 && (j = json_parse(buf_str(&out), out.len, perr, sizeof perr)) != NULL) {
        img_srcs(json_get_str(j, "body_html", ""), "the issue description", &urls);
        json_free(j);
    }
    buf_reset(&out);
    snprintf(api, sizeof api, "repos/{owner}/{repo}/issues/%d/comments?per_page=100", num);
    if (run(g->root, &out, "gh", "api", api, "-H", "Accept: application/vnd.github.html+json",
            NULL) == 0 && (j = json_parse(buf_str(&out), out.len, perr, sizeof perr)) != NULL) {
        for (c = j->type == JSON_ARRAY ? j->u.kids.head : NULL; c; c = c->next) {
            char where[120];
            if (strcmp(login_of(c, "user"), g->me) != 0) continue;
            snprintf(where, sizeof where, "a comment of the author (%.40s)",
                     json_get_str(c, "created_at", ""));
            img_srcs(json_get_str(c, "body_html", ""), where, &urls);
        }
        json_free(j);
    }
    g_quiet = 0;

    snprintf(dir, sizeof dir, "%s.images", wt);
    run(NULL, NULL, "rm", "-rf", dir, NULL);
    {
        char probe[1300];
        snprintf(probe, sizeof probe, "%s/x", dir);
        tc_mkdirs_for(probe);
    }
    {   /* the latest ones */
        const char *u = buf_str(&urls);
        for (total = 0, k = 0; u[k]; k++)
            if (u[k] == '\n') total++;
        for (k = 0; *u; k++) {
            const char *nl = strchr(u, '\n'), *tab = strchr(u, '\t');
            char where[160], url[4096], path[1300], typed[1310];
            if (!nl || !tab || tab > nl) break;
            if (k >= total - ISSUE_IMAGES) {
                snprintf(where, sizeof where, "%.*s", (int)(tab - u), u);
                snprintf(url, sizeof url, "%.*s", (int)(nl - tab - 1), tab + 1);
                snprintf(path, sizeof path, "%s/image-%d", dir, k + 1);
                g_quiet = 1;
                if (run(NULL, NULL, "curl", "-sfL", "--proto", "=https", "--max-time", "60",
                        "--max-filesize", "20971520", "-o", path, url, NULL) == 0 &&
                    image_file_ok(path)) {
                    char *data;
                    size_t len = 0;
                    const char *mime, *ext;
                    data = tc_read_file(path, &len);
                    mime = data ? image_mime((const unsigned char *)data, len) : NULL;
                    ext = !mime ? "img" : strstr(mime, "png") ? "png" : strstr(mime, "gif") ? "gif"
                        : strstr(mime, "webp") ? "webp" : "jpg";
                    free(data);
                    snprintf(typed, sizeof typed, "%s.%s", path, ext);
                    if (rename(path, typed) == 0) {
                        n++;
                        buf_printf(paths, "%s\n", typed);
                        buf_printf(list, "%d. from %s\n", n, where);
                    }
                } else {
                    remove(path);
                    ui_info("[github: issue #%d - an image could not be downloaded]", num);
                }
                g_quiet = 0;
            }
            u = nl + 1;
        }
        if (total > ISSUE_IMAGES)
            buf_printf(list, "(%d older images of the issue are left out)\n",
                       total - ISSUE_IMAGES);
    }
    buf_free(&out);
    buf_free(&urls);
    return n;
}

static void do_analyse(gh_t *g, const json_value *is, const char *seen)
{
    int num = (int)json_get_num(is, "number", 0), st, nimg = 0, blind = 0;
    char wt[1100];
    buf_t text, res, c, paths;

    ui_info("[github: issue #%d - analysing: %s]", num, json_get_str(is, "title", ""));
    if (wt_prepare(g, num, wt, sizeof wt) != 0) return;
    buf_init(&text);
    buf_init(&res);
    buf_init(&c);
    buf_init(&paths);
    buf_puts(&text,
             "Analyse the GitHub issue below. Do not change any file.\n"
             "First look at the code that matters: search for it, then read only the parts "
             "you need. Then answer the author, in the language the issue is written in:\n"
             "1. What it is about - for a bug the likely cause, for a feature what has to "
             "change. Name the files and functions.\n"
             "2. How you would do it, in a few steps.\n"
             "3. Questions for the author - only what the code cannot tell you.\n"
             "Your last message is posted to the issue as a comment exactly as you write it, "
             "so write that comment (Markdown) and nothing else.\n\n");
    issue_text(g, is, &text);
    {   /* screenshots and pictures in the issue */
        buf_t list;
        buf_init(&list);
        nimg = issue_images(g, is, wt, &paths, &list);
        if (nimg && model_sees_images(g)) {
            ui_info("[github: issue #%d - %d image%s from the issue sent with it]", num, nimg,
                    nimg > 1 ? "s" : "");
            buf_printf(&text, "\nThe images of the issue are attached to this message, in "
                              "this order:\n%s", buf_str(&list));
        } else if (nimg) {
            ui_info("[github: issue #%d - %d image%s in the issue, but the model does not take "
                    "images]", num, nimg, nimg > 1 ? "s" : "");
            buf_printf(&text, "\nThe issue has %d image%s you cannot see (this model does not "
                              "take images). Work from the text, and if the image matters, "
                              "ask the author to describe it.\n", nimg, nimg > 1 ? "s" : "");
            buf_reset(&paths);
            blind = nimg;
        }
        buf_free(&list);
    }
    st = job(g, JOB_ANALYSE, wt, "", buf_str(&text), "", buf_str(&paths), NULL, &res);
    if (st == ST_OK) {
        if (blind)
            buf_printf(&res, "\n\n*The %d image%s in the issue %s not seen: the model `%s` "
                             "does not take images.*", blind, blind > 1 ? "s" : "",
                       blind > 1 ? "were" : "was", config_active(g->cfg)->model);
        buf_printf(&c, "%s\n\n---\n*Comment to refine this analysis, or write `/implement` and "
                       "tinycode makes the change and opens a pull request.*", buf_str(&res));
        post(g, "issue", num, seen, buf_str(&c));
    } else if (st != ST_INTR) {
        post(g, "issue", num, seen, "The analysis did not finish (the model gave no answer). "
                                    "Comment here to have it tried again.");
    }
    buf_free(&text);
    buf_free(&res);
    buf_free(&c);
    buf_free(&paths);
}

/* Directory for the plans of one piece of work (outside the working copy, so they are
   not committed); a stopped run finds its plan there again. */
static int plans_dir(gh_t *g, int issue, const char *kind, const char *seen, char *out, size_t n)
{
    char key[80];
    size_t i;
    tc_strlcpy(key, seen, sizeof key);
    for (i = 0; key[i]; i++)
        if (!(key[i] >= '0' && key[i] <= '9')) key[i] = '_';
    if ((size_t)snprintf(out, n, "%s/" WORK "/issue-%d.plans/%s-%s", g->root, issue, kind, key) >=
        sizeof ((config_t *)0)->plans_dir) {
        ui_error("github: the path of the repository is too long");
        return -1;
    }
    return 0;
}

/* "/implement feature ...": the kind of plan named after the command of the newest such
   comment ("" when none is named - the model says then). */
static const char *implement_type(gh_t *g, const json_value *is)
{
    const json_value *c;
    const char *type = "";
    for (c = json_get(is, "comments") ? json_get(is, "comments")->u.kids.head : NULL; c;
         c = c->next) {
        const char *b = json_get_str(c, "body", ""), *t;
        char w[32];
        size_t n = 0;
        if (marked(b) || strcmp(login_of(c, "author"), g->me) != 0) continue;
        while (*b == ' ' || *b == '\n' || *b == '\r') b++;
        if (strncmp(b, "/implement", 10) != 0) continue;
        for (b += 10; *b == ' '; b++) {}
        while (b[n] && !strchr(" \r\n", b[n]) && n + 1 < sizeof w) { w[n] = b[n]; n++; }
        w[n] = 0;
        t = n ? tplan_type_name(w) : NULL;
        type = t ? t : "";
    }
    return type;
}

static void do_implement(gh_t *g, const json_value *is, const char *seen)
{
    int num = (int)json_get_num(is, "number", 0), st, ahead, rc = 0;
    const char *title = json_get_str(is, "title", ""), *type = implement_type(g, is);
    char wt[1100], plans[1200], br[64], ref[200], bpath[1200];
    buf_t text, res, c, out;
    hook_t hook;

    ui_info("[github: issue #%d - implementing: %s]", num, title);
    if (wt_prepare(g, num, wt, sizeof wt) != 0 ||
        plans_dir(g, num, "implement", seen, plans, sizeof plans) != 0)
        return;
    snprintf(br, sizeof br, BRANCH "%d", num);
    buf_init(&text);
    buf_init(&res);
    buf_init(&c);
    buf_init(&out);
    issue_text(g, is, &text);
    buf_puts(&text, "\nMake the change this issue asks for, in this working copy. What it asks "
                    "for is what the discussion arrived at - the latest analysis and the "
                    "author's comments count, not the title of the issue. tinycode "
                    "commits the result and opens the pull request itself: do not run git "
                    "commit, git push or gh.");
    hook.g = g;
    hook.issue = num;
    hook.owns_pr = 1;
    hook.title = title;
    hook.wt = wt;
    st = job(g, JOB_PLAN, wt, plans, buf_str(&text), type, NULL, &hook, &res);
    if (st == ST_INTR) goto out;

    /* what the steps left uncommitted, then the pull request gets its final state */
    buf_printf(&c, "%s (#%d)", title, num);
    if (commit_all(wt, buf_str(&c), NULL) < 0) {
        buf_reset(&c);
        buf_printf(&c, "The change is made in the working copy but `git commit` failed "
                       "(is user.name / user.email set?).\n\n%s", buf_str(&res));
        post(g, "issue", num, seen, buf_str(&c));
        goto out;
    }
    snprintf(ref, sizeof ref, "origin/%s", g->base);
    ahead = ahead_of(wt, ref);
    buf_reset(&c);
    if (ahead <= 0) {
        buf_printf(&c, "No change was made.\n\n%s", buf_str(&res));
        post(g, "issue", num, seen, buf_str(&c));
        goto out;
    }
    if (push_branch(wt, br) != 0) {
        buf_printf(&c, "The change is committed on the local branch `%s`, but `git push` "
                       "failed.\n\n%s", br, buf_str(&res));
        post(g, "issue", num, seen, buf_str(&c));
        goto out;
    }
    pr_body(g, num, buf_str(&res), bpath, sizeof bpath);
    pr_of(g, br, &out);
    if (out.len) {
        run(g->root, NULL, "gh", "pr", "edit", br, "--body-file", bpath, NULL);
        if (st == ST_OK) run(g->root, NULL, "gh", "pr", "ready", br, NULL);
    } else {
        rc = st == ST_OK
                 ? run(g->root, &out, "gh", "pr", "create", "--head", br, "--base", g->base,
                       "--title", title, "--body-file", bpath, NULL)
                 : run(g->root, &out, "gh", "pr", "create", "--head", br, "--base", g->base,
                       "--title", title, "--body-file", bpath, "--draft", NULL);
        trim(&out);
    }
    remove(bpath);
    if (rc != 0 || !out.len) {
        buf_printf(&c, "The branch `%s` is pushed, but the pull request could not be "
                       "opened.\n\n%s", br, buf_str(&res));
        post(g, "issue", num, seen, buf_str(&c));
        goto out;
    }
    buf_printf(&c, "Pull request: %s%s", buf_str(&out),
               st == ST_OK ? " - finished, ready for review."
                           : "\n\nIt stays a draft: the plan did not finish, the pull request "
                             "says where it stopped.");
    post(g, "issue", num, seen, buf_str(&c));
    ui_info("[github: issue #%d - %s]", num, buf_str(&out));
out:
    buf_free(&text);
    buf_free(&res);
    buf_free(&c);
    buf_free(&out);
}

/* ---------------- pull requests ---------------- */

/* What the user wrote on the pull request since tinycode last answered: comments, reviews
   and comments on lines. Returns how many; newest gets the time of the latest. */
static int pr_feedback(gh_t *g, const json_value *pr, buf_t *fb, char *newest, size_t n)
{
    const json_value *c;
    char t0[64], s[64], api[96];
    int count = 0;
    json_value *inl;
    buf_t out;

    tc_strlcpy(t0, json_get_str(pr, "createdAt", "0"), sizeof t0);
    for (c = json_get(pr, "comments") ? json_get(pr, "comments")->u.kids.head : NULL; c;
         c = c->next) {
        seen_of(json_get_str(c, "body", ""), s, sizeof s);
        later(t0, sizeof t0, s);
    }
    tc_strlcpy(newest, t0, n);
    for (c = json_get(pr, "comments") ? json_get(pr, "comments")->u.kids.head : NULL; c;
         c = c->next) {
        const char *body = json_get_str(c, "body", ""), *at = json_get_str(c, "createdAt", "");
        if (marked(body) || strcmp(login_of(c, "author"), g->me) != 0 || strcmp(at, t0) <= 0)
            continue;
        buf_printf(fb, "\n--- comment:\n%.4000s\n", body);
        later(newest, n, at);
        count++;
    }
    for (c = json_get(pr, "reviews") ? json_get(pr, "reviews")->u.kids.head : NULL; c;
         c = c->next) {
        const char *body = json_get_str(c, "body", ""), *at = json_get_str(c, "submittedAt", "");
        if (!*body || marked(body) || strcmp(login_of(c, "author"), g->me) != 0 ||
            strcmp(at, t0) <= 0)
            continue;
        buf_printf(fb, "\n--- review:\n%.4000s\n", body);
        later(newest, n, at);
        count++;
    }
    /* comments on lines of the diff come from the API only */
    buf_init(&out);
    snprintf(api, sizeof api, "repos/{owner}/{repo}/pulls/%d/comments",
             (int)json_get_num(pr, "number", 0));
    g_quiet = 1;
    inl = run(g->root, &out, "gh", "api", api, NULL) == 0
              ? json_parse(buf_str(&out), out.len, s, sizeof s) : NULL;
    g_quiet = 0;
    buf_free(&out);
    for (c = inl && inl->type == JSON_ARRAY ? inl->u.kids.head : NULL; c; c = c->next) {
        const char *body = json_get_str(c, "body", ""), *at = json_get_str(c, "created_at", "");
        int line = (int)json_get_num(c, "line", json_get_num(c, "original_line", 0));
        if (marked(body) || strcmp(login_of(c, "user"), g->me) != 0 || strcmp(at, t0) <= 0)
            continue;
        buf_printf(fb, "\n--- on %s", json_get_str(c, "path", "?"));
        if (line > 0) buf_printf(fb, ", line %d", line);
        buf_printf(fb, ":\n%.4000s\n", body);
        later(newest, n, at);
        count++;
    }
    json_free(inl);
    return count;
}

static void do_revise(gh_t *g, const json_value *pr, int issue, const char *feedback,
                      const char *seen)
{
    int num = (int)json_get_num(pr, "number", 0), st, news;
    char wt[1100], plans[1200], br[64], ref[200], nstr[16], start[64];
    const char *type;
    buf_t text, res, c, out;
    json_value *is;
    hook_t hook;

    ui_info("[github: pull request #%d - making the requested changes]", num);
    if (wt_prepare(g, issue, wt, sizeof wt) != 0 ||
        plans_dir(g, issue, "review", seen, plans, sizeof plans) != 0)
        return;
    snprintf(br, sizeof br, BRANCH "%d", issue);
    snprintf(nstr, sizeof nstr, "%d", issue);
    buf_init(&text);
    buf_init(&res);
    buf_init(&c);
    buf_init(&out);
    buf_printf(&text, "Pull request #%d of this project (\"%s\") was made in this working copy "
                      "for issue #%d. Its author reviewed it and asks for changes. Make them; "
                      "leave the rest of the pull request as it is.\n\nWhat the author wrote:\n%s",
               num, json_get_str(pr, "title", ""), issue, feedback);
    g_quiet = 1;
    is = run(g->root, &out, "gh", "issue", "view", nstr, "--json", "title,body", NULL) == 0
             ? json_parse(buf_str(&out), out.len, ref, sizeof ref) : NULL;
    g_quiet = 0;
    if (is)
        buf_printf(&text, "\nThe issue the pull request is for: %s\n%.3000s\n",
                   json_get_str(is, "title", ""), json_get_str(is, "body", ""));
    json_free(is);
    buf_reset(&out);
    snprintf(ref, sizeof ref, "origin/%s...HEAD", g->base);
    if (run(wt, &out, "git", "diff", "--stat", ref, NULL) == 0 && out.len)
        buf_printf(&text, "\nFiles the pull request changes so far:\n%.3000s\n", buf_str(&out));
    buf_puts(&text, "\ntinycode commits and pushes the result itself: do not run git commit, "
                    "git push or gh.");
    hook.g = g;
    hook.issue = issue;
    hook.owns_pr = 0;
    hook.title = "";
    hook.wt = wt;
    type = "";
    buf_reset(&out); /* where the branch is now: the steps push their commits themselves */
    run(wt, &out, "git", "rev-parse", "HEAD", NULL);
    trim(&out);
    tc_strlcpy(start, buf_str(&out), sizeof start);
    st = job(g, JOB_PLAN, wt, plans, buf_str(&text), type, NULL, &hook, &res);
    if (st == ST_INTR) goto out;

    buf_printf(&c, "Changes after the review of #%d", num);
    if (commit_all(wt, buf_str(&c), NULL) < 0) {
        buf_reset(&c);
        buf_printf(&c, "The changes are made in the working copy but `git commit` failed.\n\n%s",
                   buf_str(&res));
        post(g, "pr", num, seen, buf_str(&c));
        goto out;
    }
    news = ahead_of(wt, start);
    buf_reset(&c);
    if (news <= 0) {
        buf_printf(&c, "No change was made.\n\n%s", buf_str(&res));
    } else {
        if (push_branch(wt, br) != 0)
            buf_printf(&c, "The changes are committed locally, but `git push` failed.\n\n%s",
                       buf_str(&res));
        else
            buf_printf(&c, "The changes are pushed%s.\n\n%s",
                       st == ST_OK ? "" : " - the plan did not finish, see below", buf_str(&res));
    }
    post(g, "pr", num, seen, buf_str(&c));
out:
    buf_free(&text);
    buf_free(&res);
    buf_free(&c);
    buf_free(&out);
}

/* ---------------- the watch ---------------- */

/* Look at GitHub once and do the first piece of work found. 1 = something was done. */
static int pass(gh_t *g)
{
    buf_t out;
    json_value *list;
    const json_value *x;
    char seen[64], key[96];
    int rc, did = 0;

    buf_init(&out);
    rc = run(g->root, &out, "gh", "issue", "list", "--label", g->cfg->github_label, "--state",
             "open", "--limit", "50", "--json", "number,title,body,author,comments", NULL);
    list = parse_out(&out, rc, "gh issue list");
    for (x = list && list->type == JSON_ARRAY ? list->u.kids.head : NULL; x && !did; x = x->next) {
        int num = (int)json_get_num(x, "number", 0), act;
        if (strcmp(login_of(x, "author"), g->me) != 0) continue; /* only the user's own */
        act = issue_action(g, x, seen, sizeof seen);
        if (act == ACT_NONE) continue;
        snprintf(key, sizeof key, "issue-%d-%s", num, seen);
        if (tried(g, key)) continue;
        if (act == ACT_ANALYSE) do_analyse(g, x, seen);
        else do_implement(g, x, seen);
        did = 1;
    }
    json_free(list);
    if (did || tc_interrupted) return did;

    buf_init(&out);
    rc = run(g->root, &out, "gh", "pr", "list", "--state", "open", "--limit", "50", "--json",
             "number,title,headRefName,author,createdAt,comments,reviews", NULL);
    list = parse_out(&out, rc, "gh pr list");
    for (x = list && list->type == JSON_ARRAY ? list->u.kids.head : NULL; x && !did; x = x->next) {
        const char *head = json_get_str(x, "headRefName", "");
        int issue;
        buf_t fb;
        if (strncmp(head, BRANCH, sizeof BRANCH - 1) != 0 ||
            strcmp(login_of(x, "author"), g->me) != 0)
            continue;
        issue = atoi(head + sizeof BRANCH - 1);
        if (issue <= 0) continue;
        buf_init(&fb);
        if (pr_feedback(g, x, &fb, seen, sizeof seen) > 0) {
            snprintf(key, sizeof key, "pr-%d-%s", (int)json_get_num(x, "number", 0), seen);
            if (!tried(g, key)) {
                do_revise(g, x, issue, buf_str(&fb), seen);
                did = 1;
            }
        }
        buf_free(&fb);
    }
    json_free(list);
    return did;
}

/* Working copies of issues that are closed are removed (at start). */
static void cleanup(gh_t *g)
{
    char dir[1100];
    DIR *d;
    struct dirent *e;
    snprintf(dir, sizeof dir, "%s/" WORK, g->root);
    d = opendir(dir);
    if (!d) return;
    while ((e = readdir(d)) != NULL) {
        char wt[1400], plans[1400], br[64], nstr[16];
        int num = 0;
        buf_t out;
        if (sscanf(e->d_name, "issue-%d", &num) != 1 || num <= 0) continue;
        snprintf(nstr, sizeof nstr, "%d", num);
        if (strcmp(e->d_name + 6, nstr) != 0) continue; /* not issue-N.plans */
        buf_init(&out);
        g_quiet = 1;
        run(g->root, &out, "gh", "issue", "view", nstr, "--json", "state", "--jq", ".state", NULL);
        trim(&out);
        if (!strcmp(buf_str(&out), "CLOSED")) {
            snprintf(wt, sizeof wt, "%s/%s", dir, e->d_name);
            snprintf(plans, sizeof plans, "%s.plans", wt);
            snprintf(br, sizeof br, BRANCH "%d", num);
            run(g->root, NULL, "git", "worktree", "remove", "--force", wt, NULL);
            run(g->root, NULL, "git", "branch", "-D", br, NULL);
            run(g->root, NULL, "rm", "-rf", plans, NULL);
            snprintf(plans, sizeof plans, "%s.images", wt);
            run(g->root, NULL, "rm", "-rf", plans, NULL);
            g_quiet = 0;
            ui_info("[github: issue #%d is closed - its working copy is removed]", num);
        }
        g_quiet = 0;
        buf_free(&out);
    }
    closedir(d);
}

/* Keep tinycode's own files out of `git status` of the repository (locally only). */
static void exclude_work(gh_t *g)
{
    char path[1400];
    buf_t out;
    char *old;
    buf_init(&out);
    if (run(g->root, &out, "git", "rev-parse", "--git-common-dir", NULL) != 0) {
        buf_free(&out);
        return;
    }
    trim(&out);
    if (buf_str(&out)[0] == '/') snprintf(path, sizeof path, "%s/info/exclude", buf_str(&out));
    else snprintf(path, sizeof path, "%s/%s/info/exclude", g->root, buf_str(&out));
    buf_free(&out);
    old = tc_read_file(path, NULL);
    if (!old || !strstr(old, ".tinycode/")) {
        buf_t b;
        buf_init(&b);
        if (old) buf_puts(&b, old);
        if (b.len && b.p[b.len - 1] != '\n') buf_putc(&b, '\n');
        buf_puts(&b, ".tinycode/\n");
        tc_mkdirs_for(path);
        tc_write_file(path, b.p, b.len);
        buf_free(&b);
    }
    free(old);
}

int github_run(config_t *cfg, int once)
{
    static gh_t g;
    buf_t out;
    json_value *j;
    int rc, i;

    memset(&g, 0, sizeof g);
    g.cfg = cfg;
    buf_init(&out);
    g_quiet = 1;
    rc = run(NULL, &out, "git", "rev-parse", "--show-toplevel", NULL);
    g_quiet = 0;
    trim(&out);
    if (rc != 0 || !out.len) {
        ui_error("github: this is not a git repository - start tinycode --github inside one");
        buf_free(&out);
        return 2;
    }
    tc_strlcpy(g.root, buf_str(&out), sizeof g.root);
    buf_reset(&out);
    rc = run(g.root, &out, "gh", "api", "user", "--jq", ".login", NULL);
    trim(&out);
    if (rc != 0 || !out.len) {
        ui_error("github: the gh command is needed, logged in to GitHub (install it from "
                 "cli.github.com, then: gh auth login)");
        buf_free(&out);
        return 2;
    }
    tc_strlcpy(g.me, buf_str(&out), sizeof g.me);
    buf_reset(&out);
    rc = run(g.root, &out, "gh", "repo", "view", "--json", "nameWithOwner,defaultBranchRef", NULL);
    j = parse_out(&out, rc, "gh repo view (is this repository on GitHub?)");
    if (!j) return 2;
    tc_strlcpy(g.repo, json_get_str(j, "nameWithOwner", "?"), sizeof g.repo);
    tc_strlcpy(g.base, json_get_str(json_get(j, "defaultBranchRef"), "name", "main"),
               sizeof g.base);
    json_free(j);
    g_quiet = 1;
    run(g.root, NULL, "gh", "label", "create", cfg->github_label, "--description",
        "tinycode works on this issue", "--color", "5319e7", NULL); /* fails when it exists */
    g_quiet = 0;
    exclude_work(&g);
    cleanup(&g);
    ui_info("[github: watching %s as %s - issues with the label \"%s\"; %s]", g.repo, g.me,
            cfg->github_label, once ? "one look" : "Ctrl-C stops");

    for (;;) {
        while (!tc_interrupted && pass(&g)) {}
        if (once || tc_interrupted) break;
        for (i = 0; i < cfg->github_poll && !tc_interrupted; i++) tc_sleep_ms(1000);
    }
    return 0;
}
