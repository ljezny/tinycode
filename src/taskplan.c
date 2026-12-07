/* taskplan.c - structured, step-by-step plans kept and enforced by tinycode */
#include "taskplan.h"
#include "compat.h"
#include "ui.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *DEFAULT_TEMPLATE =
    "# Plan template (SDLC, iterative)\n"
    "\n"
    "Plans follow an iterative software development life cycle. First write down the\n"
    "requirements (create_plan \"requirements\": id, text and a testable acceptance\n"
    "criterion); put unclear points into \"questions\" - the user answers them before the\n"
    "plan is approved. Then the phases below run in this order. A phase marked `?` is\n"
    "optional. `(iterative)`: the phase consists of the create_plan \"iterations\"; tinycode\n"
    "expands every iteration into the iteration stages below. `(verify)`: tinycode adds a\n"
    "step that checks every requirement against its acceptance criterion. `(doc name: A; B)`:\n"
    "the phase writes the document plans/<plan>.<name>.md with the sections \"## A\", \"## B\".\n"
    "`(tools: read, write, bash, web)`: tool groups available in the phase (default: all).\n"
    "`(run)`: the step needs a command that succeeds. Give the project's commands in\n"
    "create_plan \"commands\" ({\"build\": \"make\", \"test\": \"make test\"}): tinycode runs them\n"
    "itself to check the build and test steps. `(auto)`: tinycode runs that command first\n"
    "and calls you only when it fails.\n"
    "Self-test: the finished product must be able to check itself as a whole. Started in\n"
    "self-test mode it runs a fixed scenario WITHOUT a person - it performs the actions a\n"
    "user would (input, key press, click, request, argument), looks at what happened and\n"
    "prints one line per requirement: \"R1 PASS\" or \"R1 FAIL: what was wrong\". It runs the\n"
    "REAL product through the same entry point a user starts, not copies of its functions.\n"
    "A product with something to look at (a page, a window) also saves a picture of its\n"
    "final screen as selftest.png; you look at it (read_file) to check what the user sees.\n"
    "The self-test is written together with the product, never before it: `(selftest)` on\n"
    "an iteration stage means that in this stage you add the self-test's checks for the\n"
    "requirements of the iteration, and tinycode runs the self-test itself when you report\n"
    "and again at the end. A requirement of an iteration that is not written yet must\n"
    "not report PASS.\n"
    "\n"
    "## Phases\n"
    "- environment: Environment check - verify the tools the task needs (compiler, build\n"
    "  tool, interpreter, libraries) and their versions, and what can start the finished\n"
    "  product without a person (a headless browser, the program itself, a test runner).\n"
    "  Look at the version control state too, if the project uses one (uncommitted changes,\n"
    "  current branch). (tools: read, bash)\n"
    "- analysis: Analysis of the current state - inspect the project in depth: layout,\n"
    "  relevant code, build system, conventions, existing tests. For a new project confirm\n"
    "  the directory is empty. (doc analysis: Current state; Relevant files;\n"
    "  Constraints and risks)\n"
    "- design: Solution design - files, modules, data structures and interfaces, and which\n"
    "  requirement each part covers. In the section \"Self-test\" answer three things:\n"
    "  1. Start - the exact command that starts the product in self-test mode;\n"
    "  2. Scenario - for every requirement the user action the self-test performs and what\n"
    "  it must observe afterwards; 3. Report - how the PASS/FAIL lines get to the command's\n"
    "  output. (doc design: Structure; Files; Interfaces; Requirements coverage; Self-test)\n"

    "- iterations: Iterations - every iteration becomes 4 steps (implement, build, test,\n"
    "  review) and ends in a working, tested and reviewed state. (iterative)\n"
    "- verification: Verification - check every requirement against its acceptance\n"
    "  criterion. (verify) (tools: read, write, bash)\n"
    "- deployment?: Deployment - release build, installation or packaging, commit, or\n"
    "  building and running the finished app. Only when the task asks for it; never as an\n"
    "  iteration. (tools: read, write, bash)\n"
    "- docs?: Documentation - README / usage notes and a short handover summary.\n"
    "  (tools: read, write, bash)\n"
    "\n"
    "## Iteration stages\n"
    "- implement: Implement - write the code for the iteration's requirements.\n"
    "  (tools: read, write)\n"
    "- build: Build - build the program and fix all errors and warnings. (run) (auto)\n"
    "  (tools: read, write)\n"
    "- test: Test - add or extend tests for the iteration's requirements and run them\n"
    "  until they pass. Then add the checks for these requirements to the product's\n"
    "  self-test and run it. (run) (selftest) (tools: read, write, bash)\n"
    "- review: Code review - read the files changed in this iteration and check:\n"
    "  correctness against the requirements and acceptance criteria, edge cases and\n"
    "  error handling, readability and naming, duplication, leftover debug code, test\n"
    "  coverage. Fix what you find; if you changed code, rebuild and rerun the tests.\n"
    "  (readcode) (tools: read, write)\n"
    "\n"
    "## Rules\n"
    "- Each step is small: about 1-5 tool calls.\n"
    "- Each step has a concrete, checkable done_when.\n"
    "- Requirements are testable: the acceptance criterion says how to check them.\n"
    "- A test runs the product and looks at what it does. Reading the source is not a test:\n"
    "  grep, \"the file exists\" and \"the function is defined\" prove nothing. A command that\n"
    "  cannot fail (open, echo) is not a test. Never rewrite product code in another language\n"
    "  to test it.\n"
    "- Do not change the self-test to make it pass. If one of its checks is wrong, say why\n"
    "  in your report and fix that check only.\n";

static const char *BUGFIX_TEMPLATE =
    "# Plan template: bugfix\n"
    "\n"
    "Fix a bug the classic way: reproduce it, find the root cause and every other place with\n"
    "the same defect, fix them, prove the fix with the same reproduction, keep a regression\n"
    "test and review the change. Requirements (optional): the expected behaviour.\n"
    "While planning, state only the symptom and how to show it; do NOT search for the cause\n"
    "now - the rootcause phase does that, after the reproduction has failed.\n"
    "Flags: `(run-fail)` a command must FAIL in this phase - it becomes the reproduction;\n"
    "`(repro)` the same reproduction command must now PASS; `(run)` a command must pass;\n"
    "`(readcode)` read every changed file; `(doc name: sections)`.\n"
    "\n"
    "## Phases\n"
    "- environment: Environment check - tools needed to build and run the project. Look at\n"
    "  the version control state too, if the project uses one (uncommitted changes, current\n"
    "  branch). (tools: read, bash)\n"
    "- reproduce: Reproduce - write the smallest command or test that shows the bug and\n"
    "  run it with bash. It must FAIL (non-zero exit) - that proves the bug. The failing\n"
    "  command is the reproduction; keep it exactly. (run-fail) (doc bug: Symptom; Expected\n"
    "  behaviour; Reproduction) (tools: read, write, bash)\n"
    "- rootcause: Root cause - find WHY it happens, not just where it shows. Then search the\n"
    "  whole code base (grep, glob) for every other place with the same defect.\n"
    "  (doc rootcause: Root cause; All occurrences; Fix strategy)\n"
    "- fix: Fix - change the code at the root cause and at every occurrence; keep the change\n"
    "  minimal and do not refactor unrelated code. (tools: read, write)\n"
    "- verify: Verify - run the reproduction again: it must now PASS (exit 0). Then run the\n"
    "  full build and test suite to check for regressions. (repro) (run) (tools: read, write, bash)\n"
    "- regression: Regression test - turn the reproduction into a permanent automated test\n"
    "  and run the test suite. (run) (tools: read, write, bash)\n"
    "- review: Code review - read every file changed by the fix: root cause really fixed,\n"
    "  all occurrences fixed, no side effects, no debug leftovers. (readcode)\n"
    "  (tools: read, write)\n"
    "- docs?: Changelog - note the fix in the changelog or README if the project keeps one.\n"
    "  (tools: read, write, bash)\n"
    "\n"
    "## Rules\n"
    "- Never fix what you have not reproduced.\n"
    "- Each step is small and has a concrete done_when.\n";

static const char *RESEARCH_TEMPLATE =
    "# Plan template: research\n"
    "\n"
    "Answer questions by collecting and checking sources; nothing is implemented. Write each\n"
    "question as a requirement (id Q1, Q2...; text = the question; acceptance = what a good\n"
    "answer must contain). Results go to the folder research/<plan>/: REPORT.md plus the\n"
    "downloaded files in research/<plan>/sources/ (use the download tool).\n"
    "Flags: `(doc path: sections)`; `(verify)` every question must be\n"
    "answered; `(sources)` every answer must cite a source (URL or repo/path).\n"
    "\n"
    "## Phases\n"
    "- scope: Scope - restate exactly what should be found out, the context and the limits\n"
    "  (what is out of scope).\n"
    "- sources: Sources - search (web_search, github_search_code, github_search_repos,\n"
    "  web_fetch, the\n"
    "  local code) and read the most relevant sources; download important files into\n"
    "  research/{plan}/sources/ with download. List every source (URL or path) in the step's report.\n"
    "- analysis: Analysis - compare the sources, check claims against each other and against\n"
    "  real code; note disagreements and uncertainty.\n"
    "- report: Report - write the report. (doc research/{plan}/REPORT.md: Summary; Questions\n"
    "  and answers; Sources; Recommendation; Open points)\n"
    "- verification: Verification - every question has an answer with at least one source.\n"
    "  (verify) (sources)\n"
    "\n"
    "## Rules\n"
    "- Every claim in the report names its source.\n"
    "- Prefer primary sources: code, official docs, specifications.\n";

static const char *REFACTOR_TEMPLATE =
    "# Plan template: refactor\n"
    "\n"
    "Change the structure of code without changing its behaviour. Requirements are the\n"
    "refactoring goals (R1 \"parser split into lexer and parser\", acceptance: how to check).\n"
    "Behaviour is protected by tests that pass before and after every step.\n"
    "\n"
    "## Phases\n"
    "- environment: Environment check - tools needed to build and test. (tools: read, bash)\n"
    "- baseline: Baseline - run the full build and test suite BEFORE any change; it must\n"
    "  pass. If the affected code has no tests, write characterization tests first and\n"
    "  make them pass. (run) (tools: read, write, bash)\n"
    "- analysis: Analysis - current structure, its problems, dependencies and every caller\n"
    "  of the code to change. (doc refactor: Current structure; Problems; Target\n"
    "  structure; Risks)\n"
    "- iterations: Iterations - small behaviour-preserving steps; each builds and passes all\n"
    "  tests. (iterative)\n"
    "- verification: Verification - full build and tests pass, goals reached, behaviour\n"
    "  unchanged. (verify) (run) (tools: read, write, bash)\n"
    "- docs?: Documentation - update docs that describe the structure. (tools: read, write, bash)\n"
    "\n"
    "## Iteration stages\n"
    "- change: Change - one small structural change (move, extract, rename, split).\n"
    "  (tools: read, write)\n"
    "- build: Build - build, no new warnings. (run) (auto) (tools: read, write)\n"
    "- test: Test - the FULL test suite passes, not only new tests. (run) (tools: read, write, bash)\n"
    "- review: Code review - read the changed files: behaviour unchanged, no leftovers, names\n"
    "  consistent. (readcode) (tools: read, write)\n";

static const char *TASK_TEMPLATE =
    "# Plan template: task\n"
    "\n"
    "A concrete operational task, not development: build and run the app, commit and push,\n"
    "install or update something, deploy, configure, run a script or a migration. No\n"
    "requirements, design or iterations - just a few concrete steps (usually 2-6 in total).\n"
    "Flags: `(run)` the phase needs a command that succeeds (exit 0).\n"
    "A step may carry \"user_check\": a question tinycode asks the user when only a person\n"
    "can judge the result (the window opened, it looks right). The command that proves a\n"
    "step is given later, with step_done.\n"
    "\n"
    "## Phases\n"
    "- check: Preconditions - find out what the task depends on before acting: how the\n"
    "  project is built and run (Makefile, README, package.json...), the tools it needs,\n"
    "  the current state (e.g. git status, branch and remote before a push). (tools: read,\n"
    "  bash, web)\n"
    "- do: Do it - carry out the task, one concrete command or small change per step. If\n"
    "  something fails, fix it only when the fix is small and clearly part of the task;\n"
    "  otherwise stop and report what failed. (tools: read, write, bash, web)\n"
    "- confirm: Confirm - show that the result really happened: the program starts and\n"
    "  prints what it should, git status / git log shows the push, the service answers.\n"
    "  (run) (tools: read, bash)\n"
    "\n"
    "## Rules\n"
    "- Steps name the exact commands they will run.\n"
    "- Actions that are hard to undo or leave the machine (push, deploy, delete, publish)\n"
    "  are spelled out in the step detail: what, where, which branch or target.\n"
    "- A program that keeps running (server, GUI, watcher) must not block: start it in the\n"
    "  background (`cmd > log 2>&1 &`, or `open` for a GUI app), check the process or its\n"
    "  log with a second command, and give the step a user_check when only the user can see\n"
    "  that it works.\n"
    "- If the task turns out to be a real bug fix or new feature, say so in 'questions'\n"
    "  and suggest that plan type instead.\n";

typedef struct {
    const char *name;
    const char *aliases;   /* space separated */
    const char *desc;
    const char **text;
} builtin_type;

static const builtin_type TYPES[] = {
    {"feature", "feature feat new implement impl", "new functionality: requirements, design, "
     "iterations (implement, build, test, review), verification", &DEFAULT_TEMPLATE},
    {"bugfix", "bugfix bug fix oprava", "fix a bug: reproduce (must fail), root cause and all "
     "occurrences, fix, same reproduction must pass, regression test, review",
     &BUGFIX_TEMPLATE},
    {"research", "research reserse investigate rešerše study", "find out / compare / "
     "investigate without implementing: questions, sources, analysis, report with sources "
     "in research/<plan>/", &RESEARCH_TEMPLATE},
    {"refactor", "refactor refactoring refaktor cleanup", "restructure code without changing "
     "behaviour: tests pass before, small steps, tests pass after every step",
     &REFACTOR_TEMPLATE},
    {"task", "task ukol úkol chore ops", "a concrete operational task, not development "
     "(build and run, commit/push, install, deploy, configure, run a script): check "
     "preconditions, do it in a few steps, confirm the result", &TASK_TEMPLATE},
};
#define NTYPES ((int)(sizeof TYPES / sizeof TYPES[0]))

const char *tplan_default_template(void) { return DEFAULT_TEMPLATE; }

const char *tplan_builtin_template(const char *type)
{
    int i;
    for (i = 0; i < NTYPES; i++)
        if (!strcmp(TYPES[i].name, type)) return *TYPES[i].text;
    return NULL;
}

static int valid_type_name(const char *n)
{
    if (!*n || strlen(n) > 30) return 0;
    for (; *n; n++)
        if (!((*n >= 'a' && *n <= 'z') || (*n >= '0' && *n <= '9') || *n == '-' || *n == '_'))
            return 0;
    return 1;
}

static char *custom_template_file(const char *type, const char **src)
{
    static char pathbuf[1200];
    const char *home = getenv("HOME");
    char *t;
    if (!valid_type_name(type)) return NULL;
    snprintf(pathbuf, sizeof pathbuf, ".tinycode/plan-templates/%s.md", type);
    if ((t = tc_read_file(pathbuf, NULL)) != NULL) {
        if (src) *src = pathbuf;
        return t;
    }
    if (home) {
        snprintf(pathbuf, sizeof pathbuf, "%s/.tinycode/plan-templates/%s.md", home, type);
        if ((t = tc_read_file(pathbuf, NULL)) != NULL) {
            if (src) *src = pathbuf;
            return t;
        }
    }
    return NULL;
}

const char *tplan_type_name(const char *alias)
{
    static char custom[32];
    char low[40];
    size_t i, n = strlen(alias);
    char *t;
    if (n == 0 || n >= sizeof low) return NULL;
    for (i = 0; i <= n; i++) low[i] = (char)((alias[i] >= 'A' && alias[i] <= 'Z')
                                             ? alias[i] - 'A' + 'a' : alias[i]);
    for (i = 0; i < (size_t)NTYPES; i++) {
        const char *a = TYPES[i].aliases;
        while (*a) {
            const char *sp = strchr(a, ' ');
            size_t l = sp ? (size_t)(sp - a) : strlen(a);
            if (l == n && !strncmp(a, low, n)) return TYPES[i].name;
            if (!sp) break;
            a = sp + 1;
        }
    }
    t = custom_template_file(low, NULL);
    if (t) {
        free(t);
        tc_strlcpy(custom, low, sizeof custom);
        return custom;
    }
    return NULL;
}

char *tplan_template_for(const char *type, const char **src)
{
    char *t = custom_template_file(type, src);
    if (t) return t;
    if (!strcmp(type, "feature")) return tplan_template(src);
    if (tplan_builtin_template(type)) {
        if (src) *src = "built-in";
        return xstrdup(tplan_builtin_template(type));
    }
    return NULL;
}

/* First text line after the heading of a template, as its description. */
static void template_desc(const char *t, char *out, size_t outlen)
{
    const char *p = t;
    out[0] = 0;
    while (p && *p) {
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        if (n && *p != '#') {
            if (n >= outlen) n = outlen - 1;
            memcpy(out, p, n);
            out[n] = 0;
            return;
        }
        p = nl ? nl + 1 : NULL;
    }
}

void tplan_types_catalogue(buf_t *out)
{
    int i;
    const char *home = getenv("HOME");
    const char *dirs[2];
    char hd[1100];
    for (i = 0; i < NTYPES; i++) {
        const char *src = NULL;
        char *t = custom_template_file(TYPES[i].name, &src);
        char d[300];
        if (t) template_desc(t, d, sizeof d);
        buf_printf(out, "- %s: %s\n", TYPES[i].name, t && d[0] ? d : TYPES[i].desc);
        free(t);
    }
    dirs[0] = ".tinycode/plan-templates";
    dirs[1] = NULL;
    if (home) {
        snprintf(hd, sizeof hd, "%s/.tinycode/plan-templates", home);
        dirs[1] = hd;
    }
    for (i = 0; i < 2; i++) { /* custom types */
        DIR *d = dirs[i] ? opendir(dirs[i]) : NULL;
        struct dirent *e;
        while (d && (e = readdir(d)) != NULL) {
            char name[64], desc[300], path[1300];
            size_t l = strlen(e->d_name);
            char *t;
            int k, builtin = 0;
            if (l < 4 || strcmp(e->d_name + l - 3, ".md") || l - 3 >= sizeof name) continue;
            memcpy(name, e->d_name, l - 3);
            name[l - 3] = 0;
            for (k = 0; k < NTYPES; k++)
                if (!strcmp(TYPES[k].name, name)) builtin = 1;
            if (builtin || !valid_type_name(name)) continue;
            if (i == 1) {
                char pd[1300];
                snprintf(pd, sizeof pd, ".tinycode/plan-templates/%s.md", name);
                if (tc_file_exists(pd)) continue; /* listed from the project already */
            }
            snprintf(path, sizeof path, "%s/%s", dirs[i], e->d_name);
            t = tc_read_file(path, NULL);
            template_desc(t ? t : "", desc, sizeof desc);
            buf_printf(out, "- %s: %s\n", name, desc[0] ? desc : "custom plan type");
            free(t);
        }
        if (d) closedir(d);
    }
}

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

static int strip_flag(char *line, const char *flag)
{
    char *r = strstr(line, flag);
    size_t fl = strlen(flag);
    if (!r) return 0;
    memmove(r, r + fl, strlen(r + fl) + 1);
    while (r > line && r[-1] == ' ') {
        memmove(r - 1, r, strlen(r) + 1);
        r--;
    }
    return 1;
}

static void take_flags(char *line, phase_t *ph)
{
    if (strip_flag(line, "(review)")) ph->review = 1;
    if (strip_flag(line, "(iterative)")) ph->iterative = 1;
    if (strip_flag(line, "(verify)")) ph->verify = 1;
    if (strip_flag(line, "(selftest)")) ph->selftest = 1;
    if (strip_flag(line, "(run)")) ph->run = 1;
    if (strip_flag(line, "(auto)")) ph->autorun = 1;
    if (strip_flag(line, "(readcode)")) ph->readcode = 1;
    if (strip_flag(line, "(run-fail)")) ph->runfail = 1;
    if (strip_flag(line, "(repro)")) ph->repro = 1;
    if (strip_flag(line, "(sources)")) ph->sources = 1;
    {
        /* "(tools: read, write, bash, web)" */
        char *t = strstr(line, "(tools:"), *end;
        if (t && (end = strchr(t, ')')) != NULL) {
            char *v = t + 7, *o = ph->tools;
            size_t n = 0;
            for (; v < end && n + 1 < sizeof ph->tools; v++)
                if (*v != ' ') o[n++] = *v;
            o[n] = 0;
            memmove(t, end + 1, strlen(end + 1) + 1);
            while (t > line && t[-1] == ' ') {
                memmove(t - 1, t, strlen(t) + 1);
                t--;
            }
        }
    }
}

/* Parse "- key: Title - description" items below a "## <section>" heading. */
static int parse_list(const char *t, const char *section, phase_t *out, int max)
{
    const char *p = t;
    int in_sec = 0, n = 0;
    phase_t *cur = NULL;
    while (p && *p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char line[600];
        phase_t flags;
        if (len >= sizeof line) len = sizeof line - 1;
        memcpy(line, p, len);
        line[len] = 0;
        memset(&flags, 0, sizeof flags);
        if (line[0] == '#') {
            const char *h = line;
            while (*h == '#' || *h == ' ') h++;
            in_sec = tc_strcasecmp_prefix(h, section);
            cur = NULL;
        } else if (in_sec && line[0] == '-' && n < max) {
            char *k = line + 1, *colon, *dash;
            take_flags(line, &flags);
            while (*k == ' ') k++;
            colon = strchr(k, ':');
            if (colon && colon - k > 0 && colon - k < 31) {
                phase_t *ph = &out[n];
                *ph = flags;
                memcpy(ph->key, k, (size_t)(colon - k));
                ph->key[colon - k] = 0;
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
                    ph->title[tl] = 0;
                    tc_strlcpy(ph->desc, dash + 3, sizeof ph->desc);
                } else {
                    tc_strlcpy(ph->title, k, sizeof ph->title);
                }
                cur = ph;
                n++;
            }
        } else if (in_sec && cur && (line[0] == ' ' || line[0] == '\t')) {
            const char *c;
            take_flags(line, &flags);
            if (flags.review) cur->review = 1;
            if (flags.iterative) cur->iterative = 1;
            if (flags.verify) cur->verify = 1;
            if (flags.selftest) cur->selftest = 1;
            if (flags.run) cur->run = 1;
            if (flags.readcode) cur->readcode = 1;
            if (flags.runfail) cur->runfail = 1;
            if (flags.repro) cur->repro = 1;
            if (flags.sources) cur->sources = 1;
            if (flags.tools[0]) tc_strlcpy(cur->tools, flags.tools, sizeof cur->tools);
            c = line;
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

/* "(doc name: A; B)" inside the description -> doc + sections */
static void take_doc(phase_t *ph)
{
    char *d = strstr(ph->desc, "(doc "), *end, *colon;
    if (!d) return;
    end = strchr(d, ')');
    if (!end) return;
    *end = 0;
    colon = strchr(d + 5, ':');
    if (colon) {
        size_t n = (size_t)(colon - (d + 5));
        char *sec = colon + 1;
        if (n >= sizeof ph->doc) n = sizeof ph->doc - 1;
        memcpy(ph->doc, d + 5, n);
        ph->doc[n] = 0;
        while (*sec == ' ') sec++;
        tc_strlcpy(ph->sections, sec, sizeof ph->sections);
    } else {
        tc_strlcpy(ph->doc, d + 5, sizeof ph->doc);
    }
    memmove(d, end + 1, strlen(end + 1) + 1);
    while (d > ph->desc && d[-1] == ' ') {
        memmove(d - 1, d, strlen(d) + 1);
        d--;
    }
}

int tplan_parse_phases(const char *t, phase_t *out, int max)
{
    int n = parse_list(t, "phases", out, max), i;
    for (i = 0; i < n; i++) take_doc(&out[i]);
    return n;
}

void tplan_doc_path(const tplan_t *tp, const phase_t *ph, char *out, size_t outlen)
{
    size_t l;
    out[0] = 0;
    if (!ph || !ph->doc[0] || !tp->path_json[0]) return;
    if (strchr(ph->doc, '/')) { /* explicit path, {plan} = plan name */
        char slug[300];
        const char *base = strrchr(tp->path_json, '/'), *ph1;
        size_t bl;
        base = base ? base + 1 : tp->path_json;
        tc_strlcpy(slug, base, sizeof slug);
        bl = strlen(slug);
        if (bl > 5 && !strcmp(slug + bl - 5, ".json")) slug[bl - 5] = 0;
        ph1 = strstr(ph->doc, "{plan}");
        if (ph1)
            snprintf(out, outlen, "%.*s%s%s", (int)(ph1 - ph->doc), ph->doc, slug, ph1 + 6);
        else
            tc_strlcpy(out, ph->doc, outlen);
        return;
    }
    tc_strlcpy(out, tp->path_json, outlen);
    l = strlen(out);
    if (l > 5 && !strcmp(out + l - 5, ".json")) out[l - 5] = 0;
    snprintf(out + strlen(out), outlen - strlen(out), ".%s.md", ph->doc);
}

/* Missing "## Section" headings of a document, ';'-separated list in 'sections'. */
static void doc_missing(const char *text, const char *sections, buf_t *missing)
{
    const char *p = sections;
    while (*p) {
        const char *semi = strchr(p, ';');
        size_t n = semi ? (size_t)(semi - p) : strlen(p);
        char sec[100];
        const char *t;
        int found = 0;
        while (n && *p == ' ') { p++; n--; }
        while (n && p[n - 1] == ' ') n--;
        if (n >= sizeof sec) n = sizeof sec - 1;
        memcpy(sec, p, n);
        sec[n] = 0;
        for (t = text; sec[0] && (t = strchr(t, '#')) != NULL; t++) {
            const char *h = t;
            if (t != text && t[-1] != '\n') continue;
            while (*h == '#') h++;
            while (*h == ' ') h++;
            if (tc_strcasecmp_prefix(h, sec)) { found = 1; break; }
        }
        if (sec[0] && !found) buf_printf(missing, "%s\"## %s\"", missing->len ? ", " : "", sec);
        if (!semi) break;
        p = semi + 1;
    }
}

int tplan_parse_stages(const char *t, phase_t *out, int max)
{
    return parse_list(t, "iteration", out, max);
}

const phase_t *tplan_step_phase(const tplan_t *tp, const step_t *s)
{
    int i;
    if (!tp || !s) return NULL;
    if (s->iter > 0 && s->stage[0]) {
        for (i = 0; i < tp->nstages; i++)
            if (!strcmp(tp->stages[i].key, s->stage)) return &tp->stages[i];
    }
    for (i = 0; i < tp->nphases; i++)
        if (!strcmp(tp->phases[i].key, s->phase)) return &tp->phases[i];
    return NULL;
}

void tplan_set_stages(tplan_t *tp, const phase_t *stages, int n)
{
    int i;
    tp->nstages = 0;
    for (i = 0; i < n && i < TPLAN_MAX_STAGES; i++) tp->stages[tp->nstages++] = stages[i];
}

/* phases whose steps tinycode generates itself */
static int gen_phase(const phase_t *ph)
{
    return ph->iterative || ph->verify || ph->selftest;
}

static int stage_index(const tplan_t *tp, const char *key)
{
    int i;
    for (i = 0; i < tp->nstages; i++)
        if (strcmp(tp->stages[i].key, key) == 0) return i;
    return -1;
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
    free(s->log);
    free(s->check);
    free(s->ask);
    memset(s, 0, sizeof *s);
}

void tplan_free(tplan_t *tp)
{
    int i;
    if (!tp) return;
    for (i = 0; i < tp->n; i++) step_free(&tp->steps[i]);
    for (i = 0; i < tp->nreq; i++) {
        free(tp->reqs[i].text);
        free(tp->reqs[i].acceptance);
        free(tp->reqs[i].evidence);
    }
    for (i = 0; i < tp->niters; i++) free(tp->iter_titles[i]);
    free(tp->notes);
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

int tplan_check_parses(const char *cmd)
{
    int status = 0;
    pid_t pid;
    if (!cmd || !*cmd) return 0;
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    if (pid < 0) return 1; /* cannot tell: let the command itself decide */
    if (pid == 0) {
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) {
            dup2(fd, 0);
            dup2(fd, 1);
            dup2(fd, 2);
        }
        execl("/bin/sh", "sh", "-n", "-c", cmd, (char *)NULL);
        _exit(0);
    }
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return 1;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

int tplan_drop_bad_checks(tplan_t *tp, buf_t *out)
{
    int i, n = 0;
    for (i = 0; i < tp->n; i++) {
        step_t *s = &tp->steps[i];
        buf_t dw;
        if (!s->check || !*s->check || tplan_check_parses(s->check)) continue;
        if (out) buf_printf(out, "%sstep %d: `%s`", n ? "\n" : "", s->id, s->check);
        buf_init(&dw);
        if (strstr(s->done_when, s->check)) buf_puts(&dw, s->done_when);
        else buf_printf(&dw, "%s%s%s", s->done_when, *s->done_when ? "; " : "", s->check);
        free(s->done_when);
        s->done_when = xstrdup(buf_str(&dw));
        buf_free(&dw);
        free(s->check);
        s->check = NULL;
        n++;
    }
    return n;
}

/* A "check" that sh cannot parse is prose; say so in a way a small model can act on. */
static int check_ok(const char *cmd, const char *where, char *err, size_t errlen)
{
    if (!*cmd || tplan_check_parses(cmd)) return 1;
    snprintf(err, errlen,
             "%s is not a shell command: \"%.200s\". A check is run by sh exactly as written "
             "and must exit 0, e.g. \"swift build\" or \"test -f out.txt\". Put the command "
             "there, or leave the check out and describe the condition in done_when.",
             where, cmd);
    return 0;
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
    /* no "check" here: at planning time it is too early to know the command. The model
       gives it with step_done, when the work exists. */
    if (*json_get_str(in, "user_check", ""))
        st->ask = trimdup(json_get_str(in, "user_check", ""));
    return 0;
}

static void free_reqs(tplan_t *tp)
{
    int i;
    for (i = 0; i < tp->nreq; i++) {
        free(tp->reqs[i].text);
        free(tp->reqs[i].acceptance);
        free(tp->reqs[i].evidence);
    }
    tp->nreq = 0;
}

static req_t *find_req(tplan_t *tp, const char *id)
{
    int i;
    for (i = 0; i < tp->nreq; i++)
        if (strcmp(tp->reqs[i].id, id) == 0) return &tp->reqs[i];
    return NULL;
}

static int parse_reqs(tplan_t *tp, const json_value *arr, int required, char *err, size_t errlen)
{
    const json_value *r;
    free_reqs(tp);
    if (!arr || arr->type != JSON_ARRAY || json_count(arr) == 0) {
        if (!required) return 0;
        snprintf(err, errlen, "Missing 'requirements': list what the result must do, each "
                              "{\"id\":\"R1\", \"text\", \"acceptance\": how to check it}.");
        return -1;
    }
    if (json_count(arr) > TPLAN_MAX_REQS) {
        snprintf(err, errlen, "Too many requirements (max %d).", TPLAN_MAX_REQS);
        return -1;
    }
    for (r = arr->u.kids.head; r; r = r->next) {
        req_t *q = &tp->reqs[tp->nreq];
        const char *id = json_get_str(r, "id", ""), *text = json_get_str(r, "text", "");
        const char *acc = json_get_str(r, "acceptance", "");
        char defid[16];
        if (!*id) {
            snprintf(defid, sizeof defid, "R%d", tp->nreq + 1);
            id = defid;
        }
        if (!*text || !*acc) {
            snprintf(err, errlen, "Requirement %s needs 'text' and 'acceptance' (a concrete "
                                  "check, e.g. \"./calc 2 + 3 prints 5\").", id);
            free_reqs(tp);
            return -1;
        }
        if (find_req(tp, id)) {
            snprintf(err, errlen, "Requirement id %s is used twice.", id);
            free_reqs(tp);
            return -1;
        }
        memset(q, 0, sizeof *q);
        tc_strlcpy(q->id, id, sizeof q->id);
        q->text = trimdup(text);
        q->acceptance = trimdup(acc);
        q->evidence = xstrdup("");
        q->status = REQ_PENDING;
        q->manual = 0; /* nobody decides while the plan runs: every requirement is checked */
        tp->nreq++;
    }
    return 0;
}

/* covers array -> "R1,R2"; checks the ids. */
static int parse_covers(tplan_t *tp, const json_value *c, char *out, size_t outlen, int it,
                        char *err, size_t errlen)
{
    const json_value *x;
    out[0] = 0;
    if (!c || c->type != JSON_ARRAY || json_count(c) == 0) {
        snprintf(err, errlen, "Iteration %d needs 'covers': the requirement ids it implements, "
                              "e.g. [\"R1\"].", it);
        return -1;
    }
    for (x = c->u.kids.head; x; x = x->next) {
        const char *id = json_str(x, "");
        if (!find_req(tp, id)) {
            snprintf(err, errlen, "Iteration %d covers unknown requirement \"%s\".", it, id);
            return -1;
        }
        if (out[0]) strncat(out, ",", outlen - strlen(out) - 1);
        strncat(out, id, outlen - strlen(out) - 1);
    }
    return 0;
}

static int covers_has(const char *covers, const char *id)
{
    size_t l = strlen(id);
    const char *p = covers;
    while ((p = strstr(p, id)) != NULL) {
        if ((p == covers || p[-1] == ',') && (p[l] == 0 || p[l] == ',')) return 1;
        p += l;
    }
    return 0;
}

static void fill_step(step_t *st, const char *phase, const char *title, const char *detail,
                      const char *done_when)
{
    memset(st, 0, sizeof *st);
    tc_strlcpy(st->phase, phase, sizeof st->phase);
    st->title = xstrdup(title);
    st->detail = xstrdup(detail ? detail : "");
    st->done_when = xstrdup(done_when);
    st->note = xstrdup("");
    st->status = STEP_PENDING;
}

/* Expand one iteration into its stage steps; returns the number added or -1. */
static int expand_iteration(tplan_t *tp, const char *phase, int iter, const json_value *it,
                            const char *covers, const json_value *cmds, step_t *dst, int room)
{
    int k, n = 0;
    const char *ititle = json_get_str(it, "title", "Iteration");
    const char *idetail = json_get_str(it, "detail", "");
    const char *itest = json_get_str(it, "test", "");
    const char *idone = json_get_str(it, "done_when", "");
    for (k = 0; k < tp->nstages; k++) {
        const phase_t *sg = &tp->stages[k];
        char title[300], dw[600];
        const char *detail = "";
        const char *cmd = cmds && cmds->type == JSON_OBJECT ? json_get_str(cmds, sg->key, "") : "";
        if (n >= room) return -1;
        snprintf(title, sizeof title, "%s: %s", sg->title, ititle);
        if (k == 0) {
            detail = idetail;
            if (*idone) tc_strlcpy(dw, idone, sizeof dw);
            else snprintf(dw, sizeof dw, "code for %s is written", covers);
        } else if (sg->readcode) {
            tc_strlcpy(dw, "every file changed in this iteration was read and checked, findings "
                           "fixed, build and tests rerun after any change", sizeof dw);
        } else if (strstr(sg->key, "test")) {
            detail = itest;
            if (*itest) snprintf(dw, sizeof dw, "tests pass: %s (run in this step)", itest);
            else snprintf(dw, sizeof dw, "tests for %s pass (run in this step)", covers);
        } else if (sg->run) {
            snprintf(dw, sizeof dw, "%s succeeds when run in this step (exit 0)", sg->title);
        } else {
            snprintf(dw, sizeof dw, "%s done for %s", sg->title, covers);
        }
        if (*cmd && k > 0 && !sg->readcode)
            snprintf(dw, sizeof dw, "`%s` exits 0 (tinycode runs it)", cmd);
        fill_step(&dst[n], phase, title, detail, dw);
        if (*cmd) dst[n].check = trimdup(cmd);
        dst[n].iter = iter;
        tc_strlcpy(dst[n].stage, sg->key, sizeof dst[n].stage);
        tc_strlcpy(dst[n].covers, covers, sizeof dst[n].covers);
        n++;
    }
    return n;
}

static void default_stages(tplan_t *tp)
{
    phase_t st[TPLAN_MAX_STAGES];
    int n = tplan_parse_stages(DEFAULT_TEMPLATE, st, TPLAN_MAX_STAGES);
    tplan_set_stages(tp, st, n);
}

/* All structural problems of a create_plan input at once (small models otherwise need one
   round trip per problem). Returns the number of problems; the detailed checks follow. */
static int plan_problems(const tplan_t *tp, const json_value *in, int sdlc, int verify,
                         buf_t *out)
{
    const json_value *steps = json_get(in, "steps"), *iters = json_get(in, "iterations");
    const json_value *reqs = json_get(in, "requirements"), *s;
    int n = 0, k, i;
    if (!*json_get_str(in, "title", "")) {
        buf_puts(out, "\n- Missing 'title': give the plan a short title.");
        n++;
    }
    if ((sdlc || verify) && (!reqs || reqs->type != JSON_ARRAY || json_count(reqs) == 0)) {
        buf_puts(out, "\n- Missing 'requirements': each {\"id\":\"R1\", \"text\", "
                      "\"acceptance\": how to check it}.");
        n++;
    }
    if (sdlc && (!iters || iters->type != JSON_ARRAY || json_count(iters) == 0)) {
        buf_puts(out, "\n- Missing 'iterations': each {\"title\", \"covers\": [requirement "
                      "ids], \"detail\", \"test\"}.");
        n++;
    }
    if (sdlc && iters && iters->type == JSON_ARRAY) {
        for (i = 1, s = iters->u.kids.head; s; s = s->next, i++)
            if (s->type != JSON_OBJECT || !*json_get_str(s, "title", "")) {
                buf_printf(out, "\n- Iteration %d has no title.", i);
                n++;
            }
    }
    if (tp->nphases && steps && steps->type == JSON_ARRAY) {
        for (i = 1, s = steps->u.kids.head; s; s = s->next, i++) {
            const char *ph = s->type == JSON_OBJECT ? json_get_str(s, "phase", "") : "";
            int pi = phase_index((tplan_t *)tp, ph);
            if (pi < 0) {
                buf_printf(out, "\n- Step %d has %s phase \"%s\".", i,
                           *ph ? "an unknown" : "no", ph);
                n++;
            } else if (gen_phase(&tp->phases[pi])) {
                buf_printf(out, "\n- Step %d uses phase \"%s\", whose steps tinycode generates "
                           "itself - %s.", i, ph, tp->phases[pi].iterative
                               ? "describe that work in 'iterations'" : "leave it out");
                n++;
            }
        }
    }
    for (k = 0; k < tp->nphases; k++) {
        int found = 0;
        if (tp->phases[k].optional || gen_phase(&tp->phases[k])) continue;
        for (s = steps && steps->type == JSON_ARRAY ? steps->u.kids.head : NULL; s; s = s->next)
            if (s->type == JSON_OBJECT && !strcmp(json_get_str(s, "phase", ""),
                                                  tp->phases[k].key))
                found = 1;
        if (!found) {
            buf_printf(out, "\n- No step for the required phase \"%s\" (%s).",
                       tp->phases[k].key, tp->phases[k].title);
            n++;
        }
    }
    return n;
}

int tplan_from_input(tplan_t *tp, const json_value *in, const phase_t *phases, int nphases,
                     char *err, size_t errlen)
{
    const json_value *steps = json_get(in, "steps"), *iters = json_get(in, "iterations"), *s;
    const char *title = json_get_str(in, "title", NULL);
    step_t *tmp, *out;
    int nt = 0, no = 0, k, i, j, sdlc = 0, verify = 0, rc = -1;
    char covers[TPLAN_MAX_ITERS][128];

    tp->nphases = 0;
    for (k = 0; k < nphases && k < TPLAN_MAX_PHASES; k++) {
        tp->phases[tp->nphases++] = phases[k];
        if (phases[k].iterative) sdlc = 1;
        if (phases[k].verify) verify = 1;
    }
    if (sdlc && tp->nstages == 0) default_stages(tp);
    {
        buf_t pb;
        int np;
        buf_init(&pb);
        np = plan_problems(tp, in, sdlc, verify, &pb);
        if (np > 1) {
            buf_t m;
            buf_init(&m);
            buf_printf(&m, "The plan has %d problems - fix all of them in the next create_plan "
                           "call:%s", np, pb.p);
            if (tp->nphases) {
                buf_puts(&m, "\nPhases that take 'steps' (in this order):");
                for (k = 0; k < tp->nphases; k++)
                    if (!gen_phase(&tp->phases[k]))
                        buf_printf(&m, " %s%s", tp->phases[k].key,
                                   tp->phases[k].optional ? "(optional)" : "");
            }
            tc_strlcpy(err, m.p, errlen);
            buf_free(&m);
            buf_free(&pb);
            return -1;
        }
        buf_free(&pb);
    }
    if (!title || !*title) {
        snprintf(err, errlen, "Missing 'title': give the plan a short title.");
        return -1;
    }
    {
        const json_value *cmds = json_get(in, "commands"), *c;
        for (c = cmds && cmds->type == JSON_OBJECT ? cmds->u.kids.head : NULL; c; c = c->next) {
            char where[96];
            if (c->type != JSON_STRING) continue;
            snprintf(where, sizeof where, "commands.%.60s", c->key ? c->key : "?");
            if (!check_ok(c->u.str.s, where, err, errlen)) return -1;
        }
    }
    if (steps && steps->type != JSON_ARRAY) {
        snprintf(err, errlen, "'steps' must be an array.");
        return -1;
    }
    if (!sdlc && json_count(steps) < 2) {
        snprintf(err, errlen, "'steps' must be an array with at least 2 steps, each "
                              "{\"title\", \"detail\", \"done_when\"}.");
        return -1;
    }
    if (json_count(steps) > TPLAN_MAX_STEPS) {
        snprintf(err, errlen, "Too many steps (%lu, max %d). Merge small steps.",
                 (unsigned long)json_count(steps), TPLAN_MAX_STEPS);
        return -1;
    }
    if (parse_reqs(tp, json_get(in, "requirements"), sdlc || verify, err, errlen) != 0)
        return -1;

    tmp = (step_t *)xcalloc(TPLAN_MAX_STEPS, sizeof *tmp);
    out = (step_t *)xcalloc(TPLAN_MAX_STEPS, sizeof *out);
    for (s = steps ? steps->u.kids.head : NULL; s; s = s->next) {
        if (s->type != JSON_OBJECT) {
            snprintf(err, errlen, "Step %d must be an object {\"phase\", \"title\", \"detail\", "
                                  "\"done_when\"}.", nt + 1);
            goto done;
        }
        if (set_step(&tmp[nt], 0, s, err, errlen, nt + 1) != 0) goto done;
        tc_strlcpy(tmp[nt].phase, json_get_str(s, "phase", ""), sizeof tmp[nt].phase);
        nt++;
        if (tp->nphases) {
            step_t *st = &tmp[nt - 1];
            int pi = phase_index(tp, st->phase);
            if (pi < 0) {
                buf_t m;
                buf_init(&m);
                buf_printf(&m, "Step %d (\"%s\") has %s phase \"%s\". Use one of:", nt,
                           st->title, st->phase[0] ? "an unknown" : "no", st->phase);
                for (k = 0; k < tp->nphases; k++)
                    if (!gen_phase(&tp->phases[k]))
                        buf_printf(&m, " %s", tp->phases[k].key);
                buf_puts(&m, ".");
                tc_strlcpy(err, m.p, errlen);
                buf_free(&m);
                goto done;
            }
            if (gen_phase(&tp->phases[pi])) {
                snprintf(err, errlen, "Step %d (\"%s\") uses phase \"%s\", whose steps tinycode "
                         "generates itself (%s). Do not list them in 'steps'.", nt, st->title,
                         st->phase, tp->phases[pi].iterative
                             ? "describe them in 'iterations' instead" : "automatically");
                goto done;
            }
        }
    }
    if (sdlc) {
        int it = 0;
        if (!iters || iters->type != JSON_ARRAY || json_count(iters) == 0) {
            snprintf(err, errlen, "Missing 'iterations': split the work into iterations, each "
                     "{\"title\", \"covers\": [requirement ids], \"detail\", \"test\"}. Every "
                     "requirement must be covered by an iteration.");
            goto done;
        }
        if (json_count(iters) > TPLAN_MAX_ITERS) {
            snprintf(err, errlen, "Too many iterations (max %d).", TPLAN_MAX_ITERS);
            goto done;
        }
        for (s = iters->u.kids.head; s; s = s->next) {
            it++;
            if (!*json_get_str(s, "title", "")) {
                snprintf(err, errlen, "Iteration %d has no title.", it);
                goto done;
            }
            if (parse_covers(tp, json_get(s, "covers"), covers[it - 1], sizeof covers[0], it,
                             err, errlen) != 0)
                goto done;
        }
        for (i = 0; i < tp->nreq; i++) {
            int found = 0;
            for (j = 0; j < it; j++)
                if (covers_has(covers[j], tp->reqs[i].id)) found = 1;
            if (!found) {
                snprintf(err, errlen, "Requirement %s (\"%s\") is not covered by any iteration. "
                         "Add it to an iteration's 'covers'.", tp->reqs[i].id, tp->reqs[i].text);
                goto done;
            }
        }
    } else if (iters && json_count(iters)) {
        snprintf(err, errlen, "The plan template has no iterative phase: put all work into "
                              "'steps' instead of 'iterations'.");
        goto done;
    }
    for (k = 0; k < tp->nphases; k++) { /* required phases need steps */
        int found = 0;
        if (tp->phases[k].optional || gen_phase(&tp->phases[k])) continue;
        for (j = 0; j < nt; j++)
            if (strcmp(tmp[j].phase, tp->phases[k].key) == 0) found = 1;
        if (!found) {
            snprintf(err, errlen, "The plan has no step for the required phase \"%s\" (%s). "
                     "Add at least one step with phase \"%s\".", tp->phases[k].key,
                     tp->phases[k].title, tp->phases[k].key);
            goto done;
        }
    }
    /* assemble in phase order */
    if (!tp->nphases) {
        for (j = 0; j < nt; j++) out[no++] = tmp[j];
        nt = 0;
    } else {
        for (k = 0; k < tp->nphases; k++) {
            const phase_t *ph = &tp->phases[k];
            if (ph->iterative) {
                int it = 0;
                for (s = iters->u.kids.head; s; s = s->next) {
                    int added = expand_iteration(tp, ph->key, it + 1, s, covers[it],
                                                 json_get(in, "commands"), out + no,
                                                 TPLAN_MAX_STEPS - no);
                    if (added < 0) {
                        snprintf(err, errlen, "The plan is too big (max %d steps). Use fewer "
                                              "iterations.", TPLAN_MAX_STEPS);
                        goto done;
                    }
                    no += added;
                    it++;
                }
            } else if (ph->selftest) {
                if (!tplan_selftest_reqs(tp)) continue; /* only the user can judge them all */
                if (no >= TPLAN_MAX_STEPS) goto toobig;
                fill_step(&out[no++], ph->key, "Write the self-test",
                          "Write the product's self-test and the script that starts it; give "
                          "the start command as step_done 'check'.",
                          "the self-test command runs and does not report PASS for every "
                          "requirement yet, because the feature is not written");
            } else if (ph->verify) {
                if (no >= TPLAN_MAX_STEPS) goto toobig;
                fill_step(&out[no++], ph->key, "Verify requirements against acceptance criteria",
                          "tinycode goes through the requirements one by one; each is checked "
                          "against its acceptance criterion.",
                          "every requirement is verified");
            } else {
                for (j = 0; j < nt; j++) {
                    if (strcmp(tmp[j].phase, ph->key) != 0 || !tmp[j].title) continue;
                    if (no >= TPLAN_MAX_STEPS) goto toobig;
                    out[no++] = tmp[j];
                    tmp[j].title = NULL; /* moved */
                }
            }
        }
    }
    {   /* "commands": {"<phase key>": "cmd"} checks the last step of that phase */
        const json_value *cmds = json_get(in, "commands");
        for (i = no - 1; i >= 0 && cmds && cmds->type == JSON_OBJECT; i--) {
            const char *cmd = json_get_str(cmds, out[i].phase, "");
            if (out[i].stage[0] || out[i].check || !*cmd) continue;
            if (i + 1 < no && !strcmp(out[i + 1].phase, out[i].phase)) continue;
            out[i].check = trimdup(cmd);
        }
    }
    /* commit */
    for (i = 0; i < tp->n; i++) step_free(&tp->steps[i]);
    for (i = 0; i < no; i++) {
        tp->steps[i] = out[i];
        tp->steps[i].id = i + 1;
    }
    tp->n = no;
    no = 0;
    tp->next_id = tp->n + 1;
    for (i = 0; i < tp->niters; i++) free(tp->iter_titles[i]);
    tp->niters = 0;
    for (s = sdlc ? iters->u.kids.head : NULL; s && tp->niters < TPLAN_MAX_ITERS; s = s->next)
        tp->iter_titles[tp->niters++] = xstrdup(json_get_str(s, "title", ""));
    free(tp->title);
    tp->title = trimdup(title);
    rc = 0;
    goto done;
toobig:
    snprintf(err, errlen, "The plan is too big (max %d steps).", TPLAN_MAX_STEPS);
done:
    for (j = 0; j < nt; j++)
        if (tmp[j].title) step_free(&tmp[j]);
    for (j = 0; j < no; j++) step_free(&out[j]);
    free(tmp);
    free(out);
    if (rc != 0) free_reqs(tp);
    return rc;
}

const char *tplan_cmd(const tplan_t *tp, const char *name)
{
    int i;
    for (i = 0; i < tp->ncmds; i++)
        if (!strcmp(tp->cmds[i].name, name)) return tp->cmds[i].cmd;
    return NULL;
}

void tplan_cmd_set(tplan_t *tp, const char *name, const char *cmd)
{
    int i, k;
    if (!name || !*name || strlen(name) >= sizeof tp->cmds[0].name ||
        strlen(cmd) >= sizeof tp->cmds[0].cmd)
        return;
    for (i = 0; i < tp->ncmds && strcmp(tp->cmds[i].name, name); i++) {}
    if (!*cmd) {
        if (i < tp->ncmds) {
            for (; i + 1 < tp->ncmds; i++) tp->cmds[i] = tp->cmds[i + 1];
            tp->ncmds--;
        }
        return;
    }
    if (i == tp->ncmds) {
        if (tp->ncmds >= TPLAN_MAX_CMDS) return;
        tp->ncmds++;
        tc_strlcpy(tp->cmds[i].name, name, sizeof tp->cmds[i].name);
    }
    tc_strlcpy(tp->cmds[i].cmd, cmd, sizeof tp->cmds[i].cmd);
    for (k = 0; k < tp->n; k++) { /* the stage of that name is checked by the command */
        step_t *s = &tp->steps[k];
        const phase_t *sg;
        if (strcmp(s->stage, name) != 0 || s->check || s->status == STEP_DONE) continue;
        sg = tplan_step_phase(tp, s);
        if (sg && sg->run && !sg->readcode) s->check = xstrdup(cmd);
        /* the stage before a build that tinycode runs itself (auto) is checked by the
           same command: the work on the code goes on in one conversation until it
           builds, and the build step then passes without a model call */
        if (sg && sg->run && sg->autorun && k > 0 && tp->steps[k - 1].iter == s->iter &&
            tp->steps[k - 1].stage[0] && !tp->steps[k - 1].check &&
            tp->steps[k - 1].status != STEP_DONE)
            tp->steps[k - 1].check = xstrdup(cmd);
    }
}

json_value *tplan_to_json(const tplan_t *tp)
{
    json_value *j = json_object(), *arr = json_array();
    int i;
    json_set(j, "title", json_string(tp->title ? tp->title : ""));
    if (tp->type[0]) json_set(j, "type", json_string(tp->type));
    if (tp->repro[0]) json_set(j, "repro", json_string(tp->repro));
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
        if (s->log && *s->log) json_set(o, "log", json_string(s->log));
        if (s->iter) json_set(o, "iter", json_number(s->iter));
        if (s->stage[0]) json_set(o, "stage", json_string(s->stage));
        if (s->base[0]) json_set(o, "base", json_string(s->base));
        if (s->covers[0]) json_set(o, "covers", json_string(s->covers));
        if (s->check && *s->check) json_set(o, "check", json_string(s->check));
        if (s->ask && *s->ask) json_set(o, "user_check", json_string(s->ask));
        json_push(arr, o);
    }
    json_set(j, "steps", arr);
    if (tp->nreq) {
        json_value *ra = json_array();
        for (i = 0; i < tp->nreq; i++) {
            const req_t *q = &tp->reqs[i];
            json_value *o = json_object();
            static const char *const rs[] = {"pending", "verified", "failed", "deferred"};
            json_set(o, "id", json_string(q->id));
            json_set(o, "text", json_string(q->text));
            json_set(o, "acceptance", json_string(q->acceptance));
            json_set(o, "status", json_string(rs[q->status]));
            json_set(o, "evidence", json_string(q->evidence));
            if (q->manual) json_set(o, "manual", json_bool(1));
            json_push(ra, o);
        }
        json_set(j, "requirements", ra);
    }
    if (tp->niters) {
        json_value *ia = json_array();
        for (i = 0; i < tp->niters; i++) json_push(ia, json_string(tp->iter_titles[i]));
        json_set(j, "iterations", ia);
    }
    if (tp->nstages) {
        json_value *sa = json_array();
        for (i = 0; i < tp->nstages; i++) {
            json_value *o = json_object();
            json_set(o, "key", json_string(tp->stages[i].key));
            json_set(o, "title", json_string(tp->stages[i].title));
            json_set(o, "desc", json_string(tp->stages[i].desc));
            if (tp->stages[i].run) json_set(o, "run", json_bool(1));
            if (tp->stages[i].autorun) json_set(o, "auto", json_bool(1));
            if (tp->stages[i].readcode) json_set(o, "readcode", json_bool(1));
            if (tp->stages[i].selftest) json_set(o, "selftest", json_bool(1));
            if (tp->stages[i].tools[0]) json_set(o, "tools", json_string(tp->stages[i].tools));
            json_push(sa, o);
        }
        json_set(j, "stages", sa);
    }
    if (tp->notes && *tp->notes) json_set(j, "notes", json_string(tp->notes));
    if (tp->selftest[0]) json_set(j, "selftest", json_string(tp->selftest));
    if (tp->ncmds) {
        json_value *c = json_object();
        int ci;
        for (ci = 0; ci < tp->ncmds; ci++)
            json_set(c, tp->cmds[ci].name, json_string(tp->cmds[ci].cmd));
        json_set(j, "commands", c);
    }
    if (tp->nphases) {
        json_value *ph = json_array();
        for (i = 0; i < tp->nphases; i++) {
            json_value *o = json_object();
            json_set(o, "key", json_string(tp->phases[i].key));
            json_set(o, "title", json_string(tp->phases[i].title));
            json_set(o, "desc", json_string(tp->phases[i].desc));
            if (tp->phases[i].optional) json_set(o, "optional", json_bool(1));
            if (tp->phases[i].review) json_set(o, "review", json_bool(1));
            if (tp->phases[i].iterative) json_set(o, "iterative", json_bool(1));
            if (tp->phases[i].run) json_set(o, "run", json_bool(1));
            if (tp->phases[i].runfail) json_set(o, "run_fail", json_bool(1));
            if (tp->phases[i].repro) json_set(o, "repro", json_bool(1));
            if (tp->phases[i].sources) json_set(o, "sources", json_bool(1));
            if (tp->phases[i].readcode) json_set(o, "readcode", json_bool(1));
            if (tp->phases[i].doc[0]) {
                json_set(o, "doc", json_string(tp->phases[i].doc));
                json_set(o, "sections", json_string(tp->phases[i].sections));
            }
            if (tp->phases[i].verify) json_set(o, "verify", json_bool(1));
            if (tp->phases[i].selftest) json_set(o, "selftest", json_bool(1));
            if (tp->phases[i].tools[0]) json_set(o, "tools", json_string(tp->phases[i].tools));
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
    tc_strlcpy(tp->type, json_get_str(j, "type", ""), sizeof tp->type);
    tc_strlcpy(tp->repro, json_get_str(j, "repro", ""), sizeof tp->repro);
    tc_strlcpy(tp->selftest, json_get_str(j, "selftest", ""), sizeof tp->selftest);
    tp->task = xstrdup(json_get_str(j, "task", ""));
    if (json_get_str(j, "notes", NULL)) tp->notes = xstrdup(json_get_str(j, "notes", ""));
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
        if (json_get_str(s, "log", NULL)) st->log = xstrdup(json_get_str(s, "log", ""));
        st->iter = (int)json_get_num(s, "iter", 0);
        tc_strlcpy(st->stage, json_get_str(s, "stage", ""), sizeof st->stage);
        tc_strlcpy(st->base, json_get_str(s, "base", ""), sizeof st->base);
        tc_strlcpy(st->covers, json_get_str(s, "covers", ""), sizeof st->covers);
        if (*json_get_str(s, "check", "")) st->check = xstrdup(json_get_str(s, "check", ""));
        if (*json_get_str(s, "user_check", ""))
            st->ask = xstrdup(json_get_str(s, "user_check", ""));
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
        tc_strlcpy(ph->desc, json_get_str(s, "desc", ""), sizeof ph->desc);
        ph->optional = json_get_bool(s, "optional", 0);
        ph->review = json_get_bool(s, "review", 0);
        ph->iterative = json_get_bool(s, "iterative", 0);
        ph->verify = json_get_bool(s, "verify", 0);
        ph->selftest = json_get_bool(s, "selftest", 0);
        ph->run = json_get_bool(s, "run", 0);
        ph->runfail = json_get_bool(s, "run_fail", 0);
        ph->repro = json_get_bool(s, "repro", 0);
        ph->sources = json_get_bool(s, "sources", 0);
        ph->readcode = json_get_bool(s, "readcode", 0);
        tc_strlcpy(ph->doc, json_get_str(s, "doc", ""), sizeof ph->doc);
        tc_strlcpy(ph->sections, json_get_str(s, "sections", ""), sizeof ph->sections);
        tc_strlcpy(ph->tools, json_get_str(s, "tools", ""), sizeof ph->tools);
    }
    for (s = json_get(j, "stages") ? json_get(j, "stages")->u.kids.head : NULL;
         s && tp->nstages < TPLAN_MAX_STAGES; s = s->next) {
        phase_t *ph = &tp->stages[tp->nstages++];
        memset(ph, 0, sizeof *ph);
        tc_strlcpy(ph->key, json_get_str(s, "key", ""), sizeof ph->key);
        tc_strlcpy(ph->title, json_get_str(s, "title", ""), sizeof ph->title);
        tc_strlcpy(ph->desc, json_get_str(s, "desc", ""), sizeof ph->desc);
        ph->run = json_get_bool(s, "run", 0);
        ph->autorun = json_get_bool(s, "auto", 0);
        ph->readcode = json_get_bool(s, "readcode", 0);
        ph->selftest = json_get_bool(s, "selftest", 0);
        tc_strlcpy(ph->tools, json_get_str(s, "tools", ""), sizeof ph->tools);
    }
    for (s = json_get(j, "requirements") ? json_get(j, "requirements")->u.kids.head : NULL;
         s && tp->nreq < TPLAN_MAX_REQS; s = s->next) {
        req_t *q = &tp->reqs[tp->nreq++];
        const char *st = json_get_str(s, "status", "pending");
        memset(q, 0, sizeof *q);
        tc_strlcpy(q->id, json_get_str(s, "id", ""), sizeof q->id);
        q->text = xstrdup(json_get_str(s, "text", ""));
        q->acceptance = xstrdup(json_get_str(s, "acceptance", ""));
        q->evidence = xstrdup(json_get_str(s, "evidence", ""));
        q->status = !strcmp(st, "verified") ? REQ_VERIFIED : !strcmp(st, "failed") ? REQ_FAILED
                    : !strcmp(st, "deferred") ? REQ_DEFERRED : REQ_PENDING;
        q->manual = json_get_bool(s, "manual", 0);
    }
    for (s = json_get(j, "iterations") ? json_get(j, "iterations")->u.kids.head : NULL;
         s && tp->niters < TPLAN_MAX_ITERS; s = s->next)
        tp->iter_titles[tp->niters++] = xstrdup(json_str(s, ""));
    if (tp->n == 0) {
        snprintf(err, errlen, "plan has no steps");
        tplan_free(tp);
        return NULL;
    }
    tp->next_id = maxid + 1;
    {
        const json_value *c = json_get(j, "commands"), *x;
        for (x = c && c->type == JSON_OBJECT ? c->u.kids.head : NULL; x; x = x->next)
            if (x->type == JSON_STRING && x->key && tp->ncmds < TPLAN_MAX_CMDS &&
                strlen(x->key) < sizeof tp->cmds[0].name) {
                tc_strlcpy(tp->cmds[tp->ncmds].name, x->key, sizeof tp->cmds[0].name);
                tc_strlcpy(tp->cmds[tp->ncmds].cmd, x->u.str.s, sizeof tp->cmds[0].cmd);
                tp->ncmds++;
            }
    }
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

/* Append a line to a newline-separated journal, keeping at most max bytes
   (oldest lines are dropped). */
static void journal_append(char **j, const char *line, size_t max)
{
    buf_t b;
    const char *cur = *j ? *j : "";
    buf_init(&b);
    buf_puts(&b, cur);
    if (b.len) buf_putc(&b, '\n');
    buf_puts(&b, line);
    while (b.len > max) {
        char *nl = strchr(b.p, '\n');
        if (!nl) {
            b.len = max;
            b.p[max] = 0;
            break;
        }
        buf_consume(&b, (size_t)(nl - b.p) + 1);
    }
    free(*j);
    *j = buf_detach(&b);
}

void tplan_log(tplan_t *tp, const char *entry)
{
    step_t *s = tplan_current(tp);
    char line[300];
    if (!s) return; /* also a pending current step: the model may have forgotten to start it */
    tc_strlcpy(line, entry, sizeof line);
    /* skip exact repeats of the last entry (e.g. the same file written twice) */
    if (s->log) {
        const char *last = strrchr(s->log, '\n');
        last = last ? last + 1 : s->log;
        if (strcmp(last, line) == 0) return;
    }
    journal_append(&s->log, line, 1500);
}

void tplan_note(tplan_t *tp, const char *text)
{
    step_t *s = tplan_current(tp);
    buf_t b;
    const char *p;
    buf_init(&b);
    if (s) buf_printf(&b, "[step %d] ", s->id);
    for (p = text; *p; p++) buf_putc(&b, *p == '\n' ? ' ' : *p);
    journal_append(&tp->notes, b.p, 6000);
    buf_free(&b);
}

static int is_gen_phase(const tplan_t *tp, const char *phase, int *iterative)
{
    int pi = phase_index(tp, phase);
    if (iterative) *iterative = pi >= 0 && tp->phases[pi].iterative;
    return pi >= 0 && gen_phase(&tp->phases[pi]);
}

static int sort_key_cmp(const tplan_t *tp, const step_t *a, const step_t *b)
{
    int pa = phase_index(tp, a->phase), pb = phase_index(tp, b->phase);
    if (pa != pb) return pa - pb;
    if (a->iter != b->iter) return a->iter - b->iter;
    if (a->stage[0] && b->stage[0]) return stage_index(tp, a->stage) - stage_index(tp, b->stage);
    return 0;
}

int tplan_revise(tplan_t *tp, const json_value *in, char *err, size_t errlen)
{
    const json_value *steps = (in && in->type == JSON_ARRAY) ? in : json_get(in, "steps");
    const json_value *iters = (in && in->type == JSON_OBJECT) ? json_get(in, "iterations") : NULL;
    int has_steps = steps && steps->type == JSON_ARRAY && json_count(steps) > 0;
    int has_iters = iters && iters->type == JSON_ARRAY && json_count(iters) > 0;
    step_t *keep, *add;
    int nk = 0, na = 0, i, k, last = 0, rc = -1, iterphase = -1, maxiter = 0, it;
    const json_value *s;
    char cov[128];

    if (!has_steps && !has_iters) {
        snprintf(err, errlen, "Give the new remaining work: 'steps' [{phase, title, detail, "
                              "done_when}] and/or 'iterations' [{title, covers, detail, test}].");
        return -1;
    }
    for (k = 0; k < tp->nphases; k++)
        if (tp->phases[k].iterative) iterphase = k;
    if (has_iters && iterphase < 0) {
        snprintf(err, errlen, "This plan has no iterative phase; revise it with 'steps'.");
        return -1;
    }
    keep = (step_t *)xcalloc(TPLAN_MAX_STEPS, sizeof *keep);
    add = (step_t *)xcalloc(TPLAN_MAX_STEPS, sizeof *add);
    for (i = 0; i < tp->n; i++) {
        const step_t *st = &tp->steps[i];
        int iterative, gen = is_gen_phase(tp, st->phase, &iterative);
        int replace = st->status == STEP_PENDING &&
                      ((iterative && has_iters) || (!gen && has_steps) || (!tp->nphases && has_steps));
        if (st->iter > maxiter) maxiter = st->iter;
        if (replace) continue;
        keep[nk++] = *st;
        if (tp->nphases && st->status != STEP_SKIPPED && st->status != STEP_PENDING) {
            int pi = phase_index(tp, st->phase);
            if (pi > last) last = pi;
        }
    }
    for (s = has_steps ? steps->u.kids.head : NULL; s; s = s->next) {
        step_t *st = &add[na];
        if (s->type != JSON_OBJECT || set_step(st, 0, s, err, errlen, na + 1) != 0) {
            if (s->type != JSON_OBJECT) snprintf(err, errlen, "New step %d must be an object.", na + 1);
            goto done;
        }
        tc_strlcpy(st->phase, json_get_str(s, "phase", ""), sizeof st->phase);
        na++;
        if (tp->nphases) {
            int pi = phase_index(tp, st->phase);
            if (pi < 0) {
                snprintf(err, errlen, "New step %d (\"%s\") has unknown phase \"%s\".", na,
                         st->title, st->phase);
                goto done;
            }
            if (is_gen_phase(tp, st->phase, NULL)) {
                snprintf(err, errlen, "New step %d uses phase \"%s\", whose steps tinycode "
                         "generates; use 'iterations' for iteration work.", na, st->phase);
                goto done;
            }
            if (pi < last) {
                snprintf(err, errlen, "New step %d (\"%s\", phase %s) would come before "
                         "phase %s, which has already started. Order steps by phase.", na,
                         st->title, st->phase, tp->phases[last].key);
                goto done;
            }
        }
        if (nk + na > TPLAN_MAX_STEPS) goto toobig;
    }
    it = maxiter;
    for (s = has_iters ? iters->u.kids.head : NULL; s; s = s->next) {
        int added;
        it++;
        if (it > TPLAN_MAX_ITERS) {
            snprintf(err, errlen, "Too many iterations (max %d).", TPLAN_MAX_ITERS);
            goto done;
        }
        if (iterphase < last) {
            snprintf(err, errlen, "Phase %s has already started; new iterations cannot be added "
                     "before it.", tp->phases[last].key);
            goto done;
        }
        if (!*json_get_str(s, "title", "")) {
            snprintf(err, errlen, "New iteration %d has no title.", it - maxiter);
            goto done;
        }
        if (parse_covers(tp, json_get(s, "covers"), cov, sizeof cov, it - maxiter, err, errlen))
            goto done;
        added = expand_iteration(tp, tp->phases[iterphase].key, it, s, cov, NULL, add + na,
                                 TPLAN_MAX_STEPS - nk - na);
        if (added < 0) goto toobig;
        na += added;
    }
    for (k = 0; k < tp->nphases; k++) { /* required phases still covered */
        int found = 0;
        if (tp->phases[k].optional || gen_phase(&tp->phases[k])) continue;
        for (i = 0; i < nk; i++)
            if (strcmp(keep[i].phase, tp->phases[k].key) == 0) found = 1;
        for (i = 0; i < na; i++)
            if (strcmp(add[i].phase, tp->phases[k].key) == 0) found = 1;
        if (!found) {
            snprintf(err, errlen, "The revised plan has no step for the required phase \"%s\" "
                     "(%s). Every required phase keeps at least one step: add one to 'steps', "
                     "e.g. {\"phase\":\"%s\",\"title\":\"...\",\"done_when\":\"...\"}, "
                     "in phase order.", tp->phases[k].key, tp->phases[k].title,
                     tp->phases[k].key);
            goto done;
        }
    }
    for (k = 0; k < tp->nreq; k++) { /* every requirement still has iteration work */
        int found = iterphase < 0;
        for (i = 0; i < nk && !found; i++)
            if (keep[i].status != STEP_SKIPPED && covers_has(keep[i].covers, tp->reqs[k].id))
                found = 1;
        for (i = 0; i < na && !found; i++)
            if (covers_has(add[i].covers, tp->reqs[k].id)) found = 1;
        if (!found && tp->reqs[k].status != REQ_DEFERRED) {
            snprintf(err, errlen, "Requirement %s would no longer be covered by any iteration.",
                     tp->reqs[k].id);
            goto done;
        }
    }
    /* commit: free replaced steps, then merge and sort by phase/iteration/stage */
    for (i = 0; i < tp->n; i++) {
        int kept = 0;
        for (k = 0; k < nk; k++)
            if (keep[k].title == tp->steps[i].title) kept = 1;
        if (!kept) step_free(&tp->steps[i]);
    }
    tp->n = 0;
    for (i = 0; i < nk; i++) tp->steps[tp->n++] = keep[i];
    for (i = 0; i < na; i++) {
        add[i].id = tp->next_id++;
        tp->steps[tp->n++] = add[i];
    }
    na = 0;
    if (has_iters) {
        it = maxiter;
        for (s = iters->u.kids.head; s && tp->niters < TPLAN_MAX_ITERS; s = s->next) {
            while (tp->niters < it) tp->iter_titles[tp->niters++] = xstrdup("");
            tp->iter_titles[tp->niters++] = xstrdup(json_get_str(s, "title", ""));
            it++;
        }
    }
    if (tp->nphases) {
        for (i = 1; i < tp->n; i++) { /* stable insertion sort */
            step_t x = tp->steps[i];
            k = i - 1;
            while (k >= 0 && sort_key_cmp(tp, &tp->steps[k], &x) > 0) {
                tp->steps[k + 1] = tp->steps[k];
                k--;
            }
            tp->steps[k + 1] = x;
        }
    }
    rc = 0;
    goto done;
toobig:
    snprintf(err, errlen, "Too many steps (max %d).", TPLAN_MAX_STEPS);
done:
    for (i = 0; i < na; i++) step_free(&add[i]);
    free(keep);
    free(add);
    return rc;
}

/* ---- code review from git: what changed since the iteration started ---- */

#define REVIEW_DIFF_MAX 24000 /* bytes of diff in a step's text, about 6k tokens */

/* Output of a shell command (stderr dropped); 0 when it exited 0. */
static int sh_out(const char *cmd, buf_t *out)
{
    char line[4096];
    size_t n;
    int st;
    FILE *f;
    buf_t c;
    buf_init(&c);
    buf_printf(&c, "%s 2>/dev/null", cmd);
    f = popen(buf_str(&c), "r");
    buf_free(&c);
    if (!f) return -1;
    while ((n = fread(line, 1, sizeof line, f)) > 0)
        if (out) buf_append(out, line, n);
    st = pclose(f);
    return st == 0 ? 0 : -1;
}

static void sh_quote(buf_t *b, const char *s)
{
    buf_putc(b, '\'');
    for (; *s; s++) {
        if (*s == '\'') buf_puts(b, "'\\''");
        else buf_putc(b, *s);
    }
    buf_putc(b, '\'');
}

static int is_sha(const char *s)
{
    size_t n = 0;
    for (; s[n]; n++)
        if (!isxdigit((unsigned char)s[n])) return 0;
    return n >= 7 && n < 48;
}

void tplan_mark_base(tplan_t *tp, int step_id)
{
    step_t *s = NULL;
    buf_t out;
    int i;
    for (i = 0; i < tp->n; i++)
        if (tp->steps[i].id == step_id) s = &tp->steps[i];
    if (!s || s->base[0] || (s->log && *s->log)) return; /* only a step that starts now */
    buf_init(&out);
    /* the work tree as it is, uncommitted changes included; nothing is touched */
    if (sh_out("git stash create", &out) != 0 || !out.len) {
        buf_reset(&out);
        if (sh_out("git rev-parse HEAD", &out) != 0) out.len = 0;
    }
    while (out.len && (out.p[out.len - 1] == '\n' || out.p[out.len - 1] == '\r'))
        out.p[--out.len] = 0;
    if (out.len && is_sha(out.p)) tc_strlcpy(s->base, out.p, sizeof s->base);
    buf_free(&out);
}

/* The commit a review of step s compares with: where its iteration (or the plan) started. */
static const char *review_base(const tplan_t *tp, const step_t *s)
{
    int i;
    for (i = 0; i < tp->n; i++) {
        const step_t *t = &tp->steps[i];
        if (s->iter && t->iter != s->iter) continue;
        if (t == s) break;
        if (t->status == STEP_SKIPPED) continue;
        return t->base[0] && is_sha(t->base) ? t->base : NULL; /* its first step decides */
    }
    return NULL;
}

static void iteration_files(const tplan_t *tp, int iter, char files[][256], int *n, int max);

/* The diff of the files changed, appended to out; 0 when git gave one. */
static int review_diff(const tplan_t *tp, const step_t *s, buf_t *out, size_t cap)
{
    const char *base = review_base(tp, s);
    char files[32][256];
    int nf, k, got = 0;
    buf_t cmd, d;
    if (!base) return -1;
    iteration_files(tp, s->iter ? s->iter : -1, files, &nf, 32);
    if (!nf) return -1;
    buf_init(&cmd);
    buf_init(&d);
    buf_printf(&cmd, "git diff --no-color %s --", base);
    for (k = 0; k < nf; k++) {
        buf_putc(&cmd, ' ');
        sh_quote(&cmd, files[k]);
    }
    if (sh_out(buf_str(&cmd), &d) != 0) {
        buf_free(&cmd);
        buf_free(&d);
        return -1;
    }
    for (k = 0; k < nf; k++) { /* a new file git does not track yet */
        buf_reset(&cmd);
        buf_puts(&cmd, "git ls-files --error-unmatch -- ");
        sh_quote(&cmd, files[k]);
        if (!tc_file_exists(files[k]) || sh_out(buf_str(&cmd), NULL) == 0) continue;
        buf_reset(&cmd);
        buf_puts(&cmd, "git diff --no-color --no-index -- /dev/null ");
        sh_quote(&cmd, files[k]);
        sh_out(buf_str(&cmd), &d); /* exits 1: there is a difference */
    }
    buf_free(&cmd);
    if (d.len) {
        got = 1;
        if (d.len > cap) {
            size_t cut = cap;
            while (cut > 0 && d.p[cut - 1] != '\n') cut--;
            buf_append(out, d.p, cut);
            buf_printf(out, "[the diff goes on: %lu more bytes are not shown. Read those "
                            "places with read_file (a definition by name).]\n",
                       (unsigned long)(d.len - cut));
        } else {
            buf_append(out, d.p, d.len);
            if (d.p[d.len - 1] != '\n') buf_putc(out, '\n');
        }
    }
    buf_free(&d);
    return got ? 0 : -1;
}

int tplan_review_has_diff(const tplan_t *tp, const step_t *s)
{
    buf_t d;
    int rc;
    if (!s) return 0;
    buf_init(&d);
    rc = review_diff(tp, s, &d, 64);
    buf_free(&d);
    return rc == 0;
}

/* Files written/edited in the steps of one iteration (from the journal). */
static void iteration_files(const tplan_t *tp, int iter, char files[][256], int *n, int max)
{
    int i, k;
    char plandir[1024];
    const char *sl = strrchr(tp->path_json, '/');
    plandir[0] = 0;
    if (sl) {
        size_t dl = (size_t)(sl - tp->path_json) + 1;
        if (dl < sizeof plandir) {
            memcpy(plandir, tp->path_json, dl);
            plandir[dl] = 0;
        }
    }
    *n = 0;
    for (i = 0; i < tp->n; i++) {
        const char *l = tp->steps[i].log;
        if ((iter >= 0 && tp->steps[i].iter != iter) || !l) continue;
        while (*l) {
            const char *nl = strchr(l, '\n'), *path = NULL;
            size_t len = nl ? (size_t)(nl - l) : strlen(l);
            if (!strncmp(l, "wrote ", 6)) path = l + 6;
            else if (!strncmp(l, "appended ", 9)) path = l + 9;
            else if (!strncmp(l, "edited ", 7)) path = l + 7;
            if (path && *n < max) {
                char p[256];
                size_t pl = len - (size_t)(path - l);
                int dup = 0;
                if (pl >= sizeof p) pl = sizeof p - 1;
                memcpy(p, path, pl);
                p[pl] = 0;
                if (plandir[0] && !strncmp(p, plandir, strlen(plandir))) dup = 1; /* plan docs */
                for (k = 0; k < *n; k++)
                    if (!strcmp(files[k], p)) dup = 1;
                if (!dup) tc_strlcpy(files[(*n)++], p, 256);
            }
            if (!nl) break;
            l = nl + 1;
        }
    }
}

/* Does the step's own journal contain this exact line? */
static int log_has(const step_t *s, const char *line)
{
    const char *l = s->log;
    size_t n = strlen(line);
    while (l && *l) {
        const char *nl = strchr(l, '\n');
        size_t len = nl ? (size_t)(nl - l) : strlen(l);
        if (len == n && !memcmp(l, line, n)) return 1;
        if (!nl) break;
        l = nl + 1;
    }
    return 0;
}

/* Last "ran `CMD` -> exit N" line of a journal with a failing (N != 0) or passing
   exit code; copies CMD. */
static int last_run(const char *log, int want_fail, char *cmd, size_t cmdlen)
{
    const char *l = log;
    int found = 0;
    while (l && *l) {
        const char *nl = strchr(l, '\n');
        size_t len = nl ? (size_t)(nl - l) : strlen(l);
        if (len > 6 && !strncmp(l, "ran `", 5)) {
            const char *e = l + len, *mark = NULL, *q;
            for (q = l + 5; q + 10 <= e; q++)
                if (!strncmp(q, "` -> exit ", 10)) mark = q;
            if (mark) {
                int code = atoi(mark + 10);
                if ((want_fail && code != 0) || (!want_fail && code == 0)) {
                    size_t cl = (size_t)(mark - (l + 5));
                    if (cl >= cmdlen) cl = cmdlen - 1;
                    memcpy(cmd, l + 5, cl);
                    cmd[cl] = 0;
                    found = 1;
                }
            }
        }
        if (!nl) break;
        l = nl + 1;
    }
    return found;
}

static int phase_checks(tplan_t *tp, const phase_t *ph, const char *plog, char *err,
                        size_t errlen)
{
    char cmd[200], line[300];
    if (ph->runfail) {
        if (!last_run(plog, 1, cmd, sizeof cmd)) {
            snprintf(err, errlen, "Phase %s needs a reproduction that FAILS: run the command or "
                     "test that shows the bug (bash) and see a non-zero exit code. A command that "
                     "passes does not prove the bug.", ph->title);
            return -1;
        }
        tc_strlcpy(tp->repro, cmd, sizeof tp->repro);
    }
    if (ph->repro && tp->repro[0]) {
        snprintf(line, sizeof line, "ran `%s` -> exit 0", tp->repro);
        if (!strstr(plog, line)) {
            snprintf(err, errlen, "Run the reproduction again in this phase - exactly `%s` - "
                     "it must now pass (exit 0). That proves the fix.", tp->repro);
            return -1;
        }
    }
    if (ph->run && !strstr(plog, "-> exit 0")) {
        snprintf(err, errlen, "Phase %s needs a successful command (bash, exit 0) - e.g. the "
                 "build and the test suite.", ph->title);
        return -1;
    }
    if (ph->readcode && !tplan_review_has_diff(tp, tplan_current((tplan_t *)tp))) {
        char files[32][256];
        int nf, i;
        buf_t missing;
        iteration_files(tp, -1, files, &nf, 32);
        buf_init(&missing);
        for (i = 0; i < nf; i++) {
            const char *p;
            int ok = 0;
            snprintf(line, sizeof line, "read %s\n", files[i]);
            for (p = plog; (p = strstr(p, line)) != NULL; p++)
                if (p == plog || p[-1] == '\n') { ok = 1; break; }
            if (!ok) buf_printf(&missing, " %s", files[i]);
        }
        if (missing.len) {
            snprintf(err, errlen, "A code review means reading the code: read_file these changed "
                     "files first:%s.", missing.p);
            buf_free(&missing);
            return -1;
        }
        buf_free(&missing);
    }
    return 0;
}

/* Stage-specific checks before a step may be marked done. */
static int done_check(tplan_t *tp, const step_t *s, char *err, size_t errlen)
{
    int si = s->stage[0] ? stage_index(tp, s->stage) : -1;
    int pi = phase_index(tp, s->phase);
    if (pi >= 0 && tp->phases[pi].verify && tp->nreq) {
        int i;
        buf_t m;
        buf_init(&m);
        for (i = 0; i < tp->nreq; i++)
            if (tp->reqs[i].status == REQ_PENDING || tp->reqs[i].status == REQ_FAILED)
                buf_printf(&m, " %s (%s)", tp->reqs[i].id,
                           tp->reqs[i].status == REQ_FAILED ? "failed" : "not verified");
        if (m.len) {
            snprintf(err, errlen, "Not all requirements are verified:%s.", m.p);
            buf_free(&m);
            return -1;
        }
        buf_free(&m);
    }
    if (pi >= 0 && tp->phases[pi].doc[0] && tp->path_json[0]) {
        int i, last = 1;
        for (i = 0; i < tp->n; i++)
            if (&tp->steps[i] != s && !strcmp(tp->steps[i].phase, s->phase) &&
                (tp->steps[i].status == STEP_PENDING || tp->steps[i].status == STEP_ACTIVE))
                last = 0;
        if (last) { /* the phase ends with this step: its document must exist */
            char path[1100];
            char *text;
            buf_t miss;
            tplan_doc_path(tp, &tp->phases[pi], path, sizeof path);
            text = tc_read_file(path, NULL);
            buf_init(&miss);
            if (text) doc_missing(text, tp->phases[pi].sections, &miss);
            if (!text || strlen(text) < 80 || miss.len) {
                char cwd[1024], full[2200];
                if (path[0] != '/' && getcwd(cwd, sizeof cwd))
                    snprintf(full, sizeof full, "%s/%s", cwd, path);
                else
                    tc_strlcpy(full, path, sizeof full);
                snprintf(err, errlen, "The %s phase ends with this step, so write its document "
                         "first: exactly %s (write_file, full path %s) with the sections "
                         "%s%s%s. Put your findings and decisions there - it is kept for the rest "
                         "of the work.",
                         tp->phases[pi].title, path, full, tp->phases[pi].sections,
                         miss.len ? ". Missing: " : (text ? ". It is too short" : ""),
                         miss.len ? miss.p : "");
                free(text);
                buf_free(&miss);
                return -1;
            }
            free(text);
            buf_free(&miss);
        }
    }
    if (pi >= 0 && !s->stage[0] && (tp->phases[pi].run || tp->phases[pi].runfail ||
                                     tp->phases[pi].repro || tp->phases[pi].readcode)) {
        int i, last = 1;
        buf_t plog;
        const phase_t *ph = &tp->phases[pi];
        for (i = 0; i < tp->n; i++)
            if (&tp->steps[i] != s && !strcmp(tp->steps[i].phase, s->phase) &&
                (tp->steps[i].status == STEP_PENDING || tp->steps[i].status == STEP_ACTIVE))
                last = 0;
        if (last) {
            int rc = 0;
            buf_init(&plog); /* journal of the whole phase */
            for (i = 0; i < tp->n; i++)
                if (!strcmp(tp->steps[i].phase, s->phase) && tp->steps[i].log) {
                    buf_puts(&plog, tp->steps[i].log);
                    buf_putc(&plog, '\n');
                }
            rc = phase_checks(tp, ph, buf_str(&plog), err, errlen);
            buf_free(&plog);
            if (rc) return -1;
        }
    }
    if (si < 0) return 0;
    if (tp->stages[si].run && !(s->log && strstr(s->log, "-> exit 0"))) {
        snprintf(err, errlen, "Step %d (%s) needs a successful command in this step: run it "
                 "with bash (exit 0) before marking the step done.", s->id, s->title);
        return -1;
    }
    if (tp->stages[si].readcode && !tplan_review_has_diff(tp, s)) {
        char files[32][256], line[300];
        int nf, i;
        buf_t missing;
        iteration_files(tp, s->iter, files, &nf, 32);
        buf_init(&missing);
        for (i = 0; i < nf; i++) {
            snprintf(line, sizeof line, "read %s", files[i]);
            if (!log_has(s, line)) buf_printf(&missing, " %s", files[i]);
        }
        if (missing.len) {
            snprintf(err, errlen, "A code review means reading the code: read_file these files "
                     "changed in this iteration first:%s.", missing.p);
            buf_free(&missing);
            return -1;
        }
        buf_free(&missing);
        if (s->log) { /* code changed during the review -> rebuild/retest after it */
            const char *l = s->log, *last_edit = NULL, *last_ok = NULL;
            while (*l) {
                if (!strncmp(l, "wrote ", 6) || !strncmp(l, "edited ", 7) ||
                    !strncmp(l, "appended ", 9))
                    last_edit = l;
                if (!strncmp(l, "ran ", 4)) {
                    const char *nl = strchr(l, '\n');
                    size_t len = nl ? (size_t)(nl - l) : strlen(l);
                    if (len > 9 && !memcmp(l + len - 9, "-> exit 0", 9)) last_ok = l;
                }
                l = strchr(l, '\n');
                if (!l) break;
                l++;
            }
            if (last_edit && (!last_ok || last_ok < last_edit)) {
                snprintf(err, errlen, "You changed code during the review. Rebuild and rerun "
                                      "the tests (bash, exit 0) before closing the review.");
                return -1;
            }
        }
    }
    return 0;
}

int tplan_verify_req(tplan_t *tp, const char *id, const char *status, const char *evidence,
                     char *err, size_t errlen)
{
    req_t *q = find_req(tp, id ? id : "");
    int st;
    if (!q) {
        buf_t m;
        int i;
        buf_init(&m);
        buf_printf(&m, "Unknown requirement \"%s\". Requirements:", id ? id : "");
        for (i = 0; i < tp->nreq; i++) buf_printf(&m, " %s", tp->reqs[i].id);
        tc_strlcpy(err, m.p, errlen);
        buf_free(&m);
        return -1;
    }
    st = !strcmp(status, "verified") ? REQ_VERIFIED : !strcmp(status, "failed") ? REQ_FAILED
         : !strcmp(status, "deferred") ? REQ_DEFERRED : -1;
    if (st < 0) {
        snprintf(err, errlen, "status must be verified, failed or deferred.");
        return -1;
    }
    if (!evidence || !*evidence) {
        snprintf(err, errlen, "Give the evidence: what you ran to check \"%s\" and what it "
                 "showed (or why it is deferred).", q->acceptance);
        return -1;
    }
    if (st == REQ_VERIFIED) {
        int i, need = 0;
        for (i = 0; i < tp->nphases; i++)
            if (tp->phases[i].verify && tp->phases[i].sources) need = 1;
        if (need && !strstr(evidence, "http") && !strchr(evidence, '/')) {
            snprintf(err, errlen, "The answer to %s needs its source in the evidence: a URL or a "
                     "repo/path (e.g. antirez/linenoise/linenoise.c).", q->id);
            return -1;
        }
    }
    q->status = st;
    free(q->evidence);
    q->evidence = xstrdup(evidence);
    return 0;
}

int tplan_reqs_verified(const tplan_t *tp)
{
    int i, n = 0;
    for (i = 0; i < tp->nreq; i++)
        if (tp->reqs[i].status == REQ_VERIFIED || tp->reqs[i].status == REQ_DEFERRED) n++;
    return n;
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
    if (st == STEP_DONE && done_check(tp, s, err, errlen) != 0) return -1;
    if (st == STEP_ACTIVE) {
        for (i = 0; i < tp->n; i++) {
            cur = &tp->steps[i];
            if (cur != s && cur->status == STEP_ACTIVE) {
                snprintf(err, errlen,
                         "Step %d (\"%s\") is still in progress. Finish it first (done with "
                         "evidence, skipped or blocked).",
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
    if (pos > 0) {
        tc_strlcpy(s->phase, tp->steps[pos - 1].phase, sizeof s->phase);
        s->iter = tp->steps[pos - 1].iter;
        tc_strlcpy(s->covers, tp->steps[pos - 1].covers, sizeof s->covers);
    }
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

/* ---------------- self-test ---------------- */

int tplan_is_selftest_step(const tplan_t *tp, const step_t *s)
{
    int pi = phase_index(tp, s->phase);
    return pi >= 0 && tp->phases[pi].selftest && !s->stage[0];
}

static int st_alnum(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

int tplan_selftest_req(const char *output, const char *id)
{
    size_t n = strlen(id);
    const char *p = output;
    int pass = 0;
    if (!n || !output) return 0;
    while ((p = strstr(p, id)) != NULL) {
        const char *q = p + n;
        if (p > output && st_alnum(p[-1])) { p = q; continue; }
        p = q;
        while (*q == ' ' || *q == '\t' || *q == ':' || *q == '=' || *q == '-') q++;
        if (q == p) continue; /* "R10" is not "R1" */
        if (!strncmp(q, "FAIL", 4) && !st_alnum(q[4])) return -1;
        if (!strncmp(q, "PASS", 4) && !st_alnum(q[4])) pass = 1;
    }
    return pass;
}

static int st_reported(const req_t *q)
{
    return !q->manual && q->status != REQ_DEFERRED;
}

int tplan_selftest_reqs(const tplan_t *tp)
{
    int i, n = 0;
    for (i = 0; i < tp->nreq; i++)
        if (st_reported(&tp->reqs[i])) n++;
    return n;
}

/* Does the product's self-test decide about this step? A step of an iteration stage
   marked (selftest) - there the self-test is also written and extended - or, in plans made
   before that flag, a test stage once the plan has a self-test command. */
int tplan_selftest_stage(const tplan_t *tp, const step_t *s)
{
    const phase_t *sg;
    if (!s->stage[0] || s->iter <= 0 || !s->covers[0]) return 0;
    if (tplan_selftest_eval(tp, "", s->covers, NULL) == 0) return 0; /* nothing it reports */
    sg = tplan_step_phase(tp, s);
    if (sg && sg->selftest) return 1;
    return tp->selftest[0] && strstr(s->stage, "test") != NULL;
}

/* Requirements that only a later iteration writes. */
static int st_later(const tplan_t *tp, const step_t *s, const req_t *q)
{
    int i, later = 0;
    for (i = 0; i < tp->n; i++) {
        const step_t *o = &tp->steps[i];
        if (o->iter <= 0 || !covers_has(o->covers, q->id)) continue;
        if (o->iter <= s->iter) return 0;
        later = 1;
    }
    return later;
}

/* A self-test cannot pass for what is not written: the requirements of later iterations
   that report PASS all the same. Their ids go to bad; returns their number. */
int tplan_selftest_early(const tplan_t *tp, const step_t *s, const char *output, buf_t *bad)
{
    int i, n = 0;
    for (i = 0; i < tp->nreq; i++) {
        const req_t *q = &tp->reqs[i];
        if (!st_reported(q) || !st_later(tp, s, q)) continue;
        if (tplan_selftest_req(output, q->id) <= 0) continue;
        if (bad) buf_printf(bad, "%s%s", n ? ", " : "", q->id);
        n++;
    }
    return n;
}

int tplan_selftest_eval(const tplan_t *tp, const char *output, const char *covers, buf_t *bad)
{
    int i, n = 0;
    for (i = 0; i < tp->nreq; i++) {
        const req_t *q = &tp->reqs[i];
        int r;
        if (!st_reported(q)) continue;
        if (covers && !covers_has(covers, q->id)) continue;
        r = tplan_selftest_req(output, q->id);
        if (r > 0) continue;
        if (bad) buf_printf(bad, "%s%s (%s)", n ? ", " : "", q->id, r < 0 ? "FAIL" : "no line");
        n++;
    }
    return n;
}

/* A browser that can load a page without a window, or NULL. */
static const char *headless_browser(void)
{
    static const char *const B[] = {
        "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
        "/Applications/Chromium.app/Contents/MacOS/Chromium",
        "/Applications/Microsoft Edge.app/Contents/MacOS/Microsoft Edge",
        "/usr/bin/google-chrome", "/usr/bin/chromium", "/usr/bin/chromium-browser",
        "/snap/bin/chromium", NULL};
    int i;
    for (i = 0; B[i]; i++)
        if (access(B[i], X_OK) == 0) return B[i];
    return NULL;
}

/* What the model has to do in the generated self-test step. */
static void selftest_examples(buf_t *out);

/* The self-test in a step of an iteration: written with the product, extended there. */
static void selftest_stage_brief(const tplan_t *tp, const step_t *cur, buf_t *out)
{
    buf_t later;
    int i;
    buf_init(&later);
    for (i = 0; i < tp->nreq; i++)
        if (st_reported(&tp->reqs[i]) && st_later(tp, cur, &tp->reqs[i]))
            buf_printf(&later, "%s%s", later.len ? ", " : "", tp->reqs[i].id);
    if (tp->selftest[0]) {
        buf_printf(out, "Self-test: the product checks itself with `%s`. In this step add its "
                        "checks for %s: each performs the user's action in the running "
                        "product, looks at the result and prints \"R1 PASS\" or \"R1 FAIL: what "
                        "was wrong\". When you report, tinycode runs the self-test: it must "
                        "print PASS for %s.", tp->selftest, cur->covers, cur->covers);
    } else {
        buf_printf(out,
            "Self-test: the product exists now, so make it check itself as a whole.\n"
            "1. Add a self-test mode to the product (design, section \"Self-test\"): started in "
            "that mode it performs the user's actions (input, key press, click, request, "
            "argument) for %s without a person, looks at the result and prints one line per "
            "requirement: \"R1 PASS\" or \"R1 FAIL: what was wrong\".\n"
            "2. Write the script selftest.sh that starts the product in that mode and prints "
            "the lines. When the product has something to look at (a page, a window), the "
            "script also saves a picture of the final screen as selftest.png - you will be "
            "asked to look at it.\n"
            "3. Run it yourself, then call step_done with check \"sh selftest.sh\". tinycode "
            "runs it: it must print PASS for %s. The exit code does not matter, only the "
            "lines. The command stays the plan's self-test; later iterations extend the "
            "script and the checks.", cur->covers, cur->covers);
    }
    if (later.len)
        buf_printf(out, " %s belong to later iterations: they must not print PASS yet (no "
                        "line, or \"FAIL: not written yet\") - a PASS for something that does "
                        "not exist is refused.", buf_str(&later));
    buf_puts(out, "\nNot a test: grep in the source, \"the file exists\", a command that cannot "
                  "fail (open, echo), a copy of the product's code in another language.\n");
    if (!tp->selftest[0]) selftest_examples(out);
    buf_free(&later);
}

static void selftest_brief(const tplan_t *tp, buf_t *out)
{
    int i, first = 1;
    buf_puts(out,
        "Self-test step. Do these three things:\n"
        "1. Write the self-test described in the design (section \"Self-test\"): code inside "
        "the product that, in self-test mode, performs the user's actions (input, key press, "
        "click, request, argument), looks at the result and reports one line per requirement: "
        "\"R1 PASS\" or \"R1 FAIL: what was wrong\".\n"
        "2. Write the script selftest.sh that starts the product in self-test mode and prints "
        "those lines. When the product has something to look at (a page, a window), the "
        "script also saves a picture of the final screen as selftest.png - you will be asked "
        "to look at it.\n"
        "3. Call step_done with check \"sh selftest.sh\". The command stays fixed for the "
        "whole plan; the script and the self-test code can still be corrected later.\n"
        "Lines expected:");
    for (i = 0; i < tp->nreq; i++)
        if (st_reported(&tp->reqs[i])) {
            buf_printf(out, "%s %s", first ? "" : ",", tp->reqs[i].id);
            first = 0;
        }
    buf_puts(out,
        ".\ntinycode runs the command now: it must NOT report PASS for everything yet, because "
        "the feature is not written. Write only the self-test in this step, not the feature. "
        "tinycode runs the command again after every iteration and at the end; then the "
        "requirements must report PASS.\n"
        "Not a test: grep in the source, \"the file exists\", a command that cannot fail (open, "
        "echo), a copy of the product's code in another language.\n");
    selftest_examples(out);
}

static void selftest_examples(buf_t *out)
{
    const char *br = headless_browser();
    buf_puts(out, "What selftest.sh can contain:\n");
    if (br)
        buf_printf(out, "- web page: \"%s\" --headless --disable-gpu "
                        "--virtual-time-budget=5000 --dump-dom \"file://$PWD/index.html?selftest\" "
                        "2>/dev/null | grep -oE 'R[0-9]+ (PASS|FAIL)[^<|]*'\n  (the page, opened "
                        "with ?selftest, plays the scenario and puts the lines into document.title, "
                        "joined with \" | \")\n  picture: \"%s\" --headless --disable-gpu "
                        "--virtual-time-budget=5000 --window-size=1000,800 "
                        "--screenshot=selftest.png \"file://$PWD/index.html?selftest\" "
                        "2>/dev/null\n", br, br);
    else
        buf_puts(out, "- web page: no headless browser was found on this machine - run the "
                      "page's script with a runner that is installed (see the environment "
                      "step)\n");
    buf_puts(out,
        "- program or desktop app: ./app --selftest   (it runs the scenario, prints the lines "
        "and exits; an app with a window also saves that window as selftest.png before it "
        "exits)\n"
        "- server: start it in the background, send the requests, print the lines, stop it\n");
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

static const char *req_mark(int st)
{
    return st == REQ_VERIFIED ? "[x]" : st == REQ_FAILED ? "[!]" : st == REQ_DEFERRED ? "[-]"
                                                                                      : "[ ]";
}

/* Is step i the first one of a new iteration (inside an iterative phase)? */
static int new_iter(const tplan_t *tp, int i)
{
    if (!tp->steps[i].iter) return 0;
    return i == 0 || tp->steps[i].iter != tp->steps[i - 1].iter ||
           strcmp(tp->steps[i].phase, tp->steps[i - 1].phase) != 0;
}

static const char *iter_title(const tplan_t *tp, int iter)
{
    return iter >= 1 && iter <= tp->niters ? tp->iter_titles[iter - 1] : "";
}

/* Short step title inside an iteration: the stage name. */
static const char *short_title(const tplan_t *tp, const step_t *s)
{
    int si = s->stage[0] ? stage_index(tp, s->stage) : -1;
    return si >= 0 ? tp->stages[si].title : s->title;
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
    if (tp->type[0]) buf_printf(out, "Type: %s\n\n", tp->type);
    if (tp->task && *tp->task) buf_printf(out, "Task: %s\n\n", tp->task);
    buf_printf(out, "Progress: %d/%d\n\n", tplan_done_count(tp), tp->n);
    for (i = 0; i < tp->nphases; i++) {
        char path[1100];
        const char *base;
        tplan_doc_path(tp, &tp->phases[i], path, sizeof path);
        if (!path[0]) continue;
        base = strrchr(path, '/');
        base = base ? base + 1 : path;
        buf_printf(out, "- %s: [%s](%s)%s\n", tp->phases[i].title, base, base,
                   tc_file_exists(path) ? "" : " (not written yet)");
    }
    if (tp->nphases) {
        int anydoc = 0;
        for (i = 0; i < tp->nphases; i++) if (tp->phases[i].doc[0]) anydoc = 1;
        if (anydoc && tp->path_json[0]) buf_puts(out, "\n");
    }
    if (tp->nreq) {
        buf_printf(out, "## Requirements (%d/%d verified)\n\n", tplan_reqs_verified(tp), tp->nreq);
        for (i = 0; i < tp->nreq; i++) {
            const req_t *q = &tp->reqs[i];
            buf_printf(out, "- %s **%s** %s\n  - Acceptance: %s%s\n", req_mark(q->status), q->id,
                       q->text, q->acceptance, q->manual ? " (checked by the user)" : "");
            if (*q->evidence) buf_printf(out, "  - Evidence: %s\n", q->evidence);
        }
        buf_puts(out, "\n");
    }
    if (tp->selftest[0]) buf_printf(out, "Self-test (run by tinycode): `%s`\n\n", tp->selftest);
    for (i = 0; i < tp->n; i++) {
        const step_t *s = &tp->steps[i];
        if (new_phase(tp, i)) buf_printf(out, "%s## %s\n\n", i ? "\n" : "", phase_title(tp, s->phase));
        if (new_iter(tp, i))
            buf_printf(out, "%s### Iteration %d: %s (%s)\n\n", new_phase(tp, i) ? "" : "\n",
                       s->iter, iter_title(tp, s->iter), s->covers);
        buf_printf(out, "- %s **%d. %s**\n", mark_md(s->status), s->id, s->title);
        if (*s->detail) buf_printf(out, "  - %s\n", s->detail);
        buf_printf(out, "  - Done when: %s\n", s->done_when);
        if (s->check && *s->check) buf_printf(out, "  - Check (run by tinycode): `%s`\n", s->check);
        if (s->ask && *s->ask) buf_printf(out, "  - User check: %s\n", s->ask);
        if (*s->note) buf_printf(out, "  - Note: %s\n", s->note);
        if (s->log && *s->log) {
            const char *l = s->log;
            buf_puts(out, "  - Log:\n");
            while (*l) {
                const char *nl = strchr(l, '\n');
                size_t n = nl ? (size_t)(nl - l) : strlen(l);
                buf_printf(out, "    - %.*s\n", (int)n, l);
                if (!nl) break;
                l = nl + 1;
            }
        }
    }
    if (tp->notes && *tp->notes) {
        const char *l = tp->notes;
        buf_puts(out, "\n## Notes\n\n");
        while (*l) {
            const char *nl = strchr(l, '\n');
            size_t n = nl ? (size_t)(nl - l) : strlen(l);
            buf_printf(out, "- %.*s\n", (int)n, l);
            if (!nl) break;
            l = nl + 1;
        }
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
    buf_printf(out, "%s%s%s  [%d/%d]", c_bold(), tp->title ? tp->title : "Plan", c_reset(),
               tplan_done_count(tp), tp->n);
    if (tp->type[0]) buf_printf(out, "%s  %s%s", c_dim(), tp->type, c_reset());
    if (tp->nreq)
        buf_printf(out, "%s  requirements %d/%d verified%s", c_dim(), tplan_reqs_verified(tp),
                   tp->nreq, c_reset());
    buf_puts(out, "\n");
    if (detailed) {
        for (i = 0; i < tp->nreq; i++) {
            const req_t *q = &tp->reqs[i];
            buf_printf(out, "  %s%s %s%s %s %s(%s)%s\n", q->status == REQ_VERIFIED ? c_green()
                       : q->status == REQ_FAILED ? c_red() : c_dim(), req_mark(q->status), q->id,
                       c_reset(), q->text, c_dim(), q->acceptance, c_reset());
            if (*q->evidence) buf_printf(out, "        %sevidence: %s%s\n", c_dim(), q->evidence,
                                         c_reset());
        }
    }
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
        if (new_iter(tp, i))
            buf_printf(out, "    %sIteration %d: %s%s %s(%s)%s\n", c_bold(), s->iter,
                       iter_title(tp, s->iter), c_reset(), c_dim(), s->covers, c_reset());
        buf_printf(out, "  %s%s%s%s %2d %s%s\n", s->phase[0] ? "  " : "", s->iter ? "  " : "", col,
                   m, s->id, s->iter ? short_title(tp, s) : s->title, c_reset());
        if (detailed) {
            const char *ind = s->phase[0] ? "          " : "        ";
            if (*s->detail) buf_printf(out, "%s%s%s%s\n", ind, c_dim(), s->detail, c_reset());
            buf_printf(out, "%s%sdone when: %s%s\n", ind, c_dim(), s->done_when, c_reset());
            if (s->check && *s->check)
                buf_printf(out, "%s%scheck (run by tinycode): %s%s\n", ind, c_dim(), s->check,
                           c_reset());
            if (s->ask && *s->ask)
                buf_printf(out, "%s%suser check: %s%s\n", ind, c_dim(), s->ask, c_reset());
            if (*s->note) buf_printf(out, "%s%snote: %s%s\n", ind, c_dim(), s->note, c_reset());
            if (s->log && *s->log) {
                const char *l = s->log;
                while (*l) {
                    const char *nl = strchr(l, '\n');
                    size_t n = nl ? (size_t)(nl - l) : strlen(l);
                    buf_printf(out, "%s%s| %.*s%s\n", ind, c_dim(), (int)n, l, c_reset());
                    if (!nl) break;
                    l = nl + 1;
                }
            }
        }
    }
}

void tplan_render_prompt(tplan_t *tp, buf_t *out)
{
    tplan_render_status(tp, out);
    tplan_render_rules(out);
}

/* set while the status is rendered only to see whether it changed: the log of the active
   step grows with every call of the model and is left out */
static int g_status_stable;

void tplan_render_status_stable(tplan_t *tp, buf_t *out)
{
    g_status_stable = 1;
    tplan_render_status(tp, out);
    g_status_stable = 0;
}

void tplan_render_status(tplan_t *tp, buf_t *out)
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
    if (tp->nreq) {
        buf_puts(out, "\nRequirements:\n");
        for (i = 0; i < tp->nreq; i++)
            buf_printf(out, "%s %s: %s | acceptance: %s\n", req_mark(tp->reqs[i].status),
                       tp->reqs[i].id, tp->reqs[i].text, tp->reqs[i].acceptance);
    }
    if (tp->ncmds) {
        buf_puts(out, "\nCommands of the project, fixed in the environment check - start them "
                      "with the tool run (name), do not type them yourself:\n");
        for (i = 0; i < tp->ncmds; i++)
            buf_printf(out, "- %s: `%s`\n", tp->cmds[i].name, tp->cmds[i].cmd);
    }
    if (tp->selftest[0])
        buf_printf(out, "\nSelf-test of the product: `%s` - it prints \"R1 PASS\" or \"R1 FAIL: "
                        "why\" per requirement; tinycode runs it after every iteration and at the "
                        "end. Run it yourself to see what still fails.\n", tp->selftest);
    /* journal: what was done so far (survives compaction) */
    {
        int any = 0;
        for (i = 0; i < tp->n; i++) {
            const step_t *s = &tp->steps[i];
            const char *l;
            int own = g_status_stable && (s == cur || s->status == STEP_ACTIVE);
            if (s->status == STEP_PENDING && !(s->log && *s->log)) continue;
            if (!*s->note && (own || !(s->log && *s->log))) continue;
            if (!any) buf_puts(out, "\n<journal>\n");
            any = 1;
            buf_printf(out, "%d. %s", s->id, s->title);
            if (*s->note) {
                /* the reports of the last steps in full, older ones shortened */
                int later = 0, k;
                for (k = i + 1; k < tp->n; k++)
                    if (tp->steps[k].status == STEP_DONE || tp->steps[k].status == STEP_SKIPPED)
                        later++;
                if (later >= 4 && strlen(s->note) > 300)
                    buf_printf(out, " - %.300s...", s->note);
                else
                    buf_printf(out, " - %s", s->note);
            }
            if (s->log && *s->log && !own) {
                /* done steps: last 6 entries; the active step: everything */
                const char *start = s->log;
                if (s != cur && s->status != STEP_ACTIVE) {
                    int lines = 1;
                    for (l = s->log; *l; l++)
                        if (*l == '\n') lines++;
                    for (l = s->log; lines > 6 && *l; l++)
                        if (*l == '\n') { lines--; start = l + 1; }
                }
                buf_puts(out, "\n   did: ");
                for (l = start; *l; l++) {
                    if (*l == '\n') buf_puts(out, "; ");
                    else buf_putc(out, *l);
                }
            }
            buf_putc(out, '\n');
        }
        if (tp->notes && *tp->notes) {
            if (!any) buf_puts(out, "\n<journal>\n");
            any = 1;
            buf_printf(out, "Notes:\n%s\n", tp->notes);
        }
        for (i = 0; i < tp->nphases; i++) { /* documents written so far */
            char path[1100];
            tplan_doc_path(tp, &tp->phases[i], path, sizeof path);
            if (path[0] && tc_file_exists(path)) {
                if (!any) buf_puts(out, "\n<journal>\n");
                any = 1;
                buf_printf(out, "Document (%s): %s - read it when you need the details.\n",
                           tp->phases[i].title, path);
            }
        }
        if (any) buf_puts(out, "</journal>\n");
    }
    if (cur) {
        buf_printf(out, "\nCURRENT STEP %d: %s\n", cur->id, cur->title);
        if (cur->phase[0]) {
            int pi = phase_index(tp, cur->phase);
            buf_printf(out, "Phase: %s", phase_title(tp, cur->phase));
            if (pi >= 0 && tp->phases[pi].desc[0]) buf_printf(out, " - %s", tp->phases[pi].desc);
            buf_puts(out, "\n");
        }
        if (cur->stage[0]) {
            int si = stage_index(tp, cur->stage);
            if (si >= 0)
                buf_printf(out, "Stage: %s - %s\n", tp->stages[si].title, tp->stages[si].desc);
            if (si >= 0 && tp->stages[si].run && !(cur->check && *cur->check))
                buf_puts(out, "This step needs a successful command run in this step (bash, "
                              "exit 0); tinycode checks that before it closes the step.\n");
            if (si >= 0 && tp->stages[si].readcode) {
                char files[32][256];
                int nf, k;
                iteration_files(tp, cur->iter, files, &nf, 32);
                if (nf && tplan_review_has_diff(tp, cur)) {
                    buf_puts(out, "What this iteration changed (git diff since it started) - "
                                  "this is what you review. Do not read the files whole: where "
                                  "the diff does not show enough, read that definition by name "
                                  "(read_file with symbol).\n```diff\n");
                    review_diff(tp, cur, out, REVIEW_DIFF_MAX);
                    buf_puts(out, "```\n");
                } else if (nf) {
                    buf_puts(out, "Files changed in this iteration (read every one of them):");
                    for (k = 0; k < nf; k++) buf_printf(out, " %s", files[k]);
                    buf_puts(out, "\n");
                }
            }
        }
        if (cur->covers[0]) {
            buf_printf(out, "Requirements of this iteration (%s):\n", cur->covers);
            for (i = 0; i < tp->nreq; i++)
                if (covers_has(cur->covers, tp->reqs[i].id))
                    buf_printf(out, "  %s: %s (acceptance: %s)\n", tp->reqs[i].id,
                               tp->reqs[i].text, tp->reqs[i].acceptance);
        }
        {
            int pi2 = phase_index(tp, cur->phase);
            char path[1100];
            tplan_doc_path(tp, pi2 >= 0 ? &tp->phases[pi2] : NULL, path, sizeof path);
            if (path[0])
                buf_printf(out, "This phase produces the document %s (write_file) with the "
                                "sections: %s. The phase cannot finish without it.\n", path,
                           tp->phases[pi2].sections);
            if (pi2 >= 0 && !cur->stage[0]) {
                const phase_t *ph = &tp->phases[pi2];
                if (ph->runfail)
                    buf_puts(out, "This phase needs a reproduction that FAILS (bash, non-zero "
                                  "exit). That command becomes the reproduction.\n");
                if (ph->repro && tp->repro[0])
                    buf_printf(out, "Run the reproduction `%s` again - it must now pass "
                                    "(exit 0).\n", tp->repro);
                if (ph->run)
                    buf_puts(out, "This phase needs a successful command (bash, exit 0).\n");
                if (ph->readcode) {
                    char files[32][256];
                    int nf, k;
                    iteration_files(tp, -1, files, &nf, 32);
                    if (nf && tplan_review_has_diff(tp, cur)) {
                        buf_puts(out, "What this plan changed (git diff since it started) - this "
                                      "is what you review. Do not read the files whole: where "
                                      "the diff does not show enough, read that definition by "
                                      "name (read_file with symbol).\n```diff\n");
                        review_diff(tp, cur, out, REVIEW_DIFF_MAX);
                        buf_puts(out, "```\n");
                    } else if (nf) {
                        buf_puts(out, "Files changed in this plan (read every one of them):");
                        for (k = 0; k < nf; k++) buf_printf(out, " %s", files[k]);
                        buf_puts(out, "\n");
                    }
                }
            }
        }
        if (cur->stage[0]) {
            int si = stage_index(tp, cur->stage), k;
            if (si >= 0 && tp->stages[si].readcode)
                for (k = 0; k < tp->nphases; k++) {
                    char path[1100];
                    tplan_doc_path(tp, &tp->phases[k], path, sizeof path);
                    if (path[0] && tc_file_exists(path) && strstr(tp->phases[k].doc, "design"))
                        buf_printf(out, "Check the code against the design in %s.\n", path);
                }
        }
        if (tplan_is_selftest_step(tp, cur)) selftest_brief(tp, out);
        if (tplan_selftest_stage(tp, cur)) selftest_stage_brief(tp, cur, out);
        if (*cur->detail) buf_printf(out, "Details: %s\n", cur->detail);
        buf_printf(out, "Done when: %s\n", cur->done_when);
        if (cur->check && *cur->check && tplan_selftest_stage(tp, cur))
            buf_printf(out, "Check: when you finish, tinycode runs `%s` as well - it must exit "
                            "0. That is on top of the self-test above, not instead of it.\n",
                       cur->check);
        else if (cur->check && *cur->check)
            buf_printf(out, "Check: when you finish, tinycode itself runs `%s` - it must exit 0. "
                            "You do not have to prove it again.\n", cur->check);
        if (cur->ask && *cur->ask)
            buf_printf(out, "After the step tinycode asks the user: %s\n", cur->ask);
    }
    buf_puts(out, "</plan>\n");
}

int tplan_is_verify_step(const tplan_t *tp, const step_t *s)
{
    int pi = phase_index(tp, s->phase);
    return pi >= 0 && tp->phases[pi].verify && !s->stage[0] && tp->nreq > 0;
}

void tplan_render_rules(buf_t *out)
{
    buf_puts(out,
        "The user approved this plan. tinycode runs it one step at a time and keeps track of "
        "it; you do the work of the CURRENT STEP only.\n"
        "- As soon as the step's work is done, call step_done with your report: what you did, "
        "what you found, the evidence (commands and their results). Do not run a command "
        "again just to confirm it. When one shell command can prove the step (the build, the "
        "tests, `test -f file`), give it as 'check': tinycode runs it itself and it must exit "
        "0. tinycode then checks what it can (commands, files, documents), closes the step "
        "and gives you the next one. (Stopping with the report as plain text works too.)\n"
        "- Later steps see only your report and the journal, not this conversation: put the "
        "facts they will need into the report.\n"
        "- Every step starts with a clean conversation: read again the files you need.\n"
        "- Do not start other steps and do not redesign the plan.\n"
        "- When tinycode says a check failed, fix the cause and report again. If the check "
        "command itself was wrong, report again with the right one.\n"
        "- A step has a limited number of tool calls. Do not repeat a command whose result "
        "you already have.\n"
        "- When tinycode says you repeat yourself or stops an attempt, take a different "
        "approach - do not try the same thing again.\n");
}
