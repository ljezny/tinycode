/* commands.c - slash commands */
#include "commands.h"
#include "compat.h"
#include "http.h"
#include "skills.h"
#include "ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *INIT_PROMPT =
    "Analyze this codebase and create a TINYCODE.md file in the current directory. "
    "It is read by future tinycode sessions as project instructions. Include: a short "
    "project overview, how to build, run and test (exact commands), the code layout "
    "(important directories and files), and coding conventions you observe. Keep it "
    "concise (under 80 lines). If TINYCODE.md already exists, improve it instead of "
    "starting over.";

static void print_help(void)
{
    printf("%sCommands:%s\n", c_bold(), c_reset());
    printf("  /help                    show this help\n");
    printf("  /clear                   clear the conversation\n");
    printf("  /compact [instructions]  summarize the conversation to free context\n");
    printf("  /goal <text>             work autonomously until the goal is done\n");
    printf("  /goal                    show the current goal;  /goal clear  removes it\n");
    printf("  /plan <task>             structured plan (read-only), approve, then step-by-step execution\n");
    printf("  /plan, /plan off         toggle / leave plan mode\n");
    printf("  /plan resume [name]      load a saved plan (default: latest) and continue it\n");
    printf("  /plan load [name]        load a saved plan without running it (then /todo, /plan resume)\n");
    printf("  /plan [type] <task>      type: feature, bug, research, refactor (default: model picks)\n");
    printf("  /plan types              list plan types;  /plan template [type]  edit a template\n");
    printf("  /todo                    show the plan;  /todo done|undo|skip <n> [note], /todo add <title>\n");
    printf("  /skills                  list skills; /<skill> [args] runs one\n");
    printf("  /image <path> [text]     attach an image (or write @path / drag a file into a message)\n");
    printf("  /paste [text]            attach the image from the clipboard\n");
    printf("  /model                   pick a model from all servers (Ollama + Anthropic)\n");
    printf("  /model <name|number>     set the model (profile:<name> also switches profile)\n");
    printf("  /profile [name]          show or switch endpoint profile\n");
    printf("  /models                  list models available on the active profile\n");
    printf("  /mode [ask|auto]         permission mode for write/edit/bash\n");
    printf("  /context                 context window size and usage\n");
    printf("  /trust [on|off|always|forget]  free hand inside this folder (workspace)\n");
    printf("  /cost                    token usage and estimated cost\n");
    printf("  /init                    create TINYCODE.md with project notes\n");
    printf("  /exit                    quit\n");
    printf("Input: end a line with \\ to continue on the next line. Ctrl-C interrupts.\n");
}

static void print_profiles(agent_t *a)
{
    int i;
    for (i = 0; i < a->cfg->nprofiles; i++) {
        profile_t *p = &a->cfg->profiles[i];
        int act = strcmp(p->name, a->cfg->active) == 0;
        printf("%s %-10s %s  model=%s%s\n", act ? "*" : " ", p->name, p->base_url, p->model,
               (p->require_key && !p->api_key[0]) ? "  (no API key)" : "");
    }
}

/* Fetch "id\tlabel\n" lines for one profile's server. */
static int list_models_profile(const profile_t *p, buf_t *out, char *err, unsigned long errlen)
{
    char url[700], keyhdr[300];
    const char *hdrs[4];
    http_response resp;
    json_value *j, *arr, *m;
    int rc, nh = 0, ollama = !p->require_key;
    char perr[128];

    if (ollama) {
        snprintf(url, sizeof url, "%s/api/tags", p->base_url);
    } else {
        if (!p->api_key[0]) {
            snprintf(err, errlen, "no API key");
            return -1;
        }
        snprintf(url, sizeof url, "%s/v1/models?limit=100", p->base_url);
        snprintf(keyhdr, sizeof keyhdr, "x-api-key: %s", p->api_key);
        hdrs[nh++] = keyhdr;
        hdrs[nh++] = "anthropic-version: 2023-06-01";
    }
    hdrs[nh] = NULL;
    http_response_init(&resp);
    rc = http_request("GET", url, hdrs, NULL, 0, NULL, NULL, &resp, 15000, err, errlen);
    if (rc != 0) {
        http_response_free(&resp);
        return -1;
    }
    if (resp.status != 200) {
        snprintf(err, errlen, "HTTP %d: %.200s", resp.status, buf_str(&resp.body));
        http_response_free(&resp);
        return -1;
    }
    j = json_parse(buf_str(&resp.body), resp.body.len, perr, sizeof perr);
    http_response_free(&resp);
    if (!j) {
        snprintf(err, errlen, "invalid JSON: %s", perr);
        return -1;
    }
    arr = json_get(j, ollama ? "models" : "data");
    for (m = arr ? arr->u.kids.head : NULL; m; m = m->next) {
        const char *id = json_get_str(m, ollama ? "name" : "id", NULL);
        const char *label = ollama ? json_get_str(json_get(m, "details"), "parameter_size", "")
                                   : json_get_str(m, "display_name", "");
        if (id) buf_printf(out, "%s\t%s\n", id, label ? label : "");
    }
    json_free(j);
    return 0;
}

int command_list_models(agent_t *a, buf_t *out, char *err, unsigned long errlen)
{
    buf_t raw;
    const char *s;
    buf_init(&raw);
    if (list_models_profile(config_active(a->cfg), &raw, err, errlen) != 0) {
        buf_free(&raw);
        return -1;
    }
    for (s = buf_str(&raw); *s;) {
        const char *tab = strchr(s, '\t'), *nl = strchr(s, '\n');
        if (!nl) break;
        buf_append(out, s, (size_t)((tab && tab < nl ? tab : nl) - s));
        buf_putc(out, '\n');
        s = nl + 1;
    }
    buf_free(&raw);
    return 0;
}

/* ---- /model picker ---- */

typedef struct {
    char profile[32];
    char model[160];
} model_choice;

#define MAX_CHOICES 200
static model_choice choices[MAX_CHOICES];
static int nchoices = 0;

static void apply_choice(agent_t *a, const model_choice *c)
{
    profile_t *p = config_profile(a->cfg, c->profile);
    if (!p) return;
    tc_strlcpy(a->cfg->active, p->name, sizeof a->cfg->active);
    tc_strlcpy(p->model, c->model, sizeof p->model);
    printf("switched to %s (profile %s)\n", p->model, p->name);
}

static void model_picker(agent_t *a)
{
    profile_t *cur = config_active(a->cfg);
    int i, k;
    nchoices = 0;
    printf("current: model %s (profile %s)\n", cur->model, cur->name);
    for (i = 0; i < a->cfg->nprofiles; i++) {
        profile_t *p = &a->cfg->profiles[i];
        buf_t raw;
        char err[512];
        const char *s;
        int dup = 0;
        for (k = 0; k < i; k++)
            if (strcmp(a->cfg->profiles[k].base_url, p->base_url) == 0) dup = 1;
        if (dup) continue; /* same server already listed */
        buf_init(&raw);
        printf("%s%s%s %s(%s)%s\n", c_bold(), p->require_key ? "Anthropic API" : "Ollama",
               c_reset(), c_dim(), p->base_url, c_reset());
        if (list_models_profile(p, &raw, err, sizeof err) != 0) {
            printf("    %s(%s)%s\n", c_dim(), err, c_reset());
            buf_free(&raw);
            continue;
        }
        for (s = buf_str(&raw); *s && nchoices < MAX_CHOICES;) {
            const char *tab = strchr(s, '\t'), *nl = strchr(s, '\n');
            model_choice *c;
            const profile_t *owner = p;
            char label[128];
            size_t n;
            if (!nl || !tab || tab > nl) break;
            c = &choices[nchoices];
            n = (size_t)(tab - s);
            if (n >= sizeof c->model) n = sizeof c->model - 1;
            memcpy(c->model, s, n);
            c->model[n] = 0;
            n = (size_t)(nl - tab - 1);
            if (n >= sizeof label) n = sizeof label - 1;
            memcpy(label, tab + 1, n);
            label[n] = 0;
            /* a profile configured for exactly this model on this server wins */
            for (k = 0; k < a->cfg->nprofiles; k++)
                if (strcmp(a->cfg->profiles[k].base_url, p->base_url) == 0 &&
                    strcmp(a->cfg->profiles[k].model, c->model) == 0)
                    owner = &a->cfg->profiles[k];
            tc_strlcpy(c->profile, owner->name, sizeof c->profile);
            nchoices++;
            printf("  %s%2d) %-40s %s%-24s%s %s[%s]%s\n",
                   (owner == cur && strcmp(cur->model, c->model) == 0) ? "*" : " ", nchoices,
                   c->model, c_dim(), label, c_reset(), c_dim(), owner->name, c_reset());
            s = nl + 1;
        }
        buf_free(&raw);
    }
    if (!nchoices) {
        printf("no models found\n");
        return;
    }
    if (a->perm.interactive && a->perm.readline) {
        char prompt[64], *ans;
        int pick;
        snprintf(prompt, sizeof prompt, "Select model [1-%d, Enter = keep]: ", nchoices);
        ans = a->perm.readline(prompt);
        pick = ans ? atoi(ans) : 0;
        if (pick >= 1 && pick <= nchoices) apply_choice(a, &choices[pick - 1]);
        else printf("kept %s\n", cur->model);
        free(ans);
    } else {
        printf("use /model <number> or /model <name> to switch\n");
    }
}

static const char *skip_ws(const char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    return s;
}

static void set_model(agent_t *a, const char *arg)
{
    const char *colon = strchr(arg, ':');
    if (colon) {
        char pname[32];
        size_t n = (size_t)(colon - arg);
        if (n < sizeof pname) {
            profile_t *p;
            memcpy(pname, arg, n);
            pname[n] = 0;
            p = config_profile(a->cfg, pname);
            if (p) {
                tc_strlcpy(a->cfg->active, pname, sizeof a->cfg->active);
                tc_strlcpy(p->model, colon + 1, sizeof p->model);
                printf("profile %s, model %s\n", p->name, p->model);
                return;
            }
        }
    }
    tc_strlcpy(config_active(a->cfg)->model, arg, sizeof config_active(a->cfg)->model);
    printf("model set to %s (profile %s)\n", arg, a->cfg->active);
}

int command_run(agent_t *a, const char *line)
{
    char cmd[32];
    const char *arg;
    size_t n = 0;

    line++; /* skip '/' */
    while (line[n] && line[n] != ' ' && line[n] != '\t' && n < sizeof cmd - 1) {
        cmd[n] = line[n];
        n++;
    }
    cmd[n] = 0;
    arg = skip_ws(line + n);

    if (!strcmp(cmd, "help") || !strcmp(cmd, "?")) {
        print_help();
    } else if (!strcmp(cmd, "exit") || !strcmp(cmd, "quit") || !strcmp(cmd, "q")) {
        return CMD_EXIT;
    } else if (!strcmp(cmd, "clear")) {
        agent_clear(a);
        printf("conversation cleared\n");
    } else if (!strcmp(cmd, "compact")) {
        return agent_compact(a, arg) == 0 ? CMD_OK : CMD_ERROR;
    } else if (!strcmp(cmd, "goal")) {
        if (!*arg) {
            if (a->goal) printf("goal: %s\n", a->goal);
            else printf("no active goal (usage: /goal <text>)\n");
        } else if (!strcmp(arg, "clear")) {
            agent_goal_clear(a);
            printf("goal cleared\n");
        } else {
            int rc = agent_goal(a, arg);
            return rc == 0 ? CMD_OK : CMD_ERROR;
        }
    } else if (!strcmp(cmd, "plan")) {
        if (!*arg) {
            agent_set_plan_mode(a, !a->plan_mode);
            if (a->plan_mode) printf("plan mode on (read-only; plans are saved to %s/)\n",
                                     a->cfg->plans_dir);
            else printf("plan mode off\n");
        } else if (!strcmp(arg, "off")) {
            agent_set_plan_mode(a, 0);
            printf("plan mode off\n");
        } else if (!strcmp(arg, "on")) {
            agent_set_plan_mode(a, 1);
            printf("plan mode on\n");
        } else if (!strncmp(arg, "resume", 6) && (arg[6] == 0 || arg[6] == ' ')) {
            const char *name = arg + 6;
            int rc;
            while (*name == ' ') name++;
            if (agent_plan_load(a, name) != 0) return CMD_ERROR;
            if (!tplan_is_open(a->tp)) {
                printf("plan is already complete\n");
                return CMD_OK;
            }
            rc = agent_plan_continue(a);
            return rc == 0 ? CMD_OK : CMD_ERROR;
        } else if (!strncmp(arg, "load", 4) && (arg[4] == 0 || arg[4] == ' ')) {
            const char *name = arg + 4;
            while (*name == ' ') name++;
            return agent_plan_load(a, name) == 0 ? CMD_OK : CMD_ERROR;
        } else if (!strcmp(arg, "types")) {
            buf_t cat;
            buf_init(&cat);
            tplan_types_catalogue(&cat);
            fputs(buf_str(&cat), stdout);
            buf_free(&cat);
        } else if (!strncmp(arg, "template", 8) && (arg[8] == 0 || arg[8] == ' ')) {
            const char *src = "built-in", *home = getenv("HOME"), *ty = arg + 8, *canon;
            char *t;
            while (*ty == ' ') ty++;
            canon = *ty ? tplan_type_name(ty) : "feature";
            if (!canon) {
                printf("unknown plan type '%s' (see /plan types)\n", ty);
                return CMD_ERROR;
            }
            t = tplan_template_for(canon, &src);
            if (!t) t = xstrdup("");
            if (!strcmp(src, "built-in") && home) {
                char path[1100];
                snprintf(path, sizeof path, "%s/.tinycode/plan-templates/%s.md", home, canon);
                tc_mkdirs_for(path);
                if (tc_write_file(path, t, strlen(t)) == 0) {
                    printf("created %s from the built-in template - edit it to change how "
                           "plans are structured\n\n", path);
                    src = path;
                }
            } else {
                printf("template: %s\n\n", src);
            }
            fputs(t, stdout);
            free(t);
        } else {
            /* "/plan bug <task>": optional plan type as the first word */
            char first[40];
            const char *rest = arg, *canon = NULL;
            size_t n = 0;
            while (arg[n] && arg[n] != ' ' && n < sizeof first - 1) { first[n] = arg[n]; n++; }
            first[n] = 0;
            if (arg[n] == ' ') {
                canon = tplan_type_name(first);
                if (canon) {
                    rest = arg + n;
                    while (*rest == ' ') rest++;
                }
            }
            if (a->tp && tplan_is_open(a->tp)) {
                char slug[300];
                const char *b = strrchr(a->tp->path_json, '/');
                size_t l;
                tc_strlcpy(slug, b ? b + 1 : a->tp->path_json, sizeof slug);
                l = strlen(slug);
                if (l > 5 && !strcmp(slug + l - 5, ".json")) slug[l - 5] = 0;
                printf("previous plan \"%s\" (%d/%d) set aside - /plan resume %s continues it\n",
                       a->tp->title, tplan_done_count(a->tp), a->tp->n, slug);
            }
            free(a->plan_task);
            a->plan_task = xstrdup(rest);
            agent_set_plan_mode(a, 1);
            a->plan_path[0] = 0; /* a new request, not feedback on the last plan */
            a->plan_type[0] = 0;
            if (canon) {
                tc_strlcpy(a->plan_type, canon, sizeof a->plan_type);
                printf("plan type: %s\n", canon);
            }
            return agent_user_turn(a, rest) == 0 ? CMD_OK : CMD_ERROR;
        }
    } else if (!strcmp(cmd, "todo")) {
        char sub[16], note[1024];
        int id = 0, n = 0;
        char err[512];
        sub[0] = note[0] = 0;
        sscanf(arg, "%15s %d %n", sub, &id, &n);
        if (!a->tp) {
            agent_plan_show(a, 0);
            return *arg ? CMD_ERROR : CMD_OK;
        }
        if (!*arg || !strcmp(sub, "ls") || !strcmp(sub, "show")) {
            agent_plan_show(a, 1);
            return CMD_OK;
        }
        if (!strcmp(sub, "add")) {
            const char *title = arg + 3, *bar;
            char t[512];
            while (*title == ' ') title++;
            bar = strchr(title, '|');
            tc_strlcpy(t, title, bar && (size_t)(bar - title) < sizeof t ? (size_t)(bar - title) + 1
                                                                         : sizeof t);
            if (!*t) {
                printf("usage: /todo add <title> [| done when]\n");
                return CMD_ERROR;
            }
            if (tplan_add(a->tp, 0, t, "", bar ? bar + 1 : "checked by the user", err,
                          sizeof err) < 0) {
                printf("%s\n", err);
                return CMD_ERROR;
            }
        } else if (!strcmp(sub, "clear")) {
            tplan_free(a->tp);
            a->tp = NULL;
            agent_update_tools(a);
            printf("plan detached (files are kept)\n");
            return CMD_OK;
        } else if (id > 0 && (!strcmp(sub, "done") || !strcmp(sub, "skip") ||
                              !strcmp(sub, "undo") || !strcmp(sub, "start"))) {
            const char *st = !strcmp(sub, "done") ? "done" : !strcmp(sub, "skip") ? "skipped"
                             : !strcmp(sub, "start") ? "in_progress" : "pending";
            tc_strlcpy(note, n > 0 ? arg + n : "", sizeof note);
            if (!*note && strcmp(st, "done") == 0) tc_strlcpy(note, "marked done by the user", sizeof note);
            if (!*note && strcmp(st, "skipped") == 0) tc_strlcpy(note, "skipped by the user", sizeof note);
            if (tplan_update(a->tp, id, st, note, err, sizeof err) != 0) {
                printf("%s\n", err);
                return CMD_ERROR;
            }
        } else {
            printf("usage: /todo [show] | done|undo|skip|start <n> [note] | add <title> [| done "
                   "when] | clear\n");
            return CMD_ERROR;
        }
        agent_plan_changed(a);
        agent_plan_show(a, 0);
    } else if (!strcmp(cmd, "image") || !strcmp(cmd, "paste")) {
        const char *text = arg;
        if (!strcmp(cmd, "image")) {
            char path[1024];
            size_t n = 0;
            if (!*arg) {
                printf("usage: /image <path> [message]\n");
                return CMD_ERROR;
            }
            if (*arg == '"' || *arg == '\'') { /* quoted path */
                char q = *arg++;
                while (arg[n] && arg[n] != q && n < sizeof path - 1) { path[n] = arg[n]; n++; }
                path[n] = 0;
                text = arg[n] ? arg + n + 1 : arg + n;
            } else {
                while (arg[n] && arg[n] != ' ' && n < sizeof path - 1) {
                    if (arg[n] == '\\' && arg[n + 1]) arg++;
                    path[n] = arg[n];
                    n++;
                }
                path[n] = 0;
                text = arg + n;
            }
            while (*text == ' ') text++;
            if (agent_attach_image(a, path) != 0) return CMD_ERROR;
        } else if (agent_attach_clipboard(a) != 0) {
            return CMD_ERROR;
        }
        if (*text) return agent_user_turn(a, text) == 0 ? CMD_OK : CMD_ERROR;
    } else if (!strcmp(cmd, "skills")) {
        int i, n = skills_reload();
        agent_update_tools(a);
        if (!n) printf("no skills (add ~/.tinycode/skills/<name>/SKILL.md or "
                       ".tinycode/skills/<name>/SKILL.md)\n");
        for (i = 0; i < n; i++) {
            const skill_t *sk = skills_at(i);
            printf("  /%-16s %s%s\n", sk->name, sk->description, sk->project ? " (project)" : "");
        }
    } else if (!strcmp(cmd, "model")) {
        if (!*arg) {
            model_picker(a);
        } else if (arg[0] >= '0' && arg[0] <= '9' && strspn(arg, "0123456789") == strlen(arg)) {
            int pick = atoi(arg);
            if (!nchoices) {
                printf("run /model first to list the models\n");
                return CMD_ERROR;
            }
            if (pick < 1 || pick > nchoices) {
                printf("choose 1-%d\n", nchoices);
                return CMD_ERROR;
            }
            apply_choice(a, &choices[pick - 1]);
        } else {
            set_model(a, arg);
        }
    } else if (!strcmp(cmd, "profile") || !strcmp(cmd, "provider")) {
        if (!*arg) {
            print_profiles(a);
        } else if (config_profile(a->cfg, arg)) {
            tc_strlcpy(a->cfg->active, arg, sizeof a->cfg->active);
            printf("switched to profile %s (model %s)\n", arg, config_active(a->cfg)->model);
        } else {
            printf("unknown profile '%s'\n", arg);
            print_profiles(a);
            return CMD_ERROR;
        }
    } else if (!strcmp(cmd, "models")) {
        buf_t out;
        char err[512];
        buf_init(&out);
        if (command_list_models(a, &out, err, sizeof err) != 0) {
            ui_error("cannot list models: %s", err);
            buf_free(&out);
            return CMD_ERROR;
        }
        fputs(out.len ? out.p : "(no models)\n", stdout);
        buf_free(&out);
    } else if (!strcmp(cmd, "mode")) {
        if (!strcmp(arg, "auto")) a->perm.auto_mode = 1;
        else if (!strcmp(arg, "ask")) a->perm.auto_mode = 0;
        else if (*arg) {
            printf("usage: /mode ask|auto\n");
            return CMD_ERROR;
        }
        printf("permission mode: %s\n", a->perm.auto_mode ? "auto" : "ask");
    } else if (!strcmp(cmd, "context")) {
        agent_detect_context(a);
        agent_print_context(a, 1);
    } else if (!strcmp(cmd, "trust")) {
        char cwd[2048];
        if (!getcwd(cwd, sizeof cwd)) tc_strlcpy(cwd, ".", sizeof cwd);
        if (!strcmp(arg, "off")) {
            perm_set_workspace(&a->perm, NULL, 0);
        } else if (!strcmp(arg, "forget")) {
            perm_trust_dir(cwd, 0);
            perm_set_workspace(&a->perm, NULL, 0);
            printf("removed %s from ~/.tinycode/trusted\n", cwd);
        } else if (!strcmp(arg, "always")) {
            perm_trust_dir(cwd, 1);
            perm_set_workspace(&a->perm, cwd, 1);
        } else if (!strcmp(arg, "on") || !*arg) {
            if (*arg || !a->perm.trusted) perm_set_workspace(&a->perm, cwd, 1);
        }
        if (a->perm.trusted)
            printf("workspace: free hand inside %s; outside it tinycode asks%s\n", a->perm.root,
                   perm_is_trusted_dir(cwd) ? " (remembered: /trust forget)" :
                   " (this session; /trust always to remember)");
        else
            printf("workspace mode off: every change needs approval (mode %s)\n",
                   a->perm.auto_mode ? "auto" : "ask");
    } else if (!strcmp(cmd, "cost")) {
        profile_t *p = config_active(a->cfg);
        printf("requests: %d\n", a->turns);
        printf("tokens: input %lld, output %lld, cache read %lld, cache write %lld\n",
               a->total.input, a->total.output, a->total.cache_read, a->total.cache_write);
        printf("last context: %lld tokens (limit %ld, %s)\n", a->last_context, p->context_limit,
               p->context_source);
        printf("estimated cost: $%.4f\n", a->cost);
        if (a->st_reqs)
            printf("speed: prefill average %.1fs (max %.1fs), generation %.0f tok/s, "
                   "full prefills %d of %lld, server cache lost %d\n",
                   (double)a->st_prefill_ms / 1000.0 / (double)a->st_reqs,
                   (double)a->st_max_prefill_ms / 1000.0,
                   a->st_gen_ms > 0 ? (double)a->st_out * 1000.0 / (double)a->st_gen_ms : 0.0,
                   a->st_full, a->st_reqs, a->st_lost);
    } else if (!strcmp(cmd, "init")) {
        return agent_user_turn(a, INIT_PROMPT) == 0 ? CMD_OK : CMD_ERROR;
    } else if (skills_find(cmd)) {
        const skill_t *sk = skills_find(cmd);
        char *body = skills_body(sk);
        buf_t msg;
        int rc;
        if (!body) {
            ui_error("cannot read skill %s", sk->file);
            return CMD_ERROR;
        }
        buf_init(&msg);
        buf_printf(&msg, "Run the skill \"%s\". Its instructions:\n\n<skill name=\"%s\">\n%s\n</skill>\n",
                   sk->name, sk->name, body);
        if (*arg) buf_printf(&msg, "\nArguments from the user: %s\n", arg);
        free(body);
        rc = agent_user_turn(a, msg.p);
        buf_free(&msg);
        return rc == 0 ? CMD_OK : CMD_ERROR;
    } else {
        printf("unknown command /%s (try /help)\n", cmd);
        return CMD_ERROR;
    }
    return CMD_OK;
}
