/* module.c - finding and loading modules, declaring what they contain, and
 * reporting mistakes.
 *
 * Declaring a module creates the functions, types and constants it defines
 * without compiling any function body; that happens when a function is first
 * called (compile.c). So a program only pays for the parts of the standard
 * library it uses, and modules may import each other in circles. */
#include "ast.h"

/* ------------------------------------------------------------------ */
/* Sources and diagnostics                                             */
/* ------------------------------------------------------------------ */

static const struct {
    const char *code, *title;
} titles[] = {
    {"E001", "invalid source text"},
    {"E002", "invalid indentation"},
    {"E050", "syntax error"},
    {"E051", "unexpected token"},
    {"E052", "expected an indented block"},
    {"E100", "unknown symbol"},
    {"E101", "duplicate definition"},
    {"E102", "unknown type"},
    {"E103", "unknown field"},
    {"E104", "unknown method"},
    {"E110", "type mismatch"},
    {"E111", "wrong number of arguments"},
    {"E112", "non-exhaustive match"},
    {"E120", "missing main function"},
    {"E121", "invalid return"},
    {"E122", "assignment to immutable binding"},
    {"E123", "missing return"},
    {"E124", "catch block falls through"},
    {"E125", "loop control outside of a loop"},
    {"E126", "missing trait method"},
    {"E200", "unresolved import"},
    {"E800", "code generation error"},
};

const char *diag_title(const char *code) {
    for (int i = 0; i < COUNT_OF(titles); i++)
        if (strcmp(titles[i].code, code) == 0) return titles[i].title;
    return "error";
}

Source *source_new(const char *path, const char *text, size_t len) {
    Source *s = xcalloc(1, sizeof *s);
    s->path = xstrdup(path);
    s->text = xmalloc(len + 1);
    memcpy(s->text, text, len);
    s->text[len] = 0;
    s->len = (uint32_t)len;
    uint32_t n = 1;
    for (size_t i = 0; i < len; i++) n += text[i] == '\n';
    s->lines = xmalloc(n * sizeof *s->lines);
    s->lines[s->nlines++] = 0;
    for (size_t i = 0; i < len; i++)
        if (text[i] == '\n') s->lines[s->nlines++] = (uint32_t)i + 1;
    return s;
}

/* Lines and columns count from 1; columns count characters, not bytes. */
void source_pos(Source *src, uint32_t offset, int *line, int *col) {
    uint32_t lo = 0, hi = src->nlines;
    if (offset > src->len) offset = src->len;
    while (hi - lo > 1) {
        uint32_t mid = (lo + hi) / 2;
        if (src->lines[mid] <= offset) lo = mid;
        else hi = mid;
    }
    int c = 1;
    for (uint32_t i = src->lines[lo]; i < offset; i++) c += (src->text[i] & 0xC0) != 0x80;
    *line = (int)lo + 1;
    *col = c;
}

void diag_add(Diags *d, const char *code, Source *src, uint32_t pos, uint32_t end, Str *help, const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (d->n == d->cap) {
        d->cap = d->cap ? d->cap * 2 : 8;
        d->v = xrealloc(d->v, (size_t)d->cap * sizeof(Diag));
    }
    vm.immortal++;
    d->v[d->n++] = (Diag){code, str_c(msg), help, src, pos, end};
    vm.immortal--;
}

void diag_render(SB *b, const Diag *d, bool color) {
    bool warning = d->code[0] == 'W'; /* from axlint */
    const char *red = !color ? "" : warning ? "\033[1;33m" : "\033[1;31m", *off = color ? "\033[0m" : "";
    if (warning) sb_printf(b, "%swarning[%s]%s: %.*s\n", red, d->code, off, STRARG(d->message));
    else sb_printf(b, "%serror[%s]%s: %s\n   = %.*s\n", red, d->code, off, diag_title(d->code), STRARG(d->message));
    if (d->src) {
        int line, col, end_line, end_col;
        source_pos(d->src, d->pos, &line, &col);
        source_pos(d->src, d->end, &end_line, &end_col);
        const char *text = d->src->text + d->src->lines[line - 1];
        int len = (int)strcspn(text, "\r\n"), gutter = snprintf(NULL, 0, "%d | ", line);
        int width = end_line == line && end_col > col ? end_col - col : 1;
        sb_printf(b, "  --> %s:%d:%d\n%d | %.*s\n%*s", d->src->path, line, col, line, len, text, gutter, "");
        /* repeat tabs, so that the marker lines up in any terminal */
        for (int i = 0, c = 1; i < len && c < col; i++) {
            if ((text[i] & 0xC0) == 0x80) continue;
            sb_putc(b, text[i] == '\t' ? '\t' : ' ');
            c++;
        }
        sb_puts(b, red);
        for (int i = 0; i < width; i++) sb_putc(b, '^');
        sb_puts(b, off);
        sb_putc(b, '\n');
    }
    if (d->help) sb_printf(b, "   = help: %.*s\n", STRARG(d->help));
    if (!warning) sb_printf(b, "   = see: https://m5rcel.neocities.org/axon/errors/%s.xhtml\n", d->code);
}

/* Prints the diagnostics of a module; returns true when it has none. */
bool module_check_errors(Module *m) {
    SB b = {0};
    for (int i = 0; i < m->diags.n; i++) diag_render(&b, &m->diags.v[i], false);
    if (b.len) out_write(2, b.data, b.len);
    sb_free(&b);
    return m->diags.n == 0;
}

/* The number of edits that turn a into b, or a large number. */
static int distance(const Str *a, const Str *b) {
    int64_t n = SLEN(a), m = SLEN(b);
    int row[33];
    if (n > 32 || m > 32) return 99;
    for (int j = 0; j <= m; j++) row[j] = j;
    for (int i = 1; i <= n; i++) {
        int diagonal = row[0];
        row[0] = i;
        for (int j = 1; j <= m; j++) {
            int cost = (a->data[i - 1] | 32) != (b->data[j - 1] | 32);
            int best = diagonal + cost;
            diagonal = row[j];
            if (row[j] + 1 < best) best = row[j] + 1;
            if (row[j - 1] + 1 < best) best = row[j - 1] + 1;
            row[j] = best;
        }
    }
    return row[m];
}

Str *suggest_name(Module *m, const Str *name) {
    Str *best = NULL;
    int limit = SLEN(name) < 3 ? 0 : SLEN(name) < 6 ? 1 : 2;
    for (int pass = 0; pass < 2; pass++) {
        SymTab *t = pass ? &vm.core->names : &m->names;
        for (uint32_t i = 0; i < t->cap; i++) {
            if (!t->keys[i]) continue;
            int d = distance(name, t->keys[i]);
            if (d <= limit) {
                best = t->keys[i];
                limit = d - 1;
            }
        }
    }
    return best;
}

/* ------------------------------------------------------------------ */
/* Types                                                               */
/* ------------------------------------------------------------------ */

Type *type_new(int kind, Str *name, Module *m) {
    vm.immortal++;
    Type *t = gc_new(sizeof(Type), T_TYPE);
    vm.immortal--;
    t->kind = (uint8_t)kind;
    t->name = name;
    t->module = m;
    t->base = t;
    t->fallback = vm.t_any;
    t->field_types = v_unset();
    return t;
}

/* Structural types are created once, so they can be compared by address. */
static Type **shared_types;
static int nshared, capshared;

static Type *type_shared(int kind, Type *base, int n, Type **args) {
    for (int i = 0; i < nshared; i++) {
        Type *t = shared_types[i];
        if (t->kind != kind || t->base != base || t->nargs != n) continue;
        if (n == 0 || memcmp(t->args, args, (size_t)n * sizeof *args) == 0) return t;
    }
    Type *t = type_new(kind, base ? base->name : NULL, base ? base->module : NULL);
    t->base = base ? base : t;
    t->nargs = n;
    t->args = xmalloc((size_t)n * sizeof *args);
    if (n) memcpy(t->args, args, (size_t)n * sizeof *args);
    t->fallback = base ? base->fallback : vm.types[kind == TY_FN ? T_FN : T_TUPLE];
    if (nshared == capshared) {
        capshared = capshared ? capshared * 2 : 64;
        shared_types = xrealloc(shared_types, (size_t)capshared * sizeof *shared_types);
    }
    if (!base) t->base = NULL;
    shared_types[nshared++] = t;
    return t;
}

/* `Vec(int)`: a generic type applied to arguments. */
Type *type_apply(Type *base, int n, Type **args) {
    while (base->kind == TY_APPLIED) base = base->base;
    if (n == 0) return base;
    return type_shared(TY_APPLIED, base, n, args);
}

/* Tuple types, and function types (their last argument is the result). */
Type *type_compound(int kind, int n, Type **args) {
    if (kind == TY_TUPLE && n == 0) return vm.types[T_VOID];
    return type_shared(kind, NULL, n, args);
}

Value *type_method(Type *t, const Str *name) {
    for (; t; t = t->fallback) {
        if (t->kind == TY_APPLIED) t = t->base;
        Value *v = symtab_get(&t->methods, name);
        if (v) return v;
    }
    return NULL;
}

Value *type_static(Type *t, const Str *name) {
    if (t->kind == TY_APPLIED) t = t->base;
    Value *v = t->statics.count ? symtab_get(&t->statics, name) : NULL;
    return v ? v : type_method(t, name);
}

Coerce type_coerce(Type *t) {
    if (!t) return CO_NONE;
    if (t->kind == TY_BUILTIN && t->tag >= T_INT && t->tag <= T_F32) return (Coerce)(CO_INT + t->tag - T_INT);
    if (t == vm.types[T_TYPE]) return CO_TYPE;
    Type *base = t->kind == TY_APPLIED ? t->base : t;
    if (base == vm.t_option) return CO_OPTION | (t->nargs ? type_coerce(t->args[0]) << 4 : 0);
    if (base == vm.t_result) {
        Coerce ok = t->nargs ? type_coerce(t->args[0]) : 0, err = t->nargs > 1 ? type_coerce(t->args[1]) : 0;
        return CO_RESULT | (ok & 0xFFFF) << 4 | (err & 0xFFF) << 20;
    }
    return CO_NONE;
}

Coerce type_param_coerce(Type *t) {
    if (t && t->kind == TY_APPLIED && t->nargs == 0) return CO_SELF;
    return type_coerce(t);
}

static bool in_generics(Node *g, Str *name) {
    for (int i = 0; g && i < g->n; i++)
        if (g->list[i]->name == name) return true;
    return false;
}

static Decl *resolve_path(Module *m, Node *path) {
    if (path->kind == N_NAME) return lookup_decl(m, path->name);
    if (path->kind != N_FIELD) return NULL;
    Decl *d = resolve_path(m, path->a);
    if (!d || d->kind != D_MODULE) return NULL;
    Value *v = symtab_get(&d->value.mod->names, path->name);
    return v ? v->decl : NULL;
}

Type *type_eval(TypeCtx *c, Node *t) {
    Type *args[16];
    int n = t->n < 15 ? t->n : 15;
    switch (t->kind) {
    case N_TNAME: {
        if (!t->a) {
            if (t->name == vm.s_Self) {
                if (!c->self || c->self->kind == TY_TRAIT) return NULL;
                /* the methods of int belong to int8 ... uint64, too */
                if (c->self == vm.types[T_INT] || c->self == vm.types[T_FLOAT]) return type_shared(TY_APPLIED, c->self, 0, NULL);
                return c->self;
            }
            if (in_generics(c->generics[0], t->name) || in_generics(c->generics[1], t->name)) return NULL;
        }
        Decl *d;
        if (t->a) {
            Decl *q = resolve_path(c->m, t->a);
            Value *v = q && q->kind == D_MODULE ? symtab_get(&q->value.mod->names, t->name) : NULL;
            d = v ? v->decl : NULL;
        } else {
            d = lookup_decl(c->m, t->name);
        }
        if (d && d->kind == D_MODULE) { /* `Json` may mean the type of that name in module Json */
            Value *v = symtab_get(&d->value.mod->names, t->name);
            d = v ? v->decl : NULL;
        }
        Value v = d && d->kind == D_TYPE ? decl_value(d) : v_unset();
        if (v.tag != T_TYPE) {
            if (!t->a && c->is_variable && c->is_variable(c->arg, t->name)) return NULL;
            if (!c->unknown) c->unknown = t;
            return NULL;
        }
        if (!t->n) return v.type;
        for (int i = 0; i < n; i++) {
            args[i] = type_eval(c, t->list[i]);
            if (!args[i]) args[i] = vm.t_any;
        }
        return type_apply(v.type, n, args);
    }
    case N_TOPT:
    case N_TRES:
        args[0] = type_eval(c, t->a);
        if (!args[0]) args[0] = vm.t_any;
        if (t->kind == N_TOPT) return type_apply(vm.t_option, 1, args);
        args[1] = t->b ? type_eval(c, t->b) : NULL;
        if (!args[1]) args[1] = vm.t_any;
        return type_apply(vm.t_result, 2, args);
    case N_TREF: case N_TPTR: {
        /* a mutable reference to a number is a separate object: no conversion */
        Type *target = type_eval(c, t->a);
        return t->flags & NF_MUT && type_coerce(target) ? NULL : target;
    }
    case N_TARRAY: case N_TSLICE:
        args[0] = type_eval(c, t->a);
        if (!args[0]) args[0] = vm.t_any;
        return type_apply(vm.types[T_VEC], 1, args);
    case N_TTUPLE: case N_TFN:
        for (int i = 0; i < n; i++) {
            args[i] = type_eval(c, t->list[i]);
            if (!args[i]) args[i] = vm.t_any;
        }
        if (t->kind == N_TTUPLE) return type_compound(TY_TUPLE, n, args);
        args[n] = t->a ? type_eval(c, t->a) : vm.types[T_VOID];
        if (!args[n]) args[n] = vm.t_any;
        return type_compound(TY_FN, n + 1, args);
    default: return NULL;
    }
}

static Value types_tuple(Type *owner, Field *fields, int n) {
    TypeCtx c = {.m = owner->module, .generics = {owner->node ? owner->node->a : NULL}, .self = owner};
    vm.immortal++;
    Tuple *t = tuple_new(n);
    for (int i = 0; i < n; i++) {
        Type *ft = type_eval(&c, fields[i].type_node);
        t->v[i] = v_obj(ft ? ft : vm.t_any);
    }
    vm.immortal--;
    return v_obj(t);
}

Value type_field_types(Type *t) {
    if (t->kind == TY_APPLIED) t = t->base;
    if (t->field_types.tag == T_UNSET) t->field_types = types_tuple(t, t->field, t->nfields);
    return t->field_types;
}

Value variant_field_types(Variant *v) { return types_tuple(v->type, v->field, (int)v->h.aux); }

/* ------------------------------------------------------------------ */
/* Declarations                                                        */
/* ------------------------------------------------------------------ */

/* Variables and constants; the collector must see their values. */
static Decl **variables;
static int nvariables, capvariables;

static Decl *decl_new(Module *m, int kind, Str *name, Node *node, Value value) {
    Decl *d = gc_new(sizeof(Decl), T_DECL);
    d->kind = (uint8_t)kind;
    d->name = name;
    d->node = node;
    d->module = m;
    d->value = value;
    if (kind == D_CONST || kind == D_LET) {
        if (nvariables == capvariables) {
            capvariables = capvariables ? capvariables * 2 : 64;
            variables = xrealloc(variables, (size_t)capvariables * sizeof *variables);
        }
        variables[nvariables++] = d;
    }
    return d;
}

void module_mark_variables(void) {
    for (int i = 0; i < nvariables; i++) gc_mark(variables[i]->value);
}

static Proto *proto_for(Module *m, Str *name, Node *node, Type *owner, Node *generics) {
    Proto *p = gc_new(sizeof(Proto), T_PROTO);
    p->name = name;
    p->module = m;
    p->src = m->src;
    p->node = node;
    p->owner = owner;
    p->generics = generics;
    if (m->nprotos == m->capprotos) {
        m->capprotos = m->capprotos ? m->capprotos * 2 : 64;
        m->protos = xrealloc(m->protos, (size_t)m->capprotos * sizeof *m->protos);
    }
    m->protos[m->nprotos++] = p;
    return p;
}

static Closure *declare_fn(Module *m, Node *fn, Type *owner, Node *generics) {
    Proto *p = proto_for(m, fn->name, fn, owner, generics);
    p->has_self = fn->flags & NF_SELF;
    /* a static default method of a trait needs to know the type it runs for */
    p->takes_type = owner && owner->kind == TY_TRAIT && !p->has_self;
    int n = 0, total = fn->n + p->takes_type;
    if (total > 200) {
        diag_add(&m->diags, "E800", m->src, fn->pos, fn->end, NULL, "a function can have at most 200 parameters");
        total = 0;
    }
    p->params = xcalloc((size_t)total, sizeof(Str *));
    if (p->takes_type) p->params[n++] = vm.s_Self;
    p->nreq = (uint8_t)n;
    bool optional = false;
    for (int i = 0; n < total; i++, n++) {
        Node *param = fn->list[i];
        p->params[n] = param->name;
        if (param->flags & NF_VARIADIC) p->variadic = true;
        else if (param->b) optional = true;
        else if (!optional) p->nreq = (uint8_t)(n + 1);
    }
    p->nparams = (uint8_t)total;
    if (fn->flags & NF_EXTERN) {
        SB name = {0};
        sb_putstr(&name, m->name);
        if (owner) sb_printf(&name, ".%.*s", STRARG(owner->name));
        bool internal = fn->name->data[0] == '_'; /* a leading underscore is not part of the name in C */
        sb_printf(&name, ".%.*s", (int)SLEN(fn->name) - internal, fn->name->data + internal);
        p->native = native_find(sb_cstr(&name));
        if (!p->native)
            diag_add(&m->diags, "E800", m->src, fn->pos, fn->end, NULL,
                     "the interpreter does not implement `%s`", sb_cstr(&name));
        sb_free(&name);
    }
    return closure_new(p, 0);
}

static void add_name(Module *m, Str *name, Decl *d, Node *at) {
    Value *old = symtab_get(&m->names, name);
    if (old && at && old->decl->module == m && old->decl->kind != D_VARIANT && !m->started) {
        int line, col;
        source_pos(m->src, old->decl->node ? old->decl->node->pos : 0, &line, &col);
        diag_add(&m->diags, "E101", m->src, at->pos, at->end, NULL, "`%.*s` is already defined on line %d", STRARG(name), line);
        return;
    }
    symtab_set(&m->names, name, v_obj(d));
}

static bool is_literal(const Node *n) {
    return n->kind == N_INT || n->kind == N_FLOAT || n->kind == N_STR || n->kind == N_CHAR || n->kind == N_BOOL;
}

static void declare_fields(Module *m, Type *owner, Node **list, int n, Field *out) {
    for (int i = 0; i < n; i++) {
        Node *f = list[i];
        if (f->kind == N_ERROR) continue;
        out[i].name = f->name;
        out[i].type_node = f->a;
        out[i].def = v_unset();
        if (f->b) {
            out[i].has_default = DEF_CODE;
            out[i].def = v_obj(closure_new(proto_for(m, f->name, f, owner, owner->node->a), 0));
        }
    }
}

static Type *declare_struct(Module *m, Node *n) {
    Type *t = type_new(TY_STRUCT, n->name, m);
    t->node = n;
    t->nfields = n->n;
    t->field = xcalloc((size_t)n->n, sizeof(Field));
    declare_fields(m, t, n->list, n->n, t->field);
    for (int i = 0; i < n->n; i++) {
        if (!t->field[i].name) continue;
        if (symtab_get(&t->fields, t->field[i].name))
            diag_add(&m->diags, "E101", m->src, n->list[i]->pos, n->list[i]->end, NULL, "field `%.*s` is already defined",
                     STRARG(t->field[i].name));
        symtab_set(&t->fields, t->field[i].name, v_int(i));
    }
    return t;
}

static Type *declare_enum(Module *m, Node *n) {
    Type *t = type_new(TY_ENUM, n->name, m);
    t->node = n;
    t->variant = xcalloc((size_t)n->n, sizeof(Variant *));
    for (int i = 0; i < n->n; i++) {
        Node *vn = n->list[i];
        if (vn->kind == N_ERROR) continue;
        Variant *v = gc_new(sizeof(Variant), T_VARIANT);
        v->h.aux = (uint32_t)vn->n;
        v->type = t;
        v->name = vn->name;
        v->index = t->nvariants;
        v->field = xcalloc((size_t)vn->n, sizeof(Field));
        declare_fields(m, t, vn->list, vn->n, v->field);
        v->unit = v_unset();
        if (!vn->n) v->unit = v_obj(enum_new(v));
        for (int j = 0; j < t->nvariants; j++)
            if (t->variant[j]->name == v->name)
                diag_add(&m->diags, "E101", m->src, vn->pos, vn->end, NULL, "variant `%.*s` is already defined", STRARG(v->name));
        t->variant[t->nvariants++] = v;
    }
    return t;
}

/* Makes `Red` available for `Color.Red`, unless the name means something else. */
static void add_variants(Module *m, Type *t) {
    for (int i = 0; i < t->nvariants; i++) {
        Variant *v = t->variant[i];
        Value *old = symtab_get(&m->names, v->name);
        if (old && old->decl->kind == D_VARIANT) {
            if (old->decl->value.var->type == t) continue;
            if (!m->started) {
                old->decl->ambiguous = true;
                continue;
            }
        } else if (old) {
            continue;
        }
        symtab_set(&m->names, v->name, v_obj(decl_new(m, D_VARIANT, v->name, t->node, v_obj(v))));
    }
}

static void attach_method(Type *t, Str *name, Value v) {
    Value *old = symtab_get(&t->methods, name);
    if (old && old->tag == T_FN && v.tag == T_FN && old->fn->p->has_self != v.fn->p->has_self) {
        symtab_set(&t->statics, name, v.fn->p->has_self ? *old : v); /* `File.write(...)` and `file.write(...)` */
        if (!v.fn->p->has_self) return;
    }
    symtab_set(&t->methods, name, v);
    if (v.tag != T_FN || (t->kind != TY_STRUCT && t->kind != TY_ENUM)) return;
    if (name == vm.s_eq || name == vm.s_compare) {
        Node *fn = v.fn->p->node, *other = fn->n > 1 ? fn->list[1]->a : NULL;
        if (other && other->kind == N_TNAME && str_is(other->name, "any")) t->mixed = true;
    }
    if (name == vm.s_eq) t->m_eq = v.fn;
    if (name == vm.s_compare) t->m_compare = v.fn;
    if (name == vm.s_hash) t->m_hash = v.fn;
    if (name == vm.s_clone) t->m_clone = v.fn;
}

static bool has_trait(Type *t, Type *trait) {
    for (int i = 0; i < t->ntraits; i++)
        if (t->traits[i] == trait) return true;
    return false;
}

/* Records that a type implements a trait and inherits its default methods. */
static void implement(Type *t, Type *trait) {
    if (!has_trait(t, trait)) {
        t->traits = xrealloc(t->traits, (size_t)(t->ntraits + 1) * sizeof(Type *));
        t->traits[t->ntraits++] = trait;
    }
    for (uint32_t i = 0; i < trait->methods.cap; i++) {
        Str *name = trait->methods.keys[i];
        if (name && !symtab_get(&t->methods, name)) attach_method(t, name, trait->methods.vals[i]);
    }
    if (trait == vm.t_printable && (t->kind == TY_STRUCT || t->kind == TY_ENUM)) {
        Value *print = symtab_get(&t->methods, vm.s_print);
        if (print && print->tag == T_FN) t->display = print->fn;
    }
}

static Decl *declare_const(Module *m, Node *n, Type *owner, Node *generics) {
    Decl *d = decl_new(m, D_CONST, n->name, n, v_unset());
    if (is_literal(n->c) && !n->b) {
        d->value = n->c->val;
        return d;
    }
    d->state = DS_PENDING;
    d->init = closure_new(proto_for(m, n->name, n, owner, generics), 0);
    return d;
}

static void declare_members(Module *m, Node *owner_node, Type *t, Node *generics) {
    for (int i = 0; i < owner_node->n; i++) {
        Node *f = owner_node->list[i];
        Value v;
        if (f->kind == N_CONST) v = v_obj(declare_const(m, f, t, generics));
        else if (f->kind == N_FN && (f->c || f->flags & NF_EXTERN)) v = v_obj(declare_fn(m, f, t, generics));
        else continue; /* a method that implementations have to provide */
        Value *old = symtab_get(&t->methods, f->name);
        if (old && !m->started) {
            Node *other = old->tag == T_FN ? old->fn->p->node : old->decl->node;
            Module *from = old->tag == T_FN ? old->fn->p->module : old->decl->module;
            Type *of = old->tag == T_FN ? old->fn->p->owner : NULL;
            bool both = old->tag == T_FN && f->kind == N_FN && old->fn->p->has_self != (bool)(f->flags & NF_SELF);
            if (from == m && of == t && other && !both) {
                diag_add(&m->diags, "E101", m->src, f->pos, f->end, NULL, "`%.*s.%.*s` is already defined",
                         STRARG(t->name), STRARG(f->name));
                continue;
            }
        }
        attach_method(t, f->name, v);
    }
}

static Type *eval_or_report(Module *m, Node *t, Node *generics, const char *what) {
    TypeCtx c = {.m = m, .generics = {generics}};
    Type *r = type_eval(&c, t);
    if (r) return r->kind == TY_APPLIED ? r->base : r;
    diag_add(&m->diags, "E102", m->src, t->pos, t->end, NULL, "unknown %s `%.*s`", what, (int)(t->end - t->pos), m->src->text + t->pos);
    return NULL;
}

/* `@derive(Json)` implements a trait with nothing but its default methods. */
static void derive(Module *m, Type *t, Node *attrs) {
    static const char *const builtin[] = {"Eq", "Ord", "Hash", "Clone", "Copy", "Debug", "Default", "Send", "Sync"};
    for (int i = 0; attrs && i < attrs->n; i++) {
        Node *a = attrs->list[i];
        if (str_is(a->name, "transparent") && t->nfields) t->transparent = true;
        if (!str_is(a->name, "derive")) continue;
        for (int j = 0; j < a->n; j++) {
            Node *name = a->list[j];
            bool known = false;
            for (int k = 0; k < COUNT_OF(builtin); k++)
                known |= name->kind == N_NAME && str_is(name->name, builtin[k]);
            if (known) continue; /* every type can be compared, hashed and copied */
            Decl *d = resolve_path(m, name);
            if (d && d->kind == D_MODULE) {
                Value *v = symtab_get(&d->value.mod->names, name->name);
                d = v ? v->decl : NULL;
            }
            Value v = d ? decl_value(d) : v_unset();
            if (v.tag != T_TYPE || v.type->kind != TY_TRAIT)
                diag_add(&m->diags, "E102", m->src, name->pos, name->end, NULL, "unknown trait `%.*s`",
                         (int)(name->end - name->pos), m->src->text + name->pos);
            else
                implement(t, v.type);
        }
    }
}

/* Conversions of field values can only be computed once every module of an
 * import cycle has declared its names, so types wait in this list. */
static Type **unfinished;
static int nunfinished, capunfinished, declaring;

static void finish_later(Type *t) {
    if (nunfinished == capunfinished) {
        capunfinished = capunfinished ? capunfinished * 2 : 64;
        unfinished = xrealloc(unfinished, (size_t)capunfinished * sizeof *unfinished);
    }
    unfinished[nunfinished++] = t;
}

static void finish_fields(Type *t, Field *f, int n, bool *coerces) {
    Module *m = t->module;
    TypeCtx c = {.m = m, .generics = {t->node->a}, .self = t};
    for (int i = 0; i < n; i++) {
        if (!f[i].type_node) continue;
        c.unknown = NULL;
        f[i].coerce = type_coerce(type_eval(&c, f[i].type_node));
        if (c.unknown)
            diag_add(&m->diags, "E102", m->src, c.unknown->pos, c.unknown->end, NULL, "unknown type `%.*s`", STRARG(c.unknown->name));
        if (f[i].coerce) *coerces = true;
        if (f[i].has_default == DEF_CODE) {
            Node *def = f[i].def.fn->p->node->b;
            Value v = def->val;
            if (def->kind == N_NONE || is_literal(def)) {
                if (def->kind == N_NONE) v = v_none();
                if (!coerce_value(&v, f[i].coerce)) continue;
                f[i].has_default = DEF_CONST;
                f[i].def = v;
            }
        }
    }
}

static void finish_types(void) {
    for (int i = 0; i < nunfinished; i++) {
        Type *t = unfinished[i];
        finish_fields(t, t->field, t->nfields, &t->coerces);
        for (int j = 0; j < t->nvariants; j++)
            finish_fields(t, t->variant[j]->field, (int)t->variant[j]->h.aux, &t->variant[j]->coerces);
    }
    nunfinished = 0;
}

/* ------------------------------------------------------------------ */
/* Imports                                                             */
/* ------------------------------------------------------------------ */

static void add_import(Module *m, Module *other) {
    for (int i = 0; i < m->nimports; i++)
        if (m->imports[i] == other) return;
    m->imports = xrealloc(m->imports, (size_t)(m->nimports + 1) * sizeof(Module *));
    m->imports[m->nimports++] = other;
}

static Module *import(Module *m, Str *name) {
    Module *other = module_load(name, m);
    if (!other) return NULL;
    module_declare(other);
    add_import(m, other);
    return other;
}

static Str *join_path(Node **parts, int n) {
    SB b = {0};
    for (int i = 0; i < n; i++) {
        if (i) sb_putc(&b, '.');
        sb_putstr(&b, parts[i]->name);
    }
    Str *s = str_intern(b.data, (int64_t)b.len);
    sb_free(&b);
    return s;
}

static void bind_import(Module *m, Str *name, Decl *d) {
    Value *old = symtab_get(&m->names, name);
    if (d->kind == D_MODULE) { /* `use axstd.str` must not hide the type `str` */
        Value *v = symtab_get(&vm.core->names, name);
        if (v && v->decl->kind == D_TYPE && v->decl->value.type->kind == TY_BUILTIN) return;
    }
    if (old && old->decl->module == m && old->decl->kind != D_VARIANT && old->decl->kind != D_MODULE) return;
    symtab_set(&m->names, name, v_obj(d));
    if (d->kind == D_TYPE && d->value.tag == T_TYPE && d->value.type->kind == TY_ENUM) add_variants(m, d->value.type);
}

static void unresolved(Module *m, Node *at, const char *fmt, Str *a, Str *b) {
    char msg[256];
    snprintf(msg, sizeof msg, fmt, (int)SLEN(a), a->data, b ? (int)SLEN(b) : 0, b ? b->data : "");
    diag_add(&m->diags, "E200", m->src, at->pos, at->end, NULL, "%s", msg);
}

static void declare_use(Module *m, Node *use) {
    Str *whole = join_path(use->list, use->n);
    if (use->a) { /* use module.{ A, B as C } */
        Module *from = str_is(whole, "axstd") ? NULL : import(m, whole);
        for (int i = 0; i < use->a->n; i++) {
            Node *item = use->a->list[i];
            Str *name = item->a ? item->a->name : item->name;
            Value *v = from ? symtab_get(&from->names, item->name) : NULL;
            /* `use Collections.{ Vec }`: the library also offers what is built in */
            if (!v && from && from->is_std) v = symtab_get(&vm.core->names, item->name);
            if (v) {
                bind_import(m, name, v->decl);
                continue;
            }
            SB b = {0};
            sb_printf(&b, "%.*s.%.*s", STRARG(whole), STRARG(item->name));
            Module *sub = import(m, str_intern(b.data, (int64_t)b.len));
            sb_free(&b);
            if (sub) {
                bind_import(m, name, decl_new(m, D_MODULE, name, use, v_obj(sub)));
            } else if (from) {
                unresolved(m, item, "module `%.*s` has no member `%.*s`", whole, item->name);
            } else {
                unresolved(m, use, "cannot find a module named `%.*s`", whole, NULL);
                return;
            }
        }
        return;
    }
    Node *last = use->list[use->n - 1];
    Str *name = use->name ? use->name : last->name;
    Module *mod = import(m, whole);
    if (mod) {
        if (mod != vm.core || use->name) bind_import(m, name, decl_new(m, D_MODULE, name, use, v_obj(mod)));
        return;
    }
    if (use->n > 1) { /* use module.member */
        Module *from = import(m, join_path(use->list, use->n - 1));
        Value *v = from ? symtab_get(&from->names, last->name) : NULL;
        if (v) {
            bind_import(m, name, v->decl);
            return;
        }
        if (from) {
            unresolved(m, last, "module `%.*s` has no member `%.*s`", from->name, last->name);
            return;
        }
    }
    unresolved(m, use, "cannot find a module named `%.*s`", whole, NULL);
}

/* ------------------------------------------------------------------ */
/* Declaring a module                                                  */
/* ------------------------------------------------------------------ */

static void declare_variables(Module *m, Node *pattern, Node *let) {
    if (pattern->kind == N_PBIND || (pattern->kind == N_PREST && pattern->name)) {
        Decl *d = decl_new(m, D_LET, pattern->name, let, v_unset());
        d->state = DS_PENDING;
        d->is_mut = (let->flags | pattern->flags) & NF_MUT;
        if (m->is_std) d->init = closure_new(proto_for(m, d->name, let, NULL, NULL), 0);
        add_name(m, pattern->name, d, pattern);
    }
    if (pattern->a && pattern->kind == N_NAMED) declare_variables(m, pattern->a, let);
    for (int i = 0; i < pattern->n; i++) declare_variables(m, pattern->list[i], let);
}

void module_declare_items(Module *m, Node **items, int n) {
    vm.immortal++;
    declaring++;
    /* first the names, so that declarations can refer to each other ... */
    for (int i = 0; i < n; i++) {
        Node *it = items[i];
        Type *t = NULL;
        switch (it->kind) {
        case N_FN: add_name(m, it->name, decl_new(m, D_FN, it->name, it, v_obj(declare_fn(m, it, NULL, NULL))), it); break;
        case N_CONST: add_name(m, it->name, declare_const(m, it, NULL, NULL), it); break;
        case N_LET: declare_variables(m, it->a, it); break;
        case N_STRUCT: t = declare_struct(m, it); break;
        case N_ENUM: t = declare_enum(m, it); break;
        case N_TRAIT:
            t = type_new(TY_TRAIT, it->name, m);
            t->node = it;
            if (m == vm.core && str_is(it->name, "Printable")) vm.t_printable = t;
            declare_members(m, it, t, it->a);
            break;
        case N_ALIAS: {
            Decl *d = decl_new(m, D_TYPE, it->name, it, v_unset());
            d->state = DS_PENDING;
            add_name(m, it->name, d, it);
            break;
        }
        case N_EXTERN:
            for (int j = 0; j < it->n; j++) {
                Node *f = it->list[j];
                if (f->kind != N_FN) continue;
                f->flags &= (uint16_t)~NF_EXTERN;
                Closure *c = declare_fn(m, f, NULL, NULL);
                f->flags |= NF_EXTERN;
                ffi_bind(c->p, it->name);
                add_name(m, f->name, decl_new(m, D_FN, f->name, f, v_obj(c)), f);
            }
            break;
        default: break;
        }
        if (t) {
            add_name(m, it->name, decl_new(m, D_TYPE, it->name, it, v_obj(t)), it);
            if (t->kind != TY_TRAIT) finish_later(t);
        }
    }
    /* ... then the imports ... */
    for (int i = 0; i < n; i++)
        if (items[i]->kind == N_USE) declare_use(m, items[i]);
    for (int i = 0; i < n; i++) {
        if (items[i]->kind != N_ENUM) continue;
        Value *v = symtab_get(&m->names, items[i]->name);
        if (v && v->decl->node == items[i]) add_variants(m, v->decl->value.type);
    }
    /* ... then methods: first explicit ones, which win over inherited ones. */
    for (int i = 0; i < n; i++) {
        if (items[i]->kind != N_IMPL) continue;
        Type *t = eval_or_report(m, items[i]->a, items[i]->c, "type");
        if (t) declare_members(m, items[i], t, items[i]->c);
    }
    for (int i = 0; i < n; i++) {
        Node *it = items[i];
        if (it->kind == N_IMPL && it->b) {
            TypeCtx c = {.m = m, .generics = {it->c}};
            Type *t = type_eval(&c, it->a), *trait = eval_or_report(m, it->b, it->c, "trait");
            if (t && t->kind == TY_APPLIED) t = t->base;
            if (t && trait) implement(t, trait);
        } else if ((it->kind == N_STRUCT || it->kind == N_ENUM) && it->d) {
            Value *v = symtab_get(&m->names, it->name);
            if (v && v->decl->node == it) derive(m, v->decl->value.type, it->d);
        }
    }
    if (--declaring == 0) finish_types();
    vm.immortal--;
}

bool module_declare(Module *m) {
    if (m->state == MOD_PARSED) {
        m->state = MOD_DECLARING;
        module_declare_items(m, m->ast->list, m->ast->n);
        m->state = MOD_READY;
        if (m->is_std && m->diags.n) { /* a bug in the library itself */
            module_check_errors(m);
            exit(70);
        }
    }
    return m->diags.n == 0;
}

Value decl_value(Decl *d) {
    if (d->state == DS_READY) return d->value;
    if (d->state == DS_RUNNING) vm_panic("the definition of `%.*s` depends on itself", STRARG(d->name));
    if (!d->init && d->kind == D_LET) vm_panic("`%.*s` is used before it is initialized", STRARG(d->name));
    d->state = DS_RUNNING;
    if (d->kind == D_TYPE) { /* an alias */
        TypeCtx c = {.m = d->module, .generics = {d->node->a}};
        Type *t = type_eval(&c, d->node->b);
        if (c.unknown)
            diag_add(&d->module->diags, "E102", d->module->src, c.unknown->pos, c.unknown->end, NULL,
                     "unknown type `%.*s`", STRARG(c.unknown->name));
        d->value = v_obj(t ? t : vm.t_any);
        d->state = DS_READY;
        return d->value;
    }
    Value v = vm_call(v_obj(d->init), 0, NULL);
    d->value = v;
    d->state = DS_READY;
    return v;
}

Decl *module_get(Module *m, const char *name) {
    Value *v = symtab_get(&m->names, str_intern_c(name));
    return v ? v->decl : NULL;
}

Value module_value(Module *m, const char *name) {
    Decl *d = module_get(m, name);
    return d ? decl_value(d) : v_unset();
}

/* Library names that need no `use`. */
static const struct {
    const char *name, *module, *member;
} prelude[] = {
    {"Math", "math", NULL},       {"Json", "json", NULL},
    {"Process", "process", NULL}, {"File", "io", "File"},
    {"App", "cli", "App"},        {"HttpClient", "http", "HttpClient"},
    {"TcpListener", "net", "TcpListener"}, {"TcpStream", "net", "TcpStream"},
};

Decl *lookup_decl(Module *m, const Str *name) {
    Value *v = symtab_get(&m->names, name);
    if (!v || v->decl->kind == D_VARIANT) { /* a variant named `Map` does not hide the type */
        Value *common = symtab_get(&vm.core->names, name);
        if (common) v = common;
    }
    if (v) return v->decl;
    for (int i = 0; i < COUNT_OF(prelude); i++) {
        if (!str_is(name, prelude[i].name)) continue;
        vm.immortal++;
        Module *from = import(m, str_intern_c(prelude[i].module));
        Decl *d = NULL;
        if (from && !prelude[i].member) {
            d = decl_new(m, D_MODULE, str_intern_str((Str *)name), NULL, v_obj(from));
            symtab_set(&m->names, d->name, v_obj(d));
        } else if (from) {
            d = module_get(from, prelude[i].member);
        }
        vm.immortal--;
        return d;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Finding and loading modules                                         */
/* ------------------------------------------------------------------ */

/* `C:` at the beginning of a path */
static bool has_drive(const char *path) {
#ifdef _WIN32
    return path[0] && path[1] == ':';
#else
    (void)path;
    return false;
#endif
}

static bool is_absolute(const char *path) {
    return path[0] == '/' || path[0] == '\\' || has_drive(path);
}

/* Joins two paths and removes `.` and `..` components. Always uses `/`. */
char *path_join(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    char *out = xmalloc(la + lb + 2);
    size_t n = 0;
    if (!is_absolute(b) && la) {
        memcpy(out, a, la);
        n = la;
        out[n++] = '/';
    }
    memcpy(out + n, b, lb);
    n += lb;
    out[n] = 0;
    size_t root = 0, w;
    for (size_t i = 0; i < n; i++)
        if (out[i] == '\\') out[i] = '/';
    if (has_drive(out)) root = out[2] == '/' ? 3 : 2;
    else while (out[root] == '/' && root < 2) root++;
    w = root;
    for (size_t i = root; i < n;) {
        size_t e = i;
        while (e < n && out[e] != '/') e++;
        size_t len = e - i;
        if (len == 0 || (len == 1 && out[i] == '.')) {
            /* nothing */
        } else if (len == 2 && out[i] == '.' && out[i + 1] == '.' && w > root &&
                   !(w - root >= 2 && out[w - 1] == '.' && out[w - 2] == '.' && (w - root == 2 || out[w - 3] == '/'))) {
            while (w > root && out[w - 1] != '/') w--;
            if (w > root) w--;
        } else {
            if (w > root) out[w++] = '/';
            memmove(out + w, out + i, len);
            w += len;
        }
        i = e + 1;
    }
    if (w == 0) out[w++] = '.';
    out[w] = 0;
    return out;
}

static bool bundled; /* a module of a compiled program looks for others */

static char *dir_name(const char *path) {
    const char *end = path + strlen(path);
    while (end > path && end[-1] != '/' && end[-1] != '\\') end--;
    size_t n = (size_t)(end - path);
    if (n > 1) n--;
    char *out = xmalloc(n + 1);
    memcpy(out, path, n);
    out[n] = 0;
    return out;
}

static bool readable(const char *path) {
    size_t len;
    char *text = bundle_read(path, &len);
    if (text) {
        free(text);
        return true;
    }
    if (bundled) return false; /* never pick up strange files from the current directory */
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    bool ok = fgetc(f) != EOF || !ferror(f); /* a directory opens, but cannot be read */
    fclose(f);
    return ok;
}

/* `Http.WebSocket` names the file `http/web_socket.ax`. */
static char *module_file(const Str *name, bool snake) {
    SB b = {0};
    for (int64_t i = 0; i < SLEN(name); i++) {
        char c = name->data[i];
        if (c == '.') {
            sb_putc(&b, '/');
        } else if (snake && c >= 'A' && c <= 'Z') {
            if (i > 0 && name->data[i - 1] >= 'a' && name->data[i - 1] <= 'z') sb_putc(&b, '_');
            sb_putc(&b, (char)(c + 32));
        } else {
            sb_putc(&b, c);
        }
    }
    sb_puts(&b, ".ax");
    char *out = xstrdup(sb_cstr(&b));
    sb_free(&b);
    return out;
}

static char *try_path(const char *dir, const char *file) {
    char *path = path_join(dir, file);
    if (readable(path)) return path;
    free(path);
    return NULL;
}

/* Looks next to the importing file, then in the project's `src` directory,
 * then among the packages the project depends on: those that `axpkg vendor`
 * has copied into the project, or those that `axpkg install` has unpacked. */
static char *find_local(const char *from, const char *file) {
    char *dir = dir_name(from), *found = try_path(dir, file);
    char *base = is_absolute(dir) ? xstrdup(dir) : path_join(".", dir);
    free(dir);
    const char *slash = strchr(file, '/');
    for (int depth = 0; !found && depth < 32; depth++) {
        static const char *const places[] = {"vendor", ".axon/packages"};
        for (int i = 0; i < 2 && !found; i++) {
            SB b = {0};
            if (slash) sb_printf(&b, "%s/%.*s/src/%s", places[i], (int)(slash - file), file, slash + 1);
            else sb_printf(&b, "%s/%.*s/src/lib.ax", places[i], (int)(strlen(file) - 3), file);
            found = try_path(base, sb_cstr(&b));
            sb_free(&b);
        }
        if (!found) {
            char *manifest = try_path(base, "axon.toml");
            if (manifest) {
                char *src = path_join(base, "src");
                found = try_path(src, file);
                free(src);
            }
            free(manifest);
        }
        char *up = path_join(base, "..");
        bool top = strcmp(up, base) == 0;
        free(base);
        base = up;
        if (top) break;
    }
    free(base);
    return found;
}

#define STD_PREFIX "axstd/"

char *module_find(Str *name, Module *from) {
    size_t length;
    char *found = NULL, *source = from && bundle_complete() ? bundle_read(from->src->path, &length) : NULL;
    bundled = source != NULL;
    free(source);
    const char *std = NULL;
    Str *rest = name;
    if (SLEN(name) > 6 && memcmp(name->data, "axstd.", 6) == 0) rest = str_slice(name, 6, SLEN(name));
    char *file = module_file(rest, true);
    if (rest == name && from && !from->is_std) {
        found = find_local(from->src->path, file);
        if (!found) {
            char *exact = module_file(rest, false);
            if (strcmp(exact, file) != 0) found = find_local(from->src->path, exact);
            free(exact);
        }
        if (found && strcmp(found, from->src->path) == 0) { /* json.ax means the library with `use json` */
            free(found);
            found = NULL;
        }
    }
    if (!found) {
        size_t len;
        char *path = path_join("lib", file), *text = stdlib_read(path, &len);
        if (text) {
            std = file;
            found = xmalloc(sizeof STD_PREFIX + strlen(std));
            sprintf(found, STD_PREFIX "%s", std);
            free(text);
        }
        free(path);
    }
    free(file);
    return found;
}

Module *module_from_text(Str *name, const char *path, const char *text, size_t len, bool is_std) {
    vm.immortal++;
    Module *m = gc_new(sizeof(Module), T_MODULE);
    m->name = name;
    m->path = str_c(path);
    m->is_std = is_std;
    m->src = source_new(path, text, len);
    m->arena = xcalloc(1, sizeof(Arena));
    if (vm.nmodules == vm.capmodules) {
        vm.capmodules = vm.capmodules ? vm.capmodules * 2 : 32;
        vm.modules = xrealloc(vm.modules, (size_t)vm.capmodules * sizeof(Module *));
    }
    vm.modules[vm.nmodules++] = m;
    m->ast = parse_module(m->src, m->arena, &m->diags);
    m->state = MOD_PARSED;
    vm.immortal--;
    return m;
}

/* Conversions for modules that have not been loaded yet. */
typedef struct PathHints {
    char *path;
    Hint *hints;
    int n;
} PathHints;
static PathHints *pending;
static int npending;

void module_set_hints(const char *path, Hint *hints, int n) {
    char *key = path_join(path, "");
    int i = 0;
    while (i < npending && strcmp(pending[i].path, key) != 0) i++;
    if (i == npending) {
        pending = xrealloc(pending, (size_t)(npending + 1) * sizeof *pending);
        npending++;
    }
    pending[i] = (PathHints){key, hints, n};
}

/* The hints of a compiled program: three numbers of 4 bytes for each. */
static void read_hints(Module *m) {
    SB name = {0};
    sb_printf(&name, "%s#hints", m->src->path);
    size_t len;
    char *data = bundle_read(sb_cstr(&name), &len);
    sb_free(&name);
    if (!data) return;
    m->nhints = (int)(len / 12);
    m->hints = xcalloc((size_t)m->nhints, sizeof(Hint));
    for (int i = 0; i < m->nhints; i++) {
        uint32_t part[3] = {0};
        for (int j = 0; j < 12; j++) part[j / 4] |= (uint32_t)(uint8_t)data[12 * i + j] << (j % 4 * 8);
        m->hints[i] = (Hint){part[0], part[1], (Coerce)part[2]};
    }
    free(data);
}

void module_take_hints(Module *m) {
    m->nhints = 0;
    read_hints(m);
    char *path = path_join(m->src->path, "");
    for (int i = 0; i < npending; i++) {
        if (strcmp(pending[i].path, path) != 0) continue;
        m->hints = pending[i].hints;
        m->nhints = pending[i].n;
    }
    free(path);
}

Module *module_open(const char *path, Str *name) {
    size_t len;
    char *text = bundle_read(path, &len);
    if (!text) text = file_read_all(path, &len);
    if (!text) return NULL;
    Module *m = module_from_text(name, path, text, len, false);
    free(text);
    module_take_hints(m);
    return m;
}

static bool compile_all(Module *m, Module ***done, int *n) {
    for (int i = 0; i < *n; i++)
        if ((*done)[i] == m) return true;
    *done = xrealloc(*done, (size_t)(*n + 1) * sizeof **done);
    (*done)[(*n)++] = m;
    bool ok = module_declare(m);
    for (int i = 0; i < m->nimports; i++)
        if (!m->imports[i]->is_std) ok = compile_all(m->imports[i], done, n) && ok;
    if (ok && !m->is_std) compile_module_code(m);
    return m->diags.n == 0 && ok;
}

bool module_compile_all(Module *m) {
    Module **done = NULL;
    int n = 0;
    bool ok = compile_all(m, &done, &n);
    free(done);
    return ok;
}

Module *module_load(Str *name, Module *from) {
    char *path = module_find(name, from);
    if (!path) return NULL;
    for (int i = 0; i < vm.nmodules; i++) {
        if (strcmp(vm.modules[i]->src->path, path) == 0) {
            free(path);
            return vm.modules[i];
        }
    }
    Module *m;
    if (strncmp(path, STD_PREFIX, sizeof STD_PREFIX - 1) == 0) {
        char *file = path_join("lib", path + sizeof STD_PREFIX - 1);
        size_t len;
        char *text = stdlib_read(file, &len);
        SB dotted = {0};
        for (const char *p = path + sizeof STD_PREFIX - 1; *p && strcmp(p, ".ax") != 0; p++) sb_putc(&dotted, *p == '/' ? '.' : *p);
        m = module_from_text(str_intern(dotted.data, (int64_t)dotted.len), path, text, len, true);
        sb_free(&dotted);
        free(text);
        free(file);
    } else {
        m = module_open(path, name);
    }
    free(path);
    return m;
}

/* ------------------------------------------------------------------ */
/* Start-up                                                            */
/* ------------------------------------------------------------------ */

static Type *builtin(int tag, const char *name) {
    Type *t = type_new(TY_BUILTIN, str_intern_c(name), vm.core);
    t->tag = (uint8_t)tag;
    symtab_set(&vm.core->names, t->name, v_obj(decl_new(vm.core, D_TYPE, t->name, NULL, v_obj(t))));
    return t;
}

static void alias(const char *name, Type *t) {
    Str *s = str_intern_c(name);
    symtab_set(&vm.core->names, s, v_obj(decl_new(vm.core, D_TYPE, s, NULL, v_obj(t))));
}

/* Creates the built-in types and loads lib/core.ax, which gives them methods. */
void compile_init(void) {
    static const struct {
        int tag;
        const char *name;
    } names[] = {
        {T_VOID, "void"},   {T_BOOL, "bool"},     {T_INT, "int"},     {T_I8, "int8"},     {T_I16, "int16"},
        {T_I32, "int32"},   {T_U8, "uint8"},      {T_U16, "uint16"},  {T_U32, "uint32"},  {T_U64, "uint64"},
        {T_FLOAT, "float64"}, {T_F32, "float32"}, {T_STR, "str"},     {T_VEC, "Vec"},     {T_MAP, "Map"},
        {T_TUPLE, "Tuple"}, {T_RANGE, "Range"},   {T_FN, "Function"}, {T_TYPE, "type"},   {T_MODULE, "Module"},
        {T_HANDLE, "Handle"}, {T_TASK, "Task"},   {T_CHAN, "Channel"},
    };
    vm.immortal++;
    size_t len;
    char *text = stdlib_read("lib/core.ax", &len);
    if (!text) {
        fputs("axon: cannot find the standard library (lib/core.ax)\n", stderr);
        exit(70);
    }
    vm.core = module_from_text(str_intern_c("core"), STD_PREFIX "core.ax", text, len, true);
    free(text);
    vm.t_any = builtin(0, "any");
    for (int i = 0; i < COUNT_OF(names); i++) vm.types[names[i].tag] = builtin(names[i].tag, names[i].name);
    for (int k = T_I8; k <= T_U64; k++) vm.types[k]->fallback = vm.types[T_INT];
    vm.types[T_F32]->fallback = vm.types[T_FLOAT];
    vm.types[T_BOUND] = vm.types[T_VARIANT] = vm.types[T_FN];
    vm.t_option = builtin(0, "Option");
    vm.t_result = builtin(0, "Result");
    vm.types[T_NONE] = vm.t_option;
    vm.types[T_UNSET] = vm.types[T_VOID];
    builtin(0, "never");
    alias("int64", vm.types[T_INT]);
    alias("uint", vm.types[T_U64]);
    alias("float", vm.types[T_FLOAT]);
    alias("byte", vm.types[T_U8]);
    alias("rune", vm.types[T_U32]);
    alias("char", vm.types[T_STR]);
    vm.immortal--;
    module_declare(vm.core);
}
