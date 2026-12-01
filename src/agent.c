/* agent.c - conversation state and the agent loop */
#include "agent.h"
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
    free(a->goal);
    free(a->goal_summary);
    memset(a, 0, sizeof *a);
}

void agent_clear(agent_t *a)
{
    json_free(a->messages);
    a->messages = json_array();
    a->last_context = 0;
}

void agent_update_tools(agent_t *a)
{
    int flags = a->ever_flags;
    char groups[64] = "";
    if (a->goal) flags |= TOOLS_GOAL;
    /* two fixed tool sets: planning (read-only + create_plan) and execution (all tools +
       the step tools). They switch only on entering /plan and on approval, where the
       system prompt changes anyway, so the prompt cache is lost there regardless. */
    if (a->plan_mode) flags |= TOOLS_PLAN | TOOLS_READONLY;
    if (skills_count() > 0) flags |= TOOLS_SKILL;
    if (a->tp && !a->plan_mode && tplan_is_open(a->tp)) flags |= TOOLS_TASKS;
    /* phase_tools = filter (default): the tool list stays the same for the whole plan
       (changing it invalidates the prompt cache = full prefill); phase groups are
       enforced when a tool is called. hide: also leave other groups out of the list. */
    if ((flags & TOOLS_TASKS) && (a->tp->review_pending || a->cfg->phase_tools != 2))
        flags |= TOOLS_CHECKPOINT;
    if ((flags & TOOLS_TASKS) && a->tp->nreq > 0) flags |= TOOLS_REQS;
    if (!a->cfg->web_tools) flags |= TOOLS_NOWEB;
    a->ever_flags |= flags & (TOOLS_GOAL | TOOLS_SKILL);
    a->groups_phase[0] = 0;
    /* phase tools: only the tool groups of the current plan phase. Changing the
       tools invalidates the prompt cache, but that happens only at phase changes. */
    if (a->cfg->phase_tools && a->tp && !a->plan_mode && tplan_is_open(a->tp) &&
        !a->tp->review_pending) {
        step_t *cur = tplan_current(a->tp);
        const phase_t *ph = tplan_step_phase(a->tp, cur);
        if (ph && ph->tools[0]) {
            tc_strlcpy(groups, ph->tools, sizeof groups);
            tc_strlcpy(a->groups_phase, ph->title, sizeof a->groups_phase);
        }
    }
    {
        const char *listed = a->cfg->phase_tools == 2 ? groups : "";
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
    const char *web_note;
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

    /* small models read "do not run commands" as "no network" too: say it explicitly */
    web_note = a->cfg->web_tools
        ? " Web research is allowed and encouraged while preparing the plan: use web_search, "
          "web_fetch and the github_* tools for documentation, APIs, versions and examples."
        : "";
    if (a->plan_mode && !a->plan_type[0]) {
        buf_printf(&b,
            "\n<plan_mode>\nPLAN MODE is active. Do not modify files or run commands; only "
            "read-only tools are available.%s First decide what kind of work the request is "
            "and call choose_plan_type with the best fitting type:\n", web_note);
        tplan_types_catalogue(&b);
        buf_puts(&b, "Its template then appears here and you create the plan with "
                     "create_plan.\n</plan_mode>\n");
    } else if (a->plan_mode) {
        const char *src;
        char *tmpl = tplan_template_for(a->plan_type, &src);
        buf_printf(&b,
            "\n<plan_mode>\nPLAN MODE is active (plan type: %s). Do not modify files or run "
            "commands; only read-only tools are available.%s Explore what you need, then create "
            "a structured plan by calling create_plan with a title, a short filename derived "
            "from the task, the requirements (id, text, testable acceptance criterion) if the "
            "template uses them, the steps of the non-iterative phases (each with a phase key "
            "from the template, a short title, a detail and done_when) and, if the template "
            "has an iterative phase, the iterations (title, covers = requirement ids, detail, "
            "test). Each iteration expands into the template's iteration stages, so use as "
            "few iterations as the work needs - a small change is one iteration. Plan "
            "completely now: once the user approves, the plan is fixed - steps cannot be "
            "added, changed or rewritten during execution. If something essential is unclear, put it into 'questions' - the user "
            "answers before planning continues. If the type does not fit after all, call "
            "choose_plan_type again. Plan template:\n<plan_template>\n", a->plan_type, web_note);
        buf_puts(&b, tmpl ? tmpl : "");
        buf_puts(&b,
            "</plan_template>\nThe user approves the plan in tinycode's approval prompt. "
            "Never ask for approval in plain text and never assume approval yourself. If "
            "the user approves in a message (\"yes\", \"ano\", \"ok\"), call create_plan "
            "immediately.\n</plan_mode>\n");
        free(tmpl);
    } else if (a->tp && tplan_is_open(a->tp)) {
        /* only the stable part here: the plan state changes every step and would
           invalidate the prompt cache, so it is sent as <plan_status> instead */
        buf_puts(&b, "\n<plan_execution>\nA structured plan is active. Its current state "
                     "(steps, journal, current step or checkpoint) is in the <plan_status> "
                     "block at the end of the latest user message; always follow the newest "
                     "one.\n");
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

static const llm_cb CALLBACKS = {cb_text, cb_thinking, NULL, cb_notice};

static void add_usage(agent_t *a, const usage_t *u)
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
    a->since_update = 0;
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
    a->since_update = 0;
    agent_set_plan_mode(a, 0);
    agent_update_tools(a);
    ui_info("[plan loaded from %s]", p);
    agent_plan_show(a, 0);
    return 0;
}

static json_value *run_create_plan(agent_t *a, const char *id, const json_value *input)
{
    char err[2048], name[160], msg[2400], jpath[1200];
    const char *fname = json_get_str(input, "filename", "");
    tplan_t *tp;
    char *ans;
    step_t *first;
    size_t l;
    int rc_plan;

    if (!a->plan_mode) {
        ui_tool_result("not in plan mode", 1);
        return tool_result(id, "Plan mode is not active. Use update_step "
                               "to change the current plan.", 1);
    }
    {   /* open questions go to the user before the plan is made */
        const json_value *qs = json_get(input, "questions"), *q;
        if (qs && qs->type == JSON_ARRAY && json_count(qs) > 0) {
            buf_t ans;
            int qi = 0;
            buf_init(&ans);
            if (!a->perm.interactive || !a->perm.readline) {
                ui_tool_result("questions: no user available", 0);
                return tool_result(id, "Nobody can answer questions in this non-interactive "
                                       "session. Choose sensible defaults, state them in the "
                                       "requirements, and call create_plan again without "
                                       "questions.", 0);
            }
            ui_newline();
            ui_info("[the model has questions before planning]");
            buf_puts(&ans, "The user answered your questions:\n");
            for (q = qs->u.kids.head; q; q = q->next) {
                char prompt[700], *a1;
                printf("  %sQ%d: %s%s\n", c_bold(), ++qi, json_str(q, "?"), c_reset());
                fflush(stdout);
                snprintf(prompt, sizeof prompt, "  > ");
                a1 = a->perm.readline(prompt);
                buf_printf(&ans, "Q%d: %s\nA: %s\n", qi, json_str(q, "?"),
                           a1 && *a1 ? a1 : "(no answer - choose a sensible default)");
                free(a1);
            }
            buf_puts(&ans, "Update the requirements accordingly and call create_plan again "
                           "without questions.");
            ui_tool_result("answered", 0);
            {
                json_value *r = tool_result(id, ans.p, 0);
                buf_free(&ans);
                return r;
            }
        }
    }
    if (!a->plan_type[0]) {
        const char *t = json_get_str(input, "type", NULL);
        const char *canon = t ? tplan_type_name(t) : NULL;
        if (!canon) {
            ui_tool_result("no plan type chosen", 1);
            return tool_result(id, "Choose the plan type first: call choose_plan_type (feature, "
                                   "bugfix, research, refactor ...).", 1);
        }
        tc_strlcpy(a->plan_type, canon, sizeof a->plan_type);
    }
    tp = tplan_new();
    tc_strlcpy(tp->type, a->plan_type, sizeof tp->type);
    {
        phase_t phases[TPLAN_MAX_PHASES], stages[TPLAN_MAX_STAGES];
        char *tmpl = tplan_template_for(a->plan_type, NULL);
        if (!tmpl) tmpl = xstrdup("");
        int np = tplan_parse_phases(tmpl, phases, TPLAN_MAX_PHASES);
        int ns = tplan_parse_stages(tmpl, stages, TPLAN_MAX_STAGES);
        free(tmpl);
        tplan_set_stages(tp, stages, ns);
        rc_plan = tplan_from_input(tp, input, phases, np, err, sizeof err);
    }
    if (rc_plan != 0) {
        tplan_free(tp);
        ui_tool_result(err, 1);
        return tool_result(id, err, 1);
    }
    tp->task = xstrdup(a->plan_task ? a->plan_task : "");
    if (a->plan_path[0]) {
        tc_strlcpy(jpath, a->plan_path, sizeof jpath); /* revision: same file */
    } else {
        int i;
        const char *q;
        int alnum = 0;
        for (q = fname; *q && *q != '.'; q++)
            if ((*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || (*q >= '0' && *q <= '9'))
                alnum = 1;
        plan_filename(alnum ? fname : tp->title, name, sizeof name);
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
        snprintf(err, sizeof err, "Error: cannot write %s", jpath);
        tplan_free(tp);
        ui_tool_result(err, 1);
        return tool_result(id, err, 1);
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

    if (!a->perm.interactive || !a->perm.readline) {
        snprintf(msg, sizeof msg,
                 "Plan saved to %s. Non-interactive session: it is not executed now (run "
                 "/plan resume to execute it). Tell the user where the plan is and stop.",
                 tp->path_md);
        tplan_free(tp);
        ui_tool_result(msg, 0);
        return tool_result(id, msg, 0);
    }
    for (;;) {
        ans = a->perm.readline("  Execute this plan? [y]es/[a]no / [n]o + feedback: ");
        if (!ans || strchr("yYaAjJnN", ans[0]) || !strncmp(ans, "ok", 2)) break;
        free(ans);
    }
    if (ans && ans[0] && (strchr("yYaAjJ", ans[0]) || !strncmp(ans, "ok", 2))) {
        free(ans);
        tplan_free(a->tp);
        a->tp = tp;
        a->plan_done_shown = 0;
        a->since_update = 0;
        agent_set_plan_mode(a, 0);
        if (strcmp(a->cfg->step_context, "keep") != 0) a->approved_reset = 1;
        first = tplan_current(tp);
        snprintf(msg, sizeof msg,
                 "The user approved the plan (%s). Plan mode is off and all tools are "
                 "available. Execute the plan step by step. Start now with step %d: %s. First "
                 "call update_step with id %d and status in_progress.",
                 tp->path_md, first ? first->id : 1, first ? first->title : "",
                 first ? first->id : 1);
        ui_tool_result("approved - executing", 0);
        return tool_result(id, msg, 0);
    }
    free(ans);
    tplan_free(tp);
    ans = a->perm.readline("  Feedback (empty = stop here): ");
    if (ans && *ans) {
        snprintf(msg, sizeof msg,
                 "The user did not approve the plan yet. Feedback: %s\nRevise the plan and "
                 "call create_plan again with the complete revised plan.", ans);
        ui_tool_result("revising", 0);
    } else {
        snprintf(msg, sizeof msg,
                 "The user did not approve the plan and gave no feedback. Do not implement "
                 "it. Briefly confirm that the plan is saved in %s and stop.", a->plan_path);
        ui_tool_result("not approved", 0);
    }
    free(ans);
    return tool_result(id, msg, 0);
}

static void next_step_hint(tplan_t *tp, buf_t *out)
{
    step_t *cur = tplan_current(tp);
    if (tp->review_pending) {
        buf_printf(out, " CHECKPOINT: phase \"%s\" is finished. Check the remaining steps "
                        "against your findings, then call confirm_plan with a summary of why "
                        "the plan still fits. If it does not fit, call update_step with "
                        "status blocked and the reason instead - the user decides.",
                   tp->review_phase);
        return;
    }
    if (!cur) {
        buf_puts(out, " All steps are done or skipped - give the user a short final summary.");
        return;
    }
    if (cur->status == STEP_ACTIVE)
        buf_printf(out, " Current step %d: %s (done when: %s).", cur->id, cur->title,
                   cur->done_when);
    else
        buf_printf(out, " Next: step %d: %s (done when: %s). Call update_step with id %d and "
                        "status in_progress, then do it.", cur->id, cur->title,
                   cur->done_when, cur->id);
}

static json_value *run_confirm_plan(agent_t *a, const char *id, const json_value *in)
{
    buf_t diff, msg;
    int changes;
    const char *summary = json_get_str(in, "summary", "");
    json_value *res;
    if (!a->tp->review_pending) {
        ui_tool_result("no checkpoint pending", 1);
        return tool_result(id, "No checkpoint is pending; continue with the current step.", 1);
    }
    buf_init(&diff);
    changes = tplan_diff(a->tp, &diff);
    buf_init(&msg);
    if (changes) {
        ui_info("[plan changes after %s]", a->tp->review_phase);
        fputs(diff.p, a->perm.interactive ? stdout : stderr);
        if (*summary) ui_info("  reason: %s", summary);
    }
    if (changes && a->perm.interactive && a->perm.readline) {
        char *ans;
        for (;;) {
            ans = a->perm.readline("  Accept the plan changes? [y]es/[a]no / [n]o + feedback: ");
            if (!ans || strchr("yYaAjJnN", ans[0]) || !strncmp(ans, "ok", 2)) break;
            free(ans);
        }
        if (!(ans && ans[0] && (strchr("yYaAjJ", ans[0]) || !strncmp(ans, "ok", 2)))) {
            char *fb;
            free(ans);
            fb = a->perm.readline("  Feedback: ");
            buf_printf(&msg, "The user did not accept the plan changes. Feedback: %s\nAdjust "
                             "the remaining steps and call confirm_plan again.",
                       fb && *fb ? fb : "(none)");
            free(fb);
            ui_tool_result("changes not accepted", 0);
            res = tool_result(id, msg.p, 0);
            buf_free(&msg);
            buf_free(&diff);
            return res;
        }
        free(ans);
    }
    tplan_confirm(a->tp);
    agent_plan_changed(a);
    agent_plan_show(a, 0);
    buf_printf(&msg, "Checkpoint confirmed (%d change%s).", changes, changes == 1 ? "" : "s");
    next_step_hint(a->tp, &msg);
    ui_tool_result(changes ? "plan changes accepted" : "plan unchanged - continuing", 0);
    res = tool_result(id, msg.p, 0);
    buf_free(&msg);
    buf_free(&diff);
    return res;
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

static json_value *run_step_tool(agent_t *a, const char *name, const char *id,
                                 const json_value *in)
{
    char err[1024];
    buf_t msg;
    int sid = (int)json_get_num(in, "id", 0), rc;
    json_value *res;
    if (!a->tp) {
        ui_tool_result("no active plan", 1);
        return tool_result(id, "There is no active plan.", 1);
    }
    if (!strcmp(name, "confirm_plan")) return run_confirm_plan(a, id, in);
    if (!strcmp(name, "verify_requirement")) {
        char m[300];
        if (tplan_verify_req(a->tp, json_get_str(in, "id", ""), json_get_str(in, "status", ""),
                             json_get_str(in, "evidence", ""), err, sizeof err) != 0) {
            ui_tool_result(err, 1);
            return tool_result(id, err, 1);
        }
        tplan_save(a->tp);
        snprintf(m, sizeof m, "Requirement %s: %s. %d/%d requirements verified or deferred.",
                 json_get_str(in, "id", ""), json_get_str(in, "status", ""),
                 tplan_reqs_verified(a->tp), a->tp->nreq);
        ui_tool_result(m, 0);
        return tool_result(id, m, 0);
    }
    if (!strcmp(name, "plan_note")) {
        const char *text = json_get_str(in, "text", "");
        if (!*text) {
            ui_tool_result("empty note", 1);
            return tool_result(id, "Error: 'text' is empty.", 1);
        }
        tplan_note(a->tp, text);
        tplan_save(a->tp);
        ui_tool_result("noted", 0);
        return tool_result(id, "Noted in the plan journal.", 0);
    }
    if (!strcmp(json_get_str(in, "status", ""), "skipped") && tplan_step(a->tp, sid) &&
        *json_get_str(in, "note", "")) {
        /* the approved plan belongs to the user: skipping a step needs their OK */
        const step_t *st = tplan_step(a->tp, sid);
        char m[600];
        int ok = 0;
        if (a->perm.interactive && a->perm.readline) {
            char q[700], *ans;
            ui_info("[the model wants to skip step %d: %s - %s]", st->id, st->title,
                    json_get_str(in, "note", ""));
            snprintf(q, sizeof q, "  Allow skipping step %d? [y]es/[n]o: ", st->id);
            ans = a->perm.readline(q);
            ok = ans && (strchr("yYaAjJ", ans[0]) || !strncmp(ans, "ok", 2));
            free(ans);
        }
        if (!ok) {
            snprintf(m, sizeof m, "%s skipping step %d. Carry out the step as planned. If it "
                     "really cannot be done, call update_step with status blocked and the "
                     "reason.", a->perm.interactive && a->perm.readline
                         ? "The user did not allow" : "Skipping needs the user's approval, "
                           "which cannot be asked in this non-interactive session - not",
                     st->id);
            ui_tool_result("skip not allowed", 1);
            return tool_result(id, m, 1);
        }
    }
    rc = tplan_update(a->tp, sid, json_get_str(in, "status", ""), json_get_str(in, "note", ""),
                      err, sizeof err);
    if (rc < 0) {
        ui_tool_result(err, 1);
        return tool_result(id, err, 1);
    }
    agent_plan_changed(a);
    agent_plan_show(a, 0);
    buf_init(&msg);
    buf_printf(&msg, "Step %d is now %s.", sid, json_get_str(in, "status", ""));
    if (tplan_blocked(a->tp))
        buf_puts(&msg, " The plan is blocked: explain to the user what you need and stop.");
    else
        next_step_hint(a->tp, &msg);
    res = tool_result(id, msg.p, 0);
    buf_free(&msg);
    return res;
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
        if (ex) snprintf(line, sizeof line, "ran `%s` -> exit %d", c, atoi(ex + 11));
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
    int rc;
    json_value *res;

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

    if (strcmp(name, "choose_plan_type") == 0) {
        const char *t = json_get_str(input, "type", ""), *canon = tplan_type_name(t);
        char m[300];
        if (!a->plan_mode) {
            ui_tool_result("not in plan mode", 1);
            return tool_result(id, "Plan mode is not active.", 1);
        }
        if (!canon) {
            buf_t cat;
            json_value *r;
            buf_init(&cat);
            buf_printf(&cat, "Unknown plan type \"%s\". Available:\n", t);
            tplan_types_catalogue(&cat);
            ui_tool_result("unknown type", 1);
            r = tool_result(id, cat.p, 1);
            buf_free(&cat);
            return r;
        }
        tc_strlcpy(a->plan_type, canon, sizeof a->plan_type);
        snprintf(m, sizeof m, "Plan type: %s. Its template is now in your instructions - follow "
                              "it and call create_plan.", canon);
        ui_tool_result(m, 0);
        return tool_result(id, m, 0);
    }
    if (strcmp(name, PLAN_TOOL_NAME) == 0) return run_create_plan(a, id, input);
    if (!strcmp(name, "update_step") || !strcmp(name, "add_step") || !strcmp(name, "edit_step") ||
        !strcmp(name, "revise_plan") || !strcmp(name, "confirm_plan") ||
        !strcmp(name, "plan_note") || !strcmp(name, "verify_requirement")) {
        if (!strcmp(name, "add_step") || !strcmp(name, "edit_step") ||
            !strcmp(name, "revise_plan")) {
            const char *m = "Not available: the plan is approved and fixed. Carry out the "
                            "current step. If the plan really cannot be followed, call "
                            "update_step with status blocked and the reason - the user decides.";
            ui_tool_result("plan is fixed", 1);
            return tool_result(id, m, 1);
        }
        if (a->plan_mode) { /* a new plan is being prepared; the old one is set aside */
            const char *m = "Plan mode: you are preparing a NEW plan for the latest request. "
                            "The previous plan is set aside and cannot be changed now. Explore "
                            "with read-only tools, then call create_plan for the new task.";
            ui_tool_result("not available in plan mode", 1);
            return tool_result(id, m, 1);
        }
        return run_step_tool(a, name, id, input);
    }
    a->since_update++;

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
    if (!tool_in_groups(name, a->tool_groups)) {
        char m[400];
        snprintf(m, sizeof m, "Tool '%s' is not available in the current plan phase (%s); "
                 "available tool groups: %s. Use those, or finish this step with update_step "
                 "- the next phase may offer it.", name, a->groups_phase, a->tool_groups);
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
                        "change the plan. Use update_step, edit_step, add_step or revise_plan.";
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
        return tool_result(id, reason, 1);
    }
    buf_init(&out);
    rc = t->run(input, &out);
    if (a->tp && !a->plan_mode) journal_tool(a, name, input, rc, buf_str(&out));
    tool_truncate(&out, 100000);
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
        if (cur) a->think_step = cur->id;
        if (stuck) return LLM_THINK_OFF; /* looping or cut off: act, do not deliberate */
        if (turn == 0 || a->plan_mode || a->tool_err || new_step) return LLM_THINK_ON;
        if (a->tp && a->tp->review_pending) return LLM_THINK_ON;
        if (ph && (ph->doc[0] || ph->readcode || ph->review || ph->verify))
            return LLM_THINK_ON;
    }
    return LLM_THINK_OFF;
}

/* Output limit for command results: ~15% of the context (bytes ~ 4 x tokens). */
static void set_output_limit(agent_t *a)
{
    profile_t *p = config_active(a->cfg);
    long lim = p->context_limit > 0 ? p->context_limit * 4 * 15 / 100 : 30000;
    if (lim > 30000) lim = 30000;
    if (lim < 6000) lim = 6000;
    tool_set_output_limit((size_t)lim);
}

/* step_context: after a plan step is finished, replace the conversation by a short
   restart message; the plan status (steps, journal, notes, current step) is appended
   to it at send time. fresh = always, auto = when the context is large or small-sized
   models, keep = never. Returns 1 if reset. */
static int maybe_step_reset(agent_t *a, const json_value *last_assistant, int finished_step)
{
    profile_t *p = config_active(a->cfg);
    const char *mode = a->cfg->step_context;
    const json_value *blk;
    buf_t m, said;
    int fresh;
    if (!a->tp || a->plan_mode || !tplan_is_open(a->tp) || tplan_blocked(a->tp)) return 0;
    if (a->tp->review_pending) return 0; /* the checkpoint needs the analysis in context */
    if (!strcmp(mode, "keep")) return 0;
    fresh = !strcmp(mode, "fresh");
    if (!fresh) {
        if (p->context_limit <= 0 || a->last_context < 6000) return 0;
        if (!(p->context_limit <= 40000 ||
              a->last_context * 100 >= (long long)p->context_limit * 40))
            return 0;
    }
    buf_init(&said);
    if (last_assistant && json_get(last_assistant, "content")) {
        for (blk = json_get(last_assistant, "content")->u.kids.head; blk; blk = blk->next)
            if (!strcmp(json_get_str(blk, "type", ""), "text"))
                buf_puts(&said, json_get_str(blk, "text", ""));
    }
    tool_truncate(&said, 1500);
    buf_init(&m);
    buf_printf(&m,
        "[tinycode: plan step %d is finished. The conversation was cleared to keep the "
        "context small; nothing is lost: the <plan_status> block below has all steps, the "
        "journal (files changed, commands run, your notes) and the current step.]\n\n"
        "Original task:\n%s\n\nPlan: %s\n",
        finished_step, a->tp->task ? a->tp->task : "", a->tp->path_md);
    if (said.len) buf_printf(&m, "\nYour last message before the reset:\n%s\n", said.p);
    buf_puts(&m, "\nFiles you read earlier are no longer in the context: re-read what you "
                 "need before editing. Continue with the current step now.");
    ui_info("[step %d done - context cleared (%lld tokens), continuing from the plan "
            "journal; step_context=%s]", finished_step, a->last_context, mode);
    json_free(a->messages);
    a->messages = json_array();
    append_user_text(a, m.p);
    a->last_context = 0;
    a->context_resets++;
    buf_free(&m);
    buf_free(&said);
    return 1;
}

/* After the user approved a plan: drop the planning conversation (exploration, drafts)
   and start execution from the plan alone. The tools and the system prompt change at
   this moment anyway, so the prompt cache is lost regardless - a short context makes
   that prefill cheap. */
static void approval_reset(agent_t *a)
{
    buf_t m;
    step_t *first = a->tp ? tplan_current(a->tp) : NULL;
    a->approved_reset = 0;
    if (!a->tp) return;
    buf_init(&m);
    buf_printf(&m,
        "[tinycode: the user approved the plan. The planning conversation was cleared; the "
        "approved plan with all steps is in the plan status at the end of this message.]\n\n"
        "Original task:\n%s\n\nPlan: %s\n\nFiles you read while planning are no longer in "
        "the context: re-read what you need before editing. Start now with step %d: %s. "
        "First call update_step with id %d and status in_progress.",
        a->tp->task ? a->tp->task : "", a->tp->path_md, first ? first->id : 1,
        first ? first->title : "", first ? first->id : 1);
    ui_info("[plan approved - planning conversation cleared (%lld tokens), executing from "
            "the plan]", a->last_context);
    json_free(a->messages);
    a->messages = json_array();
    append_user_text(a, m.p);
    a->last_context = 0;
    a->context_resets++;
    buf_free(&m);
}

static void agent_record_speed(agent_t *a, const llm_result *res)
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
}

static double gen_rate(long long out, long long ms)
{
    return ms > 0 ? (double)out * 1000.0 / (double)ms : 0.0;
}

static int run_loop(agent_t *a)
{
    int turn, loops = 0, cutoffs = 0, idle = 0, same = 0, silent = 0;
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
            return 0;
        }
        llm_request req;
        llm_result res;
        json_value *msg, *blk, *results;
        char *system, *status;
        int rc, ntools = 0, interrupted = 0, hit_limit;

        int done_before, step_before, progressed;
        agent_update_tools(a); /* plan phase may have changed the tool groups */
        set_output_limit(a);
        system = agent_system_prompt(a);
        status = agent_plan_status(a);
        memset(&req, 0, sizeof req);
        req.system = system;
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
        add_usage(a, &res.usage);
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
        done_before = a->tp ? tplan_done_count(a->tp) : 0;
        step_before = a->tp && tplan_current(a->tp) ? tplan_current(a->tp)->id : 0;
        a->tool_err = 0;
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
                if (same >= 2) { /* third identical call in a row */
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
        if (a->tp && (tplan_done_count(a->tp) != done_before ||
                      (tplan_current(a->tp) ? tplan_current(a->tp)->id : 0) != step_before))
            progressed = 1;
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
        if (a->tp && tplan_is_open(a->tp) && !a->plan_mode && a->cfg->plan_remind > 0 &&
            a->since_update >= a->cfg->plan_remind) {
            step_t *cur = tplan_current(a->tp);
            buf_t r;
            json_value *tb = json_object();
            buf_init(&r);
            if (cur)
                buf_printf(&r, "<reminder>You are on plan step %d: %s (done when: %s). If it "
                               "is complete, call update_step with id %d, status done and the "
                               "evidence in note. Otherwise keep working on it.</reminder>",
                           cur->id, cur->title, cur->done_when, cur->id);
            json_set(tb, "type", json_string("text"));
            json_set(tb, "text", json_string(buf_str(&r)));
            json_push(results, tb);
            buf_free(&r);
            a->since_update = 0;
            ui_info("[reminded the model of step %d]", cur ? cur->id : 0);
        }
        append_user_blocks(a, results);
        if (interrupted) {
            ui_info("[interrupted]");
            return LLM_EINTR;
        }
        if (a->approved_reset) {
            approval_reset(a);
            continue;
        }
        if (a->tp && tplan_done_count(a->tp) > done_before &&
            maybe_step_reset(a, msg, step_before))
            continue;
        if (over_threshold(a)) {
            ui_info("[context %lld / %ld tokens reached %d%% - compacting before continuing]",
                    a->last_context, p->context_limit, a->cfg->compact_at);
            if (agent_compact(a, "The task is still in progress: describe exactly what remains "
                                 "to be done so work can continue.") == 0)
                append_user_text(a, "Continue the task from where you left off.");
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

int agent_user_turn(agent_t *a, const char *text)
{
    int rc;
    tc_interrupted = 0;
    agent_detect_context(a);
    if (a->plan_mode && is_approval(text)) {
        buf_t t;
        buf_init(&t);
        buf_printf(&t, "%s\n\n(The user approves. Call create_plan now with the complete "
                       "plan - it saves the plan and switches to implementation.)", text);
        append_user_message(a, t.p);
        buf_free(&t);
    } else {
        append_user_message(a, text);
    }
    rc = run_loop(a);
    if (rc == 0) maybe_autocompact(a);
    if (rc == 0 && a->tp && !a->plan_mode) rc = agent_plan_continue(a);
    return rc;
}

int agent_plan_continue(agent_t *a)
{
    int i, rc = 0, last_done = a->tp ? tplan_done_count(a->tp) : 0;
    /* goal_max_turns counts continuation nudges without a finished step */
    for (i = 0; a->tp && tplan_is_open(a->tp) && !tplan_blocked(a->tp) &&
                i < a->cfg->goal_max_turns; i++) {
        step_t *cur = tplan_current(a->tp);
        buf_t m;
        if (tplan_done_count(a->tp) > last_done) {
            last_done = tplan_done_count(a->tp);
            i = 0;
        }
        if (tc_interrupted) return LLM_EINTR;
        buf_init(&m);
        buf_printf(&m, "Continue executing the plan.");
        next_step_hint(a->tp, &m);
        ui_info("[plan %d/%d: continuing with step %d]", tplan_done_count(a->tp), a->tp->n,
                cur ? cur->id : 0);
        append_user_text(a, m.p);
        buf_free(&m);
        rc = run_loop(a);
        if (rc != 0) return rc;
        maybe_autocompact(a);
    }
    if (a->tp && tplan_blocked(a->tp)) {
        step_t *b = tplan_blocked(a->tp);
        ui_info("[plan blocked at step %d: %s] - reply to help, then /plan resume", b->id,
                b->note);
    } else if (a->tp && tplan_is_open(a->tp)) {
        ui_info("[plan: paused after %d continuation rounds - /plan resume to go on]",
                a->cfg->goal_max_turns);
    } else if (a->tp && !a->plan_done_shown) {
        a->plan_done_shown = 1;
        ui_info("[plan complete: %s (%s)]", a->tp->title, a->tp->path_md);
    }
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
    int rc;
    profile_t *p = config_active(a->cfg);

    if (json_count(a->messages) == 0) {
        ui_info("nothing to compact");
        return 0;
    }
    /* history must end with an assistant turn before we add the request */
    msgs = json_clone(a->messages);
    buf_init(&prompt);
    buf_puts(&prompt,
        "Summarize this conversation so it can be continued in a new session. Do not "
        "call any tools. Include: the user's requests and intent, key decisions, files "
        "read or changed (with paths), the current state of the work, errors and how "
        "they were resolved, and the next steps. Be thorough but concise.");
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
    status = agent_plan_status(a); /* the summary should know the plan state too */
    memset(&req, 0, sizeof req);
    req.system = system;
    req.tools = a->tools;
    req.messages = msgs;
    req.tail_note = status;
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
    add_usage(a, &res.usage);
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
    agent_clear(a);
    {
        buf_t t;
        buf_init(&t);
        buf_puts(&t, "This session continues an earlier conversation. Summary of it:\n\n");
        buf_append(&t, summary.p, summary.len);
        append_user_text(a, t.p);
        buf_free(&t);
    }
    a->last_context = 0;
    ui_info("[conversation compacted: %lu chars of summary]", (unsigned long)summary.len);
    buf_free(&summary);
    return 0;
}
