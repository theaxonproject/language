/* format.c - turning values into text: println, f-strings and format specs. */
#include "axon.h"

/* ------------------------------------------------------------------ */
/* Types of values                                                     */
/* ------------------------------------------------------------------ */

Type *type_of(Value v) {
    if (v.tag == T_STRUCT) return v.st->type;
    if (v.tag == T_ENUM) return v.en->var->type;
    if (v.tag == T_NONE || LAYER(v) == W_SOME) return vm.t_option;
    if (LAYER(v)) return vm.t_result;
    if (v.tag == T_REF) return type_of(ref_get(v));
    return vm.types[KIND(v)];
}

Str *type_display_name(Type *t) {
    if (t->kind != TY_APPLIED && t->kind != TY_TUPLE && t->kind != TY_FN) return t->name;
    SB b = {0};
    if (t->kind == TY_APPLIED) {
        if (t->base == vm.t_option) {
            sb_putstr(&b, type_display_name(t->args[0]));
            sb_putc(&b, '?');
            return sb_finish(&b);
        }
        if (t->base == vm.t_result && t->nargs == 2) {
            sb_putstr(&b, type_display_name(t->args[0]));
            sb_putc(&b, '!');
            sb_putstr(&b, type_display_name(t->args[1]));
            return sb_finish(&b);
        }
        sb_putstr(&b, t->base->name);
    }
    if (t->kind == TY_FN) sb_puts(&b, "fn");
    int n = t->kind == TY_FN ? t->nargs - 1 : t->nargs;
    sb_putc(&b, '(');
    for (int i = 0; i < n; i++) {
        if (i) sb_puts(&b, ", ");
        sb_putstr(&b, type_display_name(t->args[i]));
    }
    sb_putc(&b, ')');
    if (t->kind == TY_FN && t->args[n]) {
        sb_puts(&b, " -> ");
        sb_putstr(&b, type_display_name(t->args[n]));
    }
    return sb_finish(&b);
}

Str *type_name_of(Value v) {
    if (v.tag == T_TUPLE) {
        SB b = {0};
        sb_putc(&b, '(');
        for (uint32_t i = 0; i < v.o->aux; i++) {
            if (i) sb_puts(&b, ", ");
            sb_putstr(&b, type_name_of(v.tup->v[i]));
        }
        sb_putc(&b, ')');
        return sb_finish(&b);
    }
    return type_of(v)->name;
}

/* ------------------------------------------------------------------ */
/* Numbers                                                             */
/* ------------------------------------------------------------------ */

/* Prints the shortest decimal number that reads back as the same value, in
 * the notation Python uses: `0.1`, `100.0`, `1e+20`. */
void format_float(SB *b, double v, bool single) {
    if (isnan(v)) {
        sb_puts(b, "nan");
        return;
    }
    if (isinf(v)) {
        sb_puts(b, v < 0 ? "-inf" : "inf");
        return;
    }
    char buf[40];
    int most = single ? 9 : 17;
    /* any decimal with 15 digits survives a round trip through a normal
     * double, so if 15 digits suffice, dropping zeros gives the shortest */
    double tiny = single ? 1.2e-38 : 2.3e-308;
    int digits = fabs(v) < tiny ? 1 : single ? 6 : 15;
    for (; digits < most; digits++) {
        snprintf(buf, sizeof buf, "%.*e", digits - 1, v);
        if (single ? strtof(buf, NULL) == (float)v : strtod(buf, NULL) == v) break;
    }
    if (digits == most) snprintf(buf, sizeof buf, "%.*e", digits - 1, v);

    char num[24];
    int n = 0;
    const char *p = buf;
    if (*p == '-') {
        sb_putc(b, '-');
        p++;
    }
    for (; *p != 'e'; p++)
        if (*p != '.') num[n++] = *p;
    int exp = atoi(p + 1);
    while (n > 1 && num[n - 1] == '0') n--;

    if (exp < -4 || exp >= 16) {
        sb_putc(b, num[0]);
        if (n > 1) {
            sb_putc(b, '.');
            sb_put(b, num + 1, (size_t)n - 1);
        }
        sb_printf(b, "e%c%02d", exp < 0 ? '-' : '+', abs(exp));
        return;
    }
    if (exp < 0) {
        sb_puts(b, "0.");
        for (int i = -1; i > exp; i--) sb_putc(b, '0');
        sb_put(b, num, (size_t)n);
        return;
    }
    for (int i = 0; i <= exp; i++) sb_putc(b, i < n ? num[i] : '0');
    sb_putc(b, '.');
    if (n > exp + 1) sb_put(b, num + exp + 1, (size_t)(n - exp - 1));
    else sb_putc(b, '0');
}

static void format_int(SB *b, Value v) {
    char buf[24];
    int n = KIND(v) == T_U64 ? snprintf(buf, sizeof buf, "%llu", (unsigned long long)v.u)
                             : snprintf(buf, sizeof buf, "%lld", (long long)v.i);
    sb_put(b, buf, (size_t)n);
}

/* ------------------------------------------------------------------ */
/* Values                                                              */
/* ------------------------------------------------------------------ */

static void format_list(SB *b, const Value *v, int64_t n) {
    for (int64_t i = 0; i < n; i++) {
        if (i) sb_puts(b, ", ");
        format_value(b, v[i]);
    }
}

static bool format_custom(SB *b, Type *t, Value v) {
    if (!t->display) return false;
    size_t len = b->len;
    Value text = vm_call(v_obj(t->display), 1, &v);
    b->len = len;
    if (text.tag == T_STR) sb_putstr(b, text.s);
    else format_value(b, text);
    return true;
}

void format_value(SB *b, Value v) {
    int layers = 0;
    for (uint32_t l = LAYERS(v); l; l >>= 2, layers++)
        sb_puts(b, (l & 3) == W_SOME ? "Some(" : (l & 3) == W_OK ? "Ok(" : "Err(");
    v.tag = KIND(v);
    if (++value_depth > 2000) vm_panic("value is nested too deeply (or contains itself)");
    switch (v.tag) {
    case T_UNSET: sb_puts(b, "<unset>"); break;
    case T_VOID: sb_puts(b, "()"); break;
    case T_NONE: sb_puts(b, "none"); break;
    case T_BOOL: sb_puts(b, v.i ? "true" : "false"); break;
    case T_INT: case T_I8: case T_I16: case T_I32:
    case T_U8: case T_U16: case T_U32: case T_U64: format_int(b, v); break;
    case T_FLOAT: format_float(b, v.f, false); break;
    case T_F32: format_float(b, v.f, true); break;
    case T_STR: sb_putstr(b, v.s); break;
    case T_VEC:
        sb_putc(b, '[');
        for (int64_t i = 0; i < v.vec->len; i++) {
            if (i) sb_puts(b, ", ");
            format_value(b, vec_get(v.vec, i));
        }
        sb_putc(b, ']');
        break;
    case T_MAP: {
        sb_putc(b, '{');
        bool first = true;
        for (int32_t i = 0; i < v.map->nent; i++) {
            MapEntry e = v.map->ent[i];
            if (e.key.tag == T_UNSET) continue;
            if (!first) sb_puts(b, ", ");
            first = false;
            format_value(b, e.key);
            sb_puts(b, ": ");
            format_value(b, e.val);
        }
        sb_putc(b, '}');
        break;
    }
    case T_TUPLE:
        sb_putc(b, '(');
        format_list(b, v.tup->v, v.o->aux);
        sb_puts(b, v.o->aux == 1 ? ",)" : ")");
        break;
    case T_STRUCT: {
        Type *t = v.st->type;
        if (format_custom(b, t, v)) break;
        sb_putstr(b, t->name);
        sb_puts(b, "{");
        for (uint32_t i = 0; i < v.o->aux; i++) {
            sb_puts(b, i ? ", " : " ");
            sb_putstr(b, t->field[i].name);
            sb_puts(b, ": ");
            format_value(b, v.st->f[i]);
        }
        sb_puts(b, v.o->aux ? " }" : "}");
        break;
    }
    case T_ENUM:
        if (format_custom(b, v.en->var->type, v)) break;
        sb_putstr(b, v.en->var->name);
        if (v.o->aux) {
            sb_putc(b, '(');
            format_list(b, v.en->v, v.o->aux);
            sb_putc(b, ')');
        }
        break;
    case T_RANGE:
        if (!(v.o->flags & RANGE_NO_START)) sb_printf(b, "%lld", (long long)v.range->start);
        sb_puts(b, v.o->flags & RANGE_INCL ? "..=" : "..");
        if (!(v.o->flags & RANGE_NO_END)) sb_printf(b, "%lld", (long long)v.range->end);
        break;
    case T_FN: sb_printf(b, "<fn %.*s>", STRARG(v.fn->p->name)); break;
    case T_BOUND: sb_printf(b, "<method %.*s>", STRARG(v.bound->fn->p->name)); break;
    case T_TYPE: sb_putstr(b, type_display_name(v.type)); break;
    case T_VARIANT: sb_printf(b, "<variant %.*s>", STRARG(v.var->name)); break;
    case T_MODULE: sb_printf(b, "<module %.*s>", STRARG(v.mod->name)); break;
    case T_REF: format_value(b, ref_get(v)); break;
    case T_TASK: sb_printf(b, "<task %lld>", (long long)v.task->id); break;
    default: sb_printf(b, "<%.*s>", STRARG(vm.types[v.tag]->name)); break;
    }
    value_depth--;
    while (layers--) sb_putc(b, ')');
}

Str *value_to_str(Value v) {
    if (v.tag == T_STR) return v.s;
    SB b = {0};
    format_value(&b, v);
    return sb_finish(&b);
}

/* ------------------------------------------------------------------ */
/* Format specifications: f"{x:>8.2f}"                                  */
/* ------------------------------------------------------------------ */

static NORETURN void bad_spec(const char *spec, int64_t n) {
    vm_panic("invalid format specification `%.*s`", (int)n, spec);
}

static int64_t char_count(const char *p, size_t n) {
    int64_t count = 0;
    for (size_t i = 0; i < n; i++) count += (p[i] & 0xC0) != 0x80;
    return count;
}

/* [[fill]align][sign][#][0][width][,][.precision][type], as in Python. */
void format_spec(SB *out, Value v, const char *spec, int64_t len) {
    const char *p = spec, *end = spec + len;
    char fill[4] = " ";
    int nfill = 1;
    char align = 0, sign = '-', type = 0;
    bool alt = false, group = false;
    int width = 0, precision = -1;

    uint32_t cp;
    int used = utf8_decode(p, end, &cp);
    if (used && p + used < end && strchr("<>^=", p[used])) {
        memcpy(fill, p, (size_t)used);
        nfill = used;
        align = p[used];
        p += used + 1;
    } else if (p < end && strchr("<>^=", *p)) {
        align = *p++;
    }
    if (p < end && (*p == '+' || *p == '-' || *p == ' ')) sign = *p++;
    if (p < end && *p == '#') alt = true, p++;
    if (p < end && *p == '0' && !align) {
        fill[0] = '0';
        nfill = 1;
        align = '=';
        p++;
    }
    while (p < end && *p >= '0' && *p <= '9' && width < 100000) width = width * 10 + (*p++ - '0');
    if (p < end && *p == ',') group = true, p++;
    if (p < end && *p == '.') {
        p++;
        if (p == end || *p < '0' || *p > '9') bad_spec(spec, len);
        precision = 0;
        while (p < end && *p >= '0' && *p <= '9' && precision < 1000) precision = precision * 10 + (*p++ - '0');
    }
    if (p < end) type = *p++;
    if (p != end) bad_spec(spec, len);

    v = ref_get(v);
    SB num = {0};    /* digits without sign and prefix */
    const char *prefix = "";
    bool negative = false, numeric = true;
    if (IS_INT(v) && !strchr("eEfFgG%", type ? type : 'd')) {
        negative = v.tag != T_U64 && v.i < 0;
        uint64_t u = negative ? 0 - v.u : v.u;
        char buf[72];
        int i = sizeof buf;
        int base = type == 'x' || type == 'X' ? 16 : type == 'b' ? 2 : type == 'o' ? 8 : 10;
        if (type && !strchr("dxXbo", type)) bad_spec(spec, len);
        if (alt) prefix = base == 16 ? (type == 'X' ? "0X" : "0x") : base == 2 ? "0b" : base == 8 ? "0o" : "";
        int step = base == 10 ? 3 : 4, count = 0;
        do {
            if (group && count && count % step == 0) buf[--i] = ',';
            buf[--i] = (type == 'X' ? "0123456789ABCDEF" : "0123456789abcdef")[u % (unsigned)base];
            u /= (unsigned)base;
            count++;
        } while (u && i > 1);
        sb_put(&num, buf + i, sizeof buf - (size_t)i);
    } else if (IS_NUM(v)) {
        double d = IS_FLOAT(v) ? v.f : v.tag == T_U64 ? (double)v.u : (double)v.i;
        negative = signbit(d) && !isnan(d);
        d = negative ? -d : d;
        if (type && !strchr("eEfFgG%", type)) bad_spec(spec, len);
        if (!isfinite(d)) {
            sb_puts(&num, isnan(d) ? "nan" : "inf");
        } else if (!type && precision < 0) {
            format_float(&num, d, v.tag == T_F32);
        } else {
            char fmt[8] = "%.*f";
            fmt[3] = type == '%' ? 'f' : type ? type : 'g';
            sb_printf(&num, fmt, precision < 0 ? 6 : precision, type == '%' ? d * 100 : d);
            if (type == '%') sb_putc(&num, '%');
        }
        if (group) {
            size_t whole = 0;
            while (whole < num.len && num.data[whole] >= '0' && num.data[whole] <= '9') whole++;
            SB g = {0};
            for (size_t i = 0; i < whole; i++) {
                if (i && (whole - i) % 3 == 0) sb_putc(&g, ',');
                sb_putc(&g, num.data[i]);
            }
            sb_put(&g, num.data + whole, num.len - whole);
            sb_free(&num);
            num = g;
        }
    } else {
        if (type && type != 's') bad_spec(spec, len);
        numeric = false;
        format_value(&num, v);
        if (precision >= 0) { /* a maximum width in characters */
            size_t i = 0;
            int64_t left = precision;
            while (i < num.len && ((num.data[i] & 0xC0) == 0x80 || left-- > 0)) i++;
            num.len = i;
        }
    }

    char lead[4] = "";
    if (numeric && (negative || sign != '-')) lead[0] = negative ? '-' : sign;
    int64_t pad = width - char_count(num.data, num.len) - (int64_t)strlen(lead) - (int64_t)strlen(prefix);
    if (pad < 0) pad = 0;
    if (!align) align = numeric ? '>' : '<';
    if (align == '=' && !numeric) align = '<';
    int64_t left = align == '>' ? pad : align == '^' ? pad / 2 : 0;
    for (int64_t i = 0; i < left; i++) sb_put(out, fill, (size_t)nfill);
    sb_puts(out, lead);
    sb_puts(out, prefix);
    if (align == '=')
        for (int64_t i = 0; i < pad; i++) sb_put(out, fill, (size_t)nfill);
    sb_put(out, num.data ? num.data : "", num.len);
    if (align == '<' || align == '^')
        for (int64_t i = 0; i < pad - left; i++) sb_put(out, fill, (size_t)nfill);
    sb_free(&num);
}
