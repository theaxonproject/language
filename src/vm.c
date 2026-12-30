/* vm.c - running bytecode: calls, operators, conversions and panics.
 *
 * Every task has its own stack of values and of frames. A call places the
 * callee's registers right on top of its arguments, so passing them costs
 * nothing. C code calls AXON code with vm_call; the interpreter itself never
 * recurses for calls between AXON functions, which is why tasks can switch at
 * any point and why recursion depth is limited by memory only.
 *
 * Stacks move when they grow. C code must not keep pointers into them across
 * anything that can run AXON code: vm_call, and the operations on values that
 * use it for user-defined operators, equality, or `print` methods. */
#include "ast.h"
#include "code.h"

VM vm;

#define FRAME_LIMIT 200000
#define SLICE 20000 /* calls and loop rounds before other tasks get a turn */

/* ------------------------------------------------------------------ */
/* Conversions                                                         */
/* ------------------------------------------------------------------ */

static bool in_range(int kind, int64_t v) {
    switch (kind) {
    case T_I8: return v >= INT8_MIN && v <= INT8_MAX;
    case T_I16: return v >= INT16_MIN && v <= INT16_MAX;
    case T_I32: return v >= INT32_MIN && v <= INT32_MAX;
    case T_U8: return v >= 0 && v <= UINT8_MAX;
    case T_U16: return v >= 0 && v <= UINT16_MAX;
    case T_U32: return v >= 0 && v <= UINT32_MAX;
    case T_U64: return v >= 0;
    default: return true;
    }
}

/* Changes the kind of an integer; false when the value does not fit. */
static bool to_int_kind(Value *v, int kind) {
    if (v->tag == T_U64 && v->i < 0 && kind != T_U64) return false;
    if (v->tag != T_U64 && !in_range(kind, v->i)) return false;
    if (v->tag == T_U64 && !in_range(kind, v->i) && kind != T_U64) return false;
    v->tag = (uint64_t)kind;
    return true;
}

static double to_double(Value v) { return IS_FLOAT(v) ? v.f : v.tag == T_U64 ? (double)v.u : (double)v.i; }

/* `(int, str)` in an expression is a tuple of types. Where a type is
 * expected, it means the type of such tuples. */
static bool coerce_type(Value *v) {
    if (v->tag == T_TYPE) return true;
    if (v->tag != T_TUPLE || v->o->aux > 15) return false;
    Type *args[15];
    int n = (int)v->o->aux;
    for (int i = 0; i < n; i++) {
        Value x = v->tup->v[i];
        if (!coerce_type(&x)) return false;
        args[i] = x.type;
    }
    *v = v_obj(type_compound(TY_TUPLE, n, args));
    return true;
}

bool coerce_value(Value *v, Coerce code) {
    if (!code || v->tag == T_UNSET) return true;
    if (v->tag == T_REF) *v = ref_get(*v);
    int kind = code & 15;
    if (kind == CO_OPTION) {
        if (v->tag == T_NONE) return true;
        bool some = LAYER(*v) == W_SOME;
        if (some && !(code >> 4)) return true;
        Value payload = some ? v_unwrap(*v) : *v;
        if (!coerce_value(&payload, code >> 4)) return false;
        *v = v_some(payload);
        return true;
    }
    if (kind == CO_RESULT) {
        unsigned layer = LAYER(*v);
        Value payload = layer >= W_OK ? v_unwrap(*v) : *v;
        if (!coerce_value(&payload, layer == W_ERR ? code >> 20 : (code >> 4) & 0xFFFF)) return false;
        *v = v_wrap(payload, layer == W_ERR ? W_ERR : W_OK);
        return true;
    }
    if (kind == CO_TYPE) return coerce_type(v);
    int target = kind - CO_INT + T_INT;
    if (v->tag == (uint64_t)target) return true;
    if (IS_INT(*v)) {
        if (target <= T_U64) return to_int_kind(v, target);
        double d = to_double(*v);
        *v = v_float(target == T_F32 ? (double)(float)d : d);
        v->tag = (uint64_t)target;
        return true;
    }
    if (IS_FLOAT(*v) && target >= T_FLOAT) {
        if (target == T_F32) v->f = (double)(float)v->f;
        v->tag = (uint64_t)target;
        return true;
    }
    return false;
}

static NORETURN void bad_conversion(Value v, Type *t) {
    if (IS_INT(v) && t->kind == TY_BUILTIN && t->tag >= T_INT && t->tag <= T_U64)
        vm_panic("value %.*s does not fit in `%.*s`", STRARG(value_to_str(v)), STRARG(t->name));
    vm_panic("expected `%.*s` but found a value of type `%.*s`", STRARG(type_display_name(t)), STRARG(type_name_of(v)));
}

void coerce_or_panic(Value *v, Coerce code) {
    if (coerce_value(v, code)) return;
    Value x = *v;
    while (code >= CO_OPTION) { /* find the part that failed */
        if ((code & 15) == CO_TYPE) vm_panic("expected a type but found a value of type `%.*s`", STRARG(type_name_of(x)));
        unsigned layer = LAYER(x);
        code = (code & 15) == CO_OPTION ? code >> 4 : layer == W_ERR ? code >> 20 : (code >> 4) & 0xFFFF;
        if (layer) x = v_unwrap(x);
    }
    bad_conversion(x, vm.types[(code & 15) - CO_INT + T_INT]);
}

static inline void convert(Value *v, Coerce code) {
    if (code <= CO_F32 && v->tag == code - CO_INT + T_INT) return;
    coerce_or_panic(v, code);
}

/* `v as T` */
Value cast_value(Value v, Type *to) {
    if (v.tag == T_REF) v = ref_get(v);
    Type *base = to->base ? to->base : to;
    if (base == vm.t_any || base == type_of(v)) return v;
    if (base->kind == TY_BUILTIN && base->tag >= T_BOOL) {
        int kind = base->tag;
        if (kind == T_STR) return v_str(value_to_str(v));
        if (kind == T_BOOL) {
            if (IS_INT(v)) return v_bool(v.i != 0);
            if (IS_FLOAT(v)) return v_bool(v.f != 0);
            if (v.tag == T_STR) return v_bool(SLEN(v.s) != 0);
            if (v.tag == T_VEC) return v_bool(v.vec->len != 0);
            if (v.tag == T_MAP) return v_bool(v.map->count != 0);
        }
        if (kind >= T_INT && kind <= T_F32) {
            if (v.tag == T_BOOL) v.tag = T_INT;
            if (v.tag == T_ENUM && !v.o->aux) v = v_int(v.en->var->index);
            if (IS_FLOAT(v) && kind <= T_U64) {
                double d = trunc(v.f);
                if (!isfinite(v.f)) vm_panic("cannot cast a non-finite float to %.*s", STRARG(to->name));
                if (kind == T_U64 ? !(d > -1.0 && d < 18446744073709551616.0) : !(d >= -9223372036854775808.0 && d < 9223372036854775808.0))
                    vm_panic("value %.*s does not fit in `%.*s`", STRARG(value_to_str(v)), STRARG(to->name));
                v = kind == T_U64 ? v_raw(T_U64, (int64_t)(uint64_t)d) : v_int((int64_t)d);
            }
            if (IS_NUM(v)) {
                coerce_or_panic(&v, (Coerce)(kind - T_INT + CO_INT));
                return v;
            }
        }
    }
    Coerce code = type_coerce(to);
    if ((code & 15) >= CO_OPTION && coerce_value(&v, code)) return v;
    if (value_is(v, to)) return v;
    vm_panic("cannot cast a value of type `%.*s` to `%.*s`", STRARG(type_name_of(v)), STRARG(type_display_name(to)));
}

bool type_implements(Type *t, Type *trait) {
    for (; t; t = t->fallback) {
        if (t->kind == TY_APPLIED) t = t->base;
        for (int i = 0; i < t->ntraits; i++)
            if (t->traits[i] == trait) return true;
    }
    return false;
}

/* `v is T` */
bool value_is(Value v, Type *t) {
    if (t == vm.t_any) return true;
    if (v.tag == T_REF) v = ref_get(v);
    switch (t->kind) {
    case TY_TRAIT: return type_implements(type_of(v), t);
    case TY_FN: return v.tag == T_FN || v.tag == T_BOUND || v.tag == T_VARIANT;
    case TY_TUPLE:
        if (v.tag != T_TUPLE || (int)v.o->aux != t->nargs) return false;
        for (int i = 0; i < t->nargs; i++)
            if (!value_is(v.tup->v[i], t->args[i])) return false;
        return true;
    case TY_APPLIED: {
        Type *base = t->base;
        if (type_of(v) != base) return false;
        if (base == vm.t_option) return v.tag == T_NONE || value_is(v_unwrap(v), t->args[0]);
        if (base == vm.t_result) return LAYER(v) == W_OK ? value_is(v_unwrap(v), t->args[0]) : t->nargs < 2 || value_is(v_unwrap(v), t->args[1]);
        return true;
    }
    default: return type_of(v) == t;
    }
}

/* ------------------------------------------------------------------ */
/* Operators                                                           */
/* ------------------------------------------------------------------ */

static const char *const op_symbol[] = {"+", "-", "*", "/", "%", "&", "|", "^", "<<", ">>"};
static const char *const op_verb[] = {"add", "subtract", "multiply", "divide", "divide"};

static NORETURN void bad_operands(int op, Value b, Value c) {
    int i = op - OP_ADD;
    if (i < 5 && IS_NUM(b) && IS_NUM(c))
        vm_panic("cannot %s %.*s and %.*s; convert one of them with `as`", op_verb[i], STRARG(type_name_of(b)), STRARG(type_name_of(c)));
    vm_panic("`%s` is not defined for %.*s and %.*s", op_symbol[i], STRARG(type_name_of(b)), STRARG(type_name_of(c)));
}

static NORETURN void overflow(void) { vm_panic("integer overflow"); }

static int bits_of(int kind) {
    switch (kind) {
    case T_I8: case T_U8: return 8;
    case T_I16: case T_U16: return 16;
    case T_I32: case T_U32: return 32;
    default: return 64;
    }
}

/* Keeps the low bits of v, as arithmetic without overflow checks does. */
static int64_t truncate_to(int kind, int64_t v) {
    switch (kind) {
    case T_I8: return (int8_t)v;
    case T_I16: return (int16_t)v;
    case T_I32: return (int32_t)v;
    case T_U8: return (uint8_t)v;
    case T_U16: return (uint16_t)v;
    case T_U32: return (uint32_t)v;
    default: return v;
    }
}

static Value unsigned_arith(int op, uint64_t b, uint64_t c) {
    uint64_t r;
    bool over = false;
    switch (op) {
    case OP_ADD: r = b + c; over = r < b; break;
    case OP_SUB: r = b - c; over = c > b; break;
    case OP_MUL: r = b * c; over = b != 0 && r / b != c; break;
    case OP_DIV: r = b / c; break;
    default: r = b % c; break;
    }
    if (over && !vm.wrapping) overflow();
    return v_raw(T_U64, (int64_t)r);
}

static Value int_arith(int op, Value b, Value c) {
    /* a plain int takes on the kind of the other operand */
    int kind = b.tag == c.tag || c.tag == T_INT ? (int)b.tag : b.tag == T_INT ? (int)c.tag : 0;
    if (!kind) bad_operands(op, b, c);
    if (op == OP_SHL || op == OP_SHR) {
        kind = (int)b.tag;
        if (c.i < 0 || c.i >= bits_of(kind)) vm_panic("shift amount out of range");
        if (op == OP_SHL) return v_raw((uint64_t)kind, truncate_to(kind, (int64_t)(b.u << c.i)));
        return v_raw((uint64_t)kind, kind == T_U64 ? (int64_t)(b.u >> c.i) : b.i >> c.i);
    }
    if (c.i == 0 && op == OP_DIV) vm_panic("integer division by zero");
    if (c.i == 0 && op == OP_MOD) vm_panic("modulo by zero");
    int64_t r;
    bool over = false;
    switch (op) {
    case OP_BAND: r = b.i & c.i; break;
    case OP_BOR: r = b.i | c.i; break;
    case OP_BXOR: r = b.i ^ c.i; break;
    default:
        if (kind == T_U64) {
            if ((b.tag == T_INT && b.i < 0) || (c.tag == T_INT && c.i < 0)) {
                if (op == OP_ADD && b.tag == T_U64) return unsigned_arith(OP_SUB, b.u, 0 - c.u);
                if (op == OP_SUB && b.tag == T_U64) return unsigned_arith(OP_ADD, b.u, 0 - c.u);
                if (op == OP_ADD) return unsigned_arith(OP_SUB, c.u, 0 - b.u);
                if (!vm.wrapping) overflow();
            }
            return unsigned_arith(op, b.u, c.u);
        }
        switch (op) {
        case OP_ADD: over = add_overflow(b.i, c.i, &r); break;
        case OP_SUB: over = sub_overflow(b.i, c.i, &r); break;
        case OP_MUL: over = mul_overflow(b.i, c.i, &r); break;
        case OP_DIV:
            over = b.i == INT64_MIN && c.i == -1;
            r = over ? b.i : b.i / c.i;
            break;
        default: r = c.i == -1 ? 0 : b.i % c.i; break;
        }
    }
    if (kind != T_U64 && !in_range(kind, r)) {
        over = true;
        r = truncate_to(kind, r);
    }
    if (over && !vm.wrapping) overflow();
    return v_raw((uint64_t)kind, r);
}

static bool user_operator(int which, Value b, int nargs, const Value *args, Value *out) {
    if (b.tag != T_STRUCT && b.tag != T_ENUM) return false;
    Value *m = type_method(type_of(b), vm.s_op[which]);
    if (!m || m->tag != T_FN) return false;
    *out = vm_call(*m, nargs, args);
    return true;
}

/* All combinations of operands that the interpreter loop does not handle. */
static NOINLINE Value arith(int op, Value b, Value c) {
    if (b.tag == T_REF) b = ref_get(b);
    if (c.tag == T_REF) c = ref_get(c);
    if (IS_INT(b) && IS_INT(c)) return int_arith(op, b, c);
    if (IS_NUM(b) && IS_NUM(c) && op <= OP_MOD) {
        double x = to_double(b), y = to_double(c), r;
        switch (op) {
        case OP_ADD: r = x + y; break;
        case OP_SUB: r = x - y; break;
        case OP_MUL: r = x * y; break;
        case OP_DIV: r = x / y; break;
        default: r = fmod(x, y); break;
        }
        bool single = b.tag == T_F32 || c.tag == T_F32;
        Value v = v_float(single ? (double)(float)r : r);
        if (single) v.tag = T_F32;
        return v;
    }
    if (op == OP_ADD && b.tag == T_STR && c.tag == T_STR) return v_str(str_concat(b.s, c.s));
    if (b.tag == T_BOOL && c.tag == T_BOOL) {
        if (op == OP_BAND) return v_bool(b.i & c.i);
        if (op == OP_BOR) return v_bool(b.i | c.i);
        if (op == OP_BXOR) return v_bool(b.i ^ c.i);
    }
    Value args[2] = {b, c}, out;
    if (user_operator(op - OP_ADD + OPM_ADD, b, 2, args, &out)) return out;
    bad_operands(op, b, c);
}

static Value negate(Value v) {
    if (v.tag == T_REF) v = ref_get(v);
    if (IS_FLOAT(v)) {
        v.f = -v.f;
        return v;
    }
    if (IS_INT(v)) return int_arith(OP_SUB, v_raw(v.tag, 0), v);
    Value out;
    if (user_operator(OPM_NEG, v, 1, &v, &out)) return out;
    vm_panic("cannot negate a value of type %.*s", STRARG(type_name_of(v)));
}

static Value bit_not(Value v) {
    if (v.tag == T_REF) v = ref_get(v);
    if (IS_INT(v)) return v_raw(v.tag, truncate_to((int)v.tag, ~v.i));
    Value out;
    if (user_operator(OPM_NOT, v, 1, &v, &out)) return out;
    vm_panic("`~` is not defined for %.*s", STRARG(type_name_of(v)));
}

static bool truth(Value v) {
    if (v.tag == T_REF) v = ref_get(v);
    if (v.tag != T_BOOL) vm_panic("a condition must be a bool, not %.*s", STRARG(type_name_of(v)));
    return v.i != 0;
}

/* ------------------------------------------------------------------ */
/* Fields and methods                                                  */
/* ------------------------------------------------------------------ */

static Value bind_method(Value self, Closure *fn) {
    Bound *b = gc_new(sizeof(Bound), T_BOUND);
    b->self = self;
    b->fn = fn;
    return v_obj(b);
}

/* `T?`, where T is a parameter that holds a type */
static Value optional_type(Value t) { return v_obj(type_apply(vm.t_option, 1, &t.type)); }

static Value member_value(Value m) { return m.tag == T_DECL ? decl_value(m.decl) : m; }

static NORETURN void no_member(Value v, const Str *name, const char *what) {
    if (v.tag == T_NONE || LAYER(v))
        vm_panic("a value of type %.*s has no %s `%.*s`; unwrap it first", STRARG(type_name_of(v)), what, STRARG(name));
    vm_panic("a value of type %.*s has no %s `%.*s`", STRARG(type_name_of(v)), what, STRARG(name));
}

/* The value that has a member: usually v itself, but an Arc passes requests
 * for unknown members on to what it holds. */
static Value member_owner(Value v, const Str *name) {
    if (v.tag == T_REF) v = ref_get(v);
    while (v.tag == T_STRUCT && v.st->type->transparent && !symtab_get(&v.st->type->fields, name) && !type_method(v.st->type, name)) {
        v = v.st->f[0];
        if (v.tag == T_REF) v = ref_get(v);
    }
    return v;
}

static NOINLINE Value get_field(Value v, Cache *c) {
    v = member_owner(v, c->name);
    if (v.tag == T_STRUCT) {
        Value *at = symtab_get(&v.st->type->fields, c->name);
        if (at) {
            c->type = v.st->type;
            c->index = (int32_t)at->i;
            return v.st->f[at->i];
        }
    } else if (v.tag == T_RANGE && str_is(c->name, "start")) {
        return v_raw(v.o->aux, v.range->start);
    } else if (v.tag == T_RANGE && str_is(c->name, "end")) {
        return v_raw(v.o->aux, v.range->end);
    } else if (v.tag == T_ENUM) { /* a named payload */
        for (uint32_t i = 0; i < v.o->aux; i++)
            if (v.en->var->field[i].name == c->name) return v.en->v[i];
    } else if (v.tag == T_MODULE) {
        Value *m = symtab_get(&v.mod->names, c->name);
        if (m) return decl_value(m->decl);
    } else if (v.tag == T_TYPE) {
        for (int i = 0; i < v.type->base->nvariants; i++) {
            Variant *var = v.type->base->variant[i];
            if (var->name == c->name) return var->h.aux ? v_obj(var) : var->unit;
        }
        Value *m = type_static(v.type, c->name);
        if (m) return member_value(*m);
    }
    Value *m = type_method(type_of(v), c->name);
    if (!m) no_member(v, c->name, "field");
    if (m->tag == T_FN && m->fn->p->has_self) return bind_method(v, m->fn);
    return member_value(*m);
}

static int field_index(Value v, Cache *c) {
    Value *at = v.tag == T_STRUCT ? symtab_get(&v.st->type->fields, c->name) : NULL;
    if (!at) no_member(v, c->name, "field");
    c->type = v.st->type;
    c->index = (int32_t)at->i;
    return c->index;
}

static inline Type *quick_type(Value v) {
    if (v.tag == T_STRUCT) return v.st->type;
    if (v.tag < T_NTAGS && v.tag != T_ENUM && v.tag != T_NONE) return vm.types[v.tag];
    return type_of(v);
}

/* ------------------------------------------------------------------ */
/* Stacks and frames                                                   */
/* ------------------------------------------------------------------ */

/* Makes room up to `need`. Pointers into the stack are invalid afterwards. */
void vm_grow_stack(Task *t, Value *need) {
    size_t used = (size_t)(need - t->stack), cap = (size_t)(t->stack_end - t->stack), old = cap;
    while (cap < used) cap *= 2;
    Value *stack = xmalloc((cap + STACK_SLACK) * sizeof(Value));
    memcpy(stack, t->stack, (old + STACK_SLACK) * sizeof(Value));
    memset(stack + old + STACK_SLACK, 0, (cap - old) * sizeof(Value));
    for (int i = 0; i < t->nframes; i++) {
        t->frames[i].base = stack + (t->frames[i].base - t->stack);
        t->frames[i].ret = stack + (t->frames[i].ret - t->stack);
    }
    free(t->stack);
    t->stack = stack;
    t->stack_end = stack + cap;
}

static NOINLINE void grow_frames(Task *t) {
    if (t->capframes >= FRAME_LIMIT) vm_panic("stack overflow");
    t->capframes *= 2;
    t->frames = xrealloc(t->frames, (size_t)t->capframes * sizeof(Frame));
}

Frame *vm_push_frame(Task *t, Closure *cl, Value *base, Value *ret, uint32_t flags) {
    if (t->nframes == t->capframes) grow_frames(t);
    Frame *fr = &t->frames[t->nframes++];
    fr->cl = cl;
    fr->pc = cl->p->code;
    fr->base = base;
    fr->ret = ret;
    fr->flags = flags;
    if (base + cl->p->nregs > t->stack_end) vm_grow_stack(t, base + cl->p->nregs);
    return &t->frames[t->nframes - 1];
}

/* The first register that no frame of the current task uses. */
static Value *stack_top(Task *t) {
    if (!t->nframes) return t->stack;
    Frame *fr = &t->frames[t->nframes - 1];
    return fr->base + fr->cl->p->nregs;
}

/* A function whose first register holds a callable and the following ones its
 * arguments. Calls that start in C go through one, so that natives, methods
 * and closures all work the same way. */
Closure *vm_stub(int nargs) {
    static Closure *stubs[256];
    if (stubs[nargs]) return stubs[nargs];
    vm.immortal++;
    Proto *p = gc_new(sizeof(Proto), T_PROTO);
    p->code = xcalloc(2, sizeof(Instr));
    p->pos = xcalloc(2, sizeof(uint32_t));
    p->ncode = 2;
    p->code[0] = (Instr){.op = OP_CALL, .x = (uint8_t)nargs};
    p->code[1] = (Instr){.op = OP_RET};
    p->nregs = (uint16_t)(nargs + 1);
    p->compiled = true;
    stubs[nargs] = closure_new(p, 0);
    vm.immortal--;
    return stubs[nargs];
}

static NORETURN void wrong_count(const Proto *p, int nargs, int hidden) {
    int want = p->nparams - hidden;
    vm_panic("`%.*s` takes %s%d argument%s but %d %s given", STRARG(p->name),
             p->variadic || p->nreq < p->nparams ? "at least " : "", p->variadic || p->nreq < p->nparams ? p->nreq - hidden : want,
             want == 1 ? "" : "s", nargs - hidden, nargs - hidden == 1 ? "was" : "were");
}

static void convert_arg(Proto *p, Value *args, int i) {
    Coerce c = p->coerce[i];
    if (c == CO_SELF) {
        Value self = args[0].tag == T_REF ? ref_get(args[0]) : args[0];
        if (!IS_NUM(self)) return;
        c = (Coerce)(self.tag - T_INT + CO_INT);
    }
    convert(&args[i], c);
}

/* Prepares the arguments of a function that has default or variadic
 * parameters or conversions. */
static NOINLINE void fix_args(Proto *p, Value *args, int nargs) {
    int n = p->nparams, hidden = p->has_self || p->takes_type;
    if (p->variadic) {
        if (nargs < p->nreq) wrong_count(p, nargs, hidden);
        int extra = nargs - (n - 1);
        Vec *rest = vec_new(extra > 0 ? extra : 0);
        for (int i = 0; i < extra; i++) vec_push(rest, args[n - 1 + i]);
        for (int i = nargs; i < n - 1; i++) args[i] = v_unset();
        args[n - 1] = v_obj(rest);
    } else {
        if (nargs > n || nargs < p->nreq) wrong_count(p, nargs, hidden);
        for (int i = nargs; i < n; i++) args[i] = v_unset();
    }
    for (int i = 0; i < p->nreq; i++)
        if (args[i].tag == T_UNSET) vm_panic("missing argument `%.*s` of `%.*s`", STRARG(p->params[i]), STRARG(p->name));
    if (p->coerce)
        for (int i = 0; i < n; i++)
            if (p->coerce[i]) convert_arg(p, args, i);
}

static const char *const check_name[] = {
    [CK_BOOL] = "bool",     [CK_INT] = "int",   [CK_FLOAT] = "float64", [CK_STR] = "str",       [CK_VEC] = "Vec",
    [CK_BYTES] = "Vec(uint8)", [CK_MAP] = "Map", [CK_FN] = "Function",  [CK_TYPE] = "type",     [CK_HANDLE] = "Handle",
    [CK_TASK] = "Task",     [CK_CHAN] = "Channel", [CK_RANGE] = "Range",
};

static bool check_arg(Value *arg, int check) {
    Value v = *arg;
    switch (check) {
    case CK_BOOL: return v.tag == T_BOOL;
    case CK_INT: return IS_INT(v);
    case CK_FLOAT: return IS_FLOAT(v);
    case CK_STR: return v.tag == T_STR;
    case CK_VEC: return v.tag == T_VEC;
    case CK_BYTES: return value_to_bytes(arg);
    case CK_MAP: return v.tag == T_MAP;
    case CK_FN: return v.tag == T_FN || v.tag == T_BOUND || v.tag == T_VARIANT;
    case CK_TYPE: return v.tag == T_TYPE;
    case CK_HANDLE: return v.tag == T_HANDLE;
    case CK_TASK: return v.tag == T_TASK;
    case CK_CHAN: return v.tag == T_CHAN;
    case CK_RANGE: return v.tag == T_RANGE;
    default: return true;
    }
}

/* The same for a function written in C. Returns the final argument count. */
static int fix_native_args(Proto *p, Value *args, int nargs) {
    int n = p->nparams, fixed = n - p->variadic;
    if (nargs < p->nreq || (nargs > n && !p->variadic)) wrong_count(p, nargs, p->has_self);
    for (int i = 0; i < fixed; i++) {
        if (i >= nargs || args[i].tag == T_UNSET) {
            if (i < p->nreq) vm_panic("missing argument `%.*s` of `%.*s`", STRARG(p->params[i]), STRARG(p->name));
            args[i] = p->defaults[i];
        }
        if (args[i].tag == T_REF) args[i] = ref_get(args[i]);
        if (p->coerce && p->coerce[i]) convert_arg(p, args, i);
        if (p->check && p->check[i] && UNLIKELY(!check_arg(&args[i], p->check[i])))
            vm_panic("`%.*s` expects a value of type %s, not %.*s", STRARG(p->name), check_name[p->check[i]], STRARG(type_name_of(args[i])));
    }
    return nargs < fixed ? fixed : nargs;
}

/* Reorders arguments given by name into fresh registers above the frame. */
static Value *arrange_args(Task *t, Proto *p, Value *args, int *nargs, Tuple *names, int hidden) {
    Value *top = stack_top(t);
    ptrdiff_t from = args - t->stack, to = top - t->stack;
    if (top + p->nparams + *nargs > t->stack_end) vm_grow_stack(t, top + p->nparams + *nargs);
    args = t->stack + from;
    top = t->stack + to;
    int n = 0, highest = 0;
    for (int i = 0; i < p->nparams; i++) top[i] = v_unset();
    for (int i = 0; i < *nargs; i++) {
        Value name = i < hidden ? v_void() : names->v[i - hidden];
        int at = n;
        if (name.tag == T_STR) {
            for (at = 0; at < p->nparams; at++)
                if (p->params[at] == name.s) break;
            if (at == p->nparams) vm_panic("`%.*s` has no parameter named `%.*s`", STRARG(p->name), STRARG(name.s));
            if (top[at].tag != T_UNSET) vm_panic("parameter `%.*s` is given twice", STRARG(name.s));
        } else {
            n++;
            if (at >= p->nparams && !p->variadic) wrong_count(p, *nargs, hidden);
        }
        top[at] = args[i];
        if (at + 1 > highest) highest = at + 1;
    }
    *nargs = highest;
    return top;
}

/* ------------------------------------------------------------------ */
/* Panics                                                              */
/* ------------------------------------------------------------------ */

static void trace_frame(SB *b, const Frame *fr) {
    Proto *p = fr->cl->p;
    if (!p->name) return; /* a stub */
    int line = 0, col = 0;
    ptrdiff_t at = fr->pc - p->code;
    if (at > 0 && at <= p->ncode && p->module) source_pos(p->src ? p->src : p->module->src, p->pos[at - 1], &line, &col);
    sb_puts(b, "  at ");
    if (p->owner && p->owner->name && !(p->node && p->node->flags & NF_LAMBDA)) sb_printf(b, "%.*s.", STRARG(p->owner->name));
    sb_printf(b, "%.*s", STRARG(p->name));
    if (p->module) sb_printf(b, " (%s:%d:%d)", p->module->src->path, line, col);
    sb_putc(b, '\n');
}

static Str *stack_trace(Task *t) {
    SB b = {0};
    int shown = 0;
    for (int i = t->nframes - 1; i >= 0; i--) {
        if (shown == 12 && i > 6) {
            sb_printf(&b, "  ... %d more calls ...\n", i - 5);
            i = 5;
        }
        size_t before = b.len;
        trace_frame(&b, &t->frames[i]);
        shown += b.len > before;
    }
    return sb_finish(&b);
}

void vm_panic_str(Str *msg) {
    vm.panic_msg = msg;
    vm.panic_trace = vm.cur ? stack_trace(vm.cur) : vm.empty;
    value_depth = 0;
    if (!vm.handler) {
        vm_report_panic();
        out_flush();
        exit(101);
    }
    longjmp(*vm.handler, 1);
}

void vm_panic(const char *fmt, ...) {
    char text[400];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    if (n < (int)sizeof text) vm_panic_str(str_new(text, n));
    SB b = {0};
    sb_reserve(&b, (size_t)n + 1);
    va_start(ap, fmt);
    vsnprintf(b.data, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b.len = (size_t)n;
    vm_panic_str(sb_finish(&b));
}

void vm_report_panic(void) {
    out_release();
    SB b = {0};
    if (vm.stopping) { /* Ctrl-C is no mistake of the program */
        sb_puts(&b, "axon: interrupted\n");
    } else {
        sb_printf(&b, "axon: panic: %.*s\n", STRARG(vm.panic_msg));
        if (vm.panic_trace) sb_putstr(&b, vm.panic_trace);
    }
    out_write(2, b.data, b.len);
    sb_free(&b);
}

/* Takes the next function that runs because its block ends. An entry for the
 * locks of a block can hold none (then the result is false) or several (then
 * `more` is set, and the entry stays). */
static bool take_deferred(Task *t, Value *fn, bool *more) {
    Defer *d = &t->defers[t->ndefers - 1];
    *more = false;
    *fn = d->fn;
    if (d->fn.tag == T_VEC) {
        Vec *v = d->fn.vec;
        *fn = v->v[--v->len];
        *more = v->len > 0;
    }
    if (!*more) t->ndefers--;
    return fn->tag == T_FN;
}

enum { UNWIND_RESUME, UNWIND_STOP };

/* Removes frames after a panic until something handles it. */
static int unwind(void) {
    Task *t = vm.cur;
    Str *msg = vm.panic_msg;
    t->unwinding = NULL;
    for (;;) {
        int top = t->nframes - 1;
        while (t->group && t->group->frame >= top) group_abandon(t);
        if (t->ndefers && t->defers[t->ndefers - 1].frame >= top) {
            Value fn;
            bool more;
            if (!take_deferred(t, &fn, &more)) continue;
            t->unwinding = msg;
            Value *base = stack_top(t);
            vm_push_frame(t, fn.fn, base, base, FR_UNWIND | FR_DISCARD);
            return UNWIND_RESUME;
        }
        Frame *fr = &t->frames[top];
        t->nframes--;
        if (fr->flags & FR_CATCH && (!vm.stopping || fr->flags & FR_GUARD)) {
            vm.stopping = false;
            *fr->ret = v_err(v_str(msg));
            return UNWIND_RESUME;
        }
        if (fr->flags & FR_STOP) {
            vm.panic_msg = msg;
            return UNWIND_STOP;
        }
        if (fr->flags & FR_TASK) {
            task_finish(t, v_unset(), msg);
            schedule();
            return UNWIND_RESUME;
        }
    }
}

/* Runs a C function; returns false when it panicked. */
bool vm_protect(void (*fn)(void *), void *arg) {
    jmp_buf here, *outer = vm.handler;
    Task *t = vm.cur;
    int nframes = t ? t->nframes : 0, nested = vm.nested, nroots = vm.nroots, immortal = vm.immortal;
    bool ok = true;
    if (setjmp(here) == 0) {
        vm.handler = &here;
        fn(arg);
    } else {
        vm.cur = t;
        if (t) t->nframes = nframes;
        vm.nested = nested;
        vm.nroots = nroots;
        vm.immortal = immortal;
        ok = false;
    }
    vm.handler = outer;
    return ok;
}

/* ------------------------------------------------------------------ */
/* The interpreter loop                                                */
/* ------------------------------------------------------------------ */

static NOINLINE void safepoint(void) {
    vm.budget = SLICE;
    if (vm.stress || vm.debt > vm.limit) gc_collect();
    if (vm.stress) vm.budget = 1;
    if (vm.interrupted && (!vm.nested || vm.cur == vm.main_task)) raise_interrupt();
    if (!vm.nested) task_yield();
}

static Value make_variant(Variant *var, const Value *args, int nargs) {
    if (nargs != (int)var->h.aux)
        vm_panic("variant `%.*s` takes %u value%s but %d %s given", STRARG(var->name), var->h.aux, var->h.aux == 1 ? "" : "s", nargs,
                 nargs == 1 ? "was" : "were");
    Enum *e = enum_new(var);
    memcpy(e->v, args, (size_t)nargs * sizeof(Value));
    if (var->coerces)
        for (int i = 0; i < nargs; i++)
            if (var->field[i].coerce) convert(&e->v[i], var->field[i].coerce);
    return v_obj(e);
}

/* Converts a failure into the error type of the function that returns it: a
 * string, or an enum with exactly one variant that holds such a value. */
static Value convert_error(Value v, Type *e) {
    if (LAYER(v) != W_ERR) return v;
    Value payload = v_unwrap(v);
    if (type_of(payload) == e) return v;
    if (e->kind == TY_BUILTIN) return v_err(v_str(value_to_str(payload)));
    Variant *found = NULL;
    for (int i = 0; i < e->nvariants; i++) {
        Variant *var = e->variant[i];
        if (var->h.aux != 1 || !value_is(payload, variant_field_types(var).tup->v[0].type)) continue;
        if (found) return v;
        found = var;
    }
    return found ? v_err(make_variant(found, &payload, 1)) : v;
}

/* how: 0 = `which` is a variant, 1 = the name of one, 2 = `Some`, `Ok` or `Err`,
 * which may also be the name of a variant */
static bool is_variant(Value v, Value which, int how) {
    if (v.tag == T_REF) v = ref_get(v);
    if (how == 2 && LAYER(v)) return str_is(which.s, LAYER(v) == W_SOME ? "Some" : LAYER(v) == W_OK ? "Ok" : "Err");
    if (v.tag != T_ENUM) return false;
    return how ? v.en->var->name == which.s : v.en->var == which.var;
}

static bool has_length(Value v, int n, bool at_least) {
    if (v.tag == T_REF) v = ref_get(v);
    if (v.tag != T_VEC) return false;
    return at_least ? v.vec->len >= n : v.vec->len == n;
}

static const Instr *switch_target(Value v, Value table, const Proto *p) {
    if (v.tag == T_REF) v = ref_get(v);
    Value target;
    if (table.tag == T_TUPLE) {
        Value *slots = table.tup->v;
        target = v.tag == T_ENUM && v.en->var->type == slots[0].type ? slots[2 + v.en->var->index] : slots[1];
    } else {
        Value *found = IS_NUM(v) || v.tag == T_STR || v.tag == T_BOOL ? map_find(table.map, v) : NULL;
        target = found ? *found : *map_find(table.map, v_void());
    }
    return p->code + target.i;
}

static Value slice(Value c, Value from, Value to, int flags) {
    if (from.tag == T_REF) from = ref_get(from);
    if (to.tag == T_REF) to = ref_get(to);
    if (!IS_INT(from) || !IS_INT(to)) vm_panic("the bounds of a slice must be integers");
    if (c.tag != T_VEC && c.tag != T_STR) return value_index(c, v_obj(range_new(from.i, to.i, flags, T_INT)));
    Range r = {.h = {.kind = T_RANGE, .flags = (uint8_t)flags, .aux = T_INT}, .start = from.i, .end = to.i};
    return value_slice(c, &r);
}

static Value new_range(Value from, Value to, int flags) {
    if (from.tag == T_REF) from = ref_get(from);
    if (to.tag == T_REF) to = ref_get(to);
    if (!IS_INT(from) || !IS_INT(to)) vm_panic("the bounds of a range must be integers");
    int kind = from.tag == T_INT ? (int)to.tag : (int)from.tag;
    if (flags & RANGE_NO_END) kind = (int)from.tag;
    if (!to_int_kind(&from, kind) || !to_int_kind(&to, kind)) vm_panic("the bounds of a range must have the same type");
    return v_obj(range_new(from.i, to.i, flags, kind));
}

static Value make_ref(int kind, Value base, Value key) {
    Value v;
    if (kind == REF_CELL) v = base.cell->v;
    else if (kind == REF_FIELD) v = base.st->f[key.i];
    else if (kind == REF_GLOBAL) v = decl_value(base.decl);
    else v = value_index(base, key);
    if (v.tag == T_REF) return v; /* passed on */
    Ref *r = gc_new(sizeof(Ref), T_REF);
    r->h.flags = (uint8_t)kind;
    r->base = base;
    r->key = key;
    return v_obj(r);
}

static Value repeat(Value v, Value count) {
    if (!IS_INT(count) || count.i < 0) vm_panic("the length of a list must be a non-negative integer");
    Vec *out = vec_new(0);
    if (v.tag == T_U8) {
        out = vec_bytes(NULL, count.i);
        if (count.i) memset(out->bytes, (int)v.i, (size_t)count.i);
        return v_obj(out);
    }
    vec_reserve(out, count.i);
    bool shared = KIND(v) >= T_VEC && KIND(v) <= T_ENUM;
    for (int64_t i = 0; i < count.i; i++) vec_push(out, shared && i ? value_clone(v) : v);
    return v_obj(out);
}

/* What a `for` loop keeps in its three registers:
 *   sequence, position, version (maps) */
enum { ITER_DONE, ITER_ITEM, ITER_CALL, ITER_WAIT };

/* Starts an iteration. Returns the method to call first, if any. */
static Closure *iter_start(Value *s) {
    if (s[0].tag == T_REF) s[0] = ref_get(s[0]);
    Value v = s[0];
    s[2] = v_int(0);
    switch (v.tag) {
    case T_VEC: case T_STR: case T_TUPLE: case T_CHAN: case T_FN: case T_BOUND: s[1] = v_int(0); return NULL;
    case T_MAP:
        s[1] = v_int(0);
        s[2] = v_int(v.map->version);
        return NULL;
    case T_RANGE:
        if (v.o->flags & RANGE_NO_START) break;
        s[1] = v_int(v.range->start);
        return NULL;
    default: {
        Type *t = type_of(v);
        Value *next = type_method(t, vm.s_next), *iter = type_method(t, vm.s_iter);
        if (next && next->tag == T_FN) {
            s[1] = *next;
            return NULL;
        }
        if (iter && iter->tag == T_FN) return iter->fn;
    }
    }
    vm_panic("a value of type %.*s cannot be iterated over", STRARG(type_name_of(v)));
}

static int iter_next(Value *s, Value *out, bool pair) {
    int64_t i = s[1].i;
    switch (s[0].tag) {
    case T_VEC:
        if (i >= s[0].vec->len) return ITER_DONE;
        s[1].i++;
        *out = vec_get(s[0].vec, i);
        return ITER_ITEM;
    case T_MAP: {
        Map *m = s[0].map;
        if (m->version != (uint32_t)s[2].i) vm_panic("the map was changed while iterating over it");
        while (i < m->nent && m->ent[i].key.tag == T_UNSET) i++;
        if (i >= m->nent) return ITER_DONE;
        s[1].i = i + 1;
        if (pair) {
            out[0] = m->ent[i].key;
            out[1] = m->ent[i].val;
            return ITER_ITEM + 10; /* already split */
        }
        Tuple *t = tuple_new(2);
        t->v[0] = m->ent[i].key;
        t->v[1] = m->ent[i].val;
        *out = v_obj(t);
        return ITER_ITEM;
    }
    case T_RANGE: {
        Range *r = s[0].range;
        bool more = r->h.flags & RANGE_NO_END || (r->h.aux == T_U64 ? (uint64_t)i < (uint64_t)r->end : i < r->end) ||
                    (r->h.flags & RANGE_INCL && i == r->end);
        if (!more || s[2].i) return ITER_DONE;
        *out = v_raw(r->h.aux, i);
        if (i == INT64_MAX) s[2].i = 1;
        else s[1].i++;
        return ITER_ITEM;
    }
    case T_STR: {
        Str *str = s[0].s;
        if (i >= SLEN(str)) return ITER_DONE;
        uint32_t cp;
        int n = utf8_decode(str->data + i, str->data + SLEN(str), &cp);
        if (n < 1) n = 1;
        s[1].i += n;
        *out = v_str(str_char(str->data + i, n));
        return ITER_ITEM;
    }
    case T_TUPLE:
        if (i >= s[0].o->aux) return ITER_DONE;
        s[1].i++;
        *out = s[0].tup->v[i];
        return ITER_ITEM;
    case T_CHAN:
        if (s[0].chan->closed && !s[0].chan->len) return ITER_DONE;
        return chan_receive(s[0].chan, out) == NR_OK ? ITER_ITEM : ITER_WAIT;
    default: return ITER_CALL;
    }
}

/* Splits an element for `for (a, b) in`. */
static void split_pair(Value *out) {
    Value v = *out;
    if (v.tag != T_TUPLE || v.o->aux != 2) vm_panic("expected pairs, but found a value of type %.*s", STRARG(type_name_of(v)));
    out[0] = v.tup->v[0];
    out[1] = v.tup->v[1];
}

#if defined(__GNUC__) || defined(__clang__)
#define COMPUTED_GOTO 1
#endif

/* The state of the current frame, kept in local variables for speed. SAVE
 * must come before anything that can panic, switch tasks, or call AXON code;
 * LOAD after anything that may have moved the stack or switched tasks. */
#define SAVE() (fr->pc = pc)
#define LOAD() (fr = &vm.cur->frames[vm.cur->nframes - 1], pc = fr->pc, R = fr->base, K = fr->cl->p->k)
#define I (pc[-1])
#define A R[I.a]
#define B R[I.b]
#define C R[I.c]
#define JUMP_SHORT() (pc += (int16_t)I.c)
#define JUMP_LONG() (pc += I.imm)
#define CHECK_BUDGET()                                                                                \
    do {                                                                                              \
        if (UNLIKELY(--vm.budget <= 0)) {                                                             \
            SAVE();                                                                                   \
            safepoint();                                                                              \
            LOAD();                                                                                   \
        }                                                                                             \
    } while (0)

#define ARITH(op, on_int, on_float)                                                                   \
    {                                                                                                 \
        Value b = B, c = C;                                                                           \
        if (LIKELY(b.tag == T_INT && c.tag == T_INT)) {                                               \
            int64_t r;                                                                                \
            if (LIKELY(on_int)) {                                                                     \
                A = v_int(r);                                                                         \
                NEXT();                                                                               \
            }                                                                                         \
        } else if (b.tag == T_FLOAT && c.tag == T_FLOAT) {                                            \
            A = v_float(on_float);                                                                    \
            NEXT();                                                                                   \
        }                                                                                             \
        SAVE();                                                                                       \
        Value v = arith(op, b, c);                                                                    \
        LOAD();                                                                                       \
        A = v;                                                                                        \
        NEXT();                                                                                       \
    }

#define ARITH_IMM(op, on_int)                                                                         \
    {                                                                                                 \
        Value b = B;                                                                                  \
        int64_t c = (int16_t)I.c, r;                                                                  \
        if (LIKELY(b.tag == T_INT && (on_int))) {                                                     \
            A = v_int(r);                                                                             \
            NEXT();                                                                                   \
        }                                                                                             \
        SAVE();                                                                                       \
        Value v = I.x ? arith(OP_SUB, b, v_int(-c)) : arith(op, b, v_int(c));                         \
        LOAD();                                                                                       \
        A = v;                                                                                        \
        NEXT();                                                                                       \
    }

#define BITS(op, expr)                                                                                \
    {                                                                                                 \
        Value b = B, c = C;                                                                           \
        if (LIKELY(b.tag == T_INT && c.tag == T_INT)) {                                               \
            A = v_int(expr);                                                                          \
            NEXT();                                                                                   \
        }                                                                                             \
        SAVE();                                                                                       \
        Value v = arith(op, b, c);                                                                    \
        LOAD();                                                                                       \
        A = v;                                                                                        \
        NEXT();                                                                                       \
    }

/* Comparisons leave their outcome in `yes`. */
#define EQUAL(x, y)                                                                                   \
    Value l = x, r = y;                                                                               \
    bool yes;                                                                                         \
    if (LIKELY(l.tag == r.tag && l.tag <= T_U64)) {                                                   \
        yes = l.i == r.i;                                                                             \
    } else if (l.tag == T_STR && r.tag == T_STR) {                                                    \
        yes = str_eq(l.s, r.s);                                                                       \
    } else {                                                                                          \
        SAVE();                                                                                       \
        yes = value_eq(l, r);                                                                         \
        LOAD();                                                                                       \
    }

#define ORDER(x, y, op, test)                                                                         \
    Value l = x, r = y;                                                                               \
    bool yes;                                                                                         \
    if (LIKELY(l.tag == T_INT && r.tag == T_INT)) {                                                   \
        yes = l.i op r.i;                                                                             \
    } else if (l.tag == T_FLOAT && r.tag == T_FLOAT) {                                                \
        yes = l.f op r.f;                                                                             \
    } else {                                                                                          \
        SAVE();                                                                                       \
        int cmp = value_cmp(l, r);                                                                    \
        LOAD();                                                                                       \
        yes = test;                                                                                   \
    }

#define JUMP_IF(cond)                                                                                 \
    if (cond) JUMP_SHORT();                                                                           \
    NEXT();

/* Runs the current task, and others it switches to, until a frame marked
 * FR_STOP returns. */
static void execute(void) {
    Frame *fr;
    const Instr *pc;
    Value *R, *K;
    LOAD();

    /* the operands of the call being made */
    Closure *fn;
    Value *args;
    int nargs;
    const Instr *start;

#if COMPUTED_GOTO
    static const void *const labels[] = {
#define X(name, format) &&L_##name,
        OPCODES(X)
#undef X
    };
#define NEXT() goto *labels[(pc++)->op]
#define CASE(name) L_##name:
    NEXT();
#else
#define NEXT() goto dispatch
#define CASE(name) case OP_##name:
dispatch:
    switch ((pc++)->op) {
#endif

    CASE(NOP) NEXT();

    CASE(MOVE) A = B; NEXT();
    CASE(LOADK) A = K[I.imm]; NEXT();
    CASE(LOADI) A = v_int(I.imm); NEXT();
    CASE(LOADT) A = v_raw(I.x, I.imm); NEXT();
    CASE(GETUP) A = fr->cl->up[I.b]; NEXT();
    CASE(GETUPC) A = fr->cl->up[I.b].cell->v; NEXT();
    CASE(SETUPC) fr->cl->up[I.b].cell->v = A; NEXT();
    CASE(NEWCELL) {
        Cell *c = cell_new(B);
        A = v_obj(c);
        NEXT();
    }
    CASE(GETCELL) A = B.cell->v; NEXT();
    CASE(SETCELL) A.cell->v = B; NEXT();
    CASE(GETG) {
        Decl *d = K[I.imm].decl;
        if (UNLIKELY(d->state != DS_READY)) {
            SAVE();
            decl_value(d);
            LOAD();
        }
        A = d->value;
        NEXT();
    }
    CASE(SETG) {
        Decl *d = K[I.imm].decl;
        d->value = A;
        d->state = DS_READY;
        NEXT();
    }

    CASE(ADD) ARITH(OP_ADD, !add_overflow(b.i, c.i, &r), b.f + c.f)
    CASE(SUB) ARITH(OP_SUB, !sub_overflow(b.i, c.i, &r), b.f - c.f)
    CASE(MUL) ARITH(OP_MUL, !mul_overflow(b.i, c.i, &r), b.f * c.f)
    CASE(DIV) ARITH(OP_DIV, (uint64_t)(c.i + 1) > 1 && (r = b.i / c.i, true), b.f / c.f)
    CASE(MOD) ARITH(OP_MOD, (uint64_t)(c.i + 1) > 1 && (r = b.i % c.i, true), fmod(b.f, c.f))
    CASE(BAND) BITS(OP_BAND, b.i & c.i)
    CASE(BOR) BITS(OP_BOR, b.i | c.i)
    CASE(BXOR) BITS(OP_BXOR, b.i ^ c.i)
    CASE(SHL)
    CASE(SHR) {
        int op = I.op;
        Value b = B, c = C;
        if (LIKELY(b.tag == T_INT && c.tag == T_INT && (uint64_t)c.i < 64)) {
            A = v_int(op == OP_SHL ? (int64_t)(b.u << c.i) : b.i >> c.i);
            NEXT();
        }
        SAVE();
        Value v = arith(op, b, c);
        LOAD();
        A = v;
        NEXT();
    }
    CASE(ADDI) ARITH_IMM(OP_ADD, !add_overflow(b.i, c, &r))
    CASE(MULI) ARITH_IMM(OP_MUL, !mul_overflow(b.i, c, &r))
    CASE(DIVI) ARITH_IMM(OP_DIV, (uint64_t)(c + 1) > 1 && (r = b.i / c, true))
    CASE(MODI) ARITH_IMM(OP_MOD, (uint64_t)(c + 1) > 1 && (r = b.i % c, true))
    CASE(NEG) {
        Value b = B;
        if (b.tag == T_FLOAT) {
            A = v_float(-b.f);
            NEXT();
        }
        SAVE();
        Value v = negate(b);
        LOAD();
        A = v;
        NEXT();
    }
    CASE(BNOT) {
        Value b = B;
        SAVE();
        Value v = bit_not(b);
        LOAD();
        A = v;
        NEXT();
    }
    CASE(NOT) {
        Value b = B;
        if (UNLIKELY(b.tag != T_BOOL)) {
            SAVE();
            b.i = truth(b);
        }
        A = v_bool(!b.i);
        NEXT();
    }
    CASE(EQ) {
        EQUAL(B, C)
        A = v_bool(yes);
        NEXT();
    }
    CASE(NE) {
        EQUAL(B, C)
        A = v_bool(!yes);
        NEXT();
    }
    CASE(LT) {
        ORDER(B, C, <, cmp == -1)
        A = v_bool(yes);
        NEXT();
    }
    CASE(LE) {
        ORDER(B, C, <=, cmp <= 0)
        A = v_bool(yes);
        NEXT();
    }

    CASE(JMP) JUMP_LONG(); NEXT();
    CASE(LOOP) {
        JUMP_LONG();
        CHECK_BUDGET();
        NEXT();
    }
    CASE(JT) {
        Value v = A;
        if (UNLIKELY(v.tag != T_BOOL)) {
            SAVE();
            v.i = I.x || truth(v); /* x: a pattern, which other values do not match */
        }
        if (v.i) JUMP_LONG();
        NEXT();
    }
    CASE(JF) {
        Value v = A;
        if (UNLIKELY(v.tag != T_BOOL)) {
            SAVE();
            v.i = !I.x && truth(v);
        }
        if (!v.i) JUMP_LONG();
        NEXT();
    }
    CASE(JEQ) { EQUAL(A, B) JUMP_IF(yes) }
    CASE(JNE) { EQUAL(A, B) JUMP_IF(!yes) }
    CASE(JLT) { ORDER(A, B, <, cmp == -1) JUMP_IF(yes) }
    CASE(JNLT) { ORDER(A, B, <, cmp == -1) JUMP_IF(!yes) }
    CASE(JLE) { ORDER(A, B, <=, cmp <= 0) JUMP_IF(yes) }
    CASE(JNLE) { ORDER(A, B, <=, cmp <= 0) JUMP_IF(!yes) }
#define IMMEDIATE v_int((int16_t)I.b)
    CASE(JEQI) { EQUAL(A, IMMEDIATE) JUMP_IF(yes) }
    CASE(JNEI) { EQUAL(A, IMMEDIATE) JUMP_IF(!yes) }
    CASE(JLTI) { ORDER(A, IMMEDIATE, <, cmp == -1) JUMP_IF(yes) }
    CASE(JNLTI) { ORDER(A, IMMEDIATE, <, cmp == -1) JUMP_IF(!yes) }
    CASE(JLEI) { ORDER(A, IMMEDIATE, <=, cmp <= 0) JUMP_IF(yes) }
    CASE(JNLEI) { ORDER(A, IMMEDIATE, <=, cmp <= 0) JUMP_IF(!yes) }
    CASE(JGTI) { ORDER(A, IMMEDIATE, >, cmp == 1) JUMP_IF(yes) }
    CASE(JNGTI) { ORDER(A, IMMEDIATE, >, cmp == 1) JUMP_IF(!yes) }
    CASE(JGEI) { ORDER(A, IMMEDIATE, >=, cmp == 0 || cmp == 1) JUMP_IF(yes) }
    CASE(JNGEI) { ORDER(A, IMMEDIATE, >=, cmp == 0 || cmp == 1) JUMP_IF(!yes) }
    CASE(JSET) {
        if (A.tag != T_UNSET) JUMP_LONG();
        NEXT();
    }

    CASE(GETF) {
        Value b = B;
        Cache *c = &fr->cl->p->caches[I.c];
        if (LIKELY(b.tag == T_STRUCT && b.st->type == c->type)) {
            A = b.st->f[c->index];
            NEXT();
        }
        SAVE();
        Value v = get_field(b, c);
        LOAD();
        A = v;
        NEXT();
    }
    CASE(SETF) {
        Value obj = A, v = C;
        Cache *c = &fr->cl->p->caches[I.b];
        SAVE();
        if (UNLIKELY(obj.tag != T_STRUCT || obj.st->type != c->type)) {
            obj = member_owner(obj, c->name);
            field_index(obj, c);
        }
        Coerce code = c->type->field[c->index].coerce;
        if (code) convert(&v, code);
        obj.st->f[c->index] = v;
        NEXT();
    }
    CASE(TUPGET) {
        Value b = B;
        if (UNLIKELY(b.tag != T_TUPLE || I.c >= b.o->aux)) {
            SAVE();
            if (b.tag == T_REF) b = ref_get(b);
            if (b.tag != T_TUPLE) vm_panic("a value of type %.*s has no element %d", STRARG(type_name_of(b)), I.c);
            if (I.c >= b.o->aux) vm_panic("this tuple has %u elements, not %d", b.o->aux, I.c + 1);
        }
        A = b.tup->v[I.c];
        NEXT();
    }
    CASE(INDEX) {
        Value b = B, c = C;
        if (LIKELY(b.tag == T_VEC && c.tag == T_INT && (uint64_t)c.i < (uint64_t)b.vec->len)) {
            A = vec_get(b.vec, c.i);
            NEXT();
        }
        SAVE();
        Value *m;
        if ((b.tag == T_STRUCT || b.tag == T_ENUM) && (m = type_method(type_of(b), vm.s_index))) {
            Value both[2] = {b, c};
            Value v = vm_call(*m, 2, both);
            LOAD();
            A = v;
            NEXT();
        }
        Value v = value_index(b, c);
        LOAD();
        A = v;
        NEXT();
    }
    CASE(SLICE) {
        SAVE();
        Value b = B;
        if (b.tag == T_REF) b = ref_get(b);
        Value v;
        Value *m;
        if ((b.tag == T_STRUCT || b.tag == T_ENUM) && (m = type_method(type_of(b), vm.s_index))) {
            Value both[2] = {b, new_range(C, R[I.c + 1], I.x)};
            v = vm_call(*m, 2, both);
        } else {
            v = slice(b, C, R[I.c + 1], I.x);
        }
        LOAD();
        A = v;
        NEXT();
    }
    CASE(SETIDX) {
        Value a = A, b = B, c = C;
        if (LIKELY(a.tag == T_VEC && b.tag == T_INT && (uint64_t)b.i < (uint64_t)a.vec->len && !(a.o->flags & VEC_BYTES))) {
            a.vec->v[b.i] = c;
            NEXT();
        }
        SAVE();
        Value *m;
        if ((a.tag == T_STRUCT || a.tag == T_ENUM) && (m = type_method(type_of(a), vm.s_set_index))) {
            Value all[3] = {a, b, c};
            vm_call(*m, 3, all);
        } else {
            value_set_index(a, b, c);
        }
        LOAD();
        NEXT();
    }
    CASE(NEWVEC) {
        int n = I.c;
        Vec *v = vec_new(n);
        const Value *from = &B;
        bool bytes = n > 0;
        for (int i = 0; i < n; i++) bytes &= from[i].tag == T_U8;
        if (bytes) {
            for (int i = 0; i < n; i++) vec_push(v, from[i]);
        } else {
            for (int i = 0; i < n; i++) v->v[i] = from[i];
            v->len = n;
        }
        A = v_obj(v);
        NEXT();
    }
    CASE(VECPUSH) {
        Vec *v = A.vec;
        const Value *from = &B;
        for (int i = 0; i < I.c; i++) vec_push(v, from[i]);
        NEXT();
    }
    CASE(REPEAT) {
        SAVE();
        Value v = repeat(B, C);
        LOAD();
        A = v;
        NEXT();
    }
    CASE(NEWTUP) {
        Tuple *t = tuple_new(I.c);
        memcpy(t->v, &B, I.c * sizeof(Value));
        A = v_obj(t);
        NEXT();
    }
    CASE(NEWMAP) {
        SAVE();
        Map *m = map_new();
        gc_root(v_obj(m)); /* hashing a key may run AXON code */
        for (int i = 0; i < I.c; i++) map_set(m, (&B)[2 * i], (&B)[2 * i + 1]);
        gc_unroot(1);
        LOAD();
        A = v_obj(m);
        NEXT();
    }
    CASE(NEWSTRUCT) {
        Type *t = K[I.c].type;
        Struct *s = struct_new(t);
        memcpy(s->f, &B, (size_t)t->nfields * sizeof(Value));
        if (t->coerces) {
            SAVE();
            for (int i = 0; i < t->nfields; i++)
                if (t->field[i].coerce) convert(&s->f[i], t->field[i].coerce);
        }
        A = v_obj(s);
        NEXT();
    }
    CASE(NEWENUM) {
        Variant *var = K[I.c].var;
        SAVE();
        A = make_variant(var, &B, (int)var->h.aux);
        NEXT();
    }
    CASE(NEWRANGE) {
        SAVE();
        A = new_range(B, C, I.x);
        NEXT();
    }
    CASE(CLOSURE) {
        Proto *p = K[I.imm].proto;
        Closure *c = closure_new(p, p->nups);
        for (int i = 0; i < p->nups; i++) c->up[i] = p->ups[i].from_reg ? R[p->ups[i].index] : fr->cl->up[p->ups[i].index];
        A = v_obj(c);
        NEXT();
    }
    CASE(FSTR) {
        SAVE();
        SB b = {0};
        int n = I.c;
        for (int i = 0; i < n; i++) {
            Value v = (&B)[i];
            if (v.tag == T_STR) {
                sb_putstr(&b, v.s);
            } else {
                format_value(&b, v);
                LOAD();
            }
        }
        A = v_str(sb_finish(&b));
        NEXT();
    }
    CASE(FMT) {
        SAVE();
        SB b = {0};
        format_spec(&b, B, C.s->data, SLEN(C.s));
        LOAD();
        A = v_str(sb_finish(&b));
        NEXT();
    }
    CASE(MKREF) SAVE(); A = make_ref(REF_CELL, B, v_void()); NEXT();
    CASE(MKREFU) SAVE(); A = make_ref(REF_CELL, fr->cl->up[I.b], v_void()); NEXT();
    CASE(MKREFG) SAVE(); A = make_ref(REF_GLOBAL, K[I.imm], v_void()); NEXT();
    CASE(MKREFI) SAVE(); A = make_ref(REF_INDEX, B, C); NEXT();
    CASE(MKREFF) {
        SAVE();
        Cache *c = &fr->cl->p->caches[I.c];
        Value b = member_owner(B, c->name);
        A = make_ref(REF_FIELD, b, v_int(field_index(b, c)));
        NEXT();
    }
    CASE(DEREF) {
        SAVE();
        Value v = B;
        if (v.tag == T_STRUCT && v.st->type->transparent) A = v.st->f[0];
        else A = ref_get(v);
        NEXT();
    }
    CASE(UNREF) {
        if (B.tag == T_REF) {
            Value v = ref_get(B);
            if (KIND(v) >= T_VEC && KIND(v) <= T_ENUM && !LAYERS(v) && v.tag != T_TUPLE && v.tag != T_ENUM) A = v;
        }
        NEXT();
    }
    CASE(SETREF) SAVE(); ref_set(A, B); NEXT();
    CASE(WRAP) A = v_wrap(B, I.x); NEXT();
    CASE(UNWRAP) {
        Value b = B;
        A = LAYER(b) ? v_unwrap(b) : b;
        NEXT();
    }
    CASE(OPTIONAL) {
        Value b = B;
        A = b.tag == T_NONE || LAYER(b) == W_SOME ? b : v_some(b);
        NEXT();
    }
    CASE(COERCE) {
        SAVE();
        convert(&A, (Coerce)I.imm);
        NEXT();
    }
    CASE(CAST) {
        SAVE();
        Value t = I.x ? C : K[I.c];
        if (t.tag != T_TYPE) vm_panic("`as` needs a type, not a value of type %.*s", STRARG(type_name_of(t)));
        Value v = cast_value(B, t.type);
        LOAD();
        A = v;
        NEXT();
    }
    CASE(IS) {
        SAVE();
        Value t = I.x ? C : K[I.c];
        if (t.tag != T_TYPE) vm_panic("`is` needs a type, not a value of type %.*s", STRARG(type_name_of(t)));
        A = v_bool(value_is(B, t.type));
        NEXT();
    }
    CASE(TYPEOF) A = v_obj(type_of(B)); NEXT();

    CASE(JLAYER) {
        if (LAYER(A) != I.x) JUMP_LONG();
        NEXT();
    }
    CASE(JNONE) {
        if (A.tag == T_NONE) JUMP_LONG();
        NEXT();
    }
    CASE(JNNONE) {
        if (A.tag != T_NONE) JUMP_LONG();
        NEXT();
    }
    CASE(JVARIANT) JUMP_IF(!is_variant(A, K[I.b], I.x))
    CASE(JTYPE) JUMP_IF(!value_is(A, K[I.b].type) && !(A.tag == T_TYPE && A.type == K[I.b].type))
    CASE(JTUP) JUMP_IF(A.tag != T_TUPLE || A.o->aux != I.b)
    CASE(JVEC) JUMP_IF(!has_length(A, I.b, I.x))
    CASE(ENUMGET) {
        Value b = B;
        if (b.tag == T_REF) b = ref_get(b);
        if (LAYER(b)) { /* a pattern like `Ok(x)` where `Ok` is the name of a variant, too */
            A = v_unwrap(b);
            NEXT();
        }
        if (UNLIKELY(I.c >= b.o->aux)) {
            SAVE();
            vm_panic("variant `%.*s` has only %u values", STRARG(b.en->var->name), b.o->aux);
        }
        A = b.en->v[I.c];
        NEXT();
    }
    CASE(ENUMNAMED) {
        SAVE();
        Value b = B;
        if (b.tag == T_REF) b = ref_get(b);
        uint32_t i = 0;
        while (i < b.o->aux && b.en->var->field[i].name != K[I.c].s) i++;
        if (i == b.o->aux) no_member(b, K[I.c].s, "field");
        A = b.en->v[i];
        NEXT();
    }
    CASE(VECREST) {
        SAVE();
        Value b = B;
        if (b.tag == T_REF) b = ref_get(b);
        Range r = {.h = {.kind = T_RANGE, .aux = T_INT}, .start = I.c, .end = b.vec->len - I.x};
        A = value_slice(b, &r);
        NEXT();
    }
    CASE(VECEND) {
        Value b = B;
        if (b.tag == T_REF) b = ref_get(b);
        A = vec_get(b.vec, b.vec->len - I.c);
        NEXT();
    }
    CASE(SWITCH) {
        pc = switch_target(A, K[I.imm], fr->cl->p);
        NEXT();
    }
    CASE(NOMATCH) {
        SAVE();
        Str *text = value_to_str(A);
        vm_panic("no pattern matches the value %.*s", STRARG(text));
    }

    CASE(TRY) {
        Value v = B;
        unsigned layer = LAYER(v);
        if (layer == W_ERR || v.tag == T_NONE) JUMP_SHORT();
        else A = layer ? v_unwrap(v) : v.tag == T_TYPE ? optional_type(v) : v;
        NEXT();
    }
    CASE(TRYRET) {
        Value v = B;
        unsigned layer = LAYER(v);
        if (LIKELY(layer != W_ERR && v.tag != T_NONE)) {
            A = layer ? v_unwrap(v) : v.tag == T_TYPE ? optional_type(v) : v;
            NEXT();
        }
        SAVE();
        if (I.x) v = convert_error(v, K[I.c].type);
        R[I.a] = v;
        goto do_return;
    }
    CASE(ERRVAL) {
        Value b = B;
        A = LAYER(b) == W_ERR ? v_unwrap(b) : b;
        NEXT();
    }
    CASE(RETERR) {
        SAVE();
        if (I.x) A = convert_error(A, K[I.b].type);
        goto do_return;
    }

    /* calls */
    CASE(CALL) {
        start = pc - 1;
        args = &B + 1;
        nargs = I.x;
        Value callee = args[-1];
        if (LIKELY(callee.tag == T_FN)) {
            fn = callee.fn;
            goto do_call;
        }
        goto call_value;
    }
    CASE(CALLK) {
        start = pc - 1;
        fn = K[I.c].fn;
        args = &B + 1;
        nargs = I.x;
        goto do_call;
    }
    CASE(CALLN) {
        SAVE();
        start = pc - 1;
        args = &B + 1;
        nargs = I.x;
        Value callee = args[-1];
        if (callee.tag != T_FN) vm_panic("arguments can only be named when calling a function");
        args = arrange_args(vm.cur, callee.fn->p, args, &nargs, K[I.c].tup, 0);
        LOAD();
        fn = callee.fn;
        goto do_call;
    }
    CASE(INVOKE)
    CASE(INVOKEN) {
        start = pc - 1;
        args = &B + 1;
        nargs = I.x;
        Cache *c = &fr->cl->p->caches[I.c];
        if (UNLIKELY(args[0].tag == T_REF)) args[0] = ref_get(args[0]);
        Type *t = quick_type(args[0]);
        int hidden = 1;
        if (LIKELY(t == c->type)) {
            fn = c->fn;
        } else {
            SAVE();
            if (t->transparent) {
                args[0] = member_owner(args[0], c->name);
                t = quick_type(args[0]);
            }
            Value self = args[0];
            fn = NULL;
            if (self.tag == T_TYPE) { /* a static method of a type passed as a value */
                Value *m = type_static(self.type, c->name);
                if (m && m->tag == T_FN && !m->fn->p->has_self) {
                    fn = m->fn;
                    if (!fn->p->takes_type) args++, nargs--, hidden = 0;
                }
            }
            if (!fn) {
                Value *m = type_method(t, c->name);
                if (m && m->tag == T_FN && m->fn->p->has_self) {
                    fn = m->fn;
                    if (self.tag != T_TYPE) {
                        c->type = t;
                        c->fn = fn;
                    }
                } else { /* a field that holds a function */
                    Value *at = self.tag == T_STRUCT ? symtab_get(&self.st->type->fields, c->name) : NULL;
                    if (!at && self.tag != T_MODULE && self.tag != T_TYPE) no_member(self, c->name, "method");
                    Value callee = at ? self.st->f[at->i] : get_field(self, c);
                    LOAD();
                    if (callee.tag != T_FN || callee.fn->p->native) {
                        /* go through a stub: the instruction can be repeated then */
                        args = &B + 1;
                        vm.pending_fn = callee;
                        vm.pending_nargs = nargs - 1;
                        memcpy(vm.pending_args, args + 1, (size_t)(nargs - 1) * sizeof(Value));
                        vm.pending_flags = 0;
                        goto call_pending;
                    }
                    args = &B + 1;
                    args[0] = callee; /* keeps it alive during the call */
                    fn = callee.fn;
                    args++;
                    nargs--;
                    hidden = 0;
                }
            }
        }
        if (I.op == OP_INVOKEN) {
            SAVE();
            Tuple *names = K[pc->imm].tup;
            args = arrange_args(vm.cur, fn->p, args, &nargs, names, hidden);
            LOAD();
            fr->pc = ++pc;
        }
        goto do_call;
    }

call_value: {
        SAVE();
        Value callee = args[-1];
        if (callee.tag == T_REF) callee = ref_get(callee);
        if (callee.tag == T_FN) {
            fn = callee.fn;
            goto do_call;
        }
        if (callee.tag == T_BOUND) {
            /* the slot of the callee becomes `self`; keep the instruction repeatable */
            Task *t = vm.cur;
            Value *top = stack_top(t);
            ptrdiff_t from = args - t->stack, to = top - t->stack;
            if (top + nargs + 1 > t->stack_end) vm_grow_stack(t, top + nargs + 1);
            args = t->stack + from;
            top = t->stack + to;
            top[0] = callee.bound->self;
            memcpy(top + 1, args, (size_t)nargs * sizeof(Value));
            LOAD();
            args = top;
            nargs++;
            fn = callee.bound->fn;
            goto do_call;
        }
        if (callee.tag == T_VARIANT) {
            Value v = make_variant(callee.var, args, nargs);
            A = v;
            NEXT();
        }
        vm_panic("a value of type %.*s cannot be called", STRARG(type_name_of(callee)));
    }

do_call: {
        Proto *p = fn->p;
        Task *t = vm.cur;
        if (UNLIKELY(!p->compiled)) {
            SAVE();
            compile_proto(p);
        }
        if (UNLIKELY(p->native != NULL)) {
            SAVE();
            Value result = v_void();
            nargs = fix_native_args(p, args, nargs);
            vm.callee = p;
            int status = p->native(args, nargs, &result);
            LOAD();
            if (LIKELY(status == NR_OK)) {
                R[start->a] = result;
                NEXT();
            }
            if (status == NR_YIELD) {
                R[start->a] = result;
                task_yield();
                LOAD();
                NEXT();
            }
            if (status == NR_CALL) goto call_pending;
            /* try again when the task wakes up */
            fr->pc = start;
            if (vm.cur->state == TASK_WAITING) schedule();
            LOAD();
            NEXT();
        }
        if (UNLIKELY(!p->simple || nargs != p->nparams)) {
            SAVE();
            fix_args(p, args, nargs);
        }
        fr->pc = pc;
        Value *ret = &R[start->a];
        if (UNLIKELY(t->nframes == t->capframes)) grow_frames(t);
        fr = &t->frames[t->nframes++];
        fr->cl = fn;
        fr->base = args;
        fr->ret = ret;
        fr->flags = 0;
        pc = fr->pc = p->code;
        if (UNLIKELY(args + p->nregs > t->stack_end)) {
            vm_grow_stack(t, args + p->nregs);
            fr = &t->frames[t->nframes - 1];
        }
        R = fr->base;
        K = p->k;
        CHECK_BUDGET();
        NEXT();
    }

call_pending: { /* a native asked for a call: run it in a frame of its own */
        Task *t = vm.cur;
        int n = vm.pending_nargs;
        Value *top = stack_top(t);
        if (top + n + 1 > t->stack_end) {
            ptrdiff_t at = top - t->stack;
            vm_grow_stack(t, top + n + 1);
            top = t->stack + at;
            fr = &t->frames[t->nframes - 1];
            R = fr->base;
        }
        top[0] = vm.pending_fn;
        memcpy(top + 1, vm.pending_args, (size_t)n * sizeof(Value));
        vm_push_frame(t, vm_stub(n), top, &R[start->a], vm.pending_flags);
        LOAD();
        NEXT();
    }

    CASE(RETC) {
        Coerce code = (Coerce)I.imm;
        if (code > CO_F32 || A.tag != code - CO_INT + T_INT) {
            SAVE();
            if (A.tag != T_VOID || code >= CO_OPTION) coerce_or_panic(&A, code);
        }
        goto do_return;
    }
    CASE(RET)
do_return: {
        Value v = A;
        uint32_t flags = fr->flags;
        *fr->ret = v;
        vm.cur->nframes--;
        if (LIKELY(!flags)) {
            fr--;
            pc = fr->pc;
            R = fr->base;
            K = fr->cl->p->k;
            NEXT();
        }
        if (flags & FR_STOP) return;
        if (flags & FR_TASK) {
            task_finish(vm.cur, v, NULL);
            schedule();
        } else if (flags & FR_CATCH) {
            *fr->ret = v_ok(v);
        } else if (flags & FR_UNWIND) { /* continue with the panic */
            vm.panic_msg = vm.cur->unwinding;
            longjmp(*vm.handler, 1);
        }
        LOAD();
        NEXT();
    }

    CASE(DEFER) {
        Task *t = vm.cur;
        if (t->ndefers == t->capdefers) {
            t->capdefers = t->capdefers ? t->capdefers * 2 : 8;
            t->defers = xrealloc(t->defers, (size_t)t->capdefers * sizeof(Defer));
        }
        t->defers[t->ndefers++] = (Defer){t->nframes - 1, I.x ? v_none() : A};
        NEXT();
    }
    CASE(RUNDEFER) {
        SAVE();
        Task *t = vm.cur;
        Value *top = stack_top(t), due;
        bool more;
        if (!take_deferred(t, &due, &more)) NEXT();
        if (more) fr->pc = pc - 1; /* come back for the others */
        vm_push_frame(t, due.fn, top, top, FR_DISCARD);
        LOAD();
        NEXT();
    }
    CASE(COVER) {
        fr->cl->p->module->cover[I.imm][1]++;
        NEXT();
    }
    CASE(GROUP) {
        SAVE();
        if (!I.x) {
            group_open(vm.cur);
        } else if (!group_close(vm.cur)) {
            fr->pc = pc - 1;
            schedule();
            LOAD();
        }
        NEXT();
    }
    CASE(SPAWN) {
        SAVE();
        Task *t = task_spawn(B);
        t->detached = I.x;
        A = v_obj(t);
        NEXT();
    }
    CASE(SELECT) {
        SAVE();
        Value out = v_void();
        int which = chan_select(&B, I.c, &out, I.x);
        if (which < 0) {
            fr->pc = pc - 1;
            if (vm.cur->state == TASK_WAITING) schedule();
            LOAD();
            NEXT();
        }
        (&A)[0] = v_int(which);
        (&A)[1] = out;
        NEXT();
    }

    /* loops */
    CASE(FORPREP) {
        Value *s = &A;
        SAVE();
        if (s[0].tag == T_REF) s[0] = ref_get(s[0]);
        if (s[1].tag == T_REF) s[1] = ref_get(s[1]);
        if (s[0].tag != s[1].tag) { /* give both ends the same kind */
            if (!IS_INT(s[0]) || !IS_INT(s[1])) vm_panic("the bounds of a range must be integers");
            int kind = s[0].tag == T_INT ? (int)s[1].tag : (int)s[0].tag;
            if (!to_int_kind(&s[0], kind) || !to_int_kind(&s[1], kind)) vm_panic("the bounds of a range must have the same type");
        } else if (!IS_INT(s[0])) {
            vm_panic("the bounds of a range must be integers");
        }
        if (s[0].tag == T_U64) {
            if (I.x ? s[0].u > s[1].u : s[0].u >= s[1].u) {
                JUMP_LONG();
                NEXT();
            }
        } else if (I.x ? s[0].i > s[1].i : s[0].i >= s[1].i) {
            JUMP_LONG();
            NEXT();
        }
        /* from here on, R[a + 1] is the last value to visit */
        if (!I.x) s[1].i--;
        s[2] = s[0];
        NEXT();
    }
    CASE(FORLOOP) {
        Value *s = &A;
        if (s[0].i == s[1].i) NEXT();
        s[0].i++;
        s[2] = s[0];
        JUMP_LONG();
        CHECK_BUDGET();
        NEXT();
    }
    CASE(ITER) {
        SAVE();
        Value *s = &A;
        Closure *iter = iter_start(s);
        if (iter) { /* replace the value by its iterator and look again */
            fr->pc = pc - 1;
            Value self = s[0];
            Value v = vm_call(v_obj(iter), 1, &self);
            LOAD();
            s = &R[pc->a];
            if (v.tag == self.tag && v.o == self.o) vm_panic("a value of type %.*s cannot be iterated over", STRARG(type_name_of(v)));
            s[0] = v;
        }
        NEXT();
    }
    CASE(NEXT) {
        Value *s = &A, *out = &B;
        if (s[0].tag == T_VEC && !(s[0].o->flags & VEC_BYTES)) {
            if (s[1].i >= s[0].vec->len) {
                pc++;
                NEXT();
            }
            *out = s[0].vec->v[s[1].i++];
            if (I.x) {
                SAVE();
                split_pair(out);
            }
            JUMP_SHORT();
            CHECK_BUDGET();
            NEXT();
        }
        SAVE();
        switch (iter_next(s, out, I.x)) {
        case ITER_DONE: pc++; NEXT();
        case ITER_ITEM:
            if (I.x) split_pair(out);
            /* fall through */
        case ITER_ITEM + 10:
            JUMP_SHORT();
            CHECK_BUDGET();
            NEXT();
        case ITER_WAIT: /* a channel without values: iter_next has parked the task */
            fr->pc = pc - 1;
            if (vm.cur->state == TASK_WAITING) schedule();
            LOAD();
            NEXT();
        default: { /* call `next`, or the function itself; NEXTR handles the result */
            Task *t = vm.cur;
            Value callee = s[0].tag == T_FN || s[0].tag == T_BOUND ? s[0] : s[1], self = s[0];
            int n = callee.o == self.o ? 0 : 1;
            ptrdiff_t ret = out - t->stack;
            Value *top = stack_top(t);
            top[0] = callee;
            top[1] = self;
            Frame *g = vm_push_frame(t, vm_stub(n), top, top, 0);
            g->ret = t->stack + ret;
            LOAD();
            NEXT();
        }
        }
    }
    CASE(NEXTR) {
        Value *out = &B;
        if (out->tag == T_NONE) NEXT();
        if (LAYER(*out) == W_SOME) *out = v_unwrap(*out);
        if (I.x) {
            SAVE();
            split_pair(out);
        }
        JUMP_SHORT();
        CHECK_BUDGET();
        NEXT();
    }

#if !COMPUTED_GOTO
    }
#endif
}

/* Runs until the frame on top of the current task returns. False when it
 * ended with a panic. */
static bool run(void) {
    jmp_buf here;
    jmp_buf *outer = vm.handler;
    int nroots = vm.nroots, nested = vm.nested, immortal = vm.immortal;
    if (setjmp(here) != 0) {
        vm.nested = nested;
        vm.immortal = immortal;
        if (unwind() == UNWIND_STOP) {
            vm.nroots = nroots;
            vm.handler = outer;
            return false;
        }
    }
    vm.handler = &here;
    execute();
    vm.handler = outer;
    return true;
}

/* ------------------------------------------------------------------ */
/* Calls from C                                                        */
/* ------------------------------------------------------------------ */

static Value *enter_stub(Task *t, Value fn, int nargs, const Value *args) {
    Value copy[8];
    if (nargs <= 8) args = memcpy(copy, args ? args : copy, (size_t)nargs * sizeof(Value)); /* they may be on the stack */
    Value *top = stack_top(t);
    ptrdiff_t at = top - t->stack;
    if (top + nargs + 1 > t->stack_end) vm_grow_stack(t, top + nargs + 1);
    top = t->stack + at;
    top[0] = fn;
    memcpy(top + 1, args, (size_t)nargs * sizeof(Value));
    vm_push_frame(t, vm_stub(nargs), top, top, FR_STOP);
    return t->stack + at;
}

/* Calls an AXON function from C. Other tasks cannot run in the meantime, so
 * this is for short calls only: operators, comparisons, display methods.
 * Afterwards, pointers into the stack are invalid. */
Value vm_call(Value fn, int nargs, const Value *args) {
    Task *t = vm.cur;
    enter_stub(t, fn, nargs, args);
    int depth = value_depth;
    if (vm.nested > 1000) vm_panic("stack overflow");
    vm.nested++;
    int immortal = vm.immortal;
    vm.immortal = 0;
    bool ok = run();
    vm.immortal = immortal;
    vm.nested--;
    if (!ok) longjmp(*vm.handler, 1);
    value_depth = depth;
    return *stack_top(t); /* where the stub's first register was */
}

/* Runs a function in the main task, with other tasks alongside. */
bool vm_run(Value fn, int nargs, const Value *args, Value *result) {
    vm.cur = vm.main_task;
    enter_stub(vm.cur, fn, nargs, args);
    vm.budget = SLICE;
    if (!run()) return false;
    *result = *stack_top(vm.cur);
    return true;
}

void vm_exit(int code) {
    out_release();
    task_report_unobserved();
    exit(code);
}

static int report_error(Value err) {
    SB b = {0};
    sb_puts(&b, "error: ");
    format_value(&b, LAYER(err) ? v_unwrap(err) : err);
    sb_putc(&b, '\n');
    out_release();
    out_write(2, b.data, b.len);
    sb_free(&b);
    return 1;
}

static void report_error_protected(void *arg) { report_error(*(Value *)arg); }

/* Runs the top-level statements of a module and the modules it imports. */
static bool run_statements(Module *m, int *status) {
    if (m->started) return true;
    m->started = true;
    for (int i = 0; i < m->nimports; i++)
        if (!run_statements(m->imports[i], status)) return false;
    Value v;
    if (!m->init) return true;
    if (!vm_run(v_obj(m->init), 0, NULL, &v)) {
        vm_report_panic();
        *status = vm.stopping ? 130 : 101;
        return false;
    }
    if (LAYER(v) == W_ERR) {
        vm_protect(report_error_protected, &v);
        *status = 1;
        return false;
    }
    return true;
}

int vm_run_main(Module *m) {
    int status = 0;
    if (!run_statements(m, &status)) return status;
    Decl *d = module_get(m, "main");
    if (!d || d->module != m || d->value.tag != T_FN) return 0;
    Value v, args = vm.argv;
    if (!vm_run(d->value, d->value.fn->p->nparams ? 1 : 0, &args, &v)) {
        vm_report_panic();
        return vm.stopping ? 130 : 101;
    }
    if (LAYER(v) == W_OK) v = v_unwrap(v);
    if (LAYER(v) == W_ERR) {
        vm_protect(report_error_protected, &v);
        return 1;
    }
    return IS_INT(v) ? (int)v.i : 0;
}

/* ------------------------------------------------------------------ */
/* Start-up                                                            */
/* ------------------------------------------------------------------ */

void vm_init(void) {
    static const char *const ops[OPM_COUNT] = {"add", "sub", "mul", "div", "rem", "bit_and", "bit_or", "bit_xor",
                                               "shl", "shr", "neg", "bit_not"};
    gc_init();
    vm.immortal++;
    vm.budget = SLICE;
    vm.empty = str_intern("", 0);
    for (int i = 0; i < 128; i++) {
        char c = (char)i;
        vm.ascii[i] = str_intern(&c, 1);
    }
    vm.s_self = str_intern_c("self");
    vm.s_Self = str_intern_c("Self");
    vm.s_main = str_intern_c("main");
    vm.s_print = str_intern_c("print");
    vm.s_iter = str_intern_c("iter");
    vm.s_next = str_intern_c("next");
    vm.s_close = str_intern_c("close");
    vm.s_new = str_intern_c("new");
    vm.s_eq = str_intern_c("eq");
    vm.s_compare = str_intern_c("compare");
    vm.s_hash = str_intern_c("hash");
    vm.s_clone = str_intern_c("clone");
    vm.s_index = str_intern_c("index");
    vm.s_set_index = str_intern_c("set_index");
    vm.s_underscore = str_intern_c("_");
    for (int i = 0; i < OPM_COUNT; i++) vm.s_op[i] = str_intern_c(ops[i]);
    vm.panic_trace = vm.empty;
    vm.argv = v_void();
    vm.immortal--;
    vm.main_task = vm.cur = task_new();
    vm.main_task->state = TASK_READY;
    natives_init();
    compile_init();
}
