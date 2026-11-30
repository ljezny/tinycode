/* json.c - small JSON tree parser / serializer */
#include "json.h"
#include "compat.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------- construction ---------- */

static json_value *jnew(json_type t)
{
    json_value *v = (json_value *)xcalloc(1, sizeof *v);
    v->type = t;
    return v;
}

json_value *json_null(void) { return jnew(JSON_NULL); }

json_value *json_bool(int b)
{
    json_value *v = jnew(JSON_BOOL);
    v->u.b = b ? 1 : 0;
    return v;
}

json_value *json_number(double n)
{
    json_value *v = jnew(JSON_NUMBER);
    v->u.n = n;
    return v;
}

json_value *json_stringn(const char *s, size_t n)
{
    json_value *v = jnew(JSON_STRING);
    v->u.str.s = (char *)xmalloc(n + 1);
    if (n) memcpy(v->u.str.s, s, n);
    v->u.str.s[n] = 0;
    v->u.str.len = n;
    return v;
}

json_value *json_string(const char *s) { return json_stringn(s, strlen(s)); }
json_value *json_array(void) { return jnew(JSON_ARRAY); }
json_value *json_object(void) { return jnew(JSON_OBJECT); }

static void jfree_one(json_value *v);

void json_free(json_value *v)
{
    jfree_one(v);
}

static void jfree_one(json_value *v)
{
    if (!v) return;
    free(v->key);
    if (v->type == JSON_STRING) free(v->u.str.s);
    else if (v->type == JSON_ARRAY || v->type == JSON_OBJECT) {
        json_value *k = v->u.kids.head;
        while (k) {
            json_value *n = k->next;
            jfree_one(k);
            k = n;
        }
    }
    free(v);
}

json_value *json_clone(const json_value *v)
{
    json_value *c;
    const json_value *k;
    if (!v) return NULL;
    switch (v->type) {
    case JSON_NULL: c = json_null(); break;
    case JSON_BOOL: c = json_bool(v->u.b); break;
    case JSON_NUMBER: c = json_number(v->u.n); break;
    case JSON_STRING: c = json_stringn(v->u.str.s, v->u.str.len); break;
    case JSON_ARRAY:
        c = json_array();
        for (k = v->u.kids.head; k; k = k->next) json_push(c, json_clone(k));
        break;
    default:
        c = json_object();
        for (k = v->u.kids.head; k; k = k->next) json_set(c, k->key, json_clone(k));
        break;
    }
    return c;
}

void json_push(json_value *arr, json_value *val)
{
    val->next = NULL;
    if (arr->u.kids.tail) arr->u.kids.tail->next = val;
    else arr->u.kids.head = val;
    arr->u.kids.tail = val;
    arr->u.kids.count++;
}

void json_remove(json_value *obj, const char *key)
{
    json_value *prev = NULL, *k;
    if (!obj || obj->type != JSON_OBJECT) return;
    for (k = obj->u.kids.head; k; prev = k, k = k->next) {
        if (k->key && strcmp(k->key, key) == 0) {
            if (prev) prev->next = k->next;
            else obj->u.kids.head = k->next;
            if (obj->u.kids.tail == k) obj->u.kids.tail = prev;
            obj->u.kids.count--;
            k->next = NULL;
            jfree_one(k);
            return;
        }
    }
}

void json_set(json_value *obj, const char *key, json_value *val)
{
    json_remove(obj, key);
    free(val->key);
    val->key = xstrdup(key);
    json_push(obj, val);
}

json_value *json_get(const json_value *obj, const char *key)
{
    json_value *k;
    if (!obj || obj->type != JSON_OBJECT) return NULL;
    for (k = obj->u.kids.head; k; k = k->next)
        if (k->key && strcmp(k->key, key) == 0) return k;
    return NULL;
}

json_value *json_at(const json_value *arr, size_t idx)
{
    json_value *k;
    if (!arr || (arr->type != JSON_ARRAY && arr->type != JSON_OBJECT)) return NULL;
    for (k = arr->u.kids.head; k && idx; k = k->next) idx--;
    return k;
}

size_t json_count(const json_value *v)
{
    if (!v || (v->type != JSON_ARRAY && v->type != JSON_OBJECT)) return 0;
    return v->u.kids.count;
}

json_value *json_last(const json_value *arr)
{
    if (!arr || (arr->type != JSON_ARRAY && arr->type != JSON_OBJECT)) return NULL;
    return arr->u.kids.tail;
}

void json_pop(json_value *arr)
{
    json_value *k, *prev = NULL;
    if (!arr || !arr->u.kids.tail) return;
    for (k = arr->u.kids.head; k->next; k = k->next) prev = k;
    if (prev) prev->next = NULL;
    else arr->u.kids.head = NULL;
    arr->u.kids.tail = prev;
    arr->u.kids.count--;
    jfree_one(k);
}

const char *json_str(const json_value *v, const char *def)
{
    return (v && v->type == JSON_STRING) ? v->u.str.s : def;
}

const char *json_get_str(const json_value *obj, const char *key, const char *def)
{
    return json_str(json_get(obj, key), def);
}

double json_get_num(const json_value *obj, const char *key, double def)
{
    json_value *v = json_get(obj, key);
    return (v && v->type == JSON_NUMBER) ? v->u.n : def;
}

int json_get_bool(const json_value *obj, const char *key, int def)
{
    json_value *v = json_get(obj, key);
    return (v && v->type == JSON_BOOL) ? v->u.b : def;
}

/* ---------- parser ---------- */

typedef struct {
    const char *s, *end;
    char *err;
    size_t errlen;
    int depth;
} jp;

static void jerr(jp *p, const char *msg)
{
    if (p->err && p->errlen && !p->err[0])
        snprintf(p->err, p->errlen, "%s at offset %ld", msg,
                 (long)(p->end - p->s));
}

static void skip_ws(jp *p)
{
    while (p->s < p->end && (*p->s == ' ' || *p->s == '\t' || *p->s == '\n' ||
                             *p->s == '\r'))
        p->s++;
}

static void put_utf8(buf_t *b, unsigned long cp)
{
    char t[4];
    if (cp < 0x80) {
        buf_putc(b, (char)cp);
    } else if (cp < 0x800) {
        t[0] = (char)(0xC0 | (cp >> 6));
        t[1] = (char)(0x80 | (cp & 0x3F));
        buf_append(b, t, 2);
    } else if (cp < 0x10000) {
        t[0] = (char)(0xE0 | (cp >> 12));
        t[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        t[2] = (char)(0x80 | (cp & 0x3F));
        buf_append(b, t, 3);
    } else {
        t[0] = (char)(0xF0 | (cp >> 18));
        t[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        t[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        t[3] = (char)(0x80 | (cp & 0x3F));
        buf_append(b, t, 4);
    }
}

static int hex4(jp *p, unsigned long *out)
{
    int i;
    unsigned long v = 0;
    if (p->end - p->s < 4) return -1;
    for (i = 0; i < 4; i++) {
        char c = p->s[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned long)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned long)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned long)(c - 'A' + 10);
        else return -1;
    }
    p->s += 4;
    *out = v;
    return 0;
}

static int parse_string_raw(jp *p, buf_t *b)
{
    /* p->s points after opening quote */
    while (p->s < p->end) {
        char c = *p->s++;
        if (c == '"') return 0;
        if (c == '\\') {
            if (p->s >= p->end) break;
            c = *p->s++;
            switch (c) {
            case '"': buf_putc(b, '"'); break;
            case '\\': buf_putc(b, '\\'); break;
            case '/': buf_putc(b, '/'); break;
            case 'b': buf_putc(b, '\b'); break;
            case 'f': buf_putc(b, '\f'); break;
            case 'n': buf_putc(b, '\n'); break;
            case 'r': buf_putc(b, '\r'); break;
            case 't': buf_putc(b, '\t'); break;
            case 'u': {
                unsigned long cp, lo;
                if (hex4(p, &cp)) { jerr(p, "bad \\u escape"); return -1; }
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (p->end - p->s >= 6 && p->s[0] == '\\' && p->s[1] == 'u') {
                        p->s += 2;
                        if (hex4(p, &lo)) { jerr(p, "bad \\u escape"); return -1; }
                        if (lo >= 0xDC00 && lo <= 0xDFFF)
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        else {
                            put_utf8(b, 0xFFFD);
                            cp = lo;
                        }
                    } else {
                        cp = 0xFFFD;
                    }
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    cp = 0xFFFD;
                }
                put_utf8(b, cp);
                break;
            }
            default:
                jerr(p, "bad escape");
                return -1;
            }
        } else if ((unsigned char)c < 0x20) {
            jerr(p, "control character in string");
            return -1;
        } else {
            buf_putc(b, c);
        }
    }
    jerr(p, "unterminated string");
    return -1;
}

static json_value *parse_value(jp *p);

static json_value *parse_container(jp *p, int is_obj)
{
    json_value *v = is_obj ? json_object() : json_array();
    if (++p->depth > 512) {
        jerr(p, "nesting too deep");
        jfree_one(v);
        return NULL;
    }
    skip_ws(p);
    if (p->s < p->end && *p->s == (is_obj ? '}' : ']')) {
        p->s++;
        p->depth--;
        return v;
    }
    for (;;) {
        json_value *item;
        char *key = NULL;
        skip_ws(p);
        if (is_obj) {
            buf_t kb;
            if (p->s >= p->end || *p->s != '"') {
                jerr(p, "expected key");
                goto fail;
            }
            p->s++;
            buf_init(&kb);
            if (parse_string_raw(p, &kb)) {
                buf_free(&kb);
                goto fail;
            }
            key = buf_detach(&kb);
            skip_ws(p);
            if (p->s >= p->end || *p->s != ':') {
                free(key);
                jerr(p, "expected ':'");
                goto fail;
            }
            p->s++;
        }
        item = parse_value(p);
        if (!item) {
            free(key);
            goto fail;
        }
        item->key = key;
        json_push(v, item);
        skip_ws(p);
        if (p->s >= p->end) {
            jerr(p, "unexpected end");
            goto fail;
        }
        if (*p->s == ',') {
            p->s++;
            continue;
        }
        if (*p->s == (is_obj ? '}' : ']')) {
            p->s++;
            break;
        }
        jerr(p, "expected ',' or close");
        goto fail;
    }
    p->depth--;
    return v;
fail:
    jfree_one(v);
    return NULL;
}

static int match_lit(jp *p, const char *lit)
{
    size_t n = strlen(lit);
    if ((size_t)(p->end - p->s) >= n && memcmp(p->s, lit, n) == 0) {
        p->s += n;
        return 1;
    }
    return 0;
}

static json_value *parse_value(jp *p)
{
    skip_ws(p);
    if (p->s >= p->end) {
        jerr(p, "unexpected end");
        return NULL;
    }
    switch (*p->s) {
    case '{': p->s++; return parse_container(p, 1);
    case '[': p->s++; return parse_container(p, 0);
    case '"': {
        buf_t b;
        json_value *v;
        p->s++;
        buf_init(&b);
        if (parse_string_raw(p, &b)) {
            buf_free(&b);
            return NULL;
        }
        v = jnew(JSON_STRING);
        v->u.str.len = b.len;
        v->u.str.s = buf_detach(&b);
        return v;
    }
    case 't': if (match_lit(p, "true")) return json_bool(1); break;
    case 'f': if (match_lit(p, "false")) return json_bool(0); break;
    case 'n': if (match_lit(p, "null")) return json_null(); break;
    default: {
        char tmp[64];
        const char *q = p->s;
        size_t n;
        char *endp;
        double d;
        while (q < p->end && (strchr("+-.eE", *q) || (*q >= '0' && *q <= '9'))) q++;
        n = (size_t)(q - p->s);
        if (n == 0 || n >= sizeof tmp) break;
        memcpy(tmp, p->s, n);
        tmp[n] = 0;
        d = strtod(tmp, &endp);
        if (*endp) break;
        p->s = q;
        return json_number(d);
    }
    }
    jerr(p, "unexpected token");
    return NULL;
}

json_value *json_parse(const char *text, size_t len, char *err, size_t errlen)
{
    jp p;
    json_value *v;
    p.s = text;
    p.end = text + len;
    p.err = err;
    p.errlen = errlen;
    p.depth = 0;
    if (err && errlen) err[0] = 0;
    v = parse_value(&p);
    if (!v) return NULL;
    skip_ws(&p);
    if (p.s != p.end) {
        jerr(&p, "trailing data");
        jfree_one(v);
        return NULL;
    }
    return v;
}

/* ---------- serializer ---------- */

/* Length of a valid UTF-8 sequence at s (max n bytes), or 0 if invalid. */
static size_t utf8_seq(const unsigned char *s, size_t n)
{
    unsigned char c = s[0];
    size_t need, i;
    unsigned long cp;
    if (c < 0x80) return 1;
    if (c >= 0xC2 && c <= 0xDF) { need = 2; cp = c & 0x1F; }
    else if (c >= 0xE0 && c <= 0xEF) { need = 3; cp = c & 0x0F; }
    else if (c >= 0xF0 && c <= 0xF4) { need = 4; cp = c & 0x07; }
    else return 0;
    if (n < need) return 0;
    for (i = 1; i < need; i++) {
        if ((s[i] & 0xC0) != 0x80) return 0;
        cp = (cp << 6) | (s[i] & 0x3F);
    }
    if (need == 3 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) return 0;
    if (need == 4 && (cp < 0x10000 || cp > 0x10FFFF)) return 0;
    return need;
}

char *utf8_sanitize(const char *s, size_t len, size_t *out_len)
{
    buf_t b;
    size_t i = 0;
    buf_init(&b);
    buf_reserve(&b, len);
    while (i < len) {
        size_t n = utf8_seq((const unsigned char *)s + i, len - i);
        if (n == 0) {
            buf_append(&b, "\xEF\xBF\xBD", 3);
            i++;
        } else {
            buf_append(&b, s + i, n);
            i += n;
        }
    }
    if (out_len) *out_len = b.len;
    return buf_detach(&b);
}

void json_write_string(buf_t *b, const char *s, size_t len)
{
    size_t i = 0;
    static const char hexd[] = "0123456789abcdef";
    buf_reserve(b, len + 2);
    buf_putc(b, '"');
    while (i < len) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 0x80) {
            size_t n = utf8_seq((const unsigned char *)s + i, len - i);
            if (n == 0) {
                buf_append(b, "\xEF\xBF\xBD", 3);
                i++;
            } else {
                buf_append(b, s + i, n);
                i += n;
            }
            continue;
        }
        switch (c) {
        case '"': buf_append(b, "\\\"", 2); break;
        case '\\': buf_append(b, "\\\\", 2); break;
        case '\n': buf_append(b, "\\n", 2); break;
        case '\r': buf_append(b, "\\r", 2); break;
        case '\t': buf_append(b, "\\t", 2); break;
        case '\b': buf_append(b, "\\b", 2); break;
        case '\f': buf_append(b, "\\f", 2); break;
        default:
            if (c < 0x20 || c == 0x7F) {
                char e[6];
                e[0] = '\\'; e[1] = 'u'; e[2] = '0'; e[3] = '0';
                e[4] = hexd[c >> 4];
                e[5] = hexd[c & 15];
                buf_append(b, e, 6);
            } else {
                buf_putc(b, (char)c);
            }
        }
        i++;
    }
    buf_putc(b, '"');
}

void json_write(buf_t *b, const json_value *v)
{
    const json_value *k;
    if (!v) {
        buf_puts(b, "null");
        return;
    }
    switch (v->type) {
    case JSON_NULL: buf_puts(b, "null"); break;
    case JSON_BOOL: buf_puts(b, v->u.b ? "true" : "false"); break;
    case JSON_NUMBER: {
        double d = v->u.n;
        if (d != d || d > 1e300 || d < -1e300) buf_puts(b, "null");
        else if (d == floor(d) && d > -1e15 && d < 1e15) buf_printf(b, "%.0f", d);
        else buf_printf(b, "%.17g", d);
        break;
    }
    case JSON_STRING: json_write_string(b, v->u.str.s, v->u.str.len); break;
    case JSON_ARRAY:
        buf_putc(b, '[');
        for (k = v->u.kids.head; k; k = k->next) {
            if (k != v->u.kids.head) buf_putc(b, ',');
            json_write(b, k);
        }
        buf_putc(b, ']');
        break;
    case JSON_OBJECT:
        buf_putc(b, '{');
        for (k = v->u.kids.head; k; k = k->next) {
            if (k != v->u.kids.head) buf_putc(b, ',');
            json_write_string(b, k->key ? k->key : "", k->key ? strlen(k->key) : 0);
            buf_putc(b, ':');
            json_write(b, k);
        }
        buf_putc(b, '}');
        break;
    }
}

char *json_to_string(const json_value *v)
{
    buf_t b;
    buf_init(&b);
    json_write(&b, v);
    return buf_detach(&b);
}
