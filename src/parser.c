/* parser.c - tokens to syntax trees: a recursive-descent parser with
 * precedence climbing for binary operators.
 *
 * After a syntax error the parser skips to the next statement and goes on, so
 * one run reports every mistake and editors get a usable tree for a file that
 * is being edited. */
#include "ast.h"

#define MAX_ERRORS 25
#define MAX_NESTING 400

typedef struct ArenaChunk {
    struct ArenaChunk *next;
} ArenaChunk;

void *arena_alloc(Arena *a, size_t size) {
    size = (size + 15) & ~(size_t)15;
    if ((size_t)(a->end - a->pos) < size) {
        size_t n = size > 65536 ? size : 65536;
        ArenaChunk *c = xcalloc(1, n + 16);
        c->next = a->chunks;
        a->chunks = c;
        a->pos = (char *)c + 16;
        a->end = a->pos + n;
    }
    void *p = a->pos;
    a->pos += size;
    return p;
}

void arena_free(Arena *a) {
    for (ArenaChunk *c = a->chunks, *next; c; c = next) {
        next = c->next;
        free(c);
    }
    *a = (Arena){0};
}

typedef struct Parser {
    Source *src;
    Arena *arena;
    Diags *diags;
    Tokens toks;
    int at;
    Node **scratch; /* nodes of the lists being built */
    int nscratch, capscratch;
    int nesting;
    jmp_buf *recover;
} Parser;

static Node *parse_expr(Parser *p);
static Node *parse_binary(Parser *p, int min);
static Node *parse_unary(Parser *p);
static Node *parse_type(Parser *p);
static Node *parse_type_core(Parser *p);
static Node *parse_pattern(Parser *p);
static Node *parse_block(Parser *p);
static Node *parse_statement(Parser *p);
static Node *parse_inline_statement(Parser *p);
static Node *parse_fn(Parser *p, Node *attrs);

/* ------------------------------------------------------------------ */
/* Tokens, nodes, lists, errors                                        */
/* ------------------------------------------------------------------ */

static Token *tok(Parser *p) { return &p->toks.v[p->at]; }
static int kind(Parser *p) { return p->toks.v[p->at].kind; }
static int kind_at(Parser *p, int offset) {
    int i = p->at + offset;
    return p->toks.v[i < p->toks.n ? i : p->toks.n - 1].kind;
}
static uint32_t prev_end(Parser *p) { return p->at ? p->toks.v[p->at - 1].end : 0; }

static Token *advance(Parser *p) {
    Token *t = tok(p);
    if (p->at < p->toks.n - 1) p->at++;
    return t;
}

static bool accept(Parser *p, int k) {
    if (kind(p) != k) return false;
    advance(p);
    return true;
}

static Node *node_at(Parser *p, int k, uint32_t pos) {
    Node *n = arena_alloc(p->arena, sizeof(Node));
    n->kind = (uint8_t)k;
    n->pos = pos;
    n->end = pos;
    return n;
}

static Node *node(Parser *p, int k) { return node_at(p, k, tok(p)->pos); }

static Node *finish(Parser *p, Node *n) {
    n->end = prev_end(p);
    if (n->end < n->pos) n->end = n->pos;
    return n;
}

static int list_begin(Parser *p) { return p->nscratch; }

static void list_add(Parser *p, Node *n) {
    if (p->nscratch == p->capscratch) {
        p->capscratch = p->capscratch ? p->capscratch * 2 : 256;
        p->scratch = xrealloc(p->scratch, (size_t)p->capscratch * sizeof(Node *));
    }
    p->scratch[p->nscratch++] = n;
}

static void list_end(Parser *p, int start, Node *owner) {
    owner->n = p->nscratch - start;
    if (owner->n) {
        owner->list = arena_alloc(p->arena, (size_t)owner->n * sizeof(Node *));
        memcpy(owner->list, p->scratch + start, (size_t)owner->n * sizeof(Node *));
    }
    p->nscratch = start;
}

static NORETURN void fail_at(Parser *p, const char *code, uint32_t pos, uint32_t end, const char *help,
                             const char *fmt, ...) {
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    diag_add(p->diags, code, p->src, pos, end > pos ? end : pos + 1, help ? str_c(help) : NULL, "%s", msg);
    longjmp(*p->recover, 1);
}

static const char *describe(Parser *p, char *buf, size_t size) {
    Token *t = tok(p);
    if (t->kind == TK_NEWLINE || t->kind == TK_EOF || t->kind == TK_INDENT || t->kind == TK_DEDENT)
        snprintf(buf, size, "%s", token_name(t->kind));
    else
        snprintf(buf, size, "`%.*s`", (int)(t->end - t->pos > 40 ? 40 : t->end - t->pos), p->src->text + t->pos);
    return buf;
}

static NORETURN void unexpected(Parser *p, const char *wanted, const char *help) {
    char buf[64];
    Token *t = tok(p);
    if (t->kind == TK_ERROR) longjmp(*p->recover, 1); /* the lexer reported it */
    fail_at(p, "E050", t->pos, t->end, help, "expected %s but found %s", wanted, describe(p, buf, sizeof buf));
}

static Token *expect(Parser *p, int k) {
    if (kind(p) != k) {
        char wanted[32];
        snprintf(wanted, sizeof wanted, k == TK_NAME || k <= TK_ERROR ? "%s" : "`%s`", token_name(k));
        unexpected(p, k == TK_NAME ? "a name" : wanted, NULL);
    }
    return advance(p);
}

/* A name where keywords are allowed too: after `.` or before `:`. */
static Str *expect_member(Parser *p) {
    if (kind(p) != TK_NAME && kind(p) < TK_FIRST_KEYWORD) unexpected(p, "a name", NULL);
    return advance(p)->name;
}

static Str *expect_name(Parser *p, const char *what) {
    if (kind(p) >= TK_FIRST_KEYWORD) {
        Token *t = tok(p);
        fail_at(p, "E050", t->pos, t->end, "choose a different name", "`%.*s` is a keyword and cannot name %s",
                STRARG(t->name), what);
    }
    if (kind(p) != TK_NAME) unexpected(p, what, NULL);
    return advance(p)->name;
}

static void enter_nesting(Parser *p) {
    if (++p->nesting > MAX_NESTING) fail_at(p, "E050", tok(p)->pos, tok(p)->end, "split it into smaller pieces", "the code is nested too deeply");
}

static void skip_newlines(Parser *p) {
    while (accept(p, TK_NEWLINE)) {}
}

static bool after_block(Parser *p) { return p->at > 0 && p->toks.v[p->at - 1].kind == TK_DEDENT; }

/* A statement ends at a line break, or right behind an indented block. */
static void end_statement(Parser *p) {
    if (accept(p, TK_NEWLINE) || after_block(p) || kind(p) == TK_DEDENT || kind(p) == TK_EOF) return;
    char buf[64];
    if (kind(p) == TK_ERROR) longjmp(*p->recover, 1);
    const char *help = NULL;
    if (kind(p) == TK_ASSIGN) help = "use `==` to compare; `let` introduces a new variable";
    fail_at(p, "E050", tok(p)->pos, tok(p)->end, help, "expected the end of the statement but found %s",
            describe(p, buf, sizeof buf));
}

/* Skips the rest of a broken statement, including the block it introduces. */
static void synchronize(Parser *p) {
    int depth = 0;
    for (;;) {
        int k = kind(p);
        if (k == TK_EOF) return;
        if (k == TK_DEDENT) {
            if (depth == 0) return;
            advance(p);
            if (--depth == 0) return;
            continue;
        }
        advance(p);
        if (k == TK_INDENT) depth++;
        if (k == TK_NEWLINE && depth == 0 && kind(p) != TK_INDENT) return;
    }
}

/* Runs a parsing function; after a syntax error returns an N_ERROR node. */
static Node *guarded(Parser *p, Node *(*fn)(Parser *)) {
    jmp_buf here, *outer = p->recover;
    int start = p->at, scratch = p->nscratch, nesting = p->nesting;
    Node *result;
    if (setjmp(here) == 0) {
        p->recover = &here;
        result = fn(p);
    } else {
        p->nscratch = scratch;
        p->nesting = nesting;
        if (p->at == start) advance(p);
        else if (after_block(p)) p->at--;
        synchronize(p);
        result = node_at(p, N_ERROR, p->toks.v[start].pos);
        finish(p, result);
        if (p->diags->n >= MAX_ERRORS) p->at = p->toks.n - 1;
    }
    p->recover = outer;
    return result;
}

/* ------------------------------------------------------------------ */
/* Literals                                                            */
/* ------------------------------------------------------------------ */

static int suffix_kind(const char *s, size_t n) {
    static const struct {
        const char *name;
        int kind;
    } table[] = {{"i8", T_I8},   {"i16", T_I16}, {"i32", T_I32}, {"i64", T_INT},   {"int", T_INT},
                 {"u8", T_U8},   {"u16", T_U16}, {"u32", T_U32}, {"u64", T_U64},   {"uint", T_U64},
                 {"f32", T_F32}, {"f64", T_FLOAT}};
    for (int i = 0; i < COUNT_OF(table); i++)
        if (strlen(table[i].name) == n && memcmp(table[i].name, s, n) == 0) return table[i].kind;
    return 0;
}

static bool int_fits(int kind, uint64_t v, bool negative) {
    switch (kind) {
    case T_I8: return v <= 127 + (uint64_t)negative;
    case T_I16: return v <= 32767 + (uint64_t)negative;
    case T_I32: return v <= 2147483647 + (uint64_t)negative;
    case T_U8: return v <= 255;
    case T_U16: return v <= 65535;
    case T_U32: return v <= 4294967295u;
    case T_U64: return true;
    default: return v <= INT64_MAX + (uint64_t)negative;
    }
}

static Node *parse_number(Parser *p) {
    Token *t = tok(p);
    Node *n = node(p, t->kind == TK_FLOAT ? N_FLOAT : N_INT);
    char buf[128];
    size_t len = 0;
    const char *s = p->src->text + t->pos, *end = p->src->text + t->end;
    int base = 10;
    if (end - s > 2 && s[0] == '0' && !(s[1] >= '0' && s[1] <= '9') && s[1] != '_' && s[1] != '.' && (s[1] | 32) != 'e') {
        base = (s[1] | 32) == 'x' ? 16 : (s[1] | 32) == 'b' ? 2 : 8;
        s += 2;
    }
    /* a suffix is the last `_` followed by a letter (hex digits do not count) */
    for (const char *u = end - 1; u > s; u--) {
        if (*u != '_') continue;
        int k = suffix_kind(u + 1, (size_t)(end - u - 1));
        if (k) {
            n->op = (uint8_t)k;
            end = u;
        } else if (base != 16 && !(u[1] >= '0' && u[1] <= '9')) {
            fail_at(p, "E001", t->pos, t->end, "suffixes are i8 to i64, u8 to u64, f32 and f64", "unknown number suffix `%.*s`", (int)(end - u - 1), u + 1);
        }
        break;
    }
    for (; s < end && len < sizeof buf - 1; s++)
        if (*s != '_') buf[len++] = *s;
    buf[len] = 0;
    advance(p);
    if (n->kind == N_FLOAT || n->op == T_FLOAT || n->op == T_F32) {
        if (base != 10) fail_at(p, "E001", n->pos, prev_end(p), NULL, "invalid number");
        if (n->op && n->op < T_FLOAT) fail_at(p, "E001", n->pos, prev_end(p), NULL, "a number with a fraction cannot be an integer");
        n->kind = N_FLOAT;
        n->val = v_float(strtod(buf, NULL));
        if (n->op == T_F32) n->val = v_float((double)(float)n->val.f);
        return finish(p, n);
    }
    uint64_t v = 0;
    bool overflow = len == 0;
    for (size_t i = 0; i < len; i++) {
        int c = buf[i], digit = c <= '9' ? c - '0' : (c | 32) - 'a' + 10;
        if (digit < 0 || digit >= base) fail_at(p, "E001", n->pos, prev_end(p), NULL, "invalid digit `%c` in number", c);
        if (v > (UINT64_MAX - (uint64_t)digit) / (uint64_t)base) overflow = true;
        v = v * (uint64_t)base + (uint64_t)digit;
    }
    bool negative = p->at > 1 && p->toks.v[p->at - 2].kind == TK_MINUS;
    if (overflow || !int_fits(n->op ? n->op : T_INT, v, negative))
        fail_at(p, "E001", n->pos, prev_end(p), n->op ? NULL : "numbers up to 2^64 need a suffix: `18446744073709551615_u64`",
                "the number does not fit in %s", n->op ? "the type of its suffix" : "an `int`");
    n->val = v_raw(v > INT64_MAX ? T_U64 : T_INT, (int64_t)v);
    return finish(p, n);
}

/* Decodes backslash escapes. On failure *bad points at the offending one. */
bool decode_escapes(const char *s, const char *end, SB *out, const char **bad) {
    while (s < end) {
        const char *slash = memchr(s, '\\', (size_t)(end - s));
        if (!slash) slash = end;
        sb_put(out, s, (size_t)(slash - s));
        s = slash;
        if (s == end) break;
        *bad = s;
        if (++s == end) return false;
        char c = *s++;
        switch (c) {
        case 'n': sb_putc(out, '\n'); break;
        case 't': sb_putc(out, '\t'); break;
        case 'r': sb_putc(out, '\r'); break;
        case '0': sb_putc(out, '\0'); break;
        case 'a': sb_putc(out, '\a'); break;
        case 'b': sb_putc(out, '\b'); break;
        case 'f': sb_putc(out, '\f'); break;
        case 'v': sb_putc(out, '\v'); break;
        case 'e': sb_putc(out, '\033'); break;
        case '\\': case '"': case '\'': case '{': case '}': sb_putc(out, c); break;
        case '\r':
            if (s < end && *s == '\n') s++;
            break;
        case '\n': break;
        case 'x': case 'u': case 'U': {
            int want = c == 'x' ? 2 : c == 'u' ? 4 : 8, got = 0;
            bool braces = c != 'x' && s < end && *s == '{';
            uint32_t cp = 0;
            if (braces) s++, want = 6;
            for (; s < end && got < want; s++, got++) {
                int d = *s >= '0' && *s <= '9' ? *s - '0' : (*s | 32) >= 'a' && (*s | 32) <= 'f' ? (*s | 32) - 'a' + 10 : -1;
                if (d < 0) break;
                cp = cp * 16 + (uint32_t)d;
            }
            if (braces ? got == 0 || s == end || *s++ != '}' : got != want) return false;
            if (cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000)) return false;
            sb_utf8(out, cp);
            break;
        }
        default: return false;
        }
    }
    return true;
}

static Value decode_text(Parser *p, uint32_t pos, uint32_t end) {
    SB b = {0};
    const char *bad = NULL;
    if (!decode_escapes(p->src->text + pos, p->src->text + end, &b, &bad)) {
        uint32_t at = (uint32_t)(bad - p->src->text);
        sb_free(&b);
        int n = 2;
        while (at + (uint32_t)n < end && (p->src->text[at + (uint32_t)n] & 0xC0) == 0x80) n++;
        fail_at(p, "E001", at, at + (uint32_t)n, "write `\\\\` for a backslash, or use a raw string: r\"...\"",
                "invalid escape sequence `%.*s`", n, bad);
    }
    if (!utf8_valid(b.data ? b.data : "", (int64_t)b.len)) {
        sb_free(&b);
        fail_at(p, "E001", pos, end, "save the file as UTF-8", "this string is not valid UTF-8 text");
    }
    Str *s = str_intern(b.data ? b.data : "", (int64_t)b.len);
    sb_free(&b);
    return v_str(s);
}

/* Offsets of the text between the quotes. */
static void string_body(Parser *p, Token *t, int prefix, uint32_t *start, uint32_t *end) {
    const char *s = p->src->text + t->pos + prefix;
    int q = t->end - t->pos >= (uint32_t)prefix + 6 && s[1] == '"' && s[2] == '"' ? 3 : 1;
    *start = t->pos + (uint32_t)(prefix + q);
    *end = t->end - (uint32_t)q;
}

static Node *parse_string(Parser *p) {
    Token *t = tok(p);
    uint32_t start, end;
    Node *n = node(p, N_STR);
    string_body(p, t, t->kind == TK_RAWSTR, &start, &end);
    if (t->kind == TK_RAWSTR) n->val = v_str(str_intern(p->src->text + start, end - start));
    else n->val = decode_text(p, start, end);
    advance(p);
    return finish(p, n);
}

/* Finds the end of the expression in `{expression:spec}`: the matching brace
 * or a colon outside of brackets and strings. */
static uint32_t interpolation_end(Parser *p, uint32_t at, uint32_t end, uint32_t *colon) {
    const char *t = p->src->text;
    int depth = 0;
    *colon = 0;
    while (at < end) {
        char c = t[at];
        if (c == '"') {
            at = skip_string(t, end, at, t[at - 1] == 'r', t[at - 1] == 'f');
            if (!at) return 0;
            continue;
        }
        if (c == '\'' && !*colon) {
            at = skip_char(t, end, at);
            continue;
        }
        if (c == '}' && depth == 0) return at;
        if (c == '(' || c == '[' || c == '{') depth++;
        else if (c == ')' || c == ']' || c == '}') depth--;
        else if (c == ':' && depth == 0 && !*colon) *colon = at;
        at++;
    }
    return 0;
}

static void flush_literal(Parser *p, SB *lit, uint32_t pos, uint32_t end) {
    if (!lit->len) return;
    SB out = {0};
    const char *bad;
    if (!decode_escapes(lit->data, lit->data + lit->len, &out, &bad)) {
        sb_free(&out);
        sb_free(lit);
        fail_at(p, "E001", pos, end, "write `\\\\` for a backslash", "invalid escape sequence in f-string");
    }
    Node *s = node_at(p, N_STR, pos);
    s->end = end;
    s->val = v_str(str_intern(out.data ? out.data : "", (int64_t)out.len));
    sb_free(&out);
    lit->len = 0;
    list_add(p, s);
}

/* Parses the expression at src[start, end) with positions in the file. */
static Node *parse_embedded(Parser *p, uint32_t start, uint32_t end) {
    Tokens outer_toks = p->toks;
    int outer_at = p->at;
    jmp_buf here, *outer = p->recover;
    Node *volatile e = NULL;
    p->toks = (Tokens){0};
    p->at = 0;
    lex(p->src, start, end, true, false, &p->toks, p->diags);
    if (setjmp(here) == 0) {
        p->recover = &here;
        if (kind(p) == TK_EOF)
            fail_at(p, "E050", start - 1, end + 1, "write `{{` for a literal brace", "empty interpolation in f-string");
        Node *n = parse_expr(p);
        if (kind(p) != TK_EOF) unexpected(p, "`}`", NULL);
        e = n;
    }
    p->recover = outer;
    free(p->toks.v);
    p->toks = outer_toks;
    p->at = outer_at;
    return e;
}

/* Fills an N_FSTR node with the parts of the text between two positions. */
static void fstring_parts(Parser *p, Node *n, uint32_t start, uint32_t end) {
    const char *text = p->src->text;
    int list = list_begin(p);
    SB lit = {0};
    uint32_t at = start, lit_start = start;
    while (at < end) {
        char c = text[at];
        if (c == '\\' && at + 1 < end) {
            sb_put(&lit, text + at, 2);
            at += 2;
            continue;
        }
        if ((c == '{' || c == '}') && at + 1 < end && text[at + 1] == c) {
            sb_putc(&lit, c);
            at += 2;
            continue;
        }
        if (c != '{' && c != '}') {
            sb_putc(&lit, c);
            at++;
            continue;
        }
        flush_literal(p, &lit, lit_start, at);
        uint32_t colon = 0, close = c == '{' ? interpolation_end(p, at + 1, end, &colon) : 0;
        Node *e = close ? parse_embedded(p, at + 1, colon ? colon : close) : NULL;
        if (!e) {
            sb_free(&lit);
            if (close) longjmp(*p->recover, 1);
            if (c == '{') fail_at(p, "E050", at, at + 1, "write `{{` for a literal brace", "unclosed `{` in f-string");
            fail_at(p, "E050", at, at + 1, "write `}}` for a literal brace", "unmatched `}` in f-string");
        }
        if (colon) { /* the specification may contain expressions itself */
            Node *f = node_at(p, N_FMT, e->pos);
            f->a = e;
            f->end = close;
            f->b = node_at(p, N_FSTR, colon + 1);
            f->b->end = close;
            fstring_parts(p, f->b, colon + 1, close);
            e = f;
        }
        list_add(p, e);
        at = lit_start = close + 1;
    }
    flush_literal(p, &lit, lit_start, end);
    sb_free(&lit);
    list_end(p, list, n);
}

static Node *parse_fstring(Parser *p) {
    uint32_t start, end;
    Node *n = node(p, N_FSTR);
    string_body(p, tok(p), 1, &start, &end);
    fstring_parts(p, n, start, end);
    advance(p);
    return finish(p, n);
}

/* ------------------------------------------------------------------ */
/* Expressions                                                         */
/* ------------------------------------------------------------------ */

enum { P_PIPE = 1, P_RANGE, P_OR, P_AND, P_NOT, P_CMP, P_BOR, P_BXOR, P_BAND, P_SHIFT, P_ADD, P_MUL };

static int precedence(int k) {
    switch (k) {
    case TK_PIPEGT: return P_PIPE;
    case TK_DOTDOT: case TK_DOTDOTEQ: return P_RANGE;
    case TK_OR: return P_OR;
    case TK_AND: return P_AND;
    case TK_EQ: case TK_NE: case TK_LT: case TK_LE: case TK_GT: case TK_GE: case TK_IS: return P_CMP;
    case TK_PIPE: return P_BOR;
    case TK_CARET: return P_BXOR;
    case TK_AMP: return P_BAND;
    case TK_SHL: case TK_SHR: return P_SHIFT;
    case TK_PLUS: case TK_MINUS: return P_ADD;
    case TK_STAR: case TK_SLASH: case TK_PERCENT: return P_MUL;
    default: return 0;
    }
}

/* `=>`, `=`, `then`, `else` and `do` may be followed by an expression, or by
 * an indented block whose value is that of its last statement. */
static Node *parse_body(Parser *p, Node *(*inline_form)(Parser *)) {
    if (kind(p) == TK_NEWLINE) return parse_block(p);
    return inline_form(p);
}

static Node *parse_args(Parser *p, Node *call) {
    int list = list_begin(p);
    while (kind(p) != TK_RPAREN) {
        if ((kind(p) == TK_NAME || kind(p) >= TK_FIRST_KEYWORD) && kind_at(p, 1) == TK_COLON) {
            Node *n = node(p, N_NAMED);
            n->name = advance(p)->name;
            advance(p);
            n->a = parse_expr(p);
            list_add(p, finish(p, n));
        } else {
            list_add(p, parse_expr(p));
        }
        if (!accept(p, TK_COMMA)) break;
    }
    if (kind(p) != TK_RPAREN) unexpected(p, "`,` or `)`", NULL);
    advance(p);
    list_end(p, list, call);
    return finish(p, call);
}

/* `value |> f(x)` means f(value, x); `value |> .m(x)` means value.m(x). */
static Node *make_pipe(Parser *p, Node *left, Node *right) {
    Node *call = node_at(p, N_CALL, left->pos);
    call->end = right->end;
    call->flags = NF_PIPED;
    if (right->kind != N_CALL || (right->flags & NF_PAREN)) {
        call->a = right;
        call->n = 1;
        call->list = arena_alloc(p->arena, sizeof(Node *));
        call->list[0] = left;
        return call;
    }
    call->a = right->a;
    call->n = right->n + 1;
    call->list = arena_alloc(p->arena, (size_t)call->n * sizeof(Node *));
    call->list[0] = left;
    if (right->n) memcpy(call->list + 1, right->list, (size_t)right->n * sizeof(Node *));
    return call;
}

static Node *parse_postfix_from(Parser *p, Node *e);

static Node *parse_binary(Parser *p, int min) {
    enter_nesting(p);
    Node *left = parse_unary(p);
    for (;;) {
        int k = kind(p), prec = precedence(k);
        if (!prec || prec < min) break;
        Token *op = advance(p);
        if (k == TK_DOTDOT || k == TK_DOTDOTEQ) {
            Node *n = node_at(p, N_RANGE, left->pos);
            n->a = left;
            if (k == TK_DOTDOTEQ) n->flags |= NF_INCL;
            int next = kind(p);
            bool open = next == TK_RPAREN || next == TK_RBRACKET || next == TK_COMMA || next == TK_RBRACE ||
                        next == TK_DO || next == TK_THEN || next == TK_NEWLINE || next == TK_EOF;
            if (!open) n->b = parse_binary(p, P_RANGE + 1);
            else if (k == TK_DOTDOTEQ) unexpected(p, "the end of the range", NULL);
            left = finish(p, n);
            continue;
        }
        if (k == TK_PIPEGT) {
            if (kind(p) == TK_DOT) {
                left = parse_postfix_from(p, left);
                continue;
            }
            left = make_pipe(p, left, kind(p) == TK_LPAREN || kind(p) == TK_NAME ? parse_binary(p, P_PIPE + 1) : parse_expr(p));
            continue;
        }
        if (k == TK_IS) {
            Node *n = node_at(p, N_IS, left->pos);
            n->a = left;
            if (accept(p, TK_NOT)) n->flags |= NF_NOT;
            if (kind(p) == TK_NONE) {
                n->b = node(p, N_NONE);
                advance(p);
                finish(p, n->b);
            } else {
                n->b = parse_type(p);
            }
            left = finish(p, n);
        } else {
            Node *right = parse_binary(p, prec + 1);
            Node *n = node_at(p, k == TK_AND ? N_AND : k == TK_OR ? N_OR : N_BIN, left->pos);
            n->op = (uint8_t)k;
            n->a = left;
            n->b = right;
            left = finish(p, n);
        }
        if (prec == P_CMP && precedence(kind(p)) == P_CMP)
            fail_at(p, "E050", op->pos, tok(p)->end, "combine two comparisons with `and`: `a < b and b < c`",
                    "comparison operators cannot be chained");
    }
    p->nesting--;
    return left;
}

static Node *unary(Parser *p, int k, uint16_t flags) {
    Node *n = node(p, k);
    n->flags = flags;
    advance(p);
    n->a = parse_unary(p);
    return finish(p, n);
}

static Node *parse_unary(Parser *p) {
    Node *n;
    switch (kind(p)) {
    case TK_NOT: /* binds looser than comparisons: `not a == b` */
        n = node(p, N_NOT);
        advance(p);
        n->a = parse_binary(p, P_NOT);
        return finish(p, n);
    case TK_MINUS:
        n = unary(p, N_NEG, 0);
        if ((n->a->kind == N_INT || n->a->kind == N_FLOAT) && !(n->a->flags & NF_PAREN)) { /* a negative literal */
            Node *lit = n->a;
            if (lit->kind == N_FLOAT) lit->val.f = -lit->val.f;
            else if (lit->op >= T_U8 && lit->op <= T_U64 && lit->val.i != 0)
                fail_at(p, "E001", n->pos, n->end, NULL, "an unsigned number cannot be negative");
            else lit->val = v_int((int64_t)(0 - lit->val.u));
            lit->pos = n->pos;
            return lit;
        }
        return n;
    case TK_PLUS:
        advance(p);
        return parse_unary(p);
    case TK_TILDE: return unary(p, N_BITNOT, 0);
    case TK_STAR: return unary(p, N_DEREF, 0);
    case TK_REF: return unary(p, N_REF, 0);
    case TK_AMP:
        n = node(p, N_REF);
        advance(p);
        if (accept(p, TK_MUT)) n->flags |= NF_MUT;
        n->a = parse_unary(p);
        return finish(p, n);
    case TK_MUT:
        n = node(p, N_REF);
        n->flags |= NF_MUT;
        advance(p);
        expect(p, TK_REF);
        n->a = parse_unary(p);
        return finish(p, n);
    default: return parse_postfix_from(p, NULL);
    }
}

static bool is_path(const Node *e) {
    if (e->flags & NF_PAREN) return false;
    if (e->kind == N_NAME) return true;
    if (e->kind == N_FIELD) return is_path(e->a);
    if (e->kind == N_CALL) return is_path(e->a);
    return false;
}

static Node *parse_record(Parser *p, Node *type) {
    Node *n = node_at(p, N_RECORD, type->pos);
    n->a = type;
    int list = list_begin(p);
    advance(p);
    while (kind(p) != TK_RBRACE) {
        Node *f = node(p, N_NAMED);
        f->name = expect_member(p);
        if (accept(p, TK_COLON)) {
            f->a = parse_expr(p);
        } else { /* shorthand: `Point{ x, y }` */
            f->flags |= NF_SHORT;
            f->a = node_at(p, N_NAME, f->pos);
            f->a->name = f->name;
            finish(p, f->a);
        }
        list_add(p, finish(p, f));
        if (!accept(p, TK_COMMA)) break;
    }
    if (kind(p) != TK_RBRACE) unexpected(p, "`,` or `}`", NULL);
    advance(p);
    list_end(p, list, n);
    return finish(p, n);
}

static Node *parse_params(Parser *p, Node *fn, bool types_required) {
    int list = list_begin(p);
    (void)types_required;
    while (kind(p) != TK_RPAREN) {
        Node *n = node(p, N_PARAM);
        for (;;) { /* `mut self`, `ref self`, `mut ref self`, `&self` */
            if (accept(p, TK_MUT)) n->flags |= NF_MUT;
            else if (accept(p, TK_REF) || accept(p, TK_AMP)) continue;
            else break;
        }
        if (accept(p, TK_ELLIPSIS)) {
            n->flags |= NF_VARIADIC;
            n->name = str_intern_c("args");
        } else if (kind(p) == TK_SELF) {
            n->flags |= NF_SELF;
            n->name = advance(p)->name;
            if (p->nscratch != list) fail_at(p, "E050", n->pos, prev_end(p), NULL, "`self` must be the first parameter");
            fn->flags |= NF_SELF;
            if (n->flags & NF_MUT) fn->flags |= NF_MUT;
        } else {
            n->name = expect_name(p, "a parameter");
            if (accept(p, TK_COLON)) {
                if (accept(p, TK_ELLIPSIS)) n->flags |= NF_VARIADIC;
                n->a = parse_type(p);
            }
            if (accept(p, TK_ASSIGN)) n->b = parse_expr(p);
        }
        list_add(p, finish(p, n));
        if (!accept(p, TK_COMMA)) break;
    }
    if (kind(p) != TK_RPAREN) unexpected(p, "`,` or `)`", NULL);
    advance(p);
    list_end(p, list, fn);
    for (int i = 0; i + 1 < fn->n; i++)
        if (fn->list[i]->flags & NF_VARIADIC)
            fail_at(p, "E050", fn->list[i]->pos, fn->list[i]->end, NULL, "a variadic parameter must come last");
    return fn;
}

static void lambda_body(Parser *p, Node *fn) {
    fn->c = parse_body(p, parse_inline_statement);
    fn->flags |= NF_EXPR;
    finish(p, fn);
}

static Node *parse_lambda_parens(Parser *p) {
    Node *fn = node(p, N_FN);
    fn->flags = NF_LAMBDA;
    advance(p);
    parse_params(p, fn, false);
    expect(p, TK_FATARROW);
    lambda_body(p, fn);
    return fn;
}

static Node *parse_lambda_fn(Parser *p, Node *captures) {
    Node *fn = captures ? node_at(p, N_FN, captures->pos) : node(p, N_FN);
    fn->flags = NF_LAMBDA;
    fn->d = captures;
    expect(p, TK_FN);
    expect(p, TK_LPAREN);
    parse_params(p, fn, false);
    if (accept(p, TK_ARROW)) fn->b = parse_type(p);
    if (!accept(p, TK_ASSIGN) && !accept(p, TK_FATARROW)) unexpected(p, "`=`", "a closure is written `fn(x: int) -> int = x + 1`");
    lambda_body(p, fn);
    return fn;
}

/* Does the parenthesis at the current token close right before `=>`? */
static bool parens_before_arrow(Parser *p) {
    int depth = 0;
    for (int i = p->at; i < p->toks.n; i++) {
        switch (p->toks.v[i].kind) {
        case TK_LPAREN: case TK_LBRACKET: case TK_LBRACE: depth++; break;
        case TK_RPAREN: case TK_RBRACKET: case TK_RBRACE:
            if (--depth == 0) return i + 1 < p->toks.n && p->toks.v[i + 1].kind == TK_FATARROW;
            break;
        case TK_NEWLINE: case TK_EOF: return false;
        default: break;
        }
    }
    return false;
}

/* `then`/`else` branches: a block, or a single statement on the same line. */
static Node *parse_inline_statement(Parser *p) {
    Node *n;
    switch (kind(p)) {
    case TK_RETURN: case TK_BREAK: case TK_CONTINUE: return parse_expr(p);
    case TK_LET:
        fail_at(p, "E050", tok(p)->pos, tok(p)->end, "put the statement on its own, indented line",
                "`let` is not allowed on the same line");
    default: break;
    }
    Node *e = parse_expr(p);
    int k = kind(p);
    if (k == TK_ASSIGN || (k >= TK_PLUSEQ && k <= TK_SHREQ)) {
        n = node_at(p, N_ASSIGN, e->pos);
        n->op = (uint8_t)k;
        advance(p);
        n->a = e;
        n->b = parse_expr(p);
        return finish(p, n);
    }
    return e;
}

static Node *parse_if(Parser *p) {
    Node *n = node(p, N_IF);
    Node **otherwise;
    advance(p);
    if (accept(p, TK_LET)) {
        n->kind = N_IFLET;
        n->a = parse_pattern(p);
        expect(p, TK_ASSIGN);
        n->b = parse_binary(p, 0);
        expect(p, TK_THEN);
        n->c = parse_body(p, parse_inline_statement);
        otherwise = &n->d;
    } else {
        n->a = parse_expr(p);
        if (kind(p) == TK_ASSIGN)
            fail_at(p, "E050", tok(p)->pos, tok(p)->end, "use `==` to compare two values", "`=` cannot be used in a condition");
        expect(p, TK_THEN);
        n->b = parse_body(p, parse_inline_statement);
        otherwise = &n->c;
    }
    /* `else` may stand on the line below an inline branch */
    if (kind(p) == TK_NEWLINE && kind_at(p, 1) == TK_ELSE) advance(p);
    if (accept(p, TK_ELSE)) {
        if (kind(p) == TK_IF) *otherwise = parse_if(p);
        else *otherwise = parse_body(p, parse_inline_statement);
    }
    if (after_block(p)) n->flags |= NF_BLOCK;
    return finish(p, n);
}

static Node *parse_arms(Parser *p, Node *n, bool select) {
    int list = list_begin(p);
    accept(p, TK_DO);
    expect(p, TK_NEWLINE);
    if (kind(p) != TK_INDENT)
        fail_at(p, "E052", tok(p)->pos, tok(p)->end, "indent the `case` lines by four spaces", "expected an indented block");
    advance(p);
    skip_newlines(p);
    while (kind(p) != TK_DEDENT && kind(p) != TK_EOF) {
        Node *arm = node(p, N_ARM);
        if (kind(p) != TK_CASE) unexpected(p, "`case`", NULL);
        advance(p);
        if (select) {
            if (kind(p) == TK_NAME && kind_at(p, 1) == TK_THEN && str_is(tok(p)->name, "_")) {
                advance(p); /* the default case */
            } else {
                int i = 0; /* `case pattern = operation then` */
                for (; kind_at(p, i) != TK_THEN && kind_at(p, i) != TK_NEWLINE && kind_at(p, i) != TK_EOF; i++)
                    if (kind_at(p, i) == TK_ASSIGN) break;
                if (kind_at(p, i) == TK_ASSIGN) {
                    arm->a = parse_pattern(p);
                    advance(p);
                }
                arm->b = parse_expr(p);
            }
        } else {
            arm->a = parse_pattern(p);
            if (accept(p, TK_IF)) arm->b = parse_expr(p);
        }
        expect(p, TK_THEN);
        arm->c = parse_body(p, parse_inline_statement);
        finish(p, arm);
        end_statement(p);
        list_add(p, arm);
        skip_newlines(p);
    }
    if (kind(p) == TK_DEDENT) advance(p);
    list_end(p, list, n);
    n->flags |= NF_BLOCK;
    n->end = n->n ? n->list[n->n - 1]->end : n->pos;
    return n;
}

static Node *parse_match(Parser *p) {
    Node *n = node(p, N_MATCH);
    advance(p);
    n->a = parse_expr(p);
    return parse_arms(p, n, false);
}

static Node *parse_paren(Parser *p) {
    uint32_t pos = advance(p)->pos;
    if (accept(p, TK_RPAREN)) return finish(p, node_at(p, N_TUPLE, pos));
    Node *first = parse_expr(p);
    if (kind(p) != TK_COMMA) {
        if (kind(p) != TK_RPAREN) unexpected(p, "`,` or `)`", NULL);
        advance(p);
        first->flags |= NF_PAREN;
        return first;
    }
    Node *n = node_at(p, N_TUPLE, pos);
    int list = list_begin(p);
    list_add(p, first);
    while (accept(p, TK_COMMA) && kind(p) != TK_RPAREN) list_add(p, parse_expr(p));
    if (kind(p) != TK_RPAREN) unexpected(p, "`,` or `)`", NULL);
    advance(p);
    list_end(p, list, n);
    return finish(p, n);
}

static Node *parse_list(Parser *p) {
    Node *n = node(p, N_LIST);
    int list = list_begin(p);
    advance(p);
    while (kind(p) != TK_RBRACKET) {
        list_add(p, parse_expr(p));
        if (p->nscratch == list + 1 && accept(p, TK_SEMICOLON)) {
            n->kind = N_REPEAT;
            n->a = p->scratch[list];
            p->nscratch = list;
            n->b = parse_expr(p);
            break;
        }
        if (!accept(p, TK_COMMA)) break;
    }
    if (kind(p) != TK_RBRACKET) unexpected(p, "`,` or `]`", NULL);
    advance(p);
    if (n->kind == N_LIST) list_end(p, list, n);
    return finish(p, n);
}

static Node *parse_map(Parser *p) {
    Node *n = node(p, N_MAP);
    int list = list_begin(p);
    advance(p);
    while (kind(p) != TK_RBRACE) {
        list_add(p, parse_expr(p));
        if (kind(p) != TK_COLON) unexpected(p, "`:`", "a map is written `{\"key\": value}`");
        advance(p);
        list_add(p, parse_expr(p));
        if (!accept(p, TK_COMMA)) break;
    }
    if (kind(p) != TK_RBRACE) unexpected(p, "`,` or `}`", NULL);
    advance(p);
    list_end(p, list, n);
    return finish(p, n);
}

static Node *parse_primary(Parser *p) {
    Token *t = tok(p);
    Node *n;
    switch (t->kind) {
    case TK_INT: case TK_FLOAT: return parse_number(p);
    case TK_STR: case TK_RAWSTR: return parse_string(p);
    case TK_FSTR: return parse_fstring(p);
    case TK_CHAR:
        n = node(p, N_CHAR);
        n->val = decode_text(p, t->pos + 1, t->end - 1);
        advance(p);
        return finish(p, n);
    case TK_TRUE: case TK_FALSE:
        n = node(p, N_BOOL);
        n->val = v_bool(t->kind == TK_TRUE);
        advance(p);
        return finish(p, n);
    case TK_NONE:
        n = node(p, N_NONE);
        advance(p);
        return finish(p, n);
    case TK_NAME: case TK_SELF:
        n = node(p, N_NAME);
        n->name = t->name;
        advance(p);
        return finish(p, n);
    case TK_LPAREN: return parse_paren(p);
    case TK_LBRACKET: return parse_list(p);
    case TK_LBRACE: return parse_map(p);
    case TK_IF: return parse_if(p);
    case TK_MATCH: return parse_match(p);
    case TK_DOTDOT: case TK_DOTDOTEQ:
        n = node(p, N_RANGE);
        if (t->kind == TK_DOTDOTEQ) n->flags |= NF_INCL;
        advance(p);
        if (kind(p) != TK_RBRACKET && kind(p) != TK_RPAREN) n->b = parse_binary(p, P_RANGE + 1);
        return finish(p, n);
    case TK_TASK:
        n = node(p, N_TASK);
        advance(p);
        expect(p, TK_DO);
        n->a = parse_body(p, parse_expr);
        return finish(p, n);
    case TK_SELECT:
        n = node(p, N_SELECT);
        advance(p);
        return parse_arms(p, n, true);
    default: break;
    }
    if (t->kind >= TK_FIRST_KEYWORD) {
        bool form = t->kind == TK_TRY || t->kind == TK_IF || t->kind == TK_MATCH || t->kind == TK_FN;
        fail_at(p, "E051", t->pos, t->end, form ? "put parentheses around this part" : NULL,
                "unexpected keyword `%.*s` in an expression", STRARG(t->name));
    }
    unexpected(p, "an expression", NULL);
}

/* Calls, fields, indexing, casts. `e` is NULL to start with a primary. */
static Node *parse_postfix_from(Parser *p, Node *e) {
    if (!e) e = parse_primary(p);
    for (;;) {
        Node *n;
        switch (kind(p)) {
        case TK_LPAREN:
            n = node_at(p, N_CALL, e->pos);
            advance(p);
            n->a = e;
            e = parse_args(p, n);
            continue;
        case TK_DOT: case TK_QDOT:
            n = node_at(p, kind(p) == TK_DOT ? N_FIELD : N_OPTFIELD, e->pos);
            advance(p);
            n->a = e;
            if (kind(p) == TK_INT && n->kind == N_FIELD) {
                Node *index = parse_number(p);
                if (index->val.i > 255) fail_at(p, "E050", index->pos, index->end, NULL, "invalid tuple position");
                n->kind = N_TUPGET;
                n->op = (uint8_t)index->val.i;
            } else {
                n->name = expect_member(p);
            }
            e = finish(p, n);
            continue;
        case TK_QUESTION:
            n = node_at(p, N_TRY, e->pos);
            advance(p);
            n->flags = NF_QMARK;
            n->a = e;
            e = finish(p, n);
            continue;
        case TK_BANG: /* the type `T!E` as a value */
            if (kind_at(p, 1) != TK_NAME && kind_at(p, 1) != TK_LPAREN && kind_at(p, 1) != TK_LBRACKET) return e;
            n = node_at(p, N_BIN, e->pos);
            n->op = (uint8_t)advance(p)->kind;
            n->a = e;
            n->b = parse_type_core(p);
            e = finish(p, n);
            continue;
        case TK_LBRACKET:
            n = node_at(p, N_INDEX, e->pos);
            advance(p);
            n->a = e;
            n->b = parse_expr(p);
            if (kind(p) != TK_RBRACKET) unexpected(p, "`]`", NULL);
            advance(p);
            e = finish(p, n);
            continue;
        case TK_LBRACE:
            if (!is_path(e)) return e;
            e = parse_record(p, e);
            continue;
        case TK_AS:
            n = node_at(p, N_CAST, e->pos);
            advance(p);
            n->a = e;
            n->b = parse_type(p);
            e = finish(p, n);
            continue;
        default: return e;
        }
    }
}

static Node *parse_try(Parser *p) {
    Node *n = node(p, N_TRY);
    advance(p);
    n->a = parse_binary(p, P_OR + 1);
    if (accept(p, TK_OR)) {
        n->b = parse_expr(p);
    } else if (accept(p, TK_CATCH)) {
        n->flags |= NF_CATCH;
        n->name = expect_name(p, "the error");
        expect(p, TK_THEN);
        n->b = parse_body(p, parse_inline_statement);
        if (after_block(p)) n->flags |= NF_BLOCK;
    }
    return finish(p, n);
}

static Node *parse_expr(Parser *p) {
    Node *n;
    enter_nesting(p);
    switch (kind(p)) {
    case TK_TRY: n = parse_try(p); break;
    case TK_RETURN:
        n = node(p, N_RETURN);
        advance(p);
        switch (kind(p)) {
        case TK_NEWLINE: case TK_DEDENT: case TK_EOF: case TK_ELSE: case TK_RPAREN: case TK_COMMA: break;
        default: n->a = parse_expr(p);
        }
        finish(p, n);
        break;
    case TK_BREAK: case TK_CONTINUE:
        n = node(p, kind(p) == TK_BREAK ? N_BREAK : N_CONTINUE);
        advance(p);
        finish(p, n);
        break;
    case TK_CAPTURE: {
        Node *names = node(p, N_LIST);
        int list = list_begin(p);
        advance(p);
        expect(p, TK_LPAREN);
        while (kind(p) != TK_RPAREN) {
            Node *name = node(p, N_NAME);
            name->name = expect_name(p, "a captured variable");
            list_add(p, finish(p, name));
            if (!accept(p, TK_COMMA)) break;
        }
        expect(p, TK_RPAREN);
        list_end(p, list, names);
        n = parse_lambda_fn(p, finish(p, names));
        break;
    }
    case TK_FN: n = parse_lambda_fn(p, NULL); break;
    case TK_NAME:
        if (kind_at(p, 1) == TK_FATARROW) {
            n = node(p, N_FN);
            n->flags = NF_LAMBDA;
            Node *param = node(p, N_PARAM);
            param->name = advance(p)->name;
            finish(p, param);
            n->n = 1;
            n->list = arena_alloc(p->arena, sizeof(Node *));
            n->list[0] = param;
            advance(p);
            lambda_body(p, n);
            break;
        }
        n = parse_binary(p, 0);
        break;
    case TK_LPAREN:
        n = parens_before_arrow(p) ? parse_lambda_parens(p) : parse_binary(p, 0);
        break;
    default: n = parse_binary(p, 0); break;
    }
    p->nesting--;
    return n;
}

/* ------------------------------------------------------------------ */
/* Types                                                               */
/* ------------------------------------------------------------------ */

static Node *parse_type_core(Parser *p) {
    Node *n;
    int list;
    switch (kind(p)) {
    case TK_REF: case TK_AMP: case TK_MUT:
        n = node(p, N_TREF);
        if (accept(p, TK_MUT)) {
            n->flags |= NF_MUT;
            expect(p, TK_REF);
        } else {
            advance(p);
            if (accept(p, TK_MUT)) n->flags |= NF_MUT;
        }
        n->a = parse_type_core(p);
        return finish(p, n);
    case TK_STAR:
        n = node(p, N_TPTR);
        advance(p);
        if (accept(p, TK_MUT)) n->flags |= NF_MUT;
        else accept(p, TK_CONST);
        n->a = parse_type_core(p);
        return finish(p, n);
    case TK_DYN: advance(p); return parse_type_core(p);
    case TK_FN:
        n = node(p, N_TFN);
        advance(p);
        expect(p, TK_LPAREN);
        list = list_begin(p);
        while (kind(p) != TK_RPAREN) {
            if (kind(p) == TK_NAME && kind_at(p, 1) == TK_COLON) p->at += 2; /* named parameters are fine */
            list_add(p, parse_type(p));
            if (!accept(p, TK_COMMA)) break;
        }
        expect(p, TK_RPAREN);
        list_end(p, list, n);
        if (accept(p, TK_ARROW)) n->a = parse_type(p);
        return finish(p, n);
    case TK_LPAREN:
        n = node(p, N_TTUPLE);
        advance(p);
        list = list_begin(p);
        while (kind(p) != TK_RPAREN) {
            if (kind(p) == TK_NAME && kind_at(p, 1) == TK_COLON) p->at += 2;
            list_add(p, parse_type(p));
            if (!accept(p, TK_COMMA)) break;
        }
        expect(p, TK_RPAREN);
        list_end(p, list, n);
        finish(p, n);
        return n->n == 1 ? n->list[0] : n;
    case TK_LBRACKET:
        n = node(p, N_TSLICE);
        advance(p);
        n->a = parse_type(p);
        if (accept(p, TK_SEMICOLON)) {
            n->kind = N_TARRAY;
            n->b = parse_expr(p);
        }
        expect(p, TK_RBRACKET);
        return finish(p, n);
    case TK_NAME: case TK_TYPE: break;
    default: unexpected(p, "a type", NULL);
    }
    n = node(p, N_TNAME);
    n->name = advance(p)->name;
    while (kind(p) == TK_DOT && kind_at(p, 1) == TK_NAME) {
        Node *q = node_at(p, n->a ? N_FIELD : N_NAME, n->pos);
        q->a = n->a;
        q->name = n->name;
        finish(p, q);
        advance(p);
        n->a = q;
        n->name = advance(p)->name;
    }
    if (kind(p) == TK_LPAREN) {
        advance(p);
        list = list_begin(p);
        while (kind(p) != TK_RPAREN) {
            list_add(p, parse_type(p));
            if (!accept(p, TK_COMMA)) break;
        }
        expect(p, TK_RPAREN);
        list_end(p, list, n);
    }
    return finish(p, n);
}

static Node *parse_type(Parser *p) {
    enter_nesting(p);
    Node *t = parse_type_core(p);
    for (;;) {
        if (kind(p) == TK_QUESTION) {
            Node *n = node_at(p, N_TOPT, t->pos);
            advance(p);
            n->a = t;
            t = finish(p, n);
        } else if (kind(p) == TK_BANG) {
            Node *n = node_at(p, N_TRES, t->pos);
            advance(p);
            n->a = t;
            switch (kind(p)) {
            case TK_NAME: case TK_LPAREN: case TK_LBRACKET: case TK_FN: case TK_REF: case TK_DYN: case TK_TYPE:
                n->b = parse_type_core(p);
                break;
            default: break;
            }
            t = finish(p, n);
        } else {
            break;
        }
    }
    p->nesting--;
    return t;
}

/* ------------------------------------------------------------------ */
/* Patterns                                                            */
/* ------------------------------------------------------------------ */

static bool is_capitalized(const Str *s) { return SLEN(s) > 0 && s->data[0] >= 'A' && s->data[0] <= 'Z'; }

/* Names in lower case are new variables, except for those of built-in types:
 * `case int then` asks for the type of the value. */
static bool is_builtin_type(const Str *s) {
    static const char *const names[] = {"int", "int8", "int16", "int32", "int64", "uint", "uint8", "uint16", "uint32", "uint64",
                                        "float", "float32", "float64", "bool", "str", "void"};
    for (size_t i = 0; i < sizeof names / sizeof *names; i++)
        if (str_is(s, names[i])) return true;
    return false;
}

static bool starts_literal(int k) {
    return k == TK_INT || k == TK_FLOAT || k == TK_STR || k == TK_RAWSTR || k == TK_CHAR || k == TK_TRUE ||
           k == TK_FALSE || k == TK_MINUS;
}

static Node *pattern_literal(Parser *p) {
    if (kind(p) == TK_MINUS) return parse_unary(p);
    return parse_primary(p);
}

static void pattern_fields(Parser *p, Node *n, int close) {
    int list = list_begin(p);
    while (kind(p) != close) {
        if (kind(p) == TK_DOTDOT) { /* `..`: ignore the remaining fields */
            Node *rest = node(p, N_PREST);
            advance(p);
            list_add(p, finish(p, rest));
        } else if ((kind(p) == TK_NAME || kind(p) >= TK_FIRST_KEYWORD) && kind_at(p, 1) == TK_COLON) {
            Node *f = node(p, N_NAMED);
            f->name = advance(p)->name;
            advance(p);
            f->a = parse_pattern(p);
            list_add(p, finish(p, f));
        } else if (close == TK_RBRACE) { /* shorthand: `Point{ x, y }` */
            Node *f = node(p, N_NAMED);
            f->name = expect_member(p);
            f->flags |= NF_SHORT;
            f->a = node_at(p, N_PBIND, f->pos);
            f->a->name = f->name;
            finish(p, f->a);
            list_add(p, finish(p, f));
        } else {
            list_add(p, parse_pattern(p));
        }
        if (!accept(p, TK_COMMA)) break;
    }
    expect(p, close);
    list_end(p, list, n);
}

static Node *parse_pattern_atom(Parser *p) {
    Node *n;
    Token *t = tok(p);
    if (starts_literal(t->kind)) {
        Node *lit = pattern_literal(p);
        if (kind(p) == TK_DOTDOT || kind(p) == TK_DOTDOTEQ) {
            n = node_at(p, N_PRANGE, lit->pos);
            if (kind(p) == TK_DOTDOTEQ) n->flags |= NF_INCL;
            advance(p);
            n->a = lit;
            if (starts_literal(kind(p))) n->b = pattern_literal(p);
            return finish(p, n);
        }
        n = node_at(p, N_PLIT, lit->pos);
        n->a = lit;
        return finish(p, n);
    }
    switch (t->kind) {
    case TK_DOTDOT: case TK_DOTDOTEQ:
        n = node(p, N_PRANGE);
        if (t->kind == TK_DOTDOTEQ) n->flags |= NF_INCL;
        advance(p);
        n->b = pattern_literal(p);
        return finish(p, n);
    case TK_NONE:
        n = node(p, N_PLIT);
        n->a = parse_primary(p);
        return finish(p, n);
    case TK_LPAREN: {
        n = node(p, N_PTUPLE);
        advance(p);
        int list = list_begin(p);
        bool comma = false;
        while (kind(p) != TK_RPAREN) {
            list_add(p, parse_pattern(p));
            if (!accept(p, TK_COMMA)) break;
            comma = true;
        }
        expect(p, TK_RPAREN);
        list_end(p, list, n);
        finish(p, n);
        return n->n == 1 && !comma ? n->list[0] : n;
    }
    case TK_LBRACKET: {
        n = node(p, N_PVEC);
        advance(p);
        int list = list_begin(p);
        while (kind(p) != TK_RBRACKET) {
            if (kind(p) == TK_DOTDOT) {
                Node *rest = node(p, N_PREST);
                advance(p);
                if (kind(p) == TK_NAME) rest->name = advance(p)->name;
                list_add(p, finish(p, rest));
            } else {
                list_add(p, parse_pattern(p));
            }
            if (!accept(p, TK_COMMA)) break;
        }
        expect(p, TK_RBRACKET);
        list_end(p, list, n);
        return finish(p, n);
    }
    case TK_STAR: case TK_REF: case TK_AMP: /* `*x`, `ref x` bind like `x` */
        advance(p);
        return parse_pattern_atom(p);
    case TK_MUT: /* `let (mut a, b) = ...` */
        advance(p);
        n = parse_pattern_atom(p);
        if (n->kind == N_PBIND) n->flags |= NF_MUT;
        return n;
    case TK_NAME: break;
    default: unexpected(p, "a pattern", NULL);
    }
    if (str_is(t->name, "_")) {
        n = node(p, N_PWILD);
        advance(p);
        return finish(p, n);
    }
    if (kind_at(p, 1) != TK_DOT && !is_capitalized(t->name) && (kind_at(p, 1) == TK_COLON || !is_builtin_type(t->name))) {
        n = node(p, N_PBIND);
        n->name = advance(p)->name;
        if (accept(p, TK_COLON)) n->a = parse_type(p);
        return finish(p, n);
    }
    Node *path = node(p, N_NAME);
    path->name = advance(p)->name;
    finish(p, path);
    while (accept(p, TK_DOT)) {
        Node *f = node_at(p, N_FIELD, path->pos);
        f->a = path;
        f->name = expect_member(p);
        path = finish(p, f);
    }
    n = node_at(p, N_PVARIANT, path->pos);
    n->a = path;
    if (accept(p, TK_LBRACE)) {
        n->kind = N_PSTRUCT;
        pattern_fields(p, n, TK_RBRACE);
    } else if (accept(p, TK_LPAREN)) {
        pattern_fields(p, n, TK_RPAREN);
    }
    return finish(p, n);
}

static Node *parse_pattern(Parser *p) {
    enter_nesting(p);
    Node *first = parse_pattern_atom(p);
    if (kind(p) == TK_PIPE) {
        Node *n = node_at(p, N_POR, first->pos);
        int list = list_begin(p);
        list_add(p, first);
        while (accept(p, TK_PIPE)) list_add(p, parse_pattern_atom(p));
        list_end(p, list, n);
        first = finish(p, n);
    }
    p->nesting--;
    return first;
}

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

static Node *parse_block(Parser *p) {
    expect(p, TK_NEWLINE);
    if (kind(p) != TK_INDENT) {
        uint32_t at = tok(p)->pos;
        fail_at(p, "E052", at, tok(p)->end, "indent the block by four spaces", "expected an indented block");
    }
    enter_nesting(p);
    Node *n = node(p, N_BLOCK);
    int list = list_begin(p);
    advance(p);
    skip_newlines(p);
    while (kind(p) != TK_DEDENT && kind(p) != TK_EOF) {
        list_add(p, guarded(p, parse_statement));
        skip_newlines(p);
    }
    if (kind(p) == TK_DEDENT) advance(p);
    list_end(p, list, n);
    if (n->n) n->end = n->list[n->n - 1]->end;
    p->nesting--;
    return n;
}

static Node *parse_do_block(Parser *p) {
    expect(p, TK_DO);
    return parse_body(p, parse_inline_statement);
}

static Node *parse_let(Parser *p) {
    Node *n = node(p, N_LET);
    advance(p);
    if (accept(p, TK_MUT)) n->flags |= NF_MUT;
    if (kind(p) >= TK_FIRST_KEYWORD) expect_name(p, "a variable");
    if (kind(p) == TK_NAME && kind_at(p, 1) != TK_DOT && kind_at(p, 1) != TK_LBRACE && kind_at(p, 1) != TK_LPAREN) {
        n->a = node(p, str_is(tok(p)->name, "_") ? N_PWILD : N_PBIND);
        n->a->name = advance(p)->name;
        finish(p, n->a);
    } else {
        n->a = parse_pattern(p);
    }
    if (accept(p, TK_COLON)) n->b = parse_type(p);
    if (!accept(p, TK_ASSIGN)) unexpected(p, "`=`", "a variable needs an initial value: `let x = 0`");
    n->c = parse_body(p, parse_expr);
    finish(p, n);
    end_statement(p);
    return n;
}

static Node *parse_for(Parser *p) {
    Node *n = node(p, N_FOR);
    advance(p);
    n->a = parse_pattern(p);
    if (kind(p) == TK_COMMA) { /* `for k, v in map do` */
        Node *t = node_at(p, N_PTUPLE, n->a->pos);
        int list = list_begin(p);
        list_add(p, n->a);
        while (accept(p, TK_COMMA)) list_add(p, parse_pattern(p));
        list_end(p, list, t);
        n->a = finish(p, t);
    }
    expect(p, TK_IN);
    n->b = parse_expr(p);
    n->c = parse_do_block(p);
    return finish(p, n);
}

static Node *parse_while(Parser *p) {
    Node *n = node(p, N_WHILE);
    advance(p);
    if (accept(p, TK_LET)) {
        n->kind = N_WHILELET;
        n->a = parse_pattern(p);
        expect(p, TK_ASSIGN);
        n->b = parse_binary(p, 0);
        n->c = parse_do_block(p);
    } else {
        n->a = parse_expr(p);
        n->b = parse_do_block(p);
    }
    return finish(p, n);
}

static Node *parse_statement(Parser *p) {
    Node *n;
    if (kind(p) == TK_INDENT)
        fail_at(p, "E050", tok(p)->pos, tok(p)->end, "only `do`, `then`, `else`, `=` and declarations start a block", "unexpected indentation");
    switch (kind(p)) {
    case TK_FN:
        if (kind_at(p, 1) != TK_LPAREN) return parse_fn(p, NULL);
        n = parse_inline_statement(p);
        break;
    case TK_LET: return parse_let(p);
    case TK_FOR: n = parse_for(p); break;
    case TK_WHILE: n = parse_while(p); break;
    case TK_LOOP:
        n = node(p, N_LOOP);
        advance(p);
        n->a = parse_do_block(p);
        finish(p, n);
        break;
    case TK_TASK_GROUP:
        n = node(p, N_GROUP);
        advance(p);
        n->a = parse_do_block(p);
        finish(p, n);
        break;
    case TK_UNSAFE:
        advance(p);
        n = parse_do_block(p);
        break;
    case TK_WITH:
        n = node(p, N_WITH);
        advance(p);
        if (kind(p) == TK_NAME && kind_at(p, 1) == TK_ASSIGN) {
            n->name = advance(p)->name;
            advance(p);
        }
        n->a = parse_expr(p);
        n->b = parse_do_block(p);
        finish(p, n);
        break;
    case TK_DEFER:
        n = node(p, N_DEFER);
        advance(p);
        if (kind(p) == TK_DO) n->a = parse_do_block(p);
        else n->a = parse_inline_statement(p);
        finish(p, n);
        break;
    default: n = parse_inline_statement(p); break;
    }
    end_statement(p);
    return n;
}

/* ------------------------------------------------------------------ */
/* Declarations                                                        */
/* ------------------------------------------------------------------ */

static Node *parse_attributes(Parser *p) {
    if (kind(p) != TK_AT) return NULL;
    Node *n = node(p, N_ATTRS);
    int list = list_begin(p);
    while (accept(p, TK_AT)) {
        Node *a = node(p, N_ATTR);
        a->name = expect_member(p);
        if (accept(p, TK_LPAREN)) parse_args(p, a);
        list_add(p, finish(p, a));
        skip_newlines(p);
    }
    list_end(p, list, n);
    return finish(p, n);
}

/* `[T, U: Bound + Other]`, or the same in parentheses. */
static Node *parse_generics(Parser *p, int open, int close) {
    if (kind(p) != open) return NULL;
    Node *n = node(p, N_GENERICS);
    int list = list_begin(p);
    advance(p);
    while (kind(p) != close) {
        Node *t = node(p, N_TPARAM);
        t->name = expect_name(p, "a type parameter");
        if (accept(p, TK_COLON)) {
            int bounds = list_begin(p);
            do list_add(p, parse_type_core(p));
            while (accept(p, TK_PLUS));
            list_end(p, bounds, t);
        }
        list_add(p, finish(p, t));
        if (!accept(p, TK_COMMA)) break;
    }
    expect(p, close);
    list_end(p, list, n);
    return finish(p, n);
}

/* `where T: Bound, U: Other` adds bounds to declared type parameters. */
static void parse_where(Parser *p, Node *generics) {
    if (!accept(p, TK_WHERE)) return;
    do {
        Token *t = tok(p);
        Str *name = expect_name(p, "a type parameter");
        expect(p, TK_COLON);
        Node *param = NULL;
        for (int i = 0; generics && i < generics->n; i++)
            if (generics->list[i]->name == name) param = generics->list[i];
        if (!param) fail_at(p, "E050", t->pos, t->end, NULL, "`%.*s` is not a type parameter", STRARG(name));
        int bounds = list_begin(p);
        for (int i = 0; i < param->n; i++) list_add(p, param->list[i]);
        do list_add(p, parse_type_core(p));
        while (accept(p, TK_PLUS));
        list_end(p, bounds, param);
    } while (accept(p, TK_COMMA) && kind(p) == TK_NAME);
}

static Node *parse_fn(Parser *p, Node *attrs) {
    Node *n = node(p, N_FN);
    n->d = attrs;
    if (kind(p) == TK_UNSAFE) advance(p);
    expect(p, TK_FN);
    n->name = expect_member(p);
    if (kind(p) == TK_LBRACKET) {
        n->a = parse_generics(p, TK_LBRACKET, TK_RBRACKET);
    } else if (kind(p) == TK_LPAREN) { /* `fn name(T)(x: T)` */
        int i = 1;
        while (kind_at(p, i) == TK_NAME || kind_at(p, i) == TK_COMMA || kind_at(p, i) == TK_COLON || kind_at(p, i) == TK_PLUS) i++;
        if (kind_at(p, i) == TK_RPAREN && kind_at(p, i + 1) == TK_LPAREN) n->a = parse_generics(p, TK_LPAREN, TK_RPAREN);
    }
    expect(p, TK_LPAREN);
    parse_params(p, n, true);
    if (accept(p, TK_ARROW)) n->b = parse_type(p);
    parse_where(p, n->a);
    n->end = prev_end(p);
    if (accept(p, TK_ASSIGN)) {
        n->c = parse_body(p, parse_expr);
        n->flags |= NF_EXPR; /* the value of a block is that of its last statement */
        n->end = n->c->end;
    } else if (kind(p) == TK_NEWLINE && kind_at(p, 1) == TK_INDENT) {
        n->c = parse_block(p);
        n->end = n->c->end;
    }
    end_statement(p);
    return n;
}

static Node *parse_const(Parser *p, Node *attrs) {
    Node *n = node(p, N_CONST);
    n->d = attrs;
    advance(p);
    n->name = expect_name(p, "a constant");
    if (accept(p, TK_COLON)) n->b = parse_type(p);
    expect(p, TK_ASSIGN);
    n->c = parse_body(p, parse_expr);
    finish(p, n);
    end_statement(p);
    return n;
}

/* Parses the indented members of a declaration. */
static void parse_members(Parser *p, Node *owner, Node *(*member)(Parser *)) {
    end_statement(p);
    if (kind(p) != TK_INDENT) return;
    advance(p);
    int list = list_begin(p);
    skip_newlines(p);
    while (kind(p) != TK_DEDENT && kind(p) != TK_EOF) {
        list_add(p, guarded(p, member));
        skip_newlines(p);
    }
    if (kind(p) == TK_DEDENT) advance(p);
    list_end(p, list, owner);
    if (owner->n) owner->end = owner->list[owner->n - 1]->end;
}

static Node *parse_field(Parser *p) {
    Node *attrs = parse_attributes(p);
    Node *n = node(p, N_FIELDDEF);
    n->d = attrs;
    n->name = expect_member(p);
    expect(p, TK_COLON);
    n->a = parse_type(p);
    if (accept(p, TK_ASSIGN)) n->b = parse_expr(p);
    finish(p, n);
    accept(p, TK_COMMA);
    end_statement(p);
    return n;
}

static Node *parse_variant(Parser *p) {
    parse_attributes(p);
    Node *n = node(p, N_VARIANT);
    n->name = expect_name(p, "a variant");
    int close = kind(p) == TK_LPAREN ? TK_RPAREN : kind(p) == TK_LBRACE ? TK_RBRACE : 0;
    if (close) {
        advance(p);
        int list = list_begin(p);
        while (kind(p) != close) {
            Node *f = node(p, N_FIELDDEF);
            if ((kind(p) == TK_NAME || kind(p) >= TK_FIRST_KEYWORD) && kind_at(p, 1) == TK_COLON) {
                f->name = advance(p)->name;
                advance(p);
            }
            f->a = parse_type(p);
            list_add(p, finish(p, f));
            if (!accept(p, TK_COMMA)) break;
        }
        expect(p, close);
        list_end(p, list, n);
    }
    finish(p, n);
    accept(p, TK_COMMA);
    end_statement(p);
    return n;
}

static Node *parse_method(Parser *p) {
    Node *attrs = parse_attributes(p);
    if (kind(p) == TK_CONST) return parse_const(p, attrs);
    if (kind(p) == TK_EXTERN) {
        advance(p);
        Node *n = parse_fn(p, attrs);
        n->flags |= NF_EXTERN;
        return n;
    }
    if (kind(p) == TK_TYPE) { /* associated types are documentation only */
        while (kind(p) != TK_NEWLINE && kind(p) != TK_EOF) advance(p);
        Node *n = node(p, N_ALIAS);
        end_statement(p);
        return n;
    }
    if (kind(p) != TK_FN && kind(p) != TK_UNSAFE) unexpected(p, "`fn`", NULL);
    return parse_fn(p, attrs);
}

static Node *parse_type_decl(Parser *p, int k, Node *attrs, Node *(*member)(Parser *)) {
    static const char *const what[] = {[N_STRUCT] = "a struct", [N_ENUM] = "an enum", [N_TRAIT] = "a trait"};
    Node *n = node(p, k);
    n->d = attrs;
    advance(p);
    n->name = expect_name(p, what[k]);
    n->a = kind(p) == TK_LBRACKET ? parse_generics(p, TK_LBRACKET, TK_RBRACKET) : parse_generics(p, TK_LPAREN, TK_RPAREN);
    parse_where(p, n->a);
    finish(p, n);
    parse_members(p, n, member);
    return n;
}

static Node *parse_impl(Parser *p) {
    Node *n = node(p, N_IMPL);
    advance(p);
    if (kind(p) == TK_LPAREN) n->c = parse_generics(p, TK_LPAREN, TK_RPAREN);
    else if (kind(p) == TK_LBRACKET) n->c = parse_generics(p, TK_LBRACKET, TK_RBRACKET);
    n->a = parse_type(p);
    if (accept(p, TK_AS)) n->b = parse_type(p);
    parse_where(p, n->c);
    finish(p, n);
    parse_members(p, n, parse_method);
    return n;
}

static Node *parse_use(Parser *p) {
    Node *n = node(p, N_USE);
    advance(p);
    int path = list_begin(p);
    Node *names = NULL;
    for (;;) {
        if (kind(p) == TK_LBRACE) {
            names = node(p, N_LIST);
            advance(p);
            int items = list_begin(p);
            while (kind(p) != TK_RBRACE) {
                Node *item = node(p, N_NAMED);
                item->name = expect_member(p);
                finish(p, item);
                if (accept(p, TK_AS)) { /* `{ name as other }` */
                    item->a = node(p, N_NAME);
                    item->a->name = expect_name(p, "an import");
                    finish(p, item->a);
                }
                list_add(p, item);
                if (!accept(p, TK_COMMA)) break;
            }
            expect(p, TK_RBRACE);
            list_end(p, items, names);
            finish(p, names);
            break;
        }
        Node *part = node(p, N_NAME);
        part->name = expect_member(p);
        list_add(p, finish(p, part));
        if (!accept(p, TK_DOT)) break;
    }
    list_end(p, path, n);
    n->a = names;
    if (!names && accept(p, TK_AS)) n->name = expect_name(p, "an import");
    finish(p, n);
    end_statement(p);
    return n;
}

static Node *parse_extern_fn(Parser *p) {
    Node *n = parse_fn(p, parse_attributes(p));
    n->flags |= NF_EXTERN;
    return n;
}

static Node *parse_item(Parser *p) {
    Node *attrs = parse_attributes(p);
    Node *n;
    switch (kind(p)) {
    case TK_USE: return parse_use(p);
    case TK_CONST: return parse_const(p, attrs);
    case TK_STRUCT: return parse_type_decl(p, N_STRUCT, attrs, parse_field);
    case TK_ENUM: return parse_type_decl(p, N_ENUM, attrs, parse_variant);
    case TK_TRAIT: return parse_type_decl(p, N_TRAIT, attrs, parse_method);
    case TK_IMPL: return parse_impl(p);
    case TK_TYPE:
        n = node(p, N_ALIAS);
        advance(p);
        n->name = expect_name(p, "a type");
        n->a = kind(p) == TK_LBRACKET ? parse_generics(p, TK_LBRACKET, TK_RBRACKET) : parse_generics(p, TK_LPAREN, TK_RPAREN);
        expect(p, TK_ASSIGN);
        n->b = parse_type(p);
        finish(p, n);
        end_statement(p);
        return n;
    case TK_EXTERN:
        if (kind_at(p, 1) == TK_FN) {
            advance(p);
            n = parse_fn(p, attrs);
            n->flags |= NF_EXTERN;
            return n;
        }
        n = node(p, N_EXTERN);
        n->d = attrs;
        advance(p);
        if (kind(p) != TK_STR) unexpected(p, "the name of a library", "foreign functions are declared in a block: `extern \"m\"`");
        n->name = parse_string(p)->val.s;
        finish(p, n);
        parse_members(p, n, parse_extern_fn);
        return n;
    case TK_FN:
        if (kind_at(p, 1) != TK_LPAREN) return parse_fn(p, attrs);
        break;
    case TK_UNSAFE:
        if (kind_at(p, 1) == TK_FN) return parse_fn(p, attrs);
        break;
    default: break;
    }
    if (attrs)
        fail_at(p, "E050", attrs->pos, attrs->end, NULL, "an attribute must be followed by a declaration");
    return parse_statement(p);
}

Node *parse_module(Source *src, Arena *arena, Diags *diags) {
    Parser p = {.src = src, .arena = arena, .diags = diags};
    lex(src, 0, src->len, false, false, &p.toks, diags);
    Node *n = node_at(&p, N_MODULE, 0);
    int list = list_begin(&p);
    skip_newlines(&p);
    while (kind(&p) != TK_EOF) {
        list_add(&p, guarded(&p, parse_item));
        while (kind(&p) == TK_NEWLINE || kind(&p) == TK_DEDENT) advance(&p);
    }
    list_end(&p, list, n);
    n->end = src->len;
    free(p.toks.v);
    free(p.scratch);
    return n;
}
