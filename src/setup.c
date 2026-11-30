/* setup.c - first-run wizard: Ollama servers and models, Claude API key, config file */
#include "setup.h"
#include "buf.h"
#include "compat.h"
#include "http.h"
#include "json.h"
#include "ui.h"

#include "linenoise.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_SERVERS 4
#define MAX_MODELS 64
#define PROBE_TIMEOUT 3000
#define LOCAL_URL "http://localhost:11434"
#define SMALL_CTX 16384  /* below this an agent compacts all the time */
#define CTX_VARIANT 32768

typedef struct {
    char name[32];          /* profile name */
    char url[512];
    char models[MAX_MODELS][160];
    int nmodels;
    char model[160];        /* chosen */
    int local;
} server_t;

static char *ask(const char *prompt, int masked)
{
    char *l, *r;
    if (masked) linenoiseMaskModeEnable();
    l = linenoise(prompt);
    if (masked) linenoiseMaskModeDisable();
    if (!l) return NULL;
    r = xstrdup(l);
    linenoiseFree(l);
    {   /* trim */
        char *s = r, *e;
        while (*s == ' ' || *s == '\t') s++;
        memmove(r, s, strlen(s) + 1);
        e = r + strlen(r);
        while (e > r && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
    }
    return r;
}

static int ask_yes(const char *prompt, int def)
{
    char *a = ask(prompt, 0);
    int yes = def;
    if (!a) return 0; /* Ctrl-C / Ctrl-D: the safe answer */
    if (a[0] == 'y' || a[0] == 'Y' || a[0] == 'a' || a[0] == 'A') yes = 1;
    else if (a[0] == 'n' || a[0] == 'N') yes = 0;
    free(a);
    return yes;
}

/* GET/POST JSON; returns the parsed body of a 200 response or NULL */
static json_value *req_json(const char *method, const char *url, const char *const *hdrs,
                            const char *body, int timeout, int *status)
{
    http_response resp;
    char err[256], perr[128];
    json_value *j = NULL;
    http_response_init(&resp);
    resp.max_body = 4 * 1024 * 1024;
    *status = 0;
    if (http_request(method, url, hdrs, body, body ? strlen(body) : 0, NULL, NULL, &resp,
                     timeout, err, sizeof err) == 0) {
        *status = resp.status;
        if (resp.status == 200) j = json_parse(buf_str(&resp.body), resp.body.len, perr, sizeof perr);
    }
    http_response_free(&resp);
    return j;
}

static void normalize_url(char *out, size_t n, const char *in)
{
    size_t l;
    if (!strncmp(in, "http://", 7) || !strncmp(in, "https://", 8)) tc_strlcpy(out, in, n);
    else if (strchr(in, ':')) snprintf(out, n, "http://%s", in);
    else snprintf(out, n, "http://%s:11434", in);
    l = strlen(out);
    while (l > 8 && out[l - 1] == '/') out[--l] = 0;
}

static int probe_ollama(server_t *s)
{
    char url[600];
    int st;
    json_value *j, *m;
    snprintf(url, sizeof url, "%s/api/tags", s->url);
    j = req_json("GET", url, NULL, NULL, PROBE_TIMEOUT, &st);
    if (!j) return -1;
    s->nmodels = 0;
    for (m = json_get(j, "models") ? json_get(j, "models")->u.kids.head : NULL;
         m && s->nmodels < MAX_MODELS; m = m->next) {
        const char *name = json_get_str(m, "name", NULL);
        if (name) tc_strlcpy(s->models[s->nmodels++], name, sizeof s->models[0]);
    }
    json_free(j);
    return 0;
}

/* num_ctx the model is set up with (0 = server default) */
static long model_num_ctx(const server_t *s, const char *model)
{
    char url[600];
    buf_t body;
    int st;
    long n = 0;
    json_value *j;
    const char *params, *p;
    snprintf(url, sizeof url, "%s/api/show", s->url);
    buf_init(&body);
    buf_puts(&body, "{\"model\":");
    json_write_string(&body, model, strlen(model));
    buf_puts(&body, "}");
    j = req_json("POST", url, NULL, buf_str(&body), 10000, &st);
    buf_free(&body);
    if (!j) return 0;
    params = json_get_str(j, "parameters", "");
    if ((p = strstr(params, "num_ctx")) != NULL) n = atol(p + 7 + strspn(p + 7, " \t"));
    json_free(j);
    return n;
}

static int create_ctx_variant(const server_t *s, const char *model, const char *variant)
{
    char url[600];
    buf_t body;
    int st;
    json_value *j;
    snprintf(url, sizeof url, "%s/api/create", s->url);
    buf_init(&body);
    buf_puts(&body, "{\"model\":");
    json_write_string(&body, variant, strlen(variant));
    buf_puts(&body, ",\"from\":");
    json_write_string(&body, model, strlen(model));
    buf_printf(&body, ",\"parameters\":{\"num_ctx\":%d},\"stream\":false}", CTX_VARIANT);
    j = req_json("POST", url, NULL, buf_str(&body), 120000, &st);
    buf_free(&body);
    if (!j) return -1;
    json_free(j);
    return 0;
}

/* a model name that suggests it is meant for code */
static int codey(const char *m)
{
    return strstr(m, "coder") || strstr(m, "coding") || strstr(m, "code");
}

static void choose_model(server_t *s)
{
    int i, def = 0;
    char q[64], *a;
    for (i = 0; i < s->nmodels; i++)
        if (codey(s->models[i])) { def = i; break; }
    printf("\n%sModels on %s (%s):%s\n", c_bold(), s->name, s->url, c_reset());
    for (i = 0; i < s->nmodels; i++)
        printf("  %2d) %s\n", i + 1, s->models[i]);
    snprintf(q, sizeof q, "Model for profile '%s' [%d]: ", s->name, def + 1);
    a = ask(q, 0);
    i = a && *a ? atoi(a) - 1 : def;
    if (i < 0 || i >= s->nmodels) {
        /* a name typed instead of a number is fine too */
        if (a && *a && !(a[0] >= '0' && a[0] <= '9')) {
            tc_strlcpy(s->model, a, sizeof s->model);
            free(a);
            return;
        }
        i = def;
    }
    free(a);
    tc_strlcpy(s->model, s->models[i], sizeof s->model);

    /* a local Ollama loads models with a small context unless told otherwise */
    if (s->local && !strstr(s->model, "-32k") && model_num_ctx(s, s->model) == 0) {
        char variant[200];
        snprintf(variant, sizeof variant, "%s-32k", s->model);
        printf("  This Ollama may load %s with a small context (often 4096 tokens),\n"
               "  too little for an agent. tinycode can create a variant with %d.\n",
               s->model, CTX_VARIANT);
        if (ask_yes("  Create it? [Y/n]: ", 1)) {
            printf("  creating %s...\n", variant);
            fflush(stdout);
            if (create_ctx_variant(s, s->model, variant) == 0) {
                tc_strlcpy(s->model, variant, sizeof s->model);
                printf("  done\n");
            } else {
                printf("  failed - keeping %s\n", s->model);
            }
        }
    }
}

static int check_anthropic_key(const char *key)
{
    char hdr[300];
    const char *hdrs[3];
    int st;
    json_value *j;
    snprintf(hdr, sizeof hdr, "x-api-key: %s", key);
    hdrs[0] = hdr;
    hdrs[1] = "anthropic-version: 2023-06-01";
    hdrs[2] = NULL;
    j = req_json("GET", "https://api.anthropic.com/v1/models?limit=1", hdrs, NULL, 15000, &st);
    json_free(j);
    return st; /* 200 ok, 401 bad key, 0 network */
}

static void write_profile(FILE *f, const server_t *s)
{
    fprintf(f, "\n# Ollama at %s (switch: /profile %s)\n", s->url, s->name);
    fprintf(f, "%s.base_url = %s\n", s->name, s->url);
    fprintf(f, "%s.model = %s\n", s->name, s->model);
    fprintf(f, "%s.api_key = ollama\n", s->name);
    fprintf(f, "%s.detect_context = 1\n", s->name);
    fprintf(f, "%s.think = auto\n", s->name);
}

int setup_run(const char *config_path)
{
    server_t srv[MAX_SERVERS];
    int nsrv = 0, i, have_key = 0, key_from_env = 0;
    char key[256], dir[1100], active[32];
    const char *env;
    char *a;
    FILE *f;

    if (!isatty(0)) {
        fprintf(stderr, "tinycode --setup needs a terminal\n");
        return 2;
    }
    memset(srv, 0, sizeof srv);
    key[0] = 0;
    printf("%stinycode setup%s - writes %s\n\n", c_bold(), c_reset(), config_path);

    /* 1. Ollama on this machine (and OLLAMA_HOST) */
    printf("Looking for Ollama on this computer...\n");
    tc_strlcpy(srv[0].url, LOCAL_URL, sizeof srv[0].url);
    env = getenv("OLLAMA_HOST");
    if (env && *env && strncmp(env, "0.0.0.0", 7) && strncmp(env, "http://0.0.0.0", 14))
        normalize_url(srv[0].url, sizeof srv[0].url, env);
    tc_strlcpy(srv[0].name, "ollama", sizeof srv[0].name);
    srv[0].local = 1;
    if (probe_ollama(&srv[0]) == 0) {
        printf("  found %s with %d model%s\n", srv[0].url, srv[0].nmodels,
               srv[0].nmodels == 1 ? "" : "s");
        if (srv[0].nmodels > 0) nsrv = 1;
        else printf("  (no models yet - e.g. `ollama pull qwen3-coder`)\n");
    } else {
        printf("  none at %s\n", srv[0].url);
    }

    /* 2. Ollama servers elsewhere in the network */
    while (nsrv < MAX_SERVERS) {
        server_t *s = &srv[nsrv];
        memset(s, 0, sizeof *s);
        a = ask("Another Ollama server (e.g. 192.168.1.20 or http://host:11434), Enter to skip: ", 0);
        if (!a || !*a) { free(a); break; }
        normalize_url(s->url, sizeof s->url, a);
        free(a);
        if (nsrv == 0 && !srv[0].nmodels) tc_strlcpy(s->name, "ollama", sizeof s->name);
        else snprintf(s->name, sizeof s->name, nsrv == 1 ? "lan" : "lan%d", nsrv);
        if (probe_ollama(s) != 0) {
            printf("  no Ollama answers at %s\n", s->url);
            continue;
        }
        printf("  found %d model%s\n", s->nmodels, s->nmodels == 1 ? "" : "s");
        if (s->nmodels > 0) nsrv++;
    }
    for (i = 0; i < nsrv; i++) choose_model(&srv[i]);

    /* 3. Claude API key */
    printf("\n%sClaude (Anthropic API)%s\n", c_bold(), c_reset());
    env = getenv("ANTHROPIC_API_KEY");
    if (env && *env) {
        printf("  ANTHROPIC_API_KEY is set in the environment - tinycode will use it.\n");
        have_key = key_from_env = 1;
    }
    while (!key_from_env) {
        int st;
        a = ask("  API key (sk-ant-..., from console.anthropic.com), Enter to skip: ", 1);
        if (!a || !*a) { free(a); break; }
        tc_strlcpy(key, a, sizeof key);
        free(a);
        printf("  checking the key...\n");
        fflush(stdout);
        st = check_anthropic_key(key);
        if (st == 200) {
            printf("  key works\n");
            have_key = 1;
            break;
        }
        if (st == 0) {
            printf("  could not reach api.anthropic.com - saving the key unchecked\n");
            have_key = 1;
            break;
        }
        printf("  the key was refused (HTTP %d) - try again or press Enter to skip\n", st);
        key[0] = 0;
    }

    if (!nsrv && !have_key) {
        printf("\nNo model found and no API key - nothing to set up. Start Ollama or get a\n"
               "Claude API key, then run `tinycode --setup` again.\n");
        return 1;
    }

    /* 4. default profile */
    tc_strlcpy(active, nsrv ? srv[0].name : "anthropic", sizeof active);
    if (nsrv + have_key > 1) {
        char q[96];
        int n = 0, pick;
        printf("\nDefault profile:\n");
        for (i = 0; i < nsrv; i++) printf("  %d) %s (%s)\n", ++n, srv[i].name, srv[i].model);
        if (have_key) printf("  %d) anthropic (Claude)\n", ++n);
        snprintf(q, sizeof q, "Start with [1]: ");
        a = ask(q, 0);
        pick = a && *a ? atoi(a) : 1;
        free(a);
        if (pick >= 1 && pick <= nsrv) tc_strlcpy(active, srv[pick - 1].name, sizeof active);
        else if (have_key && pick == nsrv + 1) tc_strlcpy(active, "anthropic", sizeof active);
    }

    /* 5. write the config */
    if (tc_file_exists(config_path)) {
        char bak[1100], q[1300];
        snprintf(bak, sizeof bak, "%s.bak", config_path);
        snprintf(q, sizeof q, "\n%s exists. Replace it (the old one goes to %s)? [y/N]: ",
                 config_path, bak);
        if (!ask_yes(q, 0)) {
            printf("nothing written\n");
            return 1;
        }
        if (rename(config_path, bak) != 0) {
            fprintf(stderr, "tinycode: cannot back up %s\n", config_path);
            return 1;
        }
    }
    tc_strlcpy(dir, config_path, sizeof dir);
    if (strrchr(dir, '/')) {
        *strrchr(dir, '/') = 0;
        mkdir(dir, 0700);
    }
    {
        mode_t old = umask(077); /* the file may hold an API key */
        f = fopen(config_path, "w");
        umask(old);
    }
    if (!f) {
        fprintf(stderr, "tinycode: cannot write %s\n", config_path);
        return 1;
    }
    fprintf(f, "# written by tinycode --setup (see tinycode.conf.example for all keys)\n");
    fprintf(f, "profile = %s\n", active);
    fprintf(f, "mode = ask\n");
    for (i = 0; i < nsrv; i++) write_profile(f, &srv[i]);
    fprintf(f, "\n# Claude (switch: /profile anthropic)\n");
    fprintf(f, "anthropic.model = claude-sonnet-5-5\n");
    if (key[0]) fprintf(f, "anthropic.api_key = %s\n", key);
    else if (!key_from_env) fprintf(f, "# anthropic.api_key = sk-ant-...   (or set ANTHROPIC_API_KEY)\n");
    fclose(f);
    printf("\nwrote %s - start with `tinycode` (profile: %s)\n", config_path, active);
    return 0;
}
