/* llm.h - Anthropic Messages API client (also used for Ollama /v1/messages) */
#ifndef TC_LLM_H
#define TC_LLM_H

#include "json.h"
#include "buf.h"
#include "config.h"

#define LLM_EINTR (-2)
#define LLM_ELOOP (-4)   /* model kept repeating itself; stream was cut */

typedef struct {
    long long input;
    long long output;
    long long cache_read;
    long long cache_write;
} usage_t;

typedef struct {
    void (*on_text)(void *ud, const char *s, size_t n);
    void (*on_thinking)(void *ud, const char *s, size_t n);
    /* a content block finished (text, thinking, tool_use...) */
    void (*on_block)(void *ud, const json_value *block);
    void (*on_notice)(void *ud, const char *msg);
} llm_cb;

typedef struct {
    json_value *content;      /* array of content blocks (owned) */
    char stop_reason[32];
    usage_t usage;
    char error[1024];
    int http_status;
    long long ttft_ms;        /* request sent -> first content (prefill + queue) */
    long long total_ms;
    char prefix[200];         /* where the request starts to differ from the previous one */
    double prefix_pct;        /* % of the request identical to the previous one (-1: first) */
    int full_prefill;         /* differs already in system prompt or tools */
} llm_result;

/* Describe where body b starts to differ from the previous body a (NULL = first).
   Returns the same-prefix percentage (-1 for the first request); *full is set when
   the system prompt or the tools differ (the whole prompt must be recomputed). */
double llm_prefix_diff(const char *a, const char *b, char *out, size_t outlen, int *full);

typedef struct {
    const char *system;
    const json_value *tools;  /* array of tool definitions or NULL */
    json_value *messages;     /* conversation (temporarily annotated) */
    int max_tokens;           /* 0 = profile default */
    int no_tools;             /* send tool_choice none */
    int think;                /* LLM_THINK_*: 0 omit "thinking", 1 disabled, 2 enabled */
    const char *tail_note;    /* volatile text block appended to the last user message
                                 in this request only (after the cache breakpoint) */
} llm_request;
enum { LLM_THINK_DEFAULT = 0, LLM_THINK_OFF = 1, LLM_THINK_ON = 2 };

/* ---- streaming state machine (exposed for unit tests) ---- */
typedef struct {
    const llm_cb *cb;
    void *ud;
    json_value *content;
    json_value *cur;          /* block being built */
    buf_t acc;                /* text / thinking / partial json */
    buf_t sig;                /* thinking signature */
    char cur_type[32];
    char stop_reason[32];
    usage_t usage;
    char error[1024];
    char error_type[64];
    int got_any;
    int finished;
    int looping;              /* repetition detected */
    size_t loop_checked;      /* acc length at the last repetition check */
    long long t_first;        /* time of the first content event */
} llm_stream;

/* Does the tail of s repeat many times (degenerate generation)? */
int llm_is_looping(const char *s, size_t len);

void llm_stream_init(llm_stream *s, const llm_cb *cb, void *ud);
void llm_stream_free(llm_stream *s);
/* Feed one SSE event. Returns nonzero on error event. */
int llm_stream_event(llm_stream *s, const char *event, const char *data, size_t len);
/* Parse a non-streaming JSON message response into the stream state. */
int llm_stream_full(llm_stream *s, const char *body, size_t len);

/* Build the JSON request body (caller frees). */
char *llm_build_request(const profile_t *p, const llm_request *req);

/* Send and stream. 0 = ok, LLM_EINTR = interrupted, -1 = error (res->error). */
int llm_send(const profile_t *p, const llm_request *req, const llm_cb *cb, void *ud,
             llm_result *res, int timeout_ms);
void llm_result_free(llm_result *r);

#endif
