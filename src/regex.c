/* regex.c - runs the programs that lib/regex.ax compiles from patterns.
 *
 * All alternatives are followed at the same time (Pike's algorithm), so the
 * time grows only linearly with the length of the text, whatever the pattern
 * is. Threads are kept in order of priority: the first one that matches wins.
 */
#include "axon.h"

enum { /* the numbers are used by lib/regex.ax */
    RE_MATCH,
    RE_CHAR,   /* c */
    RE_ANY,    /* any character but a line break */
    RE_ALL,    /* any character */
    RE_CLASS,  /* count, negated, count pairs of first and last character */
    RE_SPLIT,  /* go on at a, or else at b */
    RE_JUMP,   /* a */
    RE_SAVE,   /* slot */
    RE_START, RE_END, RE_LINE_START, RE_LINE_END, RE_WORD_EDGE, RE_NO_WORD_EDGE,
    RE_COUNT
};

typedef struct List {
    int n;
    int *pc;        /* in order of priority */
    int *where;     /* where a pc is in the list */
    int64_t *slots; /* nslots per pc */
} List;

typedef struct Machine {
    const int *prog;
    int size, nslots;
    const char *text;
    int64_t len;
    int *stack; /* pcs to visit, and slots to restore as -1 - slot */
    int64_t *saved;
    int64_t *slots;
} Machine;

static int op_size(const int *prog, int pc, int size) {
    switch (prog[pc]) {
    case RE_CHAR: case RE_JUMP: case RE_SAVE: return 2;
    case RE_SPLIT: return 3;
    case RE_CLASS: return pc + 1 < size && prog[pc + 1] >= 0 && prog[pc + 1] < size ? 3 + 2 * prog[pc + 1] : size + 1;
    default: return 1;
    }
}

/* Is the program well-formed? Marks the starts of instructions. */
static bool check_program(const int *prog, int size, int nslots) {
    bool *start = xcalloc((size_t)size + 1, 1), ok = size > 0;
    for (int pc = 0; ok && pc < size;) {
        if (prog[pc] < 0 || prog[pc] >= RE_COUNT) ok = false;
        start[pc] = true;
        pc += ok ? op_size(prog, pc, size) : 1;
        if (pc > size) ok = false;
    }
    for (int pc = 0, last = 0; ok && pc < size; pc += op_size(prog, pc, size)) {
        int op = prog[pc];
        if (op == RE_JUMP || op == RE_SPLIT)
            for (int i = 1; i <= (op == RE_SPLIT ? 2 : 1); i++)
                if (prog[pc + i] < 0 || prog[pc + i] >= size || !start[prog[pc + i]]) ok = false;
        if (op == RE_SAVE && (prog[pc + 1] < 0 || (nslots > 2 && prog[pc + 1] >= nslots))) ok = false;
        last = op;
        if (pc + op_size(prog, pc, size) == size && last != RE_MATCH && last != RE_JUMP) ok = false;
    }
    free(start);
    return ok;
}

static bool word_at(const Machine *m, int64_t i) {
    if (i < 0 || i >= m->len) return false;
    char c = m->text[i];
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

static bool holds(const Machine *m, int op, int64_t pos) {
    switch (op) {
    case RE_START: return pos == 0;
    case RE_END: return pos == m->len;
    case RE_LINE_START: return pos == 0 || m->text[pos - 1] == '\n';
    case RE_LINE_END: return pos == m->len || m->text[pos] == '\n';
    default: return (word_at(m, pos - 1) != word_at(m, pos)) == (op == RE_WORD_EDGE);
    }
}

/* Adds a thread, and follows jumps up to the next character to match. */
static void add_thread(Machine *m, List *l, int start, int64_t pos) {
    int top = 0;
    m->stack[top++] = start;
    while (top > 0) {
        int pc = m->stack[--top];
        if (pc < 0) { /* undo a SAVE */
            m->slots[-1 - pc] = m->saved[top];
            continue;
        }
        if (l->where[pc] < l->n && l->pc[l->where[pc]] == pc) continue;
        l->where[pc] = l->n;
        l->pc[l->n] = pc;
        int at = l->n++;
        const int *in = m->prog + pc;
        switch (*in) {
        case RE_JUMP: m->stack[top++] = in[1]; break;
        case RE_SPLIT:
            m->stack[top++] = in[2];
            m->stack[top++] = in[1];
            break;
        case RE_SAVE:
            if (in[1] < m->nslots) {
                m->saved[top] = m->slots[in[1]];
                m->stack[top++] = -1 - in[1];
                m->slots[in[1]] = pos;
            }
            m->stack[top++] = pc + 2;
            break;
        case RE_START: case RE_END: case RE_LINE_START: case RE_LINE_END: case RE_WORD_EDGE: case RE_NO_WORD_EDGE:
            if (holds(m, *in, pos)) m->stack[top++] = pc + 1;
            break;
        default:
            if (m->nslots) memcpy(l->slots + (size_t)at * (size_t)m->nslots, m->slots, sizeof(int64_t) * (size_t)m->nslots);
        }
    }
}

static bool matches(const int *in, uint32_t c) {
    switch (*in) {
    case RE_CHAR: return c == (uint32_t)in[1];
    case RE_ANY: return c != '\n';
    case RE_ALL: return true;
    case RE_CLASS: {
        const int *r = in + 3;
        for (int i = 0; i < in[1]; i++)
            if (c >= (uint32_t)r[2 * i] && c <= (uint32_t)r[2 * i + 1]) return !in[2];
        return in[2];
    }
    default: return false;
    }
}

/* Finds the bytes with which a match can start. False if there may be any. */
static bool first_bytes(Machine *m, List *l, bool first[256]) {
    memset(first, 0, 256);
    l->n = 0;
    bool known = true;
    m->stack[0] = 0;
    for (int top = 1; top > 0 && known;) {
        int pc = m->stack[--top];
        if (l->where[pc] < l->n && l->pc[l->where[pc]] == pc) continue;
        l->where[pc] = l->n;
        l->pc[l->n++] = pc;
        const int *in = m->prog + pc;
        switch (*in) {
        case RE_JUMP: m->stack[top++] = in[1]; break;
        case RE_SPLIT:
            m->stack[top++] = in[2];
            m->stack[top++] = in[1];
            break;
        case RE_SAVE: m->stack[top++] = pc + 2; break;
        case RE_CHAR: {
            char buf[4];
            utf8_encode((uint32_t)in[1], buf);
            first[(uint8_t)buf[0]] = true;
            break;
        }
        case RE_CLASS:
            if (in[2]) known = false;
            for (int i = 0; i < in[1] && known; i++) {
                int from = in[3 + 2 * i], to = in[4 + 2 * i];
                for (int c = from; c <= to && c < 128; c++) first[c] = true;
                if (to >= 128) memset(first + 0xc2, true, 0xf5 - 0xc2);
            }
            break;
        case RE_MATCH: case RE_ANY: case RE_ALL: known = false; break;
        default: m->stack[top++] = pc + 1; /* an assertion: it can only narrow down */
        }
    }
    l->n = 0;
    return known;
}

/* regex.execute(program: Vec(int), text, from, slots, anchored) -> Vec(int)?
 * The start and end of the match and its groups, or -1 for unused groups. */
static int regex_execute(Value *args, int nargs, Value *ret) {
    (void)nargs;
    Vec *program = args[0].vec;
    Str *text = args[1].s;
    int64_t from = args[2].i, slots = args[3].i;
    bool anchored = args[4].i;
    if (from < 0 || from > SLEN(text)) vm_panic("the start is outside of the text");
    if (slots < 0 || slots > 2000 || program->len > 1000000) vm_panic("the pattern is too large");
    int size = (int)program->len, nslots = (int)slots;
    size_t cells = (size_t)size + 1;
    int *prog = xmalloc(sizeof(int) * cells * 7);
    for (int i = 0; i < size; i++) prog[i] = (int)vec_get(program, i).i;
    if (!check_program(prog, size, nslots)) {
        free(prog);
        vm_panic("the pattern has not been compiled correctly");
    }
    int64_t *space = xcalloc(cells * 2 * (size_t)(nslots + 1) + cells * 2 + 2 * (size_t)nslots, sizeof(int64_t));
    List lists[2];
    for (int i = 0; i < 2; i++) {
        lists[i].n = 0;
        lists[i].pc = prog + cells * (size_t)(1 + 2 * i);
        lists[i].where = prog + cells * (size_t)(2 + 2 * i);
        lists[i].slots = space + cells * (size_t)(nslots + 1) * (size_t)i;
        memset(lists[i].where, 0, sizeof(int) * cells);
        memset(lists[i].pc, 0xff, sizeof(int) * cells);
    }
    Machine m = {.prog = prog, .size = size, .nslots = nslots, .text = text->data, .len = SLEN(text)};
    m.stack = prog + cells * 5; /* every pc is visited once, plus one restore per SAVE */
    m.saved = space + cells * 2 * (size_t)(nslots + 1);
    m.slots = m.saved + cells * 2;
    int64_t *best = m.slots + nslots;
    bool first[256], found = false, skip = !anchored && first_bytes(&m, &lists[0], first);
    List *now = &lists[0], *next = &lists[1];
    for (int64_t pos = from;;) {
        if (now->n == 0) {
            if (found || (anchored && pos > from)) break;
            if (skip) while (pos < m.len && !first[(uint8_t)m.text[pos]]) pos++;
        }
        if (!found && (!anchored || pos == from)) {
            for (int i = 0; i < nslots; i++) m.slots[i] = -1;
            add_thread(&m, now, 0, pos);
        }
        uint32_t c = 0;
        int used = 0;
        if (pos < m.len) {
            used = utf8_decode(m.text + pos, m.text + m.len, &c);
            if (used < 1) used = 1, c = 0xFFFD;
        }
        next->n = 0;
        for (int i = 0; i < now->n; i++) {
            const int *in = prog + now->pc[i];
            int64_t *mine = now->slots + (size_t)i * (size_t)nslots;
            if (*in == RE_MATCH) {
                found = true;
                if (nslots) memcpy(best, mine, sizeof(int64_t) * (size_t)nslots);
                break; /* the others have a lower priority */
            }
            if (used && matches(in, c)) {
                if (nslots) memcpy(m.slots, mine, sizeof(int64_t) * (size_t)nslots);
                add_thread(&m, next, now->pc[i] + op_size(prog, now->pc[i], size), pos + used);
            }
        }
        List *t = now;
        now = next;
        next = t;
        if (!used || (found && nslots == 0)) break;
        pos += used;
    }
    Value out = v_none();
    if (found) {
        Vec *v = vec_new(nslots);
        for (int i = 0; i < nslots; i++) vec_push(v, v_int(best[i]));
        out = v_some(v_obj(v));
    }
    free(prog);
    free(space);
    *ret = out;
    return NR_OK;
}

static const NativeDef defs[] = {{"regex.execute", regex_execute}, {NULL, NULL}};

void natives_regex_init(void) { natives_register(defs); }
