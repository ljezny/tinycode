/* inflate.c - DEFLATE decoder (RFC 1951) with zlib wrapper (RFC 1950).
 *
 * Written for robustness on untrusted input: every input read is bounds checked
 * (missing bytes read as zeros and mark the stream truncated), every output write
 * is limited by max_out and back references are checked against the data produced
 * so far. Huffman codes are decoded with a single lookup table of 2^maxbits entries.
 */
#include "inflate.h"
#include "compat.h"

#include <stdlib.h>
#include <string.h>

#define ST_OK 0
#define ST_LIMIT 1
#define ST_TRUNC 2
#define ST_BAD 3

typedef struct {
    unsigned short *tab; /* (symbol << 4) | length; length 0 = invalid code */
    int bits;            /* longest code length (table has 1 << bits entries) */
} huff_t;

typedef struct {
    const unsigned char *in;
    size_t len, pos;
    unsigned long bitbuf;
    unsigned bitcnt;
    size_t pad;          /* zero bytes fed after the end of input */
    buf_t *out;
    size_t start, max_out;
    unsigned short lit_tab[1 << 15], dist_tab[1 << 15];
} inf_t;

static const unsigned short len_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const unsigned char len_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const unsigned short dist_base[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const unsigned char dist_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static void need(inf_t *s, unsigned n)
{
    while (s->bitcnt < n) {
        unsigned long b = 0;
        if (s->pos < s->len) b = s->in[s->pos++];
        else s->pad++;
        s->bitbuf |= b << s->bitcnt;
        s->bitcnt += 8;
    }
}

/* Did we consume bits that were not in the input? */
static int overrun(const inf_t *s)
{
    return s->pad && (size_t)s->bitcnt < s->pad * 8;
}

static unsigned getbits(inf_t *s, unsigned n)
{
    unsigned v;
    if (n == 0) return 0;
    need(s, n);
    v = (unsigned)(s->bitbuf & ((1UL << n) - 1));
    s->bitbuf >>= n;
    s->bitcnt -= n;
    return v;
}

/* Build a lookup table from code lengths. Returns 0, or -1 for an over-subscribed set. */
static int build(huff_t *h, const unsigned char *lens, int n)
{
    int count[16], next[16], i, len, left = 1, maxbits = 0;
    unsigned code;
    memset(count, 0, sizeof count);
    for (i = 0; i < n; i++) count[lens[i]]++;
    count[0] = 0;
    for (len = 1; len < 16; len++) {
        left <<= 1;
        left -= count[len];
        if (left < 0) return -1;
        if (count[len]) maxbits = len;
    }
    h->bits = maxbits;
    if (maxbits == 0) return 0;
    memset(h->tab, 0, sizeof(unsigned short) << maxbits);
    code = 0;
    for (len = 1; len < 16; len++) {
        code = (code + (unsigned)count[len - 1]) << 1;
        next[len] = (int)code;
    }
    next[0] = 0;
    for (i = 0; i < n; i++) {
        unsigned c, rev = 0, k, step;
        len = lens[i];
        if (!len) continue;
        c = (unsigned)next[len]++;
        for (k = 0; k < (unsigned)len; k++) rev |= ((c >> k) & 1u) << (len - 1 - k);
        step = 1u << len;
        for (k = rev; k < (1u << maxbits); k += step)
            h->tab[k] = (unsigned short)((i << 4) | len);
    }
    return 0;
}

/* Decode one symbol; -1 on invalid code or truncated input. */
static int decode(inf_t *s, const huff_t *h)
{
    unsigned e;
    if (h->bits == 0) return -1;
    need(s, (unsigned)h->bits);
    e = h->tab[s->bitbuf & ((1UL << h->bits) - 1)];
    if ((e & 15) == 0) return -1;
    s->bitbuf >>= (e & 15);
    s->bitcnt -= (e & 15);
    if (overrun(s)) return -1;
    return (int)(e >> 4);
}

static int put_byte(inf_t *s, unsigned char c)
{
    buf_t *o = s->out;
    if (o->len - s->start >= s->max_out) return ST_LIMIT;
    if (o->len + 1 >= o->cap) buf_reserve(o, o->len - s->start < 4096 ? 4096 : o->len - s->start);
    o->p[o->len++] = (char)c;
    return ST_OK;
}

static int stored(inf_t *s)
{
    unsigned n, nn;
    s->bitbuf >>= s->bitcnt & 7; /* go to a byte boundary */
    s->bitcnt -= s->bitcnt & 7;
    n = getbits(s, 16);
    nn = getbits(s, 16);
    if (overrun(s)) return ST_TRUNC;
    if ((n ^ 0xffffu) != nn) return ST_BAD;
    while (n && s->bitcnt >= 8) { /* bytes still in the bit buffer */
        int r;
        if (overrun(s)) return ST_TRUNC;
        r = put_byte(s, (unsigned char)getbits(s, 8));
        if (overrun(s)) return ST_TRUNC;
        if (r) return r;
        n--;
    }
    while (n) {
        size_t avail = s->len - s->pos, room = s->max_out - (s->out->len - s->start), k = n;
        if (avail == 0) return ST_TRUNC;
        if (k > avail) k = avail;
        if (k > room) k = room;
        if (k == 0) return ST_LIMIT;
        buf_append(s->out, s->in + s->pos, k);
        s->pos += k;
        n -= (unsigned)k;
    }
    return ST_OK;
}

static int codes(inf_t *s, const huff_t *lit, const huff_t *dist)
{
    for (;;) {
        int sym = decode(s, lit);
        if (sym < 0) return overrun(s) || s->pos >= s->len ? ST_TRUNC : ST_BAD;
        if (sym < 256) {
            int r = put_byte(s, (unsigned char)sym);
            if (r) return r;
        } else if (sym == 256) {
            return ST_OK;
        } else {
            unsigned len, d;
            size_t have, from, room, i;
            buf_t *o = s->out;
            sym -= 257;
            if (sym >= 29) return ST_BAD;
            len = len_base[sym] + getbits(s, len_extra[sym]);
            sym = decode(s, dist);
            if (sym < 0) return overrun(s) ? ST_TRUNC : ST_BAD;
            if (sym >= 30) return ST_BAD;
            d = dist_base[sym] + getbits(s, dist_extra[sym]);
            if (overrun(s)) return ST_TRUNC;
            have = o->len - s->start;
            if (d > have) return ST_BAD;
            room = s->max_out - have;
            if (room == 0) return ST_LIMIT;
            {
                int cut = len > room;
                if (cut) len = (unsigned)room;
                buf_reserve(o, len);
                from = o->len - d;
                for (i = 0; i < len; i++) o->p[o->len + i] = o->p[from + i];
                o->len += len;
                if (cut) return ST_LIMIT;
            }
        }
    }
}

static int fixed(inf_t *s)
{
    unsigned char lens[288];
    huff_t lit, dist;
    int i;
    for (i = 0; i < 144; i++) lens[i] = 8;
    for (; i < 256; i++) lens[i] = 9;
    for (; i < 280; i++) lens[i] = 7;
    for (; i < 288; i++) lens[i] = 8;
    lit.tab = s->lit_tab;
    build(&lit, lens, 288);
    for (i = 0; i < 30; i++) lens[i] = 5;
    dist.tab = s->dist_tab;
    build(&dist, lens, 30);
    return codes(s, &lit, &dist);
}

static int dynamic(inf_t *s)
{
    static const unsigned char order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5,
                                            11, 4, 12, 3, 13, 2, 14, 1, 15};
    unsigned char lens[320];
    unsigned nlen, ndist, ncode, i;
    huff_t cl, lit, dist;

    nlen = getbits(s, 5) + 257;
    ndist = getbits(s, 5) + 1;
    ncode = getbits(s, 4) + 4;
    if (overrun(s)) return ST_TRUNC;
    if (nlen > 286 || ndist > 30) return ST_BAD;
    memset(lens, 0, sizeof lens);
    for (i = 0; i < ncode; i++) lens[order[i]] = (unsigned char)getbits(s, 3);
    if (overrun(s)) return ST_TRUNC;
    cl.tab = s->dist_tab; /* reused before the distance table is built */
    if (build(&cl, lens, 19) != 0 || cl.bits == 0) return ST_BAD;
    i = 0;
    while (i < nlen + ndist) {
        int sym = decode(s, &cl);
        unsigned rep, val = 0;
        if (sym < 0) return overrun(s) ? ST_TRUNC : ST_BAD;
        if (sym < 16) {
            lens[i++] = (unsigned char)sym;
            continue;
        }
        if (sym == 16) {
            if (i == 0) return ST_BAD;
            val = lens[i - 1];
            rep = 3 + getbits(s, 2);
        } else if (sym == 17) {
            rep = 3 + getbits(s, 3);
        } else {
            rep = 11 + getbits(s, 7);
        }
        if (overrun(s)) return ST_TRUNC;
        if (i + rep > nlen + ndist) return ST_BAD;
        while (rep--) lens[i++] = (unsigned char)val;
    }
    if (lens[256] == 0) return ST_BAD;
    lit.tab = s->lit_tab;
    if (build(&lit, lens, (int)nlen) != 0) return ST_BAD;
    dist.tab = s->dist_tab;
    if (build(&dist, lens + nlen, (int)ndist) != 0) return ST_BAD;
    return codes(s, &lit, &dist);
}

int inflate_raw(const unsigned char *in, size_t len, size_t max_out, buf_t *out)
{
    inf_t *s = (inf_t *)xmalloc(sizeof(inf_t));
    int st = ST_OK, last = 0;
    size_t produced;
    s->in = in;
    s->len = in ? len : 0;
    s->pos = 0;
    s->bitbuf = 0;
    s->bitcnt = 0;
    s->pad = 0;
    s->out = out;
    s->start = out->len;
    s->max_out = max_out;
    buf_reserve(out, 0);
    while (!last && st == ST_OK) {
        unsigned type;
        last = (int)getbits(s, 1);
        type = getbits(s, 2);
        if (overrun(s)) {
            st = ST_TRUNC;
            break;
        }
        if (type == 0) st = stored(s);
        else if (type == 1) st = fixed(s);
        else if (type == 2) st = dynamic(s);
        else st = ST_BAD;
    }
    produced = out->len - s->start;
    out->p[out->len] = 0;
    free(s);
    if (st == ST_OK) return INFLATE_OK;
    return produced ? INFLATE_PARTIAL : INFLATE_ERROR;
}

int inflate_zlib(const unsigned char *in, size_t len, size_t max_out, buf_t *out)
{
    size_t start = out->len;
    int r;
    int hdr_ok = len >= 2 && (in[0] & 0x0f) == 8 && (in[0] >> 4) <= 7 &&
                 ((unsigned)in[0] * 256u + in[1]) % 31 == 0 && !(in[1] & 0x20);
    if (hdr_ok) {
        r = inflate_raw(in + 2, len - 2, max_out, out);
        if (r != INFLATE_ERROR) return r;
        out->len = start;
        out->p[start] = 0;
        return inflate_raw(in, len, max_out, out);
    }
    r = inflate_raw(in, len, max_out, out);
    if (r != INFLATE_ERROR || len < 2) return r;
    out->len = start;
    out->p[start] = 0;
    return inflate_raw(in + 2, len - 2, max_out, out);
}
