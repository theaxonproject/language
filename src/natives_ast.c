/* natives_ast.c - syntax trees for the tools written in AXON.
 *
 * The parser is written in C and used by everything: the interpreter itself,
 * and, through this file, the type checker, the formatter, the linter and the
 * language server. A tree is converted to objects of the struct `Node` from
 * lib/axon/ast.ax; that file has to list the kinds of nodes in the same order
 * as ast.h, which is verified when a tool starts. */
#include "ast.h"

#define N(name) static int name(Value *args, int nargs, Value *ret)
#define UNUSED (void)args, (void)nargs, (void)ret
#define RETURN(v)                                                                                     \
    do {                                                                                              \
        *ret = (v);                                                                                   \
        return NR_OK;                                                                                 \
    } while (0)

static const char *const node_names[] = {
#define X(name) #name,
    NODES(X)
#undef X
};

/* The first members of the struct `Node`, in this order. */
static const char *const member[] = {"kind", "op", "flags", "pos", "end", "name", "a", "b", "c", "d", "list", "value"};
enum { M_KIND, M_OP, M_FLAGS, M_POS, M_END, M_NAME, M_A, M_B, M_C, M_D, M_LIST, M_VALUE };

typedef struct Converter {
    Type *node, *kinds;
    Value nothing; /* stands for a missing child */
    bool bodies;   /* include the bodies of functions */
} Converter;

static void check_layout(Type *node, Type *kinds) {
    static Type *checked;
    if (checked == node) return;
    bool ok = node->kind == TY_STRUCT && kinds->kind == TY_ENUM && node->nfields >= COUNT_OF(member) && kinds->nvariants == N_COUNT + 1;
    for (int i = 0; ok && i < COUNT_OF(member); i++) ok = str_is(node->field[i].name, member[i]);
    for (int i = 0; ok && i < N_COUNT; i++) {
        const Str *name = kinds->variant[i]->name;
        ok = SLEN(name) == (int64_t)strlen(node_names[i]);
        for (int64_t j = 0; ok && j < SLEN(name); j++) ok = (name->data[j] | 32) == (node_names[i][j] | 32);
        if (!ok) vm_panic("lib/axon/ast.ax does not match src/ast.h: `%.*s` should be `%s`", STRARG(name), node_names[i]);
    }
    if (!ok) vm_panic("lib/axon/ast.ax does not match src/ast.h");
    checked = node;
}

static Value op_text(const Node *n) {
    if (n->kind == N_BIN || n->kind == N_ASSIGN) return v_str(str_intern_c(token_name(n->op)));
    if ((n->kind == N_INT || n->kind == N_FLOAT) && n->op) return v_str(vm.types[n->op]->name);
    return v_str(vm.empty);
}

static Value convert_node(const Converter *c, const Node *n) {
    if (!n) return c->nothing;
    Struct *s = struct_new(c->node);
    s->f[M_KIND] = c->kinds->variant[n->kind]->unit;
    s->f[M_OP] = op_text(n);
    bool skip = !c->bodies && n->kind == N_FN && n->c && n->b;
    s->f[M_FLAGS] = v_int(n->flags | (skip ? 1 << 16 : 0)); /* ast.OMITTED: there is a body */
    s->f[M_POS] = v_int(n->pos);
    s->f[M_END] = v_int(n->end);
    s->f[M_NAME] = v_str(n->name ? n->name : vm.empty);
    s->f[M_A] = convert_node(c, n->a);
    s->f[M_B] = convert_node(c, n->b);
    s->f[M_C] = skip ? c->nothing : convert_node(c, n->c);
    s->f[M_D] = convert_node(c, n->d);
    Vec *list = vec_new(n->n);
    for (int i = 0; i < n->n; i++) vec_push(list, convert_node(c, n->list[i]));
    s->f[M_LIST] = v_obj(list);
    s->f[M_VALUE] = n->kind == N_TUPGET ? v_int(n->op) : n->val.tag == T_UNSET ? v_none() : n->val;
    for (int i = M_VALUE + 1; i < c->node->nfields; i++)
        s->f[i] = c->node->field[i].has_default == DEF_CONST ? c->node->field[i].def : v_none();
    return v_obj(s);
}

/* (code, message, help or "", start, end) */
static Value diag_values(const Diags *d) {
    Vec *out = vec_new(d->n);
    for (int i = 0; i < d->n; i++) {
        Tuple *t = tuple_new(5);
        t->v[0] = v_str(str_intern_c(d->v[i].code));
        t->v[1] = v_str(d->v[i].message);
        t->v[2] = v_str(d->v[i].help ? d->v[i].help : vm.empty);
        t->v[3] = v_int(d->v[i].pos);
        t->v[4] = v_int(d->v[i].end);
        vec_push(out, v_obj(t));
    }
    return v_obj(out);
}

static void source_free(Source *s) {
    free(s->path);
    free(s->text);
    free(s->lines);
    free(s);
}

/* ast.parse_text(text, node_type, kind_type, nothing, bodies) -> (Node, diagnostics) */
N(ast_parse) {
    UNUSED;
    Converter c = {args[1].type, args[2].type, args[3], args[4].i};
    check_layout(c.node, c.kinds);
    Source *src = source_new("", args[0].s->data, (size_t)SLEN(args[0].s));
    Arena arena = {0};
    Diags diags = {0};
    Node *tree = parse_module(src, &arena, &diags);
    Tuple *t = tuple_new(2);
    t->v[0] = convert_node(&c, tree);
    t->v[1] = diag_values(&diags);
    free(diags.v);
    arena_free(&arena);
    source_free(src);
    RETURN(v_obj(t));
}

/* ast.tokenize(text, comments) -> (Vec((kind, start, end)), diagnostics) */
N(ast_tokenize) {
    UNUSED;
    static const char *const kinds[] = {
#define X(name, text) #name,
        TOKENS(X)
#undef X
    };
    static Str *names[TK_COUNT];
    Source *src = source_new("", args[0].s->data, (size_t)SLEN(args[0].s));
    Tokens toks = {0};
    Diags diags = {0};
    lex(src, 0, src->len, false, args[1].i, &toks, &diags);
    Vec *out = vec_new(toks.n);
    for (int i = 0; i < toks.n; i++) {
        int k = toks.v[i].kind;
        if (!names[k]) {
            char buf[32];
            size_t n = strlen(kinds[k]);
            for (size_t j = 0; j <= n; j++) buf[j] = (char)(kinds[k][j] >= 'A' && kinds[k][j] <= 'Z' ? kinds[k][j] + 32 : kinds[k][j]);
            names[k] = str_intern_c(k >= TK_LPAREN ? token_name(k) : buf);
        }
        Tuple *t = tuple_new(3);
        t->v[0] = v_str(names[k]);
        t->v[1] = v_int(toks.v[i].pos);
        t->v[2] = v_int(toks.v[i].end);
        vec_push(out, v_obj(t));
    }
    Tuple *t = tuple_new(2);
    t->v[0] = v_obj(out);
    t->v[1] = diag_values(&diags);
    free(toks.v);
    free(diags.v);
    source_free(src);
    RETURN(v_obj(t));
}

/* ast.render(code, message, help, path, text, start, end, color) -> str */
N(ast_render) {
    UNUSED;
    char *path = str_cstr(args[3].s);
    Source *src = SLEN(args[3].s) ? source_new(path, args[4].s->data, (size_t)SLEN(args[4].s)) : NULL;
    Diag d = {.code = str_intern_str(args[0].s)->data, .message = args[1].s, .help = SLEN(args[2].s) ? args[2].s : NULL,
              .src = src, .pos = (uint32_t)args[5].i, .end = (uint32_t)args[6].i};
    SB b = {0};
    diag_render(&b, &d, args[7].i);
    if (src) source_free(src);
    free(path);
    RETURN(v_str(sb_finish(&b)));
}

/* ast.title(code) -> str: what a kind of error is about */
N(ast_title) { UNUSED; RETURN(v_str(str_intern_c(diag_title(str_intern_str(args[0].s)->data)))); }

/* ast.find_module(name, from: str) -> str?: the path of the file that an
 * import refers to; "" as the origin looks only into the standard library */
N(ast_find_module) {
    UNUSED;
    Module from = {.is_std = SLEN(args[1].s) == 0};
    Source src = {.path = str_cstr(args[1].s)};
    from.src = &src;
    char *path = module_find(str_intern_str(args[0].s), &from);
    free(src.path);
    if (!path) RETURN(v_none());
    Str *s = str_c(path);
    free(path);
    RETURN(v_some(v_str(s)));
}

static const NativeDef defs[] = {
    {"axon.ast.parse_text", ast_parse},   {"axon.ast.tokenize", ast_tokenize},       {"axon.ast.render", ast_render},
    {"axon.ast.title", ast_title},        {"axon.ast.find_module", ast_find_module}, {NULL, NULL},
};

void natives_ast_init(void) { natives_register(defs); }
