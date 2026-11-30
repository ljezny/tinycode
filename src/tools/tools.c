/* tools.c - tool registry and helpers */
#include "tools.h"
#include "../compat.h"
#include "../skills.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const tool_def TOOLS[] = {
    {"bash",
     "Run a shell command with /bin/sh in the current working directory. "
     "Returns combined stdout and stderr plus the exit code. Use for building, "
     "testing, git and other CLI tasks. Do not use it for interactive programs. "
     "Prefer read_file/grep/glob/list_dir for reading and searching files.",
     "{\"type\":\"object\",\"properties\":{"
     "\"command\":{\"type\":\"string\",\"description\":\"Shell command to run\"},"
     "\"timeout\":{\"type\":\"integer\",\"description\":\"Timeout in seconds (default 120, max 600)\"}"
     "},\"required\":[\"command\"]}",
     0, tool_bash},
    {"read_file",
     "Read a file. Text output lines are prefixed with line numbers (cat -n style); "
     "use offset/limit for large files. Images (PNG, JPEG, GIF, WebP) are returned as "
     "images you can see, e.g. screenshots or diagrams.",
     "{\"type\":\"object\",\"properties\":{"
     "\"path\":{\"type\":\"string\",\"description\":\"File path\"},"
     "\"offset\":{\"type\":\"integer\",\"description\":\"1-based line to start at\"},"
     "\"limit\":{\"type\":\"integer\",\"description\":\"Max lines to return (default 2000)\"}"
     "},\"required\":[\"path\"]}",
     1, tool_read_file},
    {"write_file",
     "Create or overwrite a file with the given content (append=true adds to the end). "
     "Parent directories are created. Prefer edit_file for changing existing files.",
     "{\"type\":\"object\",\"properties\":{"
     "\"path\":{\"type\":\"string\"},"
     "\"content\":{\"type\":\"string\",\"description\":\"File content (or the part to append)\"},"
     "\"append\":{\"type\":\"boolean\",\"description\":\"Append to the end of the file instead "
     "of overwriting (write big files in parts)\"}"
     "},\"required\":[\"path\",\"content\"]}",
     0, tool_write_file},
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
     0, tool_edit_file},
    {"list_dir",
     "List a directory. Directories are shown with a trailing '/'.",
     "{\"type\":\"object\",\"properties\":{"
     "\"path\":{\"type\":\"string\",\"description\":\"Directory (default .)\"}"
     "}}",
     1, tool_list_dir},
    {"grep",
     "Search file contents with a POSIX extended regular expression, recursively. "
     "Returns path:line:text matches.",
     "{\"type\":\"object\",\"properties\":{"
     "\"pattern\":{\"type\":\"string\",\"description\":\"Extended regex\"},"
     "\"path\":{\"type\":\"string\",\"description\":\"File or directory (default .)\"},"
     "\"include\":{\"type\":\"string\",\"description\":\"Only files whose name matches this glob, e.g. *.c\"},"
     "\"ignore_case\":{\"type\":\"boolean\"}"
     "},\"required\":[\"pattern\"]}",
     1, tool_grep},
    {"glob",
     "Find files by glob pattern relative to path, e.g. **/*.c or src/*.h. "
     "'**' matches any number of directories.",
     "{\"type\":\"object\",\"properties\":{"
     "\"pattern\":{\"type\":\"string\"},"
     "\"path\":{\"type\":\"string\",\"description\":\"Base directory (default .)\"}"
     "},\"required\":[\"pattern\"]}",
     1, tool_glob},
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
    "Create the structured plan (plan mode only). tinycode saves it, shows it to the user "
    "for approval and then tracks progress step by step.";
static const char *PLAN_SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
    "\"title\":{\"type\":\"string\",\"description\":\"Short plan title\"},"
    "\"filename\":{\"type\":\"string\",\"description\":\"Short file name derived from the task, "
    "lowercase with dashes, e.g. tetris-in-c\"},"
    "\"steps\":{\"type\":\"array\",\"description\":\"Ordered steps\",\"items\":{\"type\":\"object\","
    "\"properties\":{"
    "\"phase\":{\"type\":\"string\",\"description\":\"Phase key from the plan template, e.g. "
    "environment, analysis, design, implementation, build, tests, docs\"},"
    "\"title\":{\"type\":\"string\",\"description\":\"What to do, short\"},"
    "\"detail\":{\"type\":\"string\",\"description\":\"How: files, commands, specifics\"},"
    "\"done_when\":{\"type\":\"string\",\"description\":\"Concrete check that proves the step is done\"}"
    "},\"required\":[\"title\",\"done_when\"]}}"
    "},\"required\":[\"title\",\"steps\"]}";

static const char *UPD_DESC =
    "Change the status of a plan step: in_progress when you start it, done when its "
    "done_when check holds (note = evidence), skipped or blocked (note = reason).";
static const char *UPD_SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
    "\"id\":{\"type\":\"integer\",\"description\":\"Step number\"},"
    "\"status\":{\"type\":\"string\",\"enum\":[\"in_progress\",\"done\",\"skipped\",\"blocked\",\"pending\"]},"
    "\"note\":{\"type\":\"string\",\"description\":\"Evidence for done, reason for skipped/blocked\"}"
    "},\"required\":[\"id\",\"status\"]}";
static const char *ADD_DESC = "Add a new step to the plan (e.g. when you discover missing work).";
static const char *ADD_SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
    "\"after\":{\"type\":\"integer\",\"description\":\"Insert after this step number (0 = at the end)\"},"
    "\"title\":{\"type\":\"string\"},\"detail\":{\"type\":\"string\"},"
    "\"done_when\":{\"type\":\"string\"}"
    "},\"required\":[\"title\",\"done_when\"]}";
static const char *EDIT_DESC = "Change the title, detail or done_when of a step that is not done yet.";
static const char *EDIT_SCHEMA =
    "{\"type\":\"object\",\"properties\":{"
    "\"id\":{\"type\":\"integer\"},\"title\":{\"type\":\"string\"},"
    "\"detail\":{\"type\":\"string\"},\"done_when\":{\"type\":\"string\"}"
    "},\"required\":[\"id\"]}";

static const tool_def SKILL_TOOL = {
    SKILL_TOOL_NAME,
    "Load the full instructions of a skill listed in the system prompt. Use it when the "
    "user's request matches a skill's description, then follow the instructions.",
    "{\"type\":\"object\",\"properties\":{"
    "\"name\":{\"type\":\"string\",\"description\":\"Skill name\"}"
    "},\"required\":[\"name\"]}",
    1, tool_skill};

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

json_value *tools_json(int flags)
{
    json_value *arr = json_array();
    int i;
    for (i = 0; i < NTOOLS; i++) {
        if ((flags & TOOLS_READONLY) && !TOOLS[i].readonly) continue;
        json_push(arr, mk_tool(TOOLS[i].name, TOOLS[i].description, TOOLS[i].schema));
    }
    if (flags & TOOLS_SKILL)
        json_push(arr, mk_tool(SKILL_TOOL.name, SKILL_TOOL.description, SKILL_TOOL.schema));
    if (flags & TOOLS_PLAN) json_push(arr, mk_tool(PLAN_TOOL_NAME, PLAN_DESC, PLAN_SCHEMA));
    if (flags & TOOLS_TASKS) {
        json_push(arr, mk_tool("update_step", UPD_DESC, UPD_SCHEMA));
        json_push(arr, mk_tool("add_step", ADD_DESC, ADD_SCHEMA));
        json_push(arr, mk_tool("edit_step", EDIT_DESC, EDIT_SCHEMA));
    }
    if (flags & TOOLS_GOAL) json_push(arr, mk_tool(GOAL_TOOL_NAME, GOAL_DESC, GOAL_SCHEMA));
    return arr;
}

void tool_summary(const char *name, const json_value *input, buf_t *out)
{
    const char *arg = NULL;
    static const char *const keys[] = {"command", "path", "pattern", "status", "title", "filename", "name", NULL};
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
