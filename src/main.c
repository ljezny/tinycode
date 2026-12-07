/* main.c - tinycode entry point: REPL, one-shot mode, self tests */
#include "agent.h"
#include "llm.h"
#include "commands.h"
#include "compat.h"
#include "config.h"
#include "http.h"
#include "tls.h"
#include "ui.h"
#include "update.h"
#include "setup.h"

#include "linenoise.h"
#include "github.h"
#include "tools/tools.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void on_sigint(int sig)
{
    (void)sig;
    if (tc_interrupted) {
        /* second Ctrl-C while still busy: hard exit */
        static const char msg[] = "\ntinycode: aborted\n";
        ssize_t w = write(2, msg, sizeof msg - 1);
        (void)w;
        _exit(130);
    }
    tc_interrupted = 1;
}

static void install_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* no SA_RESTART: let select() return EINTR */
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
}

static char *prompt_line(const char *prompt)
{
    char *l = linenoise(prompt);
    if (!l) return NULL;
    {
        char *r = xstrdup(l);
        linenoiseFree(l);
        return r;
    }
}

static void usage(void)
{
    printf(
        "tinycode %s - a tiny coding agent in C\n\n"
        "usage: tinycode [options]              interactive session\n"
        "       tinycode [options] -p PROMPT    run one prompt and exit (- reads stdin)\n"
        "       tinycode [options] --github     work on this repository's GitHub issues\n\n"
        "options:\n"
        "  --profile NAME      endpoint profile (anthropic, ollama, ...)\n"
        "  --model NAME        model (ollama:NAME also switches profile)\n"
        "  --base-url URL      override the profile's base URL\n"
        "  --mode ask|auto     permission mode for write/edit/bash (default ask)\n"
        "  --max-turns N       max tool rounds per message (default 50)\n"
        "  --config FILE       config file (default ~/.tinycode/config)\n"
        "  --no-color          disable ANSI colors\n"
        "  --selftest-tls [URL] test HTTPS connectivity (default api.anthropic.com)\n"
        "  --github            watch the issues labelled \"tinycode\" (needs gh): analyse them,\n"
        "                      on /implement make the change and open a pull request\n"
        "  --once              with --github: look once, do what there is, and exit\n"
        "  --setup             find Ollama models, ask for a Claude API key, write the config\n"
        "  --update            update tinycode (git pull + make, or the installer)\n"
        "  --version, -h\n",
        TC_VERSION);
}

static int selftest_tls(config_t *cfg, const char *url)
{
    http_response resp;
    char err[512];
    long long t0;
    int rc;
    const char *hdrs[] = {"anthropic-version: 2023-06-01", NULL};
    printf("TLS backend: %s\n", tls_backend());
    if (tls_global_init(cfg->ca_file[0] ? cfg->ca_file : NULL, err, sizeof err) != 0) {
        printf("init failed: %s\n", err);
        return 1;
    }
    printf("CA bundle: %s\n", tls_ca_path()[0] ? tls_ca_path() : "(system default)");
    printf("GET %s\n", url);
    http_response_init(&resp);
    t0 = tc_now_ms();
    rc = http_request("GET", url, hdrs, NULL, 0, NULL, NULL, &resp, 30000, err, sizeof err);
    if (rc != 0) {
        printf("FAILED: %s\n", err);
        http_response_free(&resp);
        return 1;
    }
    printf("OK: HTTP %d in %lld ms (%lu body bytes)\n", resp.status, tc_now_ms() - t0,
           (unsigned long)resp.body.len);
    http_response_free(&resp);
    return 0;
}

static char *read_stdin_all(void)
{
    buf_t b;
    char tmp[4096];
    size_t n;
    buf_init(&b);
    while ((n = fread(tmp, 1, sizeof tmp, stdin)) > 0) buf_append(&b, tmp, n);
    return buf_detach(&b);
}

/* Workspace mode: in a trusted folder tinycode may write and run commands freely
   inside it. Trusted folders come from ~/.tinycode/trusted; in a new folder the
   interactive session asks once. */
static void setup_workspace(agent_t *a, int ask)
{
    char cwd[2048];
    const char *home = getenv("HOME");
    if (a->perm.auto_mode || !getcwd(cwd, sizeof cwd)) return;
    if (perm_is_trusted_dir(cwd)) {
        perm_set_workspace(&a->perm, cwd, 1);
    } else if (ask && a->cfg->trust_prompt && strcmp(cwd, "/") != 0 &&
               !(home && !strcmp(cwd, home))) {
        char *ans;
        /* linenoise only gets the last, short line: it runs the terminal in raw
           mode and treats the prompt as one line, so a multi-line prompt staircases
           and a prompt wider than the terminal hangs its redraw */
        printf("Let tinycode work autonomously in %s?\n"
               "  It may create, edit and delete files and run commands inside this folder\n"
               "  without asking; anything outside it (and sudo, git push, ssh...) is still\n"
               "  asked.\n", cwd);
        fflush(stdout);
        ans = prompt_line("  [y]es / [a]lways for this folder / [N]o: ");
        if (ans && (ans[0] == 'a' || ans[0] == 'A')) {
            perm_trust_dir(cwd, 1);
            perm_set_workspace(&a->perm, cwd, 1);
        } else if (ans && (ans[0] == 'y' || ans[0] == 'Y')) {
            perm_set_workspace(&a->perm, cwd, 1);
        }
        free(ans);
    }
    if (a->perm.trusted && ask)
        printf("%sworkspace: free hand inside %s (/trust off to switch it off)%s\n", c_dim(),
               a->perm.root, c_reset());
}

static int repl(agent_t *a)
{
    char histfile[1100];
    const char *home = getenv("HOME");
    profile_t *p = config_active(a->cfg);
    int tty = isatty(0);

    histfile[0] = 0;
    if (home) {
        snprintf(histfile, sizeof histfile, "%s/.tinycode/history", home);
        linenoiseHistoryLoad(histfile);
    }
    linenoiseHistorySetMaxLen(500);
    if (tty) {
        char ctx[32];
        agent_detect_context(a);
        if (p->context_limit >= 1000) snprintf(ctx, sizeof ctx, "%ldk", p->context_limit / 1000);
        else snprintf(ctx, sizeof ctx, "%ld", p->context_limit);
        printf("%stinycode %s%s  %s%s @ %s (%s), context %s%s\n", c_bold(), TC_VERSION,
               c_reset(), c_dim(), p->model, p->name, p->base_url, ctx, c_reset());
        printf("%smode: %s - /help for commands, Ctrl-D to exit%s\n", c_dim(),
               a->perm.auto_mode ? "auto" : "ask", c_reset());
        if (a->cfg->update_check) update_notify();
    }
    setup_workspace(a, tty);
    for (;;) {
        buf_t input;
        char *line;
        buf_init(&input);
        line = linenoise(tty ? (a->plan_mode ? "plan> " : "> ") : "");
        if (!line) {
            if (errno == EAGAIN) { /* Ctrl-C at the prompt */
                printf("%s(Ctrl-D or /exit to quit)%s\n", c_dim(), c_reset());
                continue;
            }
            break; /* EOF */
        }
        buf_puts(&input, line);
        linenoiseFree(line);
        /* continuation lines */
        while (input.len && input.p[input.len - 1] == '\\') {
            input.p[--input.len] = '\n';
            input.len++;
            line = linenoise(tty ? ". " : "");
            if (!line) break;
            buf_puts(&input, line);
            linenoiseFree(line);
        }
        {
            char *s = input.p ? input.p : (char *)"";
            while (*s == ' ' || *s == '\t' || *s == '\n') s++;
            if (!*s) {
                buf_free(&input);
                continue;
            }
            linenoiseHistoryAdd(s);
            if (histfile[0]) {
                tc_mkdirs_for(histfile);
                linenoiseHistorySave(histfile);
            }
            tc_interrupted = 0;
            if (*s == '/') {
                int before = a->turns;
                if (command_run(a, s) == CMD_EXIT) {
                    buf_free(&input);
                    break;
                }
                if (tty && a->turns != before) agent_print_context(a, 0);
            } else {
                agent_user_turn(a, s);
                if (tty) agent_print_context(a, 0);
            }
            tc_interrupted = 0;
        }
        buf_free(&input);
    }
    return 0;
}

int main(int argc, char **argv)
{
    static config_t cfg;
    agent_t agent;
    const char *prompt = NULL, *config_path = NULL, *profile = NULL, *model = NULL;
    const char *base_url = NULL, *mode = NULL, *selftest = NULL;
    int max_turns = 0, color, i, rc = 0, do_selftest = 0, do_setup = 0, do_github = 0, once = 0;
    char err[512];
    char *stdin_prompt = NULL;

    tc_set_argv0(argv[0]);
    color = isatty(1) && !getenv("NO_COLOR");

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
#define NEEDARG()                                                         \
    do {                                                                  \
        if (i + 1 >= argc) {                                              \
            fprintf(stderr, "tinycode: %s needs an argument\n", a);       \
            return 2;                                                     \
        }                                                                 \
    } while (0)
        if (!strcmp(a, "-p") || !strcmp(a, "--print")) { NEEDARG(); prompt = argv[++i]; }
        else if (!strcmp(a, "--profile")) { NEEDARG(); profile = argv[++i]; }
        else if (!strcmp(a, "--model") || !strcmp(a, "-m")) { NEEDARG(); model = argv[++i]; }
        else if (!strcmp(a, "--base-url")) { NEEDARG(); base_url = argv[++i]; }
        else if (!strcmp(a, "--mode")) { NEEDARG(); mode = argv[++i]; }
        else if (!strcmp(a, "--max-turns")) { NEEDARG(); max_turns = atoi(argv[++i]); }
        else if (!strcmp(a, "--config")) { NEEDARG(); config_path = argv[++i]; }
        else if (!strcmp(a, "--no-color")) color = 0;
        else if (!strcmp(a, "--github")) do_github = 1;
        else if (!strcmp(a, "--once")) once = 1;
        else if (!strcmp(a, "--selftest-tls")) {
            do_selftest = 1;
            if (i + 1 < argc && argv[i + 1][0] != '-') selftest = argv[++i];
        } else if (!strcmp(a, "--run-tool")) {
            /* debugging aid: run one tool directly, e.g.
               tinycode --run-tool github_search_repos '{"query":"linenoise"}' */
            const tool_def *t;
            json_value *in;
            buf_t out;
            char perr[128];
            int rc;
            if (i + 2 >= argc) {
                fprintf(stderr, "usage: tinycode --run-tool NAME JSON\n");
                return 2;
            }
            t = tool_find(argv[i + 1]);
            in = json_parse(argv[i + 2], strlen(argv[i + 2]), perr, sizeof perr);
            if (!t || !in) {
                fprintf(stderr, "tinycode: %s\n", !t ? "unknown tool" : perr);
                json_free(in);
                return 2;
            }
            signal(SIGPIPE, SIG_IGN);
            buf_init(&out);
            rc = t->run(in, &out);
            fwrite(buf_str(&out), 1, out.len, stdout);
            if (out.len && out.p[out.len - 1] != '\n') putchar('\n');
            buf_free(&out);
            json_free(in);
            http_close_all();
            return rc == 0 ? 0 : 1;
        } else if (!strcmp(a, "--version") || !strcmp(a, "-v")) {
            const char *c = update_commit();
            printf("tinycode %s%s%.7s%s (tls: %s)\n", TC_VERSION, c[0] ? " (" : "", c,
                   c[0] ? ")" : "", tls_backend());
            return 0;
        } else if (!strcmp(a, "--setup")) {
            do_setup = 1;
        } else if (!strcmp(a, "--update")) {
            return update_run();
        } else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            usage();
            return 0;
        } else {
            fprintf(stderr, "tinycode: unknown option %s (see --help)\n", a);
            return 2;
        }
    }

    config_defaults(&cfg);
    if (!config_path) config_path = config_default_path();
    if (do_setup) {
        ui_init(color, 0, 1);
        rc = setup_run(config_path);
        http_close_all();
        return rc;
    }
    if (config_load(&cfg, config_path, err, sizeof err) < 0) {
        fprintf(stderr, "tinycode: %s\n", err);
        return 2;
    }
    config_apply_env(&cfg);

    if (profile) {
        if (!config_profile(&cfg, profile)) {
            fprintf(stderr, "tinycode: unknown profile '%s'\n", profile);
            return 2;
        }
        tc_strlcpy(cfg.active, profile, sizeof cfg.active);
    }
    if (model) {
        const char *colon = strchr(model, ':');
        char pname[32];
        size_t n = colon ? (size_t)(colon - model) : 0;
        if (colon && n < sizeof pname) {
            memcpy(pname, model, n);
            pname[n] = 0;
        }
        if (colon && n < sizeof pname && config_profile(&cfg, pname)) {
            tc_strlcpy(cfg.active, pname, sizeof cfg.active);
            model = colon + 1;
        }
        tc_strlcpy(config_active(&cfg)->model, model, sizeof config_active(&cfg)->model);
    }
    if (base_url) {
        char key[64];
        snprintf(key, sizeof key, "%s.base_url", cfg.active);
        config_set(&cfg, key, base_url);
    }
    if (mode && config_set(&cfg, "mode", mode) != 0) {
        fprintf(stderr, "tinycode: --mode must be ask or auto\n");
        return 2;
    }
    if (max_turns > 0) cfg.max_turns = max_turns;

    install_signals();
    ui_init(color, prompt != NULL, cfg.show_thinking);
    if (cfg.ca_file[0]) tls_global_init(cfg.ca_file, err, sizeof err);

    if (do_selftest)
        return selftest_tls(&cfg, selftest ? selftest : "https://api.anthropic.com/v1/models");

    if (do_github) {
        rc = github_run(&cfg, once);
        http_close_all();
        return rc;
    }
    if (prompt) {
        if (!strcmp(prompt, "-")) prompt = stdin_prompt = read_stdin_all();
        agent_init(&agent, &cfg, 0, NULL);
        setup_workspace(&agent, 0);
        if (prompt[0] == '/') rc = command_run(&agent, prompt) == CMD_ERROR ? 1 : 0;
        else rc = agent_user_turn(&agent, prompt) == 0 ? 0 : 1;
        ui_end_response();
        agent_free(&agent);
        free(stdin_prompt);
        http_close_all();
        return rc;
    }

    agent_init(&agent, &cfg, 1, prompt_line);
    rc = repl(&agent);
    agent_free(&agent);
    http_close_all();
    return rc;
}
