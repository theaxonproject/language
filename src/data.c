/* data.c - vectors, maps, symbol tables, and generic operations on values:
 * equality, ordering, hashing, copying and indexing. */
#include "axon.h"

/* Nested values are walked recursively; this limit turns cyclic or absurdly
 * deep structures into a panic instead of a crash. vm_panic resets it. */
#define MAX_DEPTH 4000
int value_depth;

static void enter(void) {
    if (++value_depth > MAX_DEPTH) vm_panic("value is nested too deeply (or contains itself)");
}
static void leave(void) { value_depth--; }

Value v_wrap(Value v, unsigned layer) {
    uint32_t layers = LAYERS(v);
    if (UNLIKELY(layers >> 30)) vm_panic("Option/Result values are nested too deeply");
    v.tag = (uint64_t)KIND(v) | (uint64_t)(layers << 2 | layer) << 32;
    return v;
}

Value v_errf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char buf[512];
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    if (n >= (int)sizeof buf) n = (int)sizeof buf - 1;
    return v_err(v_str(str_lossy(buf, n)));
}

/* ------------------------------------------------------------------ */
/* Objects                                                             */
/* ------------------------------------------------------------------ */

Tuple *tuple_new(int n) {
    Tuple *t = gc_new(sizeof(Tuple) + (size_t)n * sizeof(Value), T_TUPLE);
    t->h.aux = (uint32_t)n;
    return t;
}

Struct *struct_new(Type *t) {
    Struct *s = gc_new(sizeof(Struct) + (size_t)t->nfields * sizeof(Value), T_STRUCT);
    s->h.aux = (uint32_t)t->nfields;
    s->type = t;
    return s;
}

Enum *enum_new(Variant *v) {
    Enum *e = gc_new(sizeof(Enum) + v->h.aux * sizeof(Value), T_ENUM);
    e->h.aux = v->h.aux;
    e->var = v;
    return e;
}

Range *range_new(int64_t start, int64_t end, int flags, int elem_kind) {
    Range *r = gc_new(sizeof(Range), T_RANGE);
    r->h.flags = (uint8_t)flags;
    r->h.aux = (uint32_t)elem_kind;
    r->start = start;
    r->end = end;
    return r;
}

Handle *handle_new(int kind, int64_t fd, void *ptr) {
    Handle *h = gc_new(sizeof(Handle), T_HANDLE);
    h->h.aux = (uint32_t)kind;
    h->fd = fd;
    h->ptr = ptr;
    return h;
}

Cell *cell_new(Value v) {
    Cell *c = gc_new(sizeof(Cell), T_CELL);
    c->v = v;
    return c;
}

Closure *closure_new(Proto *p, int nups) {
    Closure *c = gc_new(sizeof(Closure) + (size_t)nups * sizeof(Value), T_FN);
    c->h.aux = (uint32_t)nups;
    c->p = p;
    return c;
}

/* ------------------------------------------------------------------ */
/* Vectors                                                             */
/* ------------------------------------------------------------------ */

Vec *vec_new(int64_t cap) {
    Vec *v = gc_new(sizeof(Vec), T_VEC);
    if (cap > 0) {
        v->v = xmalloc((size_t)cap * sizeof(Value));
        v->cap = cap;
        gc_account(cap * (int64_t)sizeof(Value));
    }
    return v;
}

Vec *vec_bytes(const void *data, int64_t len) {
    Vec *v = gc_new(sizeof(Vec), T_VEC);
    v->h.flags = VEC_BYTES;
    v->cap = len > 16 ? len : 16;
    v->bytes = xmalloc((size_t)v->cap);
    v->len = len;
    if (data) memcpy(v->bytes, data, (size_t)len);
    else memset(v->bytes, 0, (size_t)len);
    gc_account(v->cap);
    return v;
}

void vec_reserve(Vec *v, int64_t cap) {
    if (cap <= v->cap) return;
    int64_t n = v->cap ? v->cap * 2 : 4;
    if (n < cap) n = cap;
    int64_t size = v->h.flags & VEC_BYTES ? 1 : (int64_t)sizeof(Value);
    if (n > (int64_t)1 << 40) vm_panic("vector of %lld elements is too large", (long long)n);
    v->v = xrealloc(v->v, (size_t)(n * size));
    gc_account((n - v->cap) * size);
    v->cap = n;
}

void vec_unpack(Vec *v) {
    if (!(v->h.flags & VEC_BYTES)) return;
    uint8_t *bytes = v->bytes;
    int64_t cap = v->len > 4 ? v->len + v->len / 2 : 4;
    Value *out = xmalloc((size_t)cap * sizeof(Value));
    for (int64_t i = 0; i < v->len; i++) out[i] = v_raw(T_U8, bytes[i]);
    free(bytes);
    v->v = out;
    v->cap = cap;
    v->h.flags &= (uint8_t)~VEC_BYTES;
    gc_account(cap * (int64_t)sizeof(Value));
}

/* Makes *v a packed vector. That is a copy when the elements are integers of
 * another type, so that the original keeps its type. */
bool value_to_bytes(Value *v) {
    if (v->tag != T_VEC) return false;
    Vec *o = v->vec;
    if (o->h.flags & VEC_BYTES) return true;
    bool same = o->len > 0;
    for (int64_t i = 0; i < o->len; i++) {
        if (!IS_INT(o->v[i]) || o->v[i].i < 0 || o->v[i].i > 255) return false;
        same &= o->v[i].tag == T_U8;
    }
    Vec *out = vec_bytes(NULL, o->len);
    for (int64_t i = 0; i < o->len; i++) out->bytes[i] = (uint8_t)o->v[i].i;
    if (same) { /* swap the buffers; the old one is freed with the copy */
        Value *old = o->v;
        int64_t cap = o->cap;
        o->bytes = out->bytes;
        o->cap = out->cap;
        o->h.flags |= VEC_BYTES;
        out->v = old;
        out->cap = cap;
        out->len = 0;
        out->h.flags &= (uint8_t)~VEC_BYTES;
    } else {
        v->vec = out;
    }
    return true;
}

static bool fits_byte(Value x) {
    return x.tag == T_U8 || (x.tag == T_INT && x.i >= 0 && x.i <= 255);
}

void vec_push(Vec *v, Value x) {
    if (UNLIKELY(v->h.flags & VEC_BYTES)) {
        if (fits_byte(x)) {
            if (v->len == v->cap) vec_reserve(v, v->len + 1);
            v->bytes[v->len++] = (uint8_t)x.i;
            return;
        }
        vec_unpack(v);
    }
    if (UNLIKELY(v->len == v->cap)) vec_reserve(v, v->len + 1);
    v->v[v->len++] = x;
}

void vec_set(Vec *v, int64_t i, Value x) {
    if (UNLIKELY(v->h.flags & VEC_BYTES)) {
        if (fits_byte(x)) {
            v->bytes[i] = (uint8_t)x.i;
            return;
        }
        vec_unpack(v);
    }
    v->v[i] = x;
}

/* ------------------------------------------------------------------ */
/* Maps                                                                */
/* ------------------------------------------------------------------ */

#define SMALL_MAP 8
enum { SLOT_EMPTY = -1, SLOT_DELETED = -2 };

Map *map_new(void) { return gc_new(sizeof(Map), T_MAP); }

static inline bool key_eq(Value a, Value b) {
    if (a.tag == b.tag) {
        if (a.tag == T_STR) return str_eq(a.s, b.s);
        if (a.tag == T_INT) return a.i == b.i;
    }
    return value_eq(a, b);
}

static int32_t map_lookup(const Map *m, Value key, uint32_t h) {
    if (!m->mask) {
        for (int32_t i = 0; i < m->nent; i++) {
            const MapEntry *e = &m->ent[i];
            if (e->hash == h && e->key.tag != T_UNSET && key_eq(e->key, key)) return i;
        }
        return -1;
    }
    for (uint32_t i = h & m->mask;; i = (i + 1) & m->mask) {
        int32_t at = m->index[i];
        if (at == SLOT_EMPTY) return -1;
        if (at >= 0 && m->ent[at].hash == h && key_eq(m->ent[at].key, key)) return at;
    }
}

static void map_reindex(Map *m) {
    if (m->cap <= SMALL_MAP) return;
    uint32_t size = 16;
    while (size < (uint32_t)m->cap * 2) size *= 2;
    if (size != (m->mask ? m->mask + 1 : 0)) {
        m->index = xrealloc(m->index, size * sizeof(int32_t));
        gc_account(size * (int64_t)sizeof(int32_t));
        m->mask = size - 1;
    }
    for (uint32_t i = 0; i < size; i++) m->index[i] = SLOT_EMPTY;
    for (int32_t e = 0; e < m->nent; e++) {
        uint32_t i = m->ent[e].hash & m->mask;
        while (m->index[i] != SLOT_EMPTY) i = (i + 1) & m->mask;
        m->index[i] = e;
    }
}

/* Makes room for one more entry, dropping the holes left by removals. */
static void map_grow(Map *m) {
    if (m->count < m->nent) {
        int32_t n = 0;
        for (int32_t i = 0; i < m->nent; i++)
            if (m->ent[i].key.tag != T_UNSET) m->ent[n++] = m->ent[i];
        m->nent = n;
    }
    if (m->nent >= m->cap - m->cap / 4) {
        if (m->cap >= 1 << 29) vm_panic("map is too large");
        int32_t cap = m->cap ? m->cap * 2 : 4;
        m->ent = xrealloc(m->ent, (size_t)cap * sizeof(MapEntry));
        gc_account((cap - m->cap) * (int64_t)sizeof(MapEntry));
        m->cap = cap;
    }
    map_reindex(m);
}

Value *map_find(Map *m, Value key) {
    if (!m->count) return NULL;
    int32_t at = map_lookup(m, key, value_hash(key));
    return at < 0 ? NULL : &m->ent[at].val;
}

void map_set(Map *m, Value key, Value val) {
    uint32_t h = value_hash(key);
    int32_t at = map_lookup(m, key, h);
    if (at >= 0) {
        m->ent[at].val = val;
        return;
    }
    if (m->nent == m->cap) map_grow(m);
    at = m->nent++;
    m->ent[at] = (MapEntry){key, val, h};
    m->count++;
    m->version++;
    if (m->mask) {
        uint32_t i = h & m->mask;
        while (m->index[i] >= 0) i = (i + 1) & m->mask;
        m->index[i] = at;
    }
}

bool map_remove(Map *m, Value key, Value *old) {
    if (!m->count) return false;
    uint32_t h = value_hash(key);
    int32_t at = map_lookup(m, key, h);
    if (at < 0) return false;
    if (old) *old = m->ent[at].val;
    if (m->mask) {
        uint32_t i = h & m->mask;
        while (m->index[i] != at) i = (i + 1) & m->mask;
        m->index[i] = SLOT_DELETED;
    }
    m->ent[at].key = v_unset();
    m->ent[at].val = v_unset();
    m->count--;
    m->version++;
    if (at == m->nent - 1) m->nent--; /* removing the newest leaves no hole */
    return true;
}

void map_clear(Map *m) {
    m->count = m->nent = 0;
    m->version++;
    if (m->mask)
        for (uint32_t i = 0; i <= m->mask; i++) m->index[i] = SLOT_EMPTY;
}

/* ------------------------------------------------------------------ */
/* Symbol tables                                                       */
/* ------------------------------------------------------------------ */

Value *symtab_get(const SymTab *t, const Str *key) {
    if (!t->cap) return NULL;
    for (uint32_t i = key->hash & (t->cap - 1); t->keys[i]; i = (i + 1) & (t->cap - 1))
        if (t->keys[i] == key) return &t->vals[i];
    return NULL;
}

void symtab_set(SymTab *t, Str *key, Value val) {
    Value *old = symtab_get(t, key);
    if (old) {
        *old = val;
        return;
    }
    if (t->count * 4 >= t->cap * 3) {
        SymTab big = {0};
        big.cap = t->cap ? t->cap * 2 : 8;
        big.keys = xcalloc(big.cap, sizeof *big.keys);
        big.vals = xcalloc(big.cap, sizeof *big.vals);
        for (uint32_t i = 0; i < t->cap; i++) {
            if (!t->keys[i]) continue;
            uint32_t j = t->keys[i]->hash & (big.cap - 1);
            while (big.keys[j]) j = (j + 1) & (big.cap - 1);
            big.keys[j] = t->keys[i];
            big.vals[j] = t->vals[i];
        }
        big.count = t->count;
        free(t->keys);
        free(t->vals);
        *t = big;
    }
    uint32_t i = key->hash & (t->cap - 1);
    while (t->keys[i]) i = (i + 1) & (t->cap - 1);
    t->keys[i] = key;
    t->vals[i] = val;
    t->count++;
}

/* ------------------------------------------------------------------ */
/* Hashing, equality, ordering                                         */
/* ------------------------------------------------------------------ */

static uint32_t mix(uint64_t h) {
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33;
    h *= 0xC4CEB9FE1A85EC53ull;
    h ^= h >> 33;
    return (uint32_t)h;
}

uint32_t value_hash(Value v) {
    uint64_t h;
    switch (KIND(v)) {
    case T_VOID: h = 7; break;
    case T_NONE: h = 11; break;
    case T_STR: h = str_hash(v.s); break;
    case T_FLOAT:
    case T_F32:
        /* equal numbers must hash alike whatever their type */
        if (v.f >= -9.2e18 && v.f <= 9.2e18 && v.f == (double)(int64_t)v.f) h = mix((uint64_t)(int64_t)v.f);
        else h = mix(v.u);
        break;
    case T_VEC:
        enter();
        h = 0x51;
        for (int64_t i = 0; i < v.vec->len; i++) h = h * 0x100000001B3ull ^ value_hash(vec_get(v.vec, i));
        leave();
        break;
    case T_TUPLE:
        enter();
        h = 0x52;
        for (uint32_t i = 0; i < v.o->aux; i++) h = h * 0x100000001B3ull ^ value_hash(v.tup->v[i]);
        leave();
        break;
    case T_STRUCT:
        if (v.st->type->m_hash) {
            Value r = vm_call(v_obj(v.st->type->m_hash), 1, &v);
            h = mix(r.u);
            break;
        }
        enter();
        h = mix((uintptr_t)v.st->type);
        for (uint32_t i = 0; i < v.o->aux; i++) h = h * 0x100000001B3ull ^ value_hash(v.st->f[i]);
        leave();
        break;
    case T_ENUM:
        enter();
        h = mix((uintptr_t)v.en->var);
        for (uint32_t i = 0; i < v.o->aux; i++) h = h * 0x100000001B3ull ^ value_hash(v.en->v[i]);
        leave();
        break;
    case T_MAP: /* independent of insertion order */
        enter();
        h = 0x53;
        for (int32_t i = 0; i < v.map->nent; i++)
            if (v.map->ent[i].key.tag != T_UNSET) h += mix(v.map->ent[i].hash ^ (uint64_t)value_hash(v.map->ent[i].val) << 32);
        leave();
        break;
    case T_RANGE: h = mix((uint64_t)v.range->start) * 31 + mix((uint64_t)v.range->end); break;
    case T_REF: return value_hash(ref_get(v));
    default: h = mix(v.u); break; /* integers, bool, and identity of objects */
    }
    if (LAYERS(v)) h = h * 31 + LAYERS(v);
    return (uint32_t)(h ^ h >> 32);
}

static int cmp_numbers(Value a, Value b) {
    if (KIND(a) <= T_U64 && KIND(b) <= T_U64) {
        bool ahuge = KIND(a) == T_U64 && a.i < 0, bhuge = KIND(b) == T_U64 && b.i < 0;
        if (ahuge != bhuge) return ahuge ? 1 : -1;
        return a.i == b.i ? 0 : a.i < b.i ? -1 : 1;
    }
#define AS_DOUBLE(v) (KIND(v) > T_U64 ? (v).f : KIND(v) == T_U64 ? (double)(v).u : (double)(v).i)
    double x = AS_DOUBLE(a), y = AS_DOUBLE(b);
    return x < y ? -1 : x > y ? 1 : x == y ? 0 : 2;
}

static bool is_num_kind(uint32_t k) { return k >= T_INT && k <= T_F32; }

/* A struct that can be compared with values of other types. */
static bool is_mixed(Value v) { return v.tag == T_STRUCT && v.st->type->mixed; }

static bool call_eq(Closure *f, Value a, Value b) {
    Value args[2] = {a, b};
    Value r = vm_call(v_obj(f), 2, args);
    return r.tag == T_BOOL && r.i;
}

static int call_compare(Closure *f, Value a, Value b) {
    Value args[2] = {a, b};
    Value r = vm_call(v_obj(f), 2, args);
    return !IS_INT(r) || r.i == 0 ? 0 : r.i < 0 ? -1 : 1;
}

bool value_eq(Value a, Value b) {
    if (UNLIKELY(a.tag == T_REF)) a = ref_get(a);
    if (UNLIKELY(b.tag == T_REF)) b = ref_get(b);
    if (LAYERS(a) != LAYERS(b)) return false;
    uint32_t k = KIND(a);
    if (k != KIND(b)) {
        if (is_num_kind(k) && is_num_kind(KIND(b))) return cmp_numbers(a, b) == 0;
        if (is_mixed(a) && a.st->type->m_eq) return call_eq(a.st->type->m_eq, a, b);
        if (is_mixed(b) && b.st->type->m_eq) return call_eq(b.st->type->m_eq, b, a);
        return false;
    }
    bool same = true;
    switch (k) {
    case T_VOID:
    case T_NONE: return true;
    case T_FLOAT:
    case T_F32: return a.f == b.f;
    case T_STR: return str_eq(a.s, b.s);
    case T_VEC:
        if (a.vec == b.vec) return true;
        if (a.vec->len != b.vec->len) return false;
        enter();
        for (int64_t i = 0; same && i < a.vec->len && i < b.vec->len; i++)
            same = value_eq(vec_get(a.vec, i), vec_get(b.vec, i));
        leave();
        return same;
    case T_MAP:
        if (a.map == b.map) return true;
        if (a.map->count != b.map->count) return false;
        enter();
        for (int32_t i = 0; same && i < a.map->nent; i++) {
            MapEntry *e = &a.map->ent[i];
            if (e->key.tag == T_UNSET) continue;
            Value *other = map_find(b.map, e->key);
            same = other && value_eq(e->val, *other);
        }
        leave();
        return same;
    case T_TUPLE:
        if (a.o->aux != b.o->aux) return false;
        enter();
        for (uint32_t i = 0; same && i < a.o->aux; i++) same = value_eq(a.tup->v[i], b.tup->v[i]);
        leave();
        return same;
    case T_STRUCT:
        if (a.st->type != b.st->type) return false;
        if (a.st->type->m_eq) return call_eq(a.st->type->m_eq, a, b);
        if (a.st == b.st) return true;
        enter();
        for (uint32_t i = 0; same && i < a.o->aux; i++) same = value_eq(a.st->f[i], b.st->f[i]);
        leave();
        return same;
    case T_ENUM:
        if (a.en->var->type != b.en->var->type) return false;
        if (a.en->var->type->m_eq) return call_eq(a.en->var->type->m_eq, a, b);
        if (a.en == b.en) return true;
        if (a.en->var != b.en->var) return false;
        enter();
        for (uint32_t i = 0; same && i < a.o->aux; i++) same = value_eq(a.en->v[i], b.en->v[i]);
        leave();
        return same;
    case T_RANGE:
        return a.range->start == b.range->start && a.range->end == b.range->end &&
               a.o->flags == b.o->flags;
    case T_BOUND: return a.bound->fn == b.bound->fn && value_eq(a.bound->self, b.bound->self);
    default: return a.i == b.i;
    }
}

int value_cmp(Value a, Value b) {
    if (UNLIKELY(a.tag == T_REF)) a = ref_get(a);
    if (UNLIKELY(b.tag == T_REF)) b = ref_get(b);
    uint32_t k = KIND(a);
    if (a.tag == T_NONE || b.tag == T_NONE) { /* none sorts before Some(x) */
        if (a.tag == b.tag) return 0;
        if (LAYER(a) == W_SOME) return 1;
        if (LAYER(b) == W_SOME) return -1;
    }
    if (LAYERS(a) != LAYERS(b)) {
        if (LAYER(a) != LAYER(b) && LAYER(a) >= W_OK && LAYER(b) >= W_OK) return LAYER(a) == W_OK ? -1 : 1;
        if (LAYER(a) == LAYER(b)) return value_cmp(v_unwrap(a), v_unwrap(b));
        goto incomparable;
    }
    if (is_num_kind(k) && is_num_kind(KIND(b))) return cmp_numbers(a, b);
    if (k != KIND(b)) {
        if (is_mixed(a) && a.st->type->m_compare) return call_compare(a.st->type->m_compare, a, b);
        if (is_mixed(b) && b.st->type->m_compare) return -call_compare(b.st->type->m_compare, b, a);
        goto incomparable;
    }
    int c = 0;
    switch (k) {
    case T_VOID:
    case T_NONE: return 0;
    case T_BOOL: return a.i == b.i ? 0 : a.i < b.i ? -1 : 1;
    case T_STR: return str_cmp(a.s, b.s);
    case T_VEC: {
        enter();
        int64_t n = a.vec->len < b.vec->len ? a.vec->len : b.vec->len;
        for (int64_t i = 0; !c && i < n; i++) c = value_cmp(vec_get(a.vec, i), vec_get(b.vec, i));
        leave();
        return c ? c : a.vec->len == b.vec->len ? 0 : a.vec->len < b.vec->len ? -1 : 1;
    }
    case T_TUPLE: {
        enter();
        uint32_t n = a.o->aux < b.o->aux ? a.o->aux : b.o->aux;
        for (uint32_t i = 0; !c && i < n; i++) c = value_cmp(a.tup->v[i], b.tup->v[i]);
        leave();
        return c ? c : a.o->aux == b.o->aux ? 0 : a.o->aux < b.o->aux ? -1 : 1;
    }
    case T_STRUCT:
        if (a.st->type != b.st->type) goto incomparable;
        if (a.st->type->m_compare) return call_compare(a.st->type->m_compare, a, b);
        enter();
        for (uint32_t i = 0; !c && i < a.o->aux; i++) c = value_cmp(a.st->f[i], b.st->f[i]);
        leave();
        return c;
    case T_ENUM:
        if (a.en->var->type != b.en->var->type) goto incomparable;
        if (a.en->var->type->m_compare) return call_compare(a.en->var->type->m_compare, a, b);
        if (a.en->var != b.en->var) return a.en->var->index < b.en->var->index ? -1 : 1;
        enter();
        for (uint32_t i = 0; !c && i < a.o->aux; i++) c = value_cmp(a.en->v[i], b.en->v[i]);
        leave();
        return c;
    default: break;
    }
incomparable:
    vm_panic("cannot order values of type %.*s and %.*s", STRARG(type_name_of(a)), STRARG(type_name_of(b)));
}

/* ------------------------------------------------------------------ */
/* Deep copies                                                         */
/* ------------------------------------------------------------------ */

/* With `own` set, a `clone` method of the value itself is not called: it may
 * be the one that asks. */
static Value clone_plain(Value v, bool own) {
    switch (v.tag) {
    case T_VEC: {
        if (v.o->flags & VEC_BYTES) return v_obj(vec_bytes(v.vec->bytes, v.vec->len));
        Vec *out = vec_new(v.vec->len);
        gc_root(v_obj(out));
        for (int64_t i = 0; i < v.vec->len; i++) vec_push(out, value_clone(vec_get(v.vec, i)));
        gc_unroot(1);
        return v_obj(out);
    }
    case T_MAP: {
        Map *out = map_new();
        gc_root(v_obj(out));
        for (int32_t i = 0; i < v.map->nent; i++) {
            if (v.map->ent[i].key.tag == T_UNSET) continue;
            Value key = value_clone(v.map->ent[i].key);
            gc_root(key);
            Value val = value_clone(v.map->ent[i].val);
            gc_root(val);
            map_set(out, key, val);
            gc_unroot(2);
        }
        gc_unroot(1);
        return v_obj(out);
    }
    case T_TUPLE: {
        Tuple *out = tuple_new((int)v.o->aux);
        gc_root(v_obj(out));
        for (uint32_t i = 0; i < v.o->aux; i++) out->v[i] = value_clone(v.tup->v[i]);
        gc_unroot(1);
        return v_obj(out);
    }
    case T_STRUCT: {
        if (v.st->type->m_clone && !own) return vm_call(v_obj(v.st->type->m_clone), 1, &v);
        Struct *out = struct_new(v.st->type);
        gc_root(v_obj(out));
        for (uint32_t i = 0; i < v.o->aux; i++) out->f[i] = value_clone(v.st->f[i]);
        gc_unroot(1);
        return v_obj(out);
    }
    case T_ENUM: {
        if (v.en->var->type->m_clone && !own) return vm_call(v_obj(v.en->var->type->m_clone), 1, &v);
        if (!v.o->aux) return v;
        Enum *out = enum_new(v.en->var);
        gc_root(v_obj(out));
        for (uint32_t i = 0; i < v.o->aux; i++) out->v[i] = value_clone(v.en->v[i]);
        gc_unroot(1);
        return v_obj(out);
    }
    default: return v;
    }
}

static Value clone(Value v, bool own) {
    if (v.tag == T_REF) v = ref_get(v);
    if (KIND(v) < T_VEC || KIND(v) > T_ENUM) return v; /* immutable */
    enter();
    uint64_t layers = (uint64_t)LAYERS(v) << 32;
    v.tag = KIND(v);
    v = clone_plain(v, own);
    v.tag |= layers;
    leave();
    return v;
}

Value value_clone(Value v) { return clone(v, false); }
Value value_clone_fields(Value v) { return clone(v, true); }

/* ------------------------------------------------------------------ */
/* Indexing                                                            */
/* ------------------------------------------------------------------ */

/* Resolves a range against a sequence length: negative positions count from
 * the end, and out-of-range positions are clamped. */
void range_bounds(const Range *r, int64_t len, int64_t *start, int64_t *end) {
    int64_t s = r->h.flags & RANGE_NO_START ? 0 : r->start;
    int64_t e = r->h.flags & RANGE_NO_END ? len : r->end;
    if (s < 0) s += len;
    if (e < 0) e += len;
    if ((r->h.flags & RANGE_INCL) && e < INT64_MAX) e++;
    if (s < 0) s = 0;
    if (s > len) s = len;
    if (e > len) e = len;
    if (e < s) e = s;
    *start = s;
    *end = e;
}

static bool at_boundary(const Str *s, int64_t i) {
    return i <= 0 || i >= SLEN(s) || ((unsigned char)s->data[i] & 0xC0) != 0x80;
}

static NORETURN void bad_index(Value c, Value k) {
    vm_panic("cannot index a value of type %.*s with %.*s", STRARG(type_name_of(c)), STRARG(type_name_of(k)));
}

Value value_slice(Value c, const Range *r) {
    int64_t s, e;
    if (c.tag == T_STR) {
        range_bounds(r, SLEN(c.s), &s, &e);
        if (!at_boundary(c.s, s) || !at_boundary(c.s, e))
            vm_panic("string slice %lld..%lld splits a character", (long long)s, (long long)e);
        return v_str(str_slice(c.s, s, e));
    }
    if (c.tag != T_VEC) bad_index(c, v_obj((void *)r));
    range_bounds(r, c.vec->len, &s, &e);
    if (c.o->flags & VEC_BYTES) return v_obj(vec_bytes(c.vec->bytes + s, e - s));
    Vec *out = vec_new(e - s);
    if (e > s) memcpy(out->v, c.vec->v + s, (size_t)(e - s) * sizeof(Value));
    out->len = e - s;
    return v_obj(out);
}

Value value_index(Value c, Value k) {
    if (c.tag == T_REF) c = ref_get(c);
    if (k.tag == T_REF) k = ref_get(k);
    if (c.tag == T_MAP) {
        Value *v = map_find(c.map, k);
        if (!v) {
            Str *text = value_to_str(k);
            vm_panic("missing map key: %.*s", STRARG(text));
        }
        return *v;
    }
    if (k.tag == T_RANGE) return value_slice(c, k.range);
    if (!IS_INT(k)) bad_index(c, k);
    int64_t i = k.i;
    switch (c.tag) {
    case T_VEC:
        if (i < 0) i += c.vec->len;
        if (i < 0 || i >= c.vec->len) vm_panic("index out of range");
        return vec_get(c.vec, i);
    case T_STR: {
        int64_t n = SLEN(c.s);
        if (i < 0) i += n;
        if (i < 0 || i >= n) vm_panic("string index out of range");
        unsigned char ch = (unsigned char)c.s->data[i];
        if (ch < 128) return v_str(vm.ascii[ch]);
        if (!at_boundary(c.s, i)) vm_panic("string index %lld is inside a character", (long long)i);
        uint32_t cp;
        int used = utf8_decode(c.s->data + i, c.s->data + n, &cp);
        return v_str(str_new(c.s->data + i, used ? used : 1));
    }
    case T_TUPLE:
        if (i < 0) i += c.o->aux;
        if (i < 0 || i >= c.o->aux) vm_panic("index out of range");
        return c.tup->v[i];
    default: bad_index(c, k);
    }
}

void value_set_index(Value c, Value k, Value v) {
    if (c.tag == T_REF) c = ref_get(c);
    if (c.tag == T_MAP) {
        map_set(c.map, k, v);
        return;
    }
    if (c.tag != T_VEC || !IS_INT(k))
        vm_panic("cannot assign to an element of a value of type %.*s", STRARG(type_name_of(c)));
    int64_t i = k.i < 0 ? k.i + c.vec->len : k.i;
    if (i < 0 || i >= c.vec->len) vm_panic("index out of range");
    vec_set(c.vec, i, v);
}

Value ref_get(Value v) {
    if (v.tag != T_REF) return v;
    Ref *r = v.ref;
    switch (r->h.flags) {
    case REF_CELL: return r->base.cell->v;
    case REF_FIELD: return r->base.st->f[r->key.i];
    case REF_GLOBAL: return r->base.decl->value;
    default: return value_index(r->base, r->key);
    }
}

/* `*target = v`: writes through a reference to a scalar, or replaces the
 * contents of a shared object in place. */
void ref_set(Value target, Value v) {
    if (target.tag == T_REF) {
        Ref *r = target.ref;
        switch (r->h.flags) {
        case REF_CELL: r->base.cell->v = v; return;
        case REF_FIELD: r->base.st->f[r->key.i] = v; return;
        case REF_GLOBAL: r->base.decl->value = v; return;
        default: value_set_index(r->base, r->key, v); return;
        }
    }
    if (target.tag == v.tag && target.o != v.o) {
        if (target.tag == T_STRUCT && target.st->type == v.st->type) {
            memcpy(target.st->f, v.st->f, v.o->aux * sizeof(Value));
            return;
        }
        if (target.tag == T_VEC) {
            Vec *dst = target.vec, *src = value_clone(v).vec;
            Vec tmp = *dst; /* the copy keeps the old buffer and frees it later */
            dst->h.flags = src->h.flags;
            dst->len = src->len;
            dst->cap = src->cap;
            dst->v = src->v;
            src->h.flags = tmp.h.flags;
            src->len = tmp.len;
            src->cap = tmp.cap;
            src->v = tmp.v;
            return;
        }
        if (target.tag == T_MAP) {
            map_clear(target.map);
            for (int32_t i = 0; i < v.map->nent; i++)
                if (v.map->ent[i].key.tag != T_UNSET) map_set(target.map, v.map->ent[i].key, v.map->ent[i].val);
            return;
        }
    }
    if (target.tag == v.tag && IS_OBJ(target) && target.o == v.o) return;
    vm_panic("cannot assign through a value of type %.*s", STRARG(type_name_of(target)));
}
