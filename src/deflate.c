/* The compression of gzip, zlib, PNG, and zip files: "deflate", RFC 1951. */
#include "axon.h"

static const uint16_t length_base[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                         31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t length_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t dist_base[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                                       193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const uint8_t dist_extra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
static const uint8_t length_order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

/* ------------------------------------------------------------------ */
/* Unpacking                                                           */
/* ------------------------------------------------------------------ */

typedef struct {
    const uint8_t *data;
    size_t pos, len;
    uint64_t bits; /* read, but not used yet */
    int nbits;
    bool overrun;
} Bits;

static void refill(Bits *b) {
    while (b->nbits <= 56 && b->pos < b->len) {
        b->bits |= (uint64_t)b->data[b->pos++] << b->nbits;
        b->nbits += 8;
    }
}

static uint32_t take(Bits *b, int n) {
    if (b->nbits < n) refill(b);
    if (b->nbits < n) {
        b->overrun = true;
        b->nbits = 0;
        return 0;
    }
    uint32_t v = (uint32_t)(b->bits & (((uint64_t)1 << n) - 1));
    b->bits >>= n;
    b->nbits -= n;
    return v;
}

enum { FAST = 10 };

typedef struct {
    uint16_t fast[1 << FAST]; /* symbol << 4 | length, for short codes */
    uint16_t count[16], symbol[288];
} Huffman;

static bool huffman_init(Huffman *h, const uint8_t *lengths, int n, bool may_be_incomplete) {
    uint16_t first[16], code = 0;
    int left = 1;
    memset(h, 0, sizeof *h);
    for (int i = 0; i < n; i++) h->count[lengths[i]]++;
    int used = n - h->count[0];
    h->count[0] = 0;
    first[0] = first[1] = 0;
    for (int l = 1; l < 16; l++) {
        left = left * 2 - h->count[l];
        if (left < 0) return false; /* more codes than possible */
        if (l < 15) first[l + 1] = (uint16_t)(first[l] + h->count[l]);
    }
    if (left > 0 && !(may_be_incomplete && used <= 1)) return false;
    for (int i = 0; i < n; i++)
        if (lengths[i]) h->symbol[first[lengths[i]]++] = (uint16_t)i;
    int at = 0;
    for (int l = 1; l <= FAST; l++) {
        for (int i = 0; i < h->count[l]; i++, code++) {
            int reversed = 0;
            for (int k = 0; k < l; k++) reversed |= (code >> k & 1) << (l - 1 - k);
            for (int k = reversed; k < 1 << FAST; k += 1 << l) h->fast[k] = (uint16_t)(h->symbol[at + i] << 4 | l);
        }
        at += h->count[l];
        code = (uint16_t)(code << 1);
    }
    return true;
}

static int decode(Bits *b, const Huffman *h) {
    if (b->nbits < 15) refill(b);
    int e = h->fast[b->bits & ((1 << FAST) - 1)];
    if (e && (e & 15) <= b->nbits) {
        b->bits >>= e & 15;
        b->nbits -= e & 15;
        return e >> 4;
    }
    int code = 0, first = 0, index = 0;
    for (int l = 1; l < 16; l++) {
        code |= (int)take(b, 1);
        if (b->overrun) return -1;
        int count = h->count[l];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}

typedef struct {
    uint8_t *data;
    size_t len, cap, limit;
} Out;

static bool room(Out *o, size_t n) {
    if (o->limit && o->len + n > o->limit) return false;
    if (o->len + n > o->cap) {
        o->cap = o->cap * 2 > o->len + n ? o->cap * 2 : o->len + n + 1024;
        o->data = xrealloc(o->data, o->cap);
    }
    return true;
}

static const char TOO_LARGE[] = "the unpacked data is larger than the limit";

static const char *inflate_block(Bits *b, Out *o, const Huffman *lit, const Huffman *dist) {
    for (;;) {
        int sym = decode(b, lit);
        if (sym < 0) return b->overrun ? "the data ends too early" : "invalid code";
        if (sym < 256) {
            if (!room(o, 1)) return TOO_LARGE;
            o->data[o->len++] = (uint8_t)sym;
            continue;
        }
        if (sym == 256) return NULL;
        sym -= 257;
        if (sym >= 29) return "invalid length";
        size_t len = length_base[sym] + take(b, length_extra[sym]);
        int d = decode(b, dist);
        if (d < 0 || d >= 30) return b->overrun ? "the data ends too early" : "invalid distance";
        size_t far = dist_base[d] + take(b, dist_extra[d]);
        if (b->overrun) return "the data ends too early";
        if (far > o->len) return "invalid distance";
        if (!room(o, len)) return TOO_LARGE;
        uint8_t *to = o->data + o->len, *from = to - far;
        for (size_t i = 0; i < len; i++) to[i] = from[i]; /* they may overlap */
        o->len += len;
    }
}

static const char *dynamic_codes(Bits *b, Huffman *lit, Huffman *dist) {
    uint8_t lengths[320] = {0};
    int nlit = (int)take(b, 5) + 257, ndist = (int)take(b, 5) + 1, n = (int)take(b, 4) + 4;
    if (nlit > 286 || ndist > 30) return "too many codes";
    for (int i = 0; i < n; i++) lengths[length_order[i]] = (uint8_t)take(b, 3);
    if (!huffman_init(lit, lengths, 19, false)) return "invalid code lengths";
    memset(lengths, 0, sizeof lengths);
    for (int i = 0; i < nlit + ndist;) {
        int sym = decode(b, lit);
        if (sym < 0) return b->overrun ? "the data ends too early" : "invalid code";
        if (sym < 16) {
            lengths[i++] = (uint8_t)sym;
            continue;
        }
        if (sym == 16 && i == 0) return "invalid code lengths";
        uint8_t value = sym == 16 ? lengths[i - 1] : 0;
        int repeat = sym == 16 ? 3 + (int)take(b, 2) : sym == 17 ? 3 + (int)take(b, 3) : 11 + (int)take(b, 7);
        if (i + repeat > nlit + ndist) return "invalid code lengths";
        while (repeat--) lengths[i++] = value;
    }
    if (b->overrun) return "the data ends too early";
    if (lengths[256] == 0) return "the code for the end of a block is missing";
    if (!huffman_init(dist, lengths + nlit, ndist, true)) return "invalid code lengths";
    return huffman_init(lit, lengths, nlit, true) ? NULL : "invalid code lengths";
}

/* gzip.inflate(data: Vec(uint8), from: int, limit: int) -> (Vec(uint8), int)!str
 * Unpacks from a position on; also tells where the compressed data ends. */
static int gzip_inflate(Value *args, int nargs, Value *ret) {
    (void)nargs;
    const char *data;
    int64_t len;
    if (!data_bytes(args[0], &data, &len)) vm_panic("expected a str or Vec(uint8)");
    if (args[1].i < 0 || args[1].i > len) vm_panic("index out of range");
    Bits b = {.data = (const uint8_t *)data, .pos = (size_t)args[1].i, .len = (size_t)len};
    Out o = {.limit = (size_t)args[2].i};
    Huffman *codes = xmalloc(2 * sizeof *codes);
    const char *problem = NULL;
    bool last = false;
    while (!last && !problem) {
        last = take(&b, 1);
        switch (take(&b, 2)) {
        case 0: { /* stored as it is */
            take(&b, b.nbits & 7);
            uint32_t n = take(&b, 16), check = take(&b, 16);
            if (b.overrun || n != (~check & 0xffff)) problem = "invalid length of a block";
            /* go back to the bytes that were read ahead */
            b.pos -= (size_t)(b.nbits / 8);
            b.bits = 0, b.nbits = 0;
            if (!problem && b.len - b.pos < n) problem = "the data ends too early";
            if (!problem && !room(&o, n)) problem = TOO_LARGE;
            if (problem) break;
            if (n) memcpy(o.data + o.len, b.data + b.pos, n);
            o.len += n;
            b.pos += n;
            break;
        }
        case 1: {
            uint8_t lengths[288];
            for (int i = 0; i < 288; i++) lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
            huffman_init(&codes[0], lengths, 288, false);
            memset(lengths, 5, 32);
            huffman_init(&codes[1], lengths, 32, false);
            problem = b.overrun ? "the data ends too early" : inflate_block(&b, &o, &codes[0], &codes[1]);
            break;
        }
        case 2:
            problem = dynamic_codes(&b, &codes[0], &codes[1]);
            if (!problem) problem = inflate_block(&b, &o, &codes[0], &codes[1]);
            break;
        default: problem = "invalid kind of block";
        }
    }
    free(codes);
    if (problem) {
        free(o.data);
        *ret = v_err(v_str(str_c(problem)));
        return NR_OK;
    }
    Vec *out = vec_bytes(o.data, (int64_t)o.len);
    free(o.data);
    gc_root(v_obj(out));
    Tuple *t = tuple_new(2);
    gc_unroot(1);
    t->v[0] = v_obj(out);
    t->v[1] = v_int((int64_t)(b.pos - (size_t)(b.nbits / 8)));
    *ret = v_ok(v_obj(t));
    return NR_OK;
}

/* ------------------------------------------------------------------ */
/* Packing                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    Out out;
    uint64_t bits;
    int nbits;
} Sink;

static void put(Sink *s, uint32_t v, int n) {
    s->bits |= (uint64_t)v << s->nbits;
    s->nbits += n;
    while (s->nbits >= 8) {
        room(&s->out, 1);
        s->out.data[s->out.len++] = (uint8_t)s->bits;
        s->bits >>= 8;
        s->nbits -= 8;
    }
}

typedef struct {
    uint32_t freq;
    int sym;
} Freq;

static int by_freq(const void *a, const void *b) {
    const Freq *x = a, *y = b;
    return x->freq != y->freq ? (x->freq < y->freq ? -1 : 1) : x->sym - y->sym;
}

/* Finds the lengths of the best codes that are not longer than `limit`. */
static void code_lengths(const uint32_t *freq, int n, int limit, uint8_t *lengths) {
    Freq used[288];
    uint64_t weight[576];
    int parent[576], depth[576], count[600] = {0}, m = 0;
    memset(lengths, 0, (size_t)n);
    for (int i = 0; i < n; i++)
        if (freq[i]) used[m++] = (Freq){freq[i], i};
    if (m == 0) return;
    if (m == 1) {
        lengths[used[0].sym] = 1;
        return;
    }
    qsort(used, (size_t)m, sizeof *used, by_freq);
    for (int i = 0; i < m; i++) weight[i] = used[i].freq;
    /* always join the two lightest trees: single symbols, or joined ones */
    int leaf = 0, inner = m;
    for (int next = m; next < 2 * m - 1; next++) {
        weight[next] = 0;
        for (int k = 0; k < 2; k++) {
            int pick = leaf < m && (inner == next || weight[leaf] <= weight[inner]) ? leaf++ : inner++;
            weight[next] += weight[pick];
            parent[pick] = next;
        }
    }
    depth[2 * m - 2] = 0;
    for (int i = 2 * m - 3; i >= 0; i--) {
        depth[i] = depth[parent[i]] + 1;
        if (i < m) count[depth[i] < limit ? depth[i] : limit]++;
    }
    /* codes that are too long were cut off: make others longer until all fit */
    uint32_t total = 0;
    for (int l = 1; l <= limit; l++) total += (uint32_t)count[l] << (limit - l);
    while (total > (uint32_t)1 << limit) {
        count[limit]--;
        for (int l = limit - 1; l > 0; l--)
            if (count[l]) {
                count[l]--;
                count[l + 1] += 2;
                break;
            }
        total--;
    }
    for (int l = 1, i = m; l <= limit; l++)
        for (int k = count[l]; k > 0; k--) lengths[used[--i].sym] = (uint8_t)l;
}

static void assign_codes(const uint8_t *lengths, int n, uint16_t *codes) {
    int count[16] = {0}, next[16], code = 0;
    for (int i = 0; i < n; i++) count[lengths[i]]++;
    count[0] = 0;
    for (int l = 1; l < 16; l++) next[l] = code = (code + count[l - 1]) << 1;
    for (int i = 0; i < n; i++) {
        int l = lengths[i], c = l ? next[l]++ : 0, reversed = 0;
        for (int k = 0; k < l; k++) reversed |= (c >> k & 1) << (l - 1 - k);
        codes[i] = (uint16_t)reversed;
    }
}

enum { WINDOW = 32768, HASHES = 32768, SYMBOLS = 32768 };

typedef struct {
    Sink sink;
    const uint8_t *data;
    size_t len;
    /* what is waiting to be written: a literal (distance 0), or a repetition */
    struct {
        uint16_t length, distance;
    } symbols[SYMBOLS];
    int nsymbols;
    size_t block; /* where the current block starts */
    uint32_t lit_freq[286], dist_freq[30];
    int64_t head[HASHES], prev[WINDOW];
    uint8_t length_code[259], near_code[256], far_code[256];
} Packer;

static int dist_code(const Packer *p, int d) { return d <= 256 ? p->near_code[d - 1] : p->far_code[(d - 1) >> 7]; }

static int run_lengths(const uint8_t *lengths, int n, uint8_t *syms, uint8_t *extra) {
    int m = 0;
    for (int i = 0; i < n;) {
        int run = 1;
        while (i + run < n && lengths[i + run] == lengths[i]) run++;
        int left = run;
        if (lengths[i] == 0) {
            while (left >= 3) {
                int k = left > 138 ? 138 : left;
                syms[m] = k > 10 ? 18 : 17;
                extra[m++] = (uint8_t)(k > 10 ? k - 11 : k - 3);
                left -= k;
            }
        } else {
            syms[m] = lengths[i], extra[m++] = 0;
            left--;
            while (left >= 3) {
                int k = left > 6 ? 6 : left;
                syms[m] = 16;
                extra[m++] = (uint8_t)(k - 3);
                left -= k;
            }
        }
        while (left-- > 0) syms[m] = lengths[i], extra[m++] = 0;
        i += run;
    }
    return m;
}

static void write_block(Packer *p, size_t end, bool last) {
    Sink *s = &p->sink;
    uint8_t lit_len[288], dist_len[32], len_len[19], syms[330], extra[330], both[318];
    uint16_t lit_code[288], dcode[32], len_code[19];
    uint32_t len_freq[19] = {0};
    p->lit_freq[256] = 1;
    code_lengths(p->lit_freq, 286, 15, lit_len);
    code_lengths(p->dist_freq, 30, 15, dist_len);
    int nlit = 286, ndist = 30, nlen = 19;
    while (nlit > 257 && !lit_len[nlit - 1]) nlit--;
    while (ndist > 1 && !dist_len[ndist - 1]) ndist--;
    memcpy(both, lit_len, (size_t)nlit);
    memcpy(both + nlit, dist_len, (size_t)ndist);
    int m = run_lengths(both, nlit + ndist, syms, extra);
    for (int i = 0; i < m; i++) len_freq[syms[i]]++;
    code_lengths(len_freq, 19, 7, len_len);
    while (nlen > 4 && !len_len[length_order[nlen - 1]]) nlen--;

    /* which of the three kinds of blocks is the shortest? */
    uint64_t dynamic = 14 + 3 * (uint64_t)nlen, fixed = 0, rest = 0;
    for (int i = 0; i < m; i++) dynamic += len_len[syms[i]] + (syms[i] == 16 ? 2 : syms[i] == 17 ? 3 : syms[i] == 18 ? 7 : 0);
    for (int i = 0; i < 286; i++) {
        dynamic += (uint64_t)p->lit_freq[i] * lit_len[i];
        fixed += (uint64_t)p->lit_freq[i] * (i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8);
        if (i > 256) rest += (uint64_t)p->lit_freq[i] * length_extra[i - 257];
    }
    for (int i = 0; i < 30; i++) {
        dynamic += (uint64_t)p->dist_freq[i] * dist_len[i];
        fixed += (uint64_t)p->dist_freq[i] * 5;
        rest += (uint64_t)p->dist_freq[i] * dist_extra[i];
    }
    size_t raw = end - p->block;
    uint64_t best = (dynamic < fixed ? dynamic : fixed) + rest;
    if (raw * 8 + (raw / 65535 + 1) * 40 < best) {
        size_t at = p->block;
        do {
            size_t n = end - at > 65535 ? 65535 : end - at;
            put(s, last && at + n == end, 1);
            put(s, 0, 2);
            if (s->nbits) put(s, 0, 8 - s->nbits);
            put(s, (uint32_t)n, 16);
            put(s, (uint32_t)n ^ 0xffff, 16);
            room(&s->out, n);
            memcpy(s->out.data + s->out.len, p->data + at, n);
            s->out.len += n;
            at += n;
        } while (at < end);
    } else {
        put(s, last, 1);
        if (dynamic < fixed) {
            put(s, 2, 2);
            put(s, (uint32_t)nlit - 257, 5);
            put(s, (uint32_t)ndist - 1, 5);
            put(s, (uint32_t)nlen - 4, 4);
            for (int i = 0; i < nlen; i++) put(s, len_len[length_order[i]], 3);
            assign_codes(len_len, 19, len_code);
            for (int i = 0; i < m; i++) {
                put(s, len_code[syms[i]], len_len[syms[i]]);
                if (syms[i] >= 16) put(s, extra[i], syms[i] == 16 ? 2 : syms[i] == 17 ? 3 : 7);
            }
        } else {
            put(s, 1, 2);
            for (int i = 0; i < 288; i++) lit_len[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
            memset(dist_len, 5, 32);
        }
        assign_codes(lit_len, dynamic < fixed ? 286 : 288, lit_code);
        assign_codes(dist_len, dynamic < fixed ? 30 : 32, dcode);
        for (int i = 0; i < p->nsymbols; i++) {
            int length = p->symbols[i].length, distance = p->symbols[i].distance;
            if (!distance) {
                put(s, lit_code[length], lit_len[length]);
                continue;
            }
            int l = p->length_code[length], d = dist_code(p, distance);
            put(s, lit_code[257 + l], lit_len[257 + l]);
            put(s, (uint32_t)(length - length_base[l]), length_extra[l]);
            put(s, dcode[d], dist_len[d]);
            put(s, (uint32_t)(distance - dist_base[d]), dist_extra[d]);
        }
        put(s, lit_code[256], lit_len[256]);
    }
    p->nsymbols = 0;
    p->block = end;
    memset(p->lit_freq, 0, sizeof p->lit_freq);
    memset(p->dist_freq, 0, sizeof p->dist_freq);
}

static void add_symbol(Packer *p, int length, int distance, size_t next) {
    p->symbols[p->nsymbols].length = (uint16_t)length;
    p->symbols[p->nsymbols++].distance = (uint16_t)distance;
    if (distance) {
        p->lit_freq[257 + p->length_code[length]]++;
        p->dist_freq[dist_code(p, distance)]++;
    } else {
        p->lit_freq[length]++;
    }
    if (p->nsymbols == SYMBOLS && next < p->len) write_block(p, next, false);
}

static uint32_t hash3(const uint8_t *d) { return ((uint32_t)(d[0] | d[1] << 8 | d[2] << 16) * 0x9E3779B1u) >> 17; }

static void remember(Packer *p, size_t at) {
    if (at + 2 >= p->len) return;
    uint32_t h = hash3(p->data + at);
    p->prev[at % WINDOW] = p->head[h];
    p->head[h] = (int64_t)at;
}

/* The longest earlier occurrence of what follows `at`. */
static int longest(Packer *p, size_t at, int better, int tries, int *distance) {
    size_t left = p->len - at;
    int most = left < 258 ? (int)left : 258, best = better;
    if (most < 3) return 0;
    const uint8_t *here = p->data + at;
    int64_t from = p->head[hash3(here)];
    while (from >= 0 && (int64_t)at - from <= WINDOW && tries-- > 0) {
        const uint8_t *there = p->data + from;
        if (best < most && there[best] == here[best] && there[0] == here[0]) {
            int n = 0;
            while (n < most && there[n] == here[n]) n++;
            if (n > best) {
                best = n;
                *distance = (int)((int64_t)at - from);
                if (n == most) break;
            }
        }
        int64_t before = p->prev[from % WINDOW];
        if (before >= from) break; /* overwritten by something newer */
        from = before;
    }
    return best > better && best >= 3 ? best : 0;
}

/* gzip.deflate(data, level: int) -> Vec(uint8) */
static int gzip_deflate(Value *args, int nargs, Value *ret) {
    (void)nargs;
    static const int tries[10] = {0, 4, 8, 16, 32, 64, 128, 256, 1024, 4096};
    const char *data;
    int64_t len;
    if (!data_bytes(args[0], &data, &len)) vm_panic("expected a str or Vec(uint8)");
    int level = args[1].i < 0 ? 0 : args[1].i > 9 ? 9 : (int)args[1].i;
    Packer *p = xcalloc(1, sizeof *p);
    p->data = (const uint8_t *)data;
    p->len = (size_t)len;
    memset(p->head, 0xff, sizeof p->head);
    memset(p->prev, 0xff, sizeof p->prev);
    for (int i = 0; i < 29; i++)
        for (int k = 0; k < 1 << length_extra[i] && length_base[i] + k < 259; k++) p->length_code[length_base[i] + k] = (uint8_t)i;
    for (int i = 0; i < 30; i++)
        for (int k = 0; k < 1 << dist_extra[i]; k++) {
            int d = dist_base[i] + k;
            if (d <= 256) p->near_code[d - 1] = (uint8_t)i;
            else p->far_code[(d - 1) >> 7] = (uint8_t)i;
        }
    size_t at = 0;
    while (at < p->len) {
        int distance = 0, length = level ? longest(p, at, 2, tries[level], &distance) : 0;
        remember(p, at);
        if (!length) {
            add_symbol(p, p->data[at], 0, at + 1);
            at++;
            continue;
        }
        /* perhaps the match at the next position is longer */
        while (level > 3 && length < 258 && at + 1 < p->len) {
            int other = 0, n = longest(p, at + 1, length, length > 32 ? tries[level] / 4 : tries[level], &other);
            if (!n) break;
            add_symbol(p, p->data[at], 0, at + 1);
            at++;
            remember(p, at);
            length = n, distance = other;
        }
        for (int i = 1; i < length; i++) remember(p, at + (size_t)i);
        at += (size_t)length;
        add_symbol(p, length, distance, at);
    }
    write_block(p, p->len, true);
    if (p->sink.nbits) put(&p->sink, 0, 8 - p->sink.nbits);
    *ret = v_obj(vec_bytes(p->sink.out.data, (int64_t)p->sink.out.len));
    free(p->sink.out.data);
    free(p);
    return NR_OK;
}

/* ------------------------------------------------------------------ */
/* Checksums                                                           */
/* ------------------------------------------------------------------ */

/* gzip.crc32(data, start: int) -> int */
static int gzip_crc32(Value *args, int nargs, Value *ret) {
    (void)nargs;
    static uint32_t table[256];
    const char *data;
    int64_t len;
    if (!data_bytes(args[0], &data, &len)) vm_panic("expected a str or Vec(uint8)");
    if (!table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ c >> 1 : c >> 1;
            table[i] = c;
        }
    uint32_t c = ~(uint32_t)args[1].i;
    for (int64_t i = 0; i < len; i++) c = table[(c ^ (uint8_t)data[i]) & 255] ^ c >> 8;
    *ret = v_int((int64_t)~c);
    return NR_OK;
}

/* gzip.adler32(data, start: int) -> int */
static int gzip_adler32(Value *args, int nargs, Value *ret) {
    (void)nargs;
    const char *data;
    int64_t len;
    if (!data_bytes(args[0], &data, &len)) vm_panic("expected a str or Vec(uint8)");
    uint32_t a = (uint32_t)args[1].i & 0xffff, b = (uint32_t)args[1].i >> 16;
    for (int64_t i = 0; i < len;) {
        for (int64_t end = len - i > 5552 ? i + 5552 : len; i < end; i++) {
            a += (uint8_t)data[i];
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    *ret = v_int((int64_t)(b << 16 | a));
    return NR_OK;
}

static const NativeDef defs[] = {
    {"gzip.inflate", gzip_inflate},
    {"gzip.deflate", gzip_deflate},
    {"gzip.crc32", gzip_crc32},
    {"gzip.adler32", gzip_adler32},
    {NULL, NULL},
};

void natives_gzip_init(void) { natives_register(defs); }
