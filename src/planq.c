/* planq.c - planning as a questionnaire.

   A small model left alone in "plan mode" reads half the project, starts solving the task
   and then cannot put a seven-phase plan into one tool call. Here tinycode keeps control:
   it asks one narrow question at a time, each in a fresh small context and answered by
   filling in a form (the single tool "answer"), checks every answer before it goes on and
   assembles the plan from the template itself. */
#include "planq.h"
#include "compat.h"
#include "repomap.h"
#include "ui.h"
#include "tools/tools.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define PQ_TRIES 5

typedef struct {
    agent_t *a;
    const char *feedback;        /* what the user wants changed in the previous plan */
    char type_desc[400];
    phase_t phases[TPLAN_MAX_PHASES];
    int np;
    phase_t stages[TPLAN_MAX_STAGES];
    int ns;
    int sdlc, verify, bug;
    int asked_user;              /* the user was asked already in this round */
    int has_env;                 /* the plan starts with an environment check: the
                                    commands are agreed there, not while planning */
    int need_title;              /* the steps form also names the plan */
    buf_t qa;                    /* questions answered by the user */
    buf_t decided;               /* what the earlier answers settled */
    char *project;               /* map of the project */
    const char *what;            /* "planning" or "document": shown with every question */
    const char *system;          /* system prompt of the questions */
    const char *head;            /* start of every question instead of the request */
    const char *groups;          /* tool groups the lookups may use */
    int web;                     /* ...network tools too */
    int room_pct;                /* lookups also end when the context is this full (0 = no such limit) */
    int rc;                      /* why pq_ask gave up */
} pq_t;

typedef int (*pq_check)(pq_t *q, json_value *ans, buf_t *err);

static const char *SYSTEM =
    "You are the planning part of tinycode, a coding agent. Right now nothing is being "
    "built, fixed or investigated: the work is only being organised. tinycode asks you one "
    "question at a time and puts the plan together itself. Answer each question by calling "
    "the tool `answer` with exactly the fields it has - short, concrete values. Never "
    "answer in plain text. Do not solve the task: do not look for the cause of a bug and "
    "do not design the solution; later phases of the plan do that, with tools that can "
    "run things. When something cannot be known yet, say so in the field instead of "
    "guessing.";

/* ---------------- small helpers ---------------- */

static int gen_phase(const phase_t *ph)
{
    return ph->iterative || ph->verify || ph->selftest;
}

static const char *sget(const json_value *o, const char *key)
{
    const char *s = o && o->type == JSON_OBJECT ? json_get_str(o, key, "") : "";
    while (*s == ' ' || *s == '\n' || *s == '\t') s++;
    return s;
}

static void cb_thinking(void *ud, const char *s, size_t n)
{
    (void)ud;
    ui_thinking(s, n);
}

static void cb_notice(void *ud, const char *msg)
{
    (void)ud;
    ui_info("%s", msg);
}

static json_value *text_block(const char *text)
{
    json_value *t = json_object();
    json_set(t, "type", json_string("text"));
    json_set(t, "text", json_string(text));
    return t;
}

static void push_msg(json_value *msgs, const char *role, json_value *content)
{
    json_value *m = json_object();
    json_set(m, "role", json_string(role));
    json_set(m, "content", content);
    json_push(msgs, m);
}

static json_value *result_block(const char *id, const char *text, int is_error)
{
    json_value *r = json_object();
    json_set(r, "type", json_string("tool_result"));
    json_set(r, "tool_use_id", json_string(id));
    json_set(r, "content", json_string(text));
    if (is_error) json_set(r, "is_error", json_bool(1));
    return r;
}

/* Small models send lists as text ("steps": "[{...}]"): read such text as what it spells,
   wherever the form expects a list or an object. */
static void coerce(json_value *ans, const json_value *schema)
{
    const json_value *props = json_get(schema, "properties"), *p;
    for (p = props && props->type == JSON_OBJECT ? props->u.kids.head : NULL; p; p = p->next) {
        const char *want = json_get_str(p, "type", "");
        const json_value *v = json_get(ans, p->key);
        int arr = !strcmp(want, "array"), obj = !strcmp(want, "object");
        if (!v || v->type != JSON_STRING || (!arr && !obj)) continue;
        {
            char e[64];
            json_value *parsed = json_parse(v->u.str.s, v->u.str.len, e, sizeof e);
            if (parsed && (parsed->type == JSON_ARRAY || parsed->type == JSON_OBJECT))
                json_set(ans, p->key, parsed);
            else
                json_free(parsed);
        }
    }
}

/* ---------------- one question ---------------- */

/* Ask one question. The answer comes through the tool `answer` (schema = its form) and
   is accepted when check passes; a wrong answer goes back with the reason. lookups > 0
   also offers the read-only file tools, that many calls. Returns the answer (caller
   frees) or NULL with q->rc set. */
static json_value *pq_ask(pq_t *q, const char *label, const char *material,
                          const char *question, const char *schema_text, int lookups,
                          pq_check check)
{
    agent_t *a = q->a;
    profile_t *p = config_active(a->cfg);
    llm_cb cbs = {NULL, cb_thinking, NULL, cb_notice};
    json_value *msgs = json_array(), *tools, *schema, *answer = NULL;
    char perr[128];
    int tries = 0, used = 0, think = agent_think_first(a), loops = 0;
    buf_t u;

    schema = json_parse(schema_text, strlen(schema_text), perr, sizeof perr);
    if (!schema) { /* a bug in the form itself */
        ui_error("planning form '%s' is not valid JSON: %s", label, perr);
        json_free(msgs);
        q->rc = -1;
        return NULL;
    }
    tools = lookups > 0 ? tools_json_for(TOOLS_READONLY | (q->web ? 0 : TOOLS_NOWEB), q->groups)
                        : json_array();
    {
        json_value *t = json_object();
        json_set(t, "name", json_string("answer"));
        json_set(t, "description", json_string("Give your answer to the question. The only "
                                               "way to answer."));
        json_set(t, "input_schema", json_clone(schema));
        json_push(tools, t);
    }
    buf_init(&u);
    if (q->head) buf_puts(&u, q->head);
    else buf_printf(&u, "<request>\n%s\n</request>\n", a->plan_task ? a->plan_task : "");
    if (q->feedback && *q->feedback)
        buf_printf(&u, "<feedback>\nA plan was made for this request and the user wants it "
                       "changed:\n%s\n</feedback>\n", q->feedback);
    if (!q->head && a->plan_type[0])
        buf_printf(&u, "<kind_of_work>\n%s: %s\n</kind_of_work>\n", a->plan_type, q->type_desc);
    if (material && *material) buf_puts(&u, material);
    if (q->qa.len)
        buf_printf(&u, "<answers_from_the_user>\n%s</answers_from_the_user>\n", buf_str(&q->qa));
    if (q->decided.len)
        buf_printf(&u, "<decided_so_far>\n%s</decided_so_far>\n", buf_str(&q->decided));
    buf_printf(&u, "<question>\n%s\n</question>\nAnswer by calling the tool `answer`.", question);
    {
        json_value *c = json_array();
        json_push(c, text_block(buf_str(&u)));
        push_msg(msgs, "user", c);
    }
    buf_free(&u);

    ui_info("[%s: %s]", q->what, label);
    q->rc = -1;
    while (!answer && tries < PQ_TRIES) {
        llm_request req;
        llm_result res;
        json_value *results = json_array(), *b;
        int rc, calls = 0;
        memset(&req, 0, sizeof req);
        req.system = q->system;
        req.tools = tools;
        req.messages = msgs;
        req.think = think;
        rc = llm_send(p, &req, &cbs, a, &res, a->cfg->timeout_ms);
        ui_end_response();
        a->turns++;
        if (rc == LLM_ELOOP && ++loops <= 2) {
            /* thought itself into a loop: the same question again, without deliberating */
            ui_info("[the model got stuck repeating itself - asking again without thinking]");
            think = LLM_THINK_OFF;
            llm_result_free(&res);
            json_free(results);
            continue;
        }
        if (rc != 0) {
            if (rc == LLM_EINTR) ui_info("[interrupted]");
            else ui_error("%s", rc == LLM_ELOOP ? "the model keeps repeating itself" : res.error);
            q->rc = rc == LLM_EINTR ? LLM_EINTR : -1;
            llm_result_free(&res);
            json_free(results);
            break;
        }
        agent_add_usage(a, &res.usage);
        agent_record_speed(a, &res);
        for (b = res.content ? res.content->u.kids.head : NULL; b; b = b->next) {
            const char *id = json_get_str(b, "id", ""), *name = json_get_str(b, "name", "");
            json_value *in = json_get(b, "input");
            if (strcmp(json_get_str(b, "type", ""), "tool_use") != 0) continue;
            calls++;
            if (json_get(b, "__truncated")) {
                json_remove(b, "__truncated");
                json_push(results, result_block(id, "Your answer was cut off before it was "
                                                    "complete. Answer again, shorter.", 1));
                tries++;
                continue;
            }
            if (!strcmp(name, "answer")) {
                buf_t err;
                json_value *cand;
                if (answer) {
                    json_push(results, result_block(id, "Already answered.", 0));
                    continue;
                }
                cand = in && in->type == JSON_OBJECT ? json_clone(in) : json_object();
                coerce(cand, schema);
                buf_init(&err);
                if (!check || check(q, cand, &err) == 0) {
                    answer = cand;
                    json_push(results, result_block(id, "ok", 0));
                } else {
                    char line[200];
                    snprintf(line, sizeof line, "%.180s", buf_str(&err));
                    ui_info("  answer not accepted: %s", line);
                    buf_puts(&err, "\nCall `answer` again with the complete, corrected answer.");
                    json_push(results, result_block(id, buf_str(&err), 1));
                    json_free(cand);
                    tries++;
                }
                buf_free(&err);
            } else {
                const tool_def *t = tool_find(name);
                buf_t out, sum;
                int trc = 1;
                buf_init(&out);
                buf_init(&sum);
                tool_summary(name, in, &sum);
                ui_tool_call(buf_str(&sum));
                buf_free(&sum);
                if (lookups <= 0 || !t || !t->readonly || (t->network && !q->web) ||
                    !tool_in_groups(name, q->groups)) {
                    buf_puts(&out, "That tool is not available for this question. Answer "
                                   "with the tool `answer`.");
                    tries++;
                } else if (q->room_pct > 0 && p->context_limit > 0 &&
                           a->last_context * 100 >= (long long)q->room_pct * p->context_limit) {
                    buf_printf(&out, "No more lookups: the context is %d%% full. Answer now "
                                     "with what you know, by calling `answer`.",
                               (int)(a->last_context * 100 / p->context_limit));
                    tries++;
                } else if (++used > lookups) {
                    buf_printf(&out, "No more lookups (%d used). Answer now with what you "
                                     "know, by calling `answer`.", lookups);
                    tries++;
                } else {
                    tool_set_context(p->context_limit);
                    trc = t->run(in, &out);
                    tool_truncate(&out, tool_result_limit());
                }
                ui_tool_result(buf_str(&out), trc != 0);
                json_push(results, result_block(id, buf_str(&out), trc != 0));
                buf_free(&out);
            }
        }
        if (json_count(res.content) == 0) json_push(res.content, text_block("(no response)"));
        push_msg(msgs, "assistant", res.content);
        res.content = NULL;
        llm_result_free(&res);
        if (!calls) {
            json_push(results, text_block("That was not an answer: call the tool `answer` and "
                                          "put your answer into its fields. No plain text."));
            tries++;
        }
        push_msg(msgs, "user", results);
    }
    if (!answer && q->rc != LLM_EINTR)
        ui_error("%s stopped: the model did not answer the question '%s' in a usable "
                 "form (%d attempts)", q->what, label, tries);
    json_free(msgs);
    json_free(tools);
    json_free(schema);
    return answer;
}

/* ---------------- questions for the user ---------------- */

static const char *QUESTIONS_PROP =
    ",\"questions\":{\"type\":\"array\",\"maxItems\":3,\"items\":{\"type\":\"string\"},"
    "\"description\":\"Only what you cannot decide yourself and what changes the plan: "
    "at most 3 questions for the user. Usually empty.\"}";

static int can_ask_user(pq_t *q)
{
    return q->a->perm.interactive && q->a->perm.readline && !q->asked_user;
}

/* Put the model's questions to the user; 1 when any was asked (the form is then asked
   again, with the answers in view). */
static int ask_user(pq_t *q, const json_value *ans)
{
    const json_value *qs = json_get(ans, "questions"), *x;
    int n = 0;
    if (!can_ask_user(q) || !qs || qs->type != JSON_ARRAY) return 0;
    for (x = qs->u.kids.head; x && n < 3; x = x->next) {
        const char *text = json_str(x, "");
        char *a1;
        while (*text == ' ') text++;
        if (!*text) continue;
        if (!n) {
            ui_newline();
            ui_info("[the model has questions before planning]");
        }
        printf("  %sQ%d: %s%s\n", c_bold(), ++n, text, c_reset());
        fflush(stdout);
        a1 = q->a->perm.readline("  > ");
        buf_printf(&q->qa, "Q: %s\nA: %s\n", text,
                   a1 && *a1 ? a1 : "(no answer - choose a sensible default)");
        free(a1);
    }
    if (n) q->asked_user = 1;
    return n > 0;
}

/* ---------------- the forms ---------------- */

static int check_type(pq_t *q, json_value *ans, buf_t *err)
{
    const char *t = sget(ans, "type");
    (void)q;
    if (tplan_type_name(t)) return 0;
    buf_printf(err, "Unknown kind of work \"%s\". Choose one of:\n", t);
    tplan_types_catalogue(err);
    return -1;
}

/* Which kind of work is it? Sets a->plan_type. */
static int form_type(pq_t *q)
{
    buf_t cat, schema, quest;
    json_value *ans;
    const char *l;
    int n = 0;
    buf_init(&cat);
    buf_init(&schema);
    buf_init(&quest);
    tplan_types_catalogue(&cat);
    buf_puts(&schema, "{\"type\":\"object\",\"properties\":{\"type\":{\"type\":\"string\","
                      "\"enum\":[");
    for (l = buf_str(&cat); l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
        const char *c = strchr(l, ':'), *nl = strchr(l, '\n');
        if (l[0] != '-' || l[1] != ' ' || !c || (nl && c > nl)) continue;
        buf_printf(&schema, "%s\"%.*s\"", n++ ? "," : "", (int)(c - l - 2), l + 2);
    }
    buf_puts(&schema, "]}},\"required\":[\"type\"]}");
    buf_printf(&quest, "What kind of work does the request ask for? The request itself "
                       "tells - do not look anything up. Kinds:\n%s", buf_str(&cat));
    ans = pq_ask(q, "kind of work", NULL, buf_str(&quest), buf_str(&schema), 0, check_type);
    buf_free(&cat);
    buf_free(&schema);
    buf_free(&quest);
    if (!ans) return -1;
    tc_strlcpy(q->a->plan_type, tplan_type_name(sget(ans, "type")), sizeof q->a->plan_type);
    json_free(ans);
    ui_info("  plan type: %s", q->a->plan_type);
    return 0;
}

static int check_bug(pq_t *q, json_value *ans, buf_t *err)
{
    (void)q;
    if (!*sget(ans, "title")) buf_puts(err, "- 'title' is empty.\n");
    if (!*sget(ans, "symptom")) buf_puts(err, "- 'symptom' is empty: what goes wrong?\n");
    if (!*sget(ans, "expected")) buf_puts(err, "- 'expected' is empty: what should happen?\n");
    return err->len ? -1 : 0;
}

static int check_reqs(pq_t *q, json_value *ans, buf_t *err)
{
    const json_value *r = json_get(ans, "requirements"), *x;
    int i = 0;
    (void)q;
    if (!*sget(ans, "title")) buf_puts(err, "- 'title' is empty.\n");
    if (!r || r->type != JSON_ARRAY || json_count(r) == 0) {
        buf_puts(err, "- 'requirements' must be a list with at least one "
                      "{\"text\": ..., \"acceptance\": ...}.\n");
        return -1;
    }
    if (json_count(r) > TPLAN_MAX_REQS)
        buf_printf(err, "- Too many requirements (max %d): merge the small ones.\n",
                   TPLAN_MAX_REQS);
    for (x = r->u.kids.head; x; x = x->next) {
        i++;
        if (!*sget(x, "text")) buf_printf(err, "- Requirement %d has no 'text'.\n", i);
        if (!*sget(x, "acceptance"))
            buf_printf(err, "- Requirement %d has no 'acceptance': how is it checked, without "
                            "a person (e.g. \"./calc 2 + 3 prints 5\")?\n", i);
    }
    return err->len ? -1 : 0;
}

/* The highest n of a line "Rn PASS" the project already prints. A project that was made
   with plans has a self-test with the requirements of those plans; a new plan that numbered
   its own from R1 again would have two meanings for every id, and the old lines would pass
   for requirements nobody has written yet. So the new ones go on after the old. */
static void scan_ids(const char *dir, int depth, int *files, int *max)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    if (!d) return;
    while ((e = readdir(d)) != NULL && *files < 4000) {
        char p[1200];
        struct stat st;
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "node_modules") ||
            !strcmp(e->d_name, "build") || !strcmp(e->d_name, "plans") ||
            !strcmp(e->d_name, "vendor") || !strcmp(e->d_name, "DerivedData"))
            continue;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (lstat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth < 6) scan_ids(p, depth + 1, files, max);
        } else if (S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size < 2000000) {
            size_t len = 0, nl = strlen(e->d_name);
            char *t, *s;
            if (nl > 3 && !strcmp(e->d_name + nl - 3, ".md")) continue; /* texts about it */
            t = tc_read_file(p, &len);
            (*files)++;
            if (!t) continue;
            if (memchr(t, 0, len < 4096 ? len : 4096)) { /* not text */
                free(t);
                continue;
            }
            for (s = t; (s = strstr(s, " PASS")) != NULL; s++) {
                const char *b = s;
                int n = 0, mul = 1;
                while (b > t && b[-1] >= '0' && b[-1] <= '9' && mul <= 100) {
                    n += (b[-1] - '0') * mul;
                    mul *= 10;
                    b--;
                }
                if (b < s && b > t && b[-1] == 'R' &&
                    (b - 1 == t || !isalnum((unsigned char)b[-2])) && n > *max && n < 500)
                    *max = n;
            }
            free(t);
        }
    }
    closedir(d);
}

static int used_ids(void)
{
    int files = 0, max = 0;
    scan_ids(".", 0, &files, &max);
    return max;
}

/* What is wanted: the bug (symptom, expected behaviour, how it is triggered) or the
   requirements. Fills in[title, requirements, brief]. */
static int form_brief(pq_t *q, json_value *in)
{
    const char *idp = !strcmp(q->a->plan_type, "research") ? "Q" : "R";
    for (;;) {
        buf_t schema;
        json_value *ans;
        const char *quest;
        buf_init(&schema);
        if (q->bug) {
            buf_puts(&schema,
                "{\"type\":\"object\",\"properties\":{"
                "\"title\":{\"type\":\"string\",\"description\":\"Short name of the plan, a "
                "few words\"},"
                "\"symptom\":{\"type\":\"string\",\"description\":\"What goes wrong, as the "
                "user sees it. One or two sentences, no guess about the cause\"},"
                "\"expected\":{\"type\":\"string\",\"description\":\"What should happen "
                "instead\"},"
                "\"trigger\":{\"type\":\"string\",\"description\":\"What the user does to see "
                "it, step by step, as far as the request says\"}");
            if (can_ask_user(q)) buf_puts(&schema, QUESTIONS_PROP);
            buf_puts(&schema, "},\"required\":[\"title\",\"symptom\",\"expected\",\"trigger\"]}");
            quest = "Describe the bug as the request states it: the symptom, the expected "
                    "behaviour and what the user does to see it. Only restate the request - "
                    "do NOT guess why it happens and do not look anything up.";
        } else {
            buf_puts(&schema,
                "{\"type\":\"object\",\"properties\":{"
                "\"title\":{\"type\":\"string\",\"description\":\"Short name of the thing to "
                "be made, a few words (not the word Requirements)\"},"
                "\"requirements\":{\"type\":\"array\",\"description\":\"What the result must "
                "do or answer, one observable thing each\",\"items\":{\"type\":\"object\","
                "\"properties\":{\"text\":{\"type\":\"string\",\"description\":\"The "
                "requirement, one sentence\"},\"acceptance\":{\"type\":\"string\","
                "\"description\":\"How it is checked without a person: a command and what it "
                "prints, an action and what must be seen\"}},\"required\":[\"text\","
                "\"acceptance\"]}}");
            if (can_ask_user(q)) buf_puts(&schema, QUESTIONS_PROP);
            buf_puts(&schema, "},\"required\":[\"title\",\"requirements\"]}");
            quest = "Write down the requirements: what must be true when the work is done. "
                    "Take them from the request - do not invent extras and do not design "
                    "the solution. A small request has 1-3 requirements, a larger one "
                    "rarely more than 8. Each gets an acceptance criterion that can be "
                    "checked without a person.";
        }
        ans = pq_ask(q, q->bug ? "the bug" : "requirements", NULL, quest, buf_str(&schema), 0,
                     q->bug ? check_bug : check_reqs);
        buf_free(&schema);
        if (!ans) return -1;
        if (ask_user(q, ans)) { /* again, now with the user's answers */
            json_free(ans);
            continue;
        }
        json_set(in, "title", json_string(sget(ans, "title")));
        buf_printf(&q->decided, "Title: %s\n", sget(ans, "title"));
        ui_info("  %s", sget(ans, "title"));
        if (q->bug) {
            buf_t b;
            buf_init(&b);
            buf_printf(&b, "Symptom: %s\nExpected: %s", sget(ans, "symptom"),
                       sget(ans, "expected"));
            if (*sget(ans, "trigger")) buf_printf(&b, "\nTrigger: %s", sget(ans, "trigger"));
            json_set(in, "brief", json_string(buf_str(&b)));
            buf_printf(&q->decided, "%s\n", buf_str(&b));
            ui_info("  symptom: %s", sget(ans, "symptom"));
            ui_info("  expected: %s", sget(ans, "expected"));
            buf_free(&b);
        } else {
            json_value *reqs = json_array();
            const json_value *x;
            int i = !strcmp(idp, "R") ? used_ids() : 0;
            if (i) ui_info("  [the project's self-test uses R1-R%d already: the new "
                           "requirements go on from R%d]", i, i + 1);
            buf_puts(&q->decided, "Requirements:\n");
            for (x = json_get(ans, "requirements")->u.kids.head; x; x = x->next) {
                json_value *r = json_object();
                char id[16];
                snprintf(id, sizeof id, "%s%d", idp, ++i);
                json_set(r, "id", json_string(id));
                json_set(r, "text", json_string(sget(x, "text")));
                json_set(r, "acceptance", json_string(sget(x, "acceptance")));
                json_push(reqs, r);
                buf_printf(&q->decided, "- %s: %s (accepted when: %s)\n", id, sget(x, "text"),
                           sget(x, "acceptance"));
                ui_info("  %s %s", id, sget(x, "text"));
            }
            json_set(in, "requirements", reqs);
        }
        json_free(ans);
        return 0;
    }
}

static int check_commands(pq_t *q, json_value *ans, buf_t *err)
{
    int k;
    for (k = 0; k < q->ns; k++) {
        const char *c = sget(ans, q->stages[k].key);
        if (!q->stages[k].run || q->stages[k].readcode || !*c) continue;
        if (!tplan_check_parses(c))
            buf_printf(err, "- '%s' is not a shell command: \"%s\". Give the exact command "
                            "line, or leave it empty.\n", q->stages[k].key, c);
    }
    return err->len ? -1 : 0;
}

static void add_file_head(buf_t *out, const char *path, size_t max)
{
    size_t len = 0;
    char *t = tc_read_file(path, &len);
    if (!t) return;
    buf_printf(out, "--- %s%s ---\n", path, len > max ? " (start)" : "");
    buf_append(out, t, len > max ? max : len);
    if (out->len && out->p[out->len - 1] != '\n') buf_putc(out, '\n');
    free(t);
}

/* The commands tinycode runs itself to check the iteration stages (build, test). */
static int form_commands(pq_t *q, json_value *in)
{
    static const char *const FILES[] = {"TINYCODE.md", "README.md", "Makefile", "package.json",
                                        "Package.swift", "Cargo.toml", "go.mod",
                                        "pyproject.toml", "CMakeLists.txt", NULL};
    buf_t schema, mat, ls;
    json_value *ans, *cmds, *arg;
    int k, n = 0, budget = q->a->cfg->plan_budget;
    buf_init(&schema);
    buf_puts(&schema, "{\"type\":\"object\",\"properties\":{");
    for (k = 0; k < q->ns; k++) {
        if (!q->stages[k].run || q->stages[k].readcode) continue;
        buf_printf(&schema, "%s\"%s\":{\"type\":\"string\",\"description\":\"The one shell "
                            "command for the stage '%s', run in the project folder; exit code "
                            "0 means it passed. Empty when there is none\"}",
                   n++ ? "," : "", q->stages[k].key, q->stages[k].title);
    }
    buf_puts(&schema, "}}");
    if (!n) {
        buf_free(&schema);
        return 0;
    }
    buf_init(&mat);
    buf_init(&ls);
    arg = json_object();
    json_set(arg, "path", json_string("."));
    tool_list_dir(arg, &ls);
    json_free(arg);
    tool_truncate(&ls, 1500);
    buf_printf(&mat, "<project_folder>\n%s\n", buf_str(&ls));
    for (k = 0; FILES[k]; k++) add_file_head(&mat, FILES[k], 1500);
    buf_puts(&mat, "</project_folder>\n");
    buf_free(&ls);
    ans = pq_ask(q, "build and test commands", buf_str(&mat),
                 "With which commands is this project built and tested? tinycode runs them "
                 "itself after every iteration. Take them from the files shown above; for a "
                 "project that does not exist yet give the commands it will have (e.g. "
                 "`make` and `make test`). You may look into a file or two if the answer "
                 "is not above - nothing more.",
                 buf_str(&schema), budget > 0 ? budget : 0, check_commands);
    buf_free(&schema);
    buf_free(&mat);
    if (!ans) return -1;
    cmds = json_object();
    for (k = 0; k < q->ns; k++) {
        const char *c = sget(ans, q->stages[k].key);
        if (!q->stages[k].run || q->stages[k].readcode || !*c) continue;
        json_set(cmds, q->stages[k].key, json_string(c));
        buf_printf(&q->decided, "Command for %s: %s\n", q->stages[k].key, c);
        ui_info("  %s: %s", q->stages[k].key, c);
    }
    json_set(in, "commands", cmds);
    json_free(ans);
    return 0;
}

/* "r1", 1, " R1 " -> the id as the plan has it; NULL if there is none like it. */
static const char *req_id(const json_value *reqs, const json_value *v, char *tmp, size_t n)
{
    const json_value *r;
    if (v->type == JSON_NUMBER) snprintf(tmp, n, "%d", (int)v->u.n);
    else snprintf(tmp, n, "%s", json_str(v, ""));
    for (r = reqs ? reqs->u.kids.head : NULL; r; r = r->next) {
        const char *id = json_get_str(r, "id", ""), *t = tmp;
        while (*t == ' ') t++;
        if (!strcasecmp(id, t)) return id;
        if (*t >= '0' && *t <= '9' && id[0] && !strcmp(id + 1, t)) return id; /* "1" */
    }
    return NULL;
}

static const json_value *g_reqs; /* requirements of the plan being made (for the check) */

static int check_iterations(pq_t *q, json_value *ans, buf_t *err)
{
    const json_value *its = json_get(ans, "iterations"), *it, *r;
    int i = 0;
    (void)q;
    if (!its || its->type != JSON_ARRAY || json_count(its) == 0) {
        buf_puts(err, "- 'iterations' must be a list with at least one {\"title\", "
                      "\"covers\": [requirement ids]}.\n");
        return -1;
    }
    if (json_count(its) > TPLAN_MAX_ITERS)
        buf_printf(err, "- Too many iterations (max %d).\n", TPLAN_MAX_ITERS);
    for (it = its->u.kids.head; it; it = it->next) {
        json_value *cov = json_get(it, "covers"), *fixed, *c;
        i++;
        if (it->type != JSON_OBJECT) {
            buf_printf(err, "- Iteration %d must be an object.\n", i);
            continue;
        }
        if (!*sget(it, "title")) buf_printf(err, "- Iteration %d has no 'title'.\n", i);
        if (cov && cov->type == JSON_STRING) { /* "R1, R2" */
            json_value *arr = json_array();
            const char *s = cov->u.str.s;
            while (*s) {
                size_t n = strcspn(s, ",; ");
                if (n) json_push(arr, json_stringn(s, n));
                s += n + strspn(s + n, ",; ");
            }
            json_set((json_value *)it, "covers", arr);
            cov = json_get(it, "covers");
        }
        if (!cov || cov->type != JSON_ARRAY || json_count(cov) == 0) {
            buf_printf(err, "- Iteration %d has no 'covers': the ids of the requirements it "
                            "implements, e.g. [\"R1\"].\n", i);
            continue;
        }
        fixed = json_array();
        for (c = cov->u.kids.head; c; c = c->next) {
            char tmp[32];
            const char *id = req_id(g_reqs, c, tmp, sizeof tmp);
            if (id) json_push(fixed, json_string(id));
            else buf_printf(err, "- Iteration %d covers \"%s\", which is not a requirement "
                                 "id.\n", i, tmp);
        }
        json_set((json_value *)it, "covers", fixed);
    }
    for (r = g_reqs ? g_reqs->u.kids.head : NULL; r && !err->len; r = r->next) {
        const char *id = json_get_str(r, "id", "");
        int found = 0;
        for (it = its->u.kids.head; it; it = it->next) {
            const json_value *c = json_get(it, "covers");
            for (c = c ? c->u.kids.head : NULL; c; c = c->next)
                if (!strcmp(json_str(c, ""), id)) found = 1;
        }
        if (!found)
            buf_printf(err, "- Requirement %s is in no iteration: add it to the 'covers' of "
                            "one.\n", id);
    }
    return err->len ? -1 : 0;
}

/* In how many iterations is the work done, and which requirements does each cover? */
static int form_iterations(pq_t *q, json_value *in)
{
    buf_t quest, mat;
    json_value *ans;
    const json_value *it;
    int k, i = 0;
    buf_init(&quest);
    buf_init(&mat);
    buf_puts(&quest, "Split the work into iterations. Every iteration ends in a state that "
                     "builds and can be tried, and covers some of the requirements; together "
                     "they cover all of them. A small job is ONE iteration; use more only "
                     "when a part is useful and testable on its own (usually 1-4). tinycode "
                     "turns each iteration into these steps itself:");
    for (k = 0; k < q->ns; k++) buf_printf(&quest, " %s%s", k ? "-> " : "", q->stages[k].title);
    buf_puts(&quest, ". Do not write those steps, and do not design the code.");
    if (q->project && *q->project)
        buf_printf(&mat, "<project>\n%s</project>\n", q->project);
    g_reqs = json_get(in, "requirements");
    ans = pq_ask(q, "iterations", buf_str(&mat), buf_str(&quest),
        "{\"type\":\"object\",\"properties\":{\"iterations\":{\"type\":\"array\",\"items\":{"
        "\"type\":\"object\",\"properties\":{"
        "\"title\":{\"type\":\"string\",\"description\":\"What the iteration delivers, a few "
        "words\"},"
        "\"covers\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"Ids "
        "of the requirements it implements, e.g. [\\\"R1\\\",\\\"R2\\\"]\"},"
        "\"detail\":{\"type\":\"string\",\"description\":\"What is written in it, one or two "
        "sentences\"},"
        "\"test\":{\"type\":\"string\",\"description\":\"What its tests check\"}},"
        "\"required\":[\"title\",\"covers\"]}}},\"required\":[\"iterations\"]}",
        0, check_iterations);
    g_reqs = NULL;
    buf_free(&quest);
    buf_free(&mat);
    if (!ans) return -1;
    buf_puts(&q->decided, "Iterations:\n");
    for (it = json_get(ans, "iterations")->u.kids.head; it; it = it->next) {
        buf_t cv;
        const json_value *c;
        buf_init(&cv);
        for (c = json_get(it, "covers")->u.kids.head; c; c = c->next)
            buf_printf(&cv, "%s%s", cv.len ? "," : "", json_str(c, ""));
        buf_printf(&q->decided, "- %d. %s [%s]\n", ++i, sget(it, "title"), buf_str(&cv));
        ui_info("  %d. %s [%s]", i, sget(it, "title"), buf_str(&cv));
        buf_free(&cv);
    }
    json_set(in, "iterations", json_clone(json_get(ans, "iterations")));
    json_free(ans);
    return 0;
}

/* One step out of what the model put under a phase (an object, or a text = the detail). */
static int step_ok(const json_value *s, const char *where, buf_t *err)
{
    if (!s || s->type != JSON_OBJECT) {
        buf_printf(err, "- %s must be {\"detail\": ..., \"done_when\": ...}.\n", where);
        return 0;
    }
    if (!*sget(s, "done_when")) {
        buf_printf(err, "- %s has no 'done_when': the concrete check that tells the step is "
                        "finished.\n", where);
        return 0;
    }
    return 1;
}

static int check_steps(pq_t *q, json_value *ans, buf_t *err)
{
    int k, i;
    if (q->need_title && !*sget(ans, "title")) buf_puts(err, "- 'title' is empty.\n");
    if (!q->np) {
        const json_value *st = json_get(ans, "steps"), *s;
        if (!st || st->type != JSON_ARRAY || json_count(st) < 2) {
            buf_puts(err, "- 'steps' must be a list with at least 2 steps, each {\"title\", "
                          "\"detail\", \"done_when\"}.\n");
            return -1;
        }
        for (i = 1, s = st->u.kids.head; s; s = s->next, i++) {
            char w[32];
            snprintf(w, sizeof w, "Step %d", i);
            if (step_ok(s, w, err) && !*sget(s, "title"))
                buf_printf(err, "- Step %d has no 'title'.\n", i);
        }
        return err->len ? -1 : 0;
    }
    for (k = 0; k < q->np; k++) {
        const phase_t *ph = &q->phases[k];
        json_value *v = json_get(ans, ph->key);
        const json_value *s;
        char w[96];
        if (gen_phase(ph)) continue;
        if (v && v->type == JSON_OBJECT) { /* one step given without the list around it */
            json_value *arr = json_array();
            json_push(arr, json_clone(v));
            json_set(ans, ph->key, arr);
            v = json_get(ans, ph->key);
        }
        if (!v || v->type != JSON_ARRAY || json_count(v) == 0) {
            if (!ph->optional)
                buf_printf(err, "- '%s' (%s) is missing: give it one step, [{\"detail\": ..., "
                                "\"done_when\": ...}].\n", ph->key, ph->title);
            else if (v)
                json_remove(ans, ph->key);
            continue;
        }
        for (i = 1, s = v->u.kids.head; s; s = s->next, i++) {
            snprintf(w, sizeof w, "'%s' step %d", ph->key, i);
            step_ok(s, w, err);
        }
    }
    return err->len ? -1 : 0;
}

/* One step per phase: the model works a phase in one conversation and a weak model that
   may split it spreads one job over several steps (three "environment checks" that each
   read the sources again). Only the plain working phase of a plain task ("do") may be
   a list of steps. */
static int one_step(const pq_t *q, const phase_t *ph)
{
    return q->sdlc || q->bug || !strcmp(ph->key, "environment") || ph->doc[0] || ph->run ||
           ph->runfail || ph->repro || ph->readcode || ph->review || ph->verify;
}

/* The steps of the phases tinycode does not generate itself: for every phase of the
   template what exactly is done in this task and how to tell it is finished. Without
   phases (a free template) a plain list of steps. Fills in[steps] (and the title, when
   no earlier form asked for it). */
static int form_steps(pq_t *q, json_value *in)
{
    int need_title = !json_get(in, "title"), k, n = 0;
    for (;;) {
        buf_t schema, quest, mat;
        json_value *ans, *steps;
        static const char *STEP =
            "{\"type\":\"object\",\"properties\":{"
            "\"title\":{\"type\":\"string\",\"description\":\"Short name of the step\"},"
            "\"detail\":{\"type\":\"string\",\"description\":\"What exactly is done in this "
            "step for this task: names of commands, files, things to look at\"},"
            "\"done_when\":{\"type\":\"string\",\"description\":\"The concrete check that "
            "tells the step is finished\"}},\"required\":[\"detail\",\"done_when\"]}";
        buf_init(&schema);
        buf_init(&quest);
        buf_init(&mat);
        buf_puts(&schema, "{\"type\":\"object\",\"properties\":{");
        if (need_title)
            buf_puts(&schema, "\"title\":{\"type\":\"string\",\"description\":\"Short name of "
                              "the plan, a few words\"},");
        if (!q->np) {
            buf_printf(&schema, "\"steps\":{\"type\":\"array\",\"minItems\":2,\"items\":%s}", STEP);
            if (need_title && can_ask_user(q)) buf_puts(&schema, QUESTIONS_PROP);
            buf_printf(&schema, "},\"required\":[%s\"steps\"]}", need_title ? "\"title\"," : "");
            buf_puts(&quest, "List the steps of the work in order: small steps, each with a "
                             "title, what is done and a concrete done_when. Only organise "
                             "the work - do not do it now.");
        } else {
            buf_t req;
            buf_init(&req);
            if (need_title) buf_puts(&req, "\"title\"");
            buf_puts(&quest, "The plan runs through the phases below, in this order. For "
                             "every phase say what exactly is done in it for THIS request "
                             "(detail) and how to tell it is finished (done_when). Exactly "
                             "ONE step per phase: a phase is not split into parts here, and "
                             "the parts of the product are not planned here - the iterations "
                             "and the design document do that. Name what the request and the project give "
                             "you; where the answer depends on what an earlier phase finds "
                             "out, say what the phase has to find out - do not guess the "
                             "result.\nPhases:\n");
            for (k = 0, n = 0; k < q->np; k++) {
                const phase_t *ph = &q->phases[k];
                if (gen_phase(ph)) {
                    buf_printf(&quest, "- (%s: tinycode generates these steps itself%s)\n",
                               ph->title, ph->iterative ? " from the iterations" : "");
                    continue;
                }
                /* one step per phase; only a plain working phase of a plan without
                   iterations (the "do" of a task) may be a list of steps */
                if (one_step(q, ph))
                    buf_printf(&schema, "%s\"%s\":{\"description\":\"The ONE step of the "
                                        "phase '%s'%s\",%s", n++ ? "," : "", ph->key, ph->title,
                               ph->optional ? ". Optional: leave it out when the request does "
                                              "not need it" : "", STEP + 1);
                else
                    buf_printf(&schema, "%s\"%s\":{\"type\":\"array\",\"description\":"
                                        "\"Step(s) of the phase '%s'%s\",\"items\":%s}",
                               n++ ? "," : "", ph->key, ph->title,
                               ph->optional ? ". Optional: leave it out when the request does "
                                              "not need it" : "", STEP);
                buf_printf(&quest, "- %s%s: %s - %s\n", ph->key,
                           ph->optional ? " (optional)" : "", ph->title, ph->desc);
                if (!ph->optional) buf_printf(&req, "%s\"%s\"", req.len ? "," : "", ph->key);
            }
            if (need_title && can_ask_user(q)) buf_puts(&schema, QUESTIONS_PROP);
            buf_printf(&schema, "},\"required\":[%s]}", buf_str(&req));
            buf_free(&req);
        }
        if (q->project && *q->project)
            buf_printf(&mat, "<project>\n%s</project>\n", q->project);
        q->need_title = need_title;
        ans = pq_ask(q, "steps", buf_str(&mat), buf_str(&quest), buf_str(&schema), 0,
                     check_steps);
        buf_free(&schema);
        buf_free(&quest);
        buf_free(&mat);
        if (!ans) return -1;
        if (need_title && ask_user(q, ans)) {
            json_free(ans);
            continue;
        }
        if (need_title) {
            json_set(in, "title", json_string(sget(ans, "title")));
            ui_info("  %s", sget(ans, "title"));
        }
        steps = json_array();
        if (!q->np) {
            const json_value *s;
            for (s = json_get(ans, "steps")->u.kids.head; s; s = s->next)
                json_push(steps, json_clone(s));
        } else {
            for (k = 0; k < q->np; k++) {
                const phase_t *ph = &q->phases[k];
                const json_value *v = json_get(ans, ph->key), *s;
                if (gen_phase(ph) || !v || v->type != JSON_ARRAY) continue;
                if (one_step(q, ph) && json_count(v) > 1) {
                    /* a phase that ends with a document is one step: tinycode asks for
                       the document section by section there. Several steps given for it
                       are folded into one. */
                    json_value *st = json_object();
                    buf_t d, w;
                    buf_init(&d);
                    buf_init(&w);
                    for (s = v->u.kids.head; s; s = s->next) {
                        if (*sget(s, "title") || *sget(s, "detail"))
                            buf_printf(&d, "%s%s%s%s", d.len ? "\n" : "", sget(s, "title"),
                                       *sget(s, "title") && *sget(s, "detail") ? ": " : "",
                                       sget(s, "detail"));
                        buf_printf(&w, "%s%s", w.len ? "; " : "", sget(s, "done_when"));
                    }
                    json_set(st, "phase", json_string(ph->key));
                    json_set(st, "title", json_string(ph->title));
                    json_set(st, "detail", json_string(buf_str(&d)));
                    json_set(st, "done_when", json_string(buf_str(&w)));
                    json_push(steps, st);
                    buf_free(&d);
                    buf_free(&w);
                    continue;
                }
                for (s = v->u.kids.head; s; s = s->next) {
                    json_value *st = json_object();
                    json_set(st, "phase", json_string(ph->key));
                    json_set(st, "title", json_string(*sget(s, "title") ? sget(s, "title")
                                                                        : ph->title));
                    json_set(st, "detail", json_string(sget(s, "detail")));
                    json_set(st, "done_when", json_string(sget(s, "done_when")));
                    json_push(steps, st);
                }
            }
        }
        json_set(in, "steps", steps);
        json_free(ans);
        return 0;
    }
}

/* ---------------- the questionnaire ---------------- */

static void load_template(pq_t *q)
{
    agent_t *a = q->a;
    char *tmpl = tplan_template_for(a->plan_type, NULL);
    buf_t cat;
    const char *l;
    size_t tl = strlen(a->plan_type);
    int k;
    if (!tmpl) tmpl = xstrdup("");
    q->np = tplan_parse_phases(tmpl, q->phases, TPLAN_MAX_PHASES);
    q->ns = tplan_parse_stages(tmpl, q->stages, TPLAN_MAX_STAGES);
    free(tmpl);
    q->sdlc = q->verify = q->bug = 0;
    for (k = 0; k < q->np; k++) {
        if (q->phases[k].iterative) q->sdlc = 1;
        if (q->phases[k].verify) q->verify = 1;
        if (q->phases[k].runfail) q->bug = 1;
        if (!strcmp(q->phases[k].key, "environment") && !gen_phase(&q->phases[k]))
            q->has_env = 1;
    }
    if (q->sdlc || q->verify) q->bug = 0; /* the template wants requirements */
    if (q->sdlc && !q->ns)
        q->ns = tplan_parse_stages(tplan_default_template(), q->stages, TPLAN_MAX_STAGES);
    q->type_desc[0] = 0;
    buf_init(&cat);
    tplan_types_catalogue(&cat);
    for (l = buf_str(&cat); l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL)
        if (l[0] == '-' && !strncmp(l + 2, a->plan_type, tl) && l[2 + tl] == ':') {
            const char *d = l + 2 + tl + 1, *nl = strchr(d, '\n');
            while (*d == ' ') d++;
            snprintf(q->type_desc, sizeof q->type_desc, "%.*s",
                     (int)(nl ? nl - d : (long)strlen(d)), d);
        }
    buf_free(&cat);
}

static char *project_map(void)
{
    char cwd[2048];
    const char *home = getenv("HOME");
    buf_t mb;
    int n = 0;
    buf_init(&mb);
    if (getcwd(cwd, sizeof cwd) && !(home && !strcmp(cwd, home)) && strcmp(cwd, "/") != 0)
        n = repomap_build(".", "", 3000, 0, &mb);
    if (n <= 0) {
        buf_reset(&mb);
        buf_puts(&mb, "(no source files yet)\n");
    }
    return buf_detach(&mb);
}

int planq_run(agent_t *a, const char *text)
{
    pq_t q;
    char msg[2048];
    char *fb = NULL;
    int rc = -1;

    memset(&q, 0, sizeof q);
    q.a = a;
    q.what = "planning";
    q.system = SYSTEM;
    q.groups = "read";
    buf_init(&q.qa);
    buf_init(&q.decided);
    if (a->plan_path[0] && a->plan_task && *a->plan_task && a->plan_type[0]) {
        fb = xstrdup(text); /* a plan of this round exists: the message changes it */
    } else if (!a->plan_task || strcmp(a->plan_task, text) != 0) {
        free(a->plan_task);
        a->plan_task = xstrdup(text);
    }
    if (!a->plan_type[0] && form_type(&q) != 0) goto out;
    load_template(&q);
    q.project = project_map();

    for (;;) {
        json_value *in = json_object();
        int st, ok;
        q.feedback = fb;
        q.asked_user = 0;
        buf_reset(&q.decided);
        ok = (!(q.bug || q.sdlc || q.verify) || form_brief(&q, in) == 0) &&
             (!q.sdlc || ((q.has_env || form_commands(&q, in) == 0) &&
                          form_iterations(&q, in) == 0)) &&
             form_steps(&q, in) == 0;
        if (!ok) {
            json_free(in);
            goto out;
        }
        if (q.qa.len) { /* what the user decided goes with the task into every step */
            buf_t b;
            buf_init(&b);
            if (*json_get_str(in, "brief", "")) buf_printf(&b, "%s\n", json_get_str(in, "brief", ""));
            buf_printf(&b, "Answers from the user:\n%s", buf_str(&q.qa));
            while (b.len && b.p[b.len - 1] == '\n') b.p[--b.len] = 0;
            json_set(in, "brief", json_string(buf_str(&b)));
            buf_free(&b);
        }
        st = agent_plan_commit(a, in, msg, sizeof msg);
        json_free(in);
        if (st == PLAN_FEEDBACK) {
            free(fb);
            fb = xstrdup(msg);
            ui_info("[revising the plan]");
            continue;
        }
        if (st == PLAN_ERROR) {
            ui_error("the plan could not be put together: %s", msg);
            goto out;
        }
        rc = 0;
        break;
    }
out:
    if (rc != 0 && q.rc == LLM_EINTR) rc = LLM_EINTR;
    free(fb);
    free(q.project);
    buf_free(&q.qa);
    buf_free(&q.decided);
    return rc;
}

/* ---------------- documents of a phase ---------------- */

static const char *DOC_SYSTEM =
    "You are working inside tinycode, a coding agent that carries out a plan step by step. "
    "The current step produces a working document. tinycode leads it: first one round of "
    "looking things up, then one section of the document at a time, and it puts the "
    "document together itself. Answer every question by calling the tool `answer`. Keep "
    "to what the task says - its language, its limits, what it allows and forbids - and "
    "to facts you have seen: names of files, functions, commands, values. Never answer in "
    "plain text and do not write any file yourself.";

static int check_findings(pq_t *q, json_value *ans, buf_t *err)
{
    (void)q;
    if (strlen(sget(ans, "findings")) < 10)
        buf_puts(err, "- 'findings' is empty: list what you found, or say in one sentence "
                      "that there was nothing to find.\n");
    return err->len ? -1 : 0;
}

static int check_section(pq_t *q, json_value *ans, buf_t *err)
{
    const char *t = sget(ans, "text");
    (void)q;
    if (strlen(t) < 20)
        buf_puts(err, "- 'text' is empty or too short: write the section, at least a "
                      "sentence or a short list.\n");
    return err->len ? -1 : 0;
}

int planq_doc_step(agent_t *a, step_t *s, const phase_t *ph)
{
    pq_t q;
    tplan_t *tp = a->tp;
    char path[1100], sec[100], note[400] = "";
    buf_t head, doc;
    const char *p;
    int k, lookups, done = 0, empty;
    buf_t findings;

    tplan_doc_path(tp, ph, path, sizeof path);
    if (!path[0] || !ph->sections[0]) return -1;
    /* the lookups of a document: as many as a step may make calls, and no more than fit -
       they end when the context is half full, the findings are still to be written */
    lookups = a->cfg->step_budget > 0 ? a->cfg->step_budget : 24;
    if (lookups < 8) lookups = 8;
    if (lookups > 24) lookups = 24;
    buf_init(&findings);

    memset(&q, 0, sizeof q);
    q.room_pct = 50;
    q.a = a;
    q.what = "document";
    q.system = DOC_SYSTEM;
    q.groups = ph->tools[0] ? ph->tools : NULL;
    q.web = a->cfg->web_tools && (!ph->tools[0] || strstr(ph->tools, "web"));
    buf_init(&q.qa);
    buf_init(&q.decided);
    buf_init(&head);
    buf_init(&doc);
    buf_printf(&head, "<task>\n%s\n</task>\n", tp->task ? tp->task : "");
    if (tp->nreq) {
        buf_puts(&head, "<requirements>\n");
        for (k = 0; k < tp->nreq; k++)
            buf_printf(&head, "- %s: %s (accepted when: %s)\n", tp->reqs[k].id,
                       tp->reqs[k].text, tp->reqs[k].acceptance);
        buf_puts(&head, "</requirements>\n");
    }
    {   /* what the earlier steps found out, and the documents written so far */
        int any = 0;
        for (k = 0; k < tp->n && &tp->steps[k] != s; k++) {
            const step_t *e = &tp->steps[k];
            if (e->status != STEP_DONE || !e->note || !*e->note) continue;
            if (!any++) buf_puts(&head, "<earlier_steps>\n");
            buf_printf(&head, "- %s: %.400s\n", e->title, e->note);
        }
        if (any) buf_puts(&head, "</earlier_steps>\n");
        for (k = 0; k < tp->nphases && &tp->phases[k] != ph; k++) {
            char dp[1100];
            size_t len = 0;
            char *t;
            tplan_doc_path(tp, &tp->phases[k], dp, sizeof dp);
            if (!dp[0] || !(t = tc_read_file(dp, &len))) continue;
            buf_printf(&head, "<document path=\"%s\">\n", dp);
            buf_append(&head, t, len > 6000 ? 6000 : len);
            buf_puts(&head, len > 6000 ? "\n...\n</document>\n" : "\n</document>\n");
            free(t);
        }
    }
    q.project = project_map();
    buf_printf(&head, "<project>\n%s</project>\n", q.project);
    buf_printf(&head, "<current_step>\n%s - %s\n%s\n%s\n</current_step>\n", ph->title, ph->desc,
               s->title, s->detail ? s->detail : "");
    q.head = buf_str(&head);
    /* one round of looking things up for the whole document; the sections are then
       written from what it found, without tools. In a project without source files
       there is nothing to read: only the web is offered, if the phase may use it. */
    empty = !strncmp(q.project, "(no source files", 16);
    if (empty) q.groups = "web";
    if (!empty || q.web) {
        buf_t quest;
        json_value *ans;
        buf_init(&quest);
        buf_printf(&quest, "Before the document \"%s\" is written (sections: %s), look up "
                           "what it needs: at most %d lookups, each for one concrete thing "
                           "you do not know yet%s. Several lookups can go into one response. "
                           "Do not look up what is already shown above. Then answer with your findings: short facts with where "
                           "they come from (file and name, command, URL). The sections are "
                           "written from these findings alone, without further lookups.",
                   ph->title, ph->sections, lookups,
                   empty ? " - the project has no source files yet, so there is nothing to "
                           "read in it" : "");
        ans = pq_ask(&q, "findings", NULL, buf_str(&quest),
                     "{\"type\":\"object\",\"properties\":{\"findings\":{\"type\":\"string\","
                     "\"description\":\"What you found, as a short list of facts with their "
                     "sources\"}},\"required\":[\"findings\"]}",
                     lookups, check_findings);
        buf_free(&quest);
        if (!ans && q.rc == LLM_EINTR) goto out;
        if (ans) {
            buf_printf(&findings, "%.6000s", sget(ans, "findings"));
            json_free(ans);
            buf_printf(&head, "<findings>\n%s\n</findings>\n", buf_str(&findings));
            q.head = buf_str(&head);
        }
    }

    buf_printf(&doc, "# %s: %s\n", ph->title, tp->title ? tp->title : "");
    for (p = ph->sections; *p;) {
        const char *semi = strchr(p, ';');
        size_t n = semi ? (size_t)(semi - p) : strlen(p);
        buf_t quest;
        json_value *ans;
        while (n && *p == ' ') { p++; n--; }
        while (n && p[n - 1] == ' ') n--;
        if (n >= sizeof sec) n = sizeof sec - 1;
        memcpy(sec, p, n);
        sec[n] = 0;
        p = semi ? semi + 1 : p + strlen(p);
        if (!sec[0]) continue;
        buf_init(&quest);
        buf_printf(&quest, "Write the section \"%s\" of the document \"%s\" (it has the "
                           "sections: %s). Only this section, from what is shown above - "
                           "the text in Markdown, without its heading, without repeating "
                           "the other sections.", sec, ph->title, ph->sections);
        ans = pq_ask(&q, sec, NULL, buf_str(&quest),
                     "{\"type\":\"object\",\"properties\":{\"text\":{\"type\":\"string\","
                     "\"description\":\"The text of this one section, in Markdown, without "
                     "its heading\"}},\"required\":[\"text\"]}",
                     0, check_section);
        buf_free(&quest);
        if (!ans) goto out;
        buf_printf(&doc, "\n## %s\n\n%s\n", sec, sget(ans, "text"));
        buf_printf(&q.decided, "## %s\n%s\n\n", sec, sget(ans, "text"));
        if (!note[0] || !done) snprintf(note, sizeof note, "%.300s", sget(ans, "text"));
        json_free(ans);
        done++;
    }
    if (!done) goto out;
    tc_mkdirs_for(path);
    if (tc_write_file(path, buf_str(&doc), doc.len) != 0) {
        ui_error("cannot write %s", path);
        done = 0;
        goto out;
    }
    ui_info("[document written: %s (%d sections)]", path, done);
    {
        char line[1300], err[600], full[800];
        snprintf(line, sizeof line, "wrote %s", path);
        tplan_log(tp, line);
        snprintf(full, sizeof full, "document %s written by sections. %s", path, note);
        if (tplan_update(tp, s->id, "done", full, err, sizeof err) != 0) {
            ui_info("[step %d: %s]", s->id, err);
            done = 0;
        }
    }
out:
    k = done ? 0 : (q.rc == LLM_EINTR ? LLM_EINTR : -1);
    free(q.project);
    buf_free(&q.qa);
    buf_free(&q.decided);
    buf_free(&head);
    buf_free(&doc);
    buf_free(&findings);
    return k;
}

/* ---------------- commands agreed in the environment check ---------------- */

static int check_env_commands(pq_t *q, json_value *ans, buf_t *err)
{
    static const char *const N[] = {"build", "test", "run", NULL};
    int i;
    (void)q;
    for (i = 0; N[i]; i++) {
        const char *c = sget(ans, N[i]);
        if (*c && (!tplan_check_parses(c) || strlen(c) >= 300))
            buf_printf(err, "- '%s' is not one shell command line: \"%.80s\". Give the exact "
                            "command, or leave it empty.\n", N[i], c);
    }
    return err->len ? -1 : 0;
}

int planq_env_commands(agent_t *a, const step_t *s)
{
    static const char *const FILES[] = {"TINYCODE.md", "README.md", "Makefile", "package.json",
                                        "Package.swift", "Cargo.toml", "go.mod",
                                        "pyproject.toml", "CMakeLists.txt", NULL};
    static const char *const N[] = {"build", "test", "run", NULL};
    pq_t q;
    tplan_t *tp = a->tp;
    buf_t head, ls;
    json_value *ans, *arg;
    int k, rc = 0;

    memset(&q, 0, sizeof q);
    q.a = a;
    q.what = "environment";
    q.system = SYSTEM;
    q.groups = "read";
    buf_init(&q.qa);
    buf_init(&q.decided);
    buf_init(&head);
    buf_init(&ls);
    buf_printf(&head, "<task>\n%s\n</task>\n", tp->task ? tp->task : "");
    buf_puts(&head, "<environment_check>\n");
    for (k = 0; k < tp->n; k++) {
        const step_t *e = &tp->steps[k];
        if (strcmp(e->phase, s->phase) != 0) continue;
        buf_printf(&head, "%s: %.600s\n", e->title, e->note ? e->note : "");
        if (e->log && *e->log) buf_printf(&head, "%.1500s\n", e->log);
    }
    buf_puts(&head, "</environment_check>\n<project_folder>\n");
    arg = json_object();
    json_set(arg, "path", json_string("."));
    tool_list_dir(arg, &ls);
    json_free(arg);
    tool_truncate(&ls, 1500);
    buf_printf(&head, "%s\n", buf_str(&ls));
    for (k = 0; FILES[k]; k++) add_file_head(&head, FILES[k], 1500);
    buf_puts(&head, "</project_folder>\n");
    q.head = buf_str(&head);
    ans = pq_ask(&q, "commands of the project", NULL,
        "The environment check is finished. Now fix the commands this project is built, "
        "tested and started with. From here on they are the ONLY way the work is built and "
        "tested: tinycode runs them itself after the code changes, and later steps start "
        "them by name. Take them from what the check found and from the files above. For a "
        "project that does not exist yet, give the commands it will have (e.g. `make`, "
        "`make test`, `./app`) - the implementation then has to make exactly these work. "
        "One command line each, run in the project folder, exit code 0 = success; a command "
        "must end by itself. Leave a field empty only when the project has no such thing.",
        "{\"type\":\"object\",\"properties\":{"
        "\"build\":{\"type\":\"string\",\"description\":\"Builds the whole project, e.g. make, "
        "swift build, npm run build\"},"
        "\"test\":{\"type\":\"string\",\"description\":\"Runs all automated tests, e.g. make "
        "test, swift test, npm test\"},"
        "\"run\":{\"type\":\"string\",\"description\":\"Starts the product so that it ends by "
        "itself (a self-test or --help run), e.g. ./app --selftest\"}},"
        "\"required\":[\"build\",\"test\"]}",
        0, check_env_commands);
    if (ans) {
        for (k = 0; N[k]; k++) {
            const char *c = sget(ans, N[k]);
            if (!*c) continue;
            tplan_cmd_set(tp, N[k], c);
            ui_info("  %s: %s", N[k], c);
        }
        json_free(ans);
        if (!tp->ncmds) ui_info("  no commands agreed - the steps keep bash");
    } else if (q.rc == LLM_EINTR) {
        rc = LLM_EINTR;
    } else {
        ui_info("[no commands agreed - the steps keep bash]");
    }
    buf_free(&q.qa);
    buf_free(&q.decided);
    buf_free(&head);
    buf_free(&ls);
    return rc;
}
