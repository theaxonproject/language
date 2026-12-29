/* ffi.c - calling functions of C libraries.
 *
 *   extern "m"
 *       fn cbrt(x: float64) -> float64
 *
 * The library is loaded when one of its functions is first called; "C" stands
 * for the C library itself. Integers, floats, bool, str (passed as a pointer
 * to a NUL-terminated copy), Vec(uint8) (a pointer to its bytes) and pointers
 * (`*const T`, `*mut T`; an int in AXON) can be passed and, except for the
 * bytes, returned. */
#include "ast.h"

#include <errno.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

enum { C_VOID, C_BOOL, C_INT, C_FLOAT, C_FLOAT32, C_STR, C_OPT_STR, C_BYTES, C_POINTER, C_BAD };

/* How many arguments of each kind can be passed. Further integers would go on
 * the stack, whose layout differs on Apple's ARM processors. */
#define MAX_FLOATS 8
#if defined(__APPLE__) && defined(__aarch64__)
#define MAX_INTS 8
#else
#define MAX_INTS 12
#endif

typedef struct Ffi {
    Str *library;
    char *name;
    void *address;
    uint8_t result, result_tag;
    uint8_t *param;
} Ffi;

static int last_errno;

/* The C type behind a declared type; `tag` receives the kind of integers. */
static int c_type(Module *m, Node *t, uint8_t *tag) {
    if (!t) return C_VOID;
    if (t->kind == N_TPTR) return C_POINTER;
    if (t->kind == N_TREF) return c_type(m, t->a, tag);
    TypeCtx c = {.m = m};
    Type *type = type_eval(&c, t);
    if (!type) return C_BAD;
    if (t->kind == N_TOPT) return type->args[0] == vm.types[T_STR] ? C_OPT_STR : C_BAD;
    if (type->kind == TY_APPLIED) return type->base == vm.types[T_VEC] && type->args[0] == vm.types[T_U8] ? C_BYTES : C_BAD;
    if (type->kind != TY_BUILTIN) return C_BAD;
    *tag = type->tag;
    switch (type->tag) {
    case T_VOID: return C_VOID;
    case T_BOOL: return C_BOOL;
    case T_INT: case T_I8: case T_I16: case T_I32: case T_U8: case T_U16: case T_U32: case T_U64: return C_INT;
    case T_FLOAT: return C_FLOAT;
    case T_F32: return C_FLOAT32;
    case T_STR: return C_STR;
    default: return C_BAD;
    }
}

static void *open_library(const char *name) {
#ifdef _WIN32
    return (void *)LoadLibraryA(name);
#else
    return dlopen(name, RTLD_LAZY | RTLD_GLOBAL);
#endif
}

static void *find_library(const char *name) {
    char buf[512];
    if (strpbrk(name, "./\\")) return open_library(name);
#if defined(_WIN32)
    static const char *const forms[] = {"%s.dll", "lib%s.dll"};
#elif defined(__APPLE__)
    static const char *const forms[] = {"lib%s.dylib", "/opt/homebrew/lib/lib%s.dylib", "/usr/local/lib/lib%s.dylib"};
#else
    static const char *const forms[] = {"lib%s.so"};
#endif
    for (int i = 0; i < COUNT_OF(forms); i++) {
        snprintf(buf, sizeof buf, forms[i], name);
        void *lib = open_library(buf);
        if (lib) return lib;
    }
#if !defined(_WIN32) && !defined(__APPLE__)
    for (int version = 0; version < 30; version++) { /* without development files only libz.so.1 exists */
        snprintf(buf, sizeof buf, "lib%s.so.%d", name, version);
        void *lib = open_library(buf);
        if (lib) return lib;
    }
#endif
    return NULL;
}

static void *find_symbol(Ffi *f) {
    char *library = str_cstr(f->library);
    bool c_library = strcmp(library, "C") == 0 || strcmp(library, "c") == 0;
    void *address = NULL;
#ifdef _WIN32
    static const char *const system[] = {"ucrtbase.dll", "msvcrt.dll", "kernel32.dll"};
    if (c_library)
        for (int i = 0; i < COUNT_OF(system) && !address; i++) address = (void *)GetProcAddress(LoadLibraryA(system[i]), f->name);
#else
    if (c_library) address = dlsym(RTLD_DEFAULT, f->name);
#endif
    if (!c_library) {
        void *lib = find_library(library);
        if (!lib) vm_panic("cannot load the library \"%s\"", library);
#ifdef _WIN32
        address = (void *)GetProcAddress((HMODULE)lib, f->name);
#else
        address = dlsym(lib, f->name);
#endif
    }
    if (!address) vm_panic("the library \"%s\" has no function `%s`", library, f->name);
    free(library);
    return address;
}

typedef union Slot {
    int64_t i;
    double d;
    float f;
    void *p;
} Slot;

#if defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64))
/* The first four arguments go into registers that depend on their types. */
typedef struct CArgs {
    int n;
    Slot s[MAX_INTS + MAX_FLOATS];
    bool is_float[MAX_INTS + MAX_FLOATS];
} CArgs;

static void add_arg(CArgs *c, Slot s, bool is_float) {
    c->s[c->n] = s;
    c->is_float[c->n++] = is_float;
}

#define REST int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t
#define CASE(n, T0, T1, T2, T3, m0, m1, m2, m3)                                                       \
    case n:                                                                                           \
        if (kind == C_FLOAT) out.d = ((double (*)(T0, T1, T2, T3, REST))fn)(s[0].m0, s[1].m1, s[2].m2, s[3].m3, s[4].i, s[5].i, s[6].i, s[7].i, s[8].i, s[9].i, s[10].i, s[11].i); \
        else if (kind == C_FLOAT32) out.f = ((float (*)(T0, T1, T2, T3, REST))fn)(s[0].m0, s[1].m1, s[2].m2, s[3].m3, s[4].i, s[5].i, s[6].i, s[7].i, s[8].i, s[9].i, s[10].i, s[11].i); \
        else out.i = ((int64_t (*)(T0, T1, T2, T3, REST))fn)(s[0].m0, s[1].m1, s[2].m2, s[3].m3, s[4].i, s[5].i, s[6].i, s[7].i, s[8].i, s[9].i, s[10].i, s[11].i); \
        break;
#define I int64_t
#define D double
static Slot call_c(void *fn, int kind, const CArgs *c) {
    Slot out = {0};
    const Slot *s = c->s;
    switch (c->is_float[0] | c->is_float[1] << 1 | c->is_float[2] << 2 | c->is_float[3] << 3) {
        CASE(0, I, I, I, I, i, i, i, i) CASE(1, D, I, I, I, d, i, i, i) CASE(2, I, D, I, I, i, d, i, i)
        CASE(3, D, D, I, I, d, d, i, i) CASE(4, I, I, D, I, i, i, d, i) CASE(5, D, I, D, I, d, i, d, i)
        CASE(6, I, D, D, I, i, d, d, i) CASE(7, D, D, D, I, d, d, d, i) CASE(8, I, I, I, D, i, i, i, d)
        CASE(9, D, I, I, D, d, i, i, d) CASE(10, I, D, I, D, i, d, i, d) CASE(11, D, D, I, D, d, d, i, d)
        CASE(12, I, I, D, D, i, i, d, d) CASE(13, D, I, D, D, d, i, d, d) CASE(14, I, D, D, D, i, d, d, d)
        CASE(15, D, D, D, D, d, d, d, d)
    }
    return out;
}
#undef I
#undef D
#undef CASE
#else
/* Integers and floats are counted separately: six (x86-64) or eight (ARM64)
 * integers and eight floats go into registers, further integers on the stack.
 * On x86-64, a variadic type makes the call work for printf and the like. */
#if defined(__x86_64__)
#define PARAMS int64_t, ...
#define ARGS x[0], x[1], x[2], x[3], x[4], x[5], y[0], y[1], y[2], y[3], y[4], y[5], y[6], y[7], x[6], x[7], x[8], x[9], x[10], x[11]
#elif defined(__APPLE__)
#define PARAMS int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, double, double, double, double, double, double, double, double
#define ARGS x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7], y[0], y[1], y[2], y[3], y[4], y[5], y[6], y[7]
#else
#define PARAMS int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, double, double, double, double, double, double, double, double, int64_t, int64_t, int64_t, int64_t
#define ARGS x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7], y[0], y[1], y[2], y[3], y[4], y[5], y[6], y[7], x[8], x[9], x[10], x[11]
#endif
typedef struct CArgs {
    int nint, nfloat;
    int64_t ints[MAX_INTS + MAX_FLOATS];
    double floats[MAX_FLOATS + 1];
} CArgs;

static void add_arg(CArgs *c, Slot s, bool is_float) {
    if (is_float) c->floats[c->nfloat++] = s.d;
    else c->ints[c->nint++] = s.i;
}

static Slot call_c(void *fn, int kind, const CArgs *c) {
    Slot out = {0};
    const int64_t *x = c->ints;
    const double *y = c->floats;
    union {
        void *p;
        int64_t (*i)(PARAMS);
        double (*d)(PARAMS);
        float (*f)(PARAMS);
    } u = {fn};
    if (kind == C_FLOAT) out.d = u.d(ARGS);
    else if (kind == C_FLOAT32) out.f = u.f(ARGS);
    else out.i = u.i(ARGS);
    return out;
}
#endif

static Value c_result(Ffi *f, Slot out) {
    switch (f->result) {
    case C_BOOL: return v_bool(out.i & 0xFF);
    case C_FLOAT: return v_float(out.d);
    case C_FLOAT32: {
        Value v = v_float((double)out.f);
        v.tag = T_F32;
        return v;
    }
    case C_STR: case C_OPT_STR: {
        const char *s = out.p;
        if (!s) return f->result == C_STR ? v_str(vm.empty) : v_none();
        Value v = v_str(str_lossy(s, (int64_t)strlen(s)));
        return f->result == C_STR ? v : v_some(v);
    }
    case C_POINTER: return v_int(out.i);
    case C_INT:
        switch (f->result_tag) {
        case T_I8: return v_raw(T_I8, (int8_t)out.i);
        case T_I16: return v_raw(T_I16, (int16_t)out.i);
        case T_I32: return v_raw(T_I32, (int32_t)out.i);
        case T_U8: return v_raw(T_U8, (uint8_t)out.i);
        case T_U16: return v_raw(T_U16, (uint16_t)out.i);
        case T_U32: return v_raw(T_U32, (uint32_t)out.i);
        default: return v_raw(f->result_tag, out.i);
        }
    default: return v_void();
    }
}

static int ffi_call(Value *args, int nargs, Value *ret) {
    Ffi *f = vm.callee->ffi;
    CArgs c = {0};
    char *copies[MAX_INTS + MAX_FLOATS];
    int ncopies = 0;
    if (!f->address) f->address = find_symbol(f);
    for (int i = 0; i < nargs; i++) {
        Slot s = {0};
        Value v = args[i];
        int kind = f->param[i];
        if (kind == C_OPT_STR || (kind == C_POINTER && LAYERS(v) == W_SOME)) v = v.tag == T_NONE ? v : v_unwrap(v);
        if (kind == C_FLOAT) s.d = v.f;
        else if (kind == C_FLOAT32) s.f = (float)v.f;
        else if (v.tag == T_STR) s.p = copies[ncopies++] = str_cstr(v.s);
        else if (value_to_bytes(&v)) s.p = v.vec->bytes;
        else if (v.tag == T_NONE) s.p = NULL;
        else if (IS_INT(v) || v.tag == T_BOOL) s.i = v.i;
        else vm_panic("a value of type %.*s cannot be passed to the C function `%s`", STRARG(type_name_of(v)), f->name);
        add_arg(&c, s, kind == C_FLOAT || kind == C_FLOAT32);
    }
    out_flush();
    errno = 0;
    Slot out = call_c(f->address, f->result, &c);
    last_errno = errno;
    fflush(stdout);
    *ret = c_result(f, out);
    while (ncopies) free(copies[--ncopies]);
    return NR_OK;
}

/* Prepares a function declared in an `extern "library"` block. */
void ffi_bind(Proto *p, Str *library) {
    Node *n = p->node;
    Module *m = p->module;
    Ffi *f = xcalloc(1, sizeof *f);
    int ints = 0, floats = 0;
    f->library = library;
    f->name = str_cstr(p->name);
    f->param = xcalloc((size_t)n->n + 1, 1);
    for (int i = 0; i < n->n; i++) {
        uint8_t tag;
        int kind = n->list[i]->a ? c_type(m, n->list[i]->a, &tag) : C_BAD;
        if (kind == C_BAD || kind == C_VOID || n->list[i]->flags & NF_VARIADIC)
            diag_add(&m->diags, "E800", m->src, n->list[i]->pos, n->list[i]->end,
                     str_intern_c("numbers, bool, str, Vec(uint8) and pointers can be passed to C"),
                     "parameter `%.*s` has a type that C functions cannot take", STRARG(n->list[i]->name));
        if (kind == C_FLOAT || kind == C_FLOAT32) floats++;
        else ints++;
        f->param[i] = (uint8_t)kind;
    }
    f->result = (uint8_t)c_type(m, n->b, &f->result_tag);
    if (f->result == C_BAD || f->result == C_BYTES)
        diag_add(&m->diags, "E800", m->src, n->b->pos, n->b->end, str_intern_c("return the pointer as `*const uint8` or int instead"),
                 "C functions cannot return this type");
    if (ints > MAX_INTS || floats > MAX_FLOATS)
        diag_add(&m->diags, "E800", m->src, n->pos, n->end, NULL,
                 "C functions with more than %d integer or %d floating-point parameters are not supported", MAX_INTS, MAX_FLOATS);
    p->ffi = f;
    p->native = ffi_call;
}

/* ------------------------------------------------------------------ */
/* Memory outside of AXON                                              */
/* ------------------------------------------------------------------ */

#define N(name) static int name(Value *args, int nargs, Value *ret)
#define UNUSED (void)args, (void)nargs, (void)ret
#define RETURN(v)                                                                                     \
    do {                                                                                              \
        *ret = (v);                                                                                   \
        return NR_OK;                                                                                 \
    } while (0)

N(ffi_alloc) { UNUSED; RETURN(v_int((int64_t)(intptr_t)calloc(1, (size_t)(args[0].i > 0 ? args[0].i : 1)))); }

N(ffi_free) {
    UNUSED;
    free((void *)(intptr_t)args[0].i);
    return NR_OK;
}

N(ffi_load) {
    UNUSED;
    if (!args[0].i) vm_panic("cannot read from the null pointer");
    RETURN(v_obj(vec_bytes((void *)(intptr_t)args[0].i, args[1].i)));
}

N(ffi_store) {
    UNUSED;
    const char *data;
    int64_t len;
    if (!args[0].i) vm_panic("cannot write to the null pointer");
    if (!data_bytes(args[1], &data, &len)) vm_panic("expected a str or Vec(uint8) but found %.*s", STRARG(type_name_of(args[1])));
    memcpy((void *)(intptr_t)args[0].i, data, (size_t)len);
    return NR_OK;
}

N(ffi_text) {
    UNUSED;
    const char *s = (const char *)(intptr_t)args[0].i;
    RETURN(s ? v_some(v_str(str_lossy(s, (int64_t)strlen(s)))) : v_none());
}

N(ffi_errno) { UNUSED; RETURN(v_int(last_errno)); }
N(ffi_error_text) { UNUSED; RETURN(v_str(str_c(strerror((int)args[0].i)))); }

static const NativeDef defs[] = {
    {"ffi.alloc", ffi_alloc}, {"ffi.free", ffi_free},   {"ffi.load", ffi_load},             {"ffi.store", ffi_store},
    {"ffi.text", ffi_text},   {"ffi.errno", ffi_errno}, {"ffi.error_text", ffi_error_text}, {NULL, NULL},
};

void natives_ffi_init(void) { natives_register(defs); }
