/* lexer.c - source text to tokens.
 *
 * Indentation is significant: the lexer turns it into INDENT and DEDENT
 * tokens, one level being four spaces. Inside brackets line breaks have no
 * meaning, except that a line ending in `do`, `then`, `else`, `=>` or `=`
 * followed by a deeper line starts an indented block there as well:
 *
 *     items.filter(t => match wanted do
 *         case Some(d) then t.done == d
 *         case none then true)
 *
 * Such a nested block ends at a shallower line, at the closing bracket, or at
 * a comma of the brackets around it.
 * A line that starts with `.name`, `?.`, `|>`, `and` or `or` continues the
 * previous one, as does the line after a trailing backslash. */
#include "ast.h"

static const char *const token_text[] = {
#define X(name, text) text,
    TOKENS(X)
#undef X
};

const char *token_name(int kind) { return token_text[kind]; }

static SymTab keywords;

static void init_keywords(void) {
    for (int k = TK_FIRST_KEYWORD; k < TK_COUNT; k++) symtab_set(&keywords, str_intern_c(token_text[k]), v_int(k));
    symtab_set(&keywords, str_intern_c("None"), v_int(TK_NONE));
}

bool is_keyword(const Str *s) {
    if (!keywords.count) init_keywords();
    return symtab_get(&keywords, str_intern_str((Str *)s)) != NULL;
}

/* ------------------------------------------------------------------ */

typedef struct Region { /* an area in which line breaks are significant */
    int depth;          /* number of open brackets around it */
    int first;          /* index of its first entry in `indents` */
} Region;

typedef struct Lexer {
    Source *src;
    const char *text;
    uint32_t pos, end;
    Tokens *out;
    Diags *diags;
    bool comments;
    int brackets;
    Region *regions;
    int nregions, capregions;
    int *indents; /* columns of the open blocks */
    int nindents, capindents;
} Lexer;

static int peek(Lexer *lx, uint32_t offset) {
    return lx->pos + offset < lx->end ? (unsigned char)lx->text[lx->pos + offset] : 0;
}

static void emit(Lexer *lx, int kind, uint32_t pos, uint32_t end, Str *name) {
    Tokens *t = lx->out;
    if (t->n == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 256;
        t->v = xrealloc(t->v, (size_t)t->cap * sizeof(Token));
    }
    t->v[t->n++] = (Token){(uint8_t)kind, pos, end, name};
}

/* The last token that is not a comment. */
static int last_kind(Lexer *lx) {
    for (int i = lx->out->n - 1; i >= 0; i--)
        if (lx->out->v[i].kind != TK_COMMENT) return lx->out->v[i].kind;
    return TK_NEWLINE;
}

static void lex_error(Lexer *lx, const char *code, uint32_t pos, uint32_t end, const char *help, const char *msg) {
    diag_add(lx->diags, code, lx->src, pos, end, help ? str_c(help) : NULL, "%s", msg);
}

static void push_indent(Lexer *lx, int column) {
    if (lx->nindents == lx->capindents) {
        lx->capindents = lx->capindents ? lx->capindents * 2 : 16;
        lx->indents = xrealloc(lx->indents, (size_t)lx->capindents * sizeof(int));
    }
    lx->indents[lx->nindents++] = column;
}

static void push_region(Lexer *lx) {
    if (lx->nregions == lx->capregions) {
        lx->capregions = lx->capregions ? lx->capregions * 2 : 8;
        lx->regions = xrealloc(lx->regions, (size_t)lx->capregions * sizeof(Region));
    }
    lx->regions[lx->nregions++] = (Region){lx->brackets, lx->nindents};
}

static Region *region(Lexer *lx) { return &lx->regions[lx->nregions - 1]; }

static bool layout_active(Lexer *lx) { return lx->nregions > 0 && region(lx)->depth == lx->brackets; }

static void end_line(Lexer *lx, uint32_t pos) {
    int last = last_kind(lx);
    if (last != TK_NEWLINE && last != TK_INDENT && last != TK_DEDENT) emit(lx, TK_NEWLINE, pos, pos, NULL);
}

/* Closes a block region inside brackets. */
static void close_region(Lexer *lx, uint32_t pos) {
    end_line(lx, pos);
    while (lx->nindents > region(lx)->first) {
        lx->nindents--;
        emit(lx, TK_DEDENT, pos, pos, NULL);
    }
    lx->nregions--;
}

/* ------------------------------------------------------------------ */
/* Comments and line structure                                         */
/* ------------------------------------------------------------------ */

static void skip_comment(Lexer *lx) {
    uint32_t start = lx->pos;
    if (peek(lx, 1) == '#' && peek(lx, 2) == '#') {
        lx->pos += 3;
        while (lx->pos < lx->end && !(peek(lx, 0) == '#' && peek(lx, 1) == '#' && peek(lx, 2) == '#')) lx->pos++;
        if (lx->pos >= lx->end) {
            lex_error(lx, "E001", start, start + 3, "close the block comment with ###", "unterminated block comment");
            return;
        }
        lx->pos += 3;
    } else {
        while (lx->pos < lx->end && peek(lx, 0) != '\n') lx->pos++;
        if (lx->pos > start && lx->text[lx->pos - 1] == '\r') lx->pos--;
    }
    if (lx->comments) emit(lx, TK_COMMENT, start, lx->pos, NULL);
}

static bool starts_word(Lexer *lx, uint32_t at, const char *word) {
    size_t n = strlen(word);
    if (at + n > lx->end || memcmp(lx->text + at, word, n) != 0) return false;
    unsigned char next = at + n < lx->end ? (unsigned char)lx->text[at + n] : 0;
    return !(next == '_' || next >= 128 || (next >= '0' && next <= '9') || (next >= 'a' && next <= 'z') ||
             (next >= 'A' && next <= 'Z'));
}

/* Called at the start of a line where line breaks matter: skips blank lines
 * and comments, then emits the tokens the indentation of the next line of
 * code stands for. */
static void start_line(Lexer *lx) {
    uint32_t newline = lx->pos ? lx->pos - 1 : 0;
    int column;
    for (;;) {
        uint32_t line = lx->pos;
        while (peek(lx, 0) == ' ') lx->pos++;
        column = (int)(lx->pos - line);
        int c = peek(lx, 0);
        if (c == '\t') {
            lex_error(lx, "E002", lx->pos, lx->pos + 1, "use four spaces per indentation level",
                      "tabs are not allowed in indentation");
            while (peek(lx, 0) == '\t' || peek(lx, 0) == ' ') column += peek(lx, 0) == '\t' ? 4 : 1, lx->pos++;
            c = peek(lx, 0);
        }
        if (c == '#') {
            skip_comment(lx);
            while (peek(lx, 0) == ' ' || peek(lx, 0) == '\r') lx->pos++;
            c = peek(lx, 0);
            if (c != '\n' && lx->pos < lx->end) break;
        }
        if (c == '\r' && peek(lx, 1) == '\n') lx->pos++, c = '\n';
        if (lx->pos >= lx->end) {
            end_line(lx, newline);
            return;
        }
        if (c != '\n') break;
        lx->pos++;
    }

    int c = peek(lx, 0), d = peek(lx, 1);
    int last = last_kind(lx);
    bool continues = (c == '.' && d != '.') || (c == '?' && d == '.') || (c == '|' && d == '>') ||
                     starts_word(lx, lx->pos, "and") || starts_word(lx, lx->pos, "or");
    if (continues && last != TK_NEWLINE && last != TK_INDENT && last != TK_DEDENT) return;

    Region *r = region(lx);
    int current = lx->nindents > r->first ? lx->indents[lx->nindents - 1] : 0;
    if (column > current) {
        /* a block inside brackets may start at any deeper level */
        bool anywhere = lx->nregions > 1 && lx->nindents == r->first;
        if (column % 4 != 0)
            lex_error(lx, "E002", lx->pos - (uint32_t)column, lx->pos, "align the line to an AXON indentation level",
                      "indentation must be a multiple of four spaces");
        else if (column != current + 4 && !anywhere)
            lex_error(lx, "E002", lx->pos - (uint32_t)column, lx->pos,
                      "indent exactly one level (four spaces) at a time", "unexpected indentation jump");
        end_line(lx, newline);
        push_indent(lx, column);
        emit(lx, TK_INDENT, lx->pos, lx->pos, NULL);
        return;
    }
    end_line(lx, newline);
    while (lx->nindents > r->first && lx->indents[lx->nindents - 1] > column) {
        lx->nindents--;
        emit(lx, TK_DEDENT, lx->pos, lx->pos, NULL);
    }
    if (lx->nregions > 1 && lx->nindents == r->first) {
        lx->nregions--; /* the block inside the brackets is over */
        return;
    }
    current = lx->nindents > r->first ? lx->indents[lx->nindents - 1] : 0;
    if (column != current)
        lex_error(lx, "E002", lx->pos - (uint32_t)column, lx->pos, NULL,
                  column % 4 ? "indentation must be a multiple of four spaces"
                             : "dedent does not match any outer indentation level");
}

/* A line break inside brackets: starts a block if one is announced. */
static void newline_in_brackets(Lexer *lx) {
    int last = last_kind(lx);
    if (last != TK_DO && last != TK_THEN && last != TK_ELSE && last != TK_FATARROW && last != TK_ASSIGN) return;
    if (lx->nregions == 0) return; /* inside an f-string */
    uint32_t p = lx->pos, line = p;
    for (;;) {
        line = p;
        while (p < lx->end && lx->text[p] == ' ') p++;
        if (p < lx->end && lx->text[p] == '#')
            while (p < lx->end && lx->text[p] != '\n') p++;
        if (p < lx->end && lx->text[p] == '\r') p++;
        if (p >= lx->end) return;
        if (lx->text[p] != '\n') break;
        p++;
    }
    int column = (int)(p - line);
    int outer = lx->nindents ? lx->indents[lx->nindents - 1] : 0;
    if (column <= outer) return;
    push_region(lx);
    start_line(lx);
}

/* ------------------------------------------------------------------ */
/* Literals                                                            */
/* ------------------------------------------------------------------ */

static bool is_digit(int c) { return c >= '0' && c <= '9'; }
static bool is_alnum(int c) {
    return is_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static void digits(Lexer *lx) {
    while (is_digit(peek(lx, 0)) || (peek(lx, 0) == '_' && is_digit(peek(lx, 1)))) lx->pos++;
}

static void lex_number(Lexer *lx) {
    uint32_t start = lx->pos;
    int kind = TK_INT;
    int c = peek(lx, 1) | 32;
    if (last_kind(lx) == TK_DOT) { /* `pair.0.1` is two projections */
        while (is_digit(peek(lx, 0))) lx->pos++;
        emit(lx, TK_INT, start, lx->pos, NULL);
        return;
    }
    if (peek(lx, 0) == '0' && (c == 'x' || c == 'b' || c == 'o')) {
        lx->pos += 2;
        while (is_alnum(peek(lx, 0)) || peek(lx, 0) == '_') lx->pos++;
    } else {
        digits(lx);
        if (peek(lx, 0) == '.' && is_digit(peek(lx, 1))) {
            kind = TK_FLOAT;
            lx->pos++;
            digits(lx);
        }
        int e = peek(lx, 1);
        if ((peek(lx, 0) | 32) == 'e' && (is_digit(e) || ((e == '+' || e == '-') && is_digit(peek(lx, 2))))) {
            kind = TK_FLOAT;
            lx->pos += 2;
            digits(lx);
        }
        if (peek(lx, 0) == '_' && is_alnum(peek(lx, 1))) { /* a suffix: 1_u64 */
            lx->pos++;
            while (is_alnum(peek(lx, 0))) lx->pos++;
        }
    }
    if (is_alnum(peek(lx, 0)) || peek(lx, 0) == '_') {
        while (is_alnum(peek(lx, 0)) || peek(lx, 0) == '_') lx->pos++;
        lex_error(lx, "E001", start, lx->pos, NULL, "invalid number");
    }
    emit(lx, kind, start, lx->pos, NULL);
}

/* Moves past a string that starts at p (at its first quote). Returns the
 * offset behind it, or 0 when it is unterminated. */
uint32_t skip_string(const char *t, uint32_t end, uint32_t p, bool raw, bool interpolated) {
    bool triple = p + 2 < end && t[p + 1] == '"' && t[p + 2] == '"';
    p += triple ? 3 : 1;
    int depth = 0; /* of braces in an interpolation */
    while (p < end) {
        char c = t[p];
        if (depth == 0 && c == '"') {
            if (!triple) return p + 1;
            if (p + 2 < end && t[p + 1] == '"' && t[p + 2] == '"') return p + 3;
        } else if (c == '\n' && !triple) {
            return 0;
        } else if (c == '\\' && !(raw && triple)) {
            p++;
        } else if (interpolated && c == '{') {
            if (depth == 0 && p + 1 < end && t[p + 1] == '{') p++;
            else depth++;
        } else if (interpolated && c == '}') {
            if (depth > 0) depth--;
        } else if (depth > 0 && c == '\'') {
            p = skip_char(t, end, p);
            continue;
        } else if (depth > 0 && c == '"') {
            p = skip_string(t, end, p, t[p - 1] == 'r', t[p - 1] == 'f');
            if (!p) return 0;
            continue;
        }
        p++;
    }
    return 0;
}

/* Moves past a character literal, or just the quote if it is none. */
uint32_t skip_char(const char *t, uint32_t end, uint32_t p) {
    uint32_t q = p + 1;
    if (q < end && t[q] == '\\') q++;
    for (q++; q < end && q < p + 12; q++)
        if (t[q] == '\'') return q + 1;
    return p + 1;
}

static void lex_string(Lexer *lx, int kind) {
    uint32_t start = lx->pos;
    uint32_t quote = kind == TK_STR ? start : start + 1;
    uint32_t end = skip_string(lx->text, lx->end, quote, kind == TK_RAWSTR, kind == TK_FSTR);
    if (!end) {
        bool triple = quote + 2 < lx->end && lx->text[quote + 1] == '"' && lx->text[quote + 2] == '"';
        while (lx->pos < lx->end && (triple || peek(lx, 0) != '\n')) lx->pos++;
        lex_error(lx, "E001", start, triple ? quote + 3 : lx->pos,
                  triple ? NULL : "strings cannot span lines; use a triple-quoted string",
                  "unterminated string literal");
        emit(lx, TK_ERROR, start, lx->pos, NULL);
        return;
    }
    lx->pos = end;
    emit(lx, kind, start, end, NULL);
}

static void lex_char(Lexer *lx) {
    uint32_t start = lx->pos++;
    if (peek(lx, 0) == '\\') {
        lx->pos += 2;
        if (peek(lx, 0) == '{')
            while (lx->pos < lx->end && peek(lx, 0) != '}' && peek(lx, 0) != '\n') lx->pos++;
        while (is_alnum(peek(lx, 0)) || peek(lx, 0) == '}') lx->pos++;
    } else {
        uint32_t cp;
        int n = utf8_decode(lx->text + lx->pos, lx->text + lx->end, &cp);
        if (n && cp != '\'' && cp != '\n') lx->pos += (uint32_t)n;
    }
    if (peek(lx, 0) != '\'' || lx->pos == start + 1) {
        lex_error(lx, "E001", start, lx->pos, "character literals contain exactly one Unicode scalar value",
                  "invalid character literal");
        emit(lx, TK_ERROR, start, lx->pos, NULL);
        return;
    }
    lx->pos++;
    emit(lx, TK_CHAR, start, lx->pos, NULL);
}

/* ------------------------------------------------------------------ */
/* Names and operators                                                 */
/* ------------------------------------------------------------------ */

/* `task`, `select`, `type` and `capture` are keywords only where they begin
 * something: `task do`, `select` before `case`, `type Name = ...`, and
 * `capture (x) fn(...)`. Elsewhere they are names like any other. */
static bool begins_something(Lexer *lx, int kind) {
    const char *t = lx->text;
    uint32_t p = lx->pos, end = lx->end;
    int last = last_kind(lx);
    if (last == TK_DOT || last == TK_QDOT) return false;
    while (p < end && (t[p] == ' ' || t[p] == '\t')) p++;
    int c = p < end ? (unsigned char)t[p] : 0;
    switch (kind) {
    case TK_TASK: return starts_word(lx, p, "do");
    case TK_SELECT:
        if (starts_word(lx, p, "do")) return true;
        while (p < end && t[p] != '\n') { /* only a comment may follow */
            if (t[p] == '#') while (p < end && t[p] != '\n') p++;
            else if (t[p] == ' ' || t[p] == '\r') p++;
            else return false;
        }
        while (p < end && (t[p] == '\n' || t[p] == '\r' || t[p] == ' ')) p++;
        return starts_word(lx, p, "case");
    case TK_TYPE:
        return (last == TK_NEWLINE || last == TK_INDENT || last == TK_DEDENT) && (is_alnum(c) || c == '_' || c >= 128);
    case TK_CAPTURE:
        if (c != '(') return false;
        while (p < end && t[p] != ')' && t[p] != '\n') p++;
        p++;
        while (p < end && t[p] == ' ') p++;
        c = p < end ? (unsigned char)t[p] : 0;
        return is_alnum(c) || c == '_' || c == '(' || c >= 128;
    default: return true;
    }
}

static void lex_name(Lexer *lx) {
    uint32_t start = lx->pos;
    while (is_alnum(peek(lx, 0)) || peek(lx, 0) == '_' || peek(lx, 0) >= 128) lx->pos++;
    if (!utf8_valid(lx->text + start, lx->pos - start))
        lex_error(lx, "E001", start, lx->pos, "save the file as UTF-8", "this is not valid UTF-8 text");
    Str *name = str_intern(lx->text + start, lx->pos - start);
    Value *k = symtab_get(&keywords, name);
    emit(lx, k && begins_something(lx, (int)k->i) ? (int)k->i : TK_NAME, start, lx->pos, name);
}

static void lex_operator(Lexer *lx) {
    int a = peek(lx, 0), b = peek(lx, 1), c = peek(lx, 2);
    int kind = 0;
    uint32_t len = 1;
#define TWO(second, k) if (b == second) { kind = k; len = 2; break; }
    switch (a) {
    case '(': kind = TK_LPAREN; break;
    case ')': kind = TK_RPAREN; break;
    case '[': kind = TK_LBRACKET; break;
    case ']': kind = TK_RBRACKET; break;
    case '{': kind = TK_LBRACE; break;
    case '}': kind = TK_RBRACE; break;
    case ',': kind = TK_COMMA; break;
    case ':': kind = TK_COLON; break;
    case ';': kind = TK_SEMICOLON; break;
    case '~': kind = TK_TILDE; break;
    case '@': kind = TK_AT; break;
    case '.':
        if (b == '.' && c == '=') kind = TK_DOTDOTEQ, len = 3;
        else if (b == '.' && c == '.') kind = TK_ELLIPSIS, len = 3;
        else if (b == '.') kind = TK_DOTDOT, len = 2;
        else kind = TK_DOT;
        break;
    case '?': TWO('.', TK_QDOT) kind = TK_QUESTION; break;
    case '!': TWO('=', TK_NE) kind = TK_BANG; break;
    case '-': TWO('>', TK_ARROW) TWO('=', TK_MINUSEQ) kind = TK_MINUS; break;
    case '=': TWO('>', TK_FATARROW) TWO('=', TK_EQ) kind = TK_ASSIGN; break;
    case '|': TWO('>', TK_PIPEGT) TWO('=', TK_PIPEEQ) kind = TK_PIPE; break;
    case '+': TWO('=', TK_PLUSEQ) kind = TK_PLUS; break;
    case '*': TWO('=', TK_STAREQ) kind = TK_STAR; break;
    case '/': TWO('=', TK_SLASHEQ) kind = TK_SLASH; break;
    case '%': TWO('=', TK_PERCENTEQ) kind = TK_PERCENT; break;
    case '&': TWO('=', TK_AMPEQ) kind = TK_AMP; break;
    case '^': TWO('=', TK_CARETEQ) kind = TK_CARET; break;
    case '<':
        if (b == '<' && c == '=') { kind = TK_SHLEQ; len = 3; break; }
        TWO('<', TK_SHL) TWO('=', TK_LE) kind = TK_LT; break;
    case '>':
        if (b == '>' && c == '=') { kind = TK_SHREQ; len = 3; break; }
        TWO('>', TK_SHR) TWO('=', TK_GE) kind = TK_GT; break;
    default: break;
    }
#undef TWO
    uint32_t start = lx->pos;
    if (!kind) {
        lx->pos++;
        char msg[64];
        snprintf(msg, sizeof msg, a >= 32 && a < 127 ? "unexpected character `%c`" : "unexpected character \\x%02x", a);
        lex_error(lx, "E001", start, lx->pos, NULL, msg);
        return;
    }
    if (kind == TK_LPAREN || kind == TK_LBRACKET || kind == TK_LBRACE) {
        lx->brackets++;
    } else if ((kind == TK_RPAREN || kind == TK_RBRACKET || kind == TK_RBRACE) && lx->brackets > 0) {
        if (lx->nregions > 1 && layout_active(lx)) close_region(lx, start);
        lx->brackets--;
    } else if (kind == TK_COMMA && lx->nregions > 1 && layout_active(lx)) {
        close_region(lx, start);
    }
    lx->pos += len;
    emit(lx, kind, start, lx->pos, NULL);
}

/* ------------------------------------------------------------------ */

void lex(Source *src, uint32_t start, uint32_t end, bool inside, bool comments, Tokens *out, Diags *diags) {
    if (!keywords.count) init_keywords();
    Lexer lx = {.src = src, .text = src->text, .pos = start, .end = end, .out = out, .diags = diags, .comments = comments};
    if (inside) {
        lx.brackets = 1;
    } else {
        if (end - start >= 3 && memcmp(src->text + start, "\xEF\xBB\xBF", 3) == 0) lx.pos += 3;
        if (peek(&lx, 0) == '#' && peek(&lx, 1) == '!')
            while (lx.pos < end && peek(&lx, 0) != '\n') lx.pos++;
        push_region(&lx);
        start_line(&lx);
    }
    while (lx.pos < lx.end) {
        int c = peek(&lx, 0);
        if (c == ' ' || c == '\t' || c == '\r') {
            lx.pos++;
        } else if (c == '\n') {
            lx.pos++;
            if (layout_active(&lx)) start_line(&lx);
            else newline_in_brackets(&lx);
        } else if (c == '#') {
            skip_comment(&lx);
        } else if (c == '\\' && (peek(&lx, 1) == '\n' || (peek(&lx, 1) == '\r' && peek(&lx, 2) == '\n'))) {
            lx.pos += peek(&lx, 1) == '\r' ? 3 : 2;
        } else if (is_digit(c)) {
            lex_number(&lx);
        } else if (c == '"') {
            lex_string(&lx, TK_STR);
        } else if (c == 'f' && peek(&lx, 1) == '"') {
            lex_string(&lx, TK_FSTR);
        } else if (c == 'r' && peek(&lx, 1) == '"') {
            lex_string(&lx, TK_RAWSTR);
        } else if (c == '\'') {
            lex_char(&lx);
        } else if (is_alnum(c) || c == '_' || c >= 128) {
            lex_name(&lx);
        } else {
            lex_operator(&lx);
        }
    }
    if (!inside) {
        while (lx.nregions > 1) close_region(&lx, end);
        end_line(&lx, end);
        while (lx.nindents-- > 0) emit(&lx, TK_DEDENT, end, end, NULL);
    }
    emit(&lx, TK_EOF, end, end, NULL);
    free(lx.regions);
    free(lx.indents);
}
