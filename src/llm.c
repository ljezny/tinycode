/* llm.c - Anthropic Messages API client with SSE streaming */
#include "llm.h"
#include "http.h"
#include "sse.h"
#include "compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- stream assembly ---------------- */

void llm_stream_init(llm_stream *s, const llm_cb *cb, void *ud)
{
    memset(s, 0, sizeof *s);
    s->cb = cb;
    s->ud = ud;
    s->content = json_array();
    buf_init(&s->acc);
    buf_init(&s->sig);
}

void llm_stream_free(llm_stream *s)
{
    json_free(s->content);
    json_free(s->cur);
    buf_free(&s->acc);
    buf_free(&s->sig);
    s->content = s->cur = NULL;
}

#define LOOP_TAIL 80
#define LOOP_REPEATS 4
#define LOOP_MIN_LEN 1200

int llm_is_looping(const char *s, size_t len)
{
    const char *tail, *p, *end;
    int count = 0;
    if (len < LOOP_MIN_LEN) return 0;
    tail = s + len - LOOP_TAIL;
    end = s + len - LOOP_TAIL; /* search before the tail itself */
    for (p = s; p + LOOP_TAIL <= end; p++) {
        if (*p == *tail && memcmp(p, tail, LOOP_TAIL) == 0) {
            if (++count >= LOOP_REPEATS - 1) return 1;
            p += LOOP_TAIL - 1;
        }
    }
    return 0;
}

static int check_loop(llm_stream *s)
{
    if (s->acc.len >= s->loop_checked + 300) {
        s->loop_checked = s->acc.len;
        if (llm_is_looping(s->acc.p, s->acc.len)) s->looping = 1;
    }
    return s->looping;
}

static void read_usage(llm_stream *s, const json_value *u)
{
    json_value *v;
    if (!u) return;
    if ((v = json_get(u, "input_tokens")) && v->type == JSON_NUMBER)
        s->usage.input = (long long)v->u.n;
    if ((v = json_get(u, "output_tokens")) && v->type == JSON_NUMBER)
        s->usage.output = (long long)v->u.n;
    if ((v = json_get(u, "cache_read_input_tokens")) && v->type == JSON_NUMBER)
        s->usage.cache_read = (long long)v->u.n;
    if ((v = json_get(u, "cache_creation_input_tokens")) && v->type == JSON_NUMBER)
        s->usage.cache_write = (long long)v->u.n;
}

static void finish_block(llm_stream *s)
{
    json_value *b = s->cur;
    int keep = 1;
    if (!b) return;
    s->cur = NULL;
    if (strcmp(s->cur_type, "text") == 0) {
        json_set(b, "text", json_stringn(s->acc.p ? s->acc.p : "", s->acc.len));
        keep = s->acc.len > 0;
    } else if (strcmp(s->cur_type, "thinking") == 0) {
        json_set(b, "thinking", json_stringn(s->acc.p ? s->acc.p : "", s->acc.len));
        if (s->sig.len) json_set(b, "signature", json_stringn(s->sig.p, s->sig.len));
        /* thinking without a signature cannot be replayed to the API */
        keep = json_get_str(b, "signature", NULL) && *json_get_str(b, "signature", "");
    } else if (strcmp(s->cur_type, "tool_use") == 0 ||
               strcmp(s->cur_type, "server_tool_use") == 0) {
        json_value *input = NULL;
        if (s->acc.len) {
            char err[128];
            input = json_parse(s->acc.p, s->acc.len, err, sizeof err);
        } else {
            json_value *orig = json_get(b, "input");
            if (orig && orig->type == JSON_OBJECT) input = json_clone(orig);
        }
        if (!input || input->type != JSON_OBJECT) {
            /* incomplete JSON, typically cut off by max_tokens */
            if (s->acc.len && strcmp(s->cur_type, "tool_use") == 0)
                json_set(b, "__truncated", json_bool(1));
            json_free(input);
            input = json_object();
        }
        json_set(b, "input", input);
    }
    if (s->cb && s->cb->on_block) s->cb->on_block(s->ud, b);
    if (keep) json_push(s->content, b);
    else json_free(b);
    buf_reset(&s->acc);
    buf_reset(&s->sig);
    s->cur_type[0] = 0;
}

static int handle_event_json(llm_stream *s, const json_value *ev)
{
    const char *type = json_get_str(ev, "type", "");
    s->got_any = 1;
    if (strcmp(type, "content_block_start") == 0) s->loop_checked = 0;
    if (strcmp(type, "message_start") == 0) {
        read_usage(s, json_get(json_get(ev, "message"), "usage"));
    } else if (strcmp(type, "content_block_start") == 0) {
        const json_value *cb = json_get(ev, "content_block");
        finish_block(s);
        if (cb && cb->type == JSON_OBJECT) {
            s->cur = json_clone(cb);
            tc_strlcpy(s->cur_type, json_get_str(cb, "type", ""), sizeof s->cur_type);
            if (strcmp(s->cur_type, "text") == 0) {
                const char *t = json_get_str(cb, "text", "");
                buf_puts(&s->acc, t);
                if (*t && s->cb && s->cb->on_text) s->cb->on_text(s->ud, t, strlen(t));
            } else if (strcmp(s->cur_type, "thinking") == 0) {
                buf_puts(&s->acc, json_get_str(cb, "thinking", ""));
            }
        }
    } else if (strcmp(type, "content_block_delta") == 0) {
        if (!s->t_first) s->t_first = tc_now_ms();
        const json_value *d = json_get(ev, "delta");
        const char *dt = json_get_str(d, "type", "");
        if (!s->cur) {
            /* delta without start: synthesize a text block */
            if (strcmp(dt, "text_delta") != 0) return 0;
            s->cur = json_object();
            json_set(s->cur, "type", json_string("text"));
            tc_strlcpy(s->cur_type, "text", sizeof s->cur_type);
        }
        if (strcmp(dt, "text_delta") == 0) {
            const json_value *t = json_get(d, "text");
            if (t && t->type == JSON_STRING) {
                buf_append(&s->acc, t->u.str.s, t->u.str.len);
                if (s->cb && s->cb->on_text) s->cb->on_text(s->ud, t->u.str.s, t->u.str.len);
                if (check_loop(s)) return 1;
            }
        } else if (strcmp(dt, "thinking_delta") == 0) {
            const json_value *t = json_get(d, "thinking");
            if (t && t->type == JSON_STRING) {
                buf_append(&s->acc, t->u.str.s, t->u.str.len);
                if (s->cb && s->cb->on_thinking)
                    s->cb->on_thinking(s->ud, t->u.str.s, t->u.str.len);
                if (check_loop(s)) return 1;
            }
        } else if (strcmp(dt, "signature_delta") == 0) {
            buf_puts(&s->sig, json_get_str(d, "signature", ""));
        } else if (strcmp(dt, "input_json_delta") == 0) {
            buf_puts(&s->acc, json_get_str(d, "partial_json", ""));
        } else if (strcmp(dt, "citations_delta") == 0) {
            /* web search: the sources of a text block; must be sent back unchanged */
            const json_value *c = json_get(d, "citation");
            json_value *arr = json_get(s->cur, "citations");
            if (c && c->type == JSON_OBJECT) {
                if (!arr || arr->type != JSON_ARRAY) {
                    arr = json_array();
                    json_set(s->cur, "citations", arr);
                }
                json_push(arr, json_clone(c));
            }
        }
    } else if (strcmp(type, "content_block_stop") == 0) {
        finish_block(s);
    } else if (strcmp(type, "message_delta") == 0) {
        const json_value *d = json_get(ev, "delta");
        const char *sr = json_get_str(d, "stop_reason", NULL);
        if (sr) tc_strlcpy(s->stop_reason, sr, sizeof s->stop_reason);
        read_usage(s, json_get(ev, "usage"));
    } else if (strcmp(type, "message_stop") == 0) {
        finish_block(s);
        s->finished = 1;
    } else if (strcmp(type, "error") == 0) {
        const json_value *e = json_get(ev, "error");
        tc_strlcpy(s->error_type, json_get_str(e, "type", "error"), sizeof s->error_type);
        snprintf(s->error, sizeof s->error, "%s: %s", s->error_type,
                 json_get_str(e, "message", "unknown error"));
        return 1;
    }
    return 0;
}

int llm_stream_event(llm_stream *s, const char *event, const char *data, size_t len)
{
    json_value *ev;
    char err[128];
    int rc;
    (void)event;
    if (len == 0 || (len == 6 && memcmp(data, "[DONE]", 6) == 0)) return 0;
    ev = json_parse(data, len, err, sizeof err);
    if (!ev) return 0; /* ignore garbage */
    rc = handle_event_json(s, ev);
    json_free(ev);
    return rc;
}

int llm_stream_full(llm_stream *s, const char *body, size_t len)
{
    char err[128];
    json_value *msg = json_parse(body, len, err, sizeof err), *c, *b;
    if (!msg) {
        snprintf(s->error, sizeof s->error, "invalid JSON response: %s", err);
        return -1;
    }
    if (strcmp(json_get_str(msg, "type", ""), "error") == 0) {
        handle_event_json(s, msg);
        json_free(msg);
        return -1;
    }
    read_usage(s, json_get(msg, "usage"));
    tc_strlcpy(s->stop_reason, json_get_str(msg, "stop_reason", "end_turn"),
               sizeof s->stop_reason);
    c = json_get(msg, "content");
    for (b = c ? c->u.kids.head : NULL; b; b = b->next) {
        const char *t = json_get_str(b, "type", "");
        if (strcmp(t, "text") == 0) {
            const char *txt = json_get_str(b, "text", "");
            if (!*txt) continue;
            if (s->cb && s->cb->on_text) s->cb->on_text(s->ud, txt, strlen(txt));
        } else if (strcmp(t, "thinking") == 0) {
            if (!*json_get_str(b, "signature", "")) continue;
        }
        if (s->cb && s->cb->on_block) s->cb->on_block(s->ud, b);
        json_push(s->content, json_clone(b));
    }
    s->finished = 1;
    s->got_any = 1;
    json_free(msg);
    return 0;
}

/* ---------------- request ---------------- */

static json_value *cache_ephemeral(void)
{
    json_value *o = json_object();
    json_set(o, "type", json_string("ephemeral"));
    return o;
}

/* Write the messages array with the volatile note appended as a text block to
 * (a copy of) the last user message. The history itself is not modified. The
 * cache breakpoint goes on the last stored block, before the note, so the cached
 * prefix still matches next turn when this note is gone (prompt caching and the
 * llama.cpp KV-cache prefix reuse both stay valid). */
static void write_messages_with_note(buf_t *b, const profile_t *p, const json_value *msgs,
                                     const char *note)
{
    const json_value *k, *last = json_last(msgs);
    json_value *copy = json_clone(last), *content = json_get(copy, "content"), *nb;

    if (!content || content->type != JSON_ARRAY) {
        json_value *arr = json_array();
        const char *text = content ? json_str(content, "") : "";
        if (*text) { /* empty text blocks are rejected by the API */
            json_value *tb = json_object();
            json_set(tb, "type", json_string("text"));
            json_set(tb, "text", json_string(text));
            json_push(arr, tb);
        }
        json_set(copy, "content", arr); /* frees the old string (text was copied) */
        content = arr;
    }
    if (p->cache_control && json_count(content))
        json_set(json_last(content), "cache_control", cache_ephemeral());
    nb = json_object();
    json_set(nb, "type", json_string("text"));
    json_set(nb, "text", json_string(note));
    json_push(content, nb);

    buf_puts(b, ",\"messages\":[");
    for (k = msgs->u.kids.head; k && k != last; k = k->next) {
        json_write(b, k);
        buf_putc(b, ',');
    }
    json_write(b, copy);
    buf_putc(b, ']');
    json_free(copy);
}

char *llm_build_request(const profile_t *p, const llm_request *req)
{
    buf_t b;
    json_value *last_tool = NULL, *last_block = NULL, *lastmsg;
    buf_init(&b);
    buf_puts(&b, "{\"model\":");
    json_write_string(&b, p->model, strlen(p->model));
    {
        int mt = req->max_tokens ? req->max_tokens : (p->max_tokens ? p->max_tokens : 8192);
        buf_printf(&b, ",\"max_tokens\":%d,\"stream\":true", mt);
        if (req->think == LLM_THINK_OFF)
            buf_puts(&b, ",\"thinking\":{\"type\":\"disabled\"}");
        else if (req->think == LLM_THINK_ON && mt > 2048) /* budget must stay below max_tokens */
            buf_printf(&b, ",\"thinking\":{\"type\":\"enabled\",\"budget_tokens\":%d}",
                       mt / 2 < 1024 ? 1024 : mt / 2);
        /* how hard to think: Ollama ignores budget_tokens and takes a level by name */
        if (p->effort[0] && req->think != LLM_THINK_OFF)
            buf_printf(&b, ",\"output_config\":{\"effort\":\"%s\"}", p->effort);
    }
    if (req->system && *req->system) {
        buf_puts(&b, ",\"system\":");
        if (p->cache_control) {
            json_value *arr = json_array(), *blk = json_object();
            json_set(blk, "type", json_string("text"));
            json_set(blk, "text", json_string(req->system));
            json_set(blk, "cache_control", cache_ephemeral());
            json_push(arr, blk);
            json_write(&b, arr);
            json_free(arr);
        } else {
            json_write_string(&b, req->system, strlen(req->system));
        }
    }
    if (req->tools && json_count(req->tools)) {
        if (p->cache_control) {
            last_tool = json_last(req->tools);
            json_set(last_tool, "cache_control", cache_ephemeral());
        }
        buf_puts(&b, ",\"tools\":");
        json_write(&b, req->tools);
        if (last_tool) json_remove(last_tool, "cache_control");
        if (req->no_tools) buf_puts(&b, ",\"tool_choice\":{\"type\":\"none\"}");
    }
    lastmsg = json_last(req->messages);
    if (req->tail_note && *req->tail_note && lastmsg &&
        strcmp(json_get_str(lastmsg, "role", ""), "user") == 0) {
        write_messages_with_note(&b, p, req->messages, req->tail_note);
        buf_putc(&b, '}');
        return buf_detach(&b);
    }
    if (p->cache_control && lastmsg) {
        json_value *content = json_get(lastmsg, "content");
        if (content && content->type == JSON_ARRAY) last_block = json_last(content);
        if (last_block) json_set(last_block, "cache_control", cache_ephemeral());
    }
    buf_puts(&b, ",\"messages\":");
    json_write(&b, req->messages);
    if (last_block) json_remove(last_block, "cache_control");
    buf_putc(&b, '}');
    return buf_detach(&b);
}

/* ---------------- transport ---------------- */

typedef struct {
    sse_parser sse;
    llm_stream *st;
    int is_sse;
    int decided;
    buf_t raw;          /* non-SSE body */
    http_response *resp;
} xfer_ctx;

static int sse_cb(void *ud, const char *event, const char *data, size_t len)
{
    xfer_ctx *x = (xfer_ctx *)ud;
    llm_stream_event(x->st, event, data, len);
    return x->st->looping;
}

static int body_cb(void *ud, const char *data, size_t n)
{
    xfer_ctx *x = (xfer_ctx *)ud;
    if (tc_interrupted || x->st->looping) return 1;
    if (!x->decided) {
        x->decided = 1;
        x->is_sse = 1;
        if (x->resp->content_type[0] == 0) {
            /* content type is filled after the request; sniff instead */
            size_t i = 0;
            while (i < n && (data[i] == ' ' || data[i] == '\n' || data[i] == '\r')) i++;
            if (i < n && data[i] == '{') x->is_sse = 0;
        }
    }
    if (x->is_sse) sse_feed(&x->sse, data, n);
    else buf_append(&x->raw, data, n);
    return 0;
}

static void error_from_body(llm_result *res, int status, const buf_t *body)
{
    char err[128];
    json_value *j = body->len ? json_parse(body->p, body->len, err, sizeof err) : NULL;
    const char *msg = NULL;
    if (j) {
        json_value *e = json_get(j, "error");
        if (e && e->type == JSON_OBJECT) msg = json_get_str(e, "message", NULL);
        else if (e && e->type == JSON_STRING) msg = e->u.str.s;
    }
    if (msg)
        snprintf(res->error, sizeof res->error, "HTTP %d: %s", status, msg);
    else
        snprintf(res->error, sizeof res->error, "HTTP %d: %.300s", status,
                 body->len ? body->p : "(empty response)");
    json_free(j);
}

static int retryable_status(int s)
{
    return s == 408 || s == 429 || s == 500 || s == 502 || s == 503 || s == 504 ||
           s == 529;
}

void llm_result_free(llm_result *r)
{
    json_free(r->content);
    r->content = NULL;
}

double llm_prefix_diff(const char *a, const char *b, char *out, size_t outlen, int *full)
{
    size_t i = 0, lb = strlen(b);
    const char *pm, *pt, *ps, *q;
    int idx = 0, total = 0;
    double pct;
    *full = 0;
    if (!a) {
        snprintf(out, outlen, "first request");
        return -1;
    }
    {   /* the options before the system prompt (max_tokens, thinking) are not a part of
           the prompt text: compare from the system prompt on, and say when they changed */
        const char *ha = strstr(a, ",\"system\":"), *hb = strstr(b, ",\"system\":");
        if (!ha) ha = strstr(a, ",\"messages\":");
        if (!hb) hb = strstr(b, ",\"messages\":");
        if (ha && hb && ((ha - a) != (hb - b) || memcmp(a, b, (size_t)(hb - b)))) {
            size_t hl = (size_t)(hb - b), al = strlen(ha);
            char *na = malloc(hl + al + 1), rest[160];
            const char *ta = strstr(a, ",\"thinking\":"), *tb = strstr(b, ",\"thinking\":");
            int think_changed;
            double r;
            if (ta && ta > ha) ta = NULL;
            if (tb && tb > hb) tb = NULL;
            think_changed = (!ta != !tb) || (ta && tb && strncmp(ta, tb, 28));
            if (!na) return 0;
            memcpy(na, b, hl);
            memcpy(na + hl, ha, al + 1);
            r = llm_prefix_diff(na, b, rest, sizeof rest, full);
            free(na);
            snprintf(out, outlen, "%s%s", think_changed ? "thinking switched; " : "", rest);
            return r;
        }
    }
    while (a[i] && a[i] == b[i]) i++;
    if (!a[i] && !b[i]) {
        snprintf(out, outlen, "identical to the previous request");
        return 100;
    }
    pct = lb ? (double)i * 100 / (double)lb : 0.0;
    if (strcmp(a + i, "]}") == 0) { /* the previous request is a prefix: pure append */
        int n = 0, depth = 0, instr = 0;
        const char *m = strstr(a, ",\"messages\":");
        for (q = m ? strchr(m, '[') : NULL; q && *++q;) {
            if (instr) {
                if (*q == '\\' && q[1]) q++;
                else if (*q == '"') instr = 0;
            } else if (*q == '"') instr = 1;
            else if (*q == '{' || *q == '[') { if (!depth++ && *q == '{') n++; }
            else if (*q == '}' || *q == ']') { if (!depth--) break; }
        }
        snprintf(out, outlen, "only new messages appended (from messages[%d])", n);
        return pct;
    }
    ps = strstr(b, ",\"system\":");
    pt = strstr(b, ",\"tools\":");
    pm = strstr(b, ",\"messages\":");
    if (pm && (q = strchr(pm, '[')) != NULL) {
        /* count the top-level objects of the messages array (string-aware) */
        int depth = 0, instr = 0;
        for (q++; *q; q++) {
            if (instr) {
                if (*q == '\\' && q[1]) q++;
                else if (*q == '"') instr = 0;
                continue;
            }
            if (*q == '"') instr = 1;
            else if (*q == '{' || *q == '[') {
                if (depth == 0 && *q == '{') {
                    total++;
                    if ((size_t)(q - b) <= i) idx = total - 1;
                }
                depth++;
            } else if (*q == '}' || *q == ']') {
                if (depth == 0) break;
                depth--;
            }
        }
    }
    if (ps && (size_t)(ps - b) > i) {
        snprintf(out, outlen, "differs in the request header (model/max_tokens/thinking)");
    } else if (pt && (size_t)(pt - b) > i) {
        snprintf(out, outlen, "SYSTEM PROMPT changed - full prefill");
        *full = 1;
    } else if (pm && (size_t)(pm - b) > i) {
        snprintf(out, outlen, "TOOLS changed - full prefill");
        *full = 1;
    } else {
        snprintf(out, outlen, "differs from messages[%d] of %d", idx, total);
    }
    return pct;
}

int llm_send(const profile_t *p, const llm_request *req, const llm_cb *cb, void *ud,
             llm_result *res, int timeout_ms)
{
    static char *prev_body;
    static char prev_profile[64];
    long long t0;
    char url[700], keyhdr[300], err[512];
    const char *headers[6];
    char *body;
    int attempt, rc = -1, nh = 0;

    memset(res, 0, sizeof *res);
    if (p->require_key && !p->api_key[0]) {
        snprintf(res->error, sizeof res->error,
                 "no API key for profile '%s' (set ANTHROPIC_API_KEY or %s.api_key "
                 "in ~/.tinycode/config)", p->name, p->name);
        return -1;
    }
    snprintf(url, sizeof url, "%s/v1/messages", p->base_url);
    headers[nh++] = "Content-Type: application/json";
    headers[nh++] = "Accept: text/event-stream";
    headers[nh++] = "anthropic-version: 2023-06-01";
    if (p->api_key[0]) {
        snprintf(keyhdr, sizeof keyhdr, "x-api-key: %s", p->api_key);
        headers[nh++] = keyhdr;
    }
    headers[nh] = NULL;
    body = llm_build_request(p, req);
    /* prompt-cache check: how much of this request equals the previous one */
    if (strcmp(prev_profile, p->name) != 0) {
        free(prev_body);
        prev_body = NULL;
    }
    res->prefix_pct = llm_prefix_diff(prev_body, body, res->prefix, sizeof res->prefix,
                                      &res->full_prefill);
    free(prev_body);
    prev_body = xstrdup(body);
    tc_strlcpy(prev_profile, p->name, sizeof prev_profile);

    for (attempt = 0; attempt < 5; attempt++) {
        http_response resp;
        xfer_ctx x;
        llm_stream st;
        long delay = 1000L << attempt;
        int retry = 0;

        memset(&x, 0, sizeof x);
        http_response_init(&resp);
        llm_stream_init(&st, cb, ud);
        sse_init(&x.sse, sse_cb, &x);
        buf_init(&x.raw);
        x.st = &st;
        x.resp = &resp;

        t0 = tc_now_ms();
        rc = http_request("POST", url, headers, body, strlen(body), body_cb, &x, &resp,
                          timeout_ms, err, sizeof err);
        res->total_ms = tc_now_ms() - t0;
        res->ttft_ms = st.t_first ? st.t_first - t0 : res->total_ms;
        if (rc == 0 && x.is_sse) sse_finish(&x.sse);
        res->http_status = resp.status;

        if (st.looping) {
            rc = LLM_ELOOP;
            snprintf(res->error, sizeof res->error, "model output was repeating itself");
            http_close_all(); /* stream was cut mid-response */
        } else if (rc == HTTP_EINTR || tc_interrupted) {
            rc = LLM_EINTR;
            snprintf(res->error, sizeof res->error, "interrupted");
        } else if (rc != 0) {
            snprintf(res->error, sizeof res->error, "%s", err);
            retry = !st.got_any;
            rc = -1;
        } else if (resp.status < 200 || resp.status >= 300) {
            error_from_body(res, resp.status, &resp.body);
            retry = retryable_status(resp.status);
            if (resp.retry_after[0]) {
                long ra = atol(resp.retry_after) * 1000;
                if (ra > 0 && ra <= 60000) delay = ra;
            }
            rc = -1;
        } else {
            if (!x.is_sse && x.raw.len) llm_stream_full(&st, x.raw.p, x.raw.len);
            if (st.error[0]) {
                snprintf(res->error, sizeof res->error, "%s", st.error);
                retry = !st.content || json_count(st.content) == 0 ?
                        (strstr(st.error_type, "overloaded") != NULL ||
                         strstr(st.error_type, "api_error") != NULL) : 0;
                rc = -1;
            } else if (!st.got_any) {
                snprintf(res->error, sizeof res->error, "empty response from server");
                retry = 1;
                rc = -1;
            } else {
                finish_block(&st);
                res->content = st.content;
                st.content = NULL;
                tc_strlcpy(res->stop_reason, st.stop_reason[0] ? st.stop_reason : "end_turn",
                           sizeof res->stop_reason);
                res->usage = st.usage;
                res->error[0] = 0;
                rc = 0;
            }
        }
        sse_free(&x.sse);
        buf_free(&x.raw);
        llm_stream_free(&st);
        http_response_free(&resp);
        if (rc == 0 || rc == LLM_EINTR || rc == LLM_ELOOP || !retry || attempt == 4) break;
        if (cb && cb->on_notice) {
            char note[1200];
            snprintf(note, sizeof note, "%s - retrying in %lds", res->error, delay / 1000);
            cb->on_notice(ud, note);
        }
        tc_sleep_ms(delay);
        if (tc_interrupted) {
            rc = LLM_EINTR;
            break;
        }
    }
    free(body);
    return rc;
}
