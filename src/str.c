/* str.c - strings, UTF-8 and text buffers. */
#include "axon.h"

/* ------------------------------------------------------------------ */
/* UTF-8                                                               */
/* ------------------------------------------------------------------ */

int utf8_encode(uint32_t cp, char *out) {
    unsigned char *o = (unsigned char *)out;
    if (cp < 0x80) {
        o[0] = (unsigned char)cp;
        return 1;
    }
    if (cp < 0x800) {
        o[0] = (unsigned char)(0xC0 | cp >> 6);
        o[1] = (unsigned char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        o[0] = (unsigned char)(0xE0 | cp >> 12);
        o[1] = (unsigned char)(0x80 | (cp >> 6 & 0x3F));
        o[2] = (unsigned char)(0x80 | (cp & 0x3F));
        return 3;
    }
    o[0] = (unsigned char)(0xF0 | cp >> 18);
    o[1] = (unsigned char)(0x80 | (cp >> 12 & 0x3F));
    o[2] = (unsigned char)(0x80 | (cp >> 6 & 0x3F));
    o[3] = (unsigned char)(0x80 | (cp & 0x3F));
    return 4;
}

int utf8_decode(const char *s, const char *end, uint32_t *cp) {
    const unsigned char *p = (const unsigned char *)s;
    int64_t left = end - s;
    if (left <= 0) return 0;
    if (p[0] < 0x80) {
        *cp = p[0];
        return 1;
    }
#define CONT(i) ((p[i] & 0xC0) == 0x80)
    if (p[0] >= 0xC2 && p[0] <= 0xDF && left >= 2 && CONT(1)) {
        *cp = (uint32_t)(p[0] & 0x1F) << 6 | (p[1] & 0x3F);
        return 2;
    }
    if ((p[0] & 0xF0) == 0xE0 && left >= 3 && CONT(1) && CONT(2)) {
        uint32_t c = (uint32_t)(p[0] & 0x0F) << 12 | (uint32_t)(p[1] & 0x3F) << 6 | (p[2] & 0x3F);
        if (c < 0x800 || (c >= 0xD800 && c < 0xE000)) return 0;
        *cp = c;
        return 3;
    }
    if (p[0] >= 0xF0 && p[0] <= 0xF4 && left >= 4 && CONT(1) && CONT(2) && CONT(3)) {
        uint32_t c = (uint32_t)(p[0] & 0x07) << 18 | (uint32_t)(p[1] & 0x3F) << 12 |
                     (uint32_t)(p[2] & 0x3F) << 6 | (p[3] & 0x3F);
        if (c < 0x10000 || c > 0x10FFFF) return 0;
        *cp = c;
        return 4;
    }
#undef CONT
    return 0;
}

/* Upper and lower case of Latin, Greek, Cyrillic, and Armenian letters. In
 * most of the blocks, lower case follows a fixed distance after upper case, or
 * the two alternate. */
typedef struct CaseRange {
    uint32_t first, last; /* upper case letters */
    int32_t delta;        /* to lower case; 1 = alternating */
} CaseRange;

static const CaseRange case_ranges[] = {
    {'A', 'Z', 32},           {0xC0, 0xD6, 32},       {0xD8, 0xDE, 32},       {0x100, 0x12E, 1},     {0x132, 0x136, 1},
    {0x139, 0x147, 1},        {0x14A, 0x176, 1},      {0x178, 0x178, -121},   {0x179, 0x17D, 1},     {0x1CD, 0x1DB, 1},
    {0x1DE, 0x1EE, 1},        {0x1F8, 0x21E, 1},      {0x222, 0x232, 1},      {0x386, 0x386, 38},    {0x388, 0x38A, 37},
    {0x38C, 0x38C, 64},       {0x38E, 0x38F, 63},     {0x391, 0x3A1, 32},     {0x3A3, 0x3AB, 32},    {0x3D8, 0x3EE, 1},
    {0x400, 0x40F, 80},       {0x410, 0x42F, 32},     {0x460, 0x480, 1},      {0x48A, 0x4BE, 1},     {0x4C1, 0x4CD, 1},
    {0x4D0, 0x52E, 1},        {0x531, 0x556, 48},     {0x1E00, 0x1E94, 1},    {0x1EA0, 0x1EFE, 1},   {0xFF21, 0xFF3A, 32},
};

uint32_t char_lower(uint32_t c) {
    if (c < 128) return c >= 'A' && c <= 'Z' ? c + 32 : c;
    for (size_t i = 1; i < sizeof case_ranges / sizeof *case_ranges; i++) {
        const CaseRange *r = &case_ranges[i];
        if (c < r->first || c > r->last) continue;
        return r->delta != 1 || (c - r->first) % 2 == 0 ? c + (uint32_t)r->delta : c;
    }
    return c;
}

uint32_t char_upper(uint32_t c) {
    if (c < 128) return c >= 'a' && c <= 'z' ? c - 32 : c;
    if (c == 0xB5) return 0x39C;  /* micro sign */
    if (c == 0x131) return 'I';   /* dotless i */
    if (c == 0x3C2) return 0x3A3; /* final sigma */
    for (size_t i = 1; i < sizeof case_ranges / sizeof *case_ranges; i++) {
        const CaseRange *r = &case_ranges[i];
        uint32_t upper = c - (uint32_t)r->delta;
        if (upper < r->first || upper > r->last) continue;
        return r->delta != 1 || (upper - r->first) % 2 == 0 ? upper : c;
    }
    return c;
}

/* Everything outside of ASCII counts as a letter unless it is known to be
 * punctuation, a symbol, or a space. */
bool char_is_letter(uint32_t c) {
    if (c < 128) return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    if (c < 0xC0) return c == 0xAA || c == 0xB5 || c == 0xBA;
    if (c == 0xD7 || c == 0xF7) return false;
    if (c >= 0x2000 && c <= 0x2BFF) /* punctuation, signs, arrows, box drawing */
        return c == 0x2071 || c == 0x207F || (c >= 0x2090 && c <= 0x209C) || (c >= 0x2100 && c <= 0x214F) || (c >= 0x2160 && c <= 0x2188);
    if ((c >= 0x3000 && c <= 0x3004) || (c >= 0x3008 && c <= 0x3020) || c == 0x3030) return false;
    if ((c >= 0xE000 && c <= 0xF8FF) || (c >= 0xFE10 && c <= 0xFE6F)) return false;
    if ((c >= 0xFF01 && c <= 0xFF20) || (c >= 0xFF3B && c <= 0xFF40) || (c >= 0xFF5B && c <= 0xFF65)) return false;
    return !(c >= 0xFFE0 && c <= 0xFFFF) && !(c >= 0x1F000 && c <= 0x1FAFF) && c < 0xE0000;
}

bool utf8_valid(const char *p, int64_t n) {
    const char *end = p + n;
    while (p < end) {
        uint64_t word;
        while (end - p >= 8 && (memcpy(&word, p, 8), !(word & 0x8080808080808080ull))) p += 8;
        if (p == end) break;
        uint32_t cp;
        int used = utf8_decode(p, end, &cp);
        if (!used) return false;
        p += used;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Creation                                                            */
/* ------------------------------------------------------------------ */

Str *str_alloc(int64_t len, char **data) {
    if (len > UINT32_MAX) vm_panic("string of %lld bytes is too long", (long long)len);
    size_t extra = len > 8 ? (size_t)len - 8 : 0;
    Str *s = gc_new(sizeof(Str) + extra, T_STR);
    s->h.aux = (uint32_t)len;
    s->data = s->inl;
    *data = s->inl;
    return s;
}

Str *str_new(const char *data, int64_t len) {
    if (len <= 1) {
        if (len == 0) return vm.empty;
        if ((unsigned char)data[0] < 128) return vm.ascii[(unsigned char)data[0]];
    }
    char *p;
    Str *s = str_alloc(len, &p);
    memcpy(p, data, (size_t)len);
    return s;
}

Str *str_c(const char *cstr) { return str_new(cstr, (int64_t)strlen(cstr)); }

Str *str_printf(const char *fmt, ...) {
    char small[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(small, sizeof small, fmt, ap);
    va_end(ap);
    if (n < 0) return vm.empty;
    if (n < (int)sizeof small) return str_new(small, n);
    char *big = xmalloc((size_t)n + 1);
    va_start(ap, fmt);
    vsnprintf(big, (size_t)n + 1, fmt, ap);
    va_end(ap);
    Str *s = str_new(big, n);
    free(big);
    return s;
}

/* The string for one character given its UTF-8 encoding. */
Str *str_char(const char *p, int n) { return str_new(p, n); }

Str *str_lossy(const char *p, int64_t n) {
    if (utf8_valid(p, n)) return str_new(p, n);
    SB b = {0};
    const char *end = p + n;
    while (p < end) {
        uint32_t cp;
        int used = utf8_decode(p, end, &cp);
        if (used) sb_put(&b, p, (size_t)used);
        else sb_puts(&b, "\xEF\xBF\xBD");
        p += used ? used : 1;
    }
    return sb_finish(&b);
}

static Str *str_share(const char *data, int64_t len, Obj *owner) {
    Str *s = gc_new(sizeof(Str), T_STR);
    s->h.aux = (uint32_t)len;
    s->h.flags = STR_SHARED;
    s->data = data;
    s->owner = owner;
    return s;
}

Str *str_slice(Str *s, int64_t start, int64_t end) {
    int64_t n = end - start;
    if (n <= 0) return vm.empty;
    if (n == SLEN(s)) return s;
    if (n <= 64) return str_new(s->data + start, n);
    return str_share(s->data + start, n, s->h.flags & STR_SHARED ? s->owner : &s->h);
}

/* Concatenation keeps spare room behind the result once a string is built up
 * step by step, so that a loop of `s += x` copies each byte O(1) times. */
Str *str_concat(Str *a, Str *b) {
    int64_t n = SLEN(a), m = SLEN(b);
    if (m == 0) return a;
    if (n == 0) return b;
    if (n + m <= 64) {
        char *p;
        Str *s = str_alloc(n + m, &p);
        memcpy(p, a->data, (size_t)n);
        memcpy(p + n, b->data, (size_t)m);
        return s;
    }
    if (n + m > UINT32_MAX) vm_panic("string of %lld bytes is too long", (long long)(n + m));
    int64_t cap = n + m;
    if ((a->h.flags & STR_SHARED) && a->owner->kind == T_BUF) {
        Buf *buf = (Buf *)a->owner;
        if (a->data + n == buf->data + buf->used) {
            if (buf->cap - buf->used >= m) {
                memcpy(buf->data + buf->used, b->data, (size_t)m);
                buf->used += m;
                return str_share(a->data, n + m, &buf->h);
            }
            cap *= 2;
        }
    }
    Buf *buf = gc_buffer(cap);
    memcpy(buf->data, a->data, (size_t)n);
    memcpy(buf->data + n, b->data, (size_t)m);
    buf->used = n + m;
    return str_share(buf->data, n + m, &buf->h);
}

/* ------------------------------------------------------------------ */
/* Comparison, hashing, searching                                      */
/* ------------------------------------------------------------------ */

uint32_t hash_bytes(const char *p, int64_t n) {
    uint64_t h = 0x9E3779B97F4A7C15ull ^ (uint64_t)n;
    while (n >= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        h = (h ^ w) * 0xD6E8FEB86659FD93ull;
        h ^= h >> 32;
        p += 8;
        n -= 8;
    }
    uint64_t w = 0;
    memcpy(&w, p, (size_t)n);
    h = (h ^ w) * 0xD6E8FEB86659FD93ull;
    h ^= h >> 29;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 32;
    return (uint32_t)h ? (uint32_t)h : 1;
}

uint32_t str_hash(Str *s) {
    if (!s->hash) s->hash = hash_bytes(s->data, SLEN(s));
    return s->hash;
}

int str_cmp(const Str *a, const Str *b) {
    int64_t n = SLEN(a) < SLEN(b) ? SLEN(a) : SLEN(b);
    int c = memcmp(a->data, b->data, (size_t)n);
    if (c) return c < 0 ? -1 : 1;
    return SLEN(a) == SLEN(b) ? 0 : SLEN(a) < SLEN(b) ? -1 : 1;
}

bool str_is(const Str *s, const char *cstr) {
    size_t n = strlen(cstr);
    return s->h.aux == n && memcmp(s->data, cstr, n) == 0;
}

char *str_cstr(const Str *s) {
    char *p = xmalloc((size_t)SLEN(s) + 1);
    memcpy(p, s->data, (size_t)SLEN(s));
    p[SLEN(s)] = 0;
    return p;
}

/* Offset of the first occurrence of needle, or -1. */
int64_t mem_find(const char *hay, int64_t n, const char *needle, int64_t m) {
    if (m == 0) return 0;
    const char *p = hay, *last = hay + n - m;
    while (p <= last) {
        p = memchr(p, needle[0], (size_t)(last - p) + 1);
        if (!p) return -1;
        if (memcmp(p, needle, (size_t)m) == 0) return p - hay;
        p++;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Interning                                                           */
/* ------------------------------------------------------------------ */

Str *str_intern(const char *data, int64_t len) {
    if (vm.nstrings * 4 >= vm.capstrings * 3) {
        uint32_t cap = vm.capstrings ? vm.capstrings * 2 : 4096;
        Str **table = xcalloc(cap, sizeof *table);
        for (uint32_t i = 0; i < vm.capstrings; i++) {
            Str *s = vm.strings[i];
            if (!s) continue;
            uint32_t j = s->hash & (cap - 1);
            while (table[j]) j = (j + 1) & (cap - 1);
            table[j] = s;
        }
        free(vm.strings);
        vm.strings = table;
        vm.capstrings = cap;
    }
    uint32_t h = hash_bytes(data, len);
    uint32_t i = h & (vm.capstrings - 1);
    for (; vm.strings[i]; i = (i + 1) & (vm.capstrings - 1)) {
        Str *s = vm.strings[i];
        if (s->hash == h && SLEN(s) == len && memcmp(s->data, data, (size_t)len) == 0) return s;
    }
    vm.immortal++;
    char *p;
    Str *s = str_alloc(len, &p);
    vm.immortal--;
    memcpy(p, data, (size_t)len);
    s->hash = h;
    s->h.flags = STR_INTERNED;
    vm.strings[i] = s;
    vm.nstrings++;
    return s;
}

Str *str_intern_c(const char *cstr) { return str_intern(cstr, (int64_t)strlen(cstr)); }

Str *str_intern_str(Str *s) {
    return s->h.flags & STR_INTERNED ? s : str_intern(s->data, SLEN(s));
}

/* ------------------------------------------------------------------ */
/* Text buffers                                                        */
/* ------------------------------------------------------------------ */

void sb_reserve(SB *b, size_t extra) {
    if (b->len + extra <= b->cap) return;
    size_t cap = b->cap ? b->cap * 2 : 128;
    while (cap < b->len + extra) cap *= 2;
    b->data = xrealloc(b->data, cap);
    b->cap = cap;
}

void sb_put(SB *b, const char *s, size_t n) {
    if (n == 0) return;
    sb_reserve(b, n);
    memcpy(b->data + b->len, s, n);
    b->len += n;
}

void sb_puts(SB *b, const char *s) { sb_put(b, s, strlen(s)); }

void sb_putc(SB *b, char c) {
    sb_reserve(b, 1);
    b->data[b->len++] = c;
}

void sb_putstr(SB *b, const Str *s) { sb_put(b, s->data, (size_t)SLEN(s)); }

void sb_utf8(SB *b, uint32_t cp) {
    char tmp[4];
    sb_put(b, tmp, (size_t)utf8_encode(cp, tmp));
}

void sb_printf(SB *b, const char *fmt, ...) {
    va_list ap;
    sb_reserve(b, 128);
    va_start(ap, fmt);
    int n = vsnprintf(b->data + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= b->cap - b->len) {
        sb_reserve(b, (size_t)n + 1);
        va_start(ap, fmt);
        vsnprintf(b->data + b->len, b->cap - b->len, fmt, ap);
        va_end(ap);
    }
    b->len += (size_t)n;
}

void sb_free(SB *b) {
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

Str *sb_finish(SB *b) {
    Str *s = str_new(b->data ? b->data : "", (int64_t)b->len);
    sb_free(b);
    return s;
}

const char *sb_cstr(SB *b) {
    sb_reserve(b, 1);
    b->data[b->len] = 0;
    return b->data;
}
