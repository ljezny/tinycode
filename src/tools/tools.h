/* tools.h - built-in tools exposed to the model */
#ifndef TC_TOOLS_H
#define TC_TOOLS_H

#include "../json.h"
#include "../buf.h"

/* Tool result: 0 = success, nonzero = error (sent with is_error=true). */
typedef int (*tool_fn)(const json_value *input, buf_t *out);

typedef struct {
    const char *name;
    const char *description;
    const char *schema;   /* JSON Schema of the input object */
    int readonly;         /* never needs permission */
    tool_fn run;
} tool_def;

const tool_def *tools_list(int *count);
const tool_def *tool_find(const char *name);
/* Flags for tools_json() */
#define TOOLS_GOAL      1   /* goal_status */
#define TOOLS_PLAN      2   /* exit_plan_mode */
#define TOOLS_SKILL     4   /* skill */
#define TOOLS_READONLY  8   /* only read-only tools (plan mode) */
#define TOOLS_TASKS     16  /* update_step, add_step, edit_step (active plan) */

/* Build the "tools" array for the API. */
json_value *tools_json(int flags);
/* One-line human summary of a call, e.g. "bash(make test)". */
void tool_summary(const char *name, const json_value *input, buf_t *out);

/* Limit tool output to max bytes (keeps head and tail). */
void tool_truncate(buf_t *b, size_t max);
/* Expand "~/" and return malloc'd path. */
char *tool_path(const char *p);

/* Individual tools */
int tool_bash(const json_value *in, buf_t *out);
int tool_read_file(const json_value *in, buf_t *out);
int tool_write_file(const json_value *in, buf_t *out);
int tool_edit_file(const json_value *in, buf_t *out);
int tool_list_dir(const json_value *in, buf_t *out);
int tool_grep(const json_value *in, buf_t *out);
int tool_glob(const json_value *in, buf_t *out);

/* Helpers exposed for tests */
int glob_match(const char *pat, const char *str);
typedef int (*walk_cb)(void *ud, const char *path, int is_dir);
/* Recursively walk root; skips .git, node_modules etc. cb returns 1 to stop. */
int walk_tree(const char *root, walk_cb cb, void *ud);

#define GOAL_TOOL_NAME "goal_status"
#define PLAN_TOOL_NAME "create_plan"
#define SKILL_TOOL_NAME "skill"

#endif
