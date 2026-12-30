/* disasm.c - shows bytecode as text (`axc disassemble`). */
#include "axon.h"
#include "code.h"

static const char *const op_name[] = {
#define X(name, format) #name,
    OPCODES(X)
#undef X
};
static const uint8_t op_format[] = {
#define X(name, format) format,
    OPCODES(X)
#undef X
};

static void constant(SB *b, Value v) {
    switch (KIND(v)) {
    case T_STR: {
        Vec *one = vec_new(1); /* quoted, as inside a list */
        vec_push(one, v);
        Str *s = value_to_str(v_obj(one));
        sb_put(b, s->data + 1, (size_t)SLEN(s) - 2);
        break;
    }
    case T_FN: sb_printf(b, "fn %.*s", STRARG(v.fn->p->name ? v.fn->p->name : vm.empty)); break;
    case T_PROTO: sb_printf(b, "fn %.*s", STRARG(v.proto->name)); break;
    case T_DECL: sb_printf(b, "%.*s", STRARG(v.decl->name)); break;
    case T_VARIANT: sb_printf(b, "%.*s.%.*s", STRARG(v.var->type->name), STRARG(v.var->name)); break;
    default: sb_putstr(b, value_to_str(v)); break;
    }
}

static void function(Proto *p, SB *b) {
    compile_proto(p);
    sb_puts(b, "fn ");
    if (p->owner) sb_printf(b, "%.*s.", STRARG(p->owner->name));
    sb_printf(b, "%.*s  (%d parameters, %d registers", STRARG(p->name), p->nparams, p->nregs);
    if (p->nups) sb_printf(b, ", %d captures", p->nups);
    sb_puts(b, ")\n");
    if (p->native) sb_puts(b, "    (written in C)\n");
    int last = 0;
    for (int i = 0; i < p->ncode; i++) {
        Instr in = p->code[i];
        int line = 0, col = 0;
        if (p->module) source_pos(p->src ? p->src : p->module->src, p->pos[i], &line, &col);
        if (line != last) sb_printf(b, "%5d ", line);
        else sb_puts(b, "      ");
        last = line;
        sb_printf(b, "%5d  %-10s", i, op_name[in.op]);
        if (in.x) sb_printf(b, "%-4d", in.x);
        else sb_puts(b, "    ");
        int target = i + 1 + (int16_t)in.c, far_target = i + 1 + in.imm;
        switch (op_format[in.op]) {
        case F_NONE: break;
        case F_A: sb_printf(b, "r%d", in.a); break;
        case F_AB: sb_printf(b, "r%d, r%d", in.a, in.b); break;
        case F_ABC: sb_printf(b, "r%d, r%d, r%d", in.a, in.b, in.c); break;
        case F_ABI: sb_printf(b, "r%d, r%d, %d", in.a, in.b, (int16_t)in.c); break;
        case F_AI: sb_printf(b, "r%d, %d", in.a, in.imm); break;
        case F_AK: sb_printf(b, "r%d, ", in.a); constant(b, p->k[in.imm]); break;
        case F_ABK: sb_printf(b, "r%d, r%d, ", in.a, in.b); if (!in.x) constant(b, p->k[in.c]); else sb_printf(b, "r%d", in.c); break;
        case F_ABF: sb_printf(b, "r%d, r%d.%.*s", in.a, in.b, STRARG(p->caches[in.c].name)); break;
        case F_AFC: sb_printf(b, "r%d.%.*s, r%d", in.a, STRARG(p->caches[in.b].name), in.c); break;
        case F_J: sb_printf(b, "-> %d", far_target); break;
        case F_AJ: case F_XJ: sb_printf(b, "r%d -> %d", in.a, far_target); break;
        case F_ABJ: sb_printf(b, "r%d, r%d -> %d", in.a, in.b, target); break;
        case F_AIJ: sb_printf(b, "r%d, %d -> %d", in.a, (int16_t)in.b, target); break;
        case F_AKJ: sb_printf(b, "r%d, ", in.a); constant(b, p->k[in.b]); sb_printf(b, " -> %d", target); break;
        case F_CALL: sb_printf(b, "r%d = r%d(%d)", in.a, in.b, in.x); break;
        case F_CALLK: sb_printf(b, "r%d = ", in.a); constant(b, p->k[in.c]); sb_printf(b, "(r%d ...)", in.b + 1); break;
        case F_INVOKE: sb_printf(b, "r%d = r%d.%.*s(...)", in.a, in.b + 1, STRARG(p->caches[in.c].name)); break;
        default: break;
        }
        sb_putc(b, '\n');
        if (in.op == OP_INVOKEN) i++; /* the names */
    }
    sb_putc(b, '\n');
}

/* A function, followed by the closures it creates. */
void disassemble(Proto *p, SB *out) {
    function(p, out);
    for (int i = 0; i < p->nk; i++) {
        if (p->k[i].tag == T_PROTO) disassemble(p->k[i].proto, out);
        else if (p->k[i].tag == T_FN && p->k[i].fn->p->node && p->k[i].fn->p->node != p->node && !p->k[i].fn->p->native &&
                 p->k[i].fn->p->module == p->module && str_is(p->k[i].fn->p->name, "closure"))
            disassemble(p->k[i].fn->p, out);
    }
}
