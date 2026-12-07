/* agent.h - conversation state and the agent loop */
#ifndef TC_AGENT_H
#define TC_AGENT_H

#include "config.h"
#include "json.h"
#include "llm.h"
#include "perm.h"
#include "taskplan.h"

enum { GOAL_NONE, GOAL_ACTIVE, GOAL_DONE, GOAL_BLOCKED };

typedef struct {
    config_t *cfg;
    json_value *messages;     /* conversation history */
    json_value *tools;        /* tool definitions sent to the API */
    perm_t perm;
    char *goal;               /* active goal text or NULL */
    int goal_state;
    char *goal_summary;
    int plan_mode;            /* read-only planning mode */
    char plan_path[1024];     /* plan file (.json) written in this planning round */
    char *plan_task;          /* the request given to /plan */
    char plan_type[32];       /* chosen plan type ("" = the model chooses) */
    tplan_t *tp;              /* active structured plan (executing) */
    int in_step;              /* the plan executor is running a step */
    int step_calls;           /* tool calls made in the current step (budget) */
    int step_pause;           /* stop the step and hand over to the user */
    int step_reported;        /* the model called step_done (or keeps repeating a call) */
    char *step_report;        /* report given with step_done */
    char *step_check;         /* command given with step_done: tinycode runs it (exit 0) */
    int step_stalled;         /* ...it was stopped for repeating calls */
    unsigned long long seen[64]; /* calls made in the step since the last file change */
    int nseen;
    int stale_rounds;         /* responses in a row that only repeated earlier calls */
    char pause_why[300];
    int plan_done_shown;
    int ever_flags;           /* special tools used so far (kept for history) */
    int tool_flags;           /* flags of the current tools array */
    char tool_groups[64];     /* tool groups of the current plan phase ("" = all) */
    char listed_groups[64];   /* groups the tools array was built with (phase_tools=hide) */
    char groups_phase[96];    /* phase title the groups come from (for messages) */
    int write_err;            /* the last tool round had a write or an edit that failed */
    int compact_held;         /* the compaction was put off once for the model to repeat it */
    int tool_err;             /* the last tool round had an error (think=auto) */
    int think_step;           /* plan step the model last thought about (think=auto) */
    int context_resets;       /* step_context resets done */
    int approved_reset;       /* a plan was just approved: start executing it */
    json_value *pending;      /* image blocks attached to the next message */
    usage_t total;            /* session totals */
    double cost;              /* estimated USD */
    long long last_context;   /* tokens in the last request */
    int think_last;           /* think = auto: the mode of the last request */
    char *status_sig;         /* the plan status that is in the conversation now (its stable part) */
    long long tidied_ctx;     /* estimated context right after the last tidying of the history */
    int turns;                /* API requests made */
    /* speed and prompt-cache statistics */
    long long st_reqs, st_prefill_ms, st_gen_ms, st_out, st_max_prefill_ms;
    int st_full;              /* requests that recomputed the whole prompt */
    long long last_prefill_ms, last_total_ms, last_out;
    double last_prefix_pct;   /* -1 = first request */
    int last_full;
    char last_prefix[200];
    double st_rate;           /* best observed prefill speed, tokens/s */
    int st_lost;              /* server recomputed a stable prompt (cache lost) */
    int last_lost;
    long long last_in;
    int note_turn;            /* request after which the context reminder was last given */
    int unattended;           /* nobody to ask (tinycode --github): a plan is approved as made */
    char only_groups[32];     /* tool groups offered at all ("" = every group) */
    /* called while a plan runs: with step = NULL when it starts, then after every step
       that ended (done or skipped) */
    void (*plan_hook)(void *ctx, tplan_t *tp, const step_t *step);
    void *hook_ctx;
} agent_t;

void agent_init(agent_t *a, config_t *cfg, int interactive, perm_readline_fn rl);
void agent_free(agent_t *a);
void agent_clear(agent_t *a);
/* Build the system prompt (caller frees). */
char *agent_system_prompt(agent_t *a);
/* Volatile per-turn state (<plan_status>...) appended to the last user message
   at send time, never stored in the history; NULL if none (caller frees). */
char *agent_plan_status(agent_t *a);
/* Send a user message and run tools until the model stops.
   Returns 0 ok, LLM_EINTR if interrupted, -1 on error. */
int agent_user_turn(agent_t *a, const char *text);
/* Set a goal and work on it autonomously until done/blocked/limit. */
int agent_goal(agent_t *a, const char *goal);
void agent_goal_clear(agent_t *a);
/* Enter/leave plan mode (read-only tools + create_plan). */
void agent_set_plan_mode(agent_t *a, int on);
/* Used by the planning questionnaire (planq.c). */
enum { PLAN_ERROR = -1, PLAN_APPROVED = 0, PLAN_SAVED, PLAN_FEEDBACK, PLAN_STOP };
int agent_plan_commit(agent_t *a, const json_value *input, char *msg, size_t msglen);
int agent_think_first(agent_t *a);
void agent_add_usage(agent_t *a, const usage_t *u);
void agent_record_speed(agent_t *a, const llm_result *res);
/* Rebuild the tools array if goal/plan/skills state changed. */
void agent_update_tools(agent_t *a);
/* Turn a model-proposed name into a safe file name ending in .md. */
void plan_filename(const char *in, char *out, size_t outlen);

/* Text of the model's last message ("" if none); caller frees. */
char *agent_last_text(agent_t *a);

/* Attach an image file to the next user message. 0 ok, -1 error (printed). */
int agent_attach_image(agent_t *a, const char *path);
/* Attach the clipboard image to the next user message. */
int agent_attach_clipboard(agent_t *a);

/* Load a saved plan (path or "" = latest in plans_dir) and make it active. */
int agent_plan_load(agent_t *a, const char *path);
/* Print the active plan checklist. */
void agent_plan_show(agent_t *a, int detailed);
/* Save the active plan after a manual change. */
void agent_plan_changed(agent_t *a);
/* Run the active plan step by step until it is complete, paused or blocked. */
int agent_plan_continue(agent_t *a);

/* Ask an Ollama server for the real context length of the active model
   (unless context_limit is set in the config). Cached per model. */
void agent_detect_context(agent_t *a);
/* Print "context: used / limit (pct%)". */
void agent_print_context(agent_t *a, int detailed);

/* Summarize the conversation and replace history with the summary. */
int agent_compact(agent_t *a, const char *instructions);

#endif
