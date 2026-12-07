/* config.c - endpoint profiles and settings */
#include "config.h"
#include "compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static profile_t *add_profile(config_t *c, const char *name)
{
    profile_t *p;
    if (c->nprofiles >= TC_MAX_PROFILES) return NULL;
    p = &c->profiles[c->nprofiles++];
    memset(p, 0, sizeof *p);
    tc_strlcpy(p->name, name, sizeof p->name);
    p->max_tokens = 16384;
    p->context_limit = 32768;
    tc_strlcpy(p->context_source, "default", sizeof p->context_source);
    return p;
}

void config_defaults(config_t *c)
{
    profile_t *p;
    memset(c, 0, sizeof *c);

    p = add_profile(c, "anthropic");
    tc_strlcpy(p->base_url, "https://api.anthropic.com", sizeof p->base_url);
    tc_strlcpy(p->model, "claude-sonnet-5-5", sizeof p->model);
    p->max_tokens = 32000;
    p->cache_control = 1;
    p->require_key = 1;
    p->context_limit = 200000;
    p->price_in = 3.0;
    p->price_out = 15.0;

    p = add_profile(c, "ollama");
    tc_strlcpy(p->base_url, "http://localhost:11434", sizeof p->base_url);
    tc_strlcpy(p->api_key, "ollama", sizeof p->api_key);
    tc_strlcpy(p->model, "qwen3-coder", sizeof p->model);
    p->detect_context = 1;
    p->max_tokens = 32768;
    p->context_limit = 32768;

    c->active[0] = 0; /* decided in config_apply_env */
    tc_strlcpy(c->mode, "ask", sizeof c->mode);
    c->max_turns = 50;
    c->goal_max_turns = 30;
    c->show_thinking = 1;
    c->compact_at = 80;
    c->plan_remind = 6;
    c->step_budget = 25;
    c->plan_budget = 3;
    c->plan_look = 1;
    c->web_tools = 1;
    c->phase_tools = 1;
    c->repo_map = 1;
    c->trust_prompt = 1;
    c->update_check = 1;
    tc_strlcpy(c->step_context, "auto", sizeof c->step_context);
    c->timeout_ms = 300000;
    tc_strlcpy(c->plans_dir, "plans", sizeof c->plans_dir);
    tc_strlcpy(c->github_label, "tinycode", sizeof c->github_label);
    c->github_poll = 60;
}

profile_t *config_profile(config_t *c, const char *name)
{
    int i;
    for (i = 0; i < c->nprofiles; i++)
        if (strcmp(c->profiles[i].name, name) == 0) return &c->profiles[i];
    return NULL;
}

profile_t *config_active(config_t *c)
{
    profile_t *p = config_profile(c, c->active);
    return p ? p : &c->profiles[0];
}

static int parse_bool(const char *v)
{
    return strcmp(v, "1") == 0 || strcmp(v, "true") == 0 || strcmp(v, "yes") == 0 ||
           strcmp(v, "on") == 0;
}

int config_set(config_t *c, const char *key, const char *value)
{
    const char *dot = strchr(key, '.');
    if (dot) {
        char pname[32];
        size_t n = (size_t)(dot - key);
        const char *field = dot + 1;
        profile_t *p;
        if (n == 0 || n >= sizeof pname) return -1;
        memcpy(pname, key, n);
        pname[n] = 0;
        p = config_profile(c, pname);
        if (!p) p = add_profile(c, pname);
        if (!p) return -1;
        if (strcmp(field, "base_url") == 0) {
            size_t l;
            tc_strlcpy(p->base_url, value, sizeof p->base_url);
            l = strlen(p->base_url);
            while (l && p->base_url[l - 1] == '/') p->base_url[--l] = 0;
        } else if (strcmp(field, "api_key") == 0)
            tc_strlcpy(p->api_key, value, sizeof p->api_key);
        else if (strcmp(field, "model") == 0)
            tc_strlcpy(p->model, value, sizeof p->model);
        else if (strcmp(field, "max_tokens") == 0)
            p->max_tokens = atoi(value);
        else if (strcmp(field, "cache_control") == 0)
            p->cache_control = parse_bool(value);
        else if (strcmp(field, "detect_context") == 0)
            p->detect_context = parse_bool(value);
        else if (strcmp(field, "require_key") == 0)
            p->require_key = parse_bool(value);
        else if (strcmp(field, "context_limit") == 0) {
            p->context_limit = atol(value);
            p->context_set = p->context_limit > 0;
            tc_strlcpy(p->context_source, p->context_set ? "config" : "default",
                       sizeof p->context_source);
            if (!p->context_set) p->context_limit = 32768;
        }
        else if (strcmp(field, "effort") == 0) {
            const char *c;
            for (c = value; *c; c++)
                if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '-' || *c == '_'))
                    return -1;
            if (strlen(value) >= sizeof p->effort) return -1;
            tc_strlcpy(p->effort, value, sizeof p->effort);
        }
        else if (strcmp(field, "think") == 0) {
            if (strcmp(value, "model") && strcmp(value, "auto") && strcmp(value, "on") &&
                strcmp(value, "off"))
                return -1;
            tc_strlcpy(p->think, value, sizeof p->think);
        }
        else if (strcmp(field, "web_search") == 0) {
            if (strcmp(value, "auto") && strcmp(value, "local") && strcmp(value, "anthropic"))
                return -1;
            tc_strlcpy(p->web_search, value, sizeof p->web_search);
        }
        else if (strcmp(field, "web_search_type") == 0)
            tc_strlcpy(p->web_search_type, value, sizeof p->web_search_type);
        else if (strcmp(field, "price_in") == 0)
            p->price_in = atof(value);
        else if (strcmp(field, "price_out") == 0)
            p->price_out = atof(value);
        else
            return -1;
        return 0;
    }
    if (strcmp(key, "profile") == 0)
        tc_strlcpy(c->active, value, sizeof c->active);
    else if (strcmp(key, "mode") == 0) {
        if (strcmp(value, "ask") != 0 && strcmp(value, "auto") != 0) return -1;
        tc_strlcpy(c->mode, value, sizeof c->mode);
    } else if (strcmp(key, "max_turns") == 0)
        c->max_turns = atoi(value);
    else if (strcmp(key, "goal_max_turns") == 0)
        c->goal_max_turns = atoi(value);
    else if (strcmp(key, "compact_at") == 0) {
        int v = atoi(value);
        if (v < 10 || v > 100) return -1;
        c->compact_at = v;
    } else if (strcmp(key, "web_tools") == 0) {
        c->web_tools = parse_bool(value);
    } else if (strcmp(key, "phase_tools") == 0) {
        /* filter (1, default): stable tool list, groups enforced on call;
           hide (2): list only the phase's groups; off (0) */
        if (!strcmp(value, "hide")) c->phase_tools = 2;
        else if (!strcmp(value, "filter")) c->phase_tools = 1;
        else c->phase_tools = parse_bool(value);
        c->phase_tools_set = 1;

    } else if (strcmp(key, "update_check") == 0) {
        c->update_check = parse_bool(value);
    } else if (strcmp(key, "trust_prompt") == 0) {
        c->trust_prompt = parse_bool(value);
    } else if (strcmp(key, "repo_map") == 0) {
        c->repo_map = parse_bool(value);
    } else if (strcmp(key, "step_context") == 0) {
        if (strcmp(value, "auto") && strcmp(value, "keep") && strcmp(value, "fresh")) return -1;
        tc_strlcpy(c->step_context, value, sizeof c->step_context);
    } else if (strcmp(key, "github_token") == 0) {
        tc_strlcpy(c->github_token, value, sizeof c->github_token);
    } else if (strcmp(key, "github_label") == 0) {
        if (!*value) return -1;
        tc_strlcpy(c->github_label, value, sizeof c->github_label);
    } else if (strcmp(key, "github_poll") == 0) {
        c->github_poll = atoi(value) < 10 ? 10 : atoi(value);
    } else if (strcmp(key, "plan_ask") == 0) {
        c->plan_ask = parse_bool(value);
    } else if (strcmp(key, "plan_look") == 0) {
        c->plan_look = parse_bool(value);
    } else if (strcmp(key, "plan_budget") == 0) {
        c->plan_budget = atoi(value);
    } else if (strcmp(key, "step_budget") == 0) {
        c->step_budget = atoi(value);
    } else if (strcmp(key, "plan_remind") == 0) {
        c->plan_remind = atoi(value);
    } else if (strcmp(key, "show_thinking") == 0)
        c->show_thinking = parse_bool(value);
    else if (strcmp(key, "timeout") == 0)
        c->timeout_ms = atoi(value) * 1000;
    else if (strcmp(key, "plans_dir") == 0)
        tc_strlcpy(c->plans_dir, value, sizeof c->plans_dir);
    else if (strcmp(key, "ca_file") == 0)
        tc_strlcpy(c->ca_file, value, sizeof c->ca_file);
    else
        return -1;
    return 0;
}

static char *strip(char *s)
{
    char *e;
    while (*s == ' ' || *s == '\t') s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        *--e = 0;
    return s;
}

int config_load(config_t *c, const char *path, char *err, unsigned long errlen)
{
    FILE *f = fopen(path, "r");
    char line[2048];
    int lineno = 0;
    if (!f) return 1;
    while (fgets(line, sizeof line, f)) {
        char *s = strip(line), *eq, *k, *v;
        lineno++;
        if (!*s || *s == '#' || *s == ';') continue;
        eq = strchr(s, '=');
        if (!eq) {
            snprintf(err, errlen, "%s:%d: expected key=value", path, lineno);
            fclose(f);
            return -1;
        }
        *eq = 0;
        k = strip(s);
        v = eq + 1;
        {   /* inline comment: "value   # comment" */
            char *c = v;
            while ((c = strchr(c, '#')) != NULL) {
                if (c > v && (c[-1] == ' ' || c[-1] == '\t')) {
                    *c = 0;
                    break;
                }
                c++;
            }
        }
        v = strip(v);
        if (config_set(c, k, v) != 0) {
            snprintf(err, errlen, "%s:%d: unknown setting '%s'", path, lineno, k);
            fclose(f);
            return -1;
        }
    }
    fclose(f);
    tc_strlcpy(c->loaded_from, path, sizeof c->loaded_from);
    return 0;
}

const char *config_default_path(void)
{
    static char path[1024];
    const char *env = getenv("TINYCODE_CONFIG"), *home;
    if (env && *env) return env;
    home = getenv("HOME");
    snprintf(path, sizeof path, "%s/.tinycode/config", home ? home : ".");
    return path;
}

void config_apply_env(config_t *c)
{
    const char *v;
    profile_t *a = config_profile(c, "anthropic");
    if (a && !a->api_key[0] && (v = getenv("ANTHROPIC_API_KEY")) && *v)
        tc_strlcpy(a->api_key, v, sizeof a->api_key);
    if ((v = getenv("OLLAMA_HOST")) && *v) {
        char url[512];
        if (tc_strcasecmp_prefix(v, "http://") || tc_strcasecmp_prefix(v, "https://"))
            tc_strlcpy(url, v, sizeof url);
        else if (strchr(v, ':'))
            snprintf(url, sizeof url, "http://%s", v);
        else
            snprintf(url, sizeof url, "http://%s:11434", v);
        if (strncmp(url, "http://0.0.0.0", 14) != 0) config_set(c, "ollama.base_url", url);
    }
    if ((v = getenv("TINYCODE_PROFILE")) && *v) tc_strlcpy(c->active, v, sizeof c->active);
    if (!c->active[0]) {
        /* default: Anthropic when a key is available, otherwise Ollama */
        tc_strlcpy(c->active, (a && a->api_key[0]) ? "anthropic" : "ollama",
                   sizeof c->active);
    }
}

int config_server_search(const profile_t *p)
{
    if (!p) return 0;
    if (!strcmp(p->web_search, "anthropic")) return 1;
    if (!strcmp(p->web_search, "local")) return 0;
    return strstr(p->base_url, "://api.anthropic.com") != NULL;
}
