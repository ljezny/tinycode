/* pdf.c - PDF text extraction in plain C.
 *
 * Objects are found by scanning for "N G obj" (the xref table is ignored, so damaged
 * files still work), plus compressed object streams (PDF 1.5+). Later definitions of
 * the same object number win (incremental updates). Pages are collected from the page
 * tree, content streams are decoded (Flate with predictors, ASCIIHex, ASCII85, LZW,
 * RunLength) and a small interpreter turns the text operators into lines of UTF-8,
 * using ToUnicode CMaps or simple-font encodings (WinAnsi, MacRoman, Standard,
 * /Differences with glyph names).
 *
 * Everything is bounded: input reads are range checked, nesting depth, decompressed
 * bytes, operators, objects and output size are capped.
 */
#include "pdf.h"
#include "inflate.h"
#include "compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PDF_MAX_OBJECTS 2000000
#define PDF_MAX_STREAM (32UL << 20)  /* decoded bytes per stream */
#define PDF_BUDGET (64UL << 20)      /* decoded bytes per call */
#define PDF_MAX_OUT (16UL << 20)     /* text output */
#define PDF_ARENA_MAX (512UL << 20)
#define PDF_MAX_DEPTH 32             /* nesting of arrays/dicts */
#define PDF_MAX_FORM_DEPTH 8
#define PDF_MAX_OPS 10000000L
#define PDF_MAX_PAGES 200000
#define PDF_MAX_OPERANDS 64
#define PDF_MAX_FONTS 8192
#define PDF_MAX_CMAP 2000000

/* ------------------------------------------------------------------ arena */

typedef struct ablk {
    struct ablk *next;
    size_t used, cap;
} ablk;

#define ABLK_HDR ((sizeof(ablk) + 15) & ~(size_t)15)

typedef struct {
    ablk *head;
    size_t total;
} arena_t;

static void *aalloc(arena_t *a, size_t n)
{
    ablk *b = a->head;
    char *p;
    n = (n + 7) & ~(size_t)7;
    if (!b || b->used + n > b->cap) {
        size_t cap = n > 65536 ? n : 65536;
        b = (ablk *)xmalloc(ABLK_HDR + cap);
        b->cap = cap;
        b->used = 0;
        b->next = a->head;
        a->head = b;
        a->total += cap;
    }
    p = (char *)b + ABLK_HDR + b->used;
    b->used += n;
    return p;
}

static void arena_free(arena_t *a)
{
    ablk *b = a->head;
    while (b) {
        ablk *n = b->next;
        free(b);
        b = n;
    }
    a->head = NULL;
    a->total = 0;
}

/* Free everything but the newest block. */
static void arena_reset(arena_t *a)
{
    ablk *b = a->head;
    if (!b) return;
    if (b->next) {
        ablk *r = b->next;
        while (r) {
            ablk *n = r->next;
            free(r);
            r = n;
        }
        b->next = NULL;
    }
    b->used = 0;
    a->total = b->cap;
}

/* ------------------------------------------------------------------ objects */

enum { T_NULL, T_BOOL, T_NUM, T_NAME, T_STR, T_ARR, T_DICT, T_REF, T_STREAM, T_OP };

typedef struct pobj pobj;
struct pobj {
    unsigned char t, mark;
    int n;          /* bool value, array length, dict pair count, ref number */
    int gen;
    double num;
    char *s;        /* name / string / operator bytes (NUL-terminated) */
    size_t len;
    pobj **items;   /* array items, or dict key,value pairs */
    pobj *dict;     /* stream dictionary */
    size_t off, dlen; /* stream data in the file */
};

typedef struct {
    int num;
    size_t seq;
    pobj *obj;
} xent;

typedef struct {
    unsigned lo, hi;
    unsigned off;           /* into pool */
    unsigned short n;       /* UTF-16 units */
} cmrange;

typedef struct {
    unsigned lo, hi;
    double w;
} cwidth;

typedef struct font font_t;
struct font {
    const pobj *key;
    int type0, fixed2, unicode_cids, widths_known;
    unsigned char cs_nb[16];
    unsigned cs_lo[16], cs_hi[16];
    int ncs;
    cmrange *map;
    int nmap, capmap;
    unsigned short *pool;
    unsigned npool, cappool;
    char enc[256][12];
    double w[256];
    cwidth *cw;
    unsigned *gid2u;          /* from an embedded TrueType cmap (Type0 without ToUnicode) */
    unsigned short *cid2gid;
    unsigned ncid2gid;
    int ncw;
    double dw, scale;
    font_t *next;
};

typedef struct fcache {
    const pobj *key;
    buf_t data;
    struct fcache *next;
} fcache;

typedef struct {
    const unsigned char *data;
    size_t len;
    arena_t A, T;
    xent *ents;
    size_t nents, nsorted, cap;
    pobj *trailer;
    size_t trailer_seq;
    int encrypted, too_many;
    size_t budget;
    int budget_hit;
    font_t *fonts;
    int nfonts;
    font_t deffont;
    fcache *forms;
    buf_t *out;
    size_t out_start, page_start;
    long visible, unmapped, ops;
    int truncated;
    int have_last, last_known;
    double lx, ly, lsize;
} doc_t;

static pobj null_obj;

/* ------------------------------------------------------------------ helpers */

static int is_ws(int c)
{
    return c == ' ' || c == '\n' || c == '\r' || c == '\t' || c == '\f' || c == 0;
}

static int is_delim(int c)
{
    return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' ||
           c == '{' || c == '}' || c == '/' || c == '%';
}

#define is_reg(c) (!is_ws(c) && !is_delim(c))
#define is_dig(c) ((c) >= '0' && (c) <= '9')

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static double xabs(double x) { return x < 0 ? -x : x; }

static double xsqrt(double x)
{
    double r;
    int i;
    if (!(x > 0)) return 0;
    r = x > 1 ? x : 1;
    for (i = 0; i < 60; i++) {
        double n = 0.5 * (r + x / r);
        if (xabs(n - r) <= 1e-9 * n) return n;
        r = n;
    }
    return r;
}

static double norm(double x, double y) { return xsqrt(x * x + y * y); }

static const unsigned char *memfind(const unsigned char *h, size_t hl, const char *nd, size_t nl)
{
    const unsigned char *p = h, *end = h + hl;
    if (nl == 0 || hl < nl) return NULL;
    while (p + nl <= end) {
        const unsigned char *q = memchr(p, nd[0], (size_t)(end - p) - nl + 1);
        if (!q) return NULL;
        if (memcmp(q, nd, nl) == 0) return q;
        p = q + 1;
    }
    return NULL;
}

/* ------------------------------------------------------------------ lexer / parser */

typedef struct {
    const unsigned char *p, *end;
    arena_t *A;
    int content; /* content stream: no indirect refs, stop arrays at operators */
} lex_t;

static void skip_ws(lex_t *lx)
{
    while (lx->p < lx->end) {
        int c = *lx->p;
        if (is_ws(c)) {
            lx->p++;
        } else if (c == '%') {
            while (lx->p < lx->end && *lx->p != '\n' && *lx->p != '\r') lx->p++;
        } else {
            break;
        }
    }
}

static pobj *mk(lex_t *lx, int t)
{
    pobj *o = (pobj *)aalloc(lx->A, sizeof(pobj));
    memset(o, 0, sizeof *o);
    o->t = (unsigned char)t;
    return o;
}

static char *astrndup(arena_t *A, const void *s, size_t n)
{
    char *r = (char *)aalloc(A, n + 1);
    if (n) memcpy(r, s, n);
    r[n] = 0;
    return r;
}

static int parse_number(const unsigned char *s, size_t n, double *v, int *is_int)
{
    size_t i = 0;
    int neg = 0, digits = 0;
    double x = 0, sc = 0.1;
    *is_int = 1;
    while (i < n && (s[i] == '+' || s[i] == '-')) {
        if (s[i] == '-') neg = !neg;
        i++;
    }
    while (i < n && is_dig(s[i])) {
        x = x * 10 + (s[i] - '0');
        digits++;
        i++;
    }
    if (i < n && s[i] == '.') {
        *is_int = 0;
        i++;
        while (i < n && is_dig(s[i])) {
            x += (s[i] - '0') * sc;
            sc *= 0.1;
            digits++;
            i++;
        }
    }
    if (!digits) return 0;
    if (i < n) *is_int = 0;
    if (x > 1e9) x = 1e9; /* keeps every later (int) conversion defined */
    *v = neg ? -x : x;
    return 1;
}

static int is_stopper(const pobj *o)
{
    static const char *const kw[] = {"endobj", "obj", "stream", "endstream", "trailer",
                                     "xref", "startxref", NULL};
    int i;
    if (o->t != T_OP) return 0;
    for (i = 0; kw[i]; i++)
        if (strcmp(o->s, kw[i]) == 0) return 1;
    return 0;
}

static pobj *parse_obj(lex_t *lx, int depth);

typedef struct {
    pobj *local[16];
    pobj **v;
    int n, cap;
} vec_t;

static void vec_init(vec_t *v)
{
    v->v = v->local;
    v->n = 0;
    v->cap = 16;
}

static void vec_push(vec_t *v, pobj *o)
{
    if (v->n == v->cap) {
        int nc = v->cap * 2;
        if (v->v == v->local) {
            v->v = (pobj **)xmalloc(sizeof(pobj *) * (size_t)nc);
            memcpy(v->v, v->local, sizeof(pobj *) * (size_t)v->n);
        } else {
            v->v = (pobj **)xrealloc(v->v, sizeof(pobj *) * (size_t)nc);
        }
        v->cap = nc;
    }
    v->v[v->n++] = o;
}

static pobj **vec_finish(vec_t *v, arena_t *A)
{
    pobj **r = (pobj **)aalloc(A, sizeof(pobj *) * (size_t)(v->n ? v->n : 1));
    if (v->n) memcpy(r, v->v, sizeof(pobj *) * (size_t)v->n);
    if (v->v != v->local) free(v->v);
    return r;
}

static pobj *parse_literal(lex_t *lx)
{
    const unsigned char *s = lx->p + 1, *q = s, *e;
    int nest = 1;
    char *buf;
    size_t n = 0;
    pobj *o;
    while (q < lx->end) {
        if (*q == '\\') {
            q += 2;
            continue;
        }
        if (*q == '(') nest++;
        else if (*q == ')' && --nest == 0) break;
        q++;
    }
    if (q > lx->end) q = lx->end;
    e = q;
    buf = (char *)aalloc(lx->A, (size_t)(e - s) + 1);
    q = s;
    while (q < e) {
        int c = *q++;
        if (c != '\\') {
            buf[n++] = (char)c;
            continue;
        }
        if (q >= e) break;
        c = *q++;
        switch (c) {
        case 'n': buf[n++] = '\n'; break;
        case 'r': buf[n++] = '\r'; break;
        case 't': buf[n++] = '\t'; break;
        case 'b': buf[n++] = '\b'; break;
        case 'f': buf[n++] = '\f'; break;
        case '\r':
            if (q < e && *q == '\n') q++;
            break;
        case '\n': break;
        default:
            if (c >= '0' && c <= '7') {
                int v = c - '0', k;
                for (k = 0; k < 2 && q < e && *q >= '0' && *q <= '7'; k++) v = v * 8 + (*q++ - '0');
                buf[n++] = (char)(v & 0xff);
            } else {
                buf[n++] = (char)c;
            }
        }
    }
    buf[n] = 0;
    lx->p = e < lx->end ? e + 1 : lx->end;
    o = mk(lx, T_STR);
    o->s = buf;
    o->len = n;
    return o;
}

static pobj *parse_hex(lex_t *lx)
{
    const unsigned char *s = lx->p + 1, *q = s;
    char *buf;
    size_t n = 0;
    int hi = -1;
    pobj *o;
    while (q < lx->end && *q != '>') q++;
    buf = (char *)aalloc(lx->A, (size_t)(q - s) / 2 + 2);
    for (s = lx->p + 1; s < q; s++) {
        int v = hexval(*s);
        if (v < 0) continue;
        if (hi < 0) {
            hi = v;
        } else {
            buf[n++] = (char)(hi * 16 + v);
            hi = -1;
        }
    }
    if (hi >= 0) buf[n++] = (char)(hi * 16);
    buf[n] = 0;
    lx->p = q < lx->end ? q + 1 : lx->end;
    o = mk(lx, T_STR);
    o->s = buf;
    o->len = n;
    return o;
}

static pobj *parse_name(lex_t *lx)
{
    const unsigned char *s = ++lx->p, *q = s;
    char *buf;
    size_t n = 0;
    pobj *o;
    while (q < lx->end && is_reg(*q)) q++;
    buf = (char *)aalloc(lx->A, (size_t)(q - s) + 1);
    while (s < q) {
        if (*s == '#' && s + 2 < q && hexval(s[1]) >= 0 && hexval(s[2]) >= 0) {
            buf[n++] = (char)(hexval(s[1]) * 16 + hexval(s[2]));
            s += 3;
        } else {
            buf[n++] = (char)*s++;
        }
    }
    buf[n] = 0;
    lx->p = q;
    o = mk(lx, T_NAME);
    o->s = buf;
    o->len = n;
    return o;
}

static pobj *parse_array(lex_t *lx, int depth)
{
    vec_t v;
    pobj *o;
    lx->p++;
    vec_init(&v);
    for (;;) {
        const unsigned char *save;
        pobj *it;
        skip_ws(lx);
        if (lx->p >= lx->end) break;
        if (*lx->p == ']') {
            lx->p++;
            break;
        }
        save = lx->p;
        it = parse_obj(lx, depth + 1);
        if (!it) break;
        if (it->t == T_OP) {
            if (lx->content || is_stopper(it)) {
                lx->p = save;
                break;
            }
            continue; /* stray delimiter */
        }
        vec_push(&v, it);
    }
    o = mk(lx, T_ARR);
    o->n = v.n;
    o->items = vec_finish(&v, lx->A);
    return o;
}

static pobj *parse_dict(lex_t *lx, int depth)
{
    vec_t v;
    pobj *o;
    lx->p += 2;
    vec_init(&v);
    for (;;) {
        const unsigned char *save;
        pobj *k, *val;
        skip_ws(lx);
        if (lx->p >= lx->end) break;
        if (*lx->p == '>' && lx->p + 1 < lx->end && lx->p[1] == '>') {
            lx->p += 2;
            break;
        }
        save = lx->p;
        k = parse_obj(lx, depth + 1);
        if (!k) break;
        if (k->t == T_OP) {
            if (lx->content || is_stopper(k)) {
                lx->p = save;
                break;
            }
            continue;
        }
        if (k->t != T_NAME) continue;
        skip_ws(lx);
        save = lx->p;
        if (lx->p < lx->end && *lx->p == '>' && lx->p + 1 < lx->end && lx->p[1] == '>') {
            val = &null_obj;
        } else {
            val = parse_obj(lx, depth + 1);
            if (!val) val = &null_obj;
            else if (val->t == T_OP) {
                if (lx->content || is_stopper(val)) {
                    lx->p = save;
                    vec_push(&v, k);
                    vec_push(&v, &null_obj);
                    break;
                }
                val = &null_obj;
            }
        }
        vec_push(&v, k);
        vec_push(&v, val);
    }
    o = mk(lx, T_DICT);
    o->n = v.n / 2;
    o->items = vec_finish(&v, lx->A);
    return o;
}

/* Parse one object. NULL at end of input. Operators and stray delimiters come back as
   T_OP. Always consumes at least one byte unless at the end. */
static pobj *parse_obj(lex_t *lx, int depth)
{
    const unsigned char *s, *q;
    pobj *o;
    int c;
    skip_ws(lx);
    if (lx->p >= lx->end) return NULL;
    c = *lx->p;
    if (depth > PDF_MAX_DEPTH && (c == '[' || c == '<')) {
        lx->p++;
        return mk(lx, T_NULL);
    }
    switch (c) {
    case '/': return parse_name(lx);
    case '(': return parse_literal(lx);
    case '[': return parse_array(lx, depth);
    case '<':
        if (lx->p + 1 < lx->end && lx->p[1] == '<') return parse_dict(lx, depth);
        return parse_hex(lx);
    case ')': case '>': case ']': case '{': case '}':
        o = mk(lx, T_OP);
        o->s = astrndup(lx->A, lx->p, 1);
        o->len = 1;
        lx->p++;
        return o;
    default: break;
    }
    s = lx->p;
    q = s;
    while (q < lx->end && is_reg(*q)) q++;
    lx->p = q;
    if (is_dig(c) || c == '+' || c == '-' || c == '.') {
        double v;
        int isint;
        if (parse_number(s, (size_t)(q - s), &v, &isint)) {
            o = mk(lx, T_NUM);
            o->num = v;
            if (!lx->content && isint && is_dig(c) && q - s <= 10) {
                /* "num gen R"? */
                const unsigned char *save = lx->p, *g;
                skip_ws(lx);
                g = lx->p;
                while (lx->p < lx->end && is_dig(*lx->p) && lx->p - g < 6) lx->p++;
                if (lx->p > g && (lx->p >= lx->end || !is_reg(*lx->p))) {
                    double gv;
                    int gi;
                    parse_number(g, (size_t)(lx->p - g), &gv, &gi);
                    skip_ws(lx);
                    if (lx->p < lx->end && *lx->p == 'R' &&
                        (lx->p + 1 >= lx->end || !is_reg(lx->p[1]))) {
                        lx->p++;
                        o->t = T_REF;
                        o->n = v > 2147483647.0 ? -1 : (int)v;
                        o->gen = (int)gv;
                        return o;
                    }
                }
                lx->p = save;
            }
            return o;
        }
    }
    if (q - s == 4 && memcmp(s, "true", 4) == 0) {
        o = mk(lx, T_BOOL);
        o->n = 1;
        return o;
    }
    if (q - s == 5 && memcmp(s, "false", 5) == 0) return mk(lx, T_BOOL);
    if (q - s == 4 && memcmp(s, "null", 4) == 0) return mk(lx, T_NULL);
    o = mk(lx, T_OP);
    o->s = astrndup(lx->A, s, (size_t)(q - s));
    o->len = (size_t)(q - s);
    return o;
}

/* ------------------------------------------------------------------ object table */

static int xent_cmp(const void *a, const void *b)
{
    const xent *x = (const xent *)a, *y = (const xent *)b;
    if (x->num != y->num) return x->num < y->num ? -1 : 1;
    if (x->seq != y->seq) return x->seq < y->seq ? -1 : 1;
    return 0;
}

static void add_ent(doc_t *d, int num, size_t seq, pobj *o)
{
    if (d->nents >= PDF_MAX_OBJECTS) {
        d->too_many = 1;
        return;
    }
    if (d->nents == d->cap) {
        d->cap = d->cap ? d->cap * 2 : 1024;
        d->ents = (xent *)xrealloc(d->ents, sizeof(xent) * d->cap);
    }
    d->ents[d->nents].num = num;
    d->ents[d->nents].seq = seq;
    d->ents[d->nents].obj = o;
    d->nents++;
}

/* Sort and keep the last definition of every object number. */
static void sort_ents(doc_t *d)
{
    size_t i, j = 0;
    if (d->nents) qsort(d->ents, d->nents, sizeof(xent), xent_cmp);
    for (i = 0; i < d->nents; i++) {
        if (i + 1 < d->nents && d->ents[i + 1].num == d->ents[i].num) continue;
        d->ents[j++] = d->ents[i];
    }
    d->nents = d->nsorted = j;
}

static pobj *lookup(doc_t *d, int num)
{
    size_t lo = 0, hi = d->nsorted;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (d->ents[mid].num < num) lo = mid + 1;
        else hi = mid;
    }
    if (lo < d->nsorted && d->ents[lo].num == num) return d->ents[lo].obj;
    return NULL;
}

static pobj *res(doc_t *d, pobj *o)
{
    int hops = 0;
    while (o && o->t == T_REF && hops++ < 16) o = lookup(d, o->n);
    if (o && o->t == T_REF) return NULL;
    return o;
}

static pobj *dget_raw(pobj *dict, const char *key)
{
    int i;
    if (!dict) return NULL;
    if (dict->t == T_STREAM) dict = dict->dict;
    if (!dict || dict->t != T_DICT) return NULL;
    for (i = 0; i < dict->n; i++) {
        pobj *k = dict->items[2 * i];
        if (k->t == T_NAME && strcmp(k->s, key) == 0) return dict->items[2 * i + 1];
    }
    return NULL;
}

static pobj *dget(doc_t *d, pobj *dict, const char *key)
{
    return res(d, dget_raw(dict, key));
}

static int is_name(const pobj *o, const char *s)
{
    return o && o->t == T_NAME && strcmp(o->s, s) == 0;
}

static double num_or(doc_t *d, pobj *o, double def)
{
    o = res(d, o);
    return o && o->t == T_NUM ? o->num : def;
}

static int is_dict(const pobj *o) { return o && (o->t == T_DICT || o->t == T_STREAM); }

/* ------------------------------------------------------------------ scanning */

static int endstream_at(const doc_t *d, size_t pos)
{
    size_t k = 0;
    while (pos < d->len && is_ws(d->data[pos]) && k++ < 8) pos++;
    return pos + 9 <= d->len && memcmp(d->data + pos, "endstream", 9) == 0;
}

static int obj_header(const unsigned char *b, size_t i, int *num)
{
    long k = (long)i - 1, e;
    unsigned long v = 0;
    if (k < 0 || !is_ws(b[k])) return 0;
    while (k >= 0 && is_ws(b[k])) k--;
    e = k;
    while (k >= 0 && is_dig(b[k]) && e - k < 6) k--;
    if (k == e || k < 0 || !is_ws(b[k])) return 0;
    while (k >= 0 && is_ws(b[k])) k--;
    e = k;
    while (k >= 0 && is_dig(b[k]) && e - k < 10) k--;
    if (k == e) return 0;
    if (k >= 0 && is_reg(b[k])) return 0;
    for (k = k + 1; k <= e; k++) v = v * 10 + (unsigned long)(b[k] - '0');
    if (v > 100000000UL) return 0;
    *num = (int)v;
    return 1;
}

static void consider_trailer(doc_t *d, pobj *dict, size_t seq)
{
    pobj *e = dget_raw(dict, "Encrypt");
    if (e && e->t != T_NULL) d->encrypted = 1;
    if (dget_raw(dict, "Root") && (!d->trailer || seq >= d->trailer_seq)) {
        d->trailer = dict->t == T_STREAM ? dict->dict : dict;
        d->trailer_seq = seq;
    }
}

/* Parse the indirect object whose "obj" keyword ends at pos. Returns where to continue. */
static size_t parse_indirect(doc_t *d, size_t pos, int num, size_t seq)
{
    lex_t lx;
    pobj *o;
    const unsigned char *q;
    lx.p = d->data + pos;
    lx.end = d->data + d->len;
    lx.A = &d->A;
    lx.content = 0;
    o = parse_obj(&lx, 0);
    if (!o) return pos;
    if (o->t == T_OP) {
        lx.p = d->data + pos; /* empty object */
        o = &null_obj;
    }
    q = lx.p;
    if (o->t == T_DICT) {
        while (q < lx.end && is_ws(*q)) q++;
        if (q + 6 <= lx.end && memcmp(q, "stream", 6) == 0 && (q + 6 == lx.end || !is_reg(q[6]))) {
            pobj *s = mk(&lx, T_STREAM), *lo;
            size_t start, L;
            const unsigned char *es;
            q += 6;
            if (q < lx.end && *q == '\r') q++;
            if (q < lx.end && *q == '\n') q++;
            start = (size_t)(q - d->data);
            s->dict = o;
            s->off = start;
            lo = dget_raw(o, "Length");
            if (lo && lo->t == T_NUM && lo->num >= 0 && lo->num <= (double)(d->len - start) &&
                endstream_at(d, start + (size_t)lo->num)) {
                L = (size_t)lo->num;
                s->dlen = L;
                q = d->data + start + L;
            } else if ((es = memfind(q, d->len - start, "endstream", 9)) != NULL) {
                L = (size_t)(es - q);
                if (L && q[L - 1] == '\n') L--;
                if (L && q[L - 1] == '\r') L--;
                s->dlen = L;
                q = es + 9;
            } else {
                s->dlen = d->len - start;
                q = d->data + d->len;
            }
            o = s;
            {
                pobj *ty = dget_raw(o, "Type");
                if (is_name(ty, "XRef")) consider_trailer(d, o, seq);
            }
        }
    }
    add_ent(d, num, seq, o);
    return (size_t)(q - d->data);
}

static int stream_decode(doc_t *d, pobj *s, buf_t *out);

static void load_objstm(doc_t *d, pobj *s, size_t seq)
{
    buf_t b;
    lex_t lx;
    int n, first, i;
    int *nums;
    long *offs;
    n = (int)num_or(d, dget_raw(s, "N"), 0);
    first = (int)num_or(d, dget_raw(s, "First"), 0);
    if (n <= 0 || first < 0 || n > 1000000) return;
    buf_init(&b);
    if (stream_decode(d, s, &b) != 0 || (size_t)first > b.len) {
        buf_free(&b);
        return;
    }
    nums = (int *)xmalloc(sizeof(int) * (size_t)n);
    offs = (long *)xmalloc(sizeof(long) * (size_t)n);
    lx.p = (const unsigned char *)b.p;
    lx.end = lx.p + first;
    lx.A = &d->T;
    lx.content = 1;
    for (i = 0; i < n; i++) {
        pobj *a = parse_obj(&lx, 0), *c = parse_obj(&lx, 0);
        if (!a || !c || a->t != T_NUM || c->t != T_NUM) break;
        nums[i] = (int)a->num;
        offs[i] = (long)c->num;
    }
    arena_reset(&d->T);
    n = i;
    for (i = 0; i < n; i++) {
        pobj *o;
        if (offs[i] < 0 || (size_t)first + (size_t)offs[i] >= b.len || nums[i] < 0) continue;
        lx.p = (const unsigned char *)b.p + first + offs[i];
        lx.end = (const unsigned char *)b.p + b.len;
        if (i + 1 < n && offs[i + 1] > offs[i] && (size_t)first + (size_t)offs[i + 1] <= b.len)
            lx.end = (const unsigned char *)b.p + first + offs[i + 1]; /* bounds broken objects */
        lx.A = &d->A;
        lx.content = 0;
        o = parse_obj(&lx, 0);
        if (!o || o->t == T_OP) o = &null_obj;
        add_ent(d, nums[i], seq, o);
    }
    free(nums);
    free(offs);
    buf_free(&b);
}

static void scan(doc_t *d)
{
    const unsigned char *b = d->data;
    size_t n = d->len, i = 0, ndirect, k;
    while (i + 3 <= n && !d->too_many && d->A.total < PDF_ARENA_MAX) {
        unsigned char c = b[i];
        int num;
        if (c == 'o' && b[i + 1] == 'b' && b[i + 2] == 'j' && (i + 3 == n || !is_reg(b[i + 3])) &&
            obj_header(b, i, &num)) {
            size_t next = parse_indirect(d, i + 3, num, i);
            i = next > i + 3 ? next : i + 3;
            continue;
        }
        if (c == 't' && i + 7 <= n && memcmp(b + i, "trailer", 7) == 0 &&
            (i == 0 || !is_reg(b[i - 1])) && (i + 7 == n || !is_reg(b[i + 7]))) {
            lex_t lx;
            pobj *o;
            lx.p = b + i + 7;
            lx.end = b + n;
            lx.A = &d->A;
            lx.content = 0;
            o = parse_obj(&lx, 0);
            if (o && o->t == T_DICT) consider_trailer(d, o, i);
            i += 7;
            continue;
        }
        i++;
    }
    sort_ents(d);
    /* object streams: their objects are added with the stream's position as order */
    ndirect = d->nents;
    for (k = 0; k < ndirect; k++) {
        pobj *o = d->ents[k].obj;
        if (o->t == T_STREAM && is_name(dget_raw(o, "Type"), "ObjStm"))
            load_objstm(d, o, d->ents[k].seq);
        if (d->too_many || d->A.total >= PDF_ARENA_MAX) break;
    }
    if (d->nents != ndirect) sort_ents(d);
}

/* ------------------------------------------------------------------ filters */

static void stream_raw(doc_t *d, pobj *s, const unsigned char **p, size_t *n)
{
    pobj *lr = dget_raw(s, "Length");
    *p = d->data + s->off;
    *n = s->dlen;
    if (lr && lr->t == T_REF) {
        double L = num_or(d, lr, -1);
        if (L >= 0 && L <= (double)(d->len - s->off) && endstream_at(d, s->off + (size_t)L))
            *n = (size_t)L;
    }
}

static void predictor(doc_t *d, pobj *parm, buf_t *b)
{
    int pred = (int)num_or(d, dget_raw(parm, "Predictor"), 1);
    long colors = (long)num_or(d, dget_raw(parm, "Colors"), 1);
    long bpc = (long)num_or(d, dget_raw(parm, "BitsPerComponent"), 8);
    long cols = (long)num_or(d, dget_raw(parm, "Columns"), 1);
    size_t bpp, rowlen, nrows, r, i, outn = 0;
    unsigned char *p = (unsigned char *)b->p;
    if (pred < 2 || !is_dict(parm)) return;
    if (colors < 1 || colors > 32) colors = 1;
    if (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 16) bpc = 8;
    if (cols < 1 || cols > (1L << 20)) cols = 1;
    bpp = (size_t)((colors * bpc + 7) / 8);
    rowlen = (size_t)((colors * bpc * cols + 7) / 8);
    if (pred == 2) {
        if (bpc != 8) return;
        for (r = 0; r + rowlen <= b->len; r += rowlen)
            for (i = bpp; i < rowlen; i++) p[r + i] = (unsigned char)(p[r + i] + p[r + i - bpp]);
        return;
    }
    if (pred < 10) return;
    nrows = (b->len + rowlen) / (rowlen + 1);
    for (r = 0; r < nrows; r++) {
        size_t in = r * (rowlen + 1), n;
        int type;
        unsigned char *out = p + outn;
        const unsigned char *prev = r ? out - rowlen : NULL;
        if (in >= b->len) break;
        type = p[in];
        n = b->len - in - 1;
        if (n > rowlen) n = rowlen;
        for (i = 0; i < n; i++) {
            int x = p[in + 1 + i];
            int a = i >= bpp ? out[i - bpp] : 0;
            int up = prev ? prev[i] : 0;
            int c = (prev && i >= bpp) ? prev[i - bpp] : 0;
            switch (type) {
            case 1: x += a; break;
            case 2: x += up; break;
            case 3: x += (a + up) / 2; break;
            case 4: {
                int pp = a + up - c, pa = pp > a ? pp - a : a - pp, pb = pp > up ? pp - up : up - pp,
                    pc = pp > c ? pp - c : c - pp;
                x += (pa <= pb && pa <= pc) ? a : (pb <= pc ? up : c);
                break;
            }
            default: break;
            }
            out[i] = (unsigned char)x;
        }
        outn += n;
    }
    b->len = outn;
    b->p[outn] = 0;
}

static void ahx_decode(const unsigned char *p, size_t n, size_t lim, buf_t *o)
{
    size_t i;
    int hi = -1;
    for (i = 0; i < n && o->len < lim; i++) {
        int v;
        if (p[i] == '>') break;
        v = hexval(p[i]);
        if (v < 0) continue;
        if (hi < 0) hi = v;
        else {
            buf_putc(o, (char)(hi * 16 + v));
            hi = -1;
        }
    }
    if (hi >= 0 && o->len < lim) buf_putc(o, (char)(hi * 16));
}

static void a85_decode(const unsigned char *p, size_t n, size_t lim, buf_t *o)
{
    size_t i;
    unsigned long long v = 0;
    int k = 0;
    if (n >= 2 && p[0] == '<' && p[1] == '~') {
        p += 2;
        n -= 2;
    }
    for (i = 0; i < n && o->len < lim; i++) {
        int c = p[i];
        if (c == '~') break;
        if (is_ws(c)) continue;
        if (c == 'z' && k == 0) {
            buf_append(o, "\0\0\0\0", 4);
            continue;
        }
        if (c < '!' || c > 'u') continue;
        v = v * 85 + (unsigned long long)(c - '!');
        if (++k == 5) {
            unsigned char t[4];
            t[0] = (unsigned char)(v >> 24);
            t[1] = (unsigned char)(v >> 16);
            t[2] = (unsigned char)(v >> 8);
            t[3] = (unsigned char)v;
            buf_append(o, t, 4);
            v = 0;
            k = 0;
        }
    }
    if (k > 1) {
        int j;
        unsigned char t[4];
        for (j = k; j < 5; j++) v = v * 85 + 84;
        t[0] = (unsigned char)(v >> 24);
        t[1] = (unsigned char)(v >> 16);
        t[2] = (unsigned char)(v >> 8);
        t[3] = (unsigned char)v;
        buf_append(o, t, (size_t)(k - 1));
    }
}

static void lzw_decode(const unsigned char *p, size_t n, int early, size_t lim, buf_t *o)
{
    unsigned short *prefix = (unsigned short *)xmalloc(4096 * sizeof(unsigned short));
    unsigned char *suffix = (unsigned char *)xmalloc(4096), *first = (unsigned char *)xmalloc(4096);
    unsigned char *stack = (unsigned char *)xmalloc(4097);
    unsigned long bits = 0;
    int nbits = 0, width = 9, next = 258, prev = -1, i;
    size_t pos = 0;
    for (i = 0; i < 256; i++) {
        suffix[i] = (unsigned char)i;
        first[i] = (unsigned char)i;
        prefix[i] = 0;
    }
    while (o->len < lim) {
        int code, sp = 0, c;
        while (nbits < width && pos < n) {
            bits = (bits << 8) | p[pos++];
            nbits += 8;
        }
        if (nbits < width) break;
        code = (int)((bits >> (nbits - width)) & ((1UL << width) - 1));
        nbits -= width;
        bits &= (1UL << nbits) - 1;
        if (code == 256) {
            next = 258;
            width = 9;
            prev = -1;
            continue;
        }
        if (code == 257) break;
        if (prev < 0) {
            if (code > 255) break;
            buf_putc(o, (char)code);
            prev = code;
            continue;
        }
        if (code < next) {
            c = code;
        } else if (code == next && next < 4096) {
            stack[sp++] = first[prev];
            c = prev;
        } else {
            break;
        }
        while (c > 257 && sp < 4096) {
            stack[sp++] = suffix[c];
            c = prefix[c];
        }
        if (c > 255) break;
        stack[sp++] = (unsigned char)c;
        while (sp > 0 && o->len < lim) buf_putc(o, (char)stack[--sp]);
        if (next < 4096) {
            prefix[next] = (unsigned short)prev;
            suffix[next] = code < next ? first[code] : first[prev];
            first[next] = first[prev];
            next++;
        }
        prev = code;
        if (next + early >= (1 << width) && width < 12) width++;
    }
    free(prefix);
    free(suffix);
    free(first);
    free(stack);
}

static void rl_decode(const unsigned char *p, size_t n, size_t lim, buf_t *o)
{
    size_t i = 0;
    while (i < n && o->len < lim) {
        int L = p[i++];
        if (L == 128) break;
        if (L < 128) {
            size_t k = (size_t)L + 1;
            if (k > n - i) k = n - i;
            buf_append(o, p + i, k);
            i += k;
        } else if (i < n) {
            int c = p[i++], k;
            for (k = 0; k < 257 - L; k++) buf_putc(o, (char)c);
        }
    }
}

/* Decode a stream through its filters. 0 (possibly partial data) or -1. */
static int stream_decode(doc_t *d, pobj *s, buf_t *out)
{
    const unsigned char *cur;
    size_t curlen;
    pobj *filt, *parms;
    int nf, i, which = 0, rc = 0;
    buf_t tmp[2];
    if (!s || s->t != T_STREAM) return -1;
    stream_raw(d, s, &cur, &curlen);
    filt = dget(d, s, "Filter");
    parms = dget(d, s, "DecodeParms");
    nf = !filt ? 0 : filt->t == T_NAME ? 1 : filt->t == T_ARR ? filt->n : 0;
    if (nf > 8) return -1;
    buf_init(&tmp[0]);
    buf_init(&tmp[1]);
    for (i = 0; i < nf; i++) {
        pobj *f = filt->t == T_NAME ? filt : res(d, filt->items[i]);
        pobj *parm = parms && parms->t == T_ARR ? (i < parms->n ? res(d, parms->items[i]) : NULL)
                                                : parms;
        buf_t *dst = &tmp[which];
        size_t lim = d->budget < PDF_MAX_STREAM ? d->budget : PDF_MAX_STREAM;
        const char *fn;
        if (!f || f->t != T_NAME) continue;
        fn = f->s;
        if (lim == 0) {
            d->budget_hit = 1;
            rc = -1;
            break;
        }
        buf_reset(dst);
        buf_reserve(dst, 0);
        if (!strcmp(fn, "FlateDecode") || !strcmp(fn, "Fl")) {
            if (inflate_zlib(cur, curlen, lim, dst) == INFLATE_ERROR) {
                rc = -1;
                break;
            }
            predictor(d, parm, dst);
        } else if (!strcmp(fn, "LZWDecode") || !strcmp(fn, "LZW")) {
            lzw_decode(cur, curlen, (int)num_or(d, dget_raw(parm, "EarlyChange"), 1) ? 1 : 0, lim, dst);
            predictor(d, parm, dst);
        } else if (!strcmp(fn, "ASCIIHexDecode") || !strcmp(fn, "AHx")) {
            ahx_decode(cur, curlen, lim, dst);
        } else if (!strcmp(fn, "ASCII85Decode") || !strcmp(fn, "A85")) {
            a85_decode(cur, curlen, lim, dst);
        } else if (!strcmp(fn, "RunLengthDecode") || !strcmp(fn, "RL")) {
            rl_decode(cur, curlen, lim, dst);
        } else if (!strcmp(fn, "Crypt")) {
            buf_append(dst, cur, curlen);
        } else {
            rc = -1; /* image codecs (DCT, JPX, CCITT, JBIG2) and unknown filters */
            break;
        }
        if (dst->len > lim) dst->len = lim;
        d->budget -= dst->len < d->budget ? dst->len : d->budget;
        cur = (const unsigned char *)dst->p;
        curlen = dst->len;
        which ^= 1;
    }
    if (rc == 0) {
        if (nf == 0) {
            size_t lim = d->budget < PDF_MAX_STREAM ? d->budget : PDF_MAX_STREAM;
            if (curlen > lim) curlen = lim;
            d->budget -= curlen;
        }
        buf_append(out, cur, curlen);
    }
    buf_free(&tmp[0]);
    buf_free(&tmp[1]);
    return rc;
}

/* ------------------------------------------------------------------ glyph names, encodings */

#define L26 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
static const char *const ascii_names[95] = {
    "space", "exclam", "quotedbl", "numbersign", "dollar", "percent", "ampersand",
    "quotesingle", "parenleft", "parenright", "asterisk", "plus", "comma", "hyphen",
    "period", "slash", "zero", "one", "two", "three", "four", "five", "six", "seven",
    "eight", "nine", "colon", "semicolon", "less", "equal", "greater", "question", "at",
    L26, "bracketleft", "backslash", "bracketright", "asciicircum", "underscore", "grave",
    L26, "braceleft", "bar", "braceright", "asciitilde"};

static const char *const latin1_names[96] = {
    "nbspace", "exclamdown", "cent", "sterling", "currency", "yen", "brokenbar", "section",
    "dieresis", "copyright", "ordfeminine", "guillemotleft", "logicalnot", "sfthyphen",
    "registered", "macron", "degree", "plusminus", "twosuperior", "threesuperior", "acute",
    "mu", "paragraph", "periodcentered", "cedilla", "onesuperior", "ordmasculine",
    "guillemotright", "onequarter", "onehalf", "threequarters", "questiondown",
    "Agrave", "Aacute", "Acircumflex", "Atilde", "Adieresis", "Aring", "AE", "Ccedilla",
    "Egrave", "Eacute", "Ecircumflex", "Edieresis", "Igrave", "Iacute", "Icircumflex",
    "Idieresis", "Eth", "Ntilde", "Ograve", "Oacute", "Ocircumflex", "Otilde", "Odieresis",
    "multiply", "Oslash", "Ugrave", "Uacute", "Ucircumflex", "Udieresis", "Yacute", "Thorn",
    "germandbls", "agrave", "aacute", "acircumflex", "atilde", "adieresis", "aring", "ae",
    "ccedilla", "egrave", "eacute", "ecircumflex", "edieresis", "igrave", "iacute",
    "icircumflex", "idieresis", "eth", "ntilde", "ograve", "oacute", "ocircumflex", "otilde",
    "odieresis", "divide", "oslash", "ugrave", "uacute", "ucircumflex", "udieresis", "yacute",
    "thorn", "ydieresis"};

static const char *const latext_names[128] = {
    "Amacron", "amacron", "Abreve", "abreve", "Aogonek", "aogonek", "Cacute", "cacute",
    "Ccircumflex", "ccircumflex", "Cdotaccent", "cdotaccent", "Ccaron", "ccaron", "Dcaron",
    "dcaron", "Dcroat", "dcroat", "Emacron", "emacron", "Ebreve", "ebreve", "Edotaccent",
    "edotaccent", "Eogonek", "eogonek", "Ecaron", "ecaron", "Gcircumflex", "gcircumflex",
    "Gbreve", "gbreve", "Gdotaccent", "gdotaccent", "Gcommaaccent", "gcommaaccent",
    "Hcircumflex", "hcircumflex", "Hbar", "hbar", "Itilde", "itilde", "Imacron", "imacron",
    "Ibreve", "ibreve", "Iogonek", "iogonek", "Idotaccent", "dotlessi", "IJ", "ij",
    "Jcircumflex", "jcircumflex", "Kcommaaccent", "kcommaaccent", "kgreenlandic", "Lacute",
    "lacute", "Lcommaaccent", "lcommaaccent", "Lcaron", "lcaron", "Ldot", "ldot", "Lslash",
    "lslash", "Nacute", "nacute", "Ncommaaccent", "ncommaaccent", "Ncaron", "ncaron",
    "napostrophe", "Eng", "eng", "Omacron", "omacron", "Obreve", "obreve", "Ohungarumlaut",
    "ohungarumlaut", "OE", "oe", "Racute", "racute", "Rcommaaccent", "rcommaaccent", "Rcaron",
    "rcaron", "Sacute", "sacute", "Scircumflex", "scircumflex", "Scedilla", "scedilla",
    "Scaron", "scaron", "Tcommaaccent", "tcommaaccent", "Tcaron", "tcaron", "Tbar", "tbar",
    "Utilde", "utilde", "Umacron", "umacron", "Ubreve", "ubreve", "Uring", "uring",
    "Uhungarumlaut", "uhungarumlaut", "Uogonek", "uogonek", "Wcircumflex", "wcircumflex",
    "Ycircumflex", "ycircumflex", "Ydieresis", "Zacute", "zacute", "Zdotaccent", "zdotaccent",
    "Zcaron", "zcaron", "longs"};

static const char *const greek_lower[25] = {
    "alpha", "beta", "gamma", "delta", "epsilon", "zeta", "eta", "theta", "iota", "kappa",
    "lambda", "mu", "nu", "xi", "omicron", "pi", "rho", "sigma1", "sigma", "tau", "upsilon",
    "phi", "chi", "psi", "omega"};
static const char *const greek_upper[25] = {
    "Alpha", "Beta", "Gamma", "Delta", "Epsilon", "Zeta", "Eta", "Theta", "Iota", "Kappa",
    "Lambda", "Mu", "Nu", "Xi", "Omicron", "Pi", "Rho", NULL, "Sigma", "Tau", "Upsilon",
    "Phi", "Chi", "Psi", "Omega"};

static const struct {
    const char *name;
    unsigned cp;
} misc_names[] = {
    {"quoteleft", 0x2018}, {"quoteright", 0x2019}, {"quotedblleft", 0x201C},
    {"quotedblright", 0x201D}, {"quotesinglbase", 0x201A}, {"quotedblbase", 0x201E},
    {"quotereversed", 0x201B}, {"guilsinglleft", 0x2039}, {"guilsinglright", 0x203A},
    {"endash", 0x2013}, {"emdash", 0x2014}, {"figuredash", 0x2012}, {"horizontalbar", 0x2015},
    {"bullet", 0x2022}, {"ellipsis", 0x2026}, {"dagger", 0x2020}, {"daggerdbl", 0x2021},
    {"perthousand", 0x2030}, {"fi", 0xFB01}, {"fl", 0xFB02}, {"ff", 0xFB00}, {"ffi", 0xFB03},
    {"ffl", 0xFB04}, {"Euro", 0x20AC}, {"euro", 0x20AC}, {"trademark", 0x2122},
    {"fraction", 0x2044}, {"minus", 0x2212}, {"florin", 0x0192}, {"circumflex", 0x02C6},
    {"tilde", 0x02DC}, {"caron", 0x02C7}, {"breve", 0x02D8}, {"dotaccent", 0x02D9},
    {"ring", 0x02DA}, {"ogonek", 0x02DB}, {"hungarumlaut", 0x02DD}, {"notequal", 0x2260},
    {"lessequal", 0x2264}, {"greaterequal", 0x2265}, {"infinity", 0x221E},
    {"summation", 0x2211}, {"product", 0x220F}, {"radical", 0x221A}, {"integral", 0x222B},
    {"partialdiff", 0x2202}, {"Ohm", 0x2126}, {"approxequal", 0x2248}, {"lozenge", 0x25CA},
    {"arrowright", 0x2192}, {"arrowleft", 0x2190}, {"arrowup", 0x2191}, {"arrowdown", 0x2193},
    {"arrowboth", 0x2194}, {"arrowdblright", 0x21D2}, {"dotlessj", 0x0237},
    {"middot", 0x00B7}, {"Tcedilla", 0x0162}, {"tcedilla", 0x0163}, {"Scommaaccent", 0x0218},
    {"scommaaccent", 0x0219}, {"prime", 0x2032}, {"second", 0x2033}, {"exclamdbl", 0x203C},
    {"numero", 0x2116}, {"estimated", 0x212E}, {"onethird", 0x2153}, {"twothirds", 0x2154},
    {"oneeighth", 0x215B}, {"threeeighths", 0x215C}, {"fiveeighths", 0x215D},
    {"seveneighths", 0x215E}, {"element", 0x2208}, {"logicaland", 0x2227},
    {"logicalor", 0x2228}, {"intersection", 0x2229}, {"union", 0x222A},
    {"equivalence", 0x2261}, {"proportional", 0x221D}, {"therefore", 0x2234},
    {"similar", 0x223C}, {"emptyset", 0x2205}, {"gradient", 0x2207}, {"angle", 0x2220},
    {"perpendicular", 0x22A5}, {"circleplus", 0x2295}, {"circlemultiply", 0x2297},
    {"checkmark", 0x2713}, {"filledbox", 0x25A0}, {"H18533", 0x25CF}, {"openbullet", 0x25E6},
    {"triagup", 0x25B2}, {"triagdn", 0x25BC}, {"heart", 0x2665}, {"club", 0x2663},
    {"diamond", 0x2666}, {"spade", 0x2660}, {"theta1", 0x03D1}, {"phi1", 0x03D5},
    {"omega1", 0x03D6}, {"Upsilon1", 0x03D2}, {"nonbreakingspace", 0x00A0},
    {"softhyphen", 0x00AD}, {"periodcentered", 0x00B7}, {NULL, 0}};

/* Unicode code point of a single glyph name (no suffix/ligature handling); 0 if unknown. */
static unsigned glyph_cp1(const char *nm, size_t n)
{
    size_t i;
    char buf[64];
    if (n == 0 || n >= sizeof buf) return 0;
    memcpy(buf, nm, n);
    buf[n] = 0;
    if (n == 1 && ((buf[0] >= 'A' && buf[0] <= 'Z') || (buf[0] >= 'a' && buf[0] <= 'z')))
        return (unsigned char)buf[0];
    if (n == 7 && memcmp(buf, "uni", 3) == 0) {
        unsigned v = 0;
        for (i = 3; i < 7; i++) {
            int h = hexval(buf[i]);
            if (h < 0) return 0;
            v = v * 16 + (unsigned)h;
        }
        return v;
    }
    if (n >= 5 && n <= 7 && buf[0] == 'u') {
        unsigned v = 0;
        for (i = 1; i < n; i++) {
            int h = hexval(buf[i]);
            if (h < 0) break;
            v = v * 16 + (unsigned)h;
        }
        if (i == n && v <= 0x10FFFF) return v;
    }
    for (i = 0; i < 95; i++)
        if (ascii_names[i] && strcmp(ascii_names[i], buf) == 0) return (unsigned)(0x20 + i);
    for (i = 0; i < 96; i++)
        if (strcmp(latin1_names[i], buf) == 0) return (unsigned)(0xA0 + i);
    for (i = 0; i < 128; i++)
        if (strcmp(latext_names[i], buf) == 0) return (unsigned)(0x100 + i);
    for (i = 0; i < 25; i++) {
        if (strcmp(greek_lower[i], buf) == 0) return (unsigned)(0x3B1 + i);
        if (greek_upper[i] && strcmp(greek_upper[i], buf) == 0) return (unsigned)(0x391 + i);
    }
    for (i = 0; misc_names[i].name; i++)
        if (strcmp(misc_names[i].name, buf) == 0) return misc_names[i].cp;
    return 0;
}

static size_t utf8_put(char *o, unsigned cp)
{
    if (cp < 0x80) {
        o[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        o[0] = (char)(0xC0 | (cp >> 6));
        o[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        o[0] = (char)(0xE0 | (cp >> 12));
        o[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        o[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    o[0] = (char)(0xF0 | (cp >> 18));
    o[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    o[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    o[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* Glyph name -> UTF-8 (max 11 bytes + NUL). Handles "uniXXXXYYYY", "uXXXX",
   suffixes (".sc") and ligatures ("f_f_i"). Returns the length, 0 if unknown. */
static size_t glyph_utf8(const char *name, char out[12])
{
    size_t n = 0, len;
    const char *dot = strchr(name, '.'), *p, *end;
    if (dot == name) return 0; /* .notdef */
    len = dot ? (size_t)(dot - name) : strlen(name);
    end = name + len;
    if (len > 3 && memcmp(name, "uni", 3) == 0 && (len - 3) % 4 == 0 && len > 7) {
        for (p = name + 3; p + 4 <= end; p += 4) {
            unsigned v = 0;
            int k, ok = 1;
            for (k = 0; k < 4; k++) {
                int h = hexval(p[k]);
                if (h < 0) ok = 0;
                v = v * 16 + (unsigned)(h < 0 ? 0 : h);
            }
            if (!ok || n + 4 > 11) return 0;
            n += utf8_put(out + n, v);
        }
        out[n] = 0;
        return n;
    }
    p = name;
    while (p < end) {
        const char *us = memchr(p, '_', (size_t)(end - p));
        const char *ce = us ? us : end;
        unsigned cp = glyph_cp1(p, (size_t)(ce - p));
        if (!cp || n + 4 > 11) return 0;
        n += utf8_put(out + n, cp);
        p = us ? us + 1 : end;
    }
    out[n] = 0;
    return n;
}

enum { ENC_STD, ENC_WIN, ENC_MAC };

static const unsigned short winansi_80[32] = {
    0x20AC, 0x0000, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x0000, 0x017D, 0x0000,
    0x0000, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x0000, 0x017E, 0x0178};
static const unsigned short macroman_80[128] = {
    0x00C4, 0x00C5, 0x00C7, 0x00C9, 0x00D1, 0x00D6, 0x00DC, 0x00E1,
    0x00E0, 0x00E2, 0x00E4, 0x00E3, 0x00E5, 0x00E7, 0x00E9, 0x00E8,
    0x00EA, 0x00EB, 0x00ED, 0x00EC, 0x00EE, 0x00EF, 0x00F1, 0x00F3,
    0x00F2, 0x00F4, 0x00F6, 0x00F5, 0x00FA, 0x00F9, 0x00FB, 0x00FC,
    0x2020, 0x00B0, 0x00A2, 0x00A3, 0x00A7, 0x2022, 0x00B6, 0x00DF,
    0x00AE, 0x00A9, 0x2122, 0x00B4, 0x00A8, 0x2260, 0x00C6, 0x00D8,
    0x221E, 0x00B1, 0x2264, 0x2265, 0x00A5, 0x00B5, 0x2202, 0x2211,
    0x220F, 0x03C0, 0x222B, 0x00AA, 0x00BA, 0x03A9, 0x00E6, 0x00F8,
    0x00BF, 0x00A1, 0x00AC, 0x221A, 0x0192, 0x2248, 0x2206, 0x00AB,
    0x00BB, 0x2026, 0x00A0, 0x00C0, 0x00C3, 0x00D5, 0x0152, 0x0153,
    0x2013, 0x2014, 0x201C, 0x201D, 0x2018, 0x2019, 0x00F7, 0x25CA,
    0x00FF, 0x0178, 0x2044, 0x00A4, 0x2039, 0x203A, 0xFB01, 0xFB02,
    0x2021, 0x00B7, 0x201A, 0x201E, 0x2030, 0x00C2, 0x00CA, 0x00C1,
    0x00CB, 0x00C8, 0x00CD, 0x00CE, 0x00CF, 0x00CC, 0x00D3, 0x00D4,
    0x0000, 0x00D2, 0x00DA, 0x00DB, 0x00D9, 0x0131, 0x02C6, 0x02DC,
    0x00AF, 0x02D8, 0x02D9, 0x02DA, 0x00B8, 0x02DD, 0x02DB, 0x02C7};
static const unsigned short standard_hi[][2] = {
    {0xA1, 0x00A1}, {0xA2, 0x00A2}, {0xA3, 0x00A3}, {0xA4, 0x2044}, {0xA5, 0x00A5},
    {0xA6, 0x0192}, {0xA7, 0x00A7}, {0xA8, 0x00A4}, {0xA9, 0x0027}, {0xAA, 0x201C},
    {0xAB, 0x00AB}, {0xAC, 0x2039}, {0xAD, 0x203A}, {0xAE, 0xFB01}, {0xAF, 0xFB02},
    {0xB1, 0x2013}, {0xB2, 0x2020}, {0xB3, 0x2021}, {0xB4, 0x00B7}, {0xB6, 0x00B6},
    {0xB7, 0x2022}, {0xB8, 0x201A}, {0xB9, 0x201E}, {0xBA, 0x201D}, {0xBB, 0x00BB},
    {0xBC, 0x2026}, {0xBD, 0x2030}, {0xBF, 0x00BF}, {0xC1, 0x0060}, {0xC2, 0x00B4},
    {0xC3, 0x02C6}, {0xC4, 0x02DC}, {0xC5, 0x00AF}, {0xC6, 0x02D8}, {0xC7, 0x02D9},
    {0xC8, 0x00A8}, {0xCA, 0x02DA}, {0xCB, 0x00B8}, {0xCD, 0x02DD}, {0xCE, 0x02DB},
    {0xCF, 0x02C7}, {0xD0, 0x2014}, {0xE1, 0x00C6}, {0xE3, 0x00AA}, {0xE8, 0x0141},
    {0xE9, 0x00D8}, {0xEA, 0x0152}, {0xEB, 0x00BA}, {0xF1, 0x00E6}, {0xF5, 0x0131},
    {0xF8, 0x0142}, {0xF9, 0x00F8}, {0xFA, 0x0153}, {0xFB, 0x00DF}, {0, 0}};

static unsigned enc_cp(int which, int code)
{
    int i;
    if (code < 0x20 || code == 0x7F || code > 0xFF) return 0;
    if (code < 0x7F) {
        if (which == ENC_STD && code == 0x27) return 0x2019;
        if (which == ENC_STD && code == 0x60) return 0x2018;
        return (unsigned)code;
    }
    if (which == ENC_WIN) return code < 0xA0 ? winansi_80[code - 0x80] : (unsigned)code;
    if (which == ENC_MAC) return macroman_80[code - 0x80];
    for (i = 0; standard_hi[i][0]; i++)
        if (standard_hi[i][0] == code) return standard_hi[i][1];
    return 0;
}

static void set_base_encoding(font_t *f, int which)
{
    int c;
    for (c = 0; c < 256; c++) {
        unsigned cp = enc_cp(which, c);
        size_t n = cp ? utf8_put(f->enc[c], cp) : 0;
        f->enc[c][n] = 0;
    }
}

/* ------------------------------------------------------------------ fonts */

static void map_add(font_t *f, unsigned lo, unsigned hi, const unsigned short *u, unsigned n)
{
    cmrange *r;
    if (n == 0 || n > 64 || f->nmap >= PDF_MAX_CMAP || hi < lo) return;
    if (f->nmap == f->capmap) {
        f->capmap = f->capmap ? f->capmap * 2 : 64;
        f->map = (cmrange *)xrealloc(f->map, sizeof(cmrange) * (size_t)f->capmap);
    }
    if (f->npool + n > f->cappool) {
        while (f->npool + n > f->cappool) f->cappool = f->cappool ? f->cappool * 2 : 256;
        f->pool = (unsigned short *)xrealloc(f->pool, sizeof(unsigned short) * f->cappool);
    }
    memcpy(f->pool + f->npool, u, sizeof(unsigned short) * n);
    r = &f->map[f->nmap++];
    r->lo = lo;
    r->hi = hi;
    r->off = f->npool;
    r->n = (unsigned short)n;
    f->npool += n;
}

static int str_code(const pobj *o, unsigned *code)
{
    size_t i;
    unsigned v = 0;
    if (!o || o->t != T_STR || o->len == 0 || o->len > 4) return 0;
    for (i = 0; i < o->len; i++) v = (v << 8) | (unsigned char)o->s[i];
    *code = v;
    return (int)o->len;
}

/* Destination of a bfchar/bfrange entry as UTF-16 units. */
static unsigned dst_units(const pobj *o, unsigned short *u)
{
    unsigned n = 0;
    size_t i;
    if (o->t == T_STR) {
        if (o->len == 1) {
            u[0] = (unsigned char)o->s[0];
            return 1;
        }
        for (i = 0; i + 1 < o->len && n < 64; i += 2)
            u[n++] = (unsigned short)(((unsigned char)o->s[i] << 8) | (unsigned char)o->s[i + 1]);
        return n;
    }
    if (o->t == T_NAME) {
        char t[12];
        size_t k, m = glyph_utf8(o->s, t);
        /* only BMP code points from names; decode the UTF-8 back */
        for (k = 0; k < m && n < 64;) {
            unsigned char c = (unsigned char)t[k];
            unsigned cp;
            if (c < 0x80) { cp = c; k++; }
            else if (c < 0xE0 && k + 1 < m) { cp = ((c & 0x1Fu) << 6) | (t[k + 1] & 0x3Fu); k += 2; }
            else if (k + 2 < m) {
                cp = ((c & 0x0Fu) << 12) | ((t[k + 1] & 0x3Fu) << 6) | (t[k + 2] & 0x3Fu);
                k += 3;
            } else break;
            u[n++] = (unsigned short)cp;
        }
    }
    return n;
}

static int cmr_cmp(const void *a, const void *b)
{
    const cmrange *x = (const cmrange *)a, *y = (const cmrange *)b;
    if (x->lo != y->lo) return x->lo < y->lo ? -1 : 1;
    return 0;
}

static void parse_cmap(const unsigned char *p, size_t n, font_t *f, int to_unicode)
{
    arena_t A;
    lex_t lx;
    vec_t v;
    unsigned short u[64];
    memset(&A, 0, sizeof A);
    lx.p = p;
    lx.end = p + n;
    lx.A = &A;
    lx.content = 1;
    vec_init(&v);
    for (;;) {
        pobj *o = parse_obj(&lx, 0);
        int i;
        if (!o) break;
        if (o->t != T_OP) {
            if (v.n < 1000000) vec_push(&v, o);
            continue;
        }
        if (!strcmp(o->s, "endcodespacerange")) {
            for (i = 0; i + 1 < v.n && f->ncs < 16; i += 2) {
                unsigned lo, hi;
                int nb = str_code(v.v[i], &lo);
                if (nb && str_code(v.v[i + 1], &hi) == nb) {
                    f->cs_nb[f->ncs] = (unsigned char)nb;
                    f->cs_lo[f->ncs] = lo;
                    f->cs_hi[f->ncs] = hi;
                    f->ncs++;
                }
            }
        } else if (to_unicode && !strcmp(o->s, "endbfchar")) {
            for (i = 0; i + 1 < v.n; i += 2) {
                unsigned c, k;
                if (!str_code(v.v[i], &c)) continue;
                k = dst_units(v.v[i + 1], u);
                map_add(f, c, c, u, k);
            }
        } else if (to_unicode && !strcmp(o->s, "endbfrange")) {
            for (i = 0; i + 2 < v.n; i += 3) {
                unsigned lo, hi, k;
                pobj *dst = v.v[i + 2];
                if (!str_code(v.v[i], &lo) || !str_code(v.v[i + 1], &hi) || hi < lo) continue;
                if (dst->t == T_ARR) {
                    int j;
                    for (j = 0; j < dst->n && lo + (unsigned)j <= hi; j++) {
                        k = dst_units(dst->items[j], u);
                        map_add(f, lo + (unsigned)j, lo + (unsigned)j, u, k);
                    }
                } else {
                    k = dst_units(dst, u);
                    map_add(f, lo, hi, u, k);
                }
            }
        }
        v.n = 0;
        arena_reset(&A);
    }
    if (v.v != v.local) free(v.v);
    arena_free(&A);
    if (f->nmap > 1) qsort(f->map, (size_t)f->nmap, sizeof(cmrange), cmr_cmp);
}

static const cmrange *map_find(const font_t *f, unsigned code)
{
    int lo = 0, hi = f->nmap - 1, best = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (f->map[mid].lo <= code) {
            best = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    /* a few entries back in case of overlapping ranges */
    for (lo = best; lo >= 0 && lo > best - 4; lo--)
        if (f->map[lo].lo <= code && code <= f->map[lo].hi) return &f->map[lo];
    return NULL;
}

static int cw_cmp(const void *a, const void *b)
{
    const cwidth *x = (const cwidth *)a, *y = (const cwidth *)b;
    if (x->lo != y->lo) return x->lo < y->lo ? -1 : 1;
    return 0;
}

static void parse_cid_widths(doc_t *d, font_t *f, pobj *w)
{
    int i = 0, cap = 0;
    if (!w || w->t != T_ARR) return;
    while (i < w->n) {
        pobj *a = res(d, w->items[i]), *b = i + 1 < w->n ? res(d, w->items[i + 1]) : NULL;
        if (!a || a->t != T_NUM || a->num < 0 || !b) break;
        if (b->t == T_ARR) {
            int j;
            for (j = 0; j < b->n; j++) {
                if (f->ncw == cap) {
                    cap = cap ? cap * 2 : 64;
                    f->cw = (cwidth *)xrealloc(f->cw, sizeof(cwidth) * (size_t)cap);
                }
                f->cw[f->ncw].lo = f->cw[f->ncw].hi = (unsigned)a->num + (unsigned)j;
                f->cw[f->ncw].w = num_or(d, b->items[j], f->dw);
                f->ncw++;
            }
            i += 2;
        } else if (b->t == T_NUM && b->num >= a->num && i + 2 < w->n) {
            if (f->ncw == cap) {
                cap = cap ? cap * 2 : 64;
                f->cw = (cwidth *)xrealloc(f->cw, sizeof(cwidth) * (size_t)cap);
            }
            f->cw[f->ncw].lo = (unsigned)a->num;
            f->cw[f->ncw].hi = (unsigned)b->num;
            f->cw[f->ncw].w = num_or(d, w->items[i + 2], f->dw);
            f->ncw++;
            i += 3;
        } else {
            break;
        }
        if (f->ncw > 1000000) break;
    }
    if (f->ncw > 1) qsort(f->cw, (size_t)f->ncw, sizeof(cwidth), cw_cmp);
}

static double glyph_width(const font_t *f, unsigned code)
{
    if (f->type0) {
        int lo = 0, hi = f->ncw - 1;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            if (f->cw[mid].hi < code) lo = mid + 1;
            else if (f->cw[mid].lo > code) hi = mid - 1;
            else return f->cw[mid].w;
        }
        return f->dw;
    }
    return code < 256 ? f->w[code] : f->dw;
}

/* Built-in encoding of an embedded Type 1 font program ("dup 65 /A put"). */
static int type1_builtin(doc_t *d, font_t *f, pobj *ff)
{
    buf_t b;
    const unsigned char *e, *x;
    lex_t lx;
    arena_t A;
    double lastnum = -1;
    char lastname[64];
    int got = 0;
    buf_init(&b);
    if (stream_decode(d, ff, &b) != 0 || b.len == 0) {
        buf_free(&b);
        return 0;
    }
    x = memfind((const unsigned char *)b.p, b.len, "eexec", 5);
    if (!x) x = (const unsigned char *)b.p + b.len;
    e = memfind((const unsigned char *)b.p, (size_t)(x - (const unsigned char *)b.p), "/Encoding", 9);
    if (!e) {
        buf_free(&b);
        return 0;
    }
    if ((size_t)(x - e) > 30 && memfind(e, 30, "StandardEncoding", 16)) {
        buf_free(&b);
        set_base_encoding(f, ENC_STD);
        return 1;
    }
    memset(&A, 0, sizeof A);
    lx.p = e + 9;
    lx.end = x;
    lx.A = &A;
    lx.content = 1;
    lastname[0] = 0;
    for (;;) {
        pobj *o = parse_obj(&lx, 0);
        if (!o) break;
        if (o->t == T_NUM) {
            lastnum = o->num;
            lastname[0] = 0;
        } else if (o->t == T_NAME) {
            tc_strlcpy(lastname, o->s, sizeof lastname);
        } else if (o->t == T_OP) {
            if (!strcmp(o->s, "put")) {
                if (!got) {
                    memset(f->enc, 0, sizeof f->enc);
                    got = 1;
                }
                if (lastnum >= 0 && lastnum < 256 && lastname[0])
                    glyph_utf8(lastname, f->enc[(int)lastnum]);
            } else if (!strcmp(o->s, "readonly") || !strcmp(o->s, "def")) {
                if (got) break;
            }
        }
        arena_reset(&A);
    }
    arena_free(&A);
    buf_free(&b);
    return got;
}

static int name_base_enc(const pobj *o)
{
    if (is_name(o, "WinAnsiEncoding")) return ENC_WIN;
    if (is_name(o, "MacRomanEncoding")) return ENC_MAC;
    if (is_name(o, "StandardEncoding") || is_name(o, "MacExpertEncoding")) return ENC_STD;
    return -1;
}

/* ------------------------------------------------------------------ TrueType cmap */

static unsigned rd16(const unsigned char *p) { return ((unsigned)p[0] << 8) | p[1]; }
static unsigned long rd32(const unsigned char *p)
{
    return ((unsigned long)p[0] << 24) | ((unsigned long)p[1] << 16) | ((unsigned long)p[2] << 8) | p[3];
}

static void gid_set(font_t *f, unsigned long gid, unsigned long cp)
{
    if (gid == 0 || gid > 0xFFFF || cp == 0 || cp > 0x10FFFF) return;
    if (!f->gid2u[gid]) f->gid2u[gid] = (unsigned)cp;
}

/* Reverse the Unicode cmap of an embedded TrueType font: glyph id -> code point. */
static void tt_cmap(doc_t *d, font_t *f, pobj *ff)
{
    buf_t b;
    const unsigned char *p, *cm = NULL, *best = NULL;
    size_t n, cmlen = 0, bestlen = 0;
    unsigned nt, i, nsub;
    int bestscore = 0, symbol = 0, bestsym = 0;
    buf_init(&b);
    if (stream_decode(d, ff, &b) != 0 || b.len < 12) goto out;
    p = (const unsigned char *)b.p;
    n = b.len;
    nt = rd16(p + 4);
    for (i = 0; i < nt && 12 + 16 * (size_t)i + 16 <= n; i++) {
        const unsigned char *r = p + 12 + 16 * i;
        unsigned long off = rd32(r + 8), len = rd32(r + 12);
        if (memcmp(r, "cmap", 4) == 0 && off < n && len <= n - off) {
            cm = p + off;
            cmlen = len;
        }
    }
    if (!cm || cmlen < 4) goto out;
    nsub = rd16(cm + 2);
    for (i = 0; i < nsub && 4 + 8 * (size_t)i + 8 <= cmlen; i++) {
        const unsigned char *r = cm + 4 + 8 * i;
        unsigned pid = rd16(r), eid = rd16(r + 2), fmt;
        unsigned long so = rd32(r + 4);
        int score = 0;
        if (so + 4 > cmlen) continue;
        fmt = rd16(cm + so);
        symbol = 0;
        if (fmt == 12 && (pid == 0 || (pid == 3 && eid == 10))) score = 4;
        else if (fmt == 4 && (pid == 0 || (pid == 3 && eid == 1))) score = 3;
        else if (fmt == 4 && pid == 3 && eid == 0) { score = 2; symbol = 1; }
        if (score > bestscore) {
            bestscore = score;
            best = cm + so;
            bestlen = cmlen - so;
            bestsym = symbol;
        }
    }
    if (!best) goto out;
    f->gid2u = (unsigned *)xcalloc(65536, sizeof(unsigned));
    if (rd16(best) == 4) {
        unsigned segx2, seg, k;
        size_t tlen;
        if (bestlen < 14) goto out;
        tlen = rd16(best + 2);
        if (tlen > bestlen || tlen < 14) tlen = bestlen;
        segx2 = rd16(best + 6);
        seg = segx2 / 2;
        if (16 + 4 * (size_t)segx2 > tlen) goto out;
        for (k = 0; k < seg; k++) {
            unsigned end = rd16(best + 14 + 2 * k), start = rd16(best + 16 + segx2 + 2 * k);
            unsigned delta = rd16(best + 16 + 2 * segx2 + 2 * k);
            size_t roff_at = 16 + 3 * (size_t)segx2 + 2 * k;
            unsigned roff = rd16(best + roff_at), c;
            if (start > end) continue;
            for (c = start; c <= end && c != 0xFFFF; c++) {
                unsigned long g, cp = c;
                if (roff == 0) {
                    g = (c + delta) & 0xFFFF;
                } else {
                    size_t at = roff_at + roff + 2 * (size_t)(c - start);
                    if (at + 2 > tlen) break;
                    g = rd16(best + at);
                    if (g) g = (g + delta) & 0xFFFF;
                }
                if (bestsym && cp >= 0xF020 && cp <= 0xF0FF) cp -= 0xF000;
                gid_set(f, g, cp);
            }
        }
    } else {
        unsigned long ng, k;
        if (bestlen < 16) goto out;
        ng = rd32(best + 12);
        for (k = 0; k < ng && 16 + 12 * (size_t)k + 12 <= bestlen; k++) {
            const unsigned char *g = best + 16 + 12 * k;
            unsigned long s0 = rd32(g), e0 = rd32(g + 4), g0 = rd32(g + 8), c;
            if (e0 < s0 || e0 - s0 > 0x10000) continue;
            for (c = s0; c <= e0; c++) gid_set(f, g0 + (c - s0), c);
        }
    }
out:
    buf_free(&b);
}

static font_t *load_font(doc_t *d, pobj *fd)
{
    font_t *f;
    pobj *sub, *tu, *enc;
    int c;
    if (!is_dict(fd)) return &d->deffont;
    for (f = d->fonts; f; f = f->next)
        if (f->key == fd) return f;
    if (d->nfonts >= PDF_MAX_FONTS) return &d->deffont;
    f = (font_t *)xcalloc(1, sizeof(font_t));
    f->key = fd;
    f->next = d->fonts;
    d->fonts = f;
    d->nfonts++;
    f->scale = 0.001;
    sub = dget(d, fd, "Subtype");
    enc = dget(d, fd, "Encoding");
    if (is_name(sub, "Type0")) {
        pobj *desc = dget(d, fd, "DescendantFonts");
        f->type0 = 1;
        f->dw = 1000;
        f->widths_known = 1;
        if (enc && enc->t == T_NAME) {
            if (!strncmp(enc->s, "Identity", 8)) f->fixed2 = 1;
            else if (!strncmp(enc->s, "Uni", 3) && (strstr(enc->s, "UCS2") || strstr(enc->s, "UTF16"))) {
                f->fixed2 = 1;
                f->unicode_cids = 1;
            }
        } else if (enc && enc->t == T_STREAM) {
            buf_t b;
            buf_init(&b);
            if (stream_decode(d, enc, &b) == 0) parse_cmap((const unsigned char *)b.p, b.len, f, 0);
            buf_free(&b);
        }
        if (desc && desc->t == T_ARR && desc->n > 0) desc = res(d, desc->items[0]);
        if (is_dict(desc)) {
            f->dw = num_or(d, dget_raw(desc, "DW"), 1000);
            parse_cid_widths(d, f, dget(d, desc, "W"));
            if (!f->unicode_cids && !dget_raw(fd, "ToUnicode")) {
                pobj *fdesc = dget(d, desc, "FontDescriptor"), *ff2, *c2g;
                ff2 = is_dict(fdesc) ? dget(d, fdesc, "FontFile2") : NULL;
                if (!ff2 && is_dict(fdesc)) ff2 = dget(d, fdesc, "FontFile3"); /* OpenType */
                if (ff2 && ff2->t == T_STREAM) tt_cmap(d, f, ff2);
                c2g = dget(d, desc, "CIDToGIDMap");
                if (f->gid2u && c2g && c2g->t == T_STREAM) {
                    buf_t b;
                    buf_init(&b);
                    if (stream_decode(d, c2g, &b) == 0 && b.len >= 2) {
                        unsigned k;
                        f->ncid2gid = (unsigned)(b.len / 2 > 0x10000 ? 0x10000 : b.len / 2);
                        f->cid2gid = (unsigned short *)xmalloc(sizeof(unsigned short) * f->ncid2gid);
                        for (k = 0; k < f->ncid2gid; k++)
                            f->cid2gid[k] = (unsigned short)rd16((const unsigned char *)b.p + 2 * k);
                    }
                    buf_free(&b);
                }
            }
        }
    } else {
        pobj *widths = dget(d, fd, "Widths"), *desc = dget(d, fd, "FontDescriptor");
        int fc = (int)num_or(d, dget_raw(fd, "FirstChar"), 0), base;
        double missing = num_or(d, dget_raw(desc, "MissingWidth"), 0);
        if (is_name(sub, "Type3")) {
            pobj *fm = dget(d, fd, "FontMatrix");
            if (fm && fm->t == T_ARR && fm->n > 0) {
                double s = num_or(d, fm->items[0], 0.001);
                if (s > 0 && s < 10) f->scale = s;
            }
        }
        f->dw = missing > 0 ? missing : 500;
        for (c = 0; c < 256; c++) f->w[c] = f->dw;
        if (widths && widths->t == T_ARR) {
            int i;
            f->widths_known = 1;
            for (i = 0; i < widths->n; i++)
                if (fc + i >= 0 && fc + i < 256) f->w[fc + i] = num_or(d, widths->items[i], f->dw);
        }
        /* encoding: base, then /Differences */
        base = name_base_enc(enc);
        if (base < 0 && is_dict(enc)) base = name_base_enc(dget(d, enc, "BaseEncoding"));
        if (base >= 0) {
            set_base_encoding(f, base);
        } else {
            pobj *ff = is_dict(desc) ? dget(d, desc, "FontFile") : NULL;
            if (!(is_name(sub, "Type1") && ff && type1_builtin(d, f, ff)))
                set_base_encoding(f, is_name(sub, "TrueType") ? ENC_WIN : ENC_STD);
        }
        if (is_dict(enc)) {
            pobj *diff = dget(d, enc, "Differences");
            if (diff && diff->t == T_ARR) {
                int i, code = 0;
                for (i = 0; i < diff->n; i++) {
                    pobj *it = res(d, diff->items[i]);
                    if (!it) continue;
                    if (it->t == T_NUM) code = (int)it->num;
                    else if (it->t == T_NAME) {
                        if (code >= 0 && code < 256) {
                            f->enc[code][0] = 0;
                            glyph_utf8(it->s, f->enc[code]);
                        }
                        code++;
                    }
                }
            }
        }
    }
    tu = dget(d, fd, "ToUnicode");
    if (tu && tu->t == T_STREAM) {
        buf_t b;
        buf_init(&b);
        if (stream_decode(d, tu, &b) == 0) parse_cmap((const unsigned char *)b.p, b.len, f, 1);
        buf_free(&b);
    }
    return f;
}

static void free_fonts(doc_t *d)
{
    font_t *f = d->fonts;
    while (f) {
        font_t *n = f->next;
        free(f->map);
        free(f->pool);
        free(f->cw);
        free(f->gid2u);
        free(f->cid2gid);
        free(f);
        f = n;
    }
    d->fonts = NULL;
}

/* ------------------------------------------------------------------ text output */

static void out_space(doc_t *d)
{
    buf_t *o = d->out;
    if (o->len <= d->page_start) return;
    if (o->p[o->len - 1] == ' ' || o->p[o->len - 1] == '\n') return;
    buf_putc(o, ' ');
}

static void out_newline(doc_t *d, int para)
{
    buf_t *o = d->out;
    if (o->len <= d->page_start) return;
    while (o->len > d->page_start && o->p[o->len - 1] == ' ') o->len--; /* trailing spaces */
    o->p[o->len] = 0;
    if (o->len > d->page_start && o->p[o->len - 1] != '\n') buf_putc(o, '\n');
    if (para && o->len >= d->page_start + 2 && o->p[o->len - 2] != '\n') buf_putc(o, '\n');
}

static void out_cp(doc_t *d, unsigned cp)
{
    char t[4];
    if (cp == 0 || cp == 0xFEFF || cp == 0xFFFD || (cp >= 0xD800 && cp <= 0xDFFF)) return;
    if (cp == '\t' || cp == '\n' || cp == '\r' || cp == 0xA0) {
        out_space(d);
        return;
    }
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) return;
    if (cp == 0xAD) cp = '-';
    if (cp >= 0xFB00 && cp <= 0xFB06) {
        static const char *const lig[] = {"ff", "fi", "fl", "ffi", "ffl", "st", "st"};
        buf_puts(d->out, lig[cp - 0xFB00]);
        d->visible++;
        return;
    }
    if (cp == ' ') {
        out_space(d);
        return;
    }
    buf_append(d->out, t, utf8_put(t, cp));
    d->visible++;
}

static void out_utf8(doc_t *d, const char *s)
{
    while (*s) {
        unsigned char c = (unsigned char)*s;
        unsigned cp;
        int k, n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        cp = n == 1 ? c : n == 2 ? (c & 0x1Fu) : n == 3 ? (c & 0x0Fu) : (c & 0x07u);
        for (k = 1; k < n && s[k]; k++) cp = (cp << 6) | ((unsigned char)s[k] & 0x3Fu);
        out_cp(d, cp);
        s += k;
    }
}

/* Emit the text of one character code. */
static void emit_code(doc_t *d, const font_t *f, unsigned code)
{
    if (f->nmap) {
        const cmrange *r = map_find(f, code);
        if (r) {
            const unsigned short *u = f->pool + r->off;
            unsigned i;
            for (i = 0; i < r->n; i++) {
                unsigned cp = u[i];
                if (i == r->n - 1) cp = (cp + (code - r->lo)) & 0xFFFF;
                if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < r->n) {
                    unsigned lo = u[i + 1];
                    if (i + 1 == (unsigned)r->n - 1) lo = (lo + (code - r->lo)) & 0xFFFF;
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        out_cp(d, 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00));
                        i++;
                        continue;
                    }
                }
                out_cp(d, cp);
            }
            return;
        }
    }
    if (f->unicode_cids) {
        out_cp(d, code);
        return;
    }
    if (f->gid2u) {
        unsigned gid = f->cid2gid ? (code < f->ncid2gid ? f->cid2gid[code] : 0) : code;
        if (gid < 65536 && f->gid2u[gid]) {
            out_cp(d, f->gid2u[gid]);
            return;
        }
    }
    if (!f->type0 && code < 32) return; /* control codes in simple fonts: not text */
    if (!f->type0 && code < 256 && f->enc[code][0]) {
        out_utf8(d, f->enc[code]);
        return;
    }
    if (!f->type0 && code == 32) { /* space without an encoding entry */
        out_space(d);
        return;
    }
    d->unmapped++;
}

/* ------------------------------------------------------------------ content interpreter */

typedef struct {
    double a, b, c, d, e, f;
} mat_t;

typedef struct {
    mat_t ctm;
    font_t *font;
    double fs, tc, tw, th, tl;
} gs_t;

typedef struct {
    doc_t *d;
    pobj *res;
    gs_t gs, stack[32];
    int sp, depth;
    mat_t tm, tlm;
} interp_t;

static const mat_t ident = {1, 0, 0, 1, 0, 0};

static mat_t mmul(const mat_t *A, const mat_t *B)
{
    mat_t r;
    r.a = A->a * B->a + A->b * B->c;
    r.b = A->a * B->b + A->b * B->d;
    r.c = A->c * B->a + A->d * B->c;
    r.d = A->c * B->b + A->d * B->d;
    r.e = A->e * B->a + A->f * B->c + B->e;
    r.f = A->e * B->b + A->f * B->d + B->f;
    return r;
}

static double opnum(pobj **ops, int nops, int k, int need)
{
    /* k-th of the last `need` operands */
    int i = nops - need + k;
    if (i < 0 || i >= nops || ops[i]->t != T_NUM) return 0;
    return ops[i]->num;
}

static void td(interp_t *I, double tx, double ty)
{
    I->tlm.e += tx * I->tlm.a + ty * I->tlm.c;
    I->tlm.f += tx * I->tlm.b + ty * I->tlm.d;
    I->tm = I->tlm;
}

static void advance(interp_t *I, double tx)
{
    I->tm.e += tx * I->tm.a;
    I->tm.f += tx * I->tm.b;
}

static void show(interp_t *I, const unsigned char *s, size_t n)
{
    doc_t *d = I->d;
    font_t *f = I->gs.font ? I->gs.font : &d->deffont;
    mat_t M = mmul(&I->tm, &I->gs.ctm), E;
    double fs = I->gs.fs, size, ux, uy, nn;
    size_t i = 0;
    size = xabs(fs) * norm(M.c, M.d);
    if (size <= 0) size = xabs(fs) * norm(M.a, M.b);
    if (size <= 0) size = 1;
    nn = norm(M.a, M.b);
    ux = nn > 0 ? M.a / nn : 1;
    uy = nn > 0 ? M.b / nn : 0;
    if (d->have_last) {
        double dx = M.e - d->lx, dy = M.f - d->ly;
        double along = dx * ux + dy * uy, across = -dx * uy + dy * ux;
        double sz = size > d->lsize ? size : d->lsize;
        double thr = (f->widths_known && d->last_known) ? 0.15 : 0.3;
        if (xabs(across) > 0.5 * sz) out_newline(d, xabs(across) > 2.2 * sz);
        else if (along > thr * sz || along < -2 * sz) out_space(d);
    }
    while (i < n) {
        unsigned code = 0;
        int nb = 0, k;
        if (f->type0 && f->ncs && !f->fixed2) {
            for (k = 0; k < f->ncs && !nb; k++) {
                int L = f->cs_nb[k], j;
                unsigned v = 0;
                if (i + (size_t)L > n) continue;
                for (j = 0; j < L; j++) v = (v << 8) | s[i + (size_t)j];
                if (v >= f->cs_lo[k] && v <= f->cs_hi[k]) {
                    nb = L;
                    code = v;
                }
            }
        }
        if (!nb) {
            nb = f->type0 ? 2 : 1;
            if (i + (size_t)nb > n) nb = (int)(n - i);
            for (k = 0; k < nb; k++) code = (code << 8) | s[i + (size_t)k];
        }
        i += (size_t)nb;
        emit_code(d, f, code);
        advance(I, (glyph_width(f, code) * f->scale * fs + I->gs.tc +
                    (nb == 1 && code == 32 ? I->gs.tw : 0)) * I->gs.th);
    }
    E = mmul(&I->tm, &I->gs.ctm);
    d->lx = E.e;
    d->ly = E.f;
    d->lsize = size;
    d->have_last = 1;
    d->last_known = f->widths_known;
}

static void kern(interp_t *I, double n)
{
    doc_t *d = I->d;
    mat_t E;
    advance(I, -n / 1000.0 * I->gs.fs * I->gs.th);
    if (n < -200) out_space(d);
    if (d->have_last) {
        E = mmul(&I->tm, &I->gs.ctm);
        d->lx = E.e;
        d->ly = E.f;
    }
}

static void run_content(doc_t *d, const unsigned char *p, size_t n, pobj *res, const gs_t *gs,
                        int depth);

static void do_xobject(interp_t *I, const char *name)
{
    doc_t *d = I->d;
    pobj *xo = dget(d, I->res, "XObject"), *s;
    fcache *c;
    gs_t gs;
    pobj *m, *fres;
    if (!xo || I->depth >= PDF_MAX_FORM_DEPTH) return;
    s = dget(d, xo, name);
    if (!s || s->t != T_STREAM || !is_name(dget(d, s, "Subtype"), "Form")) return;
    for (c = d->forms; c; c = c->next)
        if (c->key == s) break;
    if (!c) {
        c = (fcache *)xcalloc(1, sizeof(fcache));
        c->key = s;
        buf_init(&c->data);
        stream_decode(d, s, &c->data);
        c->next = d->forms;
        d->forms = c;
    }
    gs = I->gs;
    m = dget(d, s, "Matrix");
    if (m && m->t == T_ARR && m->n == 6) {
        mat_t M;
        M.a = num_or(d, m->items[0], 1);
        M.b = num_or(d, m->items[1], 0);
        M.c = num_or(d, m->items[2], 0);
        M.d = num_or(d, m->items[3], 1);
        M.e = num_or(d, m->items[4], 0);
        M.f = num_or(d, m->items[5], 0);
        gs.ctm = mmul(&M, &I->gs.ctm);
    }
    fres = dget(d, s, "Resources");
    run_content(d, (const unsigned char *)c->data.p, c->data.len, is_dict(fres) ? fres : I->res,
                &gs, I->depth + 1);
}

static void skip_inline_image(lex_t *lx)
{
    int k;
    const unsigned char *q;
    for (k = 0; k < 4096; k++) {
        pobj *o = parse_obj(lx, 0);
        if (!o) return;
        if (o->t == T_OP && !strcmp(o->s, "ID")) break;
    }
    if (lx->p < lx->end) lx->p++; /* the single whitespace after ID */
    for (q = lx->p; q + 2 <= lx->end; q++) {
        if (q[0] == 'E' && q[1] == 'I' && (q == lx->p || is_ws(q[-1])) &&
            (q + 2 == lx->end || is_ws(q[2]) || is_delim(q[2]))) {
            lx->p = q + 2;
            return;
        }
    }
    lx->p = lx->end;
}

static void set_font(interp_t *I, const char *name, double size)
{
    doc_t *d = I->d;
    pobj *fonts = dget(d, I->res, "Font");
    pobj *fd = fonts ? dget(d, fonts, name) : NULL;
    I->gs.font = fd ? load_font(d, fd) : &d->deffont;
    I->gs.fs = size;
}

static void run_content(doc_t *d, const unsigned char *p, size_t n, pobj *res, const gs_t *gs,
                        int depth)
{
    interp_t *I = (interp_t *)xcalloc(1, sizeof(interp_t));
    lex_t lx;
    pobj *ops[PDF_MAX_OPERANDS];
    int nops = 0;
    I->d = d;
    I->res = res;
    I->gs = *gs;
    I->depth = depth;
    I->tm = I->tlm = ident;
    lx.p = p;
    lx.end = p + n;
    lx.A = &d->T;
    lx.content = 1;
    while (!d->truncated) {
        pobj *o = parse_obj(&lx, 0);
        const char *op;
        if (!o) break;
        if (o->t != T_OP) {
            if (nops < PDF_MAX_OPERANDS) ops[nops++] = o;
            continue;
        }
        if (++d->ops > PDF_MAX_OPS) {
            d->truncated = 1;
            break;
        }
        op = o->s;
        switch (op[0]) {
        case 'q':
            if (!op[1] && I->sp < 32) I->stack[I->sp++] = I->gs;
            break;
        case 'Q':
            if (!op[1] && I->sp > 0) I->gs = I->stack[--I->sp];
            break;
        case 'c':
            if (!strcmp(op, "cm") && nops >= 6) {
                mat_t M;
                M.a = opnum(ops, nops, 0, 6);
                M.b = opnum(ops, nops, 1, 6);
                M.c = opnum(ops, nops, 2, 6);
                M.d = opnum(ops, nops, 3, 6);
                M.e = opnum(ops, nops, 4, 6);
                M.f = opnum(ops, nops, 5, 6);
                I->gs.ctm = mmul(&M, &I->gs.ctm);
            }
            break;
        case 'B':
            if (!strcmp(op, "BT")) I->tm = I->tlm = ident;
            else if (!strcmp(op, "BI")) skip_inline_image(&lx);
            break;
        case 'D':
            if (!strcmp(op, "Do") && nops >= 1 && ops[nops - 1]->t == T_NAME) {
                char nm[128];
                tc_strlcpy(nm, ops[nops - 1]->s, sizeof nm);
                do_xobject(I, nm);
            }
            break;
        case 'T':
            if (op[1] == 0 || op[2] != 0) break;
            switch (op[1]) {
            case 'f':
                if (nops >= 2 && ops[nops - 2]->t == T_NAME) {
                    char nm[128];
                    double sz = opnum(ops, nops, 1, 2);
                    tc_strlcpy(nm, ops[nops - 2]->s, sizeof nm);
                    set_font(I, nm, sz);
                }
                break;
            case 'c': if (nops >= 1) I->gs.tc = opnum(ops, nops, 0, 1); break;
            case 'w': if (nops >= 1) I->gs.tw = opnum(ops, nops, 0, 1); break;
            case 'z': if (nops >= 1) I->gs.th = opnum(ops, nops, 0, 1) / 100.0; break;
            case 'L': if (nops >= 1) I->gs.tl = opnum(ops, nops, 0, 1); break;
            case 'd':
                if (nops >= 2) td(I, opnum(ops, nops, 0, 2), opnum(ops, nops, 1, 2));
                break;
            case 'D':
                if (nops >= 2) {
                    I->gs.tl = -opnum(ops, nops, 1, 2);
                    td(I, opnum(ops, nops, 0, 2), opnum(ops, nops, 1, 2));
                }
                break;
            case 'm':
                if (nops >= 6) {
                    I->tlm.a = opnum(ops, nops, 0, 6);
                    I->tlm.b = opnum(ops, nops, 1, 6);
                    I->tlm.c = opnum(ops, nops, 2, 6);
                    I->tlm.d = opnum(ops, nops, 3, 6);
                    I->tlm.e = opnum(ops, nops, 4, 6);
                    I->tlm.f = opnum(ops, nops, 5, 6);
                    I->tm = I->tlm;
                }
                break;
            case '*': td(I, 0, -I->gs.tl); break;
            case 'j':
                if (nops >= 1 && ops[nops - 1]->t == T_STR)
                    show(I, (const unsigned char *)ops[nops - 1]->s, ops[nops - 1]->len);
                break;
            case 'J':
                if (nops >= 1 && ops[nops - 1]->t == T_ARR) {
                    pobj *a = ops[nops - 1];
                    int i;
                    for (i = 0; i < a->n; i++) {
                        pobj *it = a->items[i];
                        if (it->t == T_STR) show(I, (const unsigned char *)it->s, it->len);
                        else if (it->t == T_NUM) kern(I, it->num);
                    }
                }
                break;
            default: break;
            }
            break;
        case '\'':
            if (!op[1]) {
                td(I, 0, -I->gs.tl);
                if (nops >= 1 && ops[nops - 1]->t == T_STR)
                    show(I, (const unsigned char *)ops[nops - 1]->s, ops[nops - 1]->len);
            }
            break;
        case '"':
            if (!op[1] && nops >= 3) {
                I->gs.tw = opnum(ops, nops, 0, 3);
                I->gs.tc = opnum(ops, nops, 1, 3);
                td(I, 0, -I->gs.tl);
                if (ops[nops - 1]->t == T_STR)
                    show(I, (const unsigned char *)ops[nops - 1]->s, ops[nops - 1]->len);
            }
            break;
        default: break;
        }
        nops = 0;
        arena_reset(&d->T);
        if (d->out->len - d->out_start > PDF_MAX_OUT) d->truncated = 1;
    }
    arena_reset(&d->T);
    free(I);
}

/* ------------------------------------------------------------------ pages */

typedef struct {
    pobj *page, *res;
} page_t;

typedef struct {
    page_t *v;
    int n, cap;
} pages_t;

static void add_page(pages_t *ps, pobj *page, pobj *res)
{
    if (ps->n >= PDF_MAX_PAGES) return;
    if (ps->n == ps->cap) {
        ps->cap = ps->cap ? ps->cap * 2 : 64;
        ps->v = (page_t *)xrealloc(ps->v, sizeof(page_t) * (size_t)ps->cap);
    }
    ps->v[ps->n].page = page;
    ps->v[ps->n].res = res;
    ps->n++;
}

static void collect_pages(doc_t *d, pobj *node, pobj *inh, pages_t *ps, int depth)
{
    pobj *kids, *r, *type;
    node = res(d, node);
    if (!node || node->t != T_DICT || node->mark || depth > 64) return;
    node->mark = 1;
    r = dget(d, node, "Resources");
    if (!is_dict(r)) r = inh;
    kids = dget(d, node, "Kids");
    type = dget(d, node, "Type");
    if (kids && kids->t == T_ARR && !is_name(type, "Page")) {
        int i;
        for (i = 0; i < kids->n; i++) collect_pages(d, kids->items[i], r, ps, depth + 1);
    } else if (!kids || is_name(type, "Page")) {
        add_page(ps, node, r);
    }
}

static int seq_cmp(const void *a, const void *b)
{
    const xent *x = (const xent *)a, *y = (const xent *)b;
    if (x->seq != y->seq) return x->seq < y->seq ? -1 : 1;
    return x->num < y->num ? -1 : x->num > y->num;
}

/* No usable page tree: take every /Type /Page object in file order. */
static void pages_fallback(doc_t *d, pages_t *ps)
{
    xent *v = (xent *)xmalloc(sizeof(xent) * (d->nsorted ? d->nsorted : 1));
    size_t i;
    memcpy(v, d->ents, sizeof(xent) * d->nsorted);
    qsort(v, d->nsorted, sizeof(xent), seq_cmp);
    for (i = 0; i < d->nsorted; i++) {
        pobj *o = v[i].obj;
        if (o->t == T_DICT && is_name(dget_raw(o, "Type"), "Page")) {
            pobj *r = dget(d, o, "Resources");
            if (!is_dict(r)) {
                pobj *par = dget(d, o, "Parent");
                int k;
                for (k = 0; k < 32 && is_dict(par) && !is_dict(r); k++) {
                    r = dget(d, par, "Resources");
                    par = dget(d, par, "Parent");
                }
            }
            add_page(ps, o, is_dict(r) ? r : NULL);
        }
    }
    free(v);
}

static void do_page(doc_t *d, page_t *pg, int pageno)
{
    pobj *c = dget(d, pg->page, "Contents");
    buf_t cb;
    gs_t gs;
    int failed = 0;
    buf_printf(d->out, "--- page %d ---\n", pageno);
    d->page_start = d->out->len;
    d->have_last = 0;
    d->visible = 0;
    d->unmapped = 0;
    buf_init(&cb);
    if (c && c->t == T_STREAM) {
        if (stream_decode(d, c, &cb) != 0) failed = 1;
    } else if (c && c->t == T_ARR) {
        int i;
        for (i = 0; i < c->n; i++) {
            pobj *s = res(d, c->items[i]);
            if (s && s->t == T_STREAM) {
                if (stream_decode(d, s, &cb) != 0) failed = 1;
                buf_putc(&cb, '\n');
            }
        }
    }
    memset(&gs, 0, sizeof gs);
    gs.ctm = ident;
    gs.th = 1;
    run_content(d, (const unsigned char *)cb.p, cb.len, pg->res, &gs, 0);
    buf_free(&cb);
    out_newline(d, 0);
    if (d->truncated) {
        buf_puts(d->out, "[text extraction stopped here: output or work limit reached]\n");
        return;
    }
    if (d->visible == 0) {
        if (d->unmapped)
            buf_printf(d->out, "[no extractable text on this page: %ld glyphs use a font without a "
                               "Unicode mapping]\n", d->unmapped);
        else if (d->budget_hit)
            buf_puts(d->out, "[page skipped: decompression limit reached - read fewer pages at once with pages=\"N-M\"]\n");
        else if (failed)
            buf_puts(d->out, "[page content could not be decoded]\n");
        else
            buf_puts(d->out, "[no text found on this page - it may be a scanned image (no OCR)]\n");
    } else if (d->unmapped) {
        buf_printf(d->out, "[%ld glyphs without a Unicode mapping were left out]\n", d->unmapped);
    }
}

int pdf_is_pdf(const char *data, size_t len)
{
    size_t n = len < 1024 ? len : 1024;
    return memfind((const unsigned char *)data, n, "%PDF-", 5) != NULL;
}

int pdf_parse_pages(const char *spec, int *first, int *last)
{
    const char *p = spec;
    long a = 0, b = 0;
    int dash = 0, da = 0, db = 0;
    if (!spec) return -1;
    while (*p == ' ') p++;
    while (is_dig(*p)) {
        if (a < 1000000) a = a * 10 + (*p - '0');
        da = 1;
        p++;
    }
    while (*p == ' ') p++;
    if (*p == '-') {
        dash = 1;
        p++;
        while (*p == ' ') p++;
        while (is_dig(*p)) {
            if (b < 1000000) b = b * 10 + (*p - '0');
            db = 1;
            p++;
        }
    }
    while (*p == ' ') p++;
    if (*p || (!da && !db) || (da && a < 1) || (db && b < 1)) return -1;
    if (!dash) b = a;
    if (!da) a = 1;
    if (dash && !db) b = 0;
    if (b && b < a) return -1;
    *first = (int)a;
    *last = (int)b;
    return 0;
}

int pdf_to_text(const char *data, size_t len, int first_page, int last_page, buf_t *out,
                char *err, size_t errlen)
{
    doc_t *d;
    pobj *root, *pages;
    pages_t ps;
    int i, total;
    if (err && errlen) err[0] = 0;
    if (!data || len < 8) {
        if (err) snprintf(err, errlen, "not a PDF file");
        return -1;
    }
    d = (doc_t *)xcalloc(1, sizeof(doc_t));
    d->data = (const unsigned char *)data;
    d->len = len;
    d->budget = PDF_BUDGET;
    d->out = out;
    d->deffont.scale = 0.001;
    d->deffont.dw = 500;
    for (i = 0; i < 256; i++) d->deffont.w[i] = 500;
    set_base_encoding(&d->deffont, ENC_WIN);
    memset(&ps, 0, sizeof ps);
    scan(d);
    total = -1;
    if (d->encrypted) {
        if (err) snprintf(err, errlen, "encrypted PDF is not supported");
        goto done;
    }
    if (d->nsorted == 0) {
        if (err) snprintf(err, errlen, pdf_is_pdf(data, len) ? "damaged PDF: no objects found"
                                                             : "not a PDF file");
        goto done;
    }
    root = d->trailer ? dget(d, d->trailer, "Root") : NULL;
    if (!is_dict(root)) {
        size_t k;
        for (k = 0; k < d->nsorted; k++) /* fall back to any catalog */
            if (is_name(dget_raw(d->ents[k].obj, "Type"), "Catalog")) root = d->ents[k].obj;
    }
    pages = is_dict(root) ? dget_raw(root, "Pages") : NULL;
    if (pages) collect_pages(d, pages, NULL, &ps, 0);
    if (ps.n == 0) pages_fallback(d, &ps);
    if (ps.n == 0) {
        if (err) snprintf(err, errlen, pdf_is_pdf(data, len) ? "damaged PDF: no pages found"
                                                             : "not a PDF file");
        goto done;
    }
    total = ps.n;
    if (first_page < 1) first_page = 1;
    if (last_page < 1 || last_page > total) last_page = total;
    d->out_start = out->len;
    for (i = first_page; i <= last_page; i++) {
        if (d->truncated) break;
        do_page(d, &ps.v[i - 1], i);
    }
done:
    free(ps.v);
    free_fonts(d);
    while (d->forms) {
        fcache *n = d->forms->next;
        buf_free(&d->forms->data);
        free(d->forms);
        d->forms = n;
    }
    free(d->ents);
    arena_free(&d->A);
    arena_free(&d->T);
    free(d);
    return total;
}
