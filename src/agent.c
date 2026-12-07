/* agent.c - conversation state and the agent loop */
#include "agent.h"
#include "planq.h"
#include "compat.h"
#include "skills.h"
#include "images.h"
#include "http.h"
#include "tools/tools.h"
#include "repomap.h"
#include "ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <ctype.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

void agent_init(agent_t *a, config_t *cfg, int interactive, perm_readline_fn rl)
{
    memset(a, 0, sizeof *a);
    a->cfg = cfg;
    a->messages = json_array();
    a->pending = json_array();
    skills_reload();
    if (cfg->github_token[0]) web_set_github_token(cfg->github_token);
    a->tool_flags = -1;
    agent_update_tools(a);
    perm_init(&a->perm, strcmp(cfg->mode, "auto") == 0, interactive, rl);
}

void agent_free(agent_t *a)
{
    json_free(a->messages);
    json_free(a->tools);
    json_free(a->pending);
    tplan_free(a->tp);
    free(a->plan_task);
    free(a->step_report);
    free(a->step_check);
    free(a->goal);
    free(a->goal_summary);
    memset(a, 0, sizeof *a);
}

void agent_clear(agent_t *a)
{
    json_free(a->messages);
    a->messages = json_array();
    a->last_context = 0;
    a->tidied_ctx = 0;
    free(a->status_sig);
    a->status_sig = NULL;
}

void agent_update_tools(agent_t *a)
{
    int flags = a->ever_flags;
    char groups[64] = "";
    if (a->goal) flags |= TOOLS_GOAL;
    /* two fixed tool sets: planning (read-only + create_plan) and execution (all tools +
       ask_user). They switch only on entering /plan and on approval, where the system
       prompt changes anyway, so the prompt cache is lost there regardless. */
    if (a->plan_mode) flags |= TOOLS_READONLY;
    if (skills_count() > 0) flags |= TOOLS_SKILL;
    if (a->tp && !a->plan_mode && tplan_is_open(a->tp)) {
        flags |= TOOLS_TASKS;
        if (a->tp->ncmds) flags |= TOOLS_RUN;
        if (a->cfg->plan_ask) flags |= TOOLS_ASK;
    }
    /* phase_tools = filter (default): the tool list stays the same for the whole plan
       (changing it invalidates the prompt cache = full prefill); phase groups are
       enforced when a tool is called. hide: also leave other groups out of the list. */
    if (!a->cfg->web_tools) flags |= TOOLS_NOWEB;
    if (config_server_search(config_active(a->cfg))) {
        /* Anthropic searches the web itself (server tool) instead of our DuckDuckGo tool */
        flags |= TOOLS_SRVSEARCH;
        tools_set_server_search(config_active(a->cfg)->web_search_type);
    }
    a->ever_flags |= flags & (TOOLS_GOAL | TOOLS_SKILL);
    a->groups_phase[0] = 0;
    /* phase tools: only the tool groups of the current plan phase. Changing the
       tools invalidates the prompt cache, but that happens only at phase changes. */
    if (a->cfg->phase_tools && a->tp && !a->plan_mode && tplan_is_open(a->tp)) {
        step_t *cur = tplan_current(a->tp);
        const phase_t *ph = tplan_step_phase(a->tp, cur);
        if (ph && ph->tools[0]) {
            tc_strlcpy(groups, ph->tools, sizeof groups);
            tc_strlcpy(a->groups_phase, ph->title, sizeof a->groups_phase);
            /* a working phase without bash relies on the agreed commands (tool run);
               with none agreed it keeps bash */
            if (!a->tp->ncmds && strstr(groups, "write") && !strstr(groups, "bash") &&
                strlen(groups) + 6 < sizeof groups)
                strcat(groups, ",bash");
        }
    }
    if (a->only_groups[0] && !groups[0]) tc_strlcpy(groups, a->only_groups, sizeof groups);
    {
        /* hide the other groups when asked to, and by default whenever the context is
           cleared between steps: the prompt is computed anew there anyway, so a list
           made for the step costs nothing and the model has less to choose from */
        int hide = a->cfg->phase_tools == 2 ||
                   (a->cfg->phase_tools && !a->cfg->phase_tools_set &&
                    strcmp(a->cfg->step_context, "keep") != 0);
        const char *listed = hide || a->only_groups[0] ? groups : "";
        int same = flags == a->tool_flags && a->tools && strcmp(listed, a->listed_groups) == 0;
        tc_strlcpy(a->tool_groups, groups, sizeof a->tool_groups); /* enforced in run_tool */
        if (same) return;
        json_free(a->tools);
        a->tools = tools_json_for(flags, listed);
        a->tool_flags = flags;
        tc_strlcpy(a->listed_groups, listed, sizeof a->listed_groups);
    }
}

void agent_set_plan_mode(agent_t *a, int on)
{
    if (on && !a->plan_mode) a->plan_path[0] = 0;
    a->plan_mode = on ? 1 : 0;
    agent_update_tools(a);
}

void plan_filename(const char *in, char *out, size_t outlen)
{
    const char *base = strrchr(in, '/');
    size_t n = 0;
    int dash = 0;
    char stem[80];
    base = base ? base + 1 : in;
    for (; *base && n < 60; base++) {
        char c = *base;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            if (dash && n) stem[n++] = '-';
            stem[n++] = c;
            dash = 0;
        } else if (c == '.' && strcmp(base, ".md") == 0) {
            break;
        } else {
            dash = 1;
        }
    }
    stem[n] = 0;
    if (n == 0) {
        time_t now = time(NULL);
        strftime(stem, sizeof stem, "plan-%Y%m%d-%H%M%S", localtime(&now));
    }
    snprintf(out, outlen, "%s.md", stem);
}

/* ---------------- system prompt ---------------- */

static void append_file_section(buf_t *b, const char *title, const char *path)
{
    size_t len;
    char *data = tc_read_file(path, &len);
    if (!data) return;
    if (len > 20000) {
        data[20000] = 0;
        len = 20000;
    }
    buf_printf(b, "\n<%s path=\"%s\">\n", title, path);
    buf_append(b, data, len);
    buf_printf(b, "\n</%s>\n", title);
    free(data);
}

static char session_date[32];

char *agent_system_prompt(agent_t *a)
{
    buf_t b;
    char cwd[2048], date[32], gpath[1100];
    struct utsname un;
    time_t now = time(NULL);
    const char *home = getenv("HOME");
    profile_t *p = config_active(a->cfg);

    buf_init(&b);
    buf_puts(&b,
        "You are tinycode, a small coding agent running in the user's terminal. "
        "You help with software engineering tasks in the current working directory "
        "by using the provided tools.\n\n"
        "Guidelines:\n"
        "- Be concise and direct. Output is shown in a plain terminal; keep Markdown light.\n"
        "- Use tools to inspect the project; never invent file contents or command output.\n"
        "- Read a file before editing it. Use edit_file for targeted changes "
        "(old_string must match exactly); use write_file for new files.\n"
        "- Prefer grep, glob, list_dir and read_file over shell commands for searching and reading.\n"
        "- bash runs non-interactively with a timeout; never start interactive programs or "
        "long-running servers in the foreground.\n"
        "- After changing code, verify it (build, run tests) when possible.\n"
        "- Keep your reasoning short. Never draft code or file contents in your reasoning or "
        "reply - write them directly with write_file/edit_file. Write big files in parts "
        "(write_file, then write_file with append=true).\n"
        "- If a tool call is denied, do not retry it; ask the user what to do.\n"
        "- When the user asks you to remember something about this project (how a function "
        "is used, a convention, a command), call remember: the note goes to TINYCODE.md in "
        "this folder, which you get at the start of every session.\n"
        "- When finished, reply with a short summary of what you did.\n");

    if (!getcwd(cwd, sizeof cwd)) tc_strlcpy(cwd, ".", sizeof cwd);
    if (uname(&un) != 0) {
        tc_strlcpy(un.sysname, "unknown", sizeof un.sysname);
        un.release[0] = un.machine[0] = 0;
    }
    if (!session_date[0]) /* fixed per session: the prompt must not change at midnight */
        strftime(session_date, sizeof session_date, "%Y-%m-%d", localtime(&now));
    tc_strlcpy(date, session_date, sizeof date);
    buf_printf(&b,
               "\nEnvironment:\n- Working directory: %s\n- Platform: %s %s %s\n"
               "- Date: %s\n- Model: %s (profile %s)\n",
               cwd, un.sysname, un.release, un.machine, date, p->model, p->name);

    if (home) {
        snprintf(gpath, sizeof gpath, "%s/.tinycode/TINYCODE.md", home);
        append_file_section(&b, "user_instructions", gpath);
    }
    if (a->perm.trusted && !a->perm.auto_mode)
        buf_printf(&b,
            "\n<workspace>\nYou may work autonomously inside %s: create, edit and delete "
            "files there and run commands without asking - the user approved it. Keep "
            "everything inside this folder. Temporary files go to %s/.tinycode/tmp (TMPDIR "
            "points there) - never /tmp or other folders. Anything outside the workspace "
            "(writing elsewhere, system changes, installing globally, sudo, git push, ssh) "
            "needs the user's approval, which tinycode asks for; prefer solutions that stay "
            "inside.\n</workspace>\n", a->perm.root, a->perm.root);
    append_file_section(&b, "project_instructions", "TINYCODE.md");
    if (a->cfg->repo_map) {
        /* built once per session and working directory: the prompt must stay stable */
        static char *map;
        static char map_cwd[2048];
        if (!map || strcmp(map_cwd, cwd) != 0) {
            buf_t mb;
            long budget = p->context_limit > 0 ? p->context_limit * 4 * 4 / 100 : 6000;
            int n = 0;
            if (budget > 8000) budget = 8000;
            if (budget < 1500) budget = 1500;
            buf_init(&mb);
            /* not in $HOME or / itself: that is no project */
            if (!(home && !strcmp(cwd, home)) && strcmp(cwd, "/") != 0)
                n = repomap_build(".", "", (size_t)budget, 0, &mb);
            free(map);
            map = n > 0 ? buf_detach(&mb) : xstrdup("");
            buf_free(&mb);
            tc_strlcpy(map_cwd, cwd, sizeof map_cwd);
        }
        if (*map)
            buf_printf(&b, "\n<repo_map>\nSource files of the project and their top-level "
                           "definitions (as of session start; the repo_map tool gives line "
                           "numbers):\n%s</repo_map>\n", map);
    }

    if (skills_count() > 0) {
        int i;
        buf_puts(&b, "\n<skills>\nAvailable skills (load one with the skill tool when the "
                     "task matches its description):\n");
        for (i = 0; i < skills_count(); i++)
            buf_printf(&b, "- %s: %s\n", skills_at(i)->name, skills_at(i)->description);
        buf_puts(&b, "</skills>\n");
    }

    if (a->tp && tplan_is_open(a->tp)) {
        /* only the stable part here: the plan state changes every step and would
           invalidate the prompt cache, so it is sent as <plan_status> instead */
        buf_puts(&b, "\n<plan_execution>\nA structured plan is active. Its current state "
                     "(steps, journal, current step) is in a <plan_status> block in the "
                     "conversation. tinycode sends a new one when the state changes; always "
                     "follow the newest one.\n");
        tplan_render_rules(&b);
        buf_puts(&b, "</plan_execution>\n");
    }

    if (a->goal && a->goal_state == GOAL_ACTIVE) {
        buf_puts(&b, "\n<goal>\n");
        buf_puts(&b, a->goal);
        buf_puts(&b,
            "\n</goal>\nYou are working autonomously toward this goal. Keep working "
            "(using tools) until it is fully achieved and verified. Then call the "
            "goal_status tool with status \"done\" and a summary. If you are truly "
            "blocked and need the user, call goal_status with status \"blocked\".\n");
    }
    return buf_detach(&b);
}

char *agent_plan_status(agent_t *a)
{
    buf_t b;
    if (a->plan_mode || !a->tp || !tplan_is_open(a->tp)) return NULL;
    buf_init(&b);
    buf_puts(&b, "<plan_status>");
    tplan_render_status(a->tp, &b);
    buf_puts(&b, "</plan_status>");
    return buf_detach(&b);
}

#define STATUS_OPEN "<plan_status>"

/* The plan status stays where it was put, as a part of the conversation, until the plan
   state changes. A note that moved to the end with every request made the server compute
   it again each time (and the assistant turn before it). */
static void attach_status(agent_t *a)
{
    char *status = agent_plan_status(a);
    json_value *m, *b, *last, *content, *nb;
    buf_t sig;
    int present = 0;
    if (!status) return;
    last = json_last(a->messages);
    if (!last || strcmp(json_get_str(last, "role", ""), "user")) {
        free(status);
        return;
    }
    buf_init(&sig);
    tplan_render_status_stable(a->tp, &sig);
    for (m = a->messages->u.kids.head; m && !present; m = m->next) {
        content = json_get(m, "content");
        if (!content || content->type != JSON_ARRAY) continue;
        for (b = content->u.kids.head; b; b = b->next)
            if (!strncmp(json_get_str(b, "text", ""), STATUS_OPEN, sizeof STATUS_OPEN - 1))
                present = 1;
    }
    if (present && a->status_sig && !strcmp(a->status_sig, buf_str(&sig))) {
        buf_free(&sig);
        free(status);
        return;
    }
    /* the state changed: the older copies only mislead and fill the context */
    for (m = a->messages->u.kids.head; m; m = m->next) {
        content = json_get(m, "content");
        if (!content || content->type != JSON_ARRAY) continue;
        for (b = content->u.kids.head; b; b = b->next)
            if (!strncmp(json_get_str(b, "text", ""), STATUS_OPEN, sizeof STATUS_OPEN - 1))
                json_set(b, "text", json_string("[an older plan status was here - the "
                                                "newest one is further down]"));
    }
    content = json_get(last, "content");
    if (!content || content->type != JSON_ARRAY) {
        json_value *arr = json_array();
        const char *text = content ? json_str(content, "") : "";
        if (*text) {
            json_value *tb = json_object();
            json_set(tb, "type", json_string("text"));
            json_set(tb, "text", json_string(text));
            json_push(arr, tb);
        }
        json_set(last, "content", arr);
        content = arr;
    }
    nb = json_object();
    json_set(nb, "type", json_string("text"));
    json_set(nb, "text", json_string(status));
    json_push(content, nb);
    free(a->status_sig);
    a->status_sig = buf_detach(&sig);
    free(status);
}

/* ---------------- llm callbacks ---------------- */

static void cb_text(void *ud, const char *s, size_t n)
{
    (void)ud;
    ui_text(s, n);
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

/* Server tools (Anthropic web search): the API runs them inside the response; show what
   was searched and what came back. */
static void cb_block(void *ud, const json_value *b)
{
    const char *type = json_get_str(b, "type", "");
    (void)ud;
    if (!strcmp(type, "server_tool_use")) {
        buf_t sum;
        buf_init(&sum);
        tool_summary(json_get_str(b, "name", "server_tool"), json_get(b, "input"), &sum);
        ui_newline();
        ui_tool_call(buf_str(&sum));
        buf_free(&sum);
    } else if (!strcmp(type, "web_search_tool_result")) {
        const json_value *c = json_get(b, "content"), *r;
        buf_t out;
        int n = 0;
        buf_init(&out);
        if (c && c->type == JSON_ARRAY) {
            for (r = c->u.kids.head; r; r = r->next)
                if (n++ < 5)
                    buf_printf(&out, "%s%s - %s", out.len ? "\n" : "",
                               json_get_str(r, "title", "?"), json_get_str(r, "url", ""));
            if (n > 5) buf_printf(&out, "\n... +%d more", n - 5);
            if (!n) buf_puts(&out, "no results");
            ui_tool_result(buf_str(&out), 0);
        } else {
            buf_printf(&out, "web search failed: %s", json_get_str(c, "error_code", "error"));
            ui_tool_result(buf_str(&out), 1);
        }
        buf_free(&out);
    }
}

static const llm_cb CALLBACKS = {cb_text, cb_thinking, cb_block, cb_notice};

void agent_add_usage(agent_t *a, const usage_t *u)
{
    profile_t *p = config_active(a->cfg);
    a->total.input += u->input;
    a->total.output += u->output;
    a->total.cache_read += u->cache_read;
    a->total.cache_write += u->cache_write;
    a->cost += (u->input * p->price_in + u->cache_write * p->price_in * 1.25 +
                u->cache_read * p->price_in * 0.1 + u->output * p->price_out) / 1e6;
    a->last_context = u->input + u->cache_read + u->cache_write + u->output;
}

/* ---------------- messages ---------------- */

static void append_user_blocks(agent_t *a, json_value *blocks)
{
    json_value *last = json_last(a->messages);
    if (last && strcmp(json_get_str(last, "role", ""), "user") == 0) {
        json_value *content = json_get(last, "content");
        json_value *b = blocks->u.kids.head;
        while (b) {
            json_value *n = b->next;
            json_push(content, b);
            b = n;
        }
        blocks->u.kids.head = blocks->u.kids.tail = NULL;
        blocks->u.kids.count = 0;
        json_free(blocks);
        return;
    }
    last = json_object();
    json_set(last, "role", json_string("user"));
    json_set(last, "content", blocks);
    json_push(a->messages, last);
}

static void append_user_text(agent_t *a, const char *text)
{
    json_value *blocks = json_array(), *t = json_object();
    json_set(t, "type", json_string("text"));
    json_set(t, "text", json_string(*text ? text : "(empty message)"));
    json_push(blocks, t);
    append_user_blocks(a, blocks);
}

/* User message from the person: pending + referenced images, then the text. */
static void append_user_message(agent_t *a, const char *text)
{
    json_value *blocks = json_array(), *t, *b;
    buf_t notes;
    buf_init(&notes);
    while ((b = a->pending->u.kids.head) != NULL) { /* move pending images */
        a->pending->u.kids.head = b->next;
        b->next = NULL;
        json_push(blocks, b);
    }
    a->pending->u.kids.tail = NULL;
    a->pending->u.kids.count = 0;
    image_extract(text, blocks, &notes);
    if (notes.len) {
        notes.p[--notes.len] = 0;
        ui_info("%s", notes.p);
    }
    buf_free(&notes);
    t = json_object();
    json_set(t, "type", json_string("text"));
    json_set(t, "text", json_string(*text ? text : "(see attached image)"));
    json_push(blocks, t);
    append_user_blocks(a, blocks);
}

int agent_attach_image(agent_t *a, const char *path)
{
    char info[128], err[600];
    char *p = tool_path(path);
    json_value *blk = image_block_load(p, info, sizeof info, err, sizeof err);
    if (!blk) {
        ui_error("%s", err);
        free(p);
        return -1;
    }
    json_push(a->pending, blk);
    ui_info("[image #%lu attached: %s (%s) - it is sent with your next message]",
            (unsigned long)json_count(a->pending), p, info);
    free(p);
    return 0;
}

int agent_attach_clipboard(agent_t *a)
{
    char path[1024], err[256], info[128];
    const char *dir = getenv("TMPDIR");
    json_value *blk;
    snprintf(path, sizeof path, "%s/tinycode-clipboard-%ld.png", dir && *dir ? dir : "/tmp",
             (long)getpid());
    if (image_from_clipboard(path, err, sizeof err) != 0) {
        ui_error("%s (copy an image first, e.g. Cmd-Ctrl-Shift-4 for a screenshot)", err);
        return -1;
    }
    blk = image_block_load(path, info, sizeof info, err, sizeof err);
    unlink(path);
    if (!blk) {
        ui_error("%s", err);
        return -1;
    }
    json_push(a->pending, blk);
    ui_info("[clipboard image #%lu attached (%s) - it is sent with your next message]",
            (unsigned long)json_count(a->pending), info);
    return 0;
}

/* ---------------- tool execution ---------------- */

static json_value *tool_result(const char *id, const char *text, int is_error)
{
    json_value *r = json_object();
    json_set(r, "type", json_string("tool_result"));
    json_set(r, "tool_use_id", json_string(id));
    json_set(r, "content", json_string(*text ? text : "(no output)"));
    if (is_error) json_set(r, "is_error", json_bool(1));
    return r;
}

void agent_plan_show(agent_t *a, int detailed)
{
    buf_t b;
    if (!a->tp) {
        printf("no active plan (create one with /plan <task>, or /plan resume)\n");
        return;
    }
    buf_init(&b);
    tplan_render_term(a->tp, &b, detailed);
    ui_newline();
    fputs(b.p, a->perm.interactive ? stdout : stderr);
    fflush(stdout);
    buf_free(&b);
}

void agent_plan_changed(agent_t *a)
{
    if (a->tp) tplan_save(a->tp);
}

int agent_plan_load(agent_t *a, const char *path)
{
    char p[1100], err[512];
    tplan_t *tp;
    if (!path || !*path) {
        if (tplan_latest(a->cfg->plans_dir, p, sizeof p) != 0) {
            ui_error("no saved plans in %s/", a->cfg->plans_dir);
            return -1;
        }
    } else {
        tc_strlcpy(p, path, sizeof p);
        if (!strstr(p, ".json") && !tc_file_exists(p)) {
            char q[1100];
            snprintf(q, sizeof q, "%s/%s.json", a->cfg->plans_dir, path);
            tc_strlcpy(p, q, sizeof p);
        }
    }
    tp = tplan_load(p, err, sizeof err);
    if (!tp) {
        ui_error("%s", err);
        return -1;
    }
    tplan_free(a->tp);
    a->tp = tp;
    a->plan_done_shown = 0;
    agent_set_plan_mode(a, 0);
    agent_update_tools(a);
    ui_info("[plan loaded from %s]", p);
    {
        buf_t bad;
        buf_init(&bad);
        if (tplan_drop_bad_checks(a->tp, &bad) > 0) {
            ui_info("[the plan has a check that is not a shell command - tinycode will not "
                    "run it, the step is judged by its done_when instead:\n%s]", buf_str(&bad));
            agent_plan_changed(a);
        }
        buf_free(&bad);
    }
    agent_plan_show(a, 0);
    return 0;
}

/* Make the plan from the assembled answers of the planning questionnaire (the shape of
   tplan_from_input, plus "brief": text added to the task), save it, show it and ask for
   approval. PLAN_APPROVED: a->tp is set and a->approved_reset asks the caller to run it;
   PLAN_FEEDBACK: msg holds what the user wants changed; PLAN_ERROR: msg says why. */
int agent_plan_commit(agent_t *a, const json_value *input, char *msg, size_t msglen)
{
    char err[2048], name[160], jpath[1200];
    tplan_t *tp;
    char *ans;
    size_t l;
    int rc_plan;

    msg[0] = 0;
    tp = tplan_new();
    tc_strlcpy(tp->type, a->plan_type, sizeof tp->type);
    {
        phase_t phases[TPLAN_MAX_PHASES], stages[TPLAN_MAX_STAGES];
        char *tmpl = tplan_template_for(a->plan_type, NULL);
        int np, ns;
        if (!tmpl) tmpl = xstrdup("");
        np = tplan_parse_phases(tmpl, phases, TPLAN_MAX_PHASES);
        ns = tplan_parse_stages(tmpl, stages, TPLAN_MAX_STAGES);
        free(tmpl);
        tplan_set_stages(tp, stages, ns);
        rc_plan = tplan_from_input(tp, input, phases, np, err, sizeof err);
    }
    if (rc_plan != 0) {
        tplan_free(tp);
        tc_strlcpy(msg, err, msglen);
        return PLAN_ERROR;
    }
    {
        const json_value *c = json_get(input, "commands"), *x;
        for (x = c && c->type == JSON_OBJECT ? c->u.kids.head : NULL; x; x = x->next)
            if (x->type == JSON_STRING && x->key) tplan_cmd_set(tp, x->key, x->u.str.s);
    }
    {
        const char *brief = json_get_str(input, "brief", "");
        buf_t t;
        buf_init(&t);
        buf_puts(&t, a->plan_task ? a->plan_task : "");
        if (*brief) buf_printf(&t, "\n%s", brief);
        tp->task = buf_detach(&t);
    }
    if (a->plan_path[0]) {
        tc_strlcpy(jpath, a->plan_path, sizeof jpath); /* revision: same file */
    } else {
        int i;
        plan_filename(tp->title, name, sizeof name);
        l = strlen(name);
        if (l > 3) name[l - 3] = 0; /* drop .md */
        snprintf(jpath, sizeof jpath, "%s/%s.json", a->cfg->plans_dir, name);
        for (i = 2; tc_file_exists(jpath) && i < 1000; i++)
            snprintf(jpath, sizeof jpath, "%s/%s-%d.json", a->cfg->plans_dir, name, i);
    }
    tc_strlcpy(tp->path_json, jpath, sizeof tp->path_json);
    tc_strlcpy(tp->path_md, jpath, sizeof tp->path_md);
    l = strlen(tp->path_md);
    strcpy(tp->path_md + l - 5, ".md");
    if (tplan_save(tp) != 0) {
        snprintf(msg, msglen, "cannot write %s", jpath);
        tplan_free(tp);
        return PLAN_ERROR;
    }
    tc_strlcpy(a->plan_path, jpath, sizeof a->plan_path);
    {
        buf_t b;
        buf_init(&b);
        tplan_render_term(tp, &b, 1);
        ui_newline();
        fputs(b.p, a->perm.interactive ? stdout : stderr);
        buf_free(&b);
    }
    ui_info("[plan saved to %s and %s]", tp->path_json, tp->path_md);

    if (a->unattended) {
        ui_info("[unattended run: the plan is executed as it is]");
        ans = xstrdup("y");
    } else if (!a->perm.interactive || !a->perm.readline) {
        ui_info("[non-interactive session: the plan is not executed now - /plan resume "
                "runs it]");
        tplan_free(tp);
        return PLAN_SAVED;
    } else if (!a->cfg->plan_ask) {
        ui_info("[plan approved automatically (plan_ask = 0) - executing]");
        ans = xstrdup("y");
    } else {
        for (;;) {
            ans = a->perm.readline("  Execute this plan? [y]es/[a]no / [n]o + feedback: ");
            if (!ans || strchr("yYaAjJnN", ans[0]) || !strncmp(ans, "ok", 2)) break;
            free(ans);
        }
    }
    if (ans && ans[0] && (strchr("yYaAjJ", ans[0]) || !strncmp(ans, "ok", 2))) {
        free(ans);
        tplan_free(a->tp);
        a->tp = tp;
        a->plan_done_shown = 0;
        agent_set_plan_mode(a, 0);
        a->approved_reset = 1; /* the caller hands over to the executor */
        return PLAN_APPROVED;
    }
    free(ans);
    tplan_free(tp);
    ans = a->perm.readline("  Feedback (empty = stop here): ");
    if (ans && *ans) {
        tc_strlcpy(msg, ans, msglen);
        free(ans);
        return PLAN_FEEDBACK;
    }
    free(ans);
    ui_info("[not approved - the plan stays in %s; \"ok\" runs it, any other message "
            "changes it]", a->plan_path);
    return PLAN_STOP;
}

/* Does a write go to the plan's own .json/.md (by file name, any directory)? */
static int plan_file_target(const tplan_t *tp, const char *path)
{
    const char *files[2], *b = strrchr(path, '/');
    int i;
    b = b ? b + 1 : path;
    if (!*b) return 0;
    files[0] = tp->path_json;
    files[1] = tp->path_md;
    for (i = 0; i < 2; i++) {
        const char *f = strrchr(files[i], '/');
        f = f ? f + 1 : files[i];
        if (*f && !strcmp(f, b)) return 1;
    }
    return 0;
}

static int can_ask(const agent_t *a)
{
    return a->perm.interactive && a->perm.readline;
}

static int said_yes(const char *ans)
{
    return ans && ans[0] && (strchr("yYaAjJ", ans[0]) || !strncmp(ans, "ok", 2));
}

/* ask_user: the one plan tool of the model - a question only the user can answer.
   No answer (or nobody to ask) blocks the step and pauses the plan. */
static json_value *run_ask_user(agent_t *a, const char *id, const json_value *in)
{
    const char *q = json_get_str(in, "question", "");
    char *ans = NULL;
    json_value *res;
    if (!*q) {
        ui_tool_result("empty question", 1);
        return tool_result(id, "Error: 'question' is empty.", 1);
    }
    if (!a->cfg->plan_ask) {
        ui_tool_result("autonomous run - not asked", 0);
        return tool_result(id, "Nobody is asked in this autonomous run. Decide yourself: take "
                               "the most sensible option, go on, and name the decision in "
                               "your report.", 0);
    }
    if (can_ask(a)) {
        ui_newline();
        printf("  %s%s%s\n", c_bold(), q, c_reset());
        fflush(stdout);
        ans = a->perm.readline("  > ");
    }
    if (ans && *ans) {
        buf_t m;
        buf_init(&m);
        buf_printf(&m, "The user answered: %s", ans);
        ui_tool_result("answered", 0);
        res = tool_result(id, m.p, 0);
        buf_free(&m);
        free(ans);
        return res;
    }
    free(ans);
    if (a->in_step && a->tp) {
        step_t *cur = tplan_current(a->tp);
        char err[300];
        if (cur && tplan_update(a->tp, cur->id, "blocked", q, err, sizeof err) == 0)
            agent_plan_changed(a);
        a->step_pause = 1;
        snprintf(a->pause_why, sizeof a->pause_why, "waiting for your answer: %.200s", q);
    }
    ui_tool_result("no answer", 0);
    return tool_result(id, "The user did not answer. The plan is paused until they do - stop "
                           "now.", 0);
}

/* Automatic journal entry for the active plan step. */
static void journal_tool(agent_t *a, const char *name, const json_value *in, int rc,
                         const char *out)
{
    char line[300];
    const char *path = json_get_str(in, "path", "");
    line[0] = 0;
    if (!strcmp(name, "write_file") && rc == 0)
        snprintf(line, sizeof line, "%s %s", json_get_bool(in, "append", 0) ? "appended" : "wrote",
                 path);
    else if (!strcmp(name, "edit_file") && rc == 0)
        snprintf(line, sizeof line, "edited %s", path);
    else if (!strcmp(name, "read_file") && rc == 0)
        snprintf(line, sizeof line, "read %s", path);
    else if (!strcmp(name, "download") && rc == 0)
        snprintf(line, sizeof line, "downloaded %s <- %.150s", path, json_get_str(in, "url", ""));
    else if (!strcmp(name, "web_fetch") && rc == 0)
        snprintf(line, sizeof line, "fetched %.200s", json_get_str(in, "url", ""));
    else if (!strncmp(name, "github_", 7) && rc == 0)
        snprintf(line, sizeof line, "%s %.120s%s%.80s", name,
                 json_get_str(in, "query", json_get_str(in, "repo", "")),
                 json_get_str(in, "path", NULL) ? "/" : "", json_get_str(in, "path", ""));
    else if (!strcmp(name, "bash")) {
        const char *cmd = json_get_str(in, "command", ""), *ex = strstr(out, "[exit code ");
        char c[90];
        size_t n = 0;
        while (cmd[n] && cmd[n] != '\n' && n < sizeof c - 4) { c[n] = cmd[n]; n++; }
        c[n] = 0;
        if (cmd[n]) strcat(c, "...");
        if (strstr(out, "[running in the background, pid "))
            snprintf(line, sizeof line, "started `%s` in the background (pid %d)", c,
                     atoi(strstr(out, "[running in the background, pid ") + 32));
        else if (ex) snprintf(line, sizeof line, "ran `%s` -> exit %d", c, atoi(ex + 11));
        else if (strstr(out, "timed out")) snprintf(line, sizeof line, "ran `%s` -> timed out", c);
        else snprintf(line, sizeof line, "ran `%s` -> failed", c);
    }
    if (line[0]) {
        tplan_log(a->tp, line);
        tplan_save(a->tp);
    }
}

static json_value *run_tool(agent_t *a, const json_value *use)
{
    const char *id = json_get_str(use, "id", "");
    const char *name = json_get_str(use, "name", "");
    const json_value *input = json_get(use, "input");
    const tool_def *t;
    buf_t out, sum;
    char reason[512];
    int rc, agreed = 0;
    json_value *res;

    {   /* run(name): one of the plan's agreed commands, started as a shell command */
        static json_value *run_in;
        json_free(run_in);
        run_in = NULL;
        if (!strcmp(name, "run") && a->tp && !a->plan_mode) {
            const char *cn = json_get_str(input, "name", "");
            const char *cmd = tplan_cmd(a->tp, cn);
            if (!cmd) {
                buf_t m;
                int i;
                buf_init(&m);
                buf_printf(&m, "There is no agreed command named '%s'. Available:", cn);
                for (i = 0; i < a->tp->ncmds; i++)
                    buf_printf(&m, " %s (`%s`)", a->tp->cmds[i].name, a->tp->cmds[i].cmd);
                ui_tool_call("run");
                ui_tool_result(buf_str(&m), 1);
                res = tool_result(id, buf_str(&m), 1);
                buf_free(&m);
                return res;
            }
            run_in = json_object();
            json_set(run_in, "command", json_string(cmd));
            input = run_in;
            name = "bash";
            agreed = 1;
        }
    }
    buf_init(&sum);
    if (json_get(input, "id") && json_get(input, "id")->type == JSON_NUMBER)
        buf_printf(&sum, "%s(%d%s%s)", name, (int)json_get_num(input, "id", 0),
                   json_get_str(input, "status", NULL) ? " -> " : "",
                   json_get_str(input, "status", ""));
    else
        tool_summary(name, input, &sum);
    ui_tool_call(buf_str(&sum));
    buf_free(&sum);

    if (strcmp(name, GOAL_TOOL_NAME) == 0) {
        const char *st = json_get_str(input, "status", "");
        const char *summary = json_get_str(input, "summary", "");
        if (!a->goal || a->goal_state != GOAL_ACTIVE) {
            ui_tool_result("no active goal", 1);
            return tool_result(id, "There is no active goal.", 1);
        }
        if (strcmp(st, "done") != 0 && strcmp(st, "blocked") != 0) {
            ui_tool_result("invalid status", 1);
            return tool_result(id, "status must be \"done\" or \"blocked\".", 1);
        }
        a->goal_state = strcmp(st, "done") == 0 ? GOAL_DONE : GOAL_BLOCKED;
        free(a->goal_summary);
        a->goal_summary = xstrdup(summary);
        ui_tool_result(summary, 0);
        return tool_result(id, a->goal_state == GOAL_DONE
                                   ? "Goal marked as done. Give the user a brief final summary."
                                   : "Goal marked as blocked. Explain to the user what you need.",
                           0);
    }

    if (!strcmp(name, "update_step") || !strcmp(name, "add_step") || !strcmp(name, "edit_step") ||
        !strcmp(name, "revise_plan") || !strcmp(name, "confirm_plan") ||
        !strcmp(name, "plan_note") || !strcmp(name, "verify_requirement")) {
        /* tools of older versions (a model may remember them from a saved conversation) */
        if (a->plan_mode) { /* a new plan is being prepared; the old one is set aside */
            const char *m = "Plan mode: you are preparing a NEW plan for the latest request. "
                            "The previous plan is set aside and cannot be changed now. Explore "
                            "with read-only tools, then call create_plan for the new task.";
            ui_tool_result("not available in plan mode", 1);
            return tool_result(id, m, 1);
        }
        {
            const char *m = "Not available: the plan is approved and fixed, and tinycode tracks "
                            "it itself. Do the work of the current step; when it is finished, "
                            "stop and write your report. If only the user can help, call "
                            "ask_user.";
            ui_tool_result("plan is tracked by tinycode", 1);
            return tool_result(id, m, 1);
        }
    }
    if (!strcmp(name, "ask_user")) return run_ask_user(a, id, input);
    if (!strcmp(name, "step_done")) {
        if (!a->in_step) {
            ui_tool_result("no step is running", 1);
            return tool_result(id, "No plan step is running.", 1);
        }
        {
            const char *chk = json_get_str(input, "check", "");
            while (*chk == ' ' || *chk == '\n' || *chk == '\t') chk++;
            if (*chk && !tplan_check_parses(chk)) {
                /* a description where the command belongs: sh could never run it */
                ui_tool_result("check is not a shell command - not reported", 1);
                return tool_result(id, "The 'check' is not a shell command - sh cannot parse "
                                       "it. Call step_done again: put ONE command there that "
                                       "exits 0 when the step is done (e.g. \"make\", "
                                       "\"test -f out.txt\"), or leave 'check' out.", 1);
            }
            free(a->step_check);
            a->step_check = *chk ? xstrdup(chk) : NULL;
        }
        free(a->step_report);
        a->step_report = xstrdup(json_get_str(input, "report", ""));
        a->step_reported = 1;
        ui_tool_result("reported - tinycode checks the step", 0);
        return tool_result(id, "Reported. tinycode checks the step now.", 0);
    }
    a->step_calls++;

    t = tool_find(name);
    if (!t) {
        char msg[256];
        snprintf(msg, sizeof msg, "Unknown tool '%s'.", name);
        ui_tool_result(msg, 1);
        return tool_result(id, msg, 1);
    }
    if (!input || input->type != JSON_OBJECT) {
        ui_tool_result("invalid input", 1);
        return tool_result(id, "Error: tool input must be a JSON object.", 1);
    }
    if (!agreed && !tool_in_groups(name, a->tool_groups)) {
        char m[400];
        snprintf(m, sizeof m, "Tool '%s' is not available in the current plan phase (%s); "
                 "available tool groups: %s. Use those, or finish this step with your report "
                 "- a later phase may offer it.", name, a->groups_phase, a->tool_groups);
        ui_tool_result(m, 1);
        return tool_result(id, m, 1);
    }
    if (a->plan_mode && !t->readonly) {
        const char *m = "Not allowed in plan mode: only read-only tools may be used. Put "
                        "this action into a step of the plan instead - it runs after the user "
                        "approves the plan. (For running, building, git or other operational "
                        "work choose plan type task.) Then call create_plan.";
        ui_tool_result(m, 1);
        return tool_result(id, m, 1);
    }
    if (a->tp && (!strcmp(name, "write_file") || !strcmp(name, "edit_file")) &&
        plan_file_target(a->tp, json_get_str(input, "path", ""))) {
        const char *m = "This file is generated by tinycode from the plan; editing it does not "
                        "change the plan. The approved plan is fixed.";
        ui_tool_result("generated plan file", 1);
        return tool_result(id, m, 1);
    }
    if (strcmp(name, "read_file") == 0 && json_get_str(input, "path", NULL)) {
        char *p = tool_path(json_get_str(input, "path", ""));
        if (!tc_is_dir(p) && image_file_ok(p)) {
            char info[128], err[600], txt[1400];
            json_value *blk = image_block_load(p, info, sizeof info, err, sizeof err), *content;
            free(p);
            if (!blk) {
                ui_tool_result(err, 1);
                return tool_result(id, err, 1);
            }
            snprintf(txt, sizeof txt, "Image %s (%s)", json_get_str(input, "path", ""), info);
            if (a->tp && !a->plan_mode) journal_tool(a, name, input, 0, txt);
            ui_tool_result(txt, 0);
            res = tool_result(id, txt, 0);
            content = json_array();
            json_push(content, blk);
            {
                json_value *tb = json_object();
                json_set(tb, "type", json_string("text"));
                json_set(tb, "text", json_string(txt));
                json_push(content, tb);
            }
            json_set(res, "content", content);
            return res;
        }
        free(p);
    }
    if (!perm_check(&a->perm, name, t->readonly, input, reason, sizeof reason)) {
        ui_tool_result(reason, 1);
        if (a->in_step && can_ask(a) && a->cfg->plan_ask) { /* the user said no: let them talk */
            a->step_pause = 1;
            snprintf(a->pause_why, sizeof a->pause_why, "you did not allow %s", name);
        }
        return tool_result(id, reason, 1);
    }
    buf_init(&out);
    rc = t->run(input, &out);
    if (a->tp && !a->plan_mode) journal_tool(a, name, input, rc, buf_str(&out));
    tool_truncate(&out, tool_result_limit());
    {
        /* a reminder with what was read, once per response, when half of the context is
           used: reading on is what fills it, and a compaction costs minutes */
        profile_t *p = config_active(a->cfg);
        if (rc == 0 && t->readonly && !t->network && p->context_limit > 0 &&
            a->last_context * 2 >= p->context_limit && a->note_turn != a->turns + 1) {
            long long left = (long long)p->context_limit * a->cfg->compact_at / 100 -
                             a->last_context;
            a->note_turn = a->turns + 1;
            buf_printf(&out, "\n[context %d%% full, about %lldk tokens left before it is "
                             "compacted - read only what you still need, then act]",
                       (int)(a->last_context * 100 / p->context_limit),
                       left > 0 ? left / 1000 : 0);
        }
    }
    {
        size_t clean_len;
        char *clean = utf8_sanitize(buf_str(&out), out.len, &clean_len);
        ui_tool_result(clean, rc != 0);
        res = tool_result(id, clean, rc != 0);
        free(clean);
    }
    buf_free(&out);
    return res;
}

/* ---------------- main loop ---------------- */

static int over_threshold(agent_t *a);
static void detect_context(agent_t *a, int loaded_retry);

/* think = auto: think where it pays off (start of a turn, a new plan step, planning,
   analysis/design/review/verification, after a tool error); routine tool rounds run
   without thinking. Not for Anthropic (thinking there needs signed blocks kept). */
static int think_mode(agent_t *a, int turn, int stuck);
int agent_think_first(agent_t *a) { return think_mode(a, 0, 0); }

static int think_mode(agent_t *a, int turn, int stuck)
{
    profile_t *p = config_active(a->cfg);
    if (!p->think[0] || !strcmp(p->think, "model") || strstr(p->base_url, "anthropic.com"))
        return LLM_THINK_DEFAULT;
    if (!strcmp(p->think, "on")) return LLM_THINK_ON;
    if (!strcmp(p->think, "off")) return LLM_THINK_OFF;
    {
        step_t *cur = a->tp && tplan_is_open(a->tp) ? tplan_current(a->tp) : NULL;
        const phase_t *ph = cur ? tplan_step_phase(a->tp, cur) : NULL;
        int new_step = cur && cur->id != a->think_step;
        int want = LLM_THINK_OFF;
        if (cur) a->think_step = cur->id;
        if (stuck) /* looping or cut off: act, do not deliberate */
            return a->think_last = LLM_THINK_OFF;
        if (turn == 0 || a->plan_mode || a->tool_err || new_step) want = LLM_THINK_ON;
        if (ph && (ph->doc[0] || ph->readcode || ph->review || ph->verify))
            want = LLM_THINK_ON;
        return a->think_last = want;
    }
}

/* Output limit for command results: ~15% of the context (bytes ~ 4 x tokens). */
static void set_output_limit(agent_t *a)
{
    profile_t *p = config_active(a->cfg);
    long lim = p->context_limit > 0 ? p->context_limit * 4 * 15 / 100 : 30000;
    if (lim > 30000) lim = 30000;
    if (lim < 6000) lim = 6000;
    tool_set_output_limit((size_t)lim);
    tool_set_context(p->context_limit);
    {   /* a code review without a diff reads the changed files whole, not as outlines */
        step_t *cur = a->tp && tplan_is_open(a->tp) && !a->plan_mode ? tplan_current(a->tp) : NULL;
        const phase_t *ph = cur ? tplan_step_phase(a->tp, cur) : NULL;
        tool_set_outline(!(ph && ph->readcode) || tplan_review_has_diff(a->tp, cur));
    }
}

/* ---- history: what the conversation no longer needs ---- */

#define TIDY_MARK "[tinycode: "

typedef struct {
    json_value *use, *res; /* the tool_use block and its tool_result */
    const char *name;
    char *path;            /* resolved path of read_file / write_file / edit_file */
} hcall_t;

static size_t tidy_result(json_value *res, const char *note)
{
    json_value *c = json_get(res, "content");
    size_t was;
    if (!c || c->type != JSON_STRING || c->u.str.len < 300 ||
        !strncmp(c->u.str.s, TIDY_MARK, sizeof TIDY_MARK - 1)) return 0;
    was = c->u.str.len;
    json_set(res, "content", json_string(note));
    return was;
}

/* the lines a read asked for; 0 when it is not a plain range (whole file, a definition) */
static int read_range(const json_value *in, double *from, double *to)
{
    if (json_get(in, "symbol") || (!json_get(in, "offset") && !json_get(in, "limit")))
        return 0;
    *from = json_get_num(in, "offset", 1);
    *to = *from + json_get_num(in, "limit", (double)tool_read_lines());
    return 1;
}

/* Drops from the history what is on disk or further down anyway: the content of files
   already written, reads of a file that changed or was read again since, and the output
   of a command that was run again. The model works from the newest state and the context
   fills more slowly. */
static hcall_t *history_calls(agent_t *a, size_t *count)
{
    hcall_t *c = NULL;
    size_t n = 0, cap = 0, i;
    json_value *m, *b;
    for (m = a->messages->u.kids.head; m; m = m->next) {
        json_value *content = json_get(m, "content");
        const char *role = json_get_str(m, "role", "");
        if (!content || content->type != JSON_ARRAY) continue;
        for (b = content->u.kids.head; b; b = b->next) {
            const char *type = json_get_str(b, "type", "");
            if (!strcmp(role, "assistant") && !strcmp(type, "tool_use")) {
                const char *p;
                if (n == cap) {
                    hcall_t *nc = realloc(c, (cap = cap ? cap * 2 : 64) * sizeof *c);
                    if (!nc) { cap = n; goto done; }
                    c = nc;
                }
                memset(&c[n], 0, sizeof c[n]);
                c[n].use = b;
                c[n].name = json_get_str(b, "name", "");
                p = json_get_str(json_get(b, "input"), "path", NULL);
                if (p && (!strcmp(c[n].name, "read_file") || !strcmp(c[n].name, "write_file") ||
                          !strcmp(c[n].name, "edit_file")))
                    c[n].path = tool_path(p);
                n++;
            } else if (!strcmp(role, "user") && !strcmp(type, "tool_result")) {
                const char *id = json_get_str(b, "tool_use_id", "");
                for (i = n; i-- > 0;)
                    if (!c[i].res && !strcmp(json_get_str(c[i].use, "id", ""), id)) {
                        c[i].res = b;
                        break;
                    }
            }
        }
    }
done:
    *count = n;
    return c;
}

static void history_calls_free(hcall_t *c, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) free(c[i].path);
    free(c);
}

static size_t history_tidy(agent_t *a)
{
    size_t n = 0, i, j, saved = 0;
    hcall_t *c = history_calls(a, &n);
    for (i = 0; i < n; i++) {
        json_value *in = json_get(c[i].use, "input");
        int err;
        if (!c[i].res) continue;
        err = json_get_bool(c[i].res, "is_error", 0);
        if (!strcmp(c[i].name, "write_file") && !err) {
            json_value *body = json_get(in, "content");
            if (body && body->type == JSON_STRING && body->u.str.len > 400 &&
                strncmp(body->u.str.s, TIDY_MARK, sizeof TIDY_MARK - 1)) {
                char note[200];
                snprintf(note, sizeof note, TIDY_MARK "%lu bytes were written to the file; "
                         "this copy was dropped from the conversation - read the file to "
                         "see it]", (unsigned long)body->u.str.len);
                saved += body->u.str.len;
                json_set(in, "content", json_string(note));
            }
        } else if (!strcmp(c[i].name, "edit_file") && !err && c[i].path) {
            /* the new text is in the file and the old one is gone: once the model has
               moved on, the two copies in the call only fill the context */
            int later = i + 6 < n;
            for (j = i + 1; !later && j < n; j++)
                later = c[j].res && c[j].path && !strcmp(c[j].path, c[i].path);
            if (later) {
                static const char *keys[] = {"old_string", "new_string"};
                int k;
                for (k = 0; k < 2; k++) {
                    json_value *v = json_get(in, keys[k]);
                    if (v && v->type == JSON_STRING && v->u.str.len > 400 &&
                        strncmp(v->u.str.s, TIDY_MARK, sizeof TIDY_MARK - 1)) {
                        saved += v->u.str.len;
                        json_set(in, keys[k], json_string(TIDY_MARK "the text of this "
                                 "finished edit was dropped from the conversation - the "
                                 "file has the result]"));
                    }
                }
            }
        } else if (!strcmp(c[i].name, "read_file") && !err && c[i].path) {
            double off = json_get_num(in, "offset", 1), lim = json_get_num(in, "limit", 0);
            double from = 0, to = 0, jfrom, jto;
            int ranged = read_range(in, &from, &to);
            for (j = i + 1; j < n; j++) {
                json_value *jin = json_get(c[j].use, "input");
                if (!c[j].res || !c[j].path || json_get_bool(c[j].res, "is_error", 0) ||
                    strcmp(c[j].path, c[i].path)) continue;
                if (strcmp(c[j].name, "read_file")) {
                    saved += tidy_result(c[i].res, TIDY_MARK "the file was changed after this "
                                         "read, so the old text was dropped - read the file "
                                         "again if you need it]");
                    break;
                }
                if (ranged && read_range(jin, &jfrom, &jto) && jfrom <= from && jto >= to) {
                    saved += tidy_result(c[i].res, TIDY_MARK "these lines are part of a "
                                         "newer read of the file below]");
                    break;
                }
                if (json_get_num(jin, "offset", 1) == off && json_get_num(jin, "limit", 0) == lim &&
                    !strcmp(json_get_str(jin, "symbol", ""), json_get_str(in, "symbol", ""))) {
                    saved += tidy_result(c[i].res, TIDY_MARK "the same part of the file was "
                                         "read again later - see the newer read below]");
                    break;
                }
            }
        } else if (!strcmp(c[i].name, "bash")) {
            const char *cmd = json_get_str(in, "command", NULL);
            for (j = i + 1; cmd && j < n; j++)
                if (c[j].res && !strcmp(c[j].name, "bash") &&
                    !strcmp(json_get_str(json_get(c[j].use, "input"), "command", ""), cmd)) {
                    saved += tidy_result(c[i].res, TIDY_MARK "the same command was run again "
                                         "later - its newer output is below]");
                    break;
                }
        }
    }
    history_calls_free(c, n);
    return saved;
}

/* After a compaction the summary tells what happened but holds no text of the files.
   Give back the places the model worked on last, as they are on disk now, so that it
   does not start by reading them again. */
static void working_places(agent_t *a, buf_t *out)
{
    profile_t *p = config_active(a->cfg);
    size_t n = 0, i, cap, taken = 0;
    hcall_t *c = history_calls(a, &n);
    struct { const char *path; long from, to; } got[5];
    cap = p->context_limit > 0 ? (size_t)p->context_limit * 3 / 10 : 12000;
    if (cap < 4000) cap = 4000;
    if (cap > 40000) cap = 40000;
    for (i = n; i-- > 0 && taken < 5 && out->len < cap;) {
        json_value *in = json_get(c[i].use, "input"), *q;
        const char *sym = NULL;
        long from = 0, to = 0;
        size_t k;
        buf_t text;
        if (!c[i].res || !c[i].path || json_get_bool(c[i].res, "is_error", 0)) continue;
        if (!strcmp(c[i].name, "edit_file")) {
            const char *r = json_get_str(c[i].res, "content", ""), *l = strstr(r, " now; lines ");
            if (!l || sscanf(l + 12, "%ld-%ld", &from, &to) != 2) continue;
            from = from > 20 ? from - 20 : 1;
            to += 20;
        } else if (!strcmp(c[i].name, "read_file")) {
            double f, t;
            sym = json_get_str(in, "symbol", NULL);
            if (!sym) {
                if (!read_range(in, &f, &t)) continue;
                from = (long)f;
                to = (long)t - 1;
            }
        } else {
            continue;
        }
        if (to - from > 150) to = from + 150;
        for (k = 0; k < taken; k++) /* already given by a newer call */
            if (!strcmp(got[k].path, c[i].path) && (sym || (from <= got[k].to && to >= got[k].from)))
                break;
        if (k < taken) continue;
        q = json_object();
        json_set(q, "path", json_string(c[i].path));
        if (sym) {
            json_set(q, "symbol", json_string(sym));
        } else {
            json_set(q, "offset", json_number((double)from));
            json_set(q, "limit", json_number((double)(to - from + 1)));
        }
        buf_init(&text);
        if (tool_read_file(q, &text) == 0 && text.len && out->len + text.len <= cap + 2000) {
            if (!out->len)
                buf_puts(out, "\n\n[tinycode] The places you worked on last, as the files are "
                              "now. Work from them - do not read these lines again:\n");
            buf_printf(out, "\n--- %s", json_get_str(in, "path", c[i].path));
            if (!sym) buf_printf(out, ", lines %ld-%ld", from, to);
            buf_printf(out, " ---\n%s\n", buf_str(&text));
            got[taken].path = c[i].path;
            got[taken].from = sym ? 0 : from;
            got[taken].to = sym ? 0 : to;
            taken++;
        }
        buf_free(&text);
        json_free(q);
    }
    history_calls_free(c, n);
}

static void fmt_tokens(char *out, size_t n, long long t);
static double gen_rate(long long out, long long ms);

void agent_record_speed(agent_t *a, const llm_result *res)
{
    long long in = res->usage.input + res->usage.cache_read + res->usage.cache_write;
    double pct = res->prefix_pct < 0 ? 0 : res->prefix_pct;
    /* tokens the server has to process if its cache works: the changed tail */
    double est_new = (double)in * (100.0 - pct) / 100.0 + 30;
    a->st_reqs++;
    a->last_lost = 0;
    if (res->usage.cache_read == 0 && res->usage.cache_write == 0 && res->ttft_ms > 0) {
        if (est_new >= 1500) {
            double rate = est_new * 1000.0 / (double)res->ttft_ms;
            if (rate > a->st_rate) a->st_rate = rate;
        }
        /* stable prompt but the prefill took as long as recomputing most of it:
           the server lost its cache (model unloaded after keep_alive, other client,
           or the model cannot reuse it) */
        if (!res->full_prefill && res->prefix_pct >= 80 && a->st_rate > 0 &&
            res->ttft_ms > 2000 &&
            (double)res->ttft_ms > 3.0 * (est_new * 1000.0 / a->st_rate + 500.0) &&
            (double)res->ttft_ms * a->st_rate / 1000.0 > (double)in * 0.5) {
            a->last_lost = 1;
            a->st_lost++;
        }
    }
    a->last_in = in;
    a->st_prefill_ms += res->ttft_ms;
    if (res->ttft_ms > a->st_max_prefill_ms) a->st_max_prefill_ms = res->ttft_ms;
    if (res->total_ms > res->ttft_ms) a->st_gen_ms += res->total_ms - res->ttft_ms;
    a->st_out += res->usage.output;
    if (res->full_prefill) a->st_full++;
    a->last_prefill_ms = res->ttft_ms;
    a->last_total_ms = res->total_ms;
    a->last_out = res->usage.output;
    a->last_prefix_pct = res->prefix_pct;
    a->last_full = res->full_prefill;
    tc_strlcpy(a->last_prefix, res->prefix, sizeof a->last_prefix);
    {   /* one line per request: what the server could take from its cache and what the
           prefill really cost */
        char tok[32], fresh[32], gen[48] = "";
        fmt_tokens(tok, sizeof tok, in);
        fmt_tokens(fresh, sizeof fresh, (long long)est_new);
        if (res->total_ms > res->ttft_ms && res->usage.output > 0)
            snprintf(gen, sizeof gen, ", %.0f tok/s",
                     gen_rate(res->usage.output, res->total_ms - res->ttft_ms));
        if (res->usage.cache_read || res->usage.cache_write) {
            char rd[32], wr[32];
            fmt_tokens(rd, sizeof rd, res->usage.cache_read);
            fmt_tokens(wr, sizeof wr, res->usage.cache_write);
            ui_info("[request %s tok: cache read %s, written %s%s - first token after "
                    "%.1fs%s]", tok, rd, wr,
                    strstr(res->prefix, "thinking switched") ? ", thinking switched" : "",
                    (double)res->ttft_ms / 1000.0, gen);
        } else if (res->full_prefill) {
            ui_info("[request %s tok: nothing to reuse (%s) - prefill %.1fs%s]", tok,
                    res->prefix, (double)res->ttft_ms / 1000.0, gen);
        } else if (res->prefix_pct < 0) {
            ui_info("[request %s tok: first request - prefill %.1fs%s]", tok,
                    (double)res->ttft_ms / 1000.0, gen);
        } else {
            ui_info("[request %s tok: same prefix %.0f%%, ~%s new%s - prefill %.1fs%s%s]", tok,
                    res->prefix_pct, fresh,
                    strstr(res->prefix, "thinking switched") ? ", thinking switched" : "",
                    (double)res->ttft_ms / 1000.0, gen,
                    a->last_lost ? " - CACHE LOST: the server took as long as for the "
                                   "whole context" : "");
        }
    }
}

static double gen_rate(long long out, long long ms)
{
    return ms > 0 ? (double)out * 1000.0 / (double)ms : 0.0;
}

/* run_loop results besides 0 (the model stopped), LLM_EINTR and -1 (error) */
enum { RL_BUDGET = 2, RL_PAUSE = 3 };

static int run_loop(agent_t *a)
{
    int turn, loops = 0, cutoffs = 0, idle = 0, same = 0, silent = 0, pauses = 0;
    unsigned long long last_sig = 0;
    profile_t *p = config_active(a->cfg);
    /* max_turns limits tool rounds WITHOUT progress (no file change, no successful
       command, no plan update); a hard cap of 10x guards against endless churn */
    for (turn = 0;; turn++) {
        if (a->cfg->max_turns > 0 &&
            (idle >= a->cfg->max_turns || turn >= a->cfg->max_turns * 10)) {
            if (idle >= a->cfg->max_turns)
                ui_info("[no progress in %d tool rounds (no file changes, successful "
                        "commands or plan updates) - stopped; send a message to continue]",
                        idle);
            else
                ui_info("[stopped after %d tool rounds; send a message to continue]", turn);
            return a->in_step ? RL_BUDGET : 0;
        }
        llm_request req;
        llm_result res;
        json_value *msg, *blk, *results;
        char *system, *status;
        int rc, ntools = 0, interrupted = 0, hit_limit;

        int progressed, fresh_calls = 0;
        agent_update_tools(a); /* plan phase may have changed the tool groups */
        set_output_limit(a);
        {   /* dropping something changes the prompt from that place on and the server
               computes the rest again: do it in batches, not after every edit */
            profile_t *ap = config_active(a->cfg);
            long long lim = ap->context_limit;
            if (lim <= 0 || (a->last_context * 100 >= lim * a->cfg->compact_at * 3 / 4 &&
                             a->last_context >= a->tidied_ctx + lim / 10)) {
                size_t saved = history_tidy(a);
                a->tidied_ctx = a->last_context - (long long)(saved / 4);
            }
        }
        system = agent_system_prompt(a);
        attach_status(a);
        status = NULL;
        memset(&req, 0, sizeof req);
        req.system = system;
        agent_update_tools(a); /* the profile may have changed (/profile, /model) */
        req.tools = a->tools;
        req.messages = a->messages;
        req.tail_note = status;
        req.think = think_mode(a, turn, loops > 0 || cutoffs > 0);
        rc = llm_send(p, &req, &CALLBACKS, a, &res, a->cfg->timeout_ms);
        free(system);
        free(status);
        ui_end_response();
        a->turns++;
        if (rc == LLM_EINTR) {
            ui_info("[interrupted]");
            llm_result_free(&res);
            return LLM_EINTR;
        }
        if (rc == LLM_ELOOP) {
            llm_result_free(&res);
            if (++loops > 2) {
                ui_error("the model keeps repeating itself; stopped. Try rephrasing, "
                         "/clear, or another model.");
                return -1;
            }
            ui_info("[the model got stuck repeating itself - stopped it and asked it to act]");
            append_user_text(a, a->plan_mode
                ? "Your previous response was cut off because you kept repeating the same "
                  "reasoning. Stop deliberating. You are in plan mode: if the plan is ready "
                  "or the user approved it, call create_plan right now with the complete "
                  "plan; otherwise take the next concrete read-only step."
                : "Your previous response was cut off because you kept repeating the same "
                  "reasoning. Stop deliberating and take the next concrete action now "
                  "(call a tool or give your final answer).");
            turn--;
            continue;
        }
        if (rc != 0) {
            ui_error("%s", res.error);
            llm_result_free(&res);
            return -1;
        }
        agent_add_usage(a, &res.usage);
        agent_record_speed(a, &res);
        if (p->detect_context && !p->context_set && strcmp(p->context_source, "server") != 0) {
            p->detected_for[0] = 0;
            detect_context(a, 1); /* the model is loaded now: /api/ps knows the size */
        }
        if (json_count(res.content) == 0) {
            json_value *t = json_object();
            json_set(t, "type", json_string("text"));
            json_set(t, "text", json_string("(no response)"));
            json_push(res.content, t);
        }
        msg = json_object();
        json_set(msg, "role", json_string("assistant"));
        json_set(msg, "content", res.content);
        res.content = NULL;
        json_push(a->messages, msg);

        hit_limit = strcmp(res.stop_reason, "max_tokens") == 0;
        if (hit_limit)
            ui_info("[response cut off at the output limit (max_tokens %d)]",
                    p->max_tokens ? p->max_tokens : 8192);

        results = json_array();
        progressed = 0;
        a->tool_err = 0;
        a->write_err = 0;
        for (blk = json_get(msg, "content")->u.kids.head; blk; blk = blk->next) {
            if (strcmp(json_get_str(blk, "type", ""), "tool_use") != 0) continue;
            ntools++;
            if (json_get(blk, "__truncated")) {
                const char *m =
                    "This tool call was cut off by the output limit (max_tokens): its input "
                    "was incomplete JSON, so it was NOT executed. Use smaller calls: write a "
                    "big file in parts (write_file with the first part, then write_file with "
                    "append=true for the rest) and keep reasoning short.";
                json_remove(blk, "__truncated");
                ui_tool_result("cut off by max_tokens - not executed", 1);
                json_push(results, tool_result(json_get_str(blk, "id", ""), m, 1));
                continue;
            }
            if (tc_interrupted || interrupted) {
                interrupted = 1;
                json_push(results, tool_result(json_get_str(blk, "id", ""),
                                               "Interrupted by user before running.", 1));
                continue;
            }
            json_push(results, run_tool(a, blk));
            {
                const char *tname = json_get_str(blk, "name", "");
                const tool_def *td = tool_find(tname);
                int err = json_get_bool(json_last(results), "is_error", 0);
                char *in = json_to_string(json_get(blk, "input"));
                unsigned long long h = 1469598103934665603ULL; /* FNV-1a of name+input */
                const char *c;
                if (err) a->tool_err = 1;
                if (err && td && !td->readonly && !td->network &&
                    (!strcmp(tname, "edit_file") || !strcmp(tname, "write_file")))
                    a->write_err = 1;
                /* progress: a successful change (write, edit, command, download) or a
                   successful plan/goal tool call */
                else if (!td || !td->readonly) progressed = 1;
                for (c = tname; *c; c++) h = (h ^ (unsigned char)*c) * 1099511628211ULL;
                h = (h ^ 1) * 1099511628211ULL;
                for (c = in ? in : ""; *c; c++) h = (h ^ (unsigned char)*c) * 1099511628211ULL;
                free(in);
                if (h == last_sig) {
                    same++;
                } else {
                    same = 0;
                    last_sig = h;
                }
                if (a->in_step) {
                    /* a plan step: has this exact call been made already since the last
                       file change? Then it brings nothing new. */
                    int k, seen = 0;
                    same = 0;
                    if (!err && (!strcmp(tname, "write_file") || !strcmp(tname, "edit_file")))
                        a->nseen = 0;
                    for (k = 0; k < a->nseen; k++)
                        if (a->seen[k] == h) seen = 1;
                    if (!seen) {
                        fresh_calls++;
                        a->seen[a->nseen % 64] = h;
                        if (a->nseen < 64) a->nseen++;
                    }
                } else if (same >= 2) { /* third identical call in a row */
                    json_value *tb = json_object();
                    char m[300];
                    snprintf(m, sizeof m, "<reminder>You called %s with identical input %d "
                             "times in a row; the result will not change. Do something "
                             "different: read the error, change the approach, or ask the "
                             "user.</reminder>", tname, same + 1);
                    json_set(tb, "type", json_string("text"));
                    json_set(tb, "text", json_string(m));
                    json_push(results, tb);
                    ui_info("[repeated %s call %d times - told the model to change approach]",
                            tname, same + 1);
                    progressed = 0;
                }
            }
            if (tc_interrupted) interrupted = 1;
        }
        if (same >= 5) {
            append_user_blocks(a, results); /* every tool_use keeps its tool_result */
            ui_error("the model repeats the same %s call; stopped. Send a message to "
                     "continue.", json_get_str(json_last(json_get(msg, "content")), "name", "tool"));
            return -1;
        }
        idle = progressed ? 0 : idle + 1;
        if (ntools == 0) {
            int said = 0;
            const json_value *b;
            json_free(results);
            /* a server tool (web search) paused a long turn: the same conversation is sent
               again as it is and the API resumes where it stopped */
            if (!strcmp(res.stop_reason, "pause_turn") && ++pauses <= 8) continue;
            for (b = json_get(msg, "content")->u.kids.head; b; b = b->next) {
                const char *tx = json_get_str(b, "text", "");
                if (strcmp(json_get_str(b, "type", ""), "text") != 0 ||
                    !strcmp(tx, "(no response)"))
                    continue;
                for (; *tx; tx++)
                    if (*tx != ' ' && *tx != '\n' && *tx != '\t' && *tx != '\r') said = 1;
            }
            /* small models sometimes end the response after thinking only: no text, no
               tool call ("first I'll look at the files" - and stop). Push them on. */
            if (!said && !hit_limit && ++silent <= 2) {
                ui_info("[the model stopped without answering or acting - asking it to "
                        "continue]");
                append_user_text(a, a->plan_mode
                    ? "You stopped after thinking, without calling a tool or writing an "
                      "answer. If you meant to act, do it now (the next read-only tool, or "
                      "create_plan when you have enough information). If you are finished, "
                      "write your short answer to the user. Never assume the user approved "
                      "a plan."
                    : "You stopped after thinking, without calling a tool or writing an "
                      "answer. If you meant to act, call the tool now; if you are finished, "
                      "write your short answer to the user.");
                continue;
            }
            if (hit_limit && ++cutoffs <= 3) {
                ui_info("[asking the model to continue in smaller steps]");
                append_user_text(a,
                    "Your response was cut off by the output limit (max_tokens) before you "
                    "called a tool, so nothing was saved. Do not write code or file contents "
                    "in your reasoning or reply. Put code directly into write_file / edit_file; "
                    "split big files into parts (write_file, then write_file with append=true). "
                    "Continue now with the next tool call.");
                continue;
            }
            return 0;
        }
        append_user_blocks(a, results);
        if (interrupted) {
            ui_info("[interrupted]");
            return LLM_EINTR;
        }
        if (a->approved_reset) return 0; /* plan approved: the executor takes over */
        if (a->step_pause) return RL_PAUSE;
        if (a->in_step && ntools > 0) {
            /* two responses in a row that only repeat earlier calls: the model has nothing
               new to do - stop the work and let the executor ask whether the step is
               finished */
            a->stale_rounds = fresh_calls ? 0 : a->stale_rounds + 1;
            if (a->stale_rounds >= 2 && !a->step_reported) {
                ui_info("[the model only repeats calls it already made - checking whether "
                        "the step is finished]");
                a->step_reported = 1;
                a->step_stalled = 1;
                a->stale_rounds = 0;
            }
        }
        if (a->in_step && a->step_reported) return 0; /* step_done, or nothing new to do */
        if (a->in_step && a->cfg->step_budget > 0 && a->step_calls >= a->cfg->step_budget)
            return RL_BUDGET;
        if (over_threshold(a) && a->write_err && !a->compact_held &&
            a->last_context * 100 < (long long)p->context_limit * 92) {
            /* the text of a change that failed is in the conversation only: a compaction now
               would lose it, so the model repeats the change first */
            a->compact_held = 1;
            ui_info("[context %lld / %ld tokens reached %d%% - the last change failed: it is "
                    "repeated first, the compaction comes after it]", a->last_context,
                    p->context_limit, a->cfg->compact_at);
        } else if (over_threshold(a)) {
            size_t saved = history_tidy(a);
            a->compact_held = 0;
            long long est = a->last_context - (long long)(saved / 4);
            if (saved && est * 100 < (long long)p->context_limit * a->cfg->compact_at * 9 / 10) {
                ui_info("[context %lld / %ld tokens reached %d%% - dropped reads and outputs "
                        "that are out of date (~%lld tokens), no compaction needed]",
                        a->last_context, p->context_limit, a->cfg->compact_at,
                        (long long)(saved / 4));
                a->last_context = est;
                a->tidied_ctx = est;
            } else {
                ui_info("[context %lld / %ld tokens reached %d%% - compacting before "
                        "continuing]", a->last_context, p->context_limit, a->cfg->compact_at);
                if (agent_compact(a, "The task is still in progress: describe exactly what "
                                     "remains to be done so work can continue.") == 0)
                    append_user_text(a, "Continue the task from where you left off.");
            }
        }
        if (a->goal_state == GOAL_DONE || a->goal_state == GOAL_BLOCKED) {
            /* let the model write its final words, then stop */
            continue;
        }
    }
}

static int over_threshold(agent_t *a)
{
    profile_t *p = config_active(a->cfg);
    return p->context_limit > 0 &&
           a->last_context * 100 >= (long long)p->context_limit * a->cfg->compact_at;
}

static void maybe_autocompact(agent_t *a)
{
    profile_t *p = config_active(a->cfg);
    if (over_threshold(a) && json_count(a->messages) >= 2) {
        ui_info("[context %lld / %ld tokens reached %d%% - compacting]", a->last_context,
                p->context_limit, a->cfg->compact_at);
        agent_compact(a, NULL);
    }
}

static long long parse_num_after(const char *s, const char *key)
{
    const char *p = strstr(s, key);
    if (!p) return 0;
    p += strlen(key);
    while (*p == ' ' || *p == '\t' || *p == ':' || *p == '"') p++;
    return atoll(p);
}

void agent_detect_context(agent_t *a)
{
    detect_context(a, 0);
}

static void detect_context(agent_t *a, int loaded_retry)
{
    profile_t *p = config_active(a->cfg);
    char url[700], err[256], perr[64];
    const char *hdrs[] = {"Content-Type: application/json", NULL};
    http_response resp;
    json_value *j, *m;
    long long n = 0;

    if (p->context_set || !p->detect_context || strcmp(p->detected_for, p->model) == 0) return;
    tc_strlcpy(p->detected_for, p->model, sizeof p->detected_for);

    /* 1. a loaded model reports the context it actually runs with */
    snprintf(url, sizeof url, "%s/api/ps", p->base_url);
    http_response_init(&resp);
    if (http_request("GET", url, hdrs, NULL, 0, NULL, NULL, &resp, 10000, err, sizeof err) == 0 &&
        resp.status == 200 && (j = json_parse(buf_str(&resp.body), resp.body.len, perr, sizeof perr))) {
        for (m = json_get(j, "models") ? json_get(j, "models")->u.kids.head : NULL; m; m = m->next)
            if (strcmp(json_get_str(m, "name", ""), p->model) == 0 ||
                strcmp(json_get_str(m, "model", ""), p->model) == 0)
                n = (long long)json_get_num(m, "context_length", 0);
        json_free(j);
    }
    http_response_free(&resp);

    /* 2. otherwise num_ctx from the model parameters, then the model maximum */
    if (n <= 0) {
        buf_t req;
        snprintf(url, sizeof url, "%s/api/show", p->base_url);
        buf_init(&req);
        buf_puts(&req, "{\"model\":");
        json_write_string(&req, p->model, strlen(p->model));
        buf_putc(&req, '}');
        http_response_init(&resp);
        if (http_request("POST", url, hdrs, req.p, req.len, NULL, NULL, &resp, 10000, err,
                         sizeof err) == 0 && resp.status == 200 &&
            (j = json_parse(buf_str(&resp.body), resp.body.len, perr, sizeof perr))) {
            n = parse_num_after(json_get_str(j, "parameters", ""), "num_ctx");
            if (n <= 0 && !loaded_retry) {
                /* runtime size unknown until the model is loaded: keep the default and
                   ask /api/ps again after the first response */
                p->detected_for[0] = 0;
                json_free(j);
                http_response_free(&resp);
                buf_free(&req);
                return;
            }
            if (n <= 0) {
                json_value *mi = json_get(j, "model_info"), *k;
                for (k = mi ? mi->u.kids.head : NULL; k; k = k->next) {
                    size_t kl = k->key ? strlen(k->key) : 0;
                    if (kl >= 14 && strcmp(k->key + kl - 14, "context_length") == 0 &&
                        k->type == JSON_NUMBER)
                        n = (long long)k->u.n;
                }
            }
            json_free(j);
        }
        http_response_free(&resp);
        buf_free(&req);
    }
    if (n > 0) {
        p->context_limit = (long)n;
        tc_strlcpy(p->context_source, "server", sizeof p->context_source);
    }
}

static void fmt_tokens(char *out, size_t n, long long t)
{
    if (t >= 1000000) snprintf(out, n, "%.1fM", t / 1e6);
    else if (t >= 10000) snprintf(out, n, "%.0fk", t / 1e3);
    else if (t >= 1000) snprintf(out, n, "%.1fk", t / 1e3);
    else snprintf(out, n, "%lld", t);
}

void agent_print_context(agent_t *a, int detailed)
{
    profile_t *p = config_active(a->cfg);
    char used[32], lim[32];
    int pct = p->context_limit > 0 ? (int)(a->last_context * 100 / p->context_limit) : 0;
    const char *col = pct >= a->cfg->compact_at ? c_red() : pct >= a->cfg->compact_at * 3 / 4
                      ? c_yellow() : c_dim();
    fmt_tokens(used, sizeof used, a->last_context);
    fmt_tokens(lim, sizeof lim, p->context_limit);
    if (!detailed) {
        int i, bar = pct / 10;
        char b[16];
        for (i = 0; i < 10; i++) b[i] = i < bar ? '#' : '.';
        b[10] = 0;
        printf("%s[%s] context %s / %s (%d%%) - auto-compact at %d%%%s", col, b, used, lim,
               pct, a->cfg->compact_at, c_reset());
        if (a->st_reqs) {
            printf("%s | prefill %.1fs", a->last_full ? c_yellow() : c_dim(),
                   (double)a->last_prefill_ms / 1000.0);
            if (a->last_full) printf(" (%s)", a->last_prefix);
            else if (a->last_lost)
                printf("%s - CACHE LOST: the server recomputed the whole context (~%lld tok)",
                       c_yellow(), a->last_in);
            else if (a->last_prefix_pct >= 0) printf(", same prefix %.0f%%", a->last_prefix_pct);
            if (a->last_total_ms > a->last_prefill_ms && a->last_out > 0)
                printf(", %.0f tok/s", gen_rate(a->last_out, a->last_total_ms - a->last_prefill_ms));
            printf("%s", c_reset());
        }
        if (a->tp) {
            step_t *cur = tplan_current(a->tp);
            printf("%s | plan %d/%d%s%s%s", c_dim(), tplan_done_count(a->tp), a->tp->n,
                   cur ? ": " : " complete", cur ? cur->title : "", c_reset());
        }
        printf("\n");
        return;
    }
    {
        char *sys = agent_system_prompt(a), *tools = json_to_string(a->tools);
        char *status = agent_plan_status(a);
        char *hist = json_to_string(a->messages);
        char t1[32], t2[32], t3[32];
        int images = 0;
        const char *q = hist;
        while ((q = strstr(q, "\"type\":\"image\"")) != NULL) { images++; q++; }
        fmt_tokens(t1, sizeof t1,
                   (long long)(strlen(sys) + (status ? strlen(status) : 0)) / 4);
        fmt_tokens(t2, sizeof t2, (long long)strlen(tools) / 4);
        fmt_tokens(t3, sizeof t3, (long long)strlen(hist) / 4);
        printf("model:        %s (profile %s)\n", p->model, p->name);
        printf("context size: %s tokens (%s)\n", lim, p->context_source);
        printf("%sused:         %s tokens (%d%%) in the last request%s\n", col, used, pct, c_reset());
        printf("auto-compact: at %d%% (compact_at)\n", a->cfg->compact_at);
        printf("estimate:     system prompt ~%s, tools ~%s, history ~%s (%lu messages",
               t1, t2, t3, (unsigned long)json_count(a->messages));
        if (images) printf(", %d image%s", images, images > 1 ? "s" : "");
        printf(")\n");
        if (a->st_reqs) {
            printf("%sprefill:      last %.1fs, average %.1fs, max %.1fs (time to the first "
                   "token)%s\n", a->last_full || a->last_lost ? c_yellow() : "",
                   (double)a->last_prefill_ms / 1000.0,
                   (double)a->st_prefill_ms / 1000.0 / (double)a->st_reqs,
                   (double)a->st_max_prefill_ms / 1000.0,
                   a->last_full || a->last_lost ? c_reset() : "");
            if (a->st_rate > 0)
                printf("              prefill speed up to %.0f tok/s (measured)\n", a->st_rate);
            printf("generation:   last %.0f tok/s, average %.0f tok/s\n",
                   gen_rate(a->last_out, a->last_total_ms - a->last_prefill_ms),
                   gen_rate(a->st_out, a->st_gen_ms));
            if (a->last_prefix_pct >= 0)
                printf("prompt cache: last request same prefix %.1f%% - %s\n",
                       a->last_prefix_pct, a->last_prefix);
            else
                printf("prompt cache: %s\n", a->last_prefix);
            printf("              full prefills (system prompt or tools changed): %d of %lld "
                   "requests\n", a->st_full, a->st_reqs);
            printf("%s              server cache lost (prompt unchanged, yet recomputed): %d%s%s\n",
                   a->st_lost ? c_yellow() : "", a->st_lost,
                   a->st_lost ? " - model unloaded (OLLAMA_KEEP_ALIVE), another client, or "
                                "the model cannot reuse its cache" : "",
                   a->st_lost ? c_reset() : "");
        }
        free(sys);
        free(status);
        free(tools);
        free(hist);
    }
}

static int is_approval(const char *text)
{
    static const char *const words[] = {
        "ano", "jo", "yes", "y", "ok", "okay", "go", "a", "j", "schvaluji", "souhlas",
        "souhlasim", "souhlas\xc3\xadm", "proved", "prove\xc4\x8f", "do it", "approve",
        "approved", "lgtm", NULL};
    char t[64];
    size_t n = 0;
    int i;
    while (*text == ' ' || *text == '\t' || *text == '\n') text++;
    while (*text && n < sizeof t - 1) {
        char c = *text++;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        t[n++] = c;
    }
    while (n && strchr(" \t\n.!,", t[n - 1])) n--;
    t[n] = 0;
    for (i = 0; words[i]; i++)
        if (strcmp(t, words[i]) == 0) return 1;
    return 0;
}

/* ---------------- plan executor ----------------
   tinycode owns the plan: it gives the model one step at a time (a conversation of its
   own), limits the work on it (step_budget), runs the check commands itself, asks the
   user what only a person can judge, and closes the step. The model only does the work
   and reports - it has no tool that changes the plan. */

enum { EX_OK = 0, EX_PAUSE = 1 }; /* besides LLM_EINTR and -1 */

/* Text of the model's last message, on one line, at most max bytes. */
static void last_report(agent_t *a, buf_t *out, size_t max)
{
    const json_value *m = NULL, *x, *b;
    const char *p;
    int sp = 1;
    if (a->step_report && *a->step_report) { /* given with step_done */
        for (p = a->step_report; *p && out->len < max; p++) {
            int ws = *p == '\n' || *p == '\r' || *p == '\t' || *p == ' ';
            if (ws && sp) continue;
            buf_putc(out, ws ? ' ' : *p);
            sp = ws;
        }
    }
    /* otherwise the model's last message that says something */
    for (x = a->messages->u.kids.head; x && !out->len; x = x->next) {
        if (strcmp(json_get_str(x, "role", ""), "assistant") != 0 || !json_get(x, "content"))
            continue;
        for (b = json_get(x, "content")->u.kids.head; b; b = b->next)
            if (!strcmp(json_get_str(b, "type", ""), "text") &&
                strlen(json_get_str(b, "text", "")) > 3)
                m = x;
    }
    for (b = m ? json_get(m, "content")->u.kids.head : NULL; b; b = b->next) {
        if (strcmp(json_get_str(b, "type", ""), "text") != 0) continue;
        for (p = json_get_str(b, "text", ""); *p && out->len < max; p++) {
            int ws = *p == '\n' || *p == '\r' || *p == '\t' || *p == ' ';
            if (ws && sp) continue;
            buf_putc(out, ws ? ' ' : *p);
            sp = ws;
        }
    }
    if (out->len >= max) { /* cut: do not leave half a UTF-8 character */
        while (out->len && ((unsigned char)out->p[out->len - 1] & 0xC0) == 0x80) out->len--;
        if (out->len && ((unsigned char)out->p[out->len - 1] & 0x80)) out->len--;
        out->p[out->len] = 0;
    }
    if (out->len && !strcmp(out->p, "(no response)")) buf_reset(out);
}

/* First yes/no word of an answer: 1 yes, 0 no, -1 neither. */
static int parse_yes_no(const char *t)
{
    static const char *const yes[] = {"yes", "y", "ano", "true", "done", NULL};
    static const char *const no[] = {"no", "n", "ne", "not", "false", NULL};
    while (*t) {
        char w[16];
        size_t n = 0;
        int i;
        while (*t && !((*t >= 'a' && *t <= 'z') || (*t >= 'A' && *t <= 'Z'))) t++;
        while ((*t >= 'a' && *t <= 'z') || (*t >= 'A' && *t <= 'Z')) {
            if (n < sizeof w - 1) w[n++] = (char)(*t >= 'A' && *t <= 'Z' ? *t - 'A' + 'a' : *t);
            t++;
        }
        w[n] = 0;
        for (i = 0; yes[i]; i++)
            if (!strcmp(w, yes[i])) return 1;
        for (i = 0; no[i]; i++)
            if (!strcmp(w, no[i])) return 0;
    }
    return -1;
}

/* One forced-choice question to the model, answered without tools. The judgment "is it
   really finished?" is asked separately from the work, where a plain yes/no is something
   every model can give. 1 yes (also when the answer is unclear), 0 no, <0 error. */
static int ask_model_yes_no(agent_t *a, const char *question)
{
    llm_request req;
    llm_result res;
    llm_cb quiet = {NULL, NULL, NULL, cb_notice};
    profile_t *p = config_active(a->cfg);
    char *system, *status;
    const json_value *b;
    json_value *msg, *content, *t;
    buf_t txt;
    int rc, yn;
    append_user_text(a, question);
    agent_update_tools(a);
    system = agent_system_prompt(a);
    attach_status(a);
    status = NULL;
    memset(&req, 0, sizeof req);
    req.system = system;
    req.tools = a->tools;
    req.messages = a->messages;
    req.tail_note = status;
    req.think = think_mode(a, 1, 1);
    rc = llm_send(p, &req, &quiet, a, &res, a->cfg->timeout_ms);
    free(system);
    free(status);
    a->turns++;
    if (rc != 0) {
        if (rc != LLM_EINTR) ui_error("%s", res.error);
        llm_result_free(&res);
        return rc == LLM_EINTR ? LLM_EINTR : -1;
    }
    agent_add_usage(a, &res.usage);
    agent_record_speed(a, &res);
    buf_init(&txt);
    for (b = res.content ? res.content->u.kids.head : NULL; b; b = b->next)
        if (!strcmp(json_get_str(b, "type", ""), "text"))
            buf_puts(&txt, json_get_str(b, "text", ""));
    llm_result_free(&res);
    yn = parse_yes_no(buf_str(&txt));
    buf_free(&txt);
    /* keep the exchange in the history as plain text (a tool call here is dropped) */
    msg = json_object();
    content = json_array();
    t = json_object();
    json_set(t, "type", json_string("text"));
    json_set(t, "text", json_string(yn == 0 ? "NO" : "YES"));
    json_push(content, t);
    json_set(msg, "role", json_string("assistant"));
    json_set(msg, "content", content);
    json_push(a->messages, msg);
    return yn == 0 ? 0 : 1;
}

/* tinycode runs a check command itself (through the same permission rules as bash).
   0 = exit 0, 1 = failed (output in out), -1 = not allowed. */
static int run_check(agent_t *a, const char *cmd, buf_t *out)
{
    const tool_def *t = tool_find("bash");
    json_value *in = json_object();
    char reason[512];
    buf_t sum;
    int rc;
    json_set(in, "command", json_string(cmd));
    buf_init(&sum);
    buf_printf(&sum, "check(%s)", cmd);
    ui_tool_call(buf_str(&sum));
    buf_free(&sum);
    if (!t || !perm_check(&a->perm, "bash", 0, in, reason, sizeof reason)) {
        ui_tool_result(t ? reason : "no bash tool", 1);
        json_free(in);
        return -1;
    }
    rc = t->run(in, out);
    journal_tool(a, "bash", in, rc, buf_str(out));
    tool_truncate(out, 6000);
    {
        size_t n;
        char *clean = utf8_sanitize(buf_str(out), out->len, &n);
        ui_tool_result(clean, rc != 0);
        buf_reset(out);
        buf_puts(out, clean);
        free(clean);
    }
    json_free(in);
    return rc == 0 ? 0 : 1;
}

/* Start the conversation of a step (or of one requirement check). */
static void step_begin(agent_t *a, const step_t *s, int clear, const char *what,
                       const char *extra, const char *user)
{
    buf_t m;
    if (clear && json_count(a->messages)) {
        ui_info("[context cleared (%lld tokens) - the step starts from the plan]",
                a->last_context);
        json_free(a->messages);
        a->messages = json_array();
        a->last_context = 0;
        a->context_resets++;
    }
    buf_init(&m);
    buf_printf(&m, "[tinycode: plan \"%s\", step %d]\n\nOriginal task:\n%s\n\n%s\n",
               a->tp->title ? a->tp->title : "", s->id, a->tp->task ? a->tp->task : "", what);
    if (extra && *extra) buf_printf(&m, "\n%s\n", extra);
    buf_puts(&m, "\nThe details, the reports of the earlier steps and the journal are in the "
                 "plan status below. When you are finished, call step_done with your report.");
    if (user && *user) {
        buf_printf(&m, "\n\nThe user says: %s", user);
        append_user_message(a, m.p);
    } else {
        append_user_text(a, m.p);
    }
    buf_free(&m);
    a->step_calls = 0;
    a->nseen = 0;
    a->stale_rounds = 0;
}

/* The step cannot go on by itself. Autonomous run (plan_ask = 0, the default): 'r' - the
   executor starts the step over with a different approach, nobody is asked. Otherwise the
   user decides: 'c' continue, 'd' close it as done, 's' skip it, 'p' pause the plan (always
   when nobody can be asked). */
static int user_decides(agent_t *a, const step_t *s, const char *why)
{
    char q[200], *ans;
    int c = 'p';
    ui_info("[step %d (%s) %s]", s->id, s->title, why);
    if (!a->cfg->plan_ask) return 'r';
    if (!can_ask(a)) {
        snprintf(a->pause_why, sizeof a->pause_why, "%.250s", why);
        return 'p';
    }
    snprintf(q, sizeof q, "  [c]ontinue working / mark [d]one / [s]kip the step / [p]ause the "
                          "plan: ");
    for (;;) {
        ans = a->perm.readline(q);
        if (!ans || !*ans || strchr("cCdDsSpP", ans[0])) break;
        free(ans);
    }
    if (ans && *ans) c = ans[0] >= 'A' && ans[0] <= 'Z' ? ans[0] - 'A' + 'a' : ans[0];
    free(ans);
    if (c == 'p') snprintf(a->pause_why, sizeof a->pause_why, "paused by you");
    return c;
}

/* Let the model work in the current conversation until it reports. EX_OK = it reported,
   or the user chose *choice ('d' / 's') when the budget ran out. */
static int step_work(agent_t *a, const step_t *s, int *choice)
{
    *choice = 0;
    if (!(s->log && *s->log) && !s->base[0]) { /* what the review compares with later */
        tplan_mark_base(a->tp, s->id);
        if (s->base[0]) tplan_save(a->tp);
    }
    for (;;) {
        char why[120];
        int rc, c;
        a->in_step = 1;
        a->step_pause = 0;
        a->step_reported = 0;
        a->step_stalled = 0;
        free(a->step_report);
        a->step_report = NULL;
        free(a->step_check);
        a->step_check = NULL;
        rc = run_loop(a);
        a->in_step = 0;
        if (rc == 0) return EX_OK;
        if (rc == RL_PAUSE) return EX_PAUSE;
        if (rc != RL_BUDGET) return rc;
        snprintf(why, sizeof why, "used up its %d tool calls without finishing", a->step_calls);
        c = user_decides(a, s, why);
        if (c == 'p') return EX_PAUSE;
        a->step_calls = 0;
        if (c == 'c') continue;
        *choice = c;
        return EX_OK;
    }
}

static void close_step(agent_t *a, step_t *s, int status, const char *note)
{
    s->status = status;
    free(s->note);
    s->note = xstrdup(note);
    agent_plan_changed(a);
}

#define STEP_TRIES 3

/* Autonomous run: the attempt at the step went nowhere (budget used up, or it cannot be
   closed). Start it over in a clean conversation with the order to take a different
   approach. After STEP_TRIES attempts the step is given up and the plan goes on - unless
   a command decides about the step (forever): what comes after it stands on its result,
   so the model stays on it until the command passes.
   1 = started over, 0 = given up (the step is closed as skipped). */
static int step_retry(agent_t *a, step_t *s, int *tries, const char *why, int forever)
{
    buf_t what, extra;
    if (++*tries >= STEP_TRIES && !forever) {
        char note[400];
        snprintf(note, sizeof note, "NOT FINISHED - given up after %d attempts: %.300s",
                 STEP_TRIES, why);
        close_step(a, s, STEP_SKIPPED, note);
        ui_info("[step %d given up after %d attempts - the plan goes on]", s->id, STEP_TRIES);
        return 0;
    }
    if (forever)
        ui_info("[step %d: the model is going in circles - stopped, attempt %d starts with "
                "the order to try another way]", s->id, *tries + 1);
    else
        ui_info("[step %d: attempt %d of %d - starting over with a different approach]", s->id,
                *tries + 1, STEP_TRIES);
    buf_init(&what);
    buf_init(&extra);
    buf_printf(&what, "Do step %d now: %s.", s->id, s->title);
    if (forever)
        buf_printf(&extra, "tinycode stopped your previous attempt at this step: you were "
                           "going in circles - %s.\nWhat that attempt did is in the journal of "
                           "the step below: the same calls again and again. Do NOT repeat "
                           "them. Try another way: read the first problem the check shows "
                           "word by word, find its real cause, change one thing, run the "
                           "check, and only then go to the next problem. The step is not "
                           "skipped: the plan goes on only when the check passes.", why);
    else
        buf_printf(&extra, "tinycode stopped your previous attempt at this step: %s.\nWhat that "
                           "attempt did is in the journal of the step below. Do NOT repeat it - "
                           "take a different approach.", why);
    step_begin(a, s, 1, what.p, extra.p, NULL);
    buf_free(&what);
    buf_free(&extra);
    return 1;
}

static void req_brief(agent_t *a, buf_t *what, const req_t *q)
{
    buf_reset(what);
    buf_printf(what, "Verify requirement %s now: %s\nAcceptance criterion: %s\nCheck it "
                     "with tools (run the command, look at the output or the code) - do "
                     "not rely on memory. If it is not met, fix it and check again. Then "
                     "report what you ran and what it showed.",
               q->id, q->text, q->acceptance);
    if (a->tp->selftest[0] && !q->manual)
        buf_printf(what, "\nThe product's self-test `%s` does not report \"%s PASS\". tinycode "
                         "runs it again after your report and needs that line: fix the product, "
                         "or add the missing check for %s to the self-test.",
                   a->tp->selftest, q->id, q->id);
}

/* Did the self-test just save a picture of the product's screen? */
static int selftest_shot(time_t since)
{
    struct stat sb;
    return stat("selftest.png", &sb) == 0 && sb.st_mtime >= since &&
           image_file_ok("selftest.png");
}

/* Has the model looked at that picture in this step, after its last change to a file? */
static int looked_at_shot(const step_t *s)
{
    const char *l = s->log;
    int looked = 0;
    while (l && *l) {
        const char *nl = strchr(l, '\n');
        size_t len = nl ? (size_t)(nl - l) : strlen(l);
        if (len >= 17 && !strncmp(l, "read ", 5) && !memcmp(l + len - 12, "selftest.png", 12))
            looked = 1;
        else if (!strncmp(l, "wrote ", 6) || !strncmp(l, "edited ", 7) ||
                 !strncmp(l, "appended ", 9))
            looked = 0;
        l = nl ? nl + 1 : NULL;
    }
    return looked;
}

/* Run the plan's self-test; the output goes to out. 0 = it ran. */
static int run_selftest(agent_t *a, buf_t *out)
{
    buf_reset(out);
    return run_check(a, a->tp->selftest, out) < 0 ? -1 : 0;
}

/* The same for one requirement of the verification step. 0 = given up: it stays failed. */
static int req_retry(agent_t *a, step_t *s, req_t *q, int *tries, const char *why)
{
    buf_t what, extra;
    char err[300];
    if (++*tries >= 2) {
        char ev[400];
        snprintf(ev, sizeof ev, "NOT VERIFIED after %d attempts: %.300s", *tries, why);
        tplan_verify_req(a->tp, q->id, "failed", ev, err, sizeof err);
        agent_plan_changed(a);
        ui_info("[requirement %s not verified - the plan goes on]", q->id);
        return 0;
    }
    ui_info("[requirement %s: starting over with a different approach]", q->id);
    buf_init(&what);
    buf_init(&extra);
    req_brief(a, &what, q);
    buf_printf(&extra, "tinycode stopped your previous attempt: %s.\nDo NOT repeat it - take "
                       "a different approach.", why);
    step_begin(a, s, 1, what.p, extra.p, NULL);
    buf_free(&what);
    buf_free(&extra);
    return 1;
}

/* The generated verification step: every open requirement is checked on its own - by the
   user when it is marked manual, otherwise by the model in a conversation of its own that
   ends with a yes/no verdict. */
static int exec_verify(agent_t *a, step_t *s, int clear, const char *user)
{
    char err[600];
    int i, keep = !strcmp(a->cfg->step_context, "keep"), open_reqs = 0;
    for (i = 0; i < a->tp->nreq; i++)
        if (!a->tp->reqs[i].manual && (a->tp->reqs[i].status == REQ_PENDING ||
                                       a->tp->reqs[i].status == REQ_FAILED))
            open_reqs++;
    if (a->tp->selftest[0] && open_reqs) {
        /* what the product's self-test reports as PASS is verified without the model */
        buf_t out;
        buf_init(&out);
        if (run_selftest(a, &out) == 0)
            for (i = 0; i < a->tp->nreq; i++) {
                req_t *q = &a->tp->reqs[i];
                char ev[700];
                if (q->manual || (q->status != REQ_PENDING && q->status != REQ_FAILED)) continue;
                if (tplan_selftest_req(buf_str(&out), q->id) <= 0) continue;
                snprintf(ev, sizeof ev, "self-test `%.500s` reports %s PASS", a->tp->selftest,
                         q->id);
                if (tplan_verify_req(a->tp, q->id, "verified", ev, err, sizeof err) == 0)
                    ui_info("[requirement %s verified by the self-test]", q->id);
            }
        buf_free(&out);
        agent_plan_changed(a);
    }
    for (i = 0; i < a->tp->nreq; i++) {
        req_t *q = &a->tp->reqs[i];
        buf_t what, problem, rep;
        int attempts = 0, rtries = 0, rc, choice;
        if (q->status != REQ_PENDING && q->status != REQ_FAILED) continue;
        if (tc_interrupted) return LLM_EINTR;
        if (q->manual && (!can_ask(a) || !a->cfg->plan_ask)) {
            tplan_verify_req(a->tp, q->id, "deferred", "for the user to check - nobody is "
                             "asked in an autonomous or non-interactive run", err, sizeof err);
            agent_plan_changed(a);
            continue;
        }
        buf_init(&what);
        buf_init(&problem);
        if (q->manual) {
            for (;;) {
                char *ans, *fb;
                ui_newline();
                printf("  %s%s%s %s\n  %sacceptance: %s%s\n", c_bold(), q->id, c_reset(),
                       q->text, c_dim(), q->acceptance, c_reset());
                fflush(stdout);
                ans = a->perm.readline("  Is it met? [y]es / [n]o: ");
                if (said_yes(ans)) {
                    free(ans);
                    tplan_verify_req(a->tp, q->id, "verified", "confirmed by the user", err,
                                     sizeof err);
                    agent_plan_changed(a);
                    break;
                }
                free(ans);
                fb = a->perm.readline("  What is wrong? (empty = pause the plan): ");
                if (!fb || !*fb) {
                    free(fb);
                    tplan_verify_req(a->tp, q->id, "failed", "the user says it is not met", err,
                                     sizeof err);
                    agent_plan_changed(a);
                    snprintf(a->pause_why, sizeof a->pause_why, "requirement %s is not met",
                             q->id);
                    buf_free(&what);
                    buf_free(&problem);
                    return EX_PAUSE;
                }
                buf_reset(&what);
                buf_printf(&what, "The user checked requirement %s (%s; acceptance: %s) and says "
                                  "it is NOT met: %s\nFix it now.", q->id, q->text, q->acceptance,
                           fb);
                free(fb);
                step_begin(a, s, clear, what.p, NULL, NULL);
                clear = !keep;
                rc = step_work(a, s, &choice);
                if (rc != EX_OK) {
                    buf_free(&what);
                    buf_free(&problem);
                    return rc;
                }
            }
            buf_free(&what);
            buf_free(&problem);
            continue;
        }
        ui_info("[requirement %s: %s]", q->id, q->text);
        req_brief(a, &what, q);
        step_begin(a, s, clear, what.p, NULL, user);
        user = NULL;
        clear = !keep;
        for (;;) {
            char ask[200];
            rc = step_work(a, s, &choice);
            if (rc != EX_OK) {
                buf_free(&what);
                buf_free(&problem);
                return rc;
            }
            if (choice == 'r') {
                if (req_retry(a, s, q, &rtries, "it used up its tool calls without finishing")) {
                    attempts = 0;
                    continue;
                }
                break;
            }
            if (choice) {
                tplan_verify_req(a->tp, q->id, "deferred", choice == 'd'
                                 ? "accepted by the user" : "skipped by the user", err, sizeof err);
                break;
            }
            buf_init(&rep);
            last_report(a, &rep, 600);
            if (!rep.len) buf_puts(&rep, "(no report)");
            snprintf(ask, sizeof ask, "[tinycode] Is requirement %s met now? Answer with one "
                                      "word: YES or NO.", q->id);
            rc = ask_model_yes_no(a, ask);
            if (rc < 0 || rc == LLM_EINTR) {
                buf_free(&rep);
                buf_free(&what);
                buf_free(&problem);
                return rc;
            }
            buf_reset(&problem);
            if (rc == 1 && a->tp->selftest[0]) { /* the self-test decides, not the model */
                buf_t out;
                buf_init(&out);
                if (run_selftest(a, &out) == 0 &&
                    tplan_selftest_req(buf_str(&out), q->id) <= 0) {
                    buf_printf(&problem, "the self-test `%s` still does not report \"%s PASS\". "
                                         "Its output:\n%s", a->tp->selftest, q->id,
                               out.len ? buf_str(&out) : "(no output)");
                    tplan_verify_req(a->tp, q->id, "failed", "the self-test does not report "
                                     "PASS", err, sizeof err);
                }
                buf_free(&out);
            }
            if (problem.len) {
                /* reported above */
            } else if (rc == 0) {
                tplan_verify_req(a->tp, q->id, "failed", rep.p, err, sizeof err);
                buf_puts(&problem, "you answered that it is not met");
            } else if (tplan_verify_req(a->tp, q->id, "verified", rep.p, err, sizeof err) != 0) {
                buf_puts(&problem, err);
            }
            buf_free(&rep);
            agent_plan_changed(a);
            if (!problem.len) break;
            if (++attempts >= 2) {
                char why[300];
                int c;
                snprintf(why, sizeof why, "requirement %s is not verified: %.200s", q->id,
                         problem.p);
                c = user_decides(a, s, why);
                if (c == 'p') {
                    buf_free(&what);
                    buf_free(&problem);
                    return EX_PAUSE;
                }
                if (c == 'r') {
                    if (req_retry(a, s, q, &rtries, why)) {
                        attempts = 0;
                        continue;
                    }
                    break;
                }
                if (c != 'c') {
                    tplan_verify_req(a->tp, q->id, "deferred", "accepted by the user", err,
                                     sizeof err);
                    break;
                }
                attempts = 0;
            }
            buf_reset(&what);
            buf_printf(&what, "[tinycode] Requirement %s is not verified yet: %s. Make it hold "
                              "(fix the code, or check it properly), then report again.%s",
                       q->id, problem.p, a->cfg->plan_ask
                           ? " If only the user can help, call ask_user." : "");
            append_user_text(a, what.p);
        }
        agent_plan_changed(a);
        buf_free(&what);
        buf_free(&problem);
    }
    {
        char note[100];
        snprintf(note, sizeof note, "%d/%d requirements verified or deferred",
                 tplan_reqs_verified(a->tp), a->tp->nreq);
        if (tplan_update(a->tp, s->id, "done", note, err, sizeof err) != 0) {
            if (a->cfg->plan_ask) {
                snprintf(a->pause_why, sizeof a->pause_why, "%.250s", err);
                return EX_PAUSE;
            }
            close_step(a, s, STEP_DONE, err); /* autonomous: the plan ends, the gaps are listed */
        }
        agent_plan_changed(a);
    }
    return EX_OK;
}

/* What a check printed, reduced to a number: has the result changed since the last time?
   Digits are left out - times and counters differ in every run. */
static unsigned long out_sig(const char *t)
{
    unsigned long h = 5381;
    for (; t && *t; t++)
        if (!isdigit((unsigned char)*t) && !isspace((unsigned char)*t))
            h = h * 33 ^ (unsigned char)*t;
    return h ? h : 1;
}

/* The command that decides about the step, if the plan already knows it. */
static const char *step_gate(const agent_t *a, const step_t *s)
{
    if (s->check && *s->check) return s->check;
    if (a->tp->selftest[0] && tplan_selftest_stage(a->tp, s)) return a->tp->selftest;
    return NULL;
}

/* Run one step to its end. */
static int exec_step(agent_t *a, step_t *s, int clear, const char *user)
{
    const phase_t *ph = tplan_step_phase(a->tp, s);
    int has_check = s->check && *s->check, attempts = 0, tries = 0, rc = EX_OK, looks = 0;
    int ran_check = 0;
    /* a command decides about the step: it is never given up. As long as the result of
       the command changes the model goes on in the same conversation; when it stands
       still, the step starts over. */
    int stage_st = tplan_selftest_stage(a->tp, s); /* the self-test is written or extended
                                                     here, and decides about the step */
    int hard = has_check || tplan_is_selftest_step(a->tp, s) || stage_st;
    unsigned long sig = 0, csig = 0;
    char stcmd[sizeof a->tp->selftest]; /* the self-test command the model gave in this step */
    char err[1200];
    buf_t what, extra, problem;
    if (s->status != STEP_ACTIVE) {
        tplan_update(a->tp, s->id, "in_progress", "", err, sizeof err);
        agent_plan_changed(a);
    }
    ui_info("[plan %d/%d - step %d: %s]", tplan_done_count(a->tp), a->tp->n, s->id, s->title);
    agent_update_tools(a);
    if (tplan_is_verify_step(a->tp, s)) return exec_verify(a, s, clear, user);
    /* a phase that ends with a document and needs nothing run: the document is asked for
       section by section instead of leaving the model to study and write on its own */
    if (ph && ph->doc[0] && ph->sections[0] && !ph->runfail && !ph->run && !ph->repro &&
        !has_check && !(user && *user) && !s->stage[0] &&
        (s + 1 >= a->tp->steps + a->tp->n || strcmp(s[1].phase, s->phase) != 0)) {
        int r = planq_doc_step(a, s, ph);
        if (r == 0) {
            agent_plan_changed(a);
            return EX_OK;
        }
        if (r == LLM_EINTR) return LLM_EINTR;
        ui_info("[step %d: the document was not finished that way - the step runs the "
                "ordinary way]", s->id);
    }

    stcmd[0] = 0;
    buf_init(&extra);
    if (has_check && ph && ph->autorun && !(user && *user)) {
        /* nothing to do when the command already passes: no model call at all */
        buf_t out;
        int r;
        buf_init(&out);
        r = run_check(a, s->check, &out);
        if (r == 0) {
            char note[300];
            buf_free(&out);
            buf_free(&extra);
            snprintf(note, sizeof note, "tinycode ran `%.200s`: exit 0", s->check);
            if (tplan_update(a->tp, s->id, "done", note, err, sizeof err) != 0)
                close_step(a, s, STEP_DONE, note);
            agent_plan_changed(a);
            return EX_OK;
        }
        if (r < 0) {
            buf_free(&out);
            buf_free(&extra);
            snprintf(a->pause_why, sizeof a->pause_why, "the check command was not allowed");
            return EX_PAUSE;
        }
        buf_printf(&extra, "tinycode ran the step's check `%s` and it FAILED:\n%s\nFix the "
                           "cause; tinycode runs the check again when you report.",
                   s->check, buf_str(&out));
        sig = out_sig(buf_str(&out));
        buf_free(&out);
    }
    buf_init(&what);
    buf_init(&problem);
    buf_printf(&what, "Do step %d now: %s.", s->id, s->title);
    step_begin(a, s, clear, what.p, extra.p ? extra.p : "", user);
    buf_free(&extra);
    for (;;) {
        buf_t rep;
        int choice;
        rc = step_work(a, s, &choice);
        if (rc != EX_OK) break;
        if (choice == 'r') {
            const char *gate = hard ? step_gate(a, s) : NULL;
            if (gate) {
                /* the calls are used up: did they move the result of the command? */
                buf_t out;
                int r;
                buf_init(&out);
                r = run_check(a, gate, &out);
                if (r < 0) {
                    buf_free(&out);
                    snprintf(a->pause_why, sizeof a->pause_why,
                             "the check command was not allowed");
                    rc = EX_PAUSE;
                    break;
                }
                csig = out_sig(buf_str(&out));
                if (csig != sig) {
                    sig = csig;
                    ui_info("[step %d: the result of the check changed - the model goes on]",
                            s->id);
                    buf_reset(&what);
                    buf_printf(&what, "[tinycode] Step %d is not reported yet. tinycode ran "
                                      "`%s` now:\n%s\n%s", s->id, gate,
                               out.len ? buf_str(&out) : "(no output)",
                               r == 0 ? "Finish the step and report with step_done."
                                      : "Go on from the first problem it shows, then report "
                                        "with step_done.");
                    append_user_text(a, what.p);
                    buf_free(&out);
                    attempts = 0;
                    continue;
                }
                buf_free(&out);
            }
            if (step_retry(a, s, &tries, gate ? "all its tool calls did not change the "
                                                "result of the check at all"
                                              : "it used up its tool calls without finishing",
                           hard)) {
                attempts = 0;
                continue;
            }
            break;
        }
        if (choice == 'd') {
            close_step(a, s, STEP_DONE, "closed by the user (not checked by tinycode)");
            break;
        }
        if (choice == 's') {
            close_step(a, s, STEP_SKIPPED, "skipped by the user");
            break;
        }
        buf_reset(&problem);
        buf_init(&rep);
        last_report(a, &rep, 1000);
        if (!rep.len) buf_puts(&rep, "(no report)");
        /* 1. a command decides, not the model: the plan's (build/test command of the
           stage) or the one the model gave with step_done */
        ran_check = 0;
        if (tplan_is_selftest_step(a->tp, s)) {
            /* the command given with the report becomes the plan's self-test; it must not
               pass yet - a self-test that passes without the feature tests nothing */
            const char *cmd = a->step_check && *a->step_check ? a->step_check
                              : has_check ? s->check : "";
            if (!*cmd) {
                buf_puts(&problem, "give the command that starts the product in self-test mode "
                                   "as step_done 'check' (one shell command, e.g. \"sh "
                                   "selftest.sh\") - tinycode runs it itself");
            } else if (strlen(cmd) >= sizeof a->tp->selftest) {
                buf_puts(&problem, "the self-test command is too long: put it into the script "
                                   "selftest.sh and give \"sh selftest.sh\" as 'check'");
            } else {
                buf_t out;
                int r;
                buf_init(&out);
                ran_check = 1;
                r = run_check(a, cmd, &out);
                if (r < 0) {
                    buf_free(&out);
                    buf_free(&rep);
                    snprintf(a->pause_why, sizeof a->pause_why,
                             "the self-test command was not allowed");
                    rc = EX_PAUSE;
                    break;
                }
                csig = out_sig(buf_str(&out));
                if (tplan_selftest_eval(a->tp, buf_str(&out), NULL, NULL) == 0)
                    buf_printf(&problem, "the self-test `%s` already reports PASS for every "
                                         "requirement, although the feature is not written yet. "
                                         "A self-test that passes without the product tests "
                                         "nothing: make it start the real product and check what "
                                         "the product does", cmd);
                else
                    tc_strlcpy(a->tp->selftest, cmd, sizeof a->tp->selftest);
                buf_free(&out);
            }
        } else if (has_check || (a->step_check && *a->step_check && !stage_st)) {
            const char *cmd = has_check ? s->check : a->step_check;
            buf_t out;
            int r;
            buf_init(&out);
            ran_check = 1;
            r = run_check(a, cmd, &out);
            if (r < 0) {
                buf_free(&out);
                buf_free(&rep);
                snprintf(a->pause_why, sizeof a->pause_why, "the check command was not allowed");
                rc = EX_PAUSE;
                break;
            }
            csig = out_sig(buf_str(&out));
            if (r > 0 && has_check)
                buf_printf(&problem, "the check `%s` failed:\n%s", cmd, buf_str(&out));
            else if (r > 0)
                buf_printf(&problem, "your check `%s` failed:\n%s\nFix the cause. If the "
                                     "command itself is wrong, call step_done again with a "
                                     "command that really proves the step.", cmd, buf_str(&out));
            buf_free(&out);
        }
        if (stage_st && !a->tp->selftest[0] && a->step_check && *a->step_check &&
            strlen(a->step_check) < sizeof stcmd)
            tc_strlcpy(stcmd, a->step_check, sizeof stcmd); /* the plan has none yet */
        if (!problem.len && stage_st && !a->tp->selftest[0] && !stcmd[0]) {
            buf_puts(&problem, a->step_check && *a->step_check
                ? "the self-test command is too long: put it into the script selftest.sh and "
                  "give \"sh selftest.sh\" as step_done 'check'"
                : "the product has no self-test yet. Write it now (see \"Self-test\" in the "
                  "plan status) and give the command that starts it as step_done 'check', "
                  "e.g. \"sh selftest.sh\" - tinycode runs it itself");
        } else if (!problem.len && stage_st) {
            /* the test stage of an iteration: the product's self-test must report PASS for
               the requirements of the iteration, and for none that is not written yet */
            const char *stc = a->tp->selftest[0] ? a->tp->selftest : stcmd;
            buf_t out, bad;
            time_t t0 = time(NULL);
            int r;
            buf_init(&out);
            buf_init(&bad);
            ran_check = 1;
            r = run_check(a, stc, &out);
            if (r < 0) {
                buf_free(&out);
                buf_free(&bad);
                buf_free(&rep);
                snprintf(a->pause_why, sizeof a->pause_why,
                         "the self-test command was not allowed");
                rc = EX_PAUSE;
                break;
            }
            csig = out_sig(buf_str(&out));
            if (tplan_selftest_eval(a->tp, buf_str(&out), s->covers, &bad) > 0)
                buf_printf(&problem, "the self-test `%s` does not report PASS for: %s. Its "
                                     "output:\n%s\nFix the product until these requirements "
                                     "report PASS. If the self-test has no check for one of "
                                     "them, add it; if one of its checks is wrong, say why and "
                                     "fix that check only", stc, buf_str(&bad),
                           out.len ? buf_str(&out) : "(no output)");
            else if (tplan_selftest_early(a->tp, s, buf_str(&out), &bad) > 0)
                buf_printf(&problem, "the self-test `%s` reports PASS for %s, but the "
                                     "iterations that write them have not run yet. A check "
                                     "that passes for something that does not exist tests "
                                     "nothing: make every check start the real product and "
                                     "look at what it does, and let these report \"FAIL: not "
                                     "written yet\" until their iteration", stc, buf_str(&bad));
            else if (!a->tp->selftest[0]) /* accepted: from now on the plan's self-test */
                tc_strlcpy(a->tp->selftest, stc, sizeof a->tp->selftest);
            if (!problem.len && a->cfg->plan_look && looks < 2 && selftest_shot(t0) &&
                     !looked_at_shot(s) && ++looks)
                /* what the user sees: only eyes can tell, so the model has to look. Asking
                   for that is not a failed report (no attempt is counted), and a model that
                   does not look after two requests is let through. */
                attempts--, buf_printf(&problem, "the self-test passes and saved a picture of the product's "
                                     "screen: selftest.png. Look at it now (read_file "
                                     "selftest.png). Does it show what the requirements %s "
                                     "describe? Is anything blank, cut off, overlapping or "
                                     "unreadable? If something is wrong, fix the product. Then "
                                     "report what the picture shows", s->covers);
            buf_free(&out);
            buf_free(&bad);
        }
        if (!problem.len && !ran_check) { /* 2. no machine check: the model's own verdict */
            char ask[1200];
            snprintf(ask, sizeof ask, "[tinycode] Is step %d really finished - does \"%.900s\" "
                                      "hold now? Answer with one word: YES or NO.",
                     s->id, s->done_when);
            rc = ask_model_yes_no(a, ask);
            if (rc < 0 || rc == LLM_EINTR) {
                buf_free(&rep);
                break;
            }
            if (rc == 0)
                buf_puts(&problem, a->step_stalled
                    ? "you answered that it is not finished, yet you only repeat calls whose "
                      "results you already have. Take a different approach"
                    : "you answered that it is not finished");
            rc = EX_OK;
        }
        /* 3. what the plan demands of the step: documents, commands run, files read */
        if (!problem.len && tplan_update(a->tp, s->id, "done", rep.p, err, sizeof err) != 0)
            buf_puts(&problem, err);
        if (!problem.len && s->ask && *s->ask && !(can_ask(a) && a->cfg->plan_ask) && s->note) {
            buf_t n; /* autonomous: nobody is asked; it is listed at the end of the plan */
            buf_init(&n);
            buf_printf(&n, "%s [for the user to check: %s]", s->note, s->ask);
            free(s->note);
            s->note = buf_detach(&n);
        } else if (!problem.len && s->ask && *s->ask) { /* 4. only a person can tell */
            char *ans, *fb = NULL;
            ui_newline();
            printf("  %sstep %d:%s %s\n", c_bold(), s->id, c_reset(), s->ask);
            fflush(stdout);
            ans = a->perm.readline("  [y]es / [n]o: ");
            if (!said_yes(ans)) {
                fb = a->perm.readline("  What is wrong? ");
                buf_printf(&problem, "the user checked the result and says it is not right: %s",
                           fb && *fb ? fb : "(no details)");
                attempts = -1; /* the user is steering: start counting again */
            } else if (s->note) {
                buf_t n;
                buf_init(&n);
                buf_printf(&n, "%s [confirmed by the user: %s]", s->note, s->ask);
                free(s->note);
                s->note = buf_detach(&n);
            }
            free(ans);
            free(fb);
        }
        buf_free(&rep);
        if (!problem.len) {
            agent_plan_changed(a);
            rc = EX_OK;
            break;
        }
        if (s->status != STEP_ACTIVE) { /* reopen */
            tplan_update(a->tp, s->id, "in_progress", "", err, sizeof err);
            agent_plan_changed(a);
        }
        if (hard && ran_check && csig != sig) { /* the result moved: not a wasted report */
            sig = csig;
            attempts = -1;
        }
        if (++attempts >= 3) {
            char why[300];
            int c;
            snprintf(why, sizeof why, "could not be closed after %d reports: %.180s", attempts,
                     problem.p);
            c = user_decides(a, s, why);
            if (c == 'p') {
                rc = EX_PAUSE;
                break;
            }
            if (c == 'r') {
                if (step_retry(a, s, &tries, why, hard)) {
                    attempts = 0;
                    continue;
                }
                rc = EX_OK;
                break;
            }
            if (c != 'c') {
                close_step(a, s, c == 'd' ? STEP_DONE : STEP_SKIPPED, c == 'd'
                           ? "closed by the user (not checked by tinycode)"
                           : "skipped by the user");
                rc = EX_OK;
                break;
            }
            attempts = 0;
        }
        buf_reset(&what);
        buf_printf(&what, "[tinycode] Step %d is not finished: %s\nKeep working on it until it "
                          "holds, then report again.%s",
                   s->id, problem.p, a->cfg->plan_ask
                       ? " If only the user can help, call ask_user." : "");
        append_user_text(a, what.p);
    }
    buf_free(&what);
    buf_free(&problem);
    if (s->status == STEP_DONE || s->status == STEP_SKIPPED) return EX_OK;
    return rc == EX_OK ? EX_PAUSE : rc;
}

/* Run the plan from the current step. clear_first: drop the conversation before the first
   step (after approval); a message of the user goes to the current step. */
static int plan_run(agent_t *a, int clear_first, const char *user)
{
    int rc = EX_OK, clear = clear_first, keep = !strcmp(a->cfg->step_context, "keep");
    int i;
    if (!a->tp) return 0;
    for (i = 0; i < a->tp->n; i++) /* the user is back: blocked steps go on */
        if (a->tp->steps[i].status == STEP_BLOCKED) a->tp->steps[i].status = STEP_ACTIVE;
    a->pause_why[0] = 0;
    a->perm.no_ask = !a->cfg->plan_ask; /* autonomous: outside the workspace = refused */
    if (a->plan_hook && tplan_is_open(a->tp)) a->plan_hook(a->hook_ctx, a->tp, NULL);
    while (a->tp && tplan_is_open(a->tp)) {
        step_t *cur = tplan_current(a->tp);
        if (tc_interrupted) {
            rc = LLM_EINTR;
            break;
        }
        rc = exec_step(a, cur, clear, user);
        /* the environment check ends with an agreement: the commands this project is
           built, tested and started with. Later steps start them by name. */
        if (rc == EX_OK && a->tp && cur->status == STEP_DONE && !a->tp->ncmds &&
            !strcmp(cur->phase, "environment") &&
            (cur + 1 >= a->tp->steps + a->tp->n || strcmp(cur[1].phase, cur->phase) != 0)) {
            if (planq_env_commands(a, cur) == LLM_EINTR) rc = LLM_EINTR;
            agent_plan_changed(a);
            agent_update_tools(a);
        }
        if (a->plan_hook && a->tp && (cur->status == STEP_DONE || cur->status == STEP_SKIPPED))
            a->plan_hook(a->hook_ctx, a->tp, cur);
        user = NULL;
        clear = !keep;
        if (rc != EX_OK) break;
        maybe_autocompact(a);
    }
    a->in_step = 0;
    a->step_pause = 0;
    a->perm.no_ask = 0;
    agent_update_tools(a);
    if (!a->tp) return rc;
    if (rc == EX_OK && !tplan_is_open(a->tp)) {
        if (!a->plan_done_shown) {
            a->plan_done_shown = 1;
            agent_plan_show(a, 0);
            ui_info("[plan complete: %s (%s)]", a->tp->title, a->tp->path_md);
            for (i = 0; i < a->tp->n; i++) { /* what the autonomous run left open */
                const step_t *s = &a->tp->steps[i];
                if (s->status == STEP_SKIPPED && !strncmp(s->note, "NOT FINISHED", 12))
                    ui_info("  ! step %d (%s): %s", s->id, s->title, s->note);
                else if (s->ask && *s->ask && strstr(s->note, "[for the user to check:"))
                    ui_info("  ? check yourself (step %d): %s", s->id, s->ask);
            }
            for (i = 0; i < a->tp->nreq; i++) {
                const req_t *q = &a->tp->reqs[i];
                if (q->status == REQ_FAILED)
                    ui_info("  ! requirement %s not verified: %s", q->id, q->text);
                else if (q->status == REQ_DEFERRED && q->manual)
                    ui_info("  ? check yourself (%s): %s - %s", q->id, q->text, q->acceptance);
            }
        }
        return 0;
    }
    {
        step_t *cur = tplan_blocked(a->tp) ? tplan_blocked(a->tp) : tplan_current(a->tp);
        ui_info("[plan paused at step %d%s%s - reply to go on with this step, or /plan resume]",
                cur ? cur->id : 0, a->pause_why[0] ? ": " : "", a->pause_why);
    }
    return rc == EX_PAUSE ? 0 : rc;
}

char *agent_last_text(agent_t *a)
{
    const json_value *m, *last = NULL, *c, *b;
    buf_t out;
    buf_init(&out);
    for (m = a->messages ? a->messages->u.kids.head : NULL; m; m = m->next)
        if (!strcmp(json_get_str(m, "role", ""), "assistant")) last = m;
    c = last ? json_get(last, "content") : NULL;
    if (c && c->type == JSON_STRING) buf_puts(&out, c->u.str.s);
    for (b = c && c->type == JSON_ARRAY ? c->u.kids.head : NULL; b; b = b->next)
        if (!strcmp(json_get_str(b, "type", ""), "text")) {
            if (out.len) buf_putc(&out, '\n');
            buf_puts(&out, json_get_str(b, "text", ""));
        }
    return buf_detach(&out);
}

int agent_plan_continue(agent_t *a)
{
    tc_interrupted = 0;
    agent_detect_context(a);
    return plan_run(a, 0, NULL);
}

int agent_user_turn(agent_t *a, const char *text)
{
    int rc;
    tc_interrupted = 0;
    agent_detect_context(a);
    /* an open plan: the message goes to its current step */
    if (a->tp && !a->plan_mode && tplan_is_open(a->tp)) return plan_run(a, 0, text);
    if (a->plan_mode) {
        /* planning is a questionnaire led by tinycode, not a free conversation */
        a->approved_reset = 0;
        if (a->plan_path[0] && is_approval(text)) {
            char err[512];
            tplan_t *tp = tplan_load(a->plan_path, err, sizeof err);
            if (!tp) {
                ui_error("%s", err);
                return -1;
            }
            tplan_free(a->tp);
            a->tp = tp;
            a->plan_done_shown = 0;
            agent_set_plan_mode(a, 0);
            a->approved_reset = 1;
            ui_info("[plan approved - executing]");
            rc = 0;
        } else {
            rc = planq_run(a, text);
        }
        if (rc == 0 && a->approved_reset && a->tp && !a->plan_mode) {
            a->approved_reset = 0;
            rc = plan_run(a, strcmp(a->cfg->step_context, "keep") != 0, NULL);
        }
        a->approved_reset = 0;
        return rc;
    }
    append_user_message(a, text);
    a->approved_reset = 0;
    rc = run_loop(a);
    if (rc == 0) maybe_autocompact(a);
    if (rc == 0 && a->approved_reset && a->tp && !a->plan_mode) {
        a->approved_reset = 0;
        rc = plan_run(a, strcmp(a->cfg->step_context, "keep") != 0, NULL);
    }
    a->approved_reset = 0;
    return rc;
}

void agent_goal_clear(agent_t *a)
{
    free(a->goal);
    a->goal = NULL;
    a->goal_state = GOAL_NONE;
    if (a->tools) agent_update_tools(a);
}

int agent_goal(agent_t *a, const char *goal)
{
    int rc, i;
    buf_t first;
    agent_goal_clear(a);
    a->goal = xstrdup(goal);
    a->goal_state = GOAL_ACTIVE;
    free(a->goal_summary);
    a->goal_summary = NULL;
    agent_update_tools(a);

    buf_init(&first);
    buf_printf(&first,
               "New goal: %s\n\nWork on it autonomously until it is fully done and "
               "verified, then call goal_status.", goal);
    rc = agent_user_turn(a, first.p);
    buf_free(&first);
    for (i = 0; rc == 0 && a->goal_state == GOAL_ACTIVE && i < a->cfg->goal_max_turns; i++) {
        ui_info("[goal: continuing (%d/%d)]", i + 1, a->cfg->goal_max_turns);
        rc = agent_user_turn(a,
            "Continue working toward the goal. If it is fully achieved and verified, call "
            "goal_status with status \"done\". If you are blocked and need the user, call "
            "goal_status with status \"blocked\".");
    }
    if (a->goal_state == GOAL_DONE) {
        ui_info("[goal done] %s", a->goal_summary ? a->goal_summary : "");
        agent_goal_clear(a);
        return 0;
    }
    if (a->goal_state == GOAL_BLOCKED) {
        ui_info("[goal blocked] %s", a->goal_summary ? a->goal_summary : "");
        a->goal_state = GOAL_ACTIVE; /* resume with the user's next message */
        return 0;
    }
    if (rc == 0) ui_info("[goal: stopped after %d continuation rounds; goal stays active]",
                         a->cfg->goal_max_turns);
    return rc;
}

int agent_compact(agent_t *a, const char *instructions)
{
    llm_request req;
    llm_result res;
    char *system, *status;
    buf_t prompt, summary;
    json_value *blk, *msgs;
    int rc, brief;
    profile_t *p = config_active(a->cfg);

    if (json_count(a->messages) == 0) {
        ui_info("nothing to compact");
        return 0;
    }
    /* history must end with an assistant turn before we add the request */
    msgs = json_clone(a->messages);
    buf_init(&prompt);
    /* The summary is written at the model's output speed and then read again as new
       context, so its length is paid twice. Inside a plan step tinycode carries most of
       it anyway (task, plan, journal, the places worked on), so only what is in the
       model's head is asked for. */
    brief = a->tp && !a->plan_mode && tplan_is_open(a->tp);
    if (brief)
        buf_puts(&prompt,
            "Summarize this conversation so the step can go on from the summary alone. Do "
            "not call any tools. At most 250 words, as short notes:\n"
            "- what you found out that matters (facts, with file and line),\n"
            "- what you decided to do, and why,\n"
            "- what of it is done already and what is not,\n"
            "- the very next action.\n"
            "Leave out the task, the plan, its journal and the text of files: tinycode "
            "keeps those and gives the places you worked on back with the summary.");
    else
        buf_puts(&prompt,
            "Summarize this conversation so it can be continued in a new session. Do not "
            "call any tools. Include: the user's requests and intent, key decisions, files "
            "read or changed (with paths), the current state of the work, errors and how "
            "they were resolved, and the next steps. At most 400 words: short notes, no "
            "file contents.");
    if (instructions && *instructions) {
        buf_puts(&prompt, "\nAdditional instructions: ");
        buf_puts(&prompt, instructions);
    }
    {
        agent_t tmp = *a;
        tmp.messages = msgs;
        append_user_text(&tmp, prompt.p);
        msgs = tmp.messages;
    }
    buf_free(&prompt);

    system = agent_system_prompt(a);
    status = NULL; /* the plan state is in the conversation already */
    memset(&req, 0, sizeof req);
    req.system = system;
    req.tools = a->tools;
    req.messages = msgs;
    req.tail_note = status;
    {
        /* Summarising needs no deliberation: with think = auto it is off. */
        const char *th = p->think;
        if (strstr(p->base_url, "anthropic.com") || !th[0] || !strcmp(th, "model"))
            req.think = LLM_THINK_DEFAULT;
        else if (!strcmp(th, "on")) req.think = LLM_THINK_ON;
        else if (!strcmp(th, "off")) req.think = LLM_THINK_OFF;
        else req.think = LLM_THINK_OFF;
        /* without thinking the answer is the summary only: stop a model that rambles */
        if (req.think == LLM_THINK_OFF) req.max_tokens = brief ? 1000 : 1600;
    }
    ui_info("[compacting conversation...]");
    {
        llm_cb quiet = {NULL, NULL, NULL, cb_notice};
        rc = llm_send(p, &req, &quiet, a, &res, a->cfg->timeout_ms);
    }
    free(system);
    free(status);
    json_free(msgs);
    if (rc != 0) {
        ui_error("compaction failed: %s", res.error);
        llm_result_free(&res);
        return -1;
    }
    agent_add_usage(a, &res.usage);
    buf_init(&summary);
    for (blk = res.content ? res.content->u.kids.head : NULL; blk; blk = blk->next)
        if (strcmp(json_get_str(blk, "type", ""), "text") == 0)
            buf_puts(&summary, json_get_str(blk, "text", ""));
    llm_result_free(&res);
    if (summary.len == 0) {
        ui_error("compaction failed: model returned no summary");
        buf_free(&summary);
        return -1;
    }
    {
        buf_t t, places;
        buf_init(&places);
        working_places(a, &places);
        agent_clear(a);
        buf_init(&t);
        buf_puts(&t, "This session continues an earlier conversation. Summary of it:\n\n");
        buf_append(&t, summary.p, summary.len);
        if (places.len) buf_append(&t, places.p, places.len);
        append_user_text(a, t.p);
        buf_free(&t);
        buf_free(&places);
    }
    a->last_context = 0;
    a->tidied_ctx = 0;
    ui_info("[conversation compacted: %lu chars of summary]", (unsigned long)summary.len);
    buf_free(&summary);
    return 0;
}
