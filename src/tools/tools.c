/* tools.c - tool registry and helpers */
#include "tools.h"
#include "../compat.h"
#include "../skills.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const tool_def TOOLS[] = {
    {"bash",
     "Run a shell command with /bin/sh in the current working directory. "
     "Returns combined stdout and stderr plus the exit code. Use for building, "
     "testing, git and other CLI tasks. Do not use it for interactive programs. A program "
     "that keeps running (server, GUI app, watcher) would block until the timeout: start it "
     "with background = true instead. "
     "Prefer read_file/grep/glob/list_dir for reading and searching files.",
     "{\"type\":\"object\",\"properties\":{"
     "\"command\":{\"type\":\"string\",\"description\":\"Shell command to run\"},"
     "\"timeout\":{\"type\":\"integer\",\"description\":\"Timeout in seconds (default 120, max 600)\"},"
     "\"background\":{\"type\":\"boolean\",\"description\":\"true for a program that keeps "
     "running: it is started and the call returns at once with its pid and a log file with "
     "its output. Check it with a second command; stop it with kill <pid>.\"}"
     "},\"required\":[\"command\"]}",
     0, tool_bash, 0},
    {"read_file",
     "Read a file. Text output lines are prefixed with line numbers (cat -n style). A long "
     "source file comes back as an outline: its first lines and its definitions with line "
     "numbers - then read the part you need with symbol (one function, class or type by "
     "name) or with offset/limit. Images (PNG, JPEG, GIF, WebP) are returned as "
     "images you can see, e.g. screenshots or diagrams. PDFs are returned as extracted "
     "text (no OCR, so scanned pages have none), one '--- page N ---' header per page; "
     "use pages to pick pages.",
     "{\"type\":\"object\",\"properties\":{"
     "\"path\":{\"type\":\"string\",\"description\":\"File path\"},"
     "\"symbol\":{\"type\":\"string\",\"description\":\"Names of functions, classes or types to read, comma-separated (e.g. load,play): only their lines are returned. The way to read a long source file\"},"
     "\"offset\":{\"type\":\"integer\",\"description\":\"1-based line to start at\"},"
     "\"limit\":{\"type\":\"integer\",\"description\":\"Max lines to return (default: what fits the context, at most 2000)\"},"
     "\"pages\":{\"type\":\"string\",\"description\":\"PDF only: page or range, e.g. \\\"3\\\" or \\\"2-5\\\" (default all)\"}"
     "},\"required\":[\"path\"]}",
     1, tool_read_file, 0},
    {"write_file",
     "Create or overwrite a file with the given content (append=true adds to the end). "
     "Parent directories are created. Prefer edit_file for changing existing files.",
     "{\"type\":\"object\",\"properties\":{"
     "\"path\":{\"type\":\"string\"},"
     "\"content\":{\"type\":\"string\",\"description\":\"File content (or the part to append)\"},"
     "\"append\":{\"type\":\"boolean\",\"description\":\"Append to the end of the file instead "
     "of overwriting (write big files in parts)\"}"
     "},\"required\":[\"path\",\"content\"]}",
     0, tool_write_file, 0},
    {"edit_file",
     "Replace exact text in a file. old_string must match the file exactly "
     "(including whitespace) and must be unique unless replace_all is true. "
     "Read the file first.",
     "{\"type\":\"object\",\"properties\":{"
     "\"path\":{\"type\":\"string\"},"
     "\"old_string\":{\"type\":\"string\",\"description\":\"Exact text to replace\"},"
     "\"new_string\":{\"type\":\"string\",\"description\":\"Replacement text\"},"
     "\"replace_all\":{\"type\":\"boolean\",\"description\":\"Replace every occurrence\"}"
     "},\"required\":[\"path\",\"old_string\",\"new_string\"]}",
     0, tool_edit_file, 0},
    {"remember",
     "Save a note to the project memory: the '## Notes' section of TINYCODE.md in the "
     "working directory. You get that file at the start of every session, so use it for "
     "what must not be forgotten: how a function or module is used, a convention, a build "
     "or test command, a decision of the user. Call it when the user asks you to remember "
     "something. One self-contained fact per call, written so it makes sense without this "
     "conversation. To change or remove a note, edit TINYCODE.md with edit_file.",
     "{\"type\":\"object\",\"properties\":{"
     "\"note\":{\"type\":\"string\",\"description\":\"The fact to remember, e.g. 'parse_cfg(path, "
     "&cfg) returns 0 on success; call cfg_free afterwards'\"}"
     "},\"required\":[\"note\"]}",
     0, tool_remember, 0},
    {"list_dir",
     "List a directory. Directories are shown with a trailing '/'.",
     "{\"type\":\"object\",\"properties\":{"
     "\"path\":{\"type\":\"string\",\"description\":\"Directory (default .)\"}"
     "}}",
     1, tool_list_dir, 0},
    {"grep",
     "Search file contents with a POSIX extended regular expression, recursively. "
     "Returns path:line:text matches.",
     "{\"type\":\"object\",\"properties\":{"
     "\"pattern\":{\"type\":\"string\",\"description\":\"Extended regex\"},"
     "\"path\":{\"type\":\"string\",\"description\":\"File or directory (default .)\"},"
     "\"include\":{\"type\":\"string\",\"description\":\"Only files whose name matches this glob, e.g. *.c\"},"
     "\"ignore_case\":{\"type\":\"boolean\"}"
     "},\"required\":[\"pattern\"]}",
     1, tool_grep, 0},
    {"glob",
     "Find files by glob pattern relative to path, e.g. **/*.c or src/*.h. "
     "'**' matches any number of directories.",
     "{\"type\":\"object\",\"properties\":{"
     "\"pattern\":{\"type\":\"string\"},"
     "\"path\":{\"type\":\"string\",\"description\":\"Base directory (default .)\"}"
     "},\"required\":[\"pattern\"]}",
     1, tool_glob, 0},
    {"repo_map",
     "Map of the project's source files with their top-level definitions and line "
     "numbers (functions, classes, types). Use it to find where something lives before "
     "grepping or reading files. Optional path limits it to a subdirectory.",
     "{\"type\":\"object\",\"properties\":{"
     "\"path\":{\"type\":\"string\",\"description\":\"Subdirectory (default: whole project)\"}"
     "}}",
     1, tool_repo_map, 0},
    {"web_search",
     "Search the web (DuckDuckGo). Returns numbered results with title, URL and snippet; "
     "read the pages you need with web_fetch. Use it for documentation, error messages, "
     "library versions and general information. Keep queries short and specific.",
     "{\"type\":\"object\",\"properties\":{"
     "\"query\":{\"type\":\"string\",\"description\":\"Search query\"},"
     "\"count\":{\"type\":\"integer\",\"description\":\"Number of results (default 8, max 20)\"}"
     "},\"required\":[\"query\"]}",
     1, tool_web_search, 1},
    {"github_search_code",
     "Search code in public GitHub repositories (GitHub code search). Use it to find how "
     "others use an API or implement something. Returns repo, path and matching fragments; "
     "read whole files with github_read.",
     "{\"type\":\"object\",\"properties\":{"
     "\"query\":{\"type\":\"string\",\"description\":\"Search terms, e.g. br_sslio_init or \\\"exact phrase\\\"\"},"
     "\"language\":{\"type\":\"string\",\"description\":\"Optional language filter, e.g. c\"},"
     "\"repo\":{\"type\":\"string\",\"description\":\"Optional: only this repository (owner/name)\"},"
     "\"limit\":{\"type\":\"integer\",\"description\":\"Max results (default 10, max 30)\"}"
     "},\"required\":[\"query\"]}",
     1, tool_github_search_code, 1},
    {"github_search_repos",
     "Search public GitHub repositories by topic or name, sorted by stars (or updated).",
     "{\"type\":\"object\",\"properties\":{"
     "\"query\":{\"type\":\"string\"},"
     "\"language\":{\"type\":\"string\"},"
     "\"sort\":{\"type\":\"string\",\"enum\":[\"stars\",\"updated\"]},"
     "\"limit\":{\"type\":\"integer\"}"
     "},\"required\":[\"query\"]}",
     1, tool_github_search_repos, 1},
    {"github_read",
     "Read a file or list a directory of a public GitHub repository. path '' lists the root.",
     "{\"type\":\"object\",\"properties\":{"
     "\"repo\":{\"type\":\"string\",\"description\":\"owner/name or a github.com URL\"},"
     "\"path\":{\"type\":\"string\",\"description\":\"File or directory path ('' = root)\"},"
     "\"ref\":{\"type\":\"string\",\"description\":\"Branch, tag or commit (default: default branch)\"},"
     "\"offset\":{\"type\":\"integer\"},\"limit\":{\"type\":\"integer\"}"
     "},\"required\":[\"repo\"]}",
     1, tool_github_read, 1},
    {"web_fetch",
     "Fetch a web page or file by URL (documentation, README, issue, API reference) and "
     "return it as plain text. PDFs are converted to text (pages selects a range). Long "
     "pages are paged: use start for the next part.",
     "{\"type\":\"object\",\"properties\":{"
     "\"url\":{\"type\":\"string\"},"
     "\"pages\":{\"type\":\"string\",\"description\":\"PDF only: page range, e.g. 3 or 2-5\"},"
     "\"start\":{\"type\":\"integer\",\"description\":\"Character offset (default 0)\"},"
     "\"max_chars\":{\"type\":\"integer\",\"description\":\"Default 20000\"}"
     "},\"required\":[\"url\"]}",
     1, tool_web_fetch, 1},
    {"download",
     "Download a file from a URL and save it unchanged to a local path (e.g. research sources "
     "into research/<plan>/sources/). Follows redirects; max 20 MB.",
     "{\"type\":\"object\",\"properties\":{"
     "\"url\":{\"type\":\"string\"},"
     "\"path\":{\"type\":\"string\",\"description\":\"Where to save it\"}"
     "},\"required\":[\"url\",\"path\"]}",
     0, tool_download, 1},
};

#define NTOOLS ((int)(sizeof TOOLS / sizeof TOOLS[0]))

static const char *GOAL_DESC =
    "Report progress on the active goal. Call with status 'done' only when the goal "
    "is fully achieved and verified (e.g. tests pass), or 'blocked' when you cannot "
    "continue without the user's help.";
static const char *GOAL_SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
    "\"status\":{\"type\":\"string\",\"enum\":[\"done\",\"blocked\"]},"
    "\"summary\":{\"type\":\"string\",\"description\":\"What was achieved or what blocks you\"}"
    "},\"required\":[\"status\",\"summary\"]}";

static const char *PLAN_DESC =
    "Create the structured plan (plan mode only). Write the requirements (with testable "
    "acceptance criteria), the steps of the non-iterative phases and - if the template has an "
    "iterative phase - the iterations. tinycode expands iterations into their stages, saves "
    "the plan, asks the user and then runs it step by step: it gives you one step at a time, "
    "runs the check commands itself and asks the user what only a person can judge.";
static const char *PLAN_SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
    "\"title\":{\"type\":\"string\",\"description\":\"Short plan title\"},"
    "\"filename\":{\"type\":\"string\",\"description\":\"Short file name derived from the task, "
    "lowercase with dashes, e.g. tetris-in-c\"},"
    "\"questions\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":"
    "\"Open questions for the user about unclear requirements (leave out if none). The user "
    "answers them, then you call create_plan again without questions.\"},"
    "\"requirements\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"properties\":{"
    "\"id\":{\"type\":\"string\",\"description\":\"R1, R2, ...\"},"
    "\"text\":{\"type\":\"string\",\"description\":\"What the result must do\"},"
    "\"acceptance\":{\"type\":\"string\",\"description\":\"Concrete check, e.g. './calc 2 + 3' prints 5\"}"
    "},\"required\":[\"id\",\"text\",\"acceptance\"]}},"
    "\"commands\":{\"type\":\"object\",\"description\":\"Shell commands tinycode runs itself to "
    "check steps (exit 0 = pass), by iteration stage or phase key, e.g. {\\\"build\\\":\\\"make\\\","
    "\\\"test\\\":\\\"make test\\\"}. Must finish on their own - never a program that keeps "
    "running.\",\"additionalProperties\":{\"type\":\"string\"}},"
    "\"steps\":{\"type\":\"array\",\"description\":\"Steps of the non-iterative phases "
    "(environment, analysis, design, deployment, docs ...)\",\"items\":{\"type\":\"object\","
    "\"properties\":{"
    "\"phase\":{\"type\":\"string\",\"description\":\"Phase key from the plan template\"},"
    "\"title\":{\"type\":\"string\",\"description\":\"What to do, short\"},"
    "\"detail\":{\"type\":\"string\",\"description\":\"How: files, commands, specifics\"},"
    "\"done_when\":{\"type\":\"string\",\"description\":\"Concrete check that proves the step is done\"},"
    "\"user_check\":{\"type\":\"string\",\"description\":\"Optional yes/no question tinycode asks "
    "the user after the step, when only a person can judge the result (e.g. 'Did the app "
    "window open?')\"}"
    "},\"required\":[\"title\",\"done_when\"]}},"
    "\"iterations\":{\"type\":\"array\",\"description\":\"Increments of the iterative phase, in "
    "order; every requirement must be covered\",\"items\":{\"type\":\"object\",\"properties\":{"
    "\"title\":{\"type\":\"string\"},"
    "\"covers\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"Requirement ids\"},"
    "\"detail\":{\"type\":\"string\",\"description\":\"What to implement: files, functions\"},"
    "\"test\":{\"type\":\"string\",\"description\":\"How to test it, e.g. 'make test'\"}"
    "},\"required\":[\"title\",\"covers\"]}}"
    "},\"required\":[\"title\"]}";

static const char *TYPE_DESC =
    "Choose the plan type that fits the request (plan mode). Its template then appears in "
    "your instructions; follow it in create_plan.";
static const char *TYPE_SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
    "\"type\":{\"type\":\"string\",\"description\":\"One of the plan types listed in the "
    "instructions, e.g. feature, bugfix, research, refactor, task\"},"
    "\"reason\":{\"type\":\"string\",\"description\":\"Why this type fits\"}"
    "},\"required\":[\"type\"]}";
static const char *DONE_DESC =
    "Finish the current plan step: call it as soon as the step's work is done, instead of "
    "running anything again. Give a 'check' command when one can prove the step; tinycode "
    "runs it, checks the step and gives you the next one.";
static const char *DONE_SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
    "\"report\":{\"type\":\"string\",\"description\":\"What you did, what you found, the "
    "evidence (commands and their results). Later steps see only this.\"},"
    "\"check\":{\"type\":\"string\",\"description\":\"One shell command that proves the step "
    "is done right now, e.g. 'make', 'swift build', 'sh run_tests.sh', 'test -f out.txt'. "
    "tinycode runs it itself and closes the step only when it exits 0. Only the command - no "
    "description. Must finish on its own. Leave it out when no command can prove the step "
    "(reading, analysis). In the self-test step: the command that starts the product's "
    "self-test, e.g. 'sh selftest.sh'.\"}"
    "},\"required\":[\"report\"]}";
static const char *ASK_DESC =
    "Ask the user one question and wait for the answer. Only for what you cannot find out "
    "or decide yourself while carrying out the plan: a decision between real alternatives, "
    "missing information, a password or access. Not for permission to continue.";
static const char *ASK_SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
    "\"question\":{\"type\":\"string\",\"description\":\"The question, with what you already "
    "tried or the options you see\"}"
    "},\"required\":[\"question\"]}";

static const tool_def SKILL_TOOL = {
    SKILL_TOOL_NAME,
    "Load the full instructions of a skill listed in the system prompt. Use it when the "
    "user's request matches a skill's description, then follow the instructions.",
    "{\"type\":\"object\",\"properties\":{"
    "\"name\":{\"type\":\"string\",\"description\":\"Skill name\"}"
    "},\"required\":[\"name\"]}",
    1, tool_skill, 0};

const tool_def *tools_list(int *count)
{
    *count = NTOOLS;
    return TOOLS;
}

const tool_def *tool_find(const char *name)
{
    int i;
    for (i = 0; i < NTOOLS; i++)
        if (strcmp(TOOLS[i].name, name) == 0) return &TOOLS[i];
    if (strcmp(name, SKILL_TOOL.name) == 0) return &SKILL_TOOL;
    return NULL;
}

static json_value *mk_tool(const char *name, const char *desc, const char *schema)
{
    json_value *t = json_object(), *s;
    char err[128];
    json_set(t, "name", json_string(name));
    json_set(t, "description", json_string(desc));
    s = json_parse(schema, strlen(schema), err, sizeof err);
    if (!s) {
        fprintf(stderr, "internal error: bad schema for %s: %s\n", name, err);
        abort();
    }
    json_set(t, "input_schema", s);
    return t;
}

static const char *tool_group(const tool_def *t)
{
    if (t->network) return "web";
    if (!strcmp(t->name, "bash")) return "bash";
    if (!strcmp(t->name, "write_file") || !strcmp(t->name, "edit_file") ||
        !strcmp(t->name, "remember"))
        return "write";
    return "read";
}

int tool_in_groups(const char *name, const char *groups)
{
    const tool_def *t;
    const char *g, *grp;
    size_t nl;
    if (!groups || !*groups) return 1;
    t = tool_find(name);
    if (!t) return 1;
    grp = tool_group(t);
    nl = strlen(name);
    for (g = groups; *g;) {
        const char *e = strchr(g, ',');
        size_t n = e ? (size_t)(e - g) : strlen(g);
        if ((n == strlen(grp) && !strncmp(g, grp, n)) || (n == nl && !strncmp(g, name, n)) ||
            (n == 3 && !strncmp(g, "all", 3)))
            return 1;
        if (!e) break;
        g = e + 1;
    }
    return 0;
}

static char srv_search_type[48] = "web_search_20260209";

void tools_set_server_search(const char *type)
{
    if (type && *type) tc_strlcpy(srv_search_type, type, sizeof srv_search_type);
}

json_value *tools_json(int flags)
{
    return tools_json_for(flags, NULL);
}

json_value *tools_json_for(int flags, const char *groups)
{
    json_value *arr = json_array();
    int i;
    for (i = 0; i < NTOOLS; i++) {
        if ((flags & TOOLS_READONLY) && !TOOLS[i].readonly) continue;
        if ((flags & TOOLS_NOWEB) && TOOLS[i].network) continue;
        if (!tool_in_groups(TOOLS[i].name, groups)) continue;
        if ((flags & TOOLS_SRVSEARCH) && !strcmp(TOOLS[i].name, "web_search")) {
            /* the API runs the search itself; results come back inside the response */
            json_value *t = json_object();
            json_set(t, "type", json_string(srv_search_type));
            json_set(t, "name", json_string("web_search"));
            json_set(t, "max_uses", json_number(5));
            json_push(arr, t);
            continue;
        }
        json_push(arr, mk_tool(TOOLS[i].name, TOOLS[i].description, TOOLS[i].schema));
    }
    if (flags & TOOLS_SKILL)
        json_push(arr, mk_tool(SKILL_TOOL.name, SKILL_TOOL.description, SKILL_TOOL.schema));
    if (flags & TOOLS_PLAN) {
        json_push(arr, mk_tool("choose_plan_type", TYPE_DESC, TYPE_SCHEMA));
        json_push(arr, mk_tool(PLAN_TOOL_NAME, PLAN_DESC, PLAN_SCHEMA));
    }
    if (flags & TOOLS_TASKS) {
        json_push(arr, mk_tool("step_done", DONE_DESC, DONE_SCHEMA));
        if (flags & TOOLS_ASK) json_push(arr, mk_tool("ask_user", ASK_DESC, ASK_SCHEMA));
    }
    if (flags & TOOLS_GOAL) json_push(arr, mk_tool(GOAL_TOOL_NAME, GOAL_DESC, GOAL_SCHEMA));
    return arr;
}

void tool_summary(const char *name, const json_value *input, buf_t *out)
{
    const char *arg = NULL;
    static const char *const keys[] = {"command", "query", "url", "path", "pattern", "status", "title", "filename", "name", "text", "note", NULL};
    int i;
    for (i = 0; keys[i] && !arg; i++) arg = json_get_str(input, keys[i], NULL);
    buf_puts(out, name);
    buf_putc(out, '(');
    if (arg) {
        size_t n = strlen(arg);
        const char *nl = strchr(arg, '\n');
        if (nl && (size_t)(nl - arg) < n) n = (size_t)(nl - arg);
        if (n > 100) n = 100;
        buf_append(out, arg, n);
        if (n < strlen(arg)) buf_puts(out, "...");
    }
    if (strcmp(name, "github_read") == 0 && json_get_str(input, "repo", NULL)) {
        buf_reset(out);
        buf_printf(out, "github_read(%s/%s)", json_get_str(input, "repo", ""),
                   json_get_str(input, "path", ""));
        return;
    }
    if (strcmp(name, "grep") == 0 && json_get_str(input, "path", NULL)) {
        buf_puts(out, ", ");
        buf_puts(out, json_get_str(input, "path", ""));
    }
    buf_putc(out, ')');
}

void tool_truncate(buf_t *b, size_t max)
{
    size_t head, tail, cut;
    buf_t nb;
    if (b->len <= max) return;
    head = max * 2 / 3;
    tail = max - head;
    cut = b->len - head - tail;
    buf_init(&nb);
    buf_append(&nb, b->p, head);
    buf_printf(&nb, "\n\n... [%lu bytes truncated] ...\n\n", (unsigned long)cut);
    buf_append(&nb, b->p + b->len - tail, tail);
    buf_free(b);
    *b = nb;
}

/* ---- condensing long command output (head + error lines + tail, full log on disk) ---- */
static size_t g_out_limit = 30000;
static char g_out_dir[512] = ".tinycode/out";
static unsigned g_out_seq;

void tool_set_output_limit(size_t bytes) { if (bytes >= 2000) g_out_limit = bytes; }
size_t tool_output_limit(void) { return g_out_limit; }
const char *tool_output_dir(void) { return g_out_dir; }

static long g_read_lines = 2000;
static int g_grep_matches = 200, g_glob_results = 500;
static size_t g_result_limit = 100000;

static long g_outline_lines = 600;
static int g_outline_on = 1;
static long clampl(long v, long lo, long hi) { return v < lo ? lo : v > hi ? hi : v; }

void tool_set_context(long tokens)
{
    if (tokens <= 0) tokens = 1000000;
    g_read_lines = clampl(tokens / 128, 150, 2000);        /* 32k: 256 lines */
    g_grep_matches = (int)clampl(tokens / 650, 40, 200);   /* 32k: 50 */
    g_glob_results = (int)clampl(tokens / 330, 80, 500);   /* 32k: 99 */
    g_result_limit = (size_t)clampl(tokens * 4 / 10, 8000, 100000); /* 10%; 32k: 13 kB */
    g_outline_lines = clampl(tokens / 384, 120, 600);      /* 32k: 120, 64k: 170 */
}
long tool_read_lines(void) { return g_read_lines; }
int tool_grep_matches(void) { return g_grep_matches; }
int tool_glob_results(void) { return g_glob_results; }
size_t tool_result_limit(void) { return g_result_limit; }

long tool_outline_lines(void) { return g_outline_on ? g_outline_lines : 0; }
void tool_set_outline(int on) { g_outline_on = on; }

void tool_set_output_dir(const char *dir)
{
    snprintf(g_out_dir, sizeof g_out_dir, "%s", dir && *dir ? dir : ".tinycode/out");
}

static int line_is_interesting(const char *s, size_t n)
{
    static const char *const KEYS[] = {"error", "warning", "fail", "assert", "panic",
        "traceback", "exception", "fatal", "undefined reference", "segmentation",
        "not found", "abort", NULL};
    char low[512];
    size_t i, m = n < sizeof low - 1 ? n : sizeof low - 1;
    int k;
    for (i = 0; i < m; i++) {
        char c = s[i];
        low[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    low[m] = 0;
    for (k = 0; KEYS[k]; k++)
        if (strstr(low, KEYS[k])) return 1;
    return 0;
}

int tool_condense(buf_t *b, size_t max, int head_lines, int tail_lines, char *saved,
                  size_t savedlen)
{
    size_t *ls = NULL, nl = 0, cap = 0, i, pos;
    unsigned char *keep;
    char path[700];
    buf_t nb;
    int ctx = 2, extra = 0, max_extra;
    size_t omitted = 0;
    if (saved && savedlen) saved[0] = 0;
    if (b->len <= max) return 0;
    /* line starts */
    pos = 0;
    while (pos < b->len) {
        if (nl == cap) {
            cap = cap ? cap * 2 : 256;
            ls = (size_t *)xrealloc(ls, (cap + 1) * sizeof *ls);
        }
        ls[nl++] = pos;
        while (pos < b->len && b->p[pos] != '\n') pos++;
        if (pos < b->len) pos++;
    }
    if (!ls) return 0;
    ls[nl] = b->len;
    /* full output to disk */
    path[0] = 0;
    {
        char name[64];
        snprintf(name, sizeof name, "%ld-%u.log", (long)time(NULL), ++g_out_seq);
        snprintf(path, sizeof path, "%s/%s", g_out_dir, name);
        if (tc_mkdirs_for(path) != 0 || tc_write_file(path, b->p, b->len) != 0) path[0] = 0;
    }
    keep = (unsigned char *)xcalloc(nl ? nl : 1, 1);
    for (i = 0; i < nl && (int)i < head_lines; i++) keep[i] = 1;
    for (i = nl > (size_t)tail_lines ? nl - (size_t)tail_lines : 0; i < nl; i++) keep[i] = 1;
    max_extra = head_lines + tail_lines;
    for (i = 0; i < nl && extra < max_extra; i++) {
        size_t j, lo, hi;
        if (keep[i] || !line_is_interesting(b->p + ls[i], ls[i + 1] - ls[i])) continue;
        lo = i >= (size_t)ctx ? i - (size_t)ctx : 0;
        hi = i + (size_t)ctx < nl ? i + (size_t)ctx : nl - 1;
        for (j = lo; j <= hi; j++)
            if (!keep[j]) { keep[j] = 2; extra++; }
    }
    buf_init(&nb);
    for (i = 0; i < nl; i++) {
        if (!keep[i]) { omitted++; continue; }
        if (omitted) {
            buf_printf(&nb, "... [%lu lines omitted] ...\n", (unsigned long)omitted);
            omitted = 0;
        }
        {
            size_t n = ls[i + 1] - ls[i];
            if (n > 600) {
                buf_append(&nb, b->p + ls[i], 500);
                buf_puts(&nb, " ... [line shortened]\n");
            } else {
                buf_append(&nb, b->p + ls[i], n);
            }
        }
    }
    if (omitted) buf_printf(&nb, "... [%lu lines omitted] ...\n", (unsigned long)omitted);
    if (nb.len && nb.p[nb.len - 1] != '\n') buf_putc(&nb, '\n');
    tool_truncate(&nb, max);
    if (path[0]) {
        buf_printf(&nb, "[output condensed: %lu lines, %lu bytes; showing start, end and "
                   "error/warning lines. Full output: %s - read it with read_file "
                   "(offset/limit) or grep if you need more]\n",
                   (unsigned long)nl, (unsigned long)b->len, path);
        if (saved && savedlen) snprintf(saved, savedlen, "%s", path);
    }
    free(ls);
    free(keep);
    buf_free(b);
    *b = nb;
    return 1;
}

char *tool_path(const char *p)
{
    if (p[0] == '~' && (p[1] == '/' || p[1] == 0)) {
        const char *home = getenv("HOME");
        buf_t b;
        buf_init(&b);
        buf_puts(&b, home ? home : "");
        buf_puts(&b, p + 1);
        return buf_detach(&b);
    }
    return xstrdup(p);
}
