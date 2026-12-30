/* gc.c - memory management: a non-moving mark-and-sweep collector.
 *
 * Small objects live in 64 KiB blocks of equally sized cells, one list of
 * blocks per size class; larger ones are allocated individually. Sweeping is
 * lazy: a block is swept when its size class next needs free cells.
 *
 * A collection only ever starts at a safepoint of the VM (vm.c), never inside
 * an allocation. C code may therefore keep object pointers in local variables
 * freely, unless it calls back into AXON code through vm_call - then it has to
 * protect objects that are not reachable otherwise with gc_root.
 *
 * Program data (functions, types, modules, literals) is "immortal": it is
 * allocated while vm.immortal is set, is never freed, and is never traversed.
 */
#include "axon.h"

#define BLOCK_BYTES (64 * 1024)
#define MAX_SMALL 512
#define MARK_IMMORTAL 0xff
#define MIN_LIMIT (16 * 1024 * 1024)

typedef struct Block {
    struct Block *next;
    uint32_t cell; /* bytes per cell */
    uint32_t count;
    char *cells;
} Block;

typedef struct Large {
    struct Large *next;
    size_t size;
    /* the object follows, 16-byte aligned */
} Large;
#define LARGE_HEADER ((sizeof(Large) + 15) & ~(size_t)15)

typedef struct FreeCell {
    Obj h;
    struct FreeCell *next;
} FreeCell;

static const uint16_t class_size[] = {0,   16,  32,  48,  64,  80,  96, 112,
                                      128, 160, 192, 224, 256, 320, 384, 448, 512};
#define NCLASSES COUNT_OF(class_size)

static uint8_t class_of[MAX_SMALL / 16 + 1];
static FreeCell *free_cells[NCLASSES];
static Block *blocks[NCLASSES];      /* all blocks of a class */
static Block *unswept[NCLASSES];     /* the next block to sweep */
static Large *large_objects;

static Obj **mark_stack;
static size_t mark_len, mark_cap;

static char *immortal_pos, *immortal_end;

/* ------------------------------------------------------------------ */
/* malloc wrappers                                                     */
/* ------------------------------------------------------------------ */

static NORETURN void out_of_memory(void) {
    fputs("axon: out of memory\n", stderr);
    exit(1);
}

void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) out_of_memory();
    return p;
}

void *xcalloc(size_t n, size_t size) {
    void *p = calloc(n ? n : 1, size ? size : 1);
    if (!p) out_of_memory();
    return p;
}

void *xrealloc(void *p, size_t n) {
    p = realloc(p, n ? n : 1);
    if (!p) out_of_memory();
    return p;
}

char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    return memcpy(xmalloc(n), s, n);
}

/* ------------------------------------------------------------------ */
/* Allocation                                                          */
/* ------------------------------------------------------------------ */

void gc_account(int64_t bytes) {
    vm.debt += bytes;
    if (vm.debt > vm.limit) vm.budget = 0; /* collect at the next safepoint */
}

static void init_classes(void) {
    int c = 1;
    for (int i = 0; i <= MAX_SMALL / 16; i++) {
        if (i * 16 > class_size[c]) c++;
        class_of[i] = (uint8_t)c;
    }
}

static void finalize(Obj *o) {
    switch (o->kind) {
    case T_VEC: free(((Vec *)o)->v); break;
    case T_MAP:
        free(((Map *)o)->index);
        free(((Map *)o)->ent);
        break;
    case T_HANDLE: handle_close((Handle *)o); break;
    case T_TASK: vm_free_task((Task *)o); break;
    case T_CHAN: {
        Chan *c = (Chan *)o;
        free(c->q);
        free(c->recvq.v);
        free(c->sendq.v);
        break;
    }
    default: break;
    }
}

/* Frees the unreachable cells of a block; returns the list of free cells. */
static FreeCell *sweep_block(Block *b) {
    FreeCell *list = NULL;
    uint8_t color = vm.color;
    for (char *p = b->cells + (size_t)b->cell * (b->count - 1); p >= b->cells; p -= b->cell) {
        Obj *o = (Obj *)p;
        if (o->kind) {
            if (o->mark == color) continue;
            if (o->kind != T_STR) finalize(o);
            o->kind = 0;
        }
        ((FreeCell *)o)->next = list;
        list = (FreeCell *)o;
    }
    return list;
}

static NOINLINE FreeCell *refill(int c) {
    while (unswept[c]) {
        Block *b = unswept[c];
        unswept[c] = b->next;
        FreeCell *list = sweep_block(b);
        if (list) return list;
    }
    char *mem = xmalloc(BLOCK_BYTES);
    Block *b = (Block *)mem;
    size_t header = (sizeof(Block) + 15) & ~(size_t)15;
    b->cell = class_size[c];
    b->count = (uint32_t)((BLOCK_BYTES - header) / b->cell);
    b->cells = mem + header;
    b->next = blocks[c];
    blocks[c] = b;
    FreeCell *list = NULL;
    for (char *p = b->cells + (size_t)b->cell * (b->count - 1); p >= b->cells; p -= b->cell) {
        FreeCell *f = (FreeCell *)p;
        f->h.kind = 0;
        f->next = list;
        list = f;
    }
    return list;
}

static void *immortal_new(size_t size) {
    size = (size + 15) & ~(size_t)15;
    if (size > 4096) return xcalloc(1, size);
    if ((size_t)(immortal_end - immortal_pos) < size) {
        immortal_pos = xcalloc(1, 256 * 1024);
        immortal_end = immortal_pos + 256 * 1024;
    }
    void *p = immortal_pos;
    immortal_pos += size;
    return p;
}

/* Returns zeroed memory with an initialized header. */
void *gc_new(size_t size, int kind) {
    Obj *o;
    if (UNLIKELY(vm.immortal > 0)) {
        o = immortal_new(size);
        o->kind = (uint8_t)kind;
        o->mark = MARK_IMMORTAL;
        return o;
    }
    if (LIKELY(size <= MAX_SMALL)) {
        int c = class_of[(size + 15) >> 4];
        FreeCell *f = free_cells[c];
        if (UNLIKELY(!f)) f = refill(c);
        free_cells[c] = f->next;
        o = (Obj *)f;
        memset(o, 0, size);
        o->cls = (uint8_t)c;
    } else {
        Large *l = xmalloc(LARGE_HEADER + size);
        l->next = large_objects;
        l->size = size;
        large_objects = l;
        o = (Obj *)((char *)l + LARGE_HEADER);
        /* strings and buffers fill in their own contents */
        memset(o, 0, kind == T_STR || kind == T_BUF ? sizeof(Buf) : size);
    }
    o->kind = (uint8_t)kind;
    o->mark = vm.color;
    vm.debt += (int64_t)size;
    if (UNLIKELY(vm.debt > vm.limit)) vm.budget = 0;
    return o;
}

Buf *gc_buffer(int64_t cap) {
    Buf *b = gc_new(offsetof(Buf, data) + (size_t)cap, T_BUF);
    b->cap = cap;
    b->used = 0;
    return b;
}

/* ------------------------------------------------------------------ */
/* Marking                                                             */
/* ------------------------------------------------------------------ */

void gc_mark_obj(void *p) {
    Obj *o = p;
    if (!o || o->mark == vm.color || o->mark == MARK_IMMORTAL) return;
    o->mark = vm.color;
    if (o->kind == T_STR && !(o->flags & STR_SHARED)) {
        vm.live += (int64_t)sizeof(Str) + o->aux;
        return;
    }
    if (mark_len == mark_cap) {
        mark_cap = mark_cap ? mark_cap * 2 : 1024;
        mark_stack = xrealloc(mark_stack, mark_cap * sizeof *mark_stack);
    }
    mark_stack[mark_len++] = o;
}

void gc_mark(Value v) {
    if (IS_OBJ(v)) gc_mark_obj(v.o);
}

static void mark_values(const Value *v, int64_t n) {
    for (int64_t i = 0; i < n; i++)
        if (IS_OBJ(v[i])) gc_mark_obj(v[i].o);
}

static void trace(Obj *o) {
    int64_t size = 32;
    switch (o->kind) {
    case T_STR:
        gc_mark_obj(((Str *)o)->owner);
        break;
    case T_BUF: size = 32 + ((Buf *)o)->cap; break;
    case T_VEC: {
        Vec *v = (Vec *)o;
        if (v->h.flags & VEC_BYTES) {
            size += v->cap;
        } else {
            mark_values(v->v, v->len);
            size += v->cap * (int64_t)sizeof(Value);
        }
        break;
    }
    case T_MAP: {
        Map *m = (Map *)o;
        for (int32_t i = 0; i < m->nent; i++) {
            if (m->ent[i].key.tag == T_UNSET) continue;
            gc_mark(m->ent[i].key);
            gc_mark(m->ent[i].val);
        }
        size = 64 + m->cap * (int64_t)sizeof(MapEntry) + (m->mask ? (m->mask + 1) * 4 : 0);
        break;
    }
    case T_TUPLE:
        mark_values(((Tuple *)o)->v, o->aux);
        size = 8 + o->aux * 16;
        break;
    case T_STRUCT:
        mark_values(((Struct *)o)->f, o->aux);
        size = 16 + o->aux * 16;
        break;
    case T_ENUM:
        mark_values(((Enum *)o)->v, o->aux);
        size = 16 + o->aux * 16;
        break;
    case T_FN:
        mark_values(((Closure *)o)->up, o->aux);
        size = 16 + o->aux * 16;
        break;
    case T_BOUND:
        gc_mark(((Bound *)o)->self);
        gc_mark_obj(((Bound *)o)->fn);
        break;
    case T_REF:
        gc_mark(((Ref *)o)->base);
        gc_mark(((Ref *)o)->key);
        break;
    case T_CELL: gc_mark(((Cell *)o)->v); break;
    case T_TASK: vm_mark_task((Task *)o); break;
    case T_CHAN: {
        Chan *c = (Chan *)o;
        for (int64_t i = 0; i < c->len; i++) gc_mark(c->q[(c->head + i) % c->qcap]);
        waitlist_mark(&c->recvq);
        waitlist_mark(&c->sendq);
        size = 128 + c->qcap * 16;
        break;
    }
    default: break;
    }
    vm.live += size;
}

void gc_root(Value v) {
    if (vm.nroots == vm.caproots) {
        vm.caproots = vm.caproots ? vm.caproots * 2 : 64;
        vm.roots = xrealloc(vm.roots, (size_t)vm.caproots * sizeof(Value));
    }
    vm.roots[vm.nroots++] = v;
}

void gc_unroot(int n) { vm.nroots -= n; }

void gc_collect(void) {
    /* finish sweeping with the old color before choosing a new one */
    for (int c = 1; c < NCLASSES; c++) {
        for (; unswept[c]; unswept[c] = unswept[c]->next) sweep_block(unswept[c]);
        free_cells[c] = NULL; /* the sweep of the new cycle finds them again */
    }

    vm.color = vm.color == 1 ? 2 : 1;
    vm.live = 0;
    vm.collections++;
    for (int i = 0; i < vm.nroots; i++) gc_mark(vm.roots[i]);
    vm_mark_roots();
    while (mark_len > 0) trace(mark_stack[--mark_len]);

    for (int c = 1; c < NCLASSES; c++) unswept[c] = blocks[c];
    Large **link = &large_objects;
    while (*link) {
        Large *l = *link;
        Obj *o = (Obj *)((char *)l + LARGE_HEADER);
        if (o->mark == vm.color) {
            link = &l->next;
        } else {
            *link = l->next;
            finalize(o);
            free(l);
        }
    }
    vm.debt = 0;
    vm.limit = vm.live > MIN_LIMIT ? vm.live : MIN_LIMIT;
}

void gc_init(void) {
    init_classes();
    vm.color = 1;
    vm.limit = MIN_LIMIT;
    vm.stress = getenv("AXON_GC_STRESS") != NULL;
}
