/* unit_tests.c - offline unit tests for tinycode modules */
#include "buf.h"
#include "compat.h"
#include "config.h"
#include "http.h"
#include "json.h"
#include "llm.h"
#include "perm.h"
#include "sse.h"
#include "skills.h"
#include "images.h"
#include "taskplan.h"
#include "agent.h"
#include "tools/tools.h"
#include "ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures = 0, checks = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
        }                                                                    \
    } while (0)

#define CHECK_STR(a, b)                                                      \
    do {                                                                     \
        const char *a_ = (a), *b_ = (b);                                     \
        checks++;                                                            \
        if (!a_ || !b_ || strcmp(a_, b_) != 0) {                             \
            failures++;                                                      \
            fprintf(stderr, "FAIL %s:%d: \"%s\" != \"%s\"\n", __FILE__,      \
                    __LINE__, a_ ? a_ : "(null)", b_ ? b_ : "(null)");       \
        }                                                                    \
    } while (0)

/* ---------------- buf ---------------- */

static void test_buf(void)
{
    buf_t b;
    int i;
    char *s;
    buf_init(&b);
    CHECK_STR(buf_str(&b), "");
    for (i = 0; i < 1000; i++) buf_printf(&b, "%d,", i);
    CHECK(b.len == strlen(b.p));
    CHECK(strncmp(b.p, "0,1,2,", 6) == 0);
    buf_reset(&b);
    buf_printf(&b, "%s", "x");
    buf_printf(&b, "%0500d", 7);
    CHECK(b.len == 501);
    buf_consume(&b, 500);
    CHECK_STR(b.p, "7");
    s = buf_detach(&b);
    CHECK_STR(s, "7");
    CHECK(b.p == NULL);
    free(s);
}

/* ---------------- json ---------------- */

static void test_json(void)
{
    char err[128];
    const char *src =
        "{\"a\":1,\"b\":[true,false,null],\"c\":\"x\\\"y\\n\\u00e9\\ud83d\\ude00\","
        "\"d\":{\"e\":-2.5e3},\"f\":[]}";
    json_value *v = json_parse(src, strlen(src), err, sizeof err), *c;
    char *out;
    CHECK(v != NULL);
    CHECK(json_get_num(v, "a", 0) == 1);
    CHECK(json_count(json_get(v, "b")) == 3);
    CHECK(json_at(json_get(v, "b"), 0)->u.b == 1);
    CHECK(json_at(json_get(v, "b"), 2)->type == JSON_NULL);
    CHECK_STR(json_get_str(v, "c", ""), "x\"y\n\xc3\xa9\xf0\x9f\x98\x80");
    CHECK(json_get_num(json_get(v, "d"), "e", 0) == -2500);
    out = json_to_string(v);
    CHECK_STR(out, "{\"a\":1,\"b\":[true,false,null],\"c\":\"x\\\"y\\n\xc3\xa9\xf0\x9f\x98\x80\","
                   "\"d\":{\"e\":-2500},\"f\":[]}");
    free(out);

    c = json_clone(v);
    json_set(c, "a", json_string("replaced"));
    json_remove(c, "d");
    CHECK_STR(json_get_str(c, "a", ""), "replaced");
    CHECK(json_get(c, "d") == NULL);
    CHECK(json_count(c) == 4);
    CHECK(json_get_num(v, "a", 0) == 1); /* original untouched */
    json_pop(json_get(c, "b"));
    CHECK(json_count(json_get(c, "b")) == 2);
    json_free(c);
    json_free(v);

    /* errors */
    CHECK(json_parse("{", 1, err, sizeof err) == NULL);
    CHECK(err[0] != 0);
    CHECK(json_parse("[1,]", 4, err, sizeof err) == NULL);
    CHECK(json_parse("{\"a\" 1}", 7, err, sizeof err) == NULL);
    CHECK(json_parse("\"abc", 4, err, sizeof err) == NULL);
    CHECK(json_parse("tru", 3, err, sizeof err) == NULL);
    CHECK(json_parse("1 2", 3, err, sizeof err) == NULL);
    CHECK(json_parse("\"a\x01\"", 4, err, sizeof err) == NULL);

    /* numbers */
    v = json_parse("[0.5,1e2,-0,123456789012]", 25, err, sizeof err);
    CHECK(v != NULL);
    out = json_to_string(v);
    CHECK_STR(out, "[0.5,100,-0,123456789012]");
    free(out);
    json_free(v);

    /* escaping control chars and invalid utf-8 */
    {
        buf_t b;
        buf_init(&b);
        json_write_string(&b, "a\x01\tb\xff\xc3", 6);
        CHECK_STR(b.p, "\"a\\u0001\\tb\xef\xbf\xbd\xef\xbf\xbd\"");
        buf_free(&b);
    }
    {
        size_t n;
        char *s = utf8_sanitize("ok\xe2\x82\xac\xed\xa0\x80!", 10, &n);
        CHECK_STR(s, "ok\xe2\x82\xac\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd!");
        free(s);
    }
    /* deep nesting is rejected, not a crash */
    {
        char deep[2000];
        memset(deep, '[', sizeof deep);
        CHECK(json_parse(deep, sizeof deep, err, sizeof err) == NULL);
    }
}

/* ---------------- sse ---------------- */

typedef struct {
    buf_t log;
    int n;
} sse_rec;

static int sse_rec_cb(void *ud, const char *event, const char *data, size_t len)
{
    sse_rec *r = (sse_rec *)ud;
    buf_printf(&r->log, "[%s|%.*s]", event, (int)len, data);
    r->n++;
    return 0;
}

static void test_sse(void)
{
    const char *stream =
        ": comment\r\n"
        "event: a\r\ndata: one\r\n\r\n"
        "data: x\ndata:y\n\n"
        "event: b\ndata: {\"k\": 1}\n\n"
        "event: tail\ndata: last";
    size_t i, len = strlen(stream);
    sse_parser p;
    sse_rec r;

    /* byte-by-byte */
    buf_init(&r.log);
    r.n = 0;
    sse_init(&p, sse_rec_cb, &r);
    for (i = 0; i < len; i++) sse_feed(&p, stream + i, 1);
    sse_finish(&p);
    CHECK_STR(r.log.p, "[a|one][message|x\ny][b|{\"k\": 1}][tail|last]");
    CHECK(r.n == 4);
    sse_free(&p);
    buf_free(&r.log);

    /* all at once */
    buf_init(&r.log);
    r.n = 0;
    sse_init(&p, sse_rec_cb, &r);
    sse_feed(&p, stream, len);
    sse_finish(&p);
    CHECK(r.n == 4);
    sse_free(&p);
    buf_free(&r.log);
}

/* ---------------- http ---------------- */

static int collect(void *ud, const char *d, size_t n)
{
    buf_append((buf_t *)ud, d, n);
    return 0;
}

static int feed_all(http_parser *p, const char *s, size_t step)
{
    size_t len = strlen(s), i;
    for (i = 0; i < len; i += step) {
        size_t n = len - i < step ? len - i : step;
        if (http_parser_feed(p, s + i, n)) return -1;
    }
    return 0;
}

static void test_http_parser(void)
{
    http_parser p;
    buf_t body;
    size_t step;
    const char *chunked =
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Transfer-Encoding: chunked\r\n\r\n"
        "5\r\nhello\r\n7;ext=1\r\n, world\r\n0\r\nX-Trailer: 1\r\n\r\n";

    for (step = 1; step <= 7; step += 3) {
        buf_init(&body);
        http_parser_init(&p, 0, collect, &body);
        CHECK(feed_all(&p, chunked, step) == 0);
        CHECK(p.done);
        CHECK(p.status == 200);
        CHECK_STR(p.content_type, "text/event-stream");
        CHECK_STR(body.p, "hello, world");
        http_parser_free(&p);
        buf_free(&body);
    }

    buf_init(&body);
    http_parser_init(&p, 0, collect, &body);
    CHECK(feed_all(&p, "HTTP/1.1 429 Too Many\r\ncontent-length: 4\r\nRetry-After: 3\r\n"
                       "Connection: close\r\n\r\nslowEXTRA", 5) == 0);
    CHECK(p.done && p.status == 429 && p.conn_close);
    CHECK_STR(p.retry_after, "3");
    CHECK_STR(body.p, "slow");
    http_parser_free(&p);
    buf_free(&body);

    /* body until EOF (HTTP/1.0) */
    buf_init(&body);
    http_parser_init(&p, 0, collect, &body);
    CHECK(feed_all(&p, "HTTP/1.0 200 OK\r\n\r\nabc", 2) == 0);
    CHECK(!p.done);
    CHECK(http_parser_eof(&p) == 0);
    CHECK(p.done);
    CHECK_STR(body.p, "abc");
    http_parser_free(&p);
    buf_free(&body);

    /* 204 and 100-continue */
    buf_init(&body);
    http_parser_init(&p, 0, collect, &body);
    CHECK(feed_all(&p, "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 204 No Content\r\n\r\n", 4) == 0);
    CHECK(p.done && p.status == 204);
    http_parser_free(&p);
    buf_free(&body);

    /* truncated body is an error at EOF */
    http_parser_init(&p, 0, NULL, NULL);
    feed_all(&p, "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nabc", 100);
    CHECK(http_parser_eof(&p) != 0);
    http_parser_free(&p);

    /* garbage */
    http_parser_init(&p, 0, NULL, NULL);
    CHECK(feed_all(&p, "SSH-2.0-OpenSSH\r\n", 100) != 0);
    http_parser_free(&p);
}

static void test_url(void)
{
    http_url u;
    CHECK(http_parse_url("https://api.anthropic.com/v1/messages", &u) == 0);
    CHECK(u.https && u.port == 443);
    CHECK_STR(u.host, "api.anthropic.com");
    CHECK_STR(u.path, "/v1/messages");
    CHECK(http_parse_url("http://192.168.1.5:11434", &u) == 0);
    CHECK(!u.https && u.port == 11434);
    CHECK_STR(u.host, "192.168.1.5");
    CHECK_STR(u.path, "/");
    CHECK(http_parse_url("http://[::1]:8080/x?y=1", &u) == 0);
    CHECK_STR(u.host, "::1");
    CHECK(u.port == 8080);
    CHECK_STR(u.path, "/x?y=1");
    CHECK(http_parse_url("ftp://x", &u) != 0);
    CHECK(http_parse_url("http://:80/", &u) != 0);
    CHECK(http_parse_url("http://h:99999/", &u) != 0);
}

/* ---------------- llm stream ---------------- */

typedef struct {
    buf_t text, thinking;
    int blocks;
} llm_rec;

static void r_text(void *ud, const char *s, size_t n) { buf_append(&((llm_rec *)ud)->text, s, n); }
static void r_think(void *ud, const char *s, size_t n) { buf_append(&((llm_rec *)ud)->thinking, s, n); }
static void r_block(void *ud, const json_value *b) { (void)b; ((llm_rec *)ud)->blocks++; }

static int to_llm(void *ud, const char *event, const char *data, size_t len)
{
    return llm_stream_event((llm_stream *)ud, event, data, len);
}

static void run_stream(llm_stream *st, const char *sse_text)
{
    sse_parser p;
    size_t i, n = strlen(sse_text);
    sse_init(&p, to_llm, st);
    for (i = 0; i < n; i += 13) sse_feed(&p, sse_text + i, n - i < 13 ? n - i : 13);
    sse_finish(&p);
    sse_free(&p);
}

static void test_llm_stream(void)
{
    static const llm_cb cb = {r_text, r_think, r_block, NULL};
    const char *anth =
        "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"usage\":"
        "{\"input_tokens\":10,\"cache_read_input_tokens\":5,\"output_tokens\":1}}}\n\n"
        "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,"
        "\"content_block\":{\"type\":\"thinking\",\"thinking\":\"\"}}\n\n"
        "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,"
        "\"delta\":{\"type\":\"thinking_delta\",\"thinking\":\"hmm\"}}\n\n"
        "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,"
        "\"delta\":{\"type\":\"signature_delta\",\"signature\":\"SIG\"}}\n\n"
        "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
        "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":1,"
        "\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
        "event: ping\ndata: {\"type\":\"ping\"}\n\n"
        "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":1,"
        "\"delta\":{\"type\":\"text_delta\",\"text\":\"Hel\"}}\n\n"
        "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":1,"
        "\"delta\":{\"type\":\"text_delta\",\"text\":\"lo \\u00e9\"}}\n\n"
        "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":1}\n\n"
        "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":2,"
        "\"content_block\":{\"type\":\"tool_use\",\"id\":\"tu_1\",\"name\":\"bash\",\"input\":{}}}\n\n"
        "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":2,"
        "\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"comm\"}}\n\n"
        "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":2,"
        "\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"and\\\": \\\"ls\\\"}\"}}\n\n"
        "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":2}\n\n"
        "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":"
        "\"tool_use\"},\"usage\":{\"output_tokens\":42}}\n\n"
        "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
    llm_stream st;
    llm_rec r;
    json_value *b;

    memset(&r, 0, sizeof r);
    buf_init(&r.text);
    buf_init(&r.thinking);
    llm_stream_init(&st, &cb, &r);
    run_stream(&st, anth);
    CHECK(st.finished);
    CHECK_STR(st.stop_reason, "tool_use");
    CHECK(st.usage.input == 10 && st.usage.cache_read == 5 && st.usage.output == 42);
    CHECK_STR(r.text.p, "Hello \xc3\xa9");
    CHECK_STR(r.thinking.p, "hmm");
    CHECK(r.blocks == 3);
    CHECK(json_count(st.content) == 3);
    b = json_at(st.content, 0);
    CHECK_STR(json_get_str(b, "type", ""), "thinking");
    CHECK_STR(json_get_str(b, "signature", ""), "SIG");
    b = json_at(st.content, 1);
    CHECK_STR(json_get_str(b, "text", ""), "Hello \xc3\xa9");
    b = json_at(st.content, 2);
    CHECK_STR(json_get_str(b, "id", ""), "tu_1");
    CHECK_STR(json_get_str(json_get(b, "input"), "command", ""), "ls");
    llm_stream_free(&st);
    buf_free(&r.text);
    buf_free(&r.thinking);

    /* Ollama style: thinking without signature is dropped; empty text dropped */
    {
        const char *oll =
            "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,"
            "\"content_block\":{\"type\":\"thinking\",\"thinking\":\"\"}}\n\n"
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,"
            "\"delta\":{\"type\":\"thinking_delta\",\"thinking\":\"I will\"}}\n\n"
            "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
            "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":1,"
            "\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
            "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":1}\n\n"
            "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":2,"
            "\"content_block\":{\"type\":\"tool_use\",\"id\":\"call_x\",\"name\":\"read_file\","
            "\"input\":{}}}\n\n"
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":2,"
            "\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"path\\\":\\\"a.c\\\"}\"}}\n\n"
            "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":2}\n\n"
            "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":"
            "\"tool_use\"}}\n\n";
        memset(&r, 0, sizeof r);
        llm_stream_init(&st, &cb, &r);
        run_stream(&st, oll);
        CHECK(json_count(st.content) == 1);
        CHECK_STR(json_get_str(json_get(json_at(st.content, 0), "input"), "path", ""), "a.c");
        llm_stream_free(&st);
        buf_free(&r.text);
        buf_free(&r.thinking);
    }

    /* tool_use cut off mid-JSON is flagged */
    llm_stream_init(&st, NULL, NULL);
    run_stream(&st,
        "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,"
        "\"content_block\":{\"type\":\"tool_use\",\"id\":\"t\",\"name\":\"write_file\",\"input\":{}}}\n\n"
        "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,"
        "\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"path\\\":\\\"a.js\\\",\\\"content\\\":\\\"var x\"}}\n\n"
        "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
        "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"max_tokens\"}}\n\n");
    CHECK(json_count(st.content) == 1);
    CHECK(json_get(json_at(st.content, 0), "__truncated") != NULL);
    CHECK_STR(st.stop_reason, "max_tokens");
    llm_stream_free(&st);

    /* error event */
    llm_stream_init(&st, NULL, NULL);
    run_stream(&st, "event: error\ndata: {\"type\":\"error\",\"error\":{\"type\":"
                    "\"overloaded_error\",\"message\":\"Overloaded\"}}\n\n");
    CHECK_STR(st.error, "overloaded_error: Overloaded");
    llm_stream_free(&st);

    /* non-streaming JSON response */
    llm_stream_init(&st, NULL, NULL);
    {
        const char *full = "{\"type\":\"message\",\"content\":[{\"type\":\"text\",\"text\":\"hi\"}],"
                           "\"stop_reason\":\"end_turn\",\"usage\":{\"input_tokens\":3,"
                           "\"output_tokens\":4}}";
        CHECK(llm_stream_full(&st, full, strlen(full)) == 0);
        CHECK(json_count(st.content) == 1);
        CHECK(st.usage.output == 4);
    }
    llm_stream_free(&st);
}

static void test_loop_detect(void)
{
    buf_t b;
    int i;
    const char *para = "Hmm, I am in plan mode and the user said yes, so I should call "
                       "exit_plan_mode now. But wait, I am already in plan mode. ";
    buf_init(&b);
    for (i = 0; i < 3; i++) buf_puts(&b, para);
    CHECK(!llm_is_looping(b.p, b.len)); /* short */
    for (i = 0; i < 20; i++) buf_puts(&b, para);
    CHECK(llm_is_looping(b.p, b.len));
    buf_reset(&b);
    for (i = 0; i < 200; i++) buf_printf(&b, "Line %d of a long but varied explanation. ", i);
    CHECK(!llm_is_looping(b.p, b.len));
    buf_free(&b);

    /* the stream state machine flags it and stops */
    {
        llm_stream st;
        buf_t ev;
        llm_stream_init(&st, NULL, NULL);
        {
            const char *start = "{\"type\":\"content_block_start\",\"index\":0,"
                                "\"content_block\":{\"type\":\"thinking\",\"thinking\":\"\"}}";
            llm_stream_event(&st, "", start, strlen(start));
        }
        buf_init(&ev);
        for (i = 0; i < 40 && !st.looping; i++) {
            buf_reset(&ev);
            buf_puts(&ev, "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":"
                          "{\"type\":\"thinking_delta\",\"thinking\":");
            json_write_string(&ev, para, strlen(para));
            buf_puts(&ev, "}}");
            llm_stream_event(&st, "", ev.p, ev.len);
        }
        CHECK(st.looping);
        CHECK(i < 40);
        buf_free(&ev);
        llm_stream_free(&st);
    }
}

static void test_llm_request(void)
{
    config_t cfg;
    profile_t *p;
    llm_request req;
    json_value *msgs, *tools, *parsed, *m;
    char *body, err[128], *before, *after;
    const char *src = "[{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"hi\"}]}]";

    config_defaults(&cfg);
    p = config_profile(&cfg, "anthropic");
    msgs = json_parse(src, strlen(src), err, sizeof err);
    tools = tools_json(1);
    memset(&req, 0, sizeof req);
    req.system = "SYS";
    req.tools = tools;
    req.messages = msgs;
    before = json_to_string(msgs);
    body = llm_build_request(p, &req);
    after = json_to_string(msgs);
    CHECK_STR(before, after); /* annotations removed again */
    parsed = json_parse(body, strlen(body), err, sizeof err);
    CHECK(parsed != NULL);
    CHECK_STR(json_get_str(parsed, "model", ""), "claude-sonnet-5-5");
    CHECK(json_get_bool(parsed, "stream", 0) == 1);
    CHECK(json_get(json_at(json_get(parsed, "system"), 0), "cache_control") != NULL);
    CHECK(json_get(json_last(json_get(parsed, "tools")), "cache_control") != NULL);
    CHECK(json_get(json_at(json_get(parsed, "tools"), 0), "cache_control") == NULL);
    CHECK_STR(json_get_str(json_last(json_get(parsed, "tools")), "name", ""), GOAL_TOOL_NAME);
    m = json_at(json_get(parsed, "messages"), 0);
    CHECK(json_get(json_at(json_get(m, "content"), 0), "cache_control") != NULL);
    json_free(parsed);
    free(body);

    /* ollama profile: plain string system, no cache_control anywhere */
    p = config_profile(&cfg, "ollama");
    body = llm_build_request(p, &req);
    CHECK(strstr(body, "cache_control") == NULL);
    CHECK(strstr(body, "\"system\":\"SYS\"") != NULL);
    free(body);
    free(before);
    free(after);
    json_free(msgs);
    json_free(tools);
}

/* ---------------- config ---------------- */

static void test_config(void)
{
    config_t c;
    char err[256], path[] = "/tmp/tc_cfg_XXXXXX";
    int fd;
    const char *text =
        "# comment\nprofile = ollama\nmode=auto\nollama.base_url = http://10.0.0.2:11434/\n"
        "ollama.model=qwen\nlocal.base_url=http://127.0.0.1:8080\nlocal.model=m\n"
        "max_turns=7\n";
    config_defaults(&c);
    fd = mkstemp(path);
    CHECK(fd >= 0);
    CHECK(write(fd, text, strlen(text)) == (ssize_t)strlen(text));
    close(fd);
    CHECK(config_load(&c, path, err, sizeof err) == 0);
    CHECK_STR(c.active, "ollama");
    CHECK_STR(c.mode, "auto");
    CHECK(c.max_turns == 7);
    CHECK_STR(config_profile(&c, "ollama")->base_url, "http://10.0.0.2:11434");
    CHECK_STR(config_profile(&c, "ollama")->model, "qwen");
    CHECK(config_profile(&c, "local") != NULL);
    CHECK_STR(config_active(&c)->name, "ollama");
    CHECK(config_set(&c, "bogus", "1") != 0);
    CHECK(config_set(&c, "mode", "yolo") != 0);
    unlink(path);
    CHECK(config_load(&c, "/nonexistent/tinycode.cfg", err, sizeof err) == 1);

    /* bad line */
    fd = mkstemp(path);
    CHECK(write(fd, "nonsense\n", 9) == 9);
    close(fd);
    CHECK(config_load(&c, path, err, sizeof err) == -1);
    CHECK(strstr(err, "expected key=value") != NULL);
    unlink(path);
}

/* ---------------- tools ---------------- */

static json_value *J(const char *s)
{
    char err[128];
    json_value *v = json_parse(s, strlen(s), err, sizeof err);
    if (!v) {
        fprintf(stderr, "bad test json: %s (%s)\n", s, err);
        abort();
    }
    return v;
}

static int run(int (*fn)(const json_value *, buf_t *), const char *in, buf_t *out)
{
    json_value *v = J(in);
    int rc;
    buf_reset(out);
    rc = fn(v, out);
    json_free(v);
    return rc;
}

static void test_glob_match(void)
{
    CHECK(glob_match("*.c", "main.c"));
    CHECK(!glob_match("*.c", "src/main.c"));
    CHECK(glob_match("**/*.c", "main.c"));
    CHECK(glob_match("**/*.c", "src/tools/x.c"));
    CHECK(glob_match("src/**", "src/a/b"));
    CHECK(glob_match("src/**/x.h", "src/x.h"));
    CHECK(glob_match("src/**/x.h", "src/a/b/x.h"));
    CHECK(!glob_match("src/**/x.h", "lib/x.h"));
    CHECK(glob_match("?.txt", "a.txt"));
    CHECK(!glob_match("?.txt", "ab.txt"));
    CHECK(glob_match("[a-c]*.md", "beta.md"));
    CHECK(!glob_match("[!a-c]*.md", "beta.md"));
    CHECK(glob_match("file[", "file["));
    CHECK(glob_match("a\\*b", "a*b"));
    CHECK(!glob_match("a\\*b", "axb"));
}

static void test_tools(void)
{
    char dir[] = "/tmp/tc_tools_XXXXXX", oldcwd[2048];
    buf_t out;
    int rc;

    CHECK(mkdtemp(dir) != NULL);
    CHECK(getcwd(oldcwd, sizeof oldcwd) != NULL);
    CHECK(chdir(dir) == 0);
    buf_init(&out);

    /* write + read */
    rc = run(tool_write_file, "{\"path\":\"sub/dir/a.txt\",\"content\":\"one\\ntwo\\nthree\\n\"}", &out);
    CHECK(rc == 0);
    CHECK(strstr(out.p, "Created") != NULL);
    rc = run(tool_read_file, "{\"path\":\"sub/dir/a.txt\"}", &out);
    CHECK(rc == 0);
    CHECK_STR(out.p, "     1\tone\n     2\ttwo\n     3\tthree\n");
    rc = run(tool_read_file, "{\"path\":\"sub/dir/a.txt\",\"offset\":2,\"limit\":1}", &out);
    CHECK(rc == 0);
    CHECK(strstr(out.p, "     2\ttwo\n") != NULL);
    CHECK(strstr(out.p, "1 more lines") != NULL);
    CHECK(run(tool_read_file, "{\"path\":\"missing.txt\"}", &out) != 0);
    CHECK(run(tool_read_file, "{\"path\":\"sub\"}", &out) != 0);
    CHECK(run(tool_read_file, "{}", &out) != 0);
    CHECK(strstr(out.p, "missing required") != NULL);

    /* binary detection */
    CHECK(tc_write_file("bin.dat", "ab\0cd", 5) == 0);
    CHECK(run(tool_read_file, "{\"path\":\"bin.dat\"}", &out) != 0);
    CHECK(strstr(out.p, "binary") != NULL);

    /* append */
    CHECK(run(tool_write_file, "{\"path\":\"big.txt\",\"content\":\"part1\\n\"}", &out) == 0);
    CHECK(run(tool_write_file, "{\"path\":\"big.txt\",\"content\":\"part2\\n\",\"append\":true}", &out) == 0);
    CHECK(strstr(out.p, "now 12 bytes") != NULL);
    {
        char *d = tc_read_file("big.txt", NULL);
        CHECK_STR(d, "part1\npart2\n");
        free(d);
    }

    /* edit */
    rc = run(tool_edit_file, "{\"path\":\"sub/dir/a.txt\",\"old_string\":\"two\",\"new_string\":\"TWO\"}", &out);
    CHECK(rc == 0);
    {
        char *d = tc_read_file("sub/dir/a.txt", NULL);
        CHECK_STR(d, "one\nTWO\nthree\n");
        free(d);
    }
    CHECK(run(tool_edit_file, "{\"path\":\"sub/dir/a.txt\",\"old_string\":\"nope\",\"new_string\":\"x\"}", &out) != 0);
    CHECK(strstr(out.p, "not found") != NULL);
    CHECK(tc_write_file("dup.txt", "x y x y x", 9) == 0);
    CHECK(run(tool_edit_file, "{\"path\":\"dup.txt\",\"old_string\":\"x\",\"new_string\":\"z\"}", &out) != 0);
    CHECK(strstr(out.p, "occurs 3 times") != NULL);
    CHECK(run(tool_edit_file, "{\"path\":\"dup.txt\",\"old_string\":\"x\",\"new_string\":\"zz\",\"replace_all\":true}", &out) == 0);
    {
        char *d = tc_read_file("dup.txt", NULL);
        CHECK_STR(d, "zz y zz y zz");
        free(d);
    }
    CHECK(run(tool_edit_file, "{\"path\":\"dup.txt\",\"old_string\":\"\",\"new_string\":\"q\"}", &out) != 0);

    /* list_dir */
    CHECK(run(tool_list_dir, "{}", &out) == 0);
    CHECK_STR(out.p, "big.txt\nbin.dat\ndup.txt\nsub/\n");

    /* glob */
    CHECK(tc_write_file("sub/b.c", "int main(void) { return 0; }\n", 29) == 0);
    CHECK(tc_write_file("sub/dir/c.c", "/* TODO: fix */\nint x;\n", 23) == 0);
    CHECK(run(tool_glob, "{\"pattern\":\"**/*.c\"}", &out) == 0);
    CHECK_STR(out.p, "sub/b.c\nsub/dir/c.c\n");
    CHECK(run(tool_glob, "{\"pattern\":\"*.c\",\"path\":\"sub\"}", &out) == 0);
    CHECK_STR(out.p, "sub/b.c\n");
    CHECK(run(tool_glob, "{\"pattern\":\"*.zzz\"}", &out) == 0);
    CHECK(strstr(out.p, "No files") != NULL);

    /* grep */
    CHECK(run(tool_grep, "{\"pattern\":\"TODO|main\"}", &out) == 0);
    CHECK(strstr(out.p, "sub/b.c:1:int main") != NULL);
    CHECK(strstr(out.p, "sub/dir/c.c:1:/* TODO: fix */") != NULL);
    CHECK(strstr(out.p, "bin.dat") == NULL);
    CHECK(run(tool_grep, "{\"pattern\":\"todo\",\"ignore_case\":true,\"include\":\"*.c\"}", &out) == 0);
    CHECK(strstr(out.p, "c.c:1:") != NULL);
    CHECK(run(tool_grep, "{\"pattern\":\"int x\",\"path\":\"sub/dir/c.c\"}", &out) == 0);
    CHECK(strstr(out.p, "sub/dir/c.c:2:int x;") != NULL);
    CHECK(run(tool_grep, "{\"pattern\":\"(\"}", &out) != 0);
    CHECK(run(tool_grep, "{\"pattern\":\"zzzz\"}", &out) == 0);
    CHECK(strstr(out.p, "No matches") != NULL);

    /* bash */
    CHECK(run(tool_bash, "{\"command\":\"echo hello; echo err 1>&2\"}", &out) == 0);
    CHECK(strstr(out.p, "hello\n") != NULL);
    CHECK(strstr(out.p, "err\n") != NULL);
    CHECK(strstr(out.p, "[exit code 0]") != NULL);
    CHECK(run(tool_bash, "{\"command\":\"exit 3\"}", &out) != 0);
    CHECK(strstr(out.p, "[exit code 3]") != NULL);
    {
        long long t0 = tc_now_ms();
        CHECK(run(tool_bash, "{\"command\":\"sleep 30\",\"timeout\":1}", &out) != 0);
        CHECK(strstr(out.p, "timed out") != NULL);
        CHECK(tc_now_ms() - t0 < 5000);
    }
    CHECK(run(tool_bash, "{\"command\":\"yes | head -c 100000\"}", &out) == 0);
    CHECK(strstr(out.p, "truncated") != NULL);
    CHECK(out.len < 31000);
    CHECK(run(tool_bash, "{\"command\":\"pwd\"}", &out) == 0);
    CHECK(strstr(out.p, strrchr(dir, '/') + 1) != NULL);

    /* truncate helper */
    {
        buf_t b;
        int i;
        buf_init(&b);
        for (i = 0; i < 1000; i++) buf_puts(&b, "0123456789");
        tool_truncate(&b, 300);
        CHECK(b.len < 400);
        CHECK(strncmp(b.p, "0123456789", 10) == 0);
        CHECK(strstr(b.p, "bytes truncated") != NULL);
        buf_free(&b);
    }

    /* summary */
    {
        json_value *in = J("{\"command\":\"make test\\nmore\"}");
        buf_t s;
        buf_init(&s);
        tool_summary("bash", in, &s);
        CHECK_STR(s.p, "bash(make test...)");
        buf_free(&s);
        json_free(in);
    }

    buf_free(&out);
    CHECK(chdir(oldcwd) == 0);
    {
        char cmd[256];
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
        CHECK(system(cmd) == 0);
    }
}

/* ---------------- permissions ---------------- */

static const char *scripted_answer = "n";
static char *scripted_rl(const char *prompt)
{
    (void)prompt;
    return xstrdup(scripted_answer);
}

static void test_perm(void)
{
    perm_t p;
    char reason[512];
    json_value *in = J("{\"command\":\"rm -rf /tmp/x\"}");

    perm_init(&p, 0, 0, NULL);
    CHECK(perm_check(&p, "read_file", 1, in, reason, sizeof reason) == 1);
    CHECK(perm_check(&p, "bash", 0, in, reason, sizeof reason) == 0);
    CHECK(strstr(reason, "non-interactively") != NULL);

    perm_init(&p, 1, 0, NULL);
    CHECK(perm_check(&p, "bash", 0, in, reason, sizeof reason) == 1);

    perm_init(&p, 0, 1, scripted_rl);
    scripted_answer = "n";
    CHECK(perm_check(&p, "bash", 0, in, reason, sizeof reason) == 0);
    CHECK(strstr(reason, "denied") != NULL);
    scripted_answer = "y";
    CHECK(perm_check(&p, "bash", 0, in, reason, sizeof reason) == 1);
    scripted_answer = "a";
    CHECK(perm_check(&p, "bash", 0, in, reason, sizeof reason) == 1);
    scripted_answer = "n";
    CHECK(perm_check(&p, "bash", 0, in, reason, sizeof reason) == 1); /* always */
    CHECK(perm_check(&p, "write_file", 0, in, reason, sizeof reason) == 0);
    json_free(in);
}

static void test_plan_filename(void)
{
    char out[128];
    plan_filename("add-user-login.md", out, sizeof out);
    CHECK_STR(out, "add-user-login.md");
    plan_filename("Add User Login!", out, sizeof out);
    CHECK_STR(out, "add-user-login.md");
    plan_filename("../../etc/passwd", out, sizeof out);
    CHECK_STR(out, "passwd.md");
    plan_filename("refactor http.c", out, sizeof out);
    CHECK_STR(out, "refactor-http-c.md");
    plan_filename("", out, sizeof out);
    CHECK(strncmp(out, "plan-", 5) == 0 && strstr(out, ".md") != NULL);
    plan_filename("***", out, sizeof out);
    CHECK(strncmp(out, "plan-", 5) == 0);
}

static void test_skills(void)
{
    char dir[] = "/tmp/tc_skills_XXXXXX", path[256], name[64], desc[512];
    const char *body;
    buf_t out;
    json_value *in;
    CHECK(mkdtemp(dir) != NULL);

    body = skills_parse("---\nname: deploy\ndescription: \"Ship it\"\n---\n\nStep 1\n",
                        name, sizeof name, desc, sizeof desc);
    CHECK_STR(name, "deploy");
    CHECK_STR(desc, "Ship it");
    CHECK_STR(body, "Step 1\n");
    body = skills_parse("no header", name, sizeof name, desc, sizeof desc);
    CHECK_STR(body, "no header");
    CHECK(name[0] == 0);

    snprintf(path, sizeof path, "%s/greet/SKILL.md", dir);
    tc_mkdirs_for(path);
    {
        const char *sk = "---\nname: greet\ndescription: Says hello\n---\nSay HELLO-SKILL.\n";
        CHECK(tc_write_file(path, sk, strlen(sk)) == 0);
    }
    snprintf(path, sizeof path, "%s/plain/SKILL.md", dir);
    tc_mkdirs_for(path);
    CHECK(tc_write_file(path, "Just text.\n", 11) == 0);
    snprintf(path, sizeof path, "%s/empty", dir);
    tc_mkdirs_for(path);
    tc_mkdirs_for(strcat(path, "/x"));

    skills_clear();
    CHECK(skills_scan_dir(dir, 0) == 2);
    CHECK(skills_find("greet") != NULL);
    CHECK_STR(skills_find("greet")->description, "Says hello");
    CHECK(skills_find("plain") != NULL); /* name from directory */
    CHECK_STR(skills_find("plain")->description, "(no description)");

    buf_init(&out);
    in = json_parse("{\"name\":\"greet\"}", 16, desc, sizeof desc);
    CHECK(tool_skill(in, &out) == 0);
    CHECK(strstr(out.p, "Say HELLO-SKILL.") != NULL);
    CHECK(strstr(out.p, "---") == NULL);
    CHECK(strstr(out.p, "Skill directory:") != NULL);
    json_free(in);
    buf_reset(&out);
    in = json_parse("{\"name\":\"nope\"}", 15, desc, sizeof desc);
    CHECK(tool_skill(in, &out) != 0);
    CHECK(strstr(out.p, "greet") != NULL);
    json_free(in);
    buf_free(&out);
    skills_clear();

    /* tools_json flags */
    {
        json_value *t = tools_json(TOOLS_READONLY | TOOLS_PLAN | TOOLS_SKILL);
        char *s = json_to_string(t);
        CHECK(strstr(s, "\"read_file\"") != NULL);
        CHECK(strstr(s, "\"write_file\"") == NULL);
        CHECK(strstr(s, "\"bash\"") == NULL);
        CHECK(strstr(s, "\"create_plan\"") != NULL);
        CHECK(strstr(s, "\"update_step\"") == NULL);
        CHECK(strstr(s, "\"skill\"") != NULL);
        free(s);
        json_free(t);
    }
    snprintf(path, sizeof path, "rm -rf '%s'", dir);
    CHECK(system(path) == 0);
}

static void test_images(void)
{
    buf_t b, notes;
    char dir[] = "/tmp/tc_img_XXXXXX", path[512], text[1200], info[128], err[256];
    static const unsigned char png[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 1, 2, 3};
    json_value *blocks, *blk;
    const char *cases[][2] = {{"", ""}, {"f", "Zg=="}, {"fo", "Zm8="}, {"foo", "Zm9v"},
                              {"foobar", "Zm9vYmFy"}};
    int i;

    for (i = 0; i < 5; i++) {
        buf_init(&b);
        base64_encode(&b, (const unsigned char *)cases[i][0], strlen(cases[i][0]));
        CHECK_STR(buf_str(&b), cases[i][1]);
        buf_free(&b);
    }
    CHECK_STR(image_mime(png, sizeof png), "image/png");
    CHECK_STR(image_mime((const unsigned char *)"\xff\xd8\xff\xe0", 4), "image/jpeg");
    CHECK_STR(image_mime((const unsigned char *)"GIF89a..", 8), "image/gif");
    CHECK_STR(image_mime((const unsigned char *)"RIFF\0\0\0\0WEBPVP8 ", 16), "image/webp");
    CHECK(image_mime((const unsigned char *)"hello", 5) == NULL);
    CHECK(image_has_ext("a/B.PNG") && image_has_ext("x.jpeg") && !image_has_ext("x.c"));

    CHECK(mkdtemp(dir) != NULL);
    snprintf(path, sizeof path, "%s/my shot.png", dir);
    CHECK(tc_write_file(path, (const char *)png, sizeof png) == 0);
    snprintf(path, sizeof path, "%s/a.png", dir);
    CHECK(tc_write_file(path, (const char *)png, sizeof png) == 0);
    snprintf(path, sizeof path, "%s/fake.png", dir);
    CHECK(tc_write_file(path, "not an image", 12) == 0);

    blk = image_block_load(path, info, sizeof info, err, sizeof err);
    CHECK(blk == NULL);
    CHECK(strstr(err, "not a PNG") != NULL);
    snprintf(path, sizeof path, "%s/a.png", dir);
    blk = image_block_load(path, info, sizeof info, err, sizeof err);
    CHECK(blk != NULL);
    CHECK_STR(json_get_str(json_get(blk, "source"), "media_type", ""), "image/png");
    CHECK_STR(json_get_str(json_get(blk, "source"), "data", ""), "iVBORw0KGgoBAgM=");
    CHECK(strstr(info, "png") != NULL);
    json_free(blk);

    /* @path, drag&drop escaped spaces, quoted, bare, missing, non-image */
    snprintf(text, sizeof text,
             "look at @%s/a.png and %s/my\\ shot.png, also '%s/my shot.png' "
             "plus @%s/fake.png @%s/missing.png and %s/a.png.",
             dir, dir, dir, dir, dir, dir);
    blocks = json_array();
    buf_init(&notes);
    CHECK(image_extract(text, blocks, &notes) == 4);
    CHECK(json_count(blocks) == 4);
    CHECK(strstr(notes.p, "my shot.png") != NULL);
    buf_free(&notes);
    json_free(blocks);
    blocks = json_array();
    CHECK(image_extract("no images here, see main.c", blocks, NULL) == 0);
    json_free(blocks);

    snprintf(text, sizeof text, "rm -rf '%s'", dir);
    CHECK(system(text) == 0);
}

static void test_taskplan(void)
{
    char err[1024], dir[] = "/tmp/tc_tp_XXXXXX", path[300];
    tplan_t *tp = tplan_new(), *tp2;
    json_value *in, *j;
    buf_t b;
    step_t *cur;

    /* validation */
    in = J("{\"title\":\"T\",\"steps\":[{\"title\":\"a\",\"done_when\":\"x\"}]}");
    CHECK(tplan_from_input(tp, in, NULL, 0, err, sizeof err) != 0);
    CHECK(strstr(err, "at least 2") != NULL);
    json_free(in);
    in = J("{\"title\":\"T\",\"steps\":[{\"title\":\"a\",\"done_when\":\"x\"},{\"title\":\" \",\"done_when\":\"y\"}]}");
    CHECK(tplan_from_input(tp, in, NULL, 0, err, sizeof err) != 0);
    CHECK(strstr(err, "Step 2 has no title") != NULL);
    CHECK(tp->n == 0);
    json_free(in);
    in = J("{\"steps\":[]}");
    CHECK(tplan_from_input(tp, in, NULL, 0, err, sizeof err) != 0);
    json_free(in);

    in = J("{\"title\":\"Tetris\",\"steps\":["
           "{\"title\":\"Env\",\"detail\":\"check cc\",\"done_when\":\"cc works\"},"
           "{\"title\":\"Dirs\",\"done_when\":\"src exists\"},"
           "{\"title\":\"Code\",\"done_when\":\"make ok\"}]}");
    CHECK(tplan_from_input(tp, in, NULL, 0, err, sizeof err) == 0);
    json_free(in);
    CHECK(tp->n == 3 && tp->next_id == 4);
    CHECK(tplan_current(tp)->id == 1);
    CHECK(tplan_is_open(tp));

    /* updates */
    CHECK(tplan_update(tp, 9, "done", "x", err, sizeof err) != 0);
    CHECK(tplan_update(tp, 1, "finished", "x", err, sizeof err) != 0);
    CHECK(tplan_update(tp, 1, "done", "", err, sizeof err) != 0);
    CHECK(strstr(err, "evidence") != NULL);
    CHECK(tplan_update(tp, 1, "in_progress", NULL, err, sizeof err) == 0);
    CHECK(tplan_update(tp, 2, "in_progress", NULL, err, sizeof err) != 0);
    CHECK(strstr(err, "still in progress") != NULL);
    CHECK(tplan_update(tp, 1, "done", "cc --version ok", err, sizeof err) == 0);
    cur = tplan_current(tp);
    CHECK(cur && cur->id == 2);
    CHECK(tplan_update(tp, 2, "skipped", "", err, sizeof err) != 0);
    CHECK(tplan_update(tp, 2, "skipped", "exists already", err, sizeof err) == 0);
    CHECK(tplan_done_count(tp) == 2);

    /* add / edit */
    CHECK(tplan_add(tp, 1, "Inserted", "d", "w", err, sizeof err) == 4);
    CHECK(tp->steps[1].id == 4);
    CHECK(tplan_add(tp, 77, "x", "", "y", err, sizeof err) < 0);
    CHECK(tplan_add(tp, 0, "", "", "y", err, sizeof err) < 0);
    CHECK(tplan_edit(tp, 1, "new", NULL, NULL, err, sizeof err) != 0); /* done */
    CHECK(tplan_edit(tp, 3, "Code it", NULL, "make test ok", err, sizeof err) == 0);
    CHECK_STR(tplan_step(tp, 3)->done_when, "make test ok");

    /* rendering */
    buf_init(&b);
    tplan_render_md(tp, &b);
    CHECK(strstr(b.p, "- [x] **1. Env**") != NULL);
    CHECK(strstr(b.p, "- [-] **2. Dirs**") != NULL);
    CHECK(strstr(b.p, "Note: cc --version ok") != NULL);
    CHECK(strstr(b.p, "Progress: 2/4") != NULL);
    buf_reset(&b);
    tplan_render_prompt(tp, &b);
    CHECK(strstr(b.p, "CURRENT STEP 4: Inserted") != NULL);
    CHECK(strstr(b.p, "Done when: w") != NULL);
    buf_reset(&b);
    tplan_render_term(tp, &b, 1);
    CHECK(strstr(b.p, "Tetris  [2/4]") != NULL);
    CHECK(strstr(b.p, "done when: make test ok") != NULL);
    buf_free(&b);

    /* json round trip + save/load + latest */
    j = tplan_to_json(tp);
    tp2 = tplan_from_json(j, err, sizeof err);
    CHECK(tp2 && tp2->n == 4 && tp2->next_id == 5);
    CHECK(tplan_step(tp2, 2)->status == STEP_SKIPPED);
    json_free(j);
    tplan_free(tp2);
    CHECK(mkdtemp(dir) != NULL);
    snprintf(tp->path_json, sizeof tp->path_json, "%s/plans/a.json", dir);
    snprintf(tp->path_md, sizeof tp->path_md, "%s/plans/a.md", dir);
    CHECK(tplan_save(tp) == 0);
    snprintf(path, sizeof path, "%s/plans", dir);
    CHECK(tplan_latest(path, err, sizeof err) == 0);
    CHECK(strstr(err, "a.json") != NULL);
    tp2 = tplan_load(tp->path_json, err, sizeof err);
    CHECK(tp2 != NULL);
    CHECK(tp2 && strstr(tp2->path_md, "/plans/a.md") != NULL);
    CHECK(tp2 && tplan_update(tp2, 3, "done", "ok", err, sizeof err) == 0 &&
          tplan_update(tp2, 4, "done", "ok", err, sizeof err) == 0 && !tplan_is_open(tp2));
    tplan_free(tp2);
    tplan_free(tp);
    snprintf(path, sizeof path, "rm -rf '%s'", dir);
    CHECK(system(path) == 0);

    /* phases from the template are enforced */
    {
        phase_t ph[TPLAN_MAX_PHASES];
        int np = tplan_parse_phases(tplan_default_template(), ph, TPLAN_MAX_PHASES);
        tplan_t *t3;
        CHECK(np == 7);
        CHECK_STR(ph[0].key, "environment");
        CHECK_STR(ph[0].title, "Environment check");
        CHECK(strstr(ph[0].desc, "and their versions") != NULL); /* continuation line */
        CHECK_STR(ph[6].key, "docs");
        CHECK(ph[6].optional && !ph[5].optional);

        t3 = tplan_new();
        in = J("{\"title\":\"T\",\"steps\":[{\"phase\":\"environment\",\"title\":\"a\",\"done_when\":\"x\"},"
               "{\"phase\":\"tests\",\"title\":\"b\",\"done_when\":\"y\"}]}");
        CHECK(tplan_from_input(t3, in, ph, np, err, sizeof err) != 0);
        CHECK(strstr(err, "required phase \"analysis\"") != NULL);
        json_free(in);
        in = J("{\"title\":\"T\",\"steps\":[{\"phase\":\"tests\",\"title\":\"a\",\"done_when\":\"x\"},"
               "{\"phase\":\"environment\",\"title\":\"b\",\"done_when\":\"y\"}]}");
        CHECK(tplan_from_input(t3, in, ph, np, err, sizeof err) != 0);
        CHECK(strstr(err, "Order the steps by phase") != NULL);
        json_free(in);
        in = J("{\"title\":\"T\",\"steps\":[{\"phase\":\"magic\",\"title\":\"a\",\"done_when\":\"x\"},"
               "{\"title\":\"b\",\"done_when\":\"y\"}]}");
        CHECK(tplan_from_input(t3, in, ph, np, err, sizeof err) != 0);
        CHECK(strstr(err, "unknown phase \"magic\". Use one of: environment analysis") != NULL);
        json_free(in);
        in = J("{\"title\":\"Full\",\"steps\":["
               "{\"phase\":\"environment\",\"title\":\"e\",\"done_when\":\"x\"},"
               "{\"phase\":\"analysis\",\"title\":\"a\",\"done_when\":\"x\"},"
               "{\"phase\":\"design\",\"title\":\"d\",\"done_when\":\"x\"},"
               "{\"phase\":\"implementation\",\"title\":\"i1\",\"done_when\":\"x\"},"
               "{\"phase\":\"implementation\",\"title\":\"i2\",\"done_when\":\"x\"},"
               "{\"phase\":\"build\",\"title\":\"b\",\"done_when\":\"x\"},"
               "{\"phase\":\"tests\",\"title\":\"t\",\"done_when\":\"x\"}]}");
        CHECK(tplan_from_input(t3, in, ph, np, err, sizeof err) == 0); /* docs optional */
        json_free(in);
        buf_init(&b);
        tplan_render_md(t3, &b);
        CHECK(strstr(b.p, "## Environment check\n\n- [ ] **1. e**") != NULL);
        CHECK(strstr(b.p, "## Implementation\n\n- [ ] **4. i1**\n") != NULL);
        CHECK(strstr(b.p, "## Implementation\n\n- [ ] **4. i1**\n  - Done when: x\n- [ ] **5. i2**") != NULL);
        buf_reset(&b);
        tplan_render_prompt(t3, &b);
        CHECK(strstr(b.p, "[ ] 1. [environment] e") != NULL);
        CHECK(strstr(b.p, "Phase: Environment check - verify the tools") != NULL);
        buf_free(&b);
        j = tplan_to_json(t3);
        tp2 = tplan_from_json(j, err, sizeof err);
        CHECK(tp2 && tp2->nphases == 7 && strcmp(tp2->steps[3].phase, "implementation") == 0);
        CHECK(tplan_add(tp2, 4, "i3", "", "x", err, sizeof err) > 0);
        CHECK(strcmp(tp2->steps[4].phase, "implementation") == 0);
        tplan_free(tp2);
        json_free(j);
        tplan_free(t3);
    }
    {
        const char *src;
        char *t, *oldhome = getenv("HOME") ? xstrdup(getenv("HOME")) : NULL;
        setenv("HOME", "/nonexistent-tinycode-home", 1);
        t = tplan_template(&src);
        CHECK_STR(src, "built-in");
        if (oldhome) { setenv("HOME", oldhome, 1); free(oldhome); }
        CHECK(t && strstr(t, "Environment check") != NULL);
        free(t);
    }
}

int main(void)
{
    ui_init(0, 1, 0);
    test_buf();
    test_json();
    test_sse();
    test_http_parser();
    test_url();
    test_llm_stream();
    test_llm_request();
    test_loop_detect();
    test_config();
    test_glob_match();
    test_tools();
    test_perm();
    test_plan_filename();
    test_skills();
    test_images();
    test_taskplan();
    if (failures) {
        fprintf(stderr, "unit tests: %d of %d checks FAILED\n", failures, checks);
        return 1;
    }
    printf("unit tests: all %d checks passed\n", checks);
    return 0;
}
