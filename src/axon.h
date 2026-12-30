/* axon.h - shared declarations of the AXON interpreter.
 *
 * The interpreter is a pipeline of small, separate stages:
 *
 *   source text -> lexer.c -> parser.c -> compile.c -> vm.c
 *                  (tokens)   (AST)       (bytecode)   (execution)
 *
 * Everything that does not have to be C - the standard library, the static
 * type checker, the formatter, the package manager, ... - is written in AXON
 * and lives in lib/ and tools/. AXON code reaches the C side through
 * `extern fn` declarations, which the natives_*.c files implement.
 *
 * There is exactly one interpreter per process, so its state is one global
 * struct (`vm`) instead of a pointer threaded through every call.
 */
#ifndef AXON_H
#define AXON_H

#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AXON_VERSION "2.0.0"

/* The system that this file is compiled for. */
#if defined(__aarch64__) || defined(_M_ARM64)
#define AXON_ARCH "aarch64"
#elif defined(__x86_64__) || defined(_M_X64)
#define AXON_ARCH "x86_64"
#else
#define AXON_ARCH "unknown"
#endif
#if defined(_WIN32)
#define AXON_SYSTEM "pc-windows-gnu"
#elif defined(__APPLE__)
#define AXON_SYSTEM "apple-darwin"
#elif defined(__linux__) && defined(__GLIBC__)
#define AXON_SYSTEM "unknown-linux-gnu"
#elif defined(__linux__)
#define AXON_SYSTEM "unknown-linux-musl"
#else
#define AXON_SYSTEM "unknown-unix"
#endif
#define AXON_TARGET AXON_ARCH "-" AXON_SYSTEM

#if defined(__GNUC__) || defined(__clang__)
#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)
#define NORETURN __attribute__((noreturn))
#define NOINLINE __attribute__((noinline))
#if defined(__MINGW32__)
#define PRINTF_LIKE(f, a) __attribute__((format(gnu_printf, f, a)))
#else
#define PRINTF_LIKE(f, a) __attribute__((format(printf, f, a)))
#endif
#else
#define LIKELY(x) (x)
#define UNLIKELY(x) (x)
#define NORETURN __declspec(noreturn)
#define NOINLINE __declspec(noinline)
#define PRINTF_LIKE(f, a)
#endif

#define COUNT_OF(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* ------------------------------------------------------------------ */
/* Values                                                              */
/* ------------------------------------------------------------------ */

/* The kind of a value. Everything from T_STR on is a heap object; the same
 * numbers are used as `kind` in object headers. */
enum {
    T_UNSET = 0, /* a missing argument or an unused stack slot; never visible */
    T_VOID,      /* "no value": what statements and `-> void` calls produce */
    T_NONE,      /* the empty Option */
    T_BOOL,
    T_INT, /* 64-bit signed: `int` / `int64` */
    T_I8,
    T_I16,
    T_I32,
    T_U8,
    T_U16,
    T_U32,
    T_U64,
    T_FLOAT, /* `float64` */
    T_F32,

    T_STR,
    T_VEC,
    T_MAP,
    T_TUPLE,
    T_STRUCT,
    T_ENUM,
    T_RANGE,
    T_FN,      /* closures, plain functions and native functions */
    T_BOUND,   /* a method together with its receiver */
    T_TYPE,    /* a type used as a value: `int`, `Point`, `Vec(str)` */
    T_VARIANT, /* the constructor of an enum variant with a payload */
    T_MODULE,
    T_REF,    /* `mut ref x` of a scalar variable, field or element */
    T_HANDLE, /* an operating-system resource: file, socket, process, ... */
    T_TASK,
    T_CHAN,

    /* objects that never appear as program-visible values */
    T_CELL,
    T_PROTO,
    T_DECL,
    T_BUF,
    T_NTAGS
};

/* Option and Result do not allocate. `Some(x)`, `Ok(x)` and `Err(x)` are the
 * value x itself with a wrapper recorded in the upper half of its tag: a
 * stack of 2-bit layers, the outermost one in the lowest bits. Comparing a
 * whole tag with a T_* constant therefore never matches a wrapped value. */
enum { W_PLAIN = 0, W_SOME = 1, W_OK = 2, W_ERR = 3 };

#define KIND(v) ((uint32_t)(v).tag)
#define LAYERS(v) ((uint32_t)((v).tag >> 32))
#define LAYER(v) (LAYERS(v) & 3)

#define IS_INT(v) ((v).tag >= T_INT && (v).tag <= T_U64)
#define IS_FLOAT(v) ((v).tag == T_FLOAT || (v).tag == T_F32)
#define IS_NUM(v) ((v).tag >= T_INT && (v).tag <= T_F32)
#define IS_OBJ(v) (KIND(v) >= T_STR)

typedef struct Obj {
    uint8_t kind;  /* T_STR ..., or 0 for a free cell */
    uint8_t mark;  /* color of the collection that last reached it */
    uint8_t cls;   /* allocator size class; 0 for large objects */
    uint8_t flags; /* meaning depends on kind */
    uint32_t aux;  /* meaning depends on kind (usually an element count) */
} Obj;

typedef struct Str Str;
typedef struct Vec Vec;
typedef struct Map Map;
typedef struct Tuple Tuple;
typedef struct Struct Struct;
typedef struct Enum Enum;
typedef struct Range Range;
typedef struct Closure Closure;
typedef struct Bound Bound;
typedef struct Type Type;
typedef struct Variant Variant;
typedef struct Module Module;
typedef struct Ref Ref;
typedef struct Handle Handle;
typedef struct Task Task;
typedef struct Chan Chan;
typedef struct Cell Cell;
typedef struct Proto Proto;
typedef struct Decl Decl;
typedef struct Buf Buf;
typedef struct Node Node;
typedef struct Source Source;
typedef struct Diag Diag;

typedef struct Value {
    uint64_t tag; /* T_* in the low half, wrapper layers in the high half */
    union {
        int64_t i; /* T_BOOL and all integer kinds */
        uint64_t u;
        double f;
        Obj *o;
        Str *s;
        Vec *vec;
        Map *map;
        Tuple *tup;
        Struct *st;
        Enum *en;
        Range *range;
        Closure *fn;
        Bound *bound;
        Type *type;
        Variant *var;
        Module *mod;
        Ref *ref;
        Handle *handle;
        Task *task;
        Chan *chan;
        Cell *cell;
        Proto *proto;
        Decl *decl;
    };
} Value;

/* Strings are immutable UTF-8 of at most 4 GiB. `data` points at the inline
 * bytes, or into another string or buffer that `owner` keeps alive: slicing
 * is O(1) and repeated `s += x` is linear instead of quadratic. */
struct Str {
    Obj h;         /* aux = length in bytes; flags: STR_* */
    uint32_t hash; /* 0 = not computed yet */
    uint32_t pad;
    const char *data;
    union {
        Obj *owner; /* when STR_SHARED is set */
        char inl[8];
    };
};
#define STR_INTERNED 1
#define STR_SHARED 2
#define SLEN(s) ((int64_t)(s)->h.aux)
#define STRARG(s) (int)SLEN(s), (s)->data /* for "%.*s" */

struct Buf {
    Obj h;
    int64_t cap, used;
    char data[8];
};

/* A Vec whose elements are all uint8 is stored packed (VEC_BYTES); storing
 * any other value switches it to the general representation. */
struct Vec {
    Obj h;
    int64_t len, cap;
    union {
        Value *v;
        uint8_t *bytes;
    };
};
#define VEC_BYTES 1

typedef struct MapEntry {
    Value key; /* tag T_UNSET marks a removed entry */
    Value val;
    uint32_t hash;
} MapEntry;

/* Insertion-ordered hash map: `index` maps hashes to positions in `ent`. */
struct Map {
    Obj h;
    int32_t count; /* live entries */
    int32_t nent;  /* used positions in `ent`, including removed ones */
    int32_t cap;
    uint32_t mask; /* index size - 1; 0 while small enough to scan */
    int32_t *index;
    MapEntry *ent;
    uint32_t version; /* changes when entries move; guards iteration */
};

struct Tuple {
    Obj h; /* aux = element count */
    Value v[];
};

struct Struct {
    Obj h; /* aux = field count */
    Type *type;
    Value f[];
};

struct Enum {
    Obj h; /* aux = payload count */
    Variant *var;
    Value v[];
};

struct Range {
    Obj h; /* flags: RANGE_*; aux = kind of its elements */
    int64_t start, end;
};
#define RANGE_INCL 1
#define RANGE_NO_START 2
#define RANGE_NO_END 4

struct Cell {
    Obj h;
    Value v;
};

struct Ref {
    Obj h;      /* flags: REF_* */
    Value base; /* the cell, the container, or the Decl of a module variable */
    Value key;
};
enum { REF_CELL, REF_INDEX, REF_FIELD, REF_GLOBAL };

struct Closure {
    Obj h; /* aux = captured value count */
    Proto *p;
    Value up[];
};

struct Bound {
    Obj h;
    Value self;
    Closure *fn;
};

struct Handle {
    Obj h; /* aux = HANDLE_* */
    int64_t fd;
    void *ptr;
};
enum { HANDLE_CLOSED, HANDLE_FILE, HANDLE_SOCKET, HANDLE_TLS, HANDLE_TLS_CONTEXT, HANDLE_PROCESS, HANDLE_LIB };

/* ------------------------------------------------------------------ */
/* Types, functions, modules                                           */
/* ------------------------------------------------------------------ */

/* Implicit conversions happen only where a type is written down: annotated
 * bindings, parameters, return types, fields and payloads. Each such place
 * carries a code: a CO_* in the low 4 bits and, for wrappers, the codes of
 * the payloads in the bits above. */
enum {
    CO_NONE = 0,
    CO_INT, /* the numeric codes parallel T_INT ... T_F32 */
    CO_I8,
    CO_I16,
    CO_I32,
    CO_U8,
    CO_U16,
    CO_U32,
    CO_U64,
    CO_FLOAT,
    CO_F32,
    CO_OPTION, /* wrap a plain value in Some; payload code in bits 4-31 */
    CO_RESULT, /* wrap a plain value in Ok; Ok code in 4-19, Err code in 20-31 */
    CO_SELF,   /* parameters only: the numeric type of the first argument */
    CO_TYPE,   /* a tuple of types becomes a tuple type */
};
typedef uint32_t Coerce;

/* Argument checks for native functions, derived from their declared types. */
enum {
    CK_ANY = 0,
    CK_BOOL,
    CK_INT,
    CK_FLOAT,
    CK_STR,
    CK_VEC,
    CK_BYTES, /* Vec(uint8): packed on entry */
    CK_MAP,
    CK_FN,
    CK_TYPE,
    CK_HANDLE,
    CK_TASK,
    CK_CHAN,
    CK_RANGE,
};

/* A small hash table keyed by interned strings. */
typedef struct SymTab {
    Str **keys;
    Value *vals;
    uint32_t count, cap;
} SymTab;

typedef struct Field {
    Str *name;
    Coerce coerce;
    uint8_t has_default; /* DEF_* */
    Value def;           /* the default, or the function that computes it */
    Node *type_node;
} Field;
enum { DEF_NONE, DEF_CONST, DEF_CODE };

enum { TY_BUILTIN, TY_STRUCT, TY_ENUM, TY_TRAIT, TY_APPLIED, TY_TUPLE, TY_FN };

struct Type {
    Obj h;
    uint8_t kind; /* TY_* */
    uint8_t tag;  /* TY_BUILTIN: the kind of its instances */
    bool coerces;     /* some field needs a conversion on assignment */
    bool transparent; /* members it lacks are those of its first field (Arc) */
    bool mixed;       /* its eq and compare accept values of any type */
    Str *name;
    Module *module;
    SymTab methods; /* functions and associated constants */
    SymTab statics; /* functions that share their name with a method */
    SymTab fields;  /* TY_STRUCT: name -> index */
    int nfields;
    Field *field;
    int nvariants;
    Variant **variant;
    Type *fallback; /* where methods are looked up next (uint8 -> int) */
    Type **traits;  /* implemented traits */
    int ntraits;
    Value field_types; /* evaluated lazily: a tuple of types */
    Type *base;        /* TY_APPLIED: the generic type; otherwise itself */
    int nargs;         /* TY_APPLIED / TY_TUPLE / TY_FN (last = result) */
    Type **args;
    Node *node;       /* the declaration, for reflection */
    Closure *display; /* Printable.print when implemented */
    Closure *m_eq, *m_compare, *m_hash, *m_clone; /* user-defined overrides */
};

struct Variant {
    Obj h; /* aux = payload count */
    Type *type;
    Str *name;
    int index;
    Field *field; /* names are NULL for positional payloads */
    bool coerces;
    Value unit; /* the shared value of a variant without payload */
};

typedef struct Instr {
    uint8_t op;
    uint8_t x;
    uint16_t a;
    union {
        struct {
            uint16_t b, c;
        };
        int32_t imm;
    };
} Instr;

/* Inline cache of one field access or method call. */
typedef struct Cache {
    Str *name;
    Type *type;
    int32_t index; /* field position */
    Closure *fn;
} Cache;

typedef struct UpDesc {
    bool from_reg; /* captured from the parent's registers, not its captures */
    uint16_t index;
} UpDesc;

/* Outcome of a native call. */
enum {
    NR_OK,    /* `*ret` holds the result */
    NR_BLOCK, /* the task was parked; repeat the call when it wakes up */
    NR_CALL,  /* call vm.pending_fn with vm.pending_args as a tail call */
    NR_YIELD, /* done, but let other tasks run first */
};
typedef int (*NativeFn)(Value *args, int nargs, Value *ret);

/* A compiled function. */
struct Proto {
    Obj h;
    Str *name;
    Module *module;
    Source *src; /* the text that `pos` refers to; NULL = that of the module */
    Type *owner; /* the type a method belongs to, or NULL */
    NativeFn native;
    Instr *code;
    uint32_t *pos; /* source offset of each instruction */
    int ncode;
    Value *k;
    int nk;
    Cache *caches;
    int ncaches;
    UpDesc *ups;
    int nups;
    uint16_t nregs;
    uint8_t nparams; /* including `self` */
    uint8_t nreq;    /* parameters without a default */
    bool variadic;   /* the last parameter collects the remaining arguments */
    bool has_self;   /* an instance method */
    bool takes_type; /* parameter 0 is the type a static method is called on */
    bool simple;     /* called with exactly nparams arguments, no conversions */
    bool compiled;
    Coerce *coerce;  /* per parameter, or NULL */
    uint8_t *check;  /* natives: CK_* per parameter */
    Value *defaults; /* natives: constant default values */
    Str **params;    /* parameter names */
    Node *node;      /* the declaration (kept for lazy compilation) */
    Node *generics;  /* type parameters of the surrounding impl or trait */
    void *ffi;       /* binding of a foreign function */
};

enum { D_FN, D_TYPE, D_VARIANT, D_CONST, D_LET, D_MODULE };
enum { DS_READY, DS_PENDING, DS_RUNNING };

struct Decl {
    Obj h;
    uint8_t kind;  /* D_* */
    uint8_t state; /* DS_*: constants are evaluated on first use */
    bool is_mut;
    bool ambiguous; /* a variant name that several enums define */
    Str *name;
    Node *node;
    Module *module;
    Closure *init; /* computes a constant */
    Value value;
};

struct Source {
    char *path; /* as shown to users */
    char *text;
    uint32_t len;
    uint32_t *lines; /* offsets of line starts */
    uint32_t nlines;
};

/* A compile-time diagnostic. */
struct Diag {
    const char *code; /* "E050" */
    Str *message;
    Str *help; /* or NULL */
    Source *src;
    uint32_t pos, end;
};
typedef struct Diags {
    Diag *v;
    int n, cap;
} Diags;

enum { MOD_PARSED, MOD_DECLARING, MOD_READY };

/* A conversion that the type checker found necessary at an expression whose
 * type is not written down, such as the 1 in `floats.push(1)`. */
typedef struct Hint {
    uint32_t pos, end;
    Coerce code;
} Hint;

struct Module {
    Obj h;
    uint8_t state;
    bool is_std;  /* part of the standard library: may use `extern fn` */
    bool started; /* top-level statements have begun to run */
    bool checking; /* whoever compiles the module looks at `diags` */
    Str *name;    /* dotted name, e.g. "axon.ast" */
    Str *path;
    Source *src;
    Node *ast;
    struct Arena *arena;
    SymTab names;     /* name -> Decl */
    Module **imports; /* modules this one depends on, in order */
    int nimports;
    Closure *init; /* top-level statements, or NULL */
    Diags diags;
    Hint *hints; /* sorted by position */
    int nhints;
    Proto **protos; /* everything with code in this module */
    int nprotos, capprotos;
    int64_t (*cover)[2]; /* with vm.coverage: line of a statement, how often it ran */
    int ncover;
};

/* ------------------------------------------------------------------ */
/* Execution                                                           */
/* ------------------------------------------------------------------ */

typedef struct Frame {
    Closure *cl;
    const Instr *pc;
    Value *base;
    Value *ret;
    uint32_t flags; /* FR_* */
    uint32_t nargs;
} Frame;
enum {
    FR_STOP = 1,    /* return to the C code that called */
    FR_CATCH = 2,   /* a panic below becomes Err, a result becomes Ok */
    FR_DISCARD = 4, /* the result is thrown away (deferred calls) */
    FR_TASK = 8,    /* the first frame of a task */
    FR_UNWIND = 16, /* a deferred call that runs because of a panic */
    FR_GUARD = 32,  /* with FR_CATCH: also stops an interruption (Ctrl-C) */
};

/* A call that runs when a block ends. Blocks that take locks register a list
 * instead (none while it is empty), to which `hold` adds functions. */
typedef struct Defer {
    int frame;
    Value fn;
} Defer;

enum { TASK_READY, TASK_WAITING, TASK_DONE, TASK_FAILED };

/* The tasks started inside a `task_group` block. */
typedef struct Group {
    struct Group *parent;
    int frame;    /* index of the frame that opened the group */
    int live;     /* children still running */
    Task *waiter; /* the task blocked at the end of the group */
    Str *failure; /* first failure among the children */
    int refs;
} Group;

typedef struct Waiter {
    Task *task;
    uint32_t token;
} Waiter;

typedef struct WaitList {
    Waiter *v;
    int head, n, cap; /* waiting: v[head] ... v[n - 1] */
} WaitList;

struct Task {
    Obj h;
    uint8_t state;
    bool cancelled;
    bool detached;  /* nobody has a handle: failures are reported at once */
    bool observed;  /* someone joined the task or its group reports failures */
    bool timed_out; /* the last wait ended because its deadline passed */
    int64_t id;
    Value *stack, *stack_end;
    Frame *frames;
    int nframes, capframes;
    Defer *defers;
    int ndefers, capdefers;
    Value result; /* T_UNSET until the task has finished */
    Str *failure;   /* the message of the panic that ended it */
    Str *trace;     /* where that panic happened */
    Str *unwinding; /* the panic whose deferred calls are running */
    WaitList joiners;
    Group *group;    /* the group new children join */
    Group *member;   /* the group this task belongs to */
    int64_t wait_fd; /* -1 when not waiting for I/O */
    int wait_events;
    int64_t deadline;    /* monotonic nanoseconds, or -1 */
    uint32_t wait_token; /* identifies one wait; stale wake-ups are ignored */
    Task *next;          /* ready-queue link */
    Task *all_prev, *all_next;
};

struct Chan {
    Obj h;
    bool closed;
    int64_t cap; /* buffer capacity; 0 = rendezvous */
    Value *q;    /* ring buffer */
    int64_t qcap, head, len;
    WaitList recvq, sendq;
};

typedef struct VM {
    int64_t budget; /* counts down on calls and loops; <= 0 -> safepoint */
    Task *cur;
    Task *main_task;
    Task *tasks; /* all unfinished tasks */
    Task *ready_head, *ready_tail;
    int64_t next_task_id;
    int nested; /* depth of vm_call: tasks cannot switch while > 0 */
    jmp_buf *handler; /* where a panic continues */
    Str *panic_msg;
    Str *panic_trace;
    volatile int interrupted; /* Ctrl-C was pressed */
    bool wrapping;            /* --release: integer overflow wraps */
    bool coverage;            /* count how often statements run */
    int exit_code;
    bool stopping; /* unwinding because of Ctrl-C */

    Proto *callee; /* the native function that is running */
    /* a call requested by a native function (NR_CALL) */
    Value pending_fn;
    Value pending_args[256];
    int pending_nargs;
    uint32_t pending_flags;

    /* the heap */
    int immortal; /* > 0: allocations are permanent (program data) */
    uint8_t color;
    int64_t debt; /* bytes allocated since the last collection */
    int64_t limit;
    int64_t live;
    int64_t collections;
    bool stress; /* AXON_GC_STRESS: collect at every safepoint */
    Value *roots;
    int nroots, caproots;

    /* interned strings */
    Str **strings;
    uint32_t nstrings, capstrings;
    Str *ascii[128]; /* one-character strings */
    Str *empty;

    Type *types[T_NTAGS]; /* type of each builtin kind */
    Type *t_option, *t_result, *t_any, *t_printable;
    Str *s_self, *s_Self, *s_main, *s_print, *s_iter, *s_next, *s_close, *s_new;
    Str *s_eq, *s_compare, *s_hash, *s_clone, *s_index, *s_set_index, *s_underscore;
    Str *s_op[16]; /* names of the operator methods, by OPM_* */

    Module *core;
    Module **modules;
    int nmodules, capmodules;
    Value argv; /* program arguments: Vec(str) */
    char *exe_path;
    Str *program; /* a program scheduled by Runtime.exec */
    Value program_args;
} VM;

extern VM vm;

/* Operators that types can define as methods. */
enum {
    OPM_ADD, OPM_SUB, OPM_MUL, OPM_DIV, OPM_MOD, OPM_AND, OPM_OR, OPM_XOR,
    OPM_SHL, OPM_SHR, OPM_NEG, OPM_NOT, OPM_COUNT
};

/* ------------------------------------------------------------------ */
/* Constructors and small helpers                                      */
/* ------------------------------------------------------------------ */

static inline Value v_raw(uint64_t tag, int64_t i) {
    Value v;
    v.tag = tag;
    v.i = i;
    return v;
}
static inline Value v_int(int64_t i) { return v_raw(T_INT, i); }
static inline Value v_bool(bool b) { return v_raw(T_BOOL, b); }
static inline Value v_void(void) { return v_raw(T_VOID, 0); }
static inline Value v_none(void) { return v_raw(T_NONE, 0); }
static inline Value v_unset(void) { return v_raw(T_UNSET, 0); }
static inline Value v_float(double f) {
    Value v;
    v.tag = T_FLOAT;
    v.f = f;
    return v;
}
static inline Value v_obj(void *p) {
    Value v;
    v.tag = ((Obj *)p)->kind;
    v.o = (Obj *)p;
    return v;
}
static inline Value v_str(Str *s) {
    Value v;
    v.tag = T_STR;
    v.s = s;
    return v;
}
Value v_wrap(Value v, unsigned layer);
static inline Value v_unwrap(Value v) {
    v.tag = (uint64_t)KIND(v) | ((uint64_t)(LAYERS(v) >> 2) << 32);
    return v;
}
static inline Value v_some(Value v) { return v_wrap(v, W_SOME); }
static inline Value v_ok(Value v) { return v_wrap(v, W_OK); }
static inline Value v_err(Value v) { return v_wrap(v, W_ERR); }

/* A growable byte buffer for building text in C. */
typedef struct SB {
    char *data;
    size_t len, cap;
} SB;
void sb_reserve(SB *b, size_t extra);
void sb_put(SB *b, const char *s, size_t n);
void sb_puts(SB *b, const char *s);
void sb_putc(SB *b, char c);
void sb_putstr(SB *b, const Str *s);
void sb_utf8(SB *b, uint32_t cp);
void sb_printf(SB *b, const char *fmt, ...) PRINTF_LIKE(2, 3);
void sb_free(SB *b);
Str *sb_finish(SB *b); /* turns the buffer into a string and frees it */
const char *sb_cstr(SB *b);

/* Integer arithmetic that reports overflow. */
#if defined(__GNUC__) || defined(__clang__)
#define add_overflow(a, b, r) __builtin_add_overflow(a, b, r)
#define sub_overflow(a, b, r) __builtin_sub_overflow(a, b, r)
#define mul_overflow(a, b, r) __builtin_mul_overflow(a, b, r)
#else
static inline bool add_overflow(int64_t a, int64_t b, int64_t *r) {
    *r = (int64_t)((uint64_t)a + (uint64_t)b);
    return ((a ^ *r) & (b ^ *r)) < 0;
}
static inline bool sub_overflow(int64_t a, int64_t b, int64_t *r) {
    *r = (int64_t)((uint64_t)a - (uint64_t)b);
    return ((a ^ b) & (a ^ *r)) < 0;
}
static inline bool mul_overflow(int64_t a, int64_t b, int64_t *r) {
    *r = (int64_t)((uint64_t)a * (uint64_t)b);
    if (a == 0 || b == 0) return false;
    if ((a == -1 && b == INT64_MIN) || (b == -1 && a == INT64_MIN)) return true;
    return *r / b != a;
}
#endif

/* gc.c */
void gc_init(void);
void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t size);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
void *gc_new(size_t size, int kind);
Buf *gc_buffer(int64_t cap); /* a Buf with room for cap bytes */
void gc_account(int64_t bytes); /* memory attached to objects */
void gc_collect(void);
void gc_root(Value v); /* keeps v alive until gc_unroot */
void gc_unroot(int n);
void gc_mark(Value v);
void gc_mark_obj(void *o);

/* str.c */
Str *str_new(const char *data, int64_t len);
Str *str_alloc(int64_t len, char **data); /* contents to be filled in */
Str *str_c(const char *cstr);
Str *str_printf(const char *fmt, ...) PRINTF_LIKE(1, 2);
Str *str_intern(const char *data, int64_t len);
Str *str_intern_c(const char *cstr);
Str *str_intern_str(Str *s);
Str *str_slice(Str *s, int64_t start, int64_t end);
Str *str_concat(Str *a, Str *b);
Str *str_char(const char *p, int n);
uint32_t str_hash(Str *s);
int str_cmp(const Str *a, const Str *b);
char *str_cstr(const Str *s); /* malloc'ed, NUL-terminated copy */
bool str_is(const Str *s, const char *cstr);
int64_t mem_find(const char *hay, int64_t n, const char *needle, int64_t m);
uint32_t hash_bytes(const char *p, int64_t n);
int utf8_decode(const char *p, const char *end, uint32_t *cp); /* bytes used, 0 = invalid */
int utf8_encode(uint32_t cp, char *out);
uint32_t char_upper(uint32_t c);
uint32_t char_lower(uint32_t c);
bool char_is_letter(uint32_t c);
bool utf8_valid(const char *p, int64_t n);
Str *str_lossy(const char *p, int64_t n); /* invalid bytes become U+FFFD */
static inline bool str_eq(const Str *a, const Str *b) {
    if (a == b) return true;
    if (a->h.aux != b->h.aux) return false;
    if ((a->h.flags & b->h.flags) & STR_INTERNED) return false;
    return memcmp(a->data, b->data, a->h.aux) == 0;
}

/* data.c - vectors, maps, tables and generic operations on values */
Vec *vec_new(int64_t cap);
Vec *vec_bytes(const void *data, int64_t len);
void vec_push(Vec *v, Value x);
void vec_reserve(Vec *v, int64_t cap);
void vec_unpack(Vec *v); /* switch to the general representation */
bool value_to_bytes(Value *v); /* the reverse; false if an element is no byte */
void vec_set(Vec *v, int64_t i, Value x);
static inline Value vec_get(const Vec *v, int64_t i) {
    return UNLIKELY(v->h.flags & VEC_BYTES) ? v_raw(T_U8, v->bytes[i]) : v->v[i];
}
Map *map_new(void);
Value *map_find(Map *m, Value key);
void map_set(Map *m, Value key, Value val);
bool map_remove(Map *m, Value key, Value *old);
void map_clear(Map *m);
uint32_t value_hash(Value v);
bool value_eq(Value a, Value b);
int value_cmp(Value a, Value b); /* -1, 0, 1, or 2 when unordered (NaN) */
Value value_clone(Value v);
Value value_clone_fields(Value v); /* without a `clone` method of v itself */
void symtab_set(SymTab *t, Str *key, Value val);
Value *symtab_get(const SymTab *t, const Str *key);
Tuple *tuple_new(int n);
Struct *struct_new(Type *t);
Enum *enum_new(Variant *v);
Range *range_new(int64_t start, int64_t end, int flags, int elem_kind);
Handle *handle_new(int kind, int64_t fd, void *ptr);
Cell *cell_new(Value v);
Closure *closure_new(Proto *p, int nups);
Value v_errf(const char *fmt, ...) PRINTF_LIKE(1, 2);
Value ref_get(Value v); /* follows T_REF; other values are returned as is */
void ref_set(Value target, Value v);
void range_bounds(const Range *r, int64_t len, int64_t *start, int64_t *end);
Value value_slice(Value c, const Range *r);
Value value_index(Value c, Value k);
void value_set_index(Value c, Value k, Value v);
extern int value_depth;

/* format.c - values to text */
void format_value(SB *b, Value v);
void format_spec(SB *b, Value v, const char *spec, int64_t n);
void format_float(SB *b, double v, bool single);
Str *value_to_str(Value v);
Type *type_of(Value v);
Str *type_name_of(Value v);
Str *type_display_name(Type *t);

/* module.c - modules, declarations, types and diagnostics */
Module *module_load(Str *name, Module *from); /* NULL when it does not exist */
char *module_find(Str *name, Module *from);   /* its malloc'ed path, or NULL */
Module *module_open(const char *path, Str *name);
Module *module_from_text(Str *name, const char *path, const char *text, size_t len, bool is_std);
bool module_declare(Module *m); /* false when there are errors */
void module_declare_items(Module *m, Node **items, int n);
bool module_check_errors(Module *m); /* prints diagnostics; true when there are none */
bool module_compile_all(Module *m);  /* the module and what it imports; false on errors */
void module_set_hints(const char *path, Hint *hints, int n); /* takes ownership */
void module_take_hints(Module *m);
Decl *module_get(Module *m, const char *name);
Value module_value(Module *m, const char *name);
Value decl_value(Decl *d); /* evaluates constants */
void module_mark_variables(void);
Decl *lookup_decl(Module *m, const Str *name); /* also looks into the prelude */
Str *suggest_name(Module *m, const Str *name); /* a similar name in scope, or NULL */
Type *type_new(int kind, Str *name, Module *m);
Type *type_apply(Type *base, int n, Type **args);
Type *type_compound(int kind, int n, Type **args); /* TY_TUPLE, TY_FN */
Value *type_method(Type *t, const Str *name);
Value *type_static(Type *t, const Str *name); /* for `Type.name` */
Value type_field_types(Type *t);
Value variant_field_types(Variant *v);
/* What names mean inside a type that is being evaluated. */
typedef struct TypeCtx {
    Module *m;
    Node *generics[2]; /* N_GENERICS in scope, or NULL */
    Type *self;        /* the meaning of `Self`, or NULL */
    bool (*is_variable)(void *arg, Str *name); /* a type passed at run time */
    void *arg;
    Node *unknown; /* set to the first name that could not be resolved */
} TypeCtx;
/* NULL stands for a type that is only known at run time. */
Type *type_eval(TypeCtx *c, Node *t);
Coerce type_coerce(Type *t);
Coerce type_param_coerce(Type *t); /* the same for a parameter */
char *path_join(const char *a, const char *b);
void diag_add(Diags *d, const char *code, Source *src, uint32_t pos, uint32_t end, Str *help,
              const char *fmt, ...) PRINTF_LIKE(7, 8);
void diag_render(SB *b, const Diag *d, bool color);
const char *diag_title(const char *code);
Source *source_new(const char *path, const char *text, size_t len);
void source_pos(Source *src, uint32_t offset, int *line, int *col);
void compile_init(void);

/* compile.c */
void compile_proto(Proto *p);
void compile_module_code(Module *m); /* all functions, and the top-level statements */
bool session_compile(Module *session, const char *text, size_t len, Closure **code, Str **defined);

/* vm.c - running bytecode */
void vm_init(void);
Value vm_call(Value fn, int nargs, const Value *args);
Closure *vm_stub(int nargs); /* calls its first argument with the others */
bool vm_run(Value fn, int nargs, const Value *args, Value *result); /* in the main task */
int vm_run_main(Module *m); /* the whole program; returns the exit status */
NORETURN void vm_panic(const char *fmt, ...) PRINTF_LIKE(1, 2);
NORETURN void vm_panic_str(Str *msg);
NORETURN void vm_exit(int code);
bool vm_protect(void (*fn)(void *), void *arg); /* false when it panicked */
void vm_report_panic(void);
void vm_grow_stack(Task *t, Value *need);
Frame *vm_push_frame(Task *t, Closure *cl, Value *base, Value *ret, uint32_t flags);
bool coerce_value(Value *v, Coerce code);
void coerce_or_panic(Value *v, Coerce code);
Value cast_value(Value v, Type *to);
bool value_is(Value v, Type *t);
bool type_implements(Type *t, Type *trait);
#define STACK_SLACK 300 /* slots that exist behind stack_end */

/* sched.c - tasks, channels and waiting */
Task *task_new(void);
Task *task_spawn(Value fn);
void task_finish(Task *t, Value result, Str *failure);
int task_wait(int64_t fd, int events, int64_t deadline); /* returns NR_BLOCK */
void task_wake(Task *t);
void task_cancel(Task *t);
void task_observe(Task *t); /* somebody has seen how the task ended */
NORETURN void raise_interrupt(void); /* ends the program, as a panic of the main task */
void task_report_unobserved(void);
void schedule(void);   /* switches to a task that can run; waits for one */
void task_yield(void); /* lets other tasks run, if there are any */
void waitlist_add(WaitList *l, Task *t);
bool waitlist_wake_one(WaitList *l);
void waitlist_wake_all(WaitList *l);
void group_open(Task *t);
bool group_close(Task *t); /* false when the task has to wait first */
void group_abandon(Task *t);
Chan *chan_new(int64_t cap);
bool chan_send(Chan *c, Value v);
int chan_recv(Chan *c, Value *out); /* 1 = received, 0 = empty, -1 = closed */
int chan_receive(Chan *c, Value *out); /* waits for a value; NR_OK or NR_BLOCK */
void chan_close(Chan *c);
int chan_select(Value *ops, int n, Value *out, bool otherwise); /* -1 = wait */
void vm_mark_roots(void);
void vm_mark_task(Task *t);
void vm_free_task(Task *t);
void waitlist_mark(WaitList *l);
int64_t mono_now(void); /* nanoseconds */
#define WAIT_READ 1
#define WAIT_WRITE 2

/* disasm.c */
void disassemble(Proto *p, SB *out);

/* natives.c - the table of functions behind `extern fn` */
typedef struct NativeDef {
    const char *name; /* "module.function" or "module.Type.method" */
    NativeFn fn;
} NativeDef;
NativeFn native_find(const char *name);
void natives_init(void);
void natives_register(const NativeDef *defs);
void natives_core_init(void);
void natives_sys_init(void);
void natives_regex_init(void);
void natives_gzip_init(void);
void natives_net_init(void);
void natives_ast_init(void);
void natives_ffi_init(void);
void ffi_bind(Proto *p, Str *library);
void handle_close(Handle *h);
Value error_value(const char *kind, const char *fmt, ...) PRINTF_LIKE(2, 3); /* Err((kind, message)) */
Value os_error(int code);
bool data_bytes(Value v, const char **data, int64_t *len); /* of a str or Vec(uint8) */
bool must_wait(int fd, int events);
bool random_fill(void *out, size_t n);
void out_write(int stream, const char *data, size_t len); /* 1 = stdout, 2 = stderr */
void out_flush(void);
void out_release(void);
char *file_read_all(const char *path, size_t *len);

/* The embedded copy of lib/ and tools/ (generated at build time). */
typedef struct EmbeddedFile {
    const char *path;
    const unsigned char *data;
    uint32_t len;
} EmbeddedFile;
extern const EmbeddedFile embedded_files[];
extern const int embedded_count;
/* Reads "lib/json.ax" or "tools/axc.ax" from AXON_HOME when it is set, or
 * else from the embedded copy. Returns malloc'ed text or NULL. */
char *stdlib_read(const char *path, size_t *len);
/* Files appended to the executable by `axc compile`. */
char *bundle_read(const char *path, size_t *len);
void bundle_add(const char *path, const char *text, size_t len);
bool bundle_load(void);
bool bundle_complete(void);

#endif
