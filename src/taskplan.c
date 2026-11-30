/* taskplan.c - structured, step-by-step plans kept and enforced by tinycode */
#include "taskplan.h"
#include "compat.h"
#include "ui.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static const char *DEFAULT_TEMPLATE =
    "# Plan template\n"
    "\n"
    "Every plan follows these phases in this order. Each step of the plan belongs to one\n"
    "phase (its `phase` key) and every phase has at least one step. A phase marked with\n"
    "`?` may be left out when it clearly does not apply.\n"
    "\n"
    "## Phases\n"
    "- environment: Environment check - verify the tools the task needs (compiler, build\n"
    "  tool, interpreter, libraries) and their versions.\n"
    "- analysis: Analysis of the current state - inspect the existing project in depth:\n"
    "  layout, relevant code, build system, conventions, existing tests. For a new project\n"
    "  confirm the directory is empty and note constraints.\n"
    "- design: Solution design - decide the structure: files and directories, modules,\n"
    "  data structures, interfaces. Record the decisions in the step detail.\n"
    "- implementation: Implementation - several small steps; each adds one feature or\n"
    "  module and leaves the code in a state that builds.\n"
    "- build: Build - build the whole program and fix all errors and warnings.\n"
    "- tests: Tests - add tests for the new behaviour, run them and fix failures.\n"
    "- docs?: Documentation - update or write README / usage notes.\n"
    "\n"
    "## Rules\n"
    "- Each step is small: about 1-5 tool calls.\n"
    "- Each step has a concrete, checkable done_when (a command that succeeds, a file that\n"
    "  exists, output that appears).\n"
    "- Usually 7-15 steps in total.\n";

const char *tplan_default_template(void) { return DEFAULT_TEMPLATE; }

char *tplan_template(const char **src)
{
    const char *home = getenv("HOME");
    char path[1100];
    char *t = tc_read_file(".tinycode/plan-template.md", NULL);
    if (t) {
        if (src) *src = ".tinycode/plan-template.md";
        return t;
    }
    if (home) {
        snprintf(path, sizeof path, "%s/.tinycode/plan-template.md", home);
        t = tc_read_file(path, NULL);
        if (t) {
            if (src) *src = "~/.tinycode/plan-template.md";
            return t;
        }
    }
    if (src) *src = "built-in";
    return xstrdup(DEFAULT_TEMPLATE);
}

int tplan_parse_phases(const char *t, phase_t *out, int max)
{
    const char *p = t;
    int in_phases = 0, n = 0;
    phase_t *cur = NULL;
    while (p && *p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char line[600];
        if (len >= sizeof line) len = sizeof line - 1;
        memcpy(line, p, len);
        line[len] = 0;
        if (line[0] == '#') {
            const char *h = line;
            while (*h == '#' || *h == ' ') h++;
            in_phases = tc_strcasecmp_prefix(h, "phases");
            cur = NULL;
        } else if (in_phases && line[0] == '-' && n < max) {
            char *k = line + 1, *colon, *dash;
            while (*k == ' ') k++;
            colon = strchr(k, ':');
            if (colon && colon - k > 0 && colon - k < 31) {
                phase_t *ph = &out[n];
                memset(ph, 0, sizeof *ph);
                memcpy(ph->key, k, (size_t)(colon - k));
                if (ph->key[strlen(ph->key) - 1] == '?') {
                    ph->optional = 1;
                    ph->key[strlen(ph->key) - 1] = 0;
                }
                k = colon + 1;
                while (*k == ' ') k++;
                dash = strstr(k, " - ");
                if (dash) {
                    size_t tl = (size_t)(dash - k);
                    if (tl >= sizeof ph->title) tl = sizeof ph->title - 1;
                    memcpy(ph->title, k, tl);
                    tc_strlcpy(ph->desc, dash + 3, sizeof ph->desc);
                } else {
                    tc_strlcpy(ph->title, k, sizeof ph->title);
                }
                cur = ph;
                n++;
            }
        } else if (in_phases && cur && (line[0] == ' ' || line[0] == '\t')) {
            const char *c = line;
            while (*c == ' ' || *c == '\t') c++;
            if (*c && strlen(cur->desc) + strlen(c) + 2 < sizeof cur->desc) {
                strcat(cur->desc, " ");
                strcat(cur->desc, c);
            }
        } else if (!line[0]) {
            cur = NULL;
        }
        p = nl ? nl + 1 : NULL;
    }
    return n;
}

static int phase_index(const tplan_t *tp, const char *key)
{
    int i;
    for (i = 0; i < tp->nphases; i++)
        if (strcmp(tp->phases[i].key, key) == 0) return i;
    return -1;
}

tplan_t *tplan_new(void)
{
    tplan_t *tp = (tplan_t *)xcalloc(1, sizeof *tp);
    tp->next_id = 1;
    return tp;
}

static void step_free(step_t *s)
{
    free(s->title);
    free(s->detail);
    free(s->done_when);
    free(s->note);
    memset(s, 0, sizeof *s);
}

void tplan_free(tplan_t *tp)
{
    int i;
    if (!tp) return;
    for (i = 0; i < tp->n; i++) step_free(&tp->steps[i]);
    free(tp->title);
    free(tp->task);
    free(tp);
}

static const char *const STATUS_NAMES[] = {"pending", "in_progress", "done", "skipped",
                                           "blocked"};

const char *tplan_status_name(int st)
{
    return (st >= 0 && st <= STEP_BLOCKED) ? STATUS_NAMES[st] : "pending";
}

int tplan_status_parse(const char *s)
{
    int i;
    if (!s) return -1;
    for (i = 0; i <= STEP_BLOCKED; i++)
        if (strcmp(s, STATUS_NAMES[i]) == 0) return i;
    if (strcmp(s, "active") == 0 || strcmp(s, "started") == 0) return STEP_ACTIVE;
    if (strcmp(s, "completed") == 0 || strcmp(s, "complete") == 0) return STEP_DONE;
    return -1;
}

static char *trimdup(const char *s)
{
    const char *e;
    if (!s) return xstrdup("");
    while (*s == ' ' || *s == '\t' || *s == '\n') s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n')) e--;
    return xstrndup(s, (size_t)(e - s));
}

static int set_step(step_t *st, int id, const json_value *in, char *err, size_t errlen, int idx)
{
    const char *title = json_get_str(in, "title", NULL);
    const char *dw = json_get_str(in, "done_when", NULL);
    char *t;
    if (!title || !*(t = trimdup(title))) {
        if (title) free(t);
        snprintf(err, errlen, "Step %d has no title. Every step needs a short title.", idx);
        return -1;
    }
    if (!dw || !*dw) {
        snprintf(err, errlen,
                 "Step %d (\"%s\") has no done_when. Give every step a concrete check, e.g. "
                 "\"make succeeds\" or \"src/main.c exists\".", idx, t);
        free(t);
        return -1;
    }
    memset(st, 0, sizeof *st);
    st->id = id;
    st->title = t;
    st->detail = trimdup(json_get_str(in, "detail", ""));
    st->done_when = trimdup(dw);
    st->note = xstrdup("");
    st->status = STEP_PENDING;
    return 0;
}

int tplan_from_input(tplan_t *tp, const json_value *in, const phase_t *phases, int nphases,
                     char *err, size_t errlen)
{
    const json_value *steps = json_get(in, "steps"), *s;
    const char *title = json_get_str(in, "title", NULL);
    int i = 0, k, last = 0;
    tp->nphases = 0;
    for (k = 0; k < nphases && k < TPLAN_MAX_PHASES; k++) tp->phases[tp->nphases++] = phases[k];
    if (!title || !*title) {
        snprintf(err, errlen, "Missing 'title': give the plan a short title.");
        return -1;
    }
    if (!steps || steps->type != JSON_ARRAY || json_count(steps) < 2) {
        snprintf(err, errlen, "'steps' must be an array with at least 2 steps, each "
                              "{\"title\", \"detail\", \"done_when\"}.");
        return -1;
    }
    if (json_count(steps) > TPLAN_MAX_STEPS) {
        snprintf(err, errlen, "Too many steps (%lu, max %d). Merge small steps.",
                 (unsigned long)json_count(steps), TPLAN_MAX_STEPS);
        return -1;
    }
    for (s = steps->u.kids.head; s; s = s->next) {
        if (s->type != JSON_OBJECT) {
            snprintf(err, errlen, "Step %d must be an object {\"title\", \"detail\", "
                                  "\"done_when\"}.", i + 1);
            goto fail;
        }
        if (set_step(&tp->steps[i], i + 1, s, err, errlen, i + 1) != 0) goto fail;
        tc_strlcpy(tp->steps[i].phase, json_get_str(s, "phase", ""), sizeof tp->steps[i].phase);
        i++;
        tp->n = i;
        if (tp->nphases) {
            step_t *st = &tp->steps[i - 1];
            int pi = phase_index(tp, st->phase);
            if (pi < 0) {
                buf_t m;
                buf_init(&m);
                buf_printf(&m, "Step %d (\"%s\") has %s phase \"%s\". Use one of:", i,
                           st->title, st->phase[0] ? "an unknown" : "no", st->phase);
                for (k = 0; k < tp->nphases; k++) buf_printf(&m, " %s", tp->phases[k].key);
                buf_puts(&m, ".");
                tc_strlcpy(err, m.p, errlen);
                buf_free(&m);
                goto fail;
            }
            if (pi < last) {
                snprintf(err, errlen, "Step %d (\"%s\", phase %s) comes after phase %s. Order "
                         "the steps by phase: ", i, st->title, st->phase, tp->phases[last].key);
                for (k = 0; k < tp->nphases; k++) {
                    strncat(err, tp->phases[k].key, errlen - strlen(err) - 1);
                    if (k + 1 < tp->nphases) strncat(err, ", ", errlen - strlen(err) - 1);
                }
                goto fail;
            }
            last = pi;
        }
    }
    for (k = 0; k < tp->nphases; k++) {
        int j, found = 0;
        if (tp->phases[k].optional) continue;
        for (j = 0; j < tp->n; j++)
            if (strcmp(tp->steps[j].phase, tp->phases[k].key) == 0) found = 1;
        if (!found) {
            snprintf(err, errlen, "The plan has no step for the required phase \"%s\" (%s). "
                     "Add at least one step with phase \"%s\".", tp->phases[k].key,
                     tp->phases[k].title, tp->phases[k].key);
            goto fail;
        }
    }
    free(tp->title);
    tp->title = trimdup(title);
    tp->next_id = i + 1;
    return 0;
fail:
    while (tp->n > 0) step_free(&tp->steps[--tp->n]);
    return -1;
}

json_value *tplan_to_json(const tplan_t *tp)
{
    json_value *j = json_object(), *arr = json_array();
    int i;
    json_set(j, "title", json_string(tp->title ? tp->title : ""));
    json_set(j, "task", json_string(tp->task ? tp->task : ""));
    json_set(j, "status", json_string(tplan_is_open(tp) ? "open" : "complete"));
    for (i = 0; i < tp->n; i++) {
        const step_t *s = &tp->steps[i];
        json_value *o = json_object();
        json_set(o, "id", json_number(s->id));
        if (s->phase[0]) json_set(o, "phase", json_string(s->phase));
        json_set(o, "title", json_string(s->title));
        json_set(o, "detail", json_string(s->detail));
        json_set(o, "done_when", json_string(s->done_when));
        json_set(o, "status", json_string(tplan_status_name(s->status)));
        json_set(o, "note", json_string(s->note));
        json_push(arr, o);
    }
    json_set(j, "steps", arr);
    if (tp->nphases) {
        json_value *ph = json_array();
        for (i = 0; i < tp->nphases; i++) {
            json_value *o = json_object();
            json_set(o, "key", json_string(tp->phases[i].key));
            json_set(o, "title", json_string(tp->phases[i].title));
            json_push(ph, o);
        }
        json_set(j, "phases", ph);
    }
    return j;
}

tplan_t *tplan_from_json(const json_value *j, char *err, size_t errlen)
{
    tplan_t *tp = tplan_new();
    const json_value *s;
    int maxid = 0;
    tp->title = xstrdup(json_get_str(j, "title", "Plan"));
    tp->task = xstrdup(json_get_str(j, "task", ""));
    for (s = json_get(j, "steps") ? json_get(j, "steps")->u.kids.head : NULL; s; s = s->next) {
        step_t *st;
        int status;
        if (tp->n >= TPLAN_MAX_STEPS) break;
        st = &tp->steps[tp->n];
        st->id = (int)json_get_num(s, "id", tp->n + 1);
        tc_strlcpy(st->phase, json_get_str(s, "phase", ""), sizeof st->phase);
        st->title = xstrdup(json_get_str(s, "title", "?"));
        st->detail = xstrdup(json_get_str(s, "detail", ""));
        st->done_when = xstrdup(json_get_str(s, "done_when", ""));
        st->note = xstrdup(json_get_str(s, "note", ""));
        status = tplan_status_parse(json_get_str(s, "status", "pending"));
        st->status = status < 0 ? STEP_PENDING : status;
        if (st->id > maxid) maxid = st->id;
        tp->n++;
    }
    for (s = json_get(j, "phases") ? json_get(j, "phases")->u.kids.head : NULL;
         s && tp->nphases < TPLAN_MAX_PHASES; s = s->next) {
        phase_t *ph = &tp->phases[tp->nphases++];
        memset(ph, 0, sizeof *ph);
        tc_strlcpy(ph->key, json_get_str(s, "key", ""), sizeof ph->key);
        tc_strlcpy(ph->title, json_get_str(s, "title", ""), sizeof ph->title);
    }
    if (tp->n == 0) {
        snprintf(err, errlen, "plan has no steps");
        tplan_free(tp);
        return NULL;
    }
    tp->next_id = maxid + 1;
    return tp;
}

int tplan_save(const tplan_t *tp)
{
    json_value *j = tplan_to_json(tp);
    buf_t b;
    char *s;
    int rc = 0;
    if (!tp->path_json[0]) {
        json_free(j);
        return -1;
    }
    tc_mkdirs_for(tp->path_json);
    s = json_to_string(j);
    if (tc_write_file(tp->path_json, s, strlen(s)) != 0) rc = -1;
    free(s);
    json_free(j);
    if (tp->path_md[0]) {
        buf_init(&b);
        tplan_render_md(tp, &b);
        if (tc_write_file(tp->path_md, buf_str(&b), b.len) != 0) rc = -1;
        buf_free(&b);
    }
    return rc;
}

tplan_t *tplan_load(const char *json_path, char *err, size_t errlen)
{
    size_t len;
    char *text = tc_read_file(json_path, &len), perr[128];
    json_value *j;
    tplan_t *tp;
    size_t pl;
    if (!text) {
        snprintf(err, errlen, "cannot read %s", json_path);
        return NULL;
    }
    j = json_parse(text, len, perr, sizeof perr);
    free(text);
    if (!j) {
        snprintf(err, errlen, "%s: %s", json_path, perr);
        return NULL;
    }
    tp = tplan_from_json(j, err, errlen);
    json_free(j);
    if (!tp) return NULL;
    tc_strlcpy(tp->path_json, json_path, sizeof tp->path_json);
    tc_strlcpy(tp->path_md, json_path, sizeof tp->path_md);
    pl = strlen(tp->path_md);
    if (pl > 5 && strcmp(tp->path_md + pl - 5, ".json") == 0) strcpy(tp->path_md + pl - 5, ".md");
    else tp->path_md[0] = 0;
    return tp;
}

int tplan_latest(const char *dir, char *out, size_t outlen)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    long best = -1;
    out[0] = 0;
    if (!d) return -1;
    while ((e = readdir(d)) != NULL) {
        char p[1100];
        struct stat st;
        size_t l = strlen(e->d_name);
        if (l < 6 || strcmp(e->d_name + l - 5, ".json") != 0) continue;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (stat(p, &st) == 0 && (long)st.st_mtime >= best) {
            best = (long)st.st_mtime;
            tc_strlcpy(out, p, outlen);
        }
    }
    closedir(d);
    return out[0] ? 0 : -1;
}

step_t *tplan_step(tplan_t *tp, int id)
{
    int i;
    for (i = 0; i < tp->n; i++)
        if (tp->steps[i].id == id) return &tp->steps[i];
    return NULL;
}

step_t *tplan_current(tplan_t *tp)
{
    int i;
    for (i = 0; i < tp->n; i++)
        if (tp->steps[i].status == STEP_ACTIVE) return &tp->steps[i];
    for (i = 0; i < tp->n; i++)
        if (tp->steps[i].status == STEP_PENDING) return &tp->steps[i];
    return NULL;
}

int tplan_done_count(const tplan_t *tp)
{
    int i, n = 0;
    for (i = 0; i < tp->n; i++)
        if (tp->steps[i].status == STEP_DONE || tp->steps[i].status == STEP_SKIPPED) n++;
    return n;
}

int tplan_is_open(const tplan_t *tp)
{
    int i;
    for (i = 0; i < tp->n; i++)
        if (tp->steps[i].status == STEP_PENDING || tp->steps[i].status == STEP_ACTIVE)
            return 1;
    return 0;
}

step_t *tplan_blocked(tplan_t *tp)
{
    int i;
    for (i = 0; i < tp->n; i++)
        if (tp->steps[i].status == STEP_BLOCKED) return &tp->steps[i];
    return NULL;
}

int tplan_update(tplan_t *tp, int id, const char *status, const char *note,
                 char *err, size_t errlen)
{
    step_t *s = tplan_step(tp, id), *cur;
    int st = tplan_status_parse(status), i;
    if (!s) {
        snprintf(err, errlen, "There is no step %d. Steps are 1..%d (see the plan).", id,
                 tp->n ? tp->steps[tp->n - 1].id : 0);
        return -1;
    }
    if (st < 0) {
        snprintf(err, errlen, "status must be one of: in_progress, done, skipped, blocked, "
                              "pending.");
        return -1;
    }
    if (!note) note = "";
    while (*note == ' ') note++;
    if (st == STEP_DONE && !*note) {
        snprintf(err, errlen,
                 "To mark step %d done, give evidence in 'note': how you verified "
                 "\"%s\" (e.g. the command you ran and its result).", id, s->done_when);
        return -1;
    }
    if ((st == STEP_SKIPPED || st == STEP_BLOCKED) && !*note) {
        snprintf(err, errlen, "Give the reason in 'note' when a step is %s.", status);
        return -1;
    }
    if (st == STEP_ACTIVE) {
        for (i = 0; i < tp->n; i++) {
            cur = &tp->steps[i];
            if (cur != s && cur->status == STEP_ACTIVE) {
                snprintf(err, errlen,
                         "Step %d (\"%s\") is still in progress. Finish it first: call "
                         "update_step with status done (with evidence), skipped or blocked.",
                         cur->id, cur->title);
                return -1;
            }
        }
    }
    s->status = st;
    free(s->note);
    s->note = xstrdup(note);
    return 0;
}

static int index_of(tplan_t *tp, int id)
{
    int i;
    for (i = 0; i < tp->n; i++)
        if (tp->steps[i].id == id) return i;
    return -1;
}

int tplan_add(tplan_t *tp, int after, const char *title, const char *detail,
              const char *done_when, char *err, size_t errlen)
{
    int pos, i;
    step_t *s;
    if (tp->n >= TPLAN_MAX_STEPS) {
        snprintf(err, errlen, "The plan already has %d steps (max).", TPLAN_MAX_STEPS);
        return -1;
    }
    if (!title || !*title || !done_when || !*done_when) {
        snprintf(err, errlen, "A new step needs 'title' and 'done_when'.");
        return -1;
    }
    if (after <= 0) pos = tp->n;
    else {
        pos = index_of(tp, after);
        if (pos < 0) {
            snprintf(err, errlen, "There is no step %d to insert after.", after);
            return -1;
        }
        pos++;
    }
    for (i = tp->n; i > pos; i--) tp->steps[i] = tp->steps[i - 1];
    s = &tp->steps[pos];
    memset(s, 0, sizeof *s);
    s->id = tp->next_id++;
    if (pos > 0) tc_strlcpy(s->phase, tp->steps[pos - 1].phase, sizeof s->phase);
    s->title = trimdup(title);
    s->detail = trimdup(detail ? detail : "");
    s->done_when = trimdup(done_when);
    s->note = xstrdup("");
    s->status = STEP_PENDING;
    tp->n++;
    return s->id;
}

int tplan_edit(tplan_t *tp, int id, const char *title, const char *detail,
               const char *done_when, char *err, size_t errlen)
{
    step_t *s = tplan_step(tp, id);
    if (!s) {
        snprintf(err, errlen, "There is no step %d.", id);
        return -1;
    }
    if (s->status == STEP_DONE) {
        snprintf(err, errlen, "Step %d is already done; add a new step instead.", id);
        return -1;
    }
    if (title && *title) { free(s->title); s->title = trimdup(title); }
    if (detail) { free(s->detail); s->detail = trimdup(detail); }
    if (done_when && *done_when) { free(s->done_when); s->done_when = trimdup(done_when); }
    return 0;
}

/* ---------------- rendering ---------------- */

static const char *phase_title(const tplan_t *tp, const char *key)
{
    int i = phase_index(tp, key);
    return i >= 0 && tp->phases[i].title[0] ? tp->phases[i].title : key;
}

/* Is step i the first one of a new phase? */
static int new_phase(const tplan_t *tp, int i)
{
    if (!tp->steps[i].phase[0]) return 0;
    return i == 0 || strcmp(tp->steps[i].phase, tp->steps[i - 1].phase) != 0;
}

static const char *mark_md(int st)
{
    switch (st) {
    case STEP_DONE: return "[x]";
    case STEP_ACTIVE: return "[>]";
    case STEP_SKIPPED: return "[-]";
    case STEP_BLOCKED: return "[!]";
    default: return "[ ]";
    }
}

void tplan_render_md(const tplan_t *tp, buf_t *out)
{
    int i;
    buf_printf(out, "# %s\n\n", tp->title ? tp->title : "Plan");
    if (tp->task && *tp->task) buf_printf(out, "Task: %s\n\n", tp->task);
    buf_printf(out, "Progress: %d/%d\n\n", tplan_done_count(tp), tp->n);
    for (i = 0; i < tp->n; i++) {
        const step_t *s = &tp->steps[i];
        if (new_phase(tp, i)) buf_printf(out, "%s## %s\n\n", i ? "\n" : "", phase_title(tp, s->phase));
        buf_printf(out, "- %s **%d. %s**\n", mark_md(s->status), s->id, s->title);
        if (*s->detail) buf_printf(out, "  - %s\n", s->detail);
        buf_printf(out, "  - Done when: %s\n", s->done_when);
        if (*s->note) buf_printf(out, "  - Note: %s\n", s->note);
    }
}

static int utf8_term(void)
{
    const char *v = getenv("LC_ALL");
    if (!v || !*v) v = getenv("LC_CTYPE");
    if (!v || !*v) v = getenv("LANG");
    return v && (strstr(v, "UTF-8") || strstr(v, "utf8") || strstr(v, "UTF8") ||
                 strstr(v, "utf-8"));
}

void tplan_render_term(const tplan_t *tp, buf_t *out, int detailed)
{
    int i, u = utf8_term();
    buf_printf(out, "%s%s%s  [%d/%d]\n", c_bold(), tp->title ? tp->title : "Plan", c_reset(),
               tplan_done_count(tp), tp->n);
    for (i = 0; i < tp->n; i++) {
        const step_t *s = &tp->steps[i];
        const char *m, *col;
        switch (s->status) {
        case STEP_DONE: m = u ? "\xe2\x9c\x93" : "x"; col = c_green(); break;
        case STEP_ACTIVE: m = u ? "\xe2\x96\xb6" : ">"; col = c_cyan(); break;
        case STEP_SKIPPED: m = "-"; col = c_dim(); break;
        case STEP_BLOCKED: m = "!"; col = c_red(); break;
        default: m = u ? "\xe2\x97\x8b" : "o"; col = c_dim(); break;
        }
        if (new_phase(tp, i))
            buf_printf(out, "  %s%s%s\n", c_bold(), phase_title(tp, s->phase), c_reset());
        buf_printf(out, "  %s%s%s %2d %s%s\n", s->phase[0] ? "  " : "", col, m, s->id, s->title,
                   c_reset());
        if (detailed) {
            const char *ind = s->phase[0] ? "          " : "        ";
            if (*s->detail) buf_printf(out, "%s%s%s%s\n", ind, c_dim(), s->detail, c_reset());
            buf_printf(out, "%s%sdone when: %s%s\n", ind, c_dim(), s->done_when, c_reset());
            if (*s->note) buf_printf(out, "%s%snote: %s%s\n", ind, c_dim(), s->note, c_reset());
        }
    }
}

void tplan_render_prompt(tplan_t *tp, buf_t *out)
{
    int i;
    step_t *cur = tplan_current(tp);
    buf_printf(out, "\n<plan title=\"%s\" progress=\"%d/%d\">\n", tp->title,
               tplan_done_count(tp), tp->n);
    for (i = 0; i < tp->n; i++) {
        const step_t *s = &tp->steps[i];
        if (s->phase[0]) buf_printf(out, "%s %d. [%s] %s\n", mark_md(s->status), s->id, s->phase, s->title);
        else buf_printf(out, "%s %d. %s\n", mark_md(s->status), s->id, s->title);
    }
    if (cur) {
        buf_printf(out, "\nCURRENT STEP %d: %s\n", cur->id, cur->title);
        if (cur->phase[0]) {
            int pi = phase_index(tp, cur->phase);
            buf_printf(out, "Phase: %s", phase_title(tp, cur->phase));
            if (pi >= 0 && tp->phases[pi].desc[0]) buf_printf(out, " - %s", tp->phases[pi].desc);
            buf_puts(out, "\n");
        }
        if (*cur->detail) buf_printf(out, "Details: %s\n", cur->detail);
        buf_printf(out, "Done when: %s\n", cur->done_when);
        buf_printf(out, "Status: %s\n", tplan_status_name(cur->status));
    }
    buf_puts(out,
        "</plan>\n"
        "You are executing this plan step by step. Rules:\n"
        "- Work only on the CURRENT STEP. If it is pending, first call update_step with "
        "status in_progress.\n"
        "- When its done_when check holds, call update_step with status done and put the "
        "evidence (what you ran and saw) in note. Then continue with the next step.\n"
        "- If a step turns out unnecessary call update_step skipped with a reason; if you "
        "cannot continue without the user, use blocked with the reason.\n"
        "- If the plan needs changes use add_step or edit_step.\n"
        "- Do not stop until every step is done or skipped.\n");
}
