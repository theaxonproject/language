/* ast.h - tokens and syntax trees, shared by the lexer, the parser, the
 * compiler and the natives that hand trees to the tools written in AXON. */
#ifndef AXON_AST_H
#define AXON_AST_H

#include "axon.h"

/* ------------------------------------------------------------------ */
/* Tokens                                                              */
/* ------------------------------------------------------------------ */

#define TOKENS(X)                                                              \
    X(EOF, "end of file") X(NEWLINE, "end of line") X(INDENT, "indentation")   \
    X(DEDENT, "end of block") X(COMMENT, "comment") X(ERROR, "invalid token")  \
    X(NAME, "name") X(INT, "integer") X(FLOAT, "float") X(STR, "string")       \
    X(RAWSTR, "raw string") X(FSTR, "f-string") X(CHAR, "character")           \
    X(LPAREN, "(") X(RPAREN, ")") X(LBRACKET, "[") X(RBRACKET, "]")            \
    X(LBRACE, "{") X(RBRACE, "}") X(COMMA, ",") X(COLON, ":")                  \
    X(SEMICOLON, ";") X(DOT, ".") X(DOTDOT, "..") X(DOTDOTEQ, "..=")           \
    X(ELLIPSIS, "...") X(QDOT, "?.") X(QUESTION, "?") X(BANG, "!") X(AT, "@")  \
    X(ARROW, "->") X(FATARROW, "=>") X(PIPEGT, "|>")                           \
    X(PLUS, "+") X(MINUS, "-") X(STAR, "*") X(SLASH, "/") X(PERCENT, "%")      \
    X(AMP, "&") X(PIPE, "|") X(CARET, "^") X(TILDE, "~") X(SHL, "<<")          \
    X(SHR, ">>") X(EQ, "==") X(NE, "!=") X(LT, "<") X(LE, "<=") X(GT, ">")     \
    X(GE, ">=") X(ASSIGN, "=") X(PLUSEQ, "+=") X(MINUSEQ, "-=")                \
    X(STAREQ, "*=") X(SLASHEQ, "/=") X(PERCENTEQ, "%=") X(AMPEQ, "&=")         \
    X(PIPEEQ, "|=") X(CARETEQ, "^=") X(SHLEQ, "<<=") X(SHREQ, ">>=")           \
    X(AND, "and") X(AS, "as") X(BREAK, "break") X(CAPTURE, "capture")          \
    X(CASE, "case") X(CATCH, "catch") X(CONST, "const")                        \
    X(CONTINUE, "continue") X(DEFER, "defer") X(DO, "do") X(DYN, "dyn")        \
    X(ELSE, "else") X(ENUM, "enum") X(EXTERN, "extern") X(FALSE, "false")      \
    X(FN, "fn") X(FOR, "for") X(IF, "if") X(IMPL, "impl") X(IN, "in")          \
    X(IS, "is") X(LET, "let") X(LOOP, "loop") X(MATCH, "match") X(MUT, "mut")  \
    X(NONE, "none") X(NOT, "not") X(OR, "or") X(REF, "ref")                    \
    X(RETURN, "return") X(SELECT, "select") X(SELF, "self")                    \
    X(STRUCT, "struct") X(TASK, "task") X(TASK_GROUP, "task_group")            \
    X(THEN, "then") X(TRAIT, "trait") X(TRUE, "true") X(TRY, "try")            \
    X(TYPE, "type") X(UNSAFE, "unsafe") X(USE, "use") X(WHERE, "where")        \
    X(WHILE, "while") X(WITH, "with")

enum {
#define X(name, text) TK_##name,
    TOKENS(X)
#undef X
    TK_COUNT
};
#define TK_FIRST_KEYWORD TK_AND

typedef struct Token {
    uint8_t kind;
    uint32_t pos, end; /* byte offsets in the source */
    Str *name;         /* names and keywords */
} Token;

typedef struct Tokens {
    Token *v;
    int n, cap;
} Tokens;

/* Tokenizes src[start, end). With `inside` set the text is treated as if it
 * were enclosed in brackets, so line breaks have no meaning (f-strings). */
void lex(Source *src, uint32_t start, uint32_t end, bool inside, bool comments, Tokens *out, Diags *diags);
uint32_t skip_string(const char *text, uint32_t end, uint32_t pos, bool raw, bool interpolated);
uint32_t skip_char(const char *text, uint32_t end, uint32_t pos);
const char *token_name(int kind);
bool is_keyword(const Str *s);

/* ------------------------------------------------------------------ */
/* Syntax trees                                                        */
/* ------------------------------------------------------------------ */

/* Every node has the same shape; the comments say which members a kind uses.
 * `x?` marks members that may be NULL. */
#define NODES(X)                                                               \
    /* expressions */                                                          \
    X(INT)      /* val; op = value kind of the suffix, or 0 */                 \
    X(FLOAT)    /* val; op */                                                  \
    X(STR)      /* val */                                                      \
    X(CHAR)     /* val: a string with one character */                         \
    X(BOOL)     /* val */                                                      \
    X(NONE)     /* */                                                          \
    X(FSTR)     /* list: N_STR, N_FMT or any expression */                     \
    X(FMT)      /* a = expression, b = format specification (N_FSTR) */        \
    X(NAME)     /* name */                                                     \
    X(CALL)     /* a = callee, list = arguments (N_NAMED for `x: e`) */        \
    X(NAMED)    /* name, a = value */                                          \
    X(FIELD)    /* a, name */                                                  \
    X(OPTFIELD) /* a, name: `a?.name` */                                       \
    X(TUPGET)   /* a, op = position */                                         \
    X(INDEX)    /* a, b */                                                     \
    X(BIN)      /* op = token, a, b */                                         \
    X(AND)      /* a, b */                                                     \
    X(OR)       /* a, b */                                                     \
    X(NOT)      /* a */                                                        \
    X(NEG)      /* a */                                                        \
    X(BITNOT)   /* a */                                                        \
    X(IS)       /* a, b = type or N_NONE; NF_NOT */                            \
    X(REF)      /* a; NF_MUT */                                                \
    X(DEREF)    /* a */                                                        \
    X(RANGE)    /* a?, b?; NF_INCL */                                          \
    X(LIST)     /* list */                                                     \
    X(REPEAT)   /* a = element, b = count */                                   \
    X(TUPLE)    /* list */                                                     \
    X(MAP)      /* list: key, value, key, value, ... */                        \
    X(RECORD)   /* a = type, list = N_NAMED */                                 \
    X(IF)       /* a = condition, b = then, c? = else */                       \
    X(IFLET)    /* a = pattern, b = value, c = then, d? = else */              \
    X(MATCH)    /* a = value, list = N_ARM */                                  \
    X(ARM)      /* a = pattern, b? = guard, c = body */                        \
    X(TRY)      /* a, b? = fallback, name? = catch name */                     \
    X(CAST)     /* a, b = type */                                              \
    X(TASK)     /* a = expression or block */                                  \
    X(SELECT)   /* list = N_ARM: a? = pattern, b? = operation, c = body */     \
    X(FN)       /* functions and closures, see below */                        \
    X(BLOCK)    /* list = statements; the value is that of the last one */     \
    /* statements */                                                           \
    X(LET)      /* a = pattern, b? = type, c = value; NF_MUT */                \
    X(ASSIGN)   /* op = token, a = target, b = value */                        \
    X(RETURN)   /* a? */                                                       \
    X(BREAK)    /* */                                                          \
    X(CONTINUE) /* */                                                          \
    X(DEFER)    /* a */                                                        \
    X(FOR)      /* a = pattern, b = iterable, c = body */                      \
    X(WHILE)    /* a = condition, b = body */                                  \
    X(WHILELET) /* a = pattern, b = value, c = body */                         \
    X(LOOP)     /* a = body */                                                 \
    X(GROUP)    /* a = body */                                                 \
    X(WITH)     /* name?, a = resource, b = body */                            \
    /* patterns */                                                             \
    X(PWILD)    /* */                                                          \
    X(PBIND)    /* name, a? = type */                                          \
    X(PLIT)     /* a = literal */                                              \
    X(PRANGE)   /* a?, b?; NF_INCL */                                          \
    X(PVARIANT) /* a = path (N_NAME or N_FIELD), list = patterns or N_NAMED */ \
    X(PSTRUCT)  /* a = path, list = N_NAMED */                                 \
    X(PTUPLE)   /* list */                                                     \
    X(PVEC)     /* list; may contain one N_PREST */                            \
    X(PREST)    /* name? */                                                    \
    X(POR)      /* list */                                                     \
    /* types */                                                                \
    X(TNAME)    /* name, a? = qualifier, list = arguments */                   \
    X(TOPT)     /* a */                                                        \
    X(TRES)     /* a, b? */                                                    \
    X(TREF)     /* a; NF_MUT */                                                \
    X(TPTR)     /* a; NF_MUT */                                                \
    X(TARRAY)   /* a, b = length */                                            \
    X(TSLICE)   /* a */                                                        \
    X(TTUPLE)   /* list */                                                     \
    X(TFN)      /* list = parameter types, a? = result */                      \
    /* declarations */                                                         \
    X(PARAM)    /* name, a? = type, b? = default; NF_MUT NF_SELF NF_VARIADIC */\
    X(GENERICS) /* list = N_TPARAM */                                          \
    X(TPARAM)   /* name, list = bounds */                                      \
    X(ATTRS)    /* list = N_ATTR */                                            \
    X(ATTR)     /* name, list = arguments */                                   \
    X(STRUCT)   /* name, a? = generics, d? = attributes, list = N_FIELDDEF */  \
    X(FIELDDEF) /* name?, a = type, b? = default, d? = attributes */           \
    X(ENUM)     /* name, a?, d?, list = N_VARIANT */                           \
    X(VARIANT)  /* name, list = N_FIELDDEF */                                  \
    X(TRAIT)    /* name, a?, d?, list = N_FN */                                \
    X(IMPL)     /* a = type, b? = trait, c? = generics, list = N_FN, N_CONST */\
    X(CONST)    /* name, b? = type, c = value, d? */                           \
    X(ALIAS)    /* name, a? = generics, b = type */                            \
    X(USE)      /* list = path of N_NAME, a? = N_LIST of names, name? = alias */\
    X(EXTERN)   /* name = library, list = N_FN */                              \
    X(MODULE)   /* list = declarations and statements */                       \
    X(ERROR)    /* stands for text with a syntax error */

/* N_FN: name?, list = N_PARAM, a? = N_GENERICS, b? = return type, c? = body,
 * d? = N_ATTRS (functions) or N_LIST of captured names (closures). The body
 * is an N_BLOCK, or an expression when NF_EXPR is set. */

enum {
#define X(name) N_##name,
    NODES(X)
#undef X
    N_COUNT
};

enum {
    NF_MUT = 1,
    NF_INCL = 2,
    NF_NOT = 4,
    NF_LAMBDA = 8,
    NF_SELF = 16,
    NF_VARIADIC = 32,
    NF_EXPR = 64,
    NF_EXTERN = 128,
    NF_QMARK = 256,   /* N_TRY written as postfix `?` */
    NF_CATCH = 512,   /* N_TRY with `catch` */
    NF_PAREN = 1024,  /* written in parentheses */
    NF_PIPED = 2048,  /* N_CALL made from `value |> f(...)` */
    NF_BLOCK = 4096,  /* the expression ended with an indented block */
    NF_CELL = 8192,   /* compiler: a variable that lives in a cell */
    NF_SHORT = 16384, /* N_NAMED written without a value: `Point{ x }` */
    NF_LOCKS = 32768, /* compiler: a block that calls lock(), read() or write() */
    NF_WRITTEN = 2048, /* compiler: a variable `p` for which there is a `*p = ...`; only calls use 2048 otherwise */
};

struct Node {
    uint8_t kind, op;
    uint16_t flags;
    uint32_t pos, end;
    int32_t n; /* number of nodes in `list` */
    Str *name;
    Node *a, *b, *c, *d;
    Node **list;
    Value val;
};

typedef struct Arena {
    struct ArenaChunk *chunks;
    char *pos, *end;
} Arena;
void *arena_alloc(Arena *a, size_t size);
void arena_free(Arena *a);

/* Parses a whole file. Syntax errors are added to `diags`; the tree then has
 * N_ERROR nodes in place of the statements that could not be understood. */
Node *parse_module(Source *src, Arena *arena, Diags *diags);
/* Appends the decoded contents of a literal's text to `out`. */
bool decode_escapes(const char *p, const char *end, SB *out, const char **bad);

#endif
