/* compile.c - syntax trees to bytecode.
 *
 * Each function is compiled in one pass over its tree, preceded by a quick
 * walk that finds the variables which closures share with their surroundings
 * (`find_captures`): those live in heap cells, all others in registers.
 *
 * Registers are handed out like a stack. Variables keep theirs until their
 * scope ends; temporaries are released after each statement or expression.
 * `expr(f, n, dst)` computes a node into the register `dst`; statements pass
 * dst = -1 because nobody looks at the value. */
#include "ast.h"
#include "code.h"

typedef struct Var {
    Str *name;
    uint16_t reg;
    bool is_mut;
    bool cell;     /* the register holds a cell with the value */
    Coerce coerce; /* conversion on assignment, from the declared type */
} Var;

typedef struct Patch {
    int *v; /* instructions that jump to a place not known yet */
    int n, cap;
} Patch;

typedef struct Loop {
    struct Loop *outer;
    int cleanups;
    Patch breaks, continues;
} Loop;

enum { CLEAN_DEFER, CLEAN_GROUP };
#define MAX_CLEANUPS 64

typedef struct Fn {
    struct Fn *outer;
    Proto *p;
    Module *m;
    Node *node;
    Type *self; /* what `Self` means */
    Node *generics[2];
    Var *vars;
    int nvars, capvars;
    Var *ups;
    int capups;
    int nreg;
    int capcode, capk, capcaches;
    uint32_t pos; /* source position for the next instructions */
    uint8_t cleanups[MAX_CLEANUPS]; /* what has to happen when a block is left */
    int ncleanups;
    Loop *loop;
    Coerce ret;
    Type *ret_type;
    int label;       /* the last place in the code that a jump leads to */
    int alternative; /* index of the first variable of an or-pattern */
    bool toplevel;   /* compiling the statements of a module */
} Fn;

static void expr(Fn *f, Node *n, int dst);
static void expr_typed(Fn *f, Node *n, int dst, Type *t);
static void stmt(Fn *f, Node *n);
static void block(Fn *f, Node *n, int dst);
static void pattern(Fn *f, Node *pat, int reg, bool owned, Patch *fail);
static void closure(Fn *f, Node *n, int dst, Str *name);

/* The functions `Some`, `Ok` and `Err` of core.ax, by wrapper layer. */
static Decl *wrapper[4];

/* ------------------------------------------------------------------ */
/* Errors, code, constants, registers                                  */
/* ------------------------------------------------------------------ */

static void error(Fn *f, const char *code, const Node *at, const char *help, const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    diag_add(&f->m->diags, code, f->m->src, at->pos, at->end, help ? str_c(help) : NULL, "%s", msg);
}

static int emit(Fn *f, int op, int x, int a, int b, int c) {
    Proto *p = f->p;
    if (p->ncode == f->capcode) {
        f->capcode = f->capcode ? f->capcode * 2 : 32;
        p->code = xrealloc(p->code, (size_t)f->capcode * sizeof *p->code);
        p->pos = xrealloc(p->pos, (size_t)f->capcode * sizeof *p->pos);
    }
    Instr *i = &p->code[p->ncode];
    i->op = (uint8_t)op;
    i->x = (uint8_t)x;
    i->a = (uint16_t)a;
    i->b = (uint16_t)b;
    i->c = (uint16_t)c;
    p->pos[p->ncode] = f->pos;
    return p->ncode++;
}

static int emit_imm(Fn *f, int op, int x, int a, int32_t imm) {
    int at = emit(f, op, x, a, 0, 0);
    f->p->code[at].imm = imm;
    return at;
}

static int konst(Fn *f, Value v) {
    Proto *p = f->p;
    for (int i = p->nk - 1; i >= 0 && i >= p->nk - 256; i--)
        if (p->k[i].tag == v.tag && p->k[i].u == v.u) return i;
    if (p->nk == 65535) {
        error(f, "E800", f->node, "split it into several functions", "this function is too large");
        return 0;
    }
    if (p->nk == f->capk) {
        f->capk = f->capk ? f->capk * 2 : 16;
        p->k = xrealloc(p->k, (size_t)f->capk * sizeof *p->k);
    }
    p->k[p->nk] = v;
    return p->nk++;
}

static int cache(Fn *f, Str *name) {
    Proto *p = f->p;
    if (p->ncaches == 65535) {
        error(f, "E800", f->node, "split it into several functions", "this function is too large");
        return 0;
    }
    if (p->ncaches == f->capcaches) {
        f->capcaches = f->capcaches ? f->capcaches * 2 : 16;
        p->caches = xrealloc(p->caches, (size_t)f->capcaches * sizeof *p->caches);
    }
    p->caches[p->ncaches] = (Cache){.name = name};
    return p->ncaches++;
}

static int reg_new(Fn *f, int n) {
    int r = f->nreg;
    f->nreg += n;
    if (f->nreg > 60000) {
        error(f, "E800", f->node, "split it into several functions", "this function is too large");
        f->nreg = r = 0;
    }
    if (f->nreg > f->p->nregs) f->p->nregs = (uint16_t)f->nreg;
    return r;
}

static void load(Fn *f, Value v, int dst) {
    if (v.tag == T_INT && v.i >= INT32_MIN && v.i <= INT32_MAX) emit_imm(f, OP_LOADI, 0, dst, (int32_t)v.i);
    else if (v.tag <= T_BOOL) emit_imm(f, OP_LOADT, (int)v.tag, dst, (int32_t)v.i);
    else emit_imm(f, OP_LOADK, 0, dst, konst(f, v));
}

static void move(Fn *f, int dst, int src) {
    if (dst != src) emit(f, OP_MOVE, 0, dst, src, 0);
}

/* ------------------------------------------------------------------ */
/* Jumps                                                               */
/* ------------------------------------------------------------------ */

static void patch_add(Patch *l, int at) {
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 8;
        l->v = xrealloc(l->v, (size_t)l->cap * sizeof(int));
    }
    l->v[l->n++] = at;
}

static void jump(Fn *f, Patch *l) { patch_add(l, emit_imm(f, OP_JMP, 0, 0, 0)); }

static void set_target(Fn *f, int at, int target) {
    Instr *i = &f->p->code[at];
    int offset = target - (at + 1);
    switch (i->op) {
    case OP_JMP: case OP_LOOP: case OP_JT: case OP_JF: case OP_JSET: case OP_JLAYER:
    case OP_JNONE: case OP_JNNONE: case OP_FORPREP: case OP_FORLOOP:
        i->imm = offset;
        break;
    default:
        if (offset < INT16_MIN || offset > INT16_MAX)
            error(f, "E800", f->node, "split it into several functions", "this function is too large");
        i->c = (uint16_t)(int16_t)offset;
    }
}

/* Makes the collected jumps lead to the next instruction. */
static void patch(Fn *f, Patch *l) {
    if (l->n) f->label = f->p->ncode;
    for (int i = 0; i < l->n; i++) set_target(f, l->v[i], f->p->ncode);
    free(l->v);
    *l = (Patch){0};
}

static void patch_move(Patch *from, Patch *to) {
    for (int i = 0; i < from->n; i++) patch_add(to, from->v[i]);
    free(from->v);
    *from = (Patch){0};
}

/* Can the end of the code so far be reached? Only used to leave out jumps. */
static bool falls_through(Fn *f, int start) {
    if (f->p->ncode == start || f->label == f->p->ncode) return true;
    int op = f->p->code[f->p->ncode - 1].op;
    return op != OP_RET && op != OP_RETC && op != OP_JMP && op != OP_RETERR;
}

/* ------------------------------------------------------------------ */
/* Variables                                                           */
/* ------------------------------------------------------------------ */

enum { VAR_NONE, VAR_LOCAL, VAR_UP };

static int find_var(Fn *f, const Str *name, int *index) {
    for (int i = f->nvars - 1; i >= 0; i--) {
        if (f->vars[i].name == name) {
            *index = i;
            return VAR_LOCAL;
        }
    }
    Proto *p = f->p;
    for (int i = 0; i < p->nups; i++) {
        if (f->ups[i].name == name) {
            *index = i;
            return VAR_UP;
        }
    }
    int outer;
    int kind = f->outer ? find_var(f->outer, name, &outer) : VAR_NONE;
    if (kind == VAR_NONE) return VAR_NONE;
    if (p->nups == f->capups) {
        f->capups = f->capups ? f->capups * 2 : 8;
        f->ups = xrealloc(f->ups, (size_t)f->capups * sizeof *f->ups);
        p->ups = xrealloc(p->ups, (size_t)f->capups * sizeof *p->ups);
    }
    Var v = kind == VAR_LOCAL ? f->outer->vars[outer] : f->outer->ups[outer];
    f->ups[p->nups] = v;
    p->ups[p->nups] = (UpDesc){kind == VAR_LOCAL, kind == VAR_LOCAL ? v.reg : (uint16_t)outer};
    *index = p->nups;
    p->nups++;
    return VAR_UP;
}

/* Declares a variable whose value is already in `reg`. */
static Var *declare(Fn *f, Str *name, int reg, bool is_mut, bool cell) {
    if (f->nvars == f->capvars) {
        f->capvars = f->capvars ? f->capvars * 2 : 16;
        f->vars = xrealloc(f->vars, (size_t)f->capvars * sizeof *f->vars);
    }
    if (cell) emit(f, OP_NEWCELL, 0, reg, reg, 0);
    Var *v = &f->vars[f->nvars++];
    *v = (Var){name, (uint16_t)reg, is_mut, cell, 0};
    return v;
}

/* Finding captured variables: walks a function with the same scoping rules as
 * the code generator below and sets NF_CELL on the declarations of variables
 * that closures share, or that `mut ref` refers to. */
typedef struct Binding {
    Str *name;
    Node *decl;
    int depth;
    bool open; /* its own initializer is being walked */
} Binding;

typedef struct Captures {
    Binding *v;
    int n, cap, depth;
    Node *block; /* the innermost block around the current node */
} Captures;

static Binding *bind_name(Captures *c, Str *name, Node *decl) {
    if (c->n == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 32;
        c->v = xrealloc(c->v, (size_t)c->cap * sizeof *c->v);
    }
    c->v[c->n] = (Binding){name, decl, c->depth, false};
    return &c->v[c->n++];
}

static void bind_pattern(Captures *c, Node *pat, bool is_mut) {
    if (!pat) return;
    if (pat->kind == N_PBIND || (pat->kind == N_PREST && pat->name)) {
        if (is_mut) pat->flags |= NF_MUT;
        bind_name(c, pat->name, pat);
        return;
    }
    if (pat->kind == N_NAMED) bind_pattern(c, pat->a, is_mut);
    for (int i = 0; i < pat->n; i++) bind_pattern(c, pat->list[i], is_mut);
}

static void use_name(Captures *c, const Str *name, bool by_reference) {
    for (int i = c->n - 1; i >= 0; i--) {
        Binding *b = &c->v[i];
        if (b->name != name) continue;
        if (by_reference || (b->depth < c->depth && (b->open || b->decl->flags & NF_MUT))) b->decl->flags |= NF_CELL;
        return;
    }
}

static void find_captures(Captures *c, Node *n);

/* `*name = ...`, also as a part of a tuple */
static void find_writes(Captures *c, const Node *target) {
    if (target->kind == N_TUPLE)
        for (int i = 0; i < target->n; i++) find_writes(c, target->list[i]);
    if (target->kind != N_DEREF || target->a->kind != N_NAME) return;
    for (int i = c->n - 1; i >= 0; i--) {
        if (c->v[i].name != target->a->name) continue;
        c->v[i].decl->flags |= NF_WRITTEN;
        return;
    }
}

static void captures_of_function(Captures *c, Node *fn) {
    int scope = c->n;
    Node *outer = c->block;
    c->block = fn->c;
    c->depth++;
    for (int i = 0; i < fn->n; i++) {
        find_captures(c, fn->list[i]->b);
        bind_name(c, fn->list[i]->name, fn->list[i]);
    }
    find_captures(c, fn->c);
    c->depth--;
    c->n = scope;
    c->block = outer;
}

/* Is this a call like `mutex.lock()`, whose effect ends with the block? */
static bool takes_lock(const Node *n) {
    return n->n == 0 && n->a->kind == N_FIELD &&
           (str_is(n->a->name, "lock") || str_is(n->a->name, "read") || str_is(n->a->name, "write"));
}

static void find_captures(Captures *c, Node *n) {
    if (!n) return;
    int scope = c->n;
    switch (n->kind) {
    case N_NAME: use_name(c, n->name, false); return;
    case N_REF:
        if (n->flags & NF_MUT && n->a->kind == N_NAME) use_name(c, n->a->name, true);
        else find_captures(c, n->a);
        return;
    case N_FN:
        if (!(n->flags & NF_LAMBDA)) { /* a named function may call itself */
            bind_name(c, n->name, n)->open = true;
            captures_of_function(c, n);
            c->v[scope].open = false;
        } else {
            captures_of_function(c, n);
        }
        return;
    case N_LET:
        if (n->a->kind == N_PBIND && n->c->kind == N_FN) { /* closures may call themselves */
            if (n->flags & NF_MUT) n->a->flags |= NF_MUT;
            bind_name(c, n->a->name, n->a)->open = true;
            find_captures(c, n->c);
            c->v[scope].open = false;
            return;
        }
        find_captures(c, n->c);
        bind_pattern(c, n->a, n->flags & NF_MUT);
        return;
    case N_BLOCK: {
        Node *outer = c->block;
        c->block = n;
        for (int i = 0; i < n->n; i++) find_captures(c, n->list[i]);
        c->block = outer;
        break;
    }
    case N_CALL:
        if (c->block && takes_lock(n)) c->block->flags |= NF_LOCKS;
        find_captures(c, n->a);
        for (int i = 0; i < n->n; i++) find_captures(c, n->list[i]);
        return;
    case N_FOR: case N_IFLET: case N_WHILELET:
        find_captures(c, n->b);
        bind_pattern(c, n->a, false);
        find_captures(c, n->c);
        c->n = scope;
        find_captures(c, n->d);
        break;
    case N_MATCH: case N_SELECT:
        find_captures(c, n->a);
        for (int i = 0; i < n->n; i++) {
            Node *arm = n->list[i];
            if (n->kind == N_SELECT) find_captures(c, arm->b);
            bind_pattern(c, arm->a, false);
            if (n->kind == N_MATCH) find_captures(c, arm->b);
            find_captures(c, arm->c);
            c->n = scope;
        }
        break;
    case N_TRY: case N_WITH:
        find_captures(c, n->a);
        if (n->name) bind_name(c, n->name, n);
        find_captures(c, n->b);
        break;
    case N_DEFER: case N_TASK: {
        Node *outer = c->block;
        c->block = n->a;
        c->depth++;
        find_captures(c, n->a);
        c->depth--;
        c->block = outer;
        break;
    }
    case N_CAST: case N_IS: find_captures(c, n->a); break;
    case N_ASSIGN: find_writes(c, n->a); /* fallthrough */
    default:
        find_captures(c, n->a);
        find_captures(c, n->b);
        find_captures(c, n->c);
        for (int i = 0; i < n->n; i++) find_captures(c, n->list[i]);
    }
    c->n = scope;
}

/* ------------------------------------------------------------------ */
/* Names known before the program runs                                 */
/* ------------------------------------------------------------------ */

/* What a name or a path like `Http.StatusCode.OK` stands for. */
typedef struct Static {
    Value v;    /* a function, type, module, variant or known constant */
    Decl *decl; /* or a constant or variable whose value is not known yet */
    Type *via;  /* the type a method was looked up on */
} Static;

static bool is_type_parameter(Fn *f, const Str *name) {
    for (Fn *g = f; g; g = g->outer)
        for (int k = 0; k < 2; k++)
            for (int i = 0; g->generics[k] && i < g->generics[k]->n; i++)
                if (g->generics[k]->list[i]->name == name) return true;
    return false;
}

static bool is_runtime_type(void *arg, Str *name) {
    int i;
    return is_type_parameter(arg, name) || find_var(arg, name, &i) != VAR_NONE;
}

/* `x as T`, where T is a parameter that holds a type: fills in the node of
 * that variable. */
static bool type_variable(Fn *f, const Node *t, Node *var) {
    int i;
    if (t->kind != N_TNAME || t->a || t->n || is_type_parameter(f, t->name)) return false;
    Decl *d = lookup_decl(f->m, t->name);
    if ((d && d->kind == D_TYPE) || find_var(f, t->name, &i) == VAR_NONE) return false;
    *var = (Node){.kind = N_NAME, .pos = t->pos, .end = t->end, .name = t->name};
    return true;
}

static Type *eval_type(Fn *f, Node *t) {
    TypeCtx c = {.m = f->m, .self = f->self, .is_variable = is_runtime_type, .arg = f};
    Type *r = type_eval(&c, t);
    if (c.unknown) {
        Str *s = suggest_name(f->m, c.unknown->name);
        error(f, "E102", c.unknown, s ? str_cstr(str_printf("did you mean `%.*s`?", STRARG(s))) : NULL,
              "unknown type `%.*s`", STRARG(c.unknown->name));
    }
    return r;
}

static bool static_decl(Decl *d, Static *out) {
    *out = (Static){.v = v_unset()};
    if (d->kind == D_LET || (d->kind == D_CONST && d->state != DS_READY)) out->decl = d;
    else out->v = decl_value(d);
    return true;
}

static bool resolve(Fn *f, Node *n, Static *out);

/* Does the node denote a type? Types only known at run time count as `any`. */
static bool as_type(Fn *f, Node *n, Type **out) {
    Static s;
    Type *args[8];
    int i;
    switch (n->kind) {
    case N_NAME: {
        Decl *d = is_type_parameter(f, n->name) ? NULL : lookup_decl(f->m, n->name);
        if (d && d->kind == D_TYPE) {
            *out = decl_value(d).type;
            return true;
        }
        *out = vm.t_any;
        if (is_type_parameter(f, n->name) || find_var(f, n->name, &i) != VAR_NONE) return true;
        break;
    }
    case N_FIELD: case N_CALL: break;
    case N_TRY:
        if (!(n->flags & NF_QMARK) || !as_type(f, n->a, args)) return false;
        *out = type_apply(vm.t_option, 1, args);
        return true;
    case N_BIN:
        if (n->op != TK_BANG || !as_type(f, n->a, args)) return false;
        args[1] = eval_type(f, n->b);
        if (!args[1]) args[1] = vm.t_any;
        *out = type_apply(vm.t_result, 2, args);
        return true;
    case N_LIST:
        if (n->n != 1 || !as_type(f, n->list[0], args)) return false;
        *out = type_apply(vm.types[T_VEC], 1, args);
        return true;
    case N_TUPLE:
        if (n->n > 8) return false;
        for (i = 0; i < n->n; i++)
            if (!as_type(f, n->list[i], &args[i])) return false;
        *out = type_compound(TY_TUPLE, n->n, args);
        return true;
    default: return false;
    }
    if (!resolve(f, n, &s) || s.v.tag != T_TYPE) return false;
    *out = s.v.type;
    return true;
}

static bool resolve_name(Fn *f, const Str *name, Static *out) {
    if (name == vm.s_Self && f->self && f->self->kind != TY_TRAIT) {
        *out = (Static){.v = v_obj(f->self)};
        return true;
    }
    Decl *d = lookup_decl(f->m, name);
    if (d && d->kind == D_VARIANT && d->ambiguous) return false;
    return d && static_decl(d, out);
}

static bool resolve_member(Type *t, const Str *name, Static *out) {
    Type *base = t->kind == TY_APPLIED ? t->base : t;
    for (int i = 0; i < base->nvariants; i++) {
        if (base->variant[i]->name == name) {
            *out = (Static){.v = v_obj(base->variant[i])};
            return true;
        }
    }
    if (base == vm.t_option || base == vm.t_result)
        for (int i = 1; i < 4; i++)
            if (wrapper[i] && wrapper[i]->name == name) return static_decl(wrapper[i], out);
    if (base == vm.t_option && (str_is(name, "None") || str_is(name, "none"))) {
        *out = (Static){.v = v_none()};
        return true;
    }
    Value *v = type_static(base, name);
    if (!v) return false;
    if (v->tag == T_DECL) return static_decl(v->decl, out);
    *out = (Static){.v = *v, .via = t};
    return true;
}

static bool resolve(Fn *f, Node *n, Static *out) {
    int i;
    switch (n->kind) {
    case N_NAME:
        if (find_var(f, n->name, &i) != VAR_NONE || is_type_parameter(f, n->name)) return false;
        return resolve_name(f, n->name, out);
    case N_FIELD:
        if (!resolve(f, n->a, out)) return false;
        if (out->v.tag == T_MODULE) {
            Value *v = symtab_get(&out->v.mod->names, n->name);
            return v && static_decl(v->decl, out);
        }
        return out->v.tag == T_TYPE && resolve_member(out->v.type, n->name, out);
    case N_CALL: {
        Type *args[8];
        if (n->n == 0 || n->n > 8 || !resolve(f, n->a, out) || out->v.tag != T_TYPE) return false;
        for (i = 0; i < n->n; i++)
            if (!as_type(f, n->list[i], &args[i])) return false;
        *out = (Static){.v = v_obj(type_apply(out->v.type, n->n, args))};
        return true;
    }
    default: return false;
    }
}

/* Reports why a name or path means nothing. */
static void unknown_name(Fn *f, Node *n) {
    Static s;
    if (n->kind == N_NAME) {
        if (is_type_parameter(f, n->name)) {
            error(f, "E100", n, "pass the type as an argument: `fn name(T: type, ...)`",
                  "the type parameter `%.*s` is not available as a value", STRARG(n->name));
            return;
        }
        Decl *d = lookup_decl(f->m, n->name);
        if (d && d->kind == D_VARIANT) {
            error(f, "E100", n, "write it with the name of the enum: `Enum.Variant`",
                  "several enums have a variant named `%.*s`", STRARG(n->name));
            return;
        }
        Str *hint = suggest_name(f->m, n->name);
        char help[128];
        if (hint) snprintf(help, sizeof help, "did you mean `%.*s`?", STRARG(hint));
        error(f, "E100", n, hint ? help : NULL, "unknown name `%.*s`", STRARG(n->name));
    } else if (n->kind == N_FIELD && resolve(f, n->a, &s)) {
        if (s.v.tag == T_MODULE)
            error(f, "E100", n, NULL, "module `%.*s` has no member `%.*s`", STRARG(s.v.mod->name), STRARG(n->name));
        else
            error(f, "E104", n, NULL, "type `%.*s` has no member `%.*s`",
                  STRARG(s.v.tag == T_TYPE ? type_display_name(s.v.type) : n->name), STRARG(n->name));
    }
}

static void load_static(Fn *f, const Static *s, int dst) {
    if (s->decl) {
        emit_imm(f, OP_GETG, 0, dst, konst(f, v_obj(s->decl)));
    } else if (s->v.tag == T_VARIANT && !s->v.o->aux) {
        load(f, s->v.var->unit, dst);
    } else {
        load(f, s->v, dst);
    }
}

/* ------------------------------------------------------------------ */
/* Simple expressions                                                  */
/* ------------------------------------------------------------------ */

/* The conversion the type checker asks for at this expression. */
static Coerce hint(Fn *f, const Node *n) {
    const Module *m = f->m;
    int lo = 0, hi = m->nhints;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        const Hint *h = &m->hints[mid];
        if (h->pos < n->pos || (h->pos == n->pos && h->end < n->end)) lo = mid + 1;
        else hi = mid;
    }
    return lo < m->nhints && m->hints[lo].pos == n->pos && m->hints[lo].end == n->end ? m->hints[lo].code : 0;
}

/* Evaluates literals and simple arithmetic on them while compiling. */
static bool constant(Fn *f, Node *n, Value *out) {
    Value a, b;
    switch (n->kind) {
    case N_INT: case N_FLOAT: case N_STR: case N_CHAR: case N_BOOL: {
        *out = n->val;
        if (n->op) out->tag = n->op;
        Coerce c = f->m->nhints ? hint(f, n) : 0;
        return !c || coerce_value(out, c);
    }
    case N_BIN:
        if (!constant(f, n->a, &a) || !constant(f, n->b, &b) || a.tag != T_INT || b.tag != T_INT) return false;
        if (a.i > INT32_MAX || a.i < INT32_MIN || b.i > INT32_MAX || b.i < INT32_MIN) return false;
        if (f->m->nhints && hint(f, n)) return false;
        switch (n->op) {
        case TK_PLUS: *out = v_int(a.i + b.i); return true;
        case TK_MINUS: *out = v_int(a.i - b.i); return true;
        case TK_STAR: *out = v_int(a.i * b.i); return true;
        default: return false;
        }
    case N_NAME: {
        Static s;
        int i;
        if (find_var(f, n->name, &i) != VAR_NONE || (f->m->nhints && hint(f, n))) return false;
        if (!resolve_name(f, n->name, &s) || !(IS_NUM(s.v) || s.v.tag == T_STR || s.v.tag == T_BOOL)) return false;
        *out = s.v;
        return true;
    }
    default: return false;
    }
}

static bool small_int(Fn *f, Node *n, int *out) {
    Value v;
    if (!constant(f, n, &v) || v.tag != T_INT || v.i < -32000 || v.i > 32000) return false;
    *out = (int)v.i;
    return true;
}

/* Could evaluating the node assign to a variable? Only blocks can. */
static bool may_assign(const Node *n) {
    if (!n) return false;
    switch (n->kind) {
    case N_BLOCK: case N_ASSIGN: return true;
    case N_FN: case N_CAST: return n->kind == N_CAST && may_assign(n->a);
    default:
        if (may_assign(n->a) || may_assign(n->b) || may_assign(n->c) || may_assign(n->d)) return true;
        for (int i = 0; i < n->n; i++)
            if (may_assign(n->list[i])) return true;
        return false;
    }
}

/* Returns a register with the value of n: that of the variable, if n is one.
 * `later` is evaluated afterwards, before the register is read. */
static int operand(Fn *f, Node *n, const Node *later) {
    int i;
    if (n->kind == N_NAME && find_var(f, n->name, &i) == VAR_LOCAL) {
        Var *v = &f->vars[i];
        if (!v->cell && !(v->is_mut && may_assign(later)) && !(f->m->nhints && hint(f, n))) return v->reg;
    }
    int r = reg_new(f, 1);
    expr(f, n, r);
    return r;
}

static void name_expr(Fn *f, Node *n, int dst) {
    int i;
    Static s;
    switch (find_var(f, n->name, &i)) {
    case VAR_LOCAL:
        if (f->vars[i].cell) emit(f, OP_GETCELL, 0, dst, f->vars[i].reg, 0);
        else move(f, dst, f->vars[i].reg);
        return;
    case VAR_UP: emit(f, f->ups[i].cell ? OP_GETUPC : OP_GETUP, 0, dst, i, 0); return;
    default: break;
    }
    if (n->name == vm.s_Self && find_var(f, vm.s_self, &i) != VAR_NONE) { /* in a default method */
        Node self = {.kind = N_NAME, .pos = n->pos, .end = n->end, .name = vm.s_self};
        name_expr(f, &self, dst);
        emit(f, OP_TYPEOF, 0, dst, dst, 0);
        return;
    }
    if (!is_type_parameter(f, n->name) && resolve_name(f, n->name, &s)) load_static(f, &s, dst);
    else unknown_name(f, n);
}

static int arithmetic_op(int token) {
    switch (token) {
    case TK_PLUS: case TK_PLUSEQ: return OP_ADD;
    case TK_MINUS: case TK_MINUSEQ: return OP_SUB;
    case TK_STAR: case TK_STAREQ: return OP_MUL;
    case TK_SLASH: case TK_SLASHEQ: return OP_DIV;
    case TK_PERCENT: case TK_PERCENTEQ: return OP_MOD;
    case TK_AMP: case TK_AMPEQ: return OP_BAND;
    case TK_PIPE: case TK_PIPEEQ: return OP_BOR;
    case TK_CARET: case TK_CARETEQ: return OP_BXOR;
    case TK_SHL: case TK_SHLEQ: return OP_SHL;
    case TK_SHR: case TK_SHREQ: return OP_SHR;
    default: return 0;
    }
}

/* R[dst] = R[left] op right */
static void arithmetic(Fn *f, int op, int dst, int left, Node *right, const Node *at) {
    int k;
    uint32_t pos = f->pos;
    if ((op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_DIV || op == OP_MOD) && small_int(f, right, &k)) {
        f->pos = at->pos;
        if (op == OP_ADD) emit(f, OP_ADDI, 0, dst, left, k);
        else if (op == OP_SUB) emit(f, OP_ADDI, 1, dst, left, -k);
        else emit(f, op == OP_MUL ? OP_MULI : op == OP_DIV ? OP_DIVI : OP_MODI, 0, dst, left, k);
    } else {
        int r = operand(f, right, NULL);
        f->pos = at->pos;
        emit(f, op, 0, dst, left, r);
    }
    f->pos = pos;
}

static void binary(Fn *f, Node *n, int dst) {
    Value v;
    if (n->op == TK_BANG) { /* `int!str` */
        Type *t;
        if (as_type(f, n, &t)) load(f, v_obj(t), dst);
        else error(f, "E102", n->a, "write `Ok(...)` for a result, or `not` to negate a condition", "this is not a type");
        return;
    }
    if (constant(f, n, &v)) {
        load(f, v, dst);
        return;
    }
    int left = operand(f, n->a, n->b), op = arithmetic_op(n->op);
    if (op) {
        arithmetic(f, op, dst, left, n->b, n);
        return;
    }
    int right = operand(f, n->b, NULL);
    f->pos = n->pos;
    switch (n->op) {
    case TK_EQ: emit(f, OP_EQ, 0, dst, left, right); break;
    case TK_NE: emit(f, OP_NE, 0, dst, left, right); break;
    case TK_LT: emit(f, OP_LT, 0, dst, left, right); break;
    case TK_LE: emit(f, OP_LE, 0, dst, left, right); break;
    case TK_GT: emit(f, OP_LT, 0, dst, right, left); break;
    default: emit(f, OP_LE, 0, dst, right, left); break;
    }
}

/* Emits a jump that is taken when the condition has the value `sense`. */
static void cond(Fn *f, Node *n, bool sense, Patch *out) {
    int mark = f->nreg;
    uint32_t pos = f->pos;
    f->pos = n->pos;
    switch (n->kind) {
    case N_NOT: cond(f, n->a, !sense, out); break;
    case N_AND: case N_OR:
        if ((n->kind == N_OR) == sense) { /* either side decides */
            cond(f, n->a, sense, out);
            cond(f, n->b, sense, out);
        } else {
            Patch skip = {0};
            cond(f, n->a, !sense, &skip);
            cond(f, n->b, sense, out);
            patch(f, &skip);
        }
        break;
    case N_BOOL:
        if ((n->val.i != 0) == sense) jump(f, out);
        break;
    case N_IS: {
        int r = operand(f, n->a, NULL);
        bool negated = n->flags & NF_NOT;
        if (n->b->kind == N_NONE) {
            patch_add(out, emit_imm(f, sense != negated ? OP_JNONE : OP_JNNONE, 0, r, 0));
            break;
        }
        int t = reg_new(f, 1);
        expr(f, n, t);
        patch_add(out, emit_imm(f, sense ? OP_JT : OP_JF, 0, t, 0));
        break;
    }
    case N_BIN: {
        static const uint8_t jumps[6][2] = {
            /* by operator: jump if true, jump if false */
            {OP_JEQ, OP_JNE},   {OP_JNE, OP_JEQ},   {OP_JLT, OP_JNLT},
            {OP_JLE, OP_JNLE},  {OP_JLT, OP_JNLT},  {OP_JLE, OP_JNLE},
        };
        static const uint8_t immediate[6][2] = {
            {OP_JEQI, OP_JNEI}, {OP_JNEI, OP_JEQI}, {OP_JLTI, OP_JNLTI},
            {OP_JLEI, OP_JNLEI}, {OP_JGTI, OP_JNGTI}, {OP_JGEI, OP_JNGEI},
        };
        int op = n->op - TK_EQ, k;
        if (op < 0 || op > 5) goto other;
        int left = operand(f, n->a, n->b);
        if (small_int(f, n->b, &k)) {
            f->pos = n->pos;
            patch_add(out, emit(f, immediate[op][!sense], 0, left, k, 0));
            break;
        }
        int right = operand(f, n->b, NULL);
        f->pos = n->pos;
        bool swap = n->op == TK_GT || n->op == TK_GE;
        patch_add(out, emit(f, jumps[op][!sense], 0, swap ? right : left, swap ? left : right, 0));
        break;
    }
    default:
    other: {
        int r = operand(f, n, NULL);
        patch_add(out, emit_imm(f, sense ? OP_JT : OP_JF, 0, r, 0));
    }
    }
    f->nreg = mark;
    f->pos = pos;
}

/* A bool computed by jumping. */
static void cond_value(Fn *f, Node *n, int dst) {
    Patch no = {0}, end = {0};
    cond(f, n, false, &no);
    load(f, v_bool(true), dst);
    jump(f, &end);
    patch(f, &no);
    load(f, v_bool(false), dst);
    patch(f, &end);
}

/* Loads consecutive values, `chunk` at a time, into a collection. */
#define CHUNK 64

static void list_expr(Fn *f, Node *n, int dst, Type *elem) {
    int base = reg_new(f, 1 + (n->n < CHUNK ? n->n : CHUNK)), i = 0;
    do {
        int count = 0;
        for (; count < CHUNK && i < n->n; count++, i++) expr_typed(f, n->list[i], base + 1 + count, elem);
        f->pos = n->pos;
        if (i <= CHUNK) emit(f, OP_NEWVEC, 0, n->n > CHUNK ? base : dst, base + 1, count);
        else emit(f, OP_VECPUSH, 0, base, base + 1, count);
    } while (i < n->n);
    if (n->n > CHUNK) move(f, dst, base);
}

static void map_expr(Fn *f, Node *n, int dst, Type *key, Type *val) {
    int base = reg_new(f, 1 + (n->n < CHUNK ? n->n : CHUNK)), i = 0;
    for (; i < CHUNK && i < n->n; i++) expr_typed(f, n->list[i], base + 1 + i, i % 2 ? val : key);
    f->pos = n->pos;
    emit(f, OP_NEWMAP, 0, n->n > CHUNK ? base : dst, base + 1, i / 2);
    for (; i < n->n; i += 2) {
        expr_typed(f, n->list[i], base + 1, key);
        expr_typed(f, n->list[i + 1], base + 2, val);
        emit(f, OP_SETIDX, 0, base, base + 1, base + 2);
    }
    if (n->n > CHUNK) move(f, dst, base);
}

static void tuple_expr(Fn *f, Node *n, int dst, Type *t) {
    if (n->n == 0) {
        load(f, v_void(), dst);
        return;
    }
    int base = reg_new(f, n->n);
    bool typed = t && t->kind == TY_TUPLE && t->nargs == n->n;
    for (int i = 0; i < n->n; i++) expr_typed(f, n->list[i], base + i, typed ? t->args[i] : NULL);
    f->pos = n->pos;
    emit(f, OP_NEWTUP, 0, dst, base, n->n);
}

static void range_expr(Fn *f, Node *n, int dst) {
    int base = reg_new(f, 2);
    int x = (n->flags & NF_INCL ? RANGE_INCL : 0) | (n->a ? 0 : RANGE_NO_START) | (n->b ? 0 : RANGE_NO_END);
    if (n->a) expr(f, n->a, base);
    else load(f, v_int(0), base);
    if (n->b) expr(f, n->b, base + 1);
    else load(f, v_int(0), base + 1);
    f->pos = n->pos;
    emit(f, OP_NEWRANGE, x, dst, base, base + 1);
}

static void index_expr(Fn *f, Node *n, int dst) {
    int base = operand(f, n->a, n->b);
    if (n->b->kind != N_RANGE) {
        int key = operand(f, n->b, NULL);
        f->pos = n->pos;
        emit(f, OP_INDEX, 0, dst, base, key);
        return;
    }
    Node *r = n->b;
    int bounds = reg_new(f, 2);
    if (r->a) expr(f, r->a, bounds);
    else load(f, v_int(0), bounds);
    if (r->b) expr(f, r->b, bounds + 1);
    else load(f, v_int(0), bounds + 1);
    f->pos = n->pos;
    emit(f, OP_SLICE, (r->flags & NF_INCL ? RANGE_INCL : 0) | (r->a ? 0 : RANGE_NO_START) | (r->b ? 0 : RANGE_NO_END),
         dst, base, bounds);
}

static void fstring(Fn *f, Node *n, int dst) {
    if (n->n == 0 || (n->n == 1 && n->list[0]->kind == N_STR)) {
        load(f, n->n ? n->list[0]->val : v_str(vm.empty), dst);
        return;
    }
    int base = reg_new(f, n->n);
    for (int i = 0; i < n->n; i++) {
        Node *part = n->list[i];
        if (part->kind == N_FMT) {
            int spec = reg_new(f, 1);
            expr(f, part->a, base + i);
            expr(f, part->b, spec);
            f->pos = part->pos;
            emit(f, OP_FMT, 0, base + i, base + i, spec);
        } else {
            expr(f, part, base + i);
        }
    }
    f->pos = n->pos;
    emit(f, OP_FSTR, 0, dst, base, n->n);
}

static int find_field(Field *field, int n, const Str *name) {
    for (int i = 0; i < n; i++)
        if (field[i].name == name) return i;
    return -1;
}

static Type *field_type(Value types, int i) { return types.tag == T_TUPLE ? types.tup->v[i].type : NULL; }

/* The variant's name in an error message, such as `Shape.Circle`. */
static const char *variant_label(const Variant *v, char *buf, size_t size) {
    snprintf(buf, size, "%.*s.%.*s", STRARG(v->type->name), STRARG(v->name));
    return buf;
}

/* Evaluates arguments into consecutive registers, one per field. */
static bool fill_fields(Fn *f, Node *n, Field *field, int count, Value types, const char *what, int base) {
    bool given[256] = {0}, ok = true;
    int next = 0;
    for (int i = 0; i < n->n; i++) {
        Node *arg = n->list[i], *value = arg;
        int at = next;
        if (arg->kind == N_NAMED) {
            at = find_field(field, count, arg->name);
            value = arg->a;
            if (at < 0) {
                error(f, "E103", arg, NULL, "%s has no field `%.*s`", what, STRARG(arg->name));
                ok = false;
                continue;
            }
        } else {
            next++;
        }
        if (at >= count || given[at]) {
            if (at < count) error(f, "E111", arg, NULL, "field `%.*s` is given twice", STRARG(field[at].name));
            ok = false;
            continue;
        }
        given[at] = true;
        expr_typed(f, value, base + at, field_type(types, at));
    }
    for (int i = 0; i < count; i++) {
        if (given[i]) continue;
        if (field[i].has_default == DEF_CONST) {
            load(f, field[i].def, base + i);
        } else if (field[i].has_default == DEF_CODE) {
            int r = reg_new(f, 1);
            emit(f, OP_CALLK, 0, base + i, r, konst(f, field[i].def));
        } else {
            ok = false;
        }
    }
    return ok;
}

static void variant_expr(Fn *f, Variant *v, Node *n, int dst) {
    int count = (int)v->h.aux, base = reg_new(f, count > 0 ? count : 1);
    char label[128];
    variant_label(v, label, sizeof label);
    int before = f->m->diags.n;
    Value types = n->kind == N_CALL || n->kind == N_RECORD ? variant_field_types(v) : v_unset();
    if (!fill_fields(f, n, v->field, count, types, label, base) && f->m->diags.n == before)
        error(f, "E111", n, NULL, "`%s` takes %d value%s but %d %s given", label, count, count == 1 ? "" : "s", n->n,
              n->n == 1 ? "was" : "were");
    f->pos = n->pos;
    if (count) emit(f, OP_NEWENUM, 0, dst, base, konst(f, v_obj(v)));
    else load(f, v->unit, dst);
}

static void record_expr(Fn *f, Node *n, int dst) {
    Static s;
    if (!resolve(f, n->a, &s)) {
        if (n->a->kind == N_NAME) error(f, "E102", n->a, NULL, "unknown type `%.*s`", STRARG(n->a->name));
        else unknown_name(f, n->a);
        return;
    }
    if (s.v.tag == T_VARIANT) {
        variant_expr(f, s.v.var, n, dst);
        return;
    }
    Type *t = s.v.tag == T_TYPE ? s.v.type->base : NULL;
    if (!t || t->kind != TY_STRUCT) {
        error(f, "E102", n->a, NULL, "`%.*s` is not a struct", (int)(n->a->end - n->a->pos), f->m->src->text + n->a->pos);
        return;
    }
    int base = reg_new(f, t->nfields > 0 ? t->nfields : 1), before = f->m->diags.n;
    char label[128];
    snprintf(label, sizeof label, "struct `%.*s`", STRARG(t->name));
    if (!fill_fields(f, n, t->field, t->nfields, type_field_types(t), label, base) && f->m->diags.n == before) {
        for (int i = 0; i < t->nfields; i++) {
            bool given = t->field[i].has_default != DEF_NONE;
            for (int j = 0; j < n->n; j++) given |= n->list[j]->name == t->field[i].name;
            if (!given) error(f, "E111", n, NULL, "missing field `%.*s` of %s", STRARG(t->field[i].name), label);
        }
    }
    f->pos = n->pos;
    emit(f, OP_NEWSTRUCT, 0, dst, base, konst(f, v_obj(t)));
}

/* ------------------------------------------------------------------ */
/* Calls                                                               */
/* ------------------------------------------------------------------ */

/* The declared type of a parameter, if it can influence how an argument is
 * compiled: that is only the case for literals of collections. */
static Type *param_type(Fn *f, Proto *p, int i, const Node *arg) {
    if (arg->kind != N_LIST && arg->kind != N_TUPLE && arg->kind != N_MAP && arg->kind != N_REPEAT) return NULL;
    i -= p->takes_type;
    if (!p->node || p->node->kind != N_FN || i < 0 || i >= p->node->n || !p->node->list[i]->a) return NULL;
    (void)f;
    TypeCtx c = {.m = p->module, .generics = {p->node->a, p->generics}, .self = p->owner};
    return type_eval(&c, p->node->list[i]->a);
}

static int wrapper_layer(Value fn) {
    for (int i = 1; i < 4; i++)
        if (wrapper[i] && fn.tag == T_FN && wrapper[i]->value.fn == fn.fn) return i;
    return 0;
}

/* The position to show for a call: the method name in a chain of calls. */
static uint32_t call_pos(const Node *n) {
    const Node *callee = n->a;
    if (callee->kind == N_FIELD || callee->kind == N_OPTFIELD) return callee->end - (uint32_t)SLEN(callee->name);
    return n->pos;
}

static void call_known(Fn *f, Node *n, Closure *fn, Type *via, int dst) {
    Proto *p = fn->p;
    int first = p->takes_type, count = p->nparams, slots = n->n + first;
    if (slots < count) slots = count;
    int base = reg_new(f, 1 + slots), next = first, highest = first;
    bool given[256] = {0};
    if (n->n > 250) {
        error(f, "E800", n, "put the values into a list", "a call can have at most 250 arguments");
        return;
    }
    if (first) load(f, v_obj(via ? via : p->owner), base + 1);
    for (int i = 0; i < n->n; i++) {
        Node *arg = n->list[i], *value = arg;
        int at = next;
        if (arg->kind == N_NAMED) {
            value = arg->a;
            for (at = first; at < count; at++)
                if (p->params[at] == arg->name) break;
            if (at == count || (p->variadic && at == count - 1)) {
                error(f, "E111", arg, NULL, "`%.*s` has no parameter named `%.*s`", STRARG(p->name), STRARG(arg->name));
                continue;
            }
            if (given[at]) {
                error(f, "E111", arg, NULL, "parameter `%.*s` is given twice", STRARG(arg->name));
                continue;
            }
        } else {
            next++;
            if (at >= count && !p->variadic) {
                error(f, "E111", n, NULL, "`%.*s` takes %d argument%s but %d were given", STRARG(p->name), count - first,
                      count - first == 1 ? "" : "s", n->n);
                return;
            }
        }
        if (at < 256) given[at] = true;
        if (at + 1 > highest) highest = at + 1;
        expr_typed(f, value, base + 1 + at, param_type(f, p, at, value));
    }
    for (int i = first; i < highest; i++) {
        if (given[i] || i >= count) continue;
        if (i < p->nreq) {
            error(f, "E111", n, NULL, "missing argument `%.*s` of `%.*s`", STRARG(p->params[i]), STRARG(p->name));
            return;
        }
        load(f, v_unset(), base + 1 + i);
    }
    if (highest < p->nreq) {
        error(f, "E111", n, NULL, "missing argument `%.*s` of `%.*s`", STRARG(p->params[highest]), STRARG(p->name));
        return;
    }
    f->pos = call_pos(n);
    emit(f, OP_CALLK, highest, dst, base, konst(f, v_obj(fn)));
}

/* Evaluates arguments for a callee that is only known at run time. Returns the
 * constant with their names, or -1 when they are all positional. */
static int plain_args(Fn *f, Node *n, int base) {
    bool named = false;
    if (n->n > 250) error(f, "E800", n, "put the values into a list", "a call can have at most 250 arguments");
    for (int i = 0; i < n->n && i < 250; i++) {
        Node *arg = n->list[i];
        named |= arg->kind == N_NAMED;
        expr(f, arg->kind == N_NAMED ? arg->a : arg, base + i);
    }
    if (!named) return -1;
    Tuple *names = tuple_new(n->n);
    for (int i = 0; i < n->n; i++) names->v[i] = n->list[i]->kind == N_NAMED ? v_str(n->list[i]->name) : v_void();
    return konst(f, v_obj(names));
}

static void method_call(Fn *f, Node *n, int recv, Str *name, int dst) {
    int base = reg_new(f, 2 + n->n);
    if (recv >= 0) move(f, base + 1, recv);
    else expr(f, n->a->a, base + 1);
    int names = plain_args(f, n, base + 2);
    f->pos = call_pos(n);
    emit(f, names < 0 ? OP_INVOKE : OP_INVOKEN, n->n + 1, dst, base, cache(f, name));
    if (names >= 0) emit_imm(f, OP_NOP, 0, 0, names);
}

static void call_expr(Fn *f, Node *n, int dst) {
    Node *callee = n->a;
    Static s;
    bool known = resolve(f, callee, &s);
    if (known && !s.decl) {
        int layer = wrapper_layer(s.v);
        if (layer && n->n <= 1 && (n->n == 0 || n->list[0]->kind != N_NAMED)) {
            int r = dst;
            if (n->n) r = operand(f, n->list[0], NULL);
            else load(f, v_void(), dst);
            f->pos = n->pos;
            emit(f, OP_WRAP, layer, dst, r, 0);
            return;
        }
        if (s.v.tag == T_FN) {
            call_known(f, n, s.v.fn, s.via, dst);
            return;
        }
        if (s.v.tag == T_VARIANT && s.v.o->aux) {
            variant_expr(f, s.v.var, n, dst);
            return;
        }
        Static applied;
        if (s.v.tag == T_TYPE && resolve(f, n, &applied)) {
            load_static(f, &applied, dst);
            return;
        }
        if (s.v.tag == T_TYPE || s.v.tag == T_MODULE || s.v.tag == T_VARIANT) {
            const char *help = s.v.tag == T_TYPE && s.v.type->kind == TY_STRUCT ? "create a value with braces: `Name{ field: value }`" : NULL;
            error(f, "E110", callee, help, "`%.*s` is not a function", (int)(callee->end - callee->pos),
                  f->m->src->text + callee->pos);
            return;
        }
    }
    if (callee->kind == N_FIELD && !(callee->flags & NF_PAREN) && !known) {
        Static owner;
        if (resolve(f, callee->a, &owner) && (owner.v.tag == T_MODULE ||
            (owner.v.tag == T_TYPE && !type_method(vm.types[T_TYPE], callee->name)))) {
            unknown_name(f, callee);
            return;
        }
        method_call(f, n, -1, callee->name, dst);
        return;
    }
    if (callee->kind == N_OPTFIELD && !(callee->flags & NF_PAREN)) {
        Patch none = {0}, end = {0};
        int r = reg_new(f, 1);
        expr(f, callee->a, r);
        patch_add(&none, emit_imm(f, OP_JNONE, 0, r, 0));
        emit(f, OP_UNWRAP, 0, r, r, 0);
        method_call(f, n, r, callee->name, r);
        emit(f, OP_OPTIONAL, 0, dst, r, 0);
        jump(f, &end);
        patch(f, &none);
        load(f, v_none(), dst);
        patch(f, &end);
        return;
    }
    int base = reg_new(f, 1 + n->n);
    expr(f, callee, base);
    int names = plain_args(f, n, base + 1);
    f->pos = n->pos;
    if (names < 0) emit(f, OP_CALL, n->n, dst, base, 0);
    else emit(f, OP_CALLN, n->n, dst, base, names);
}

static void field_expr(Fn *f, Node *n, int dst) {
    Static s;
    if (resolve(f, n, &s)) {
        load_static(f, &s, dst);
        return;
    }
    if (resolve(f, n->a, &s) && (s.v.tag == T_MODULE || (s.v.tag == T_TYPE && !type_method(vm.types[T_TYPE], n->name)))) {
        unknown_name(f, n);
        return;
    }
    int r = operand(f, n->a, NULL);
    f->pos = n->end - (uint32_t)SLEN(n->name);
    emit(f, OP_GETF, 0, dst, r, cache(f, n->name));
}

static void optional_field(Fn *f, Node *n, int dst) {
    Patch none = {0}, end = {0};
    int r = reg_new(f, 1);
    expr(f, n->a, r);
    patch_add(&none, emit_imm(f, OP_JNONE, 0, r, 0));
    emit(f, OP_UNWRAP, 0, r, r, 0);
    emit(f, OP_GETF, 0, r, r, cache(f, n->name));
    emit(f, OP_OPTIONAL, 0, dst, r, 0);
    jump(f, &end);
    patch(f, &none);
    load(f, v_none(), dst);
    patch(f, &end);
}

static void reference(Fn *f, Node *n, int dst) {
    Node *t = n->a;
    Static s;
    int i;
    if (!(n->flags & NF_MUT)) {
        expr(f, t, dst);
        return;
    }
    if (t->kind == N_NAME) {
        switch (find_var(f, t->name, &i)) {
        case VAR_LOCAL:
            if (f->vars[i].cell) emit(f, OP_MKREF, 0, dst, f->vars[i].reg, 0);
            else move(f, dst, f->vars[i].reg);
            return;
        case VAR_UP:
            emit(f, f->ups[i].cell ? OP_MKREFU : OP_GETUP, 0, dst, i, 0);
            return;
        default: break;
        }
    } else if (t->kind == N_INDEX && t->b->kind != N_RANGE) {
        int base = operand(f, t->a, t->b), key = operand(f, t->b, NULL);
        emit(f, OP_MKREFI, 0, dst, base, key);
        return;
    } else if (t->kind == N_FIELD && !resolve(f, t, &s)) {
        int base = operand(f, t->a, NULL);
        emit(f, OP_MKREFF, 0, dst, base, cache(f, t->name));
        return;
    }
    if ((t->kind == N_NAME ? resolve_name(f, t->name, &s) : t->kind == N_FIELD) && s.decl && s.decl->kind == D_LET &&
        s.decl->is_mut)
        emit_imm(f, OP_MKREFG, 0, dst, konst(f, v_obj(s.decl)));
    else
        expr(f, t, dst);
}

/* ------------------------------------------------------------------ */
/* Control flow                                                        */
/* ------------------------------------------------------------------ */

/* Runs what is due when control leaves blocks: deferred calls, waiting for
 * task groups. The bookkeeping stays, since this may be one of several exits. */
static void run_cleanups(Fn *f, int down_to) {
    for (int i = f->ncleanups - 1; i >= down_to; i--) {
        if (f->cleanups[i] == CLEAN_DEFER) emit(f, OP_RUNDEFER, 0, 0, 0, 0);
        else emit(f, OP_GROUP, 1, 0, 0, 0);
    }
}

static void push_cleanup(Fn *f, int kind, const Node *at) {
    if (f->ncleanups == MAX_CLEANUPS) error(f, "E800", at, NULL, "too many nested `defer` and `with`");
    else f->cleanups[f->ncleanups++] = (uint8_t)kind;
}

typedef struct Scope {
    int vars, regs, cleanups;
} Scope;

static Scope scope_enter(Fn *f) { return (Scope){f->nvars, f->nreg, f->ncleanups}; }

static void scope_leave(Fn *f, Scope s) {
    run_cleanups(f, s.cleanups);
    f->nvars = s.vars;
    f->nreg = s.regs;
    f->ncleanups = s.cleanups;
}

static bool has_value(const Node *n);

/* Locks that a block takes are released at its end. */
static void begin_locks(Fn *f, Node *n) {
    if (!(n->flags & NF_LOCKS)) return;
    emit(f, OP_DEFER, 1, 0, 0, 0);
    push_cleanup(f, CLEAN_DEFER, n);
}

static bool has_value(const Node *n) {
    switch (n->kind) {
    case N_LET: case N_ASSIGN: case N_FOR: case N_WHILE: case N_WHILELET: case N_LOOP: case N_GROUP: case N_WITH:
    case N_DEFER: case N_RETURN: case N_BREAK: case N_CONTINUE: case N_ERROR: return false;
    case N_FN: return n->flags & NF_LAMBDA;
    default: return true;
    }
}

/* Counts how often a statement runs, for `axc test --coverage`. */
static void cover(Fn *f, const Node *n) {
    Module *m = f->m;
    if (!vm.coverage || m->is_std || n->kind == N_ERROR) return;
    int line, col;
    source_pos(m->src, n->pos, &line, &col);
    if ((m->ncover & (m->ncover - 1)) == 0) m->cover = xrealloc(m->cover, (size_t)(m->ncover ? m->ncover * 2 : 1) * sizeof *m->cover);
    m->cover[m->ncover][0] = line;
    m->cover[m->ncover][1] = 0;
    f->pos = n->pos;
    emit_imm(f, OP_COVER, 0, 0, m->ncover++);
}

/* A block, or the single statement that stands in for one. */
static void block(Fn *f, Node *n, int dst) {
    Scope s = scope_enter(f);
    begin_locks(f, n);
    if (n->kind != N_BLOCK) {
        cover(f, n);
        if (dst >= 0 && has_value(n)) expr(f, n, dst);
        else stmt(f, n);
        if (dst >= 0 && !has_value(n) && n->kind != N_RETURN && n->kind != N_BREAK && n->kind != N_CONTINUE) load(f, v_void(), dst);
    } else {
        for (int i = 0; i < n->n; i++) {
            Node *st = n->list[i];
            cover(f, st);
            if (dst >= 0 && i == n->n - 1 && has_value(st)) expr(f, st, dst);
            else stmt(f, st);
        }
        Node *last = n->n ? n->list[n->n - 1] : NULL;
        if (dst >= 0 && (!last || !has_value(last))) load(f, v_void(), dst);
    }
    scope_leave(f, s);
}

static void return_value(Fn *f, int r, bool converted) {
    run_cleanups(f, 0);
    if (f->ret && !converted) emit_imm(f, OP_RETC, 0, r, (int32_t)f->ret);
    else emit(f, OP_RET, 0, r, 0, 0);
}

static void return_expr(Fn *f, Node *n) {
    int r;
    bool converted = false;
    if (!n->a) {
        r = reg_new(f, 1);
        load(f, v_void(), r);
    } else {
        Value v;
        if (f->ret && constant(f, n->a, &v)) {
            r = reg_new(f, 1);
            converted = coerce_value(&v, f->ret);
            load(f, v, r);
        } else if (f->ret_type && (n->a->kind == N_LIST || n->a->kind == N_MAP || n->a->kind == N_TUPLE)) {
            r = reg_new(f, 1);
            expr_typed(f, n->a, r, f->ret_type);
        } else {
            r = operand(f, n->a, NULL);
        }
    }
    f->pos = n->pos;
    return_value(f, r, converted);
}

static void loop_control(Fn *f, Node *n) {
    if (!f->loop) {
        error(f, "E125", n, NULL, "`%s` outside of a loop", n->kind == N_BREAK ? "break" : "continue");
        return;
    }
    run_cleanups(f, f->loop->cleanups);
    jump(f, n->kind == N_BREAK ? &f->loop->breaks : &f->loop->continues);
}

static void if_expr(Fn *f, Node *n, int dst) {
    Patch no = {0}, end = {0};
    cond(f, n->a, false, &no);
    int start = f->p->ncode;
    block(f, n->b, dst);
    if (n->c || dst >= 0) {
        if (falls_through(f, start)) jump(f, &end);
        patch(f, &no);
        if (n->c) block(f, n->c, dst);
        else load(f, v_void(), dst);
    }
    patch(f, &no);
    patch(f, &end);
}

static void iflet_expr(Fn *f, Node *n, int dst) {
    Patch no = {0}, end = {0};
    Scope s = scope_enter(f);
    int r = operand(f, n->b, NULL);
    pattern(f, n->a, r, false, &no);
    int start = f->p->ncode;
    block(f, n->c, dst);
    scope_leave(f, s);
    if (n->d || dst >= 0) {
        if (falls_through(f, start)) jump(f, &end);
        patch(f, &no);
        if (n->d) block(f, n->d, dst);
        else load(f, v_void(), dst);
    }
    patch(f, &no);
    patch(f, &end);
}

/* The type that failures are converted to, if the declared result asks for
 * one: an enum of errors, or str. */
static Type *error_type(Fn *f) {
    Type *t = f->ret_type;
    if (!t || t->base != vm.t_result || t->nargs < 2) return NULL;
    Type *e = t->args[1]->base;
    return e && (e->kind == TY_ENUM || e == vm.types[T_STR]) ? e : NULL;
}

static void try_expr(Fn *f, Node *n, int dst) {
    Patch fail = {0}, end = {0};
    if (dst < 0) dst = reg_new(f, 1);
    int r = operand(f, n->a, NULL);
    f->pos = n->pos;
    if (!n->b) {
        Type *e = error_type(f);
        int k = e ? konst(f, v_obj(e)) : 0;
        if (f->ncleanups == 0) {
            emit(f, OP_TRYRET, e != NULL, dst, r, k);
            return;
        }
        patch_add(&fail, emit(f, OP_TRY, 0, dst, r, 0));
        jump(f, &end);
        patch(f, &fail);
        run_cleanups(f, 0);
        emit(f, OP_RETERR, e != NULL, r, k, 0);
        patch(f, &end);
        return;
    }
    patch_add(&fail, emit(f, OP_TRY, 0, dst, r, 0));
    jump(f, &end);
    patch(f, &fail);
    Scope s = scope_enter(f);
    if (n->name) {
        int e = reg_new(f, 1);
        emit(f, OP_ERRVAL, 0, e, r, 0);
        declare(f, n->name, e, false, false);
    }
    block(f, n->b, dst);
    scope_leave(f, s);
    patch(f, &end);
}

static void loop_end(Fn *f, Loop *loop, int top) {
    patch(f, &loop->continues);
    set_target(f, emit_imm(f, OP_LOOP, 0, 0, 0), top);
    patch(f, &loop->breaks);
    f->loop = loop->outer;
}

static void while_stmt(Fn *f, Node *n) {
    Loop loop = {.outer = f->loop, .cleanups = f->ncleanups};
    f->loop = &loop;
    int top = f->p->ncode;
    if (n->kind == N_WHILE) {
        cond(f, n->a, false, &loop.breaks);
        block(f, n->b, -1);
    } else if (n->kind == N_WHILELET) {
        Scope s = scope_enter(f);
        int r = operand(f, n->b, NULL);
        pattern(f, n->a, r, false, &loop.breaks);
        block(f, n->c, -1);
        scope_leave(f, s);
    } else {
        block(f, n->a, -1);
    }
    loop_end(f, &loop, top);
}

static void for_stmt(Fn *f, Node *n) {
    Scope s = scope_enter(f);
    Loop loop = {.outer = f->loop, .cleanups = f->ncleanups};
    Node *it = n->b, *pat = n->a;
    if (it->kind == N_RANGE && it->a) { /* count without creating a range */
        int r = reg_new(f, 3);
        expr(f, it->a, r);
        if (it->b) expr(f, it->b, r + 1);
        else load(f, v_int(INT64_MAX), r + 1);
        f->pos = n->pos;
        int prep = emit_imm(f, OP_FORPREP, it->flags & NF_INCL || !it->b, r, 0), top = f->p->ncode;
        f->loop = &loop;
        Patch fail = {0};
        pattern(f, pat, r + 2, true, &fail);
        patch_move(&fail, &loop.continues);
        block(f, n->c, -1);
        patch(f, &loop.continues);
        f->pos = n->pos;
        set_target(f, emit_imm(f, OP_FORLOOP, 0, r, 0), top);
        set_target(f, prep, f->p->ncode);
    } else {
        bool pair = pat->kind == N_PTUPLE && pat->n == 2;
        int state = reg_new(f, 3), value = reg_new(f, pair ? 2 : 1);
        expr(f, it, state);
        f->pos = n->pos;
        emit(f, OP_ITER, 0, state, 0, 0);
        Patch start = {0}, fail = {0};
        jump(f, &start);
        int top = f->p->ncode;
        f->loop = &loop;
        if (pair) {
            pattern(f, pat->list[0], value, true, &fail);
            pattern(f, pat->list[1], value + 1, true, &fail);
        } else {
            pattern(f, pat, value, true, &fail);
        }
        patch_move(&fail, &loop.continues);
        block(f, n->c, -1);
        patch(f, &loop.continues);
        patch(f, &start);
        f->pos = n->pos;
        set_target(f, emit(f, OP_NEXT, pair, state, value, 0), top);
        set_target(f, emit(f, OP_NEXTR, pair, state, value, 0), top);
    }
    patch(f, &loop.breaks);
    f->loop = loop.outer;
    scope_leave(f, s);
}

/* ------------------------------------------------------------------ */
/* Patterns                                                            */
/* ------------------------------------------------------------------ */

/* What the path in a pattern like `Some(x)` or `Color.Red` refers to. */
enum { PAT_NONE, PAT_SOME, PAT_OK, PAT_ERR, PAT_VARIANT, PAT_NAME, PAT_EITHER, PAT_CONST, PAT_STRUCT, PAT_BAD };

/* In patterns, the variants of enums win over the names of the library. */
static Decl *pattern_decl(Fn *f, const Str *name) {
    Value *v = symtab_get(&f->m->names, name);
    return v && v->decl->kind == D_VARIANT ? v->decl : lookup_decl(f->m, name);
}

static int pattern_target(Fn *f, Node *path, Static *s) {
    *s = (Static){.v = v_unset()};
    if (path->kind == N_NAME) {
        if (f->m->nhints && hint(f, path)) return PAT_NAME; /* a variant of the type that is matched */
        Decl *d = pattern_decl(f, path->name);
        for (int i = 1; i < 4 && d && d->kind == D_VARIANT; i++)
            if (wrapper[i]->name == path->name) return PAT_EITHER; /* an enum has a variant `Ok`, too */
        if (path->name == vm.s_Self && f->self) *s = (Static){.v = v_obj(f->self)};
        else if (!d || (d->kind == D_VARIANT && d->ambiguous)) return PAT_NAME; /* compare by name */
        else static_decl(d, s);
    } else if (!resolve(f, path, s)) {
        unknown_name(f, path);
        return PAT_BAD;
    }
    if (s->decl) return PAT_CONST;
    int layer = wrapper_layer(s->v);
    if (layer) return PAT_NONE + layer;
    if (s->v.tag == T_VARIANT) return PAT_VARIANT;
    if (s->v.tag == T_TYPE) return PAT_STRUCT;
    return s->v.tag == T_NONE ? PAT_NONE : PAT_CONST;
}

static void bind(Fn *f, Node *decl, int reg, bool owned) {
    for (int i = f->alternative; i < f->nvars; i++) {
        if (f->vars[i].name == decl->name) { /* bound by an earlier alternative */
            if (f->vars[i].cell) emit(f, OP_SETCELL, 0, f->vars[i].reg, reg, 0);
            else move(f, f->vars[i].reg, reg);
            return;
        }
    }
    int r = reg;
    if (!owned) {
        r = reg_new(f, 1);
        move(f, r, reg);
    }
    declare(f, decl->name, r, decl->flags & NF_MUT, decl->flags & NF_CELL);
}

/* Matches a part of a value that `op` extracts. */
static void part(Fn *f, Node *pat, int op, int x, int reg, int index, Patch *fail) {
    if (pat->kind == N_PWILD) return;
    int r = reg_new(f, 1);
    emit(f, op, x, r, reg, index);
    pattern(f, pat, r, true, fail);
}

static void payload(Fn *f, Node *pat, Variant *v, int reg, Patch *fail) {
    bool rest = false;
    int count = v ? (int)v->h.aux : -1, positional = 0;
    for (int i = 0; i < pat->n; i++) {
        Node *sub = pat->list[i];
        if (sub->kind == N_PREST) {
            rest = true;
        } else if (sub->kind == N_NAMED) {
            rest = true;
            int at = v ? find_field(v->field, count, sub->name) : -1;
            if (v && at < 0) error(f, "E103", sub, NULL, "variant `%.*s` has no field `%.*s`", STRARG(v->name), STRARG(sub->name));
            else if (v) part(f, sub->a, OP_ENUMGET, 0, reg, at, fail);
            else part(f, sub->a, OP_ENUMNAMED, 0, reg, konst(f, v_str(sub->name)), fail);
        } else {
            part(f, sub, OP_ENUMGET, 0, reg, positional++, fail);
        }
    }
    if (v && !rest && pat->n && positional != count)
        error(f, "E111", pat, NULL, "variant `%.*s` has %d value%s but the pattern has %d", STRARG(v->name), count,
              count == 1 ? "" : "s", positional);
}

static void compare(Fn *f, Node *literal, int reg, int op, int op_imm, bool swap, Patch *fail) {
    int k;
    if (small_int(f, literal, &k)) {
        patch_add(fail, emit(f, op_imm, 0, reg, k, 0));
        return;
    }
    int r = reg_new(f, 1);
    expr(f, literal, r);
    patch_add(fail, emit(f, op, 0, swap ? r : reg, swap ? reg : r, 0));
}

/* Jumps to `fail` unless the value in `reg` matches; binds variables. When the
 * register is `owned`, nothing else changes it and variables can stay there. */
static void pattern(Fn *f, Node *pat, int reg, bool owned, Patch *fail) {
    f->pos = pat->pos;
    switch (pat->kind) {
    case N_PWILD: case N_PREST: case N_ERROR: return;
    case N_PBIND:
        if (pat->a) {
            Type *t = eval_type(f, pat->a);
            if (t) patch_add(fail, emit(f, OP_JTYPE, 0, reg, konst(f, v_obj(t)), 0));
        }
        bind(f, pat, reg, owned);
        return;
    case N_PLIT:
        if (pat->a->kind == N_NONE) patch_add(fail, emit_imm(f, OP_JNNONE, 0, reg, 0));
        else if (pat->a->kind == N_BOOL) patch_add(fail, emit_imm(f, pat->a->val.i ? OP_JF : OP_JT, 1, reg, 0));
        else compare(f, pat->a, reg, OP_JNE, OP_JNEI, false, fail);
        return;
    case N_PRANGE:
        if (pat->a) compare(f, pat->a, reg, OP_JNLE, OP_JNGEI, true, fail);
        if (pat->b && pat->flags & NF_INCL) compare(f, pat->b, reg, OP_JNLE, OP_JNLEI, false, fail);
        else if (pat->b) compare(f, pat->b, reg, OP_JNLT, OP_JNLTI, false, fail);
        return;
    case N_PVARIANT: case N_PSTRUCT: {
        Static s;
        int kind = pattern_target(f, pat->a, &s);
        switch (kind) {
        case PAT_NONE: patch_add(fail, emit_imm(f, OP_JNNONE, 0, reg, 0)); return;
        case PAT_SOME: case PAT_OK: case PAT_ERR:
            patch_add(fail, emit_imm(f, OP_JLAYER, kind, reg, 0));
            if (pat->n > 1) error(f, "E111", pat, NULL, "`%.*s` holds a single value", STRARG(wrapper[kind]->name));
            else if (pat->n) part(f, pat->list[0], OP_UNWRAP, 0, reg, 0, fail);
            return;
        case PAT_VARIANT:
            patch_add(fail, emit(f, OP_JVARIANT, 0, reg, konst(f, s.v), 0));
            payload(f, pat, s.v.var, reg, fail);
            return;
        case PAT_NAME: case PAT_EITHER: {
            Str *name = pat->a->name;
            patch_add(fail, emit(f, OP_JVARIANT, kind == PAT_NAME ? 1 : 2, reg, konst(f, v_str(name)), 0));
            payload(f, pat, NULL, reg, fail);
            return;
        }
        case PAT_CONST: {
            int r = reg_new(f, 1);
            load_static(f, &s, r);
            patch_add(fail, emit(f, OP_JNE, 0, reg, r, 0));
            return;
        }
        case PAT_STRUCT: {
            Type *t = s.v.type->base;
            patch_add(fail, emit(f, OP_JTYPE, 0, reg, konst(f, v_obj(t)), 0));
            for (int i = 0; i < pat->n; i++) {
                Node *sub = pat->list[i];
                if (sub->kind == N_PREST) continue;
                if (sub->kind != N_NAMED)
                    error(f, "E111", sub, NULL, "the fields of `%.*s` are matched by name: `%.*s{ field: ... }`", STRARG(t->name), STRARG(t->name));
                else if (t->kind == TY_STRUCT && find_field(t->field, t->nfields, sub->name) < 0)
                    error(f, "E103", sub, NULL, "struct `%.*s` has no field `%.*s`", STRARG(t->name), STRARG(sub->name));
                else
                    part(f, sub->a, OP_GETF, 0, reg, cache(f, sub->name), fail);
            }
            return;
        }
        default: return;
        }
    }
    case N_PTUPLE:
        if (pat->n == 0) return; /* `()` */
        patch_add(fail, emit(f, OP_JTUP, 0, reg, pat->n, 0));
        for (int i = 0; i < pat->n; i++) part(f, pat->list[i], OP_TUPGET, 0, reg, i, fail);
        return;
    case N_PVEC: {
        int rest = -1;
        for (int i = 0; i < pat->n; i++)
            if (pat->list[i]->kind == N_PREST) rest = i;
        patch_add(fail, emit(f, OP_JVEC, rest >= 0, reg, rest >= 0 ? pat->n - 1 : pat->n, 0));
        for (int i = 0; i < pat->n; i++) {
            Node *sub = pat->list[i];
            if (i == rest) {
                if (!sub->name) continue;
                int r = reg_new(f, 1);
                emit(f, OP_VECREST, pat->n - 1 - i, r, reg, i);
                bind(f, sub, r, true);
            } else if (rest >= 0 && i > rest) {
                part(f, sub, OP_VECEND, 0, reg, pat->n - i, fail);
            } else if (sub->kind != N_PWILD) {
                int r = reg_new(f, 1);
                load(f, v_int(i), r);
                emit(f, OP_INDEX, 0, r, reg, r);
                pattern(f, sub, r, true, fail);
            }
        }
        return;
    }
    case N_POR: {
        Patch ok = {0};
        int outer = f->alternative, start = f->nvars;
        for (int i = 0; i < pat->n; i++) {
            Patch next = {0};
            f->alternative = i ? start : INT32_MAX;
            pattern(f, pat->list[i], reg, false, &next);
            if (i < pat->n - 1) {
                jump(f, &ok);
                patch(f, &next);
            } else {
                patch_move(&next, fail);
            }
        }
        f->alternative = outer;
        patch(f, &ok);
        return;
    }
    default: error(f, "E050", pat, NULL, "this is not a pattern"); return;
    }
}

/* ------------------------------------------------------------------ */
/* match                                                               */
/* ------------------------------------------------------------------ */

/* With many arms, OP_SWITCH skips those that cannot match. Its table is a
 * tuple (enum type, default, target of variant 0, target of variant 1, ...),
 * or a map from literals to targets with the default under the key void. The
 * arms still test for themselves, so guards and payloads need no special care. */
typedef struct Table {
    Type *type;    /* when matching on the variants of an enum */
    Tuple *by_variant;
    Map *by_value;
    int fallback;
} Table;

static bool table_key(Fn *f, Node *pat, Table *t, int *keys) {
    switch (pat->kind) {
    case N_PWILD: return true;
    case N_PBIND: return !pat->a;
    case N_PLIT:
        if (t->type || pat->a->kind == N_NONE || pat->a->kind == N_FLOAT) return false;
        ++*keys;
        return true;
    case N_PVARIANT: case N_PSTRUCT: {
        Static s;
        if (pat->a->kind == N_NAME ? pattern_target(f, pat->a, &s) != PAT_VARIANT : !resolve(f, pat->a, &s)) return false;
        if (s.v.tag != T_VARIANT || (t->type && t->type != s.v.var->type) || (*keys && !t->type)) return false;
        t->type = s.v.var->type;
        ++*keys;
        return true;
    }
    case N_POR:
        for (int i = 0; i < pat->n; i++)
            if (!table_key(f, pat->list[i], t, keys)) return false;
        return true;
    default: return false;
    }
}

static void table_fill(Fn *f, Node *pat, Table *t, int target) {
    switch (pat->kind) {
    case N_PWILD: case N_PBIND:
        if (t->fallback < 0) t->fallback = target;
        return;
    case N_POR:
        for (int i = 0; i < pat->n; i++) table_fill(f, pat->list[i], t, target);
        return;
    case N_PLIT: {
        Value key;
        if (t->fallback < 0 && constant(f, pat->a, &key) && !map_find(t->by_value, key)) map_set(t->by_value, key, v_int(target));
        return;
    }
    default: {
        Static s;
        if (pattern_target(f, pat->a, &s) != PAT_VARIANT) return;
        Value *slot = &t->by_variant->v[2 + s.v.var->index];
        if (t->fallback < 0 && slot->tag == T_UNSET) *slot = v_int(target);
    }
    }
}

static bool irrefutable(const Node *pat) { return pat->kind == N_PWILD || (pat->kind == N_PBIND && !pat->a); }

/* Matching on `(a, b)` tests the parts directly and builds no tuple. */
static bool splits(const Node *subject, const Node *pat) {
    if (pat->kind == N_PWILD) return true;
    if (pat->kind == N_PTUPLE) return pat->n == subject->n;
    if (pat->kind != N_POR) return false;
    for (int i = 0; i < pat->n; i++)
        if (!splits(subject, pat->list[i]) || pat->list[i]->kind == N_POR) return false;
    return true;
}

static void split_pattern(Fn *f, Node *pat, int reg, Patch *fail) {
    if (pat->kind == N_PTUPLE) {
        for (int i = 0; i < pat->n; i++) pattern(f, pat->list[i], reg + i, false, fail);
    } else if (pat->kind == N_POR) {
        Patch ok = {0};
        int outer = f->alternative, start = f->nvars;
        for (int i = 0; i < pat->n; i++) {
            Patch next = {0};
            f->alternative = i ? start : INT32_MAX;
            split_pattern(f, pat->list[i], reg, &next);
            if (i < pat->n - 1) {
                jump(f, &ok);
                patch(f, &next);
            } else {
                patch_move(&next, fail);
            }
        }
        f->alternative = outer;
        patch(f, &ok);
    }
}

static void match_expr(Fn *f, Node *n, int dst) {
    Scope outer = scope_enter(f);
    bool split = n->a->kind == N_TUPLE && n->a->n >= 2;
    for (int i = 0; split && i < n->n; i++)
        if (n->list[i]->kind != N_ARM || !splits(n->a, n->list[i]->a)) split = false;
    int r;
    if (split) {
        r = reg_new(f, n->a->n);
        for (int i = 0; i < n->a->n; i++) expr(f, n->a->list[i], r + i);
    } else {
        r = operand(f, n->a, NULL);
    }

    Table table = {.fallback = -1};
    int keys = 0;
    bool indexed = !split;
    for (int i = 0; indexed && i < n->n; i++)
        if (n->list[i]->kind != N_ARM || !table_key(f, n->list[i]->a, &table, &keys)) indexed = false;
    if (keys < 4) indexed = false;
    if (indexed) {
        f->pos = n->pos;
        if (table.type) table.by_variant = tuple_new(2 + table.type->nvariants);
        else table.by_value = map_new();
        for (int i = 0; table.type && i < table.type->nvariants; i++) table.by_variant->v[2 + i] = v_unset();
        emit_imm(f, OP_SWITCH, 0, r, konst(f, v_obj(table.type ? (void *)table.by_variant : (void *)table.by_value)));
    }

    Patch end = {0};
    bool open = true; /* can the value get past all arms? */
    for (int i = 0; i < n->n; i++) {
        Node *arm = n->list[i];
        if (arm->kind != N_ARM) continue;
        Patch fail = {0};
        Scope s = scope_enter(f);
        if (indexed) table_fill(f, arm->a, &table, f->p->ncode);
        if (split) split_pattern(f, arm->a, r, &fail);
        else pattern(f, arm->a, r, false, &fail);
        if (arm->b) cond(f, arm->b, false, &fail);
        int start = f->p->ncode;
        block(f, arm->c, dst);
        scope_leave(f, s);
        open = arm->b || !irrefutable(arm->a);
        if ((open || i < n->n - 1) && falls_through(f, start)) jump(f, &end);
        patch(f, &fail);
        if (!open) break;
    }
    f->pos = n->a->pos;
    int missed = f->p->ncode;
    if (open) {
        if (split) {
            int t = reg_new(f, 1);
            emit(f, OP_NEWTUP, 0, t, r, n->a->n);
            r = t;
        }
        emit(f, OP_NOMATCH, 0, r, 0, 0);
    }
    if (indexed) {
        Value fallback = v_int(table.fallback >= 0 ? table.fallback : missed);
        if (table.type) {
            table.by_variant->v[0] = v_obj(table.type);
            table.by_variant->v[1] = fallback;
            for (int i = 0; i < table.type->nvariants; i++)
                if (table.by_variant->v[2 + i].tag == T_UNSET) table.by_variant->v[2 + i] = fallback;
        } else {
            map_set(table.by_value, v_void(), fallback);
        }
    }
    patch(f, &end);
    scope_leave(f, outer);
}

/* select do: R[r] receives the index of the operation that went through and
 * R[r + 1] what it received. Each operation occupies three registers: its kind
 * (see chan_select in sched.c), the channel or time, the value. */
static void select_expr(Fn *f, Node *n, int dst) {
    Scope outer = scope_enter(f);
    int r = reg_new(f, 2 + 3 * n->n), count = 0;
    Node *otherwise = NULL;
    for (int i = 0; i < n->n; i++) {
        Node *arm = n->list[i], *op = arm->b;
        if (arm->kind != N_ARM) continue;
        if (!op) {
            otherwise = arm;
            continue;
        }
        int at = r + 2 + 3 * count++;
        Node *callee = op->kind == N_CALL ? op->a : NULL;
        if (callee && callee->kind == N_FIELD && op->n == 0 && (str_is(callee->name, "recv") || str_is(callee->name, "next"))) {
            load(f, v_int(str_is(callee->name, "next") ? 4 : 0), at);
            expr(f, callee->a, at + 1);
        } else if (callee && callee->kind == N_FIELD && str_is(callee->name, "send") && op->n == 1) {
            load(f, v_int(1), at);
            expr(f, callee->a, at + 1);
            expr(f, op->list[0], at + 2);
        } else if (callee && callee->kind == N_NAME && str_is(callee->name, "timeout") && op->n == 1) {
            load(f, v_int(2), at);
            expr(f, op->list[0], at + 1);
        } else {
            error(f, "E050", op, "use `channel.recv()`, `channel.send(value)` or `timeout(milliseconds)`",
                  "`select` cannot wait for this expression");
        }
    }
    f->pos = n->pos;
    emit(f, OP_SELECT, otherwise != NULL, r, r + 2, count);
    Patch end = {0};
    for (int i = 0, index = 0; i < n->n; i++) {
        Node *arm = n->list[i];
        if (arm->kind != N_ARM || arm == otherwise) continue;
        Patch next = {0};
        Scope s = scope_enter(f);
        patch_add(&next, emit(f, OP_JNEI, 0, r, index++, 0));
        if (arm->a) pattern(f, arm->a, r + 1, false, &next);
        block(f, arm->c, dst);
        scope_leave(f, s);
        jump(f, &end);
        patch(f, &next);
    }
    if (otherwise) block(f, otherwise->c, dst);
    else if (dst >= 0) load(f, v_void(), dst);
    patch(f, &end);
    scope_leave(f, outer);
}

/* ------------------------------------------------------------------ */
/* Closures                                                            */
/* ------------------------------------------------------------------ */

static void function(Fn *f, Node *n);

static void free_fn(Fn *f) {
    free(f->vars);
    free(f->ups);
}

static void closure(Fn *f, Node *n, int dst, Str *name) {
    Proto *p = gc_new(sizeof(Proto), T_PROTO);
    p->name = name;
    p->module = f->m;
    p->src = f->p->src;
    p->owner = f->p->owner;
    p->node = n;
    Fn g = {.outer = f, .p = p, .m = f->m, .node = n, .self = f->self, .generics = {n->a}, .alternative = INT32_MAX};
    p->nparams = (uint8_t)n->n;
    p->params = xcalloc((size_t)n->n, sizeof(Str *));
    for (int i = 0; i < n->n; i++) {
        p->params[i] = n->list[i]->name;
        if (n->list[i]->flags & NF_VARIADIC) p->variadic = true;
        else if (!n->list[i]->b && p->nreq == i) p->nreq = (uint8_t)(i + 1);
    }
    if (n->n > 200) error(f, "E800", n, NULL, "a function can have at most 200 parameters");
    function(&g, n);
    p->compiled = true;
    free_fn(&g);
    if (p->nups == 0) load(f, v_obj(closure_new(p, 0)), dst);
    else emit_imm(f, OP_CLOSURE, 0, dst, konst(f, v_obj(p)));
}

static Node *new_node(Fn *f, int kind, const Node *at) {
    Node *n = arena_alloc(f->m->arena, sizeof(Node));
    n->kind = (uint8_t)kind;
    n->pos = at->pos;
    n->end = at->end;
    return n;
}

/* Wraps a node in a function without parameters. */
static Node *thunk(Fn *f, Node *body) {
    Node *fn = new_node(f, N_FN, body);
    fn->flags = NF_LAMBDA;
    fn->c = body;
    return fn;
}

static void defer_stmt(Fn *f, Node *body) {
    int r = reg_new(f, 1);
    closure(f, thunk(f, body), r, str_intern_c("defer"));
    emit(f, OP_DEFER, 0, r, 0, 0);
    push_cleanup(f, CLEAN_DEFER, body);
}

static void spawn(Fn *f, Node *n, int dst, bool detached) {
    int r = reg_new(f, 1);
    closure(f, thunk(f, n->a), r, str_intern_c("task"));
    f->pos = n->pos;
    emit(f, OP_SPAWN, detached, dst, r, 0);
}

static void with_stmt(Fn *f, Node *n) {
    Scope s = scope_enter(f);
    int r = reg_new(f, 1);
    Str *name = n->name ? n->name : str_intern_c("(resource)");
    expr(f, n->a, r);
    declare(f, name, r, false, false);
    Node *var = new_node(f, N_NAME, n->a), *field = new_node(f, N_FIELD, n->a), *call = new_node(f, N_CALL, n->a);
    var->name = name;
    field->a = var;
    field->name = vm.s_close;
    call->a = field;
    defer_stmt(f, call);
    block(f, n->b, -1);
    scope_leave(f, s);
}

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

/* Is the target register written only after everything else is evaluated? Then
 * `x = value` needs no temporary, even if the value mentions x. */
static bool writes_last(const Node *n) {
    switch (n->kind) {
    case N_INT: case N_FLOAT: case N_STR: case N_CHAR: case N_BOOL: case N_NONE: case N_NAME: case N_BIN: case N_NEG:
    case N_CALL: case N_FIELD: case N_INDEX: case N_TUPLE: case N_RECORD: case N_FSTR: case N_CAST: case N_FN:
        return true;
    default: return false;
    }
}

/* Is a parameter declared as `mut ref T`? For `mut ref T?`, the whole type
 * counts as referred to. */
static bool is_reference(const Node *type) {
    while (type->kind == N_TOPT || type->kind == N_TRES) type = type->a;
    return type->kind == N_TREF && type->flags & NF_MUT;
}

static void immutable(Fn *f, Node *at, const Str *name) {
    char help[128];
    snprintf(help, sizeof help, "declare it with `let mut %.*s`", STRARG(name));
    error(f, "E122", at, help, "`%.*s` is immutable", STRARG(name));
}

/* Stores a register into an assignable expression. */
static void store(Fn *f, Node *t, int src) {
    int i;
    Static s;
    f->pos = t->pos;
    switch (t->kind) {
    case N_NAME: {
        int kind = find_var(f, t->name, &i);
        if (kind == VAR_NONE) break;
        Var *v = kind == VAR_LOCAL ? &f->vars[i] : &f->ups[i];
        if (!v->is_mut) {
            immutable(f, t, t->name);
            return;
        }
        if (v->coerce) emit_imm(f, OP_COERCE, 0, src, (int32_t)v->coerce);
        if (kind == VAR_UP) emit(f, OP_SETUPC, 0, src, i, 0);
        else if (v->cell) emit(f, OP_SETCELL, 0, v->reg, src, 0);
        else move(f, v->reg, src);
        return;
    }
    case N_FIELD: {
        if (resolve(f, t, &s)) break;
        int obj = operand(f, t->a, NULL);
        emit(f, OP_SETF, 0, obj, cache(f, t->name), src);
        return;
    }
    case N_INDEX: {
        int obj = operand(f, t->a, t->b), key = operand(f, t->b, NULL);
        f->pos = t->pos;
        emit(f, OP_SETIDX, 0, obj, key, src);
        return;
    }
    case N_DEREF: {
        int ref = operand(f, t->a, NULL);
        emit(f, OP_SETREF, 0, ref, src, 0);
        return;
    }
    case N_TUPLE: {
        Patch bad = {0}, ok = {0};
        patch_add(&bad, emit(f, OP_JTUP, 0, src, t->n, 0));
        for (int j = 0; j < t->n; j++) {
            if (t->list[j]->kind == N_NAME && str_is(t->list[j]->name, "_")) continue;
            int r = reg_new(f, 1);
            emit(f, OP_TUPGET, 0, r, src, j);
            store(f, t->list[j], r);
        }
        jump(f, &ok);
        patch(f, &bad);
        emit(f, OP_NOMATCH, 0, src, 0, 0);
        patch(f, &ok);
        return;
    }
    case N_TUPGET: error(f, "E122", t, "build a new tuple instead", "tuples cannot be changed"); return;
    default: error(f, "E050", t, NULL, "cannot assign to this expression"); return;
    }
    /* a variable of a module */
    if (t->kind == N_NAME ? resolve_name(f, t->name, &s) : true) {
        if (s.decl && s.decl->kind == D_LET && s.decl->is_mut) {
            Node *let = s.decl->node;
            Coerce c = let && let->b && let->a->kind == N_PBIND ? type_coerce(eval_type(f, let->b)) : 0;
            if (c) emit_imm(f, OP_COERCE, 0, src, (int32_t)c);
            emit_imm(f, OP_SETG, 0, src, konst(f, v_obj(s.decl)));
        }
        else if (s.decl && s.decl->kind == D_LET) immutable(f, t, s.decl->name);
        else error(f, "E122", t, NULL, "cannot assign to `%.*s`", (int)(t->end - t->pos), f->m->src->text + t->pos);
    } else {
        unknown_name(f, t);
    }
}

static void assign_stmt(Fn *f, Node *n) {
    Node *t = n->a, *v = n->b;
    int op = arithmetic_op(n->op), i;
    if (t->kind == N_NAME && find_var(f, t->name, &i) == VAR_LOCAL && f->vars[i].is_mut && !f->vars[i].cell) {
        int reg = f->vars[i].reg;
        Coerce c = f->vars[i].coerce;
        if (op) {
            int left = reg;
            if (may_assign(v)) {
                left = reg_new(f, 1);
                move(f, left, reg);
            }
            arithmetic(f, op, reg, left, v, n);
            if (c) emit_imm(f, OP_COERCE, 0, reg, (int32_t)c);
        } else if (writes_last(v)) {
            expr(f, v, reg);
            if (c) emit_imm(f, OP_COERCE, 0, reg, (int32_t)c);
        } else {
            int r = reg_new(f, 1);
            expr(f, v, r);
            store(f, t, r);
        }
        return;
    }
    if (!op) {
        if (t->kind == N_TUPLE && v->kind == N_TUPLE && t->n == v->n) { /* a, b = b, a */
            int r = reg_new(f, v->n);
            for (int j = 0; j < v->n; j++) expr(f, v->list[j], r + j);
            for (int j = 0; j < t->n; j++)
                if (t->list[j]->kind != N_NAME || !str_is(t->list[j]->name, "_")) store(f, t->list[j], r + j);
            return;
        }
        if (t->kind == N_INDEX) { /* evaluate from left to right */
            int obj = operand(f, t->a, v), key = operand(f, t->b, v);
            int r = operand(f, v, NULL);
            f->pos = t->pos;
            emit(f, OP_SETIDX, 0, obj, key, r);
            return;
        }
        int r = t->kind == N_FIELD || t->kind == N_DEREF ? operand(f, v, NULL) : reg_new(f, 1);
        if (t->kind != N_FIELD && t->kind != N_DEREF) expr(f, v, r);
        store(f, t, r);
        return;
    }
    /* target op= value: evaluate the parts of the target once */
    Static s;
    int r = reg_new(f, 1);
    if (t->kind == N_INDEX) {
        int obj = operand(f, t->a, v), key = operand(f, t->b, v);
        f->pos = t->pos;
        emit(f, OP_INDEX, 0, r, obj, key);
        arithmetic(f, op, r, r, v, n);
        f->pos = t->pos;
        emit(f, OP_SETIDX, 0, obj, key, r);
    } else if (t->kind == N_FIELD && !resolve(f, t, &s)) {
        int obj = operand(f, t->a, v);
        f->pos = t->pos;
        emit(f, OP_GETF, 0, r, obj, cache(f, t->name));
        arithmetic(f, op, r, r, v, n);
        f->pos = t->pos;
        emit(f, OP_SETF, 0, obj, cache(f, t->name), r);
    } else if (t->kind == N_DEREF) {
        int ref = operand(f, t->a, v);
        f->pos = t->pos;
        emit(f, OP_DEREF, 0, r, ref, 0);
        arithmetic(f, op, r, r, v, n);
        emit(f, OP_SETREF, 0, ref, r, 0);
    } else {
        expr(f, t, r);
        arithmetic(f, op, r, r, v, n);
        store(f, t, r);
    }
}

/* Top-level variables of a module are kept in their Decl. */
static void let_global(Fn *f, Node *n) {
    f->toplevel = false; /* variables in blocks inside are local */
    int first = f->nvars, r = reg_new(f, 1);
    if (n->c->kind == N_FN && n->a->kind == N_PBIND) closure(f, n->c, r, n->a->name);
    else expr_typed(f, n->c, r, n->b ? eval_type(f, n->b) : NULL);
    Patch fail = {0};
    pattern(f, n->a, r, true, &fail);
    for (int i = first; i < f->nvars; i++) {
        Value *v = symtab_get(&f->m->names, f->vars[i].name);
        if (!v || v->decl->kind != D_LET) continue;
        int src = f->vars[i].reg;
        if (f->vars[i].cell) {
            src = reg_new(f, 1);
            emit(f, OP_GETCELL, 0, src, f->vars[i].reg, 0);
        }
        emit_imm(f, OP_SETG, 0, src, konst(f, v_obj(v->decl)));
    }
    if (fail.n) {
        Patch ok = {0};
        jump(f, &ok);
        patch(f, &fail);
        emit(f, OP_NOMATCH, 0, r, 0, 0);
        patch(f, &ok);
    }
    f->nvars = first;
}

static void let_stmt(Fn *f, Node *n) {
    Type *t = n->b ? eval_type(f, n->b) : NULL;
    Node *pat = n->a, *v = n->c;
    if (pat->kind == N_PBIND && !pat->a) {
        int r = reg_new(f, 1);
        if (v->kind == N_FN && pat->flags & NF_CELL) { /* a closure that may call itself */
            load(f, v_void(), r);
            declare(f, pat->name, r, n->flags & NF_MUT, true);
            int c = reg_new(f, 1);
            closure(f, v, c, pat->name);
            emit(f, OP_SETCELL, 0, r, c, 0);
            f->nreg--;
            return;
        }
        if (v->kind == N_FN) closure(f, v, r, pat->name);
        else expr_typed(f, v, r, t);
        declare(f, pat->name, r, n->flags & NF_MUT, pat->flags & NF_CELL)->coerce = n->flags & NF_MUT ? type_coerce(t) : 0;
        return;
    }
    Patch fail = {0};
    int r;
    if (pat->kind == N_PTUPLE && v->kind == N_TUPLE && pat->n == v->n && pat->n) {
        bool typed = t && t->kind == TY_TUPLE && t->nargs == v->n;
        r = reg_new(f, v->n);
        for (int i = 0; i < v->n; i++) expr_typed(f, v->list[i], r + i, typed ? t->args[i] : NULL);
        for (int i = 0; i < v->n; i++) pattern(f, pat->list[i], r + i, true, &fail);
    } else {
        r = reg_new(f, 1);
        expr_typed(f, v, r, t);
        pattern(f, pat, r, true, &fail);
    }
    if (fail.n) {
        Patch ok = {0};
        jump(f, &ok);
        patch(f, &fail);
        f->pos = n->pos;
        emit(f, OP_NOMATCH, 0, r, 0, 0);
        patch(f, &ok);
    }
}

/* `fn name(...)` inside a function. */
static void local_fn(Fn *f, Node *n) {
    int r = reg_new(f, 1);
    if (n->flags & NF_CELL) {
        load(f, v_void(), r);
        declare(f, n->name, r, false, true);
        int c = reg_new(f, 1);
        closure(f, n, c, n->name);
        emit(f, OP_SETCELL, 0, r, c, 0);
        f->nreg--;
    } else {
        closure(f, n, r, n->name);
        declare(f, n->name, r, false, false);
    }
}

static void stmt(Fn *f, Node *n) {
    int mark = f->nreg;
    f->pos = n->pos;
    switch (n->kind) {
    case N_LET:
        if (f->toplevel) let_global(f, n);
        else {
            let_stmt(f, n);
            return; /* the variable keeps its register */
        }
        break;
    case N_FN:
        if (!(n->flags & NF_LAMBDA)) {
            local_fn(f, n);
            return;
        }
        break;
    case N_ASSIGN: assign_stmt(f, n); break;
    case N_WHILE: case N_WHILELET: case N_LOOP: while_stmt(f, n); break;
    case N_FOR: for_stmt(f, n); break;
    case N_DEFER: defer_stmt(f, n->a); break;
    case N_WITH: with_stmt(f, n); break;
    case N_GROUP: {
        Scope s = scope_enter(f);
        emit(f, OP_GROUP, 0, 0, 0, 0);
        push_cleanup(f, CLEAN_GROUP, n);
        block(f, n->a, -1);
        f->pos = n->pos;
        scope_leave(f, s);
        break;
    }
    case N_IF: case N_IFLET: case N_MATCH: case N_BLOCK: case N_SELECT: case N_TRY: case N_RETURN: case N_BREAK:
    case N_CONTINUE:
        expr(f, n, -1);
        break;
    case N_TASK: spawn(f, n, reg_new(f, 1), true); break;
    case N_ERROR: break;
    default: expr(f, n, reg_new(f, 1)); break;
    }
    f->nreg = mark;
}

/* ------------------------------------------------------------------ */
/* Expressions                                                         */
/* ------------------------------------------------------------------ */

static void expr(Fn *f, Node *n, int dst) {
    int mark = f->nreg;
    uint32_t pos = f->pos;
    f->pos = n->pos;
    switch (n->kind) {
    case N_INT: case N_FLOAT: case N_STR: case N_CHAR: case N_BOOL: {
        Value v;
        if (!constant(f, n, &v)) {
            error(f, "E110", n, NULL, "the value %.*s does not fit the expected type", (int)(n->end - n->pos), f->m->src->text + n->pos);
            break;
        }
        load(f, v, dst);
        f->nreg = mark;
        f->pos = pos;
        return; /* a conversion has already been applied */
    }
    case N_NONE: load(f, v_none(), dst); break;
    case N_FSTR: fstring(f, n, dst); break;
    case N_NAME: name_expr(f, n, dst); break;
    case N_CALL: call_expr(f, n, dst); break;
    case N_FIELD: field_expr(f, n, dst); break;
    case N_OPTFIELD: optional_field(f, n, dst); break;
    case N_TUPGET: {
        int r = operand(f, n->a, NULL);
        emit(f, OP_TUPGET, 0, dst, r, n->op);
        break;
    }
    case N_INDEX: index_expr(f, n, dst); break;
    case N_BIN: binary(f, n, dst); break;
    case N_AND: case N_OR: case N_NOT: cond_value(f, n, dst); break;
    case N_NEG: case N_BITNOT: {
        int r = operand(f, n->a, NULL);
        f->pos = n->pos;
        emit(f, n->kind == N_NEG ? OP_NEG : OP_BNOT, 0, dst, r, 0);
        break;
    }
    case N_IS: {
        Node var;
        if (n->b->kind == N_NONE) {
            cond_value(f, n, dst);
            break;
        }
        int r = operand(f, n->a, NULL);
        if (type_variable(f, n->b, &var)) {
            int type = operand(f, &var, NULL);
            emit(f, OP_IS, 1, dst, r, type);
        } else {
            Type *type = eval_type(f, n->b);
            emit(f, OP_IS, 0, dst, r, konst(f, v_obj(type ? type : vm.t_any)));
        }
        if (n->flags & NF_NOT) emit(f, OP_NOT, 0, dst, dst, 0);
        break;
    }
    case N_REF: reference(f, n, dst); break;
    case N_DEREF: {
        int r = operand(f, n->a, NULL);
        emit(f, OP_DEREF, 0, dst, r, 0);
        break;
    }
    case N_RANGE: range_expr(f, n, dst); break;
    case N_LIST: list_expr(f, n, dst, NULL); break;
    case N_REPEAT: {
        int base = reg_new(f, 2);
        expr(f, n->a, base);
        expr(f, n->b, base + 1);
        f->pos = n->pos;
        emit(f, OP_REPEAT, 0, dst, base, base + 1);
        break;
    }
    case N_TUPLE: tuple_expr(f, n, dst, NULL); break;
    case N_MAP: map_expr(f, n, dst, NULL, NULL); break;
    case N_RECORD: record_expr(f, n, dst); break;
    case N_IF: if_expr(f, n, dst); break;
    case N_IFLET: iflet_expr(f, n, dst); break;
    case N_MATCH: match_expr(f, n, dst); break;
    case N_SELECT: select_expr(f, n, dst); break;
    case N_TRY: {
        Static s;
        Type *t;
        if ((n->flags & NF_QMARK) && resolve(f, n->a, &s) && s.v.tag == T_TYPE && as_type(f, n, &t)) load(f, v_obj(t), dst); /* `int?` */
        else try_expr(f, n, dst);
        break;
    }
    case N_CAST: {
        Value v;
        Type *t;
        Node var;
        if (type_variable(f, n->b, &var)) {
            int r = operand(f, n->a, NULL), type = operand(f, &var, NULL);
            emit(f, OP_CAST, 1, dst, r, type);
            break;
        }
        t = eval_type(f, n->b);
        if (t && type_coerce(t) >= CO_INT && type_coerce(t) <= CO_F32 && constant(f, n->a, &v) && IS_INT(v) &&
            coerce_value(&v, type_coerce(t))) {
            load(f, v, dst);
            break;
        }
        int r = operand(f, n->a, NULL);
        f->pos = n->pos;
        if (t) emit(f, OP_CAST, 0, dst, r, konst(f, v_obj(t)));
        else move(f, dst, r);
        break;
    }
    case N_TASK: spawn(f, n, dst, false); break;
    case N_FN: closure(f, n, dst, n->name ? n->name : str_intern_c("closure")); break;
    case N_BLOCK: block(f, n, dst); break;
    case N_RETURN: return_expr(f, n); break;
    case N_BREAK: case N_CONTINUE: loop_control(f, n); break;
    case N_NAMED: error(f, "E050", n, NULL, "`%.*s:` is only allowed in a call", STRARG(n->name)); break;
    case N_ERROR: break;
    default: /* statements used as the body of a closure or a branch */
        stmt(f, n);
        if (dst >= 0) load(f, v_void(), dst);
    }
    if (dst >= 0 && f->m->nhints) {
        Coerce c = hint(f, n);
        if (c) {
            f->pos = n->pos;
            emit_imm(f, OP_COERCE, 0, dst, (int32_t)c);
        }
    }
    f->nreg = mark;
    f->pos = pos;
}

/* Like expr, where a declared type is known: the elements of literals and the
 * value itself are converted to it. */
static void expr_typed(Fn *f, Node *n, int dst, Type *t) {
    if (!t) {
        expr(f, n, dst);
        return;
    }
    int mark = f->nreg;
    Coerce c = type_coerce(t);
    Value v;
    switch (n->kind) {
    case N_INT: case N_FLOAT:
        if (c && constant(f, n, &v)) {
            Value was = v;
            if (!coerce_value(&v, c)) {
                if (IS_NUM(was) && IS_INT(was) && c <= CO_F32)
                    error(f, "E110", n, NULL, "the value %.*s does not fit in `%.*s`", (int)(n->end - n->pos),
                          f->m->src->text + n->pos, STRARG(type_display_name(t)));
                else
                    error(f, "E110", n, NULL, "expected `%.*s`", STRARG(type_display_name(t)));
                return;
            }
            uint32_t pos = f->pos;
            f->pos = n->pos;
            load(f, v, dst);
            f->pos = pos;
            return;
        }
        break;
    case N_LIST:
        if (t->base == vm.types[T_VEC] && t->nargs == 1) {
            list_expr(f, n, dst, t->args[0]);
            f->nreg = mark;
            return;
        }
        break;
    case N_REPEAT:
        if (t->base == vm.types[T_VEC] && t->nargs == 1) {
            int base = reg_new(f, 2);
            expr_typed(f, n->a, base, t->args[0]);
            expr(f, n->b, base + 1);
            emit(f, OP_REPEAT, 0, dst, base, base + 1);
            f->nreg = mark;
            return;
        }
        break;
    case N_MAP:
        if (t->base == vm.types[T_MAP] && t->nargs == 2) {
            map_expr(f, n, dst, t->args[0], t->args[1]);
            f->nreg = mark;
            return;
        }
        break;
    case N_TUPLE:
        tuple_expr(f, n, dst, t);
        f->nreg = mark;
        return;
    default: break;
    }
    expr(f, n, dst);
    if (c && !(c == CO_OPTION && n->kind == N_NONE)) {
        uint32_t pos = f->pos;
        f->pos = n->pos;
        emit_imm(f, OP_COERCE, 0, dst, (int32_t)c);
        f->pos = pos;
    }
}

/* ------------------------------------------------------------------ */
/* Functions                                                           */
/* ------------------------------------------------------------------ */

static void function(Fn *f, Node *n) {
    Proto *p = f->p;
    int first = p->takes_type;
    reg_new(f, p->nparams);
    if (first) declare(f, vm.s_Self, 0, false, false);
    /* parameters, and code that fills in missing arguments */
    for (int i = 0; i < n->n; i++) {
        Node *param = n->list[i];
        int r = first + i;
        Coerce c = param->a && !(param->flags & NF_VARIADIC) && !is_reference(param->a) ? type_param_coerce(eval_type(f, param->a)) : 0;
        if (c) {
            if (!p->coerce) p->coerce = xcalloc(p->nparams, sizeof *p->coerce);
            p->coerce[r] = c;
        }
        if (param->b) {
            Patch given = {0};
            f->pos = param->pos;
            patch_add(&given, emit_imm(f, OP_JSET, 0, r, 0));
            expr_typed(f, param->b, r, c ? eval_type(f, param->a) : NULL);
            patch(f, &given);
        }
        declare(f, param->name, r, param->flags & NF_MUT, false);
        /* Without `*p = ...` it makes no difference whether `p` refers to a
         * variable with an object or is that object, which is faster. */
        if (param->a && is_reference(param->a) && !(param->flags & (NF_WRITTEN | NF_CELL)))
            emit(f, OP_UNREF, 0, r, r, 0);
    }
    for (int i = 0; i < n->n; i++) {
        if (!(n->list[i]->flags & NF_CELL)) continue;
        f->vars[first + i].cell = true;
        emit(f, OP_NEWCELL, 0, first + i, first + i, 0);
    }
    if (n->b) {
        f->ret_type = eval_type(f, n->b);
        f->ret = type_coerce(f->ret_type);
    }
    p->simple = p->nreq == p->nparams && !p->variadic && !p->coerce;
    f->pos = n->pos;
    bool value = n->flags & (NF_EXPR | NF_LAMBDA);
    if (value) { /* the body is an expression */
        int r = reg_new(f, 1);
        block(f, n->c, r);
        f->pos = n->c->pos;
        return_value(f, r, false);
    } else {
        block(f, n->c, -1);
        int r = reg_new(f, 1);
        f->pos = n->end;
        load(f, v_void(), r);
        /* functions that must return a value do so before they get here */
        if (f->ret && (f->ret & 15) != CO_RESULT) emit(f, OP_RET, 0, r, 0, 0);
        else return_value(f, r, false);
    }
}

/* Conversions and checks for the arguments of functions written in C. */
static void prepare_native(Fn *f, Node *n) {
    Proto *p = f->p;
    int first = p->takes_type;
    for (int i = 0; i < n->n; i++) declare(f, n->list[i]->name, 0, false, false);
    for (int i = 0; i < n->n; i++) {
        Node *param = n->list[i];
        int r = first + i;
        if (param->b) {
            Value v;
            if (!p->defaults) p->defaults = xcalloc(p->nparams, sizeof *p->defaults);
            if (param->b->kind == N_NONE) v = v_none();
            else if (!constant(f, param->b, &v)) error(f, "E800", param, NULL, "the default of an extern parameter must be a literal");
            p->defaults[r] = v;
        }
        if (param->flags & NF_VARIADIC) continue;
        Type *t = param->flags & NF_SELF ? p->owner : param->a ? eval_type(f, param->a) : NULL;
        if (!t || (p->ffi && param->a->kind == N_TPTR)) continue;
        Coerce c = param->flags & NF_SELF ? CO_NONE : type_param_coerce(t);
        if (c) {
            if (!p->coerce) p->coerce = xcalloc(p->nparams, sizeof *p->coerce);
            p->coerce[r] = c;
        }
        int check = CK_ANY;
        if (t->kind == TY_FN) check = CK_FN;
        if (t->base && t->base->kind == TY_BUILTIN) {
            switch (t->base->tag) {
            case T_BOOL: check = CK_BOOL; break;
            case T_INT: case T_I8: case T_I16: case T_I32: case T_U8: case T_U16: case T_U32: case T_U64: check = CK_INT; break;
            case T_FLOAT: case T_F32: check = CK_FLOAT; break;
            case T_STR: check = CK_STR; break;
            case T_VEC: check = t->nargs == 1 && t->args[0] == vm.types[T_U8] ? CK_BYTES : CK_VEC; break;
            case T_MAP: check = CK_MAP; break;
            case T_FN: check = CK_FN; break;
            case T_TYPE: check = CK_TYPE; break;
            case T_HANDLE: check = CK_HANDLE; break;
            case T_TASK: check = CK_TASK; break;
            case T_CHAN: check = CK_CHAN; break;
            case T_RANGE: check = CK_RANGE; break;
            default: break;
            }
        }
        if (check) {
            if (!p->check) p->check = xcalloc(p->nparams, 1);
            p->check[r] = (uint8_t)check;
        }
    }
}

static void init_wrappers(void) {
    static const char *const names[] = {NULL, "Some", "Ok", "Err"};
    for (int i = 1; i < 4; i++) {
        Value *v = symtab_get(&vm.core->names, str_intern_c(names[i]));
        wrapper[i] = v ? v->decl : NULL;
    }
}

/* Compiles a function the first time it is needed. Constants and default
 * values are functions, too: they return their value. */
void compile_proto(Proto *p) {
    if (p->compiled) return;
    p->compiled = true;
    Module *m = p->module;
    Node *n = p->node;
    int before = m->diags.n;
    vm.immortal++;
    if (!wrapper[W_SOME]) init_wrappers();
    Fn f = {.p = p, .m = m, .node = n, .self = p->owner, .generics = {n->kind == N_FN ? n->a : NULL, p->generics},
            .alternative = INT32_MAX};
    Captures c = {0};
    if (n->kind == N_FN) {
        if (p->native || p->ffi) {
            prepare_native(&f, n);
        } else if (n->c) {
            captures_of_function(&c, n);
            function(&f, n);
        }
    } else {
        Node *value = n->kind == N_FIELDDEF ? n->b : n->c, *type = n->kind == N_FIELDDEF ? n->a : n->b;
        find_captures(&c, value);
        int r = reg_new(&f, 1);
        expr_typed(&f, value, r, type ? eval_type(&f, type) : NULL);
        emit(&f, OP_RET, 0, r, 0, 0);
        p->simple = true;
    }
    free(c.v);
    free_fn(&f);
    vm.immortal--;
    if (m->diags.n > before && (m->is_std || m->state == MOD_READY) && !m->checking) {
        module_check_errors(m);
        if (m->is_std) exit(70);
        vm_panic("cannot compile `%.*s`", STRARG(p->name));
    }
}

static bool is_statement(const Node *n) {
    switch (n->kind) {
    case N_USE: case N_STRUCT: case N_ENUM: case N_TRAIT: case N_IMPL: case N_ALIAS: case N_EXTERN: case N_ERROR: return false;
    case N_FN: return n->flags & NF_LAMBDA;
    default: return true;
    }
}

/* Compiles the statements at the top level of a module into a function. With
 * `value` set, that function returns the value of the last one. */
static Closure *toplevel(Module *m, Node **items, int n, bool value) {
    int count = 0;
    for (int i = 0; i < n; i++) count += is_statement(items[i]);
    if (!count) return NULL;
    if (!wrapper[W_SOME]) init_wrappers();
    Proto *p = gc_new(sizeof(Proto), T_PROTO);
    p->name = str_intern_c("<module>");
    p->module = m;
    p->src = m->src;
    p->compiled = p->simple = true;
    p->node = m->ast;
    Fn f = {.p = p, .m = m, .node = m->ast, .alternative = INT32_MAX, .toplevel = true};
    Captures c = {0};
    int result = reg_new(&f, 1), last = -1;
    load(&f, v_void(), result);
    for (int i = 0; i < n; i++)
        if (is_statement(items[i])) last = i;
    for (int i = 0; i < n; i++) {
        Node *it = items[i];
        if (!is_statement(it)) continue;
        find_captures(&c, it->kind == N_LET || it->kind == N_CONST ? it->c : it);
        c.n = 0;
        if (it->kind == N_CONST) { /* evaluate constants in order */
            Value *v = symtab_get(&m->names, it->name);
            int r = reg_new(&f, 1);
            f.pos = it->pos;
            if (v && v->decl->node == it && v->decl->state != DS_READY) emit_imm(&f, OP_GETG, 0, r, konst(&f, *v));
            f.nreg--;
        } else if (value && i == last && has_value(it)) {
            expr(&f, it, result);
        } else {
            /* blocks inside have variables of their own */
            f.toplevel = it->kind == N_LET;
            stmt(&f, it);
        }
    }
    run_cleanups(&f, 0);
    emit(&f, OP_RET, 0, result, 0, 0);
    free(c.v);
    free_fn(&f);
    return closure_new(p, 0);
}

void compile_module_code(Module *m) {
    m->checking = true;
    for (int i = 0; i < m->nprotos; i++) compile_proto(m->protos[i]);
    vm.immortal++;
    if (!m->is_std) m->init = toplevel(m, m->ast->list, m->ast->n, false);
    vm.immortal--;
    m->checking = false;
}

/* Adds text to a module that is already running (the REPL). `*code` receives a
 * function that runs its statements and returns the last value, and `*defined`
 * the names of new functions and types. */
bool session_compile(Module *m, const char *text, size_t len, Closure **code, Str **defined) {
    m->diags.n = 0;
    m->started = true;
    vm.immortal++;
    m->src = source_new(m->src->path, text, len);
    module_take_hints(m);
    Node *ast = parse_module(m->src, m->arena, &m->diags);
    m->ast = ast;
    *code = NULL;
    *defined = vm.empty;
    if (!m->diags.n) {
        int first = m->nprotos;
        m->checking = true;
        module_declare_items(m, ast->list, ast->n);
        for (int i = first; i < m->nprotos && !m->diags.n; i++) compile_proto(m->protos[i]);
        if (!m->diags.n) *code = toplevel(m, ast->list, ast->n, true);
        m->checking = false;
        SB b = {0};
        for (int i = 0; i < ast->n; i++) {
            Node *it = ast->list[i];
            if (it->kind != N_FN && it->kind != N_STRUCT && it->kind != N_ENUM && it->kind != N_TRAIT) continue;
            if (it->kind == N_FN && it->flags & NF_LAMBDA) continue;
            if (b.len) sb_puts(&b, ", ");
            sb_putstr(&b, it->name);
        }
        *defined = sb_finish(&b);
    }
    vm.immortal--;
    return m->diags.n == 0;
}
