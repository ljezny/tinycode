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
    int network;          /* talks to external services (web_tools = off hides it) */
} tool_def;

const tool_def *tools_list(int *count);
const tool_def *tool_find(const char *name);
/* Flags for tools_json() */
#define TOOLS_GOAL      1   /* goal_status */
#define TOOLS_PLAN      2   /* exit_plan_mode */
#define TOOLS_SKILL     4   /* skill */
#define TOOLS_READONLY  8   /* only read-only tools (plan mode) */
#define TOOLS_TASKS     16  /* step_done (executing an approved plan) */
#define TOOLS_ASK       64  /* ask_user too (plan_ask = 1) */
#define TOOLS_NOWEB     32  /* leave out network tools */
#define TOOLS_RUN       256 /* run: the plan's agreed commands by name */
#define TOOLS_SRVSEARCH 128 /* web_search is Anthropic's server tool, not ours */
/* Version of the Anthropic web search tool sent with TOOLS_SRVSEARCH. */
void tools_set_server_search(const char *type);

/* Build the "tools" array for the API. */
json_value *tools_json(int flags);
/* Same, built-in tools limited to groups: comma-separated "read", "write", "bash",
   "web" or tool names; NULL or "" = all. Plan/goal/skill tools are always kept. */
json_value *tools_json_for(int flags, const char *groups);
/* Is a built-in tool in the groups? (1 for "" and for non-built-in names) */
int tool_in_groups(const char *name, const char *groups);
/* One-line human summary of a call, e.g. "bash(make test)". */
void tool_summary(const char *name, const json_value *input, buf_t *out);

/* Limit tool output to max bytes (keeps head and tail). */
void tool_truncate(buf_t *b, size_t max);
/* Long command output: when b is over max bytes, keep head_lines, tail_lines and
   error/warning lines (with context), save the full text to the output dir
   (.tinycode/out/<n>.log) and append a note with its path. Returns 1 if condensed. */
int tool_condense(buf_t *b, size_t max, int head_lines, int tail_lines, char *saved,
                  size_t savedlen);
/* Byte limit used for bash output (set from the model's context size). */
void tool_set_output_limit(size_t bytes);
size_t tool_output_limit(void);
/* Sizes of tool results that fit a context of that many tokens (0 = the defaults for a
   large context): default lines of read_file, matches of grep, results of glob, bytes of
   one result. */
void tool_set_context(long tokens);
long tool_read_lines(void);
int tool_grep_matches(void);
int tool_glob_results(void);
size_t tool_result_limit(void);
/* A source file longer than this many lines is returned by read_file as an outline (its
   start and its definitions) unless a part is asked for; 0 = never. */
long tool_outline_lines(void);
void tool_set_outline(int on);
void tool_set_output_dir(const char *dir);
const char *tool_output_dir(void);
/* Expand "~/" and return malloc'd path. */
char *tool_path(const char *p);

/* Individual tools */
int tool_bash(const json_value *in, buf_t *out);
int tool_read_file(const json_value *in, buf_t *out);
int tool_write_file(const json_value *in, buf_t *out);
int tool_edit_file(const json_value *in, buf_t *out);
/* Decode a gzip member (RFC 1952) into out; data that is not gzip is copied as it is.
   0 = ok, -1 = corrupt. */
int web_gunzip(const char *in, size_t len, buf_t *out);
/* Is url a question page of a Stack Exchange site? Fills the API site name and the id. */
int web_se_question(const char *url, char *site, size_t sitelen, char *id, size_t idlen);
/* remember: add a note to the "## Notes" section of ./TINYCODE.md (the project memory) */
int tool_remember(const json_value *in, buf_t *out);
#define TC_MEMORY_FILE "TINYCODE.md"
int tool_list_dir(const json_value *in, buf_t *out);
int tool_grep(const json_value *in, buf_t *out);
int tool_glob(const json_value *in, buf_t *out);
int tool_repo_map(const json_value *in, buf_t *out);
int tool_github_search_code(const json_value *in, buf_t *out);
int tool_github_search_repos(const json_value *in, buf_t *out);
int tool_github_read(const json_value *in, buf_t *out);
int tool_web_fetch(const json_value *in, buf_t *out);
int tool_web_search(const json_value *in, buf_t *out);
/* DuckDuckGo result page (html or lite) -> numbered list; returns count */
int ddg_parse(const char *html, int lite, int max, buf_t *out);
int tool_download(const json_value *in, buf_t *out);
void web_set_github_token(const char *t);
int github_repo_name(const char *in, char *out, size_t outlen);
void html_to_text(const char *h, size_t len, buf_t *out);

/* Helpers exposed for tests */
int glob_match(const char *pat, const char *str);
typedef int (*walk_cb)(void *ud, const char *path, int is_dir);
/* Recursively walk root; skips .git, node_modules etc. cb returns 1 to stop,
   2 (for a directory) to skip its contents. */
int walk_tree(const char *root, walk_cb cb, void *ud);

#define GOAL_TOOL_NAME "goal_status"
#define PLAN_TOOL_NAME "create_plan"
#define SKILL_TOOL_NAME "skill"

#endif
