/* natives.c - the table of functions behind `extern fn`, standard output and
 * input, and the methods of the built-in types that are worth writing in C.
 * Their declarations, with documentation, are in lib/core.ax.
 *
 * A native function receives its arguments in `args`, which points into the
 * stack: after anything that can run AXON code (vm_call, comparing, hashing or
 * displaying values) that pointer is invalid, and optional arguments may have
 * been overwritten. Such functions copy what they need first. */
#include "ast.h"
#include "axon.h"

#include <errno.h>
#include <time.h>
#ifdef _WIN32
#include <io.h>
#include <windows.h>
#define isatty _isatty
#define write(fd, p, n) _write(fd, p, (unsigned)(n))
#define read(fd, p, n) _read(fd, p, (unsigned)(n))
#else
#include <poll.h>
#include <unistd.h>
#endif

#define N(name) static int name(Value *args, int nargs, Value *ret)
#define UNUSED (void)args, (void)nargs, (void)ret
#define RETURN(v)                                                                                     \
    do {                                                                                              \
        *ret = (v);                                                                                   \
        return NR_OK;                                                                                 \
    } while (0)

/* ------------------------------------------------------------------ */
/* The table                                                           */
/* ------------------------------------------------------------------ */

static const NativeDef **table;
static uint32_t table_size, table_count;

static uint32_t slot_of(const char *name) { return hash_bytes(name, (int64_t)strlen(name)) & (table_size - 1); }

static void insert(const NativeDef *d) {
    uint32_t i = slot_of(d->name);
    while (table[i]) i = (i + 1) & (table_size - 1);
    table[i] = d;
    table_count++;
}

void natives_register(const NativeDef *defs) {
    for (; defs->name; defs++) {
        if (table_count * 2 >= table_size) {
            const NativeDef **old = table;
            uint32_t n = table_size;
            table_size = n ? n * 2 : 1024;
            table = xcalloc(table_size, sizeof *table);
            table_count = 0;
            for (uint32_t i = 0; i < n; i++)
                if (old[i]) insert(old[i]);
            free(old);
        }
        insert(defs);
    }
}

NativeFn native_find(const char *name) {
    for (uint32_t i = slot_of(name); table[i]; i = (i + 1) & (table_size - 1))
        if (strcmp(table[i]->name, name) == 0) return table[i]->fn;
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Standard output and input                                           */
/* ------------------------------------------------------------------ */

static char out_buf[1 << 16];
static size_t out_len;
static int out_tty = -1;
static SB captured;    /* while `capturing`, output is collected here */
static int capturing;

static void write_all(int fd, const char *data, size_t len) {
    while (len > 0) {
        long n = (long)write(fd, data, len > 1 << 30 ? 1 << 30 : len);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) { /* somebody made the terminal non-blocking */
#ifndef _WIN32
                struct pollfd p = {fd, POLLOUT, 0};
                poll(&p, 1, -1);
                continue;
#endif
            }
            if (errno == EPIPE && fd == 1) exit(141); /* `axon prog.ax | head` */
            return;
        }
        data += n;
        len -= (size_t)n;
    }
}

void out_flush(void) {
    size_t n = out_len;
    out_len = 0;
    if (n) write_all(1, out_buf, n);
}

void out_write(int stream, const char *data, size_t len) {
    if (capturing) {
        sb_put(&captured, data, len);
        return;
    }
    if (stream != 1) {
        out_flush(); /* keep the two streams in order */
        write_all(stream, data, len);
        return;
    }
    if (out_tty < 0) out_tty = isatty(1);
    if (len > sizeof out_buf - out_len) out_flush();
    if (len > sizeof out_buf) {
        write_all(1, data, len);
        return;
    }
    memcpy(out_buf + out_len, data, len);
    out_len += len;
    if (out_tty && memchr(data, '\n', len)) out_flush();
}

/* The program ends or fails: nothing that was captured gets lost. */
void out_release(void) {
    capturing = 0;
    if (captured.len) out_write(1, captured.data, captured.len);
    sb_free(&captured);
    out_flush();
}

/* Writes the arguments of print and its relatives, separated by spaces. */
static int print_args(Value *args, int nargs, int stream, bool newline) {
    if (nargs == 1 && args[0].tag == T_STR && stream == 1) {
        out_write(1, args[0].s->data, (size_t)SLEN(args[0].s));
        if (newline) out_write(1, "\n", 1);
        return NR_OK;
    }
    SB b = {0};
    ptrdiff_t at = args - vm.cur->stack;
    for (int i = 0; i < nargs; i++) {
        if (i) sb_putc(&b, ' ');
        format_value(&b, vm.cur->stack[at + i]);
    }
    if (newline) sb_putc(&b, '\n');
    out_write(stream, b.data, b.len);
    sb_free(&b);
    return NR_OK;
}

N(n_print) { (void)ret; return print_args(args, nargs, 1, false); }
N(n_println) { (void)ret; return print_args(args, nargs, 1, true); }
N(n_eprint) { (void)ret; return print_args(args, nargs, 2, false); }
N(n_eprintln) { (void)ret; return print_args(args, nargs, 2, true); }

N(n_flush) {
    UNUSED;
    out_flush();
    return NR_OK;
}

/* io.start_capture() -> int: where the captured output begins */
N(n_start_capture) {
    UNUSED;
    capturing++;
    RETURN(v_int((int64_t)captured.len));
}

/* io.end_capture(start) -> str */
N(n_end_capture) {
    UNUSED;
    if (!capturing) RETURN(v_str(str_c("")));
    size_t from = (size_t)args[0].i;
    if (from > captured.len) from = captured.len;
    Str *text = str_lossy(captured.data ? captured.data + from : "", (int64_t)(captured.len - from));
    captured.len = from;
    if (--capturing == 0) sb_free(&captured);
    RETURN(v_str(text));
}

static SB in_buf;
static size_t in_pos;
static bool in_eof;

/* Reads more input. NR_BLOCK when the task has to wait for it. */
static int fill_input(void) {
    char chunk[16384];
#ifndef _WIN32
    struct pollfd p = {0, POLLIN, 0};
    if (vm.tasks->all_next && poll(&p, 1, 0) == 0) return task_wait(0, WAIT_READ, -1);
#endif
    long n;
    do n = (long)read(0, chunk, sizeof chunk);
    while (n < 0 && errno == EINTR && !vm.interrupted);
    if (n < 0 && errno == EINTR) {
        vm.budget = 0;
        n = 0;
    }
    if (n < 0) vm_panic("cannot read from standard input: %s", strerror(errno));
    if (in_pos > 0) { /* forget what has been consumed */
        memmove(in_buf.data, in_buf.data + in_pos, in_buf.len - in_pos);
        in_buf.len -= in_pos;
        in_pos = 0;
    }
    if (n == 0) in_eof = true;
    else sb_put(&in_buf, chunk, (size_t)n);
    return NR_OK;
}

static Str *take_input(size_t n) {
    Str *s = str_lossy(in_buf.data + in_pos, (int64_t)n);
    in_pos += n;
    if (in_pos == in_buf.len) in_pos = in_buf.len = 0;
    return s;
}

N(n_read_line) {
    UNUSED;
    out_flush();
    size_t scanned = 0;
    for (;;) {
        size_t have = in_buf.len - in_pos;
        char *start = in_buf.data + in_pos, *nl = have > scanned ? memchr(start + scanned, '\n', have - scanned) : NULL;
        if (nl) {
            size_t n = (size_t)(nl - start), skip = 1;
            if (n > 0 && start[n - 1] == '\r') n--, skip = 2;
            Str *s = take_input(n);
            in_pos += skip;
            if (in_pos >= in_buf.len) in_pos = in_buf.len = 0;
            RETURN(v_some(v_str(s)));
        }
        if (in_eof) {
            in_eof = false; /* a terminal can go on after Ctrl-D */
            if (!have) RETURN(v_none());
            RETURN(v_some(v_str(take_input(have))));
        }
        scanned = have;
        if (fill_input() == NR_BLOCK) return NR_BLOCK;
    }
}

/* io.read_input() -> str: everything up to the end of the input */
N(n_read_input) {
    UNUSED;
    out_flush();
    while (!in_eof)
        if (fill_input() == NR_BLOCK) return NR_BLOCK;
    in_eof = false;
    RETURN(v_str(take_input(in_buf.len - in_pos)));
}

/* io.read_stdin(n) -> Vec(uint8): at most n bytes, none at the end */
N(n_read_stdin) {
    UNUSED;
    out_flush();
    if (in_buf.len == in_pos && !in_eof && fill_input() == NR_BLOCK) return NR_BLOCK;
    size_t n = in_buf.len - in_pos;
    if (args[0].i < (int64_t)n) n = args[0].i > 0 ? (size_t)args[0].i : 0;
    if (in_buf.len == in_pos) in_eof = false;
    Vec *v = vec_bytes(in_buf.data + in_pos, (int64_t)n);
    in_pos += n;
    if (in_pos == in_buf.len) in_pos = in_buf.len = 0;
    RETURN(v_obj(v));
}

N(n_is_terminal) {
    UNUSED;
    RETURN(v_bool(isatty((int)args[0].i)));
}

/* ------------------------------------------------------------------ */
/* Basic functions                                                     */
/* ------------------------------------------------------------------ */

N(n_panic) {
    UNUSED;
    vm_panic_str(value_to_str(args[0]));
}

N(n_assert) {
    UNUSED;
    if (!args[0].i) vm_panic_str(value_to_str(args[1]));
    return NR_OK;
}

N(n_assert_eq) {
    UNUSED;
    Value a = args[0], b = args[1], msg = args[2];
    if (value_eq(a, b)) return NR_OK;
    if (msg.tag != T_NONE) vm_panic_str(value_to_str(LAYER(msg) ? v_unwrap(msg) : msg));
    Str *left = value_to_str(a), *right = value_to_str(b);
    vm_panic("assert_eq failed: %.*s != %.*s", STRARG(left), STRARG(right));
}

N(n_type_of) {
    UNUSED;
    RETURN(v_obj(type_of(args[0])));
}

N(n_type_name_of) {
    UNUSED;
    RETURN(v_str(type_name_of(args[0])));
}

N(n_hash) {
    UNUSED;
    RETURN(v_int(value_hash(args[0])));
}

/* Do two values share their memory? */
N(n_same) {
    UNUSED;
    RETURN(v_bool(args[0].tag == args[1].tag && args[0].u == args[1].u));
}

N(n_catch_panic) {
    UNUSED;
    vm.pending_fn = args[0];
    vm.pending_nargs = 0;
    vm.pending_flags = FR_CATCH;
    return NR_CALL;
}

N(n_any_to_string) {
    UNUSED;
    RETURN(v_str(value_to_str(args[0])));
}

N(n_any_clone) {
    UNUSED;
    RETURN(value_clone_fields(args[0]));
}

/* sync.hold(f) -> bool: calls f at the end of the block that called the
 * current function; false when that is no block that takes locks */
N(n_hold) {
    UNUSED;
    Task *t = vm.cur;
    int caller = t->nframes - 2;
    for (int i = t->ndefers - 1; i >= 0 && t->defers[i].frame >= caller; i--) {
        Defer *d = &t->defers[i];
        if (d->frame != caller || d->fn.tag == T_FN) continue;
        if (d->fn.tag == T_NONE) d->fn = v_obj(vec_new(2));
        vec_push(d->fn.vec, args[0]);
        RETURN(v_bool(true));
    }
    RETURN(v_bool(false));
}

N(n_compare) {
    UNUSED;
    RETURN(v_int(value_cmp(args[0], args[1])));
}

/* ------------------------------------------------------------------ */
/* str                                                                 */
/* ------------------------------------------------------------------ */

static bool is_space(char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

N(str_len) { UNUSED; RETURN(v_int(SLEN(args[0].s))); }
N(str_is_empty) { UNUSED; RETURN(v_bool(SLEN(args[0].s) == 0)); }

static Value trimmed(Str *s, Str *chars, bool left, bool right) {
    int64_t a = 0, b = SLEN(s);
#define STRIP(c) (chars ? memchr(chars->data, (c), (size_t)SLEN(chars)) != NULL : is_space(c))
    while (left && a < b && STRIP(s->data[a])) a++;
    while (right && b > a && STRIP(s->data[b - 1])) b--;
#undef STRIP
    return v_str(str_slice(s, a, b));
}

static Str *optional_str(Value v) { return v.tag == T_NONE ? NULL : LAYER(v) ? v_unwrap(v).s : v.s; }

N(str_trim) { UNUSED; RETURN(trimmed(args[0].s, optional_str(args[1]), true, true)); }
N(str_trim_start) { UNUSED; RETURN(trimmed(args[0].s, optional_str(args[1]), true, false)); }
N(str_trim_end) { UNUSED; RETURN(trimmed(args[0].s, optional_str(args[1]), false, true)); }

static Value change_case(Str *s, uint32_t (*convert)(uint32_t)) {
    const char *p = s->data, *end = p + SLEN(s);
    while (p < end && (uint8_t)*p < 128 && convert((uint32_t)*p) == (uint32_t)*p) p++;
    if (p == end) return v_str(s);
    SB b = {0};
    sb_reserve(&b, (size_t)SLEN(s));
    sb_put(&b, s->data, (size_t)(p - s->data));
    while (p < end) {
        uint32_t c;
        int used = utf8_decode(p, end, &c);
        if (used < 1) used = 1, c = 0xFFFD;
        p += used;
        sb_utf8(&b, convert(c));
    }
    return v_str(sb_finish(&b));
}

N(str_to_upper) { UNUSED; RETURN(change_case(args[0].s, char_upper)); }
N(str_to_lower) { UNUSED; RETURN(change_case(args[0].s, char_lower)); }

N(str_contains) { UNUSED; RETURN(v_bool(mem_find(args[0].s->data, SLEN(args[0].s), args[1].s->data, SLEN(args[1].s)) >= 0)); }

static bool starts_with(const Str *s, const Str *p) {
    return SLEN(p) <= SLEN(s) && memcmp(s->data, p->data, (size_t)SLEN(p)) == 0;
}

static bool ends_with(const Str *s, const Str *p) {
    return SLEN(p) <= SLEN(s) && memcmp(s->data + SLEN(s) - SLEN(p), p->data, (size_t)SLEN(p)) == 0;
}

N(str_starts_with) { UNUSED; RETURN(v_bool(starts_with(args[0].s, args[1].s))); }
N(str_ends_with) { UNUSED; RETURN(v_bool(ends_with(args[0].s, args[1].s))); }

N(str_strip_prefix) {
    UNUSED;
    Str *s = args[0].s, *p = args[1].s;
    if (!starts_with(s, p)) RETURN(v_none());
    RETURN(v_some(v_str(str_slice(s, SLEN(p), SLEN(s)))));
}

N(str_strip_suffix) {
    UNUSED;
    Str *s = args[0].s, *p = args[1].s;
    if (!ends_with(s, p)) RETURN(v_none());
    RETURN(v_some(v_str(str_slice(s, 0, SLEN(s) - SLEN(p)))));
}

N(str_find) {
    UNUSED;
    Str *s = args[0].s, *p = args[1].s;
    int64_t from = args[2].i;
    if (from < 0) from = 0;
    if (from > SLEN(s)) RETURN(v_none());
    int64_t at = mem_find(s->data + from, SLEN(s) - from, p->data, SLEN(p));
    RETURN(at < 0 ? v_none() : v_some(v_int(from + at)));
}

N(str_rfind) {
    UNUSED;
    Str *s = args[0].s, *p = args[1].s;
    for (int64_t i = SLEN(s) - SLEN(p); i >= 0; i--)
        if (memcmp(s->data + i, p->data, (size_t)SLEN(p)) == 0) RETURN(v_some(v_int(i)));
    RETURN(v_none());
}

N(str_count) {
    UNUSED;
    Str *s = args[0].s, *p = args[1].s;
    int64_t n = 0, i = 0, at;
    if (SLEN(p) == 0) RETURN(v_int(0));
    while ((at = mem_find(s->data + i, SLEN(s) - i, p->data, SLEN(p))) >= 0) {
        n++;
        i += at + SLEN(p);
    }
    RETURN(v_int(n));
}

/* split(sep, limit): at white space when sep is none; at most `limit` parts */
N(str_split) {
    UNUSED;
    Str *s = args[0].s, *sep = optional_str(args[1]);
    int64_t limit = args[2].i, n = SLEN(s), i = 0;
    Vec *out = vec_new(4);
    if (!sep) {
        for (;;) {
            while (i < n && is_space(s->data[i])) i++;
            if (i == n) break;
            int64_t start = i;
            if (limit > 0 && out->len == limit - 1) {
                vec_push(out, trimmed(str_slice(s, i, n), NULL, false, true));
                break;
            }
            while (i < n && !is_space(s->data[i])) i++;
            vec_push(out, v_str(str_slice(s, start, i)));
        }
        RETURN(v_obj(out));
    }
    if (SLEN(sep) > 0) {
        while (limit <= 0 || out->len < limit - 1) {
            int64_t at;
            if (SLEN(sep) == 1) {
                const char *hit = i < n ? memchr(s->data + i, sep->data[0], (size_t)(n - i)) : NULL;
                at = hit ? hit - (s->data + i) : -1;
            } else {
                at = mem_find(s->data + i, n - i, sep->data, SLEN(sep));
            }
            if (at < 0) break;
            vec_push(out, v_str(str_slice(s, i, i + at)));
            i += at + SLEN(sep);
        }
    }
    vec_push(out, v_str(str_slice(s, i, n)));
    RETURN(v_obj(out));
}

static Value pair_of(Value a, Value b) {
    Tuple *t = tuple_new(2);
    t->v[0] = a;
    t->v[1] = b;
    return v_obj(t);
}

N(str_split_once) {
    UNUSED;
    Str *s = args[0].s, *sep = args[1].s;
    int64_t at = SLEN(sep) ? mem_find(s->data, SLEN(s), sep->data, SLEN(sep)) : -1;
    if (at < 0) RETURN(v_none());
    RETURN(v_some(pair_of(v_str(str_slice(s, 0, at)), v_str(str_slice(s, at + SLEN(sep), SLEN(s))))));
}

N(str_rsplit_once) {
    UNUSED;
    Str *s = args[0].s, *sep = args[1].s;
    int64_t at = SLEN(sep) ? SLEN(s) - SLEN(sep) : -1;
    while (at >= 0 && memcmp(s->data + at, sep->data, (size_t)SLEN(sep)) != 0) at--;
    if (at < 0) RETURN(v_none());
    RETURN(v_some(pair_of(v_str(str_slice(s, 0, at)), v_str(str_slice(s, at + SLEN(sep), SLEN(s))))));
}

N(str_lines) {
    UNUSED;
    Str *s = args[0].s;
    Vec *out = vec_new(4);
    int64_t n = SLEN(s), i = 0;
    while (i < n) {
        const char *nl = memchr(s->data + i, '\n', (size_t)(n - i));
        int64_t end = nl ? nl - s->data : n, cut = end;
        if (nl && cut > i && s->data[cut - 1] == '\r') cut--;
        vec_push(out, v_str(str_slice(s, i, cut)));
        i = end + 1;
    }
    RETURN(v_obj(out));
}

N(str_replace) {
    UNUSED;
    Str *s = args[0].s, *from = args[1].s, *to = args[2].s;
    int64_t n = SLEN(s), i = 0, limit = args[3].i, at = SLEN(from) ? mem_find(s->data, n, from->data, SLEN(from)) : -1;
    if (at < 0 || limit == 0) RETURN(v_str(s));
    SB b = {0};
    sb_reserve(&b, (size_t)n);
    while (at >= 0) {
        sb_put(&b, s->data + i, (size_t)at);
        sb_putstr(&b, to);
        i += at + SLEN(from);
        at = --limit == 0 ? -1 : mem_find(s->data + i, n - i, from->data, SLEN(from));
    }
    sb_put(&b, s->data + i, (size_t)(n - i));
    RETURN(v_str(sb_finish(&b)));
}

N(str_repeat) {
    UNUSED;
    Str *s = args[0].s;
    int64_t n = args[1].i, len = SLEN(s);
    if (n <= 0 || len == 0) RETURN(v_str(vm.empty));
    if (n > UINT32_MAX / len) vm_panic("the string is too long");
    char *p;
    Str *out = str_alloc(n * len, &p);
    if (len == 1) memset(p, s->data[0], (size_t)n);
    else for (int64_t i = 0; i < n; i++) memcpy(p + i * len, s->data, (size_t)len);
    RETURN(v_str(out));
}

N(str_chars) {
    UNUSED;
    Str *s = args[0].s;
    Vec *out = vec_new(SLEN(s));
    const char *p = s->data, *end = p + SLEN(s);
    while (p < end) {
        uint32_t cp;
        int n = utf8_decode(p, end, &cp);
        if (n < 1) n = 1;
        vec_push(out, v_str(str_char(p, n)));
        p += n;
    }
    RETURN(v_obj(out));
}

N(str_char_count) {
    UNUSED;
    int64_t n = 0;
    for (int64_t i = 0; i < SLEN(args[0].s); i++) n += (args[0].s->data[i] & 0xC0) != 0x80;
    RETURN(v_int(n));
}

/* The code points of all characters. */
N(str_codes) {
    UNUSED;
    Str *s = args[0].s;
    Vec *out = vec_new(SLEN(s));
    const char *p = s->data, *end = p + SLEN(s);
    while (p < end) {
        uint32_t cp = 0xFFFD;
        int n = utf8_decode(p, end, &cp);
        vec_push(out, v_int(cp));
        p += n < 1 ? 1 : n;
    }
    RETURN(v_obj(out));
}

/* The code point of the first character. */
N(str_code) {
    UNUSED;
    Str *s = args[0].s;
    uint32_t cp = 0xFFFD;
    if (SLEN(s) == 0) vm_panic("an empty string has no code point");
    utf8_decode(s->data, s->data + SLEN(s), &cp);
    RETURN(v_int(cp));
}

/* The byte at a position, as an int; -1 beyond the end. For scanners. */
N(str_byte_at) {
    UNUSED;
    int64_t i = args[1].i;
    RETURN(v_int(i >= 0 && i < SLEN(args[0].s) ? (unsigned char)args[0].s->data[i] : -1));
}

/* The position of the next byte at or after `from` that is (or is not) one of
 * `set`; the length when there is none. */
N(str_scan) {
    UNUSED;
    Str *s = args[0].s, *set = args[1].s;
    int64_t i = args[2].i, n = SLEN(s);
    bool inside = args[3].i;
    uint8_t in[256] = {0};
    for (int64_t j = 0; j < SLEN(set); j++) in[(unsigned char)set->data[j]] = 1;
    if (i < 0) i = 0;
    while (i < n && in[(unsigned char)s->data[i]] == inside) i++;
    RETURN(v_int(i < n ? i : n));
}

N(str_bytes) { UNUSED; RETURN(v_obj(vec_bytes(args[0].s->data, SLEN(args[0].s)))); }
N(str_slice_range) { UNUSED; RETURN(value_slice(args[0], args[1].range)); }

/* sub(start, end): like s[start..end], for hot loops */
N(str_sub) {
    UNUSED;
    int64_t n = SLEN(args[0].s), a = args[1].i, b = args[2].i;
    if (a < 0) a = 0;
    if (b > n) b = n;
    RETURN(v_str(a < b ? str_slice(args[0].s, a, b) : vm.empty));
}

N(str_reversed) {
    UNUSED;
    Str *s = args[0].s;
    int64_t n = SLEN(s), w = n;
    char *p;
    Str *out = str_alloc(n, &p);
    for (int64_t i = 0; i < n;) {
        uint32_t cp;
        int used = utf8_decode(s->data + i, s->data + n, &cp);
        if (used < 1) used = 1;
        w -= used;
        memcpy(p + w, s->data + i, (size_t)used);
        i += used;
    }
    RETURN(v_str(out));
}

enum { CLASS_DIGIT, CLASS_ALPHA, CLASS_ALNUM, CLASS_SPACE, CLASS_UPPER, CLASS_LOWER, CLASS_HEX, CLASS_ASCII };

static bool in_class(uint32_t c, int cls) {
    bool digit = c >= '0' && c <= '9';
    switch (cls) {
    case CLASS_DIGIT: return digit;
    case CLASS_ALPHA: return char_is_letter(c);
    case CLASS_ALNUM: return digit || char_is_letter(c);
    case CLASS_SPACE: return c < 128 ? is_space((char)c) : c == 0x85 || c == 0xA0 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x3000;
    case CLASS_UPPER: return char_lower(c) != c;
    case CLASS_LOWER: return char_upper(c) != c;
    case CLASS_HEX: return digit || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    default: return c < 128;
    }
}

/* Do all characters belong to a class? */
static int all_in_class(Value *args, Value *ret, int cls) {
    const char *p = args[0].s->data, *end = p + SLEN(args[0].s);
    bool ok = p < end;
    while (ok && p < end) {
        uint32_t c = (uint8_t)*p;
        int used = c < 128 ? 1 : utf8_decode(p, end, &c);
        ok = used > 0 && in_class(c, cls);
        p += used;
    }
    RETURN(v_bool(ok));
}

N(str_is_digit) { UNUSED; return all_in_class(args, ret, CLASS_DIGIT); }
N(str_is_alpha) { UNUSED; return all_in_class(args, ret, CLASS_ALPHA); }
N(str_is_alnum) { UNUSED; return all_in_class(args, ret, CLASS_ALNUM); }
N(str_is_space) { UNUSED; return all_in_class(args, ret, CLASS_SPACE); }
N(str_is_upper) { UNUSED; return all_in_class(args, ret, CLASS_UPPER); }
N(str_is_lower) { UNUSED; return all_in_class(args, ret, CLASS_LOWER); }
N(str_is_hex) { UNUSED; return all_in_class(args, ret, CLASS_HEX); }
N(str_is_ascii) { UNUSED; return all_in_class(args, ret, CLASS_ASCII); }

static bool parse_int_text(const char *p, const char *end, int base, Value *out, int kind) {
    bool neg = false;
    if (p < end && (*p == '-' || *p == '+')) neg = *p++ == '-';
    if (p == end) return false;
    uint64_t v = 0;
    for (; p < end; p++) {
        int d = *p >= '0' && *p <= '9' ? *p - '0' : *p >= 'a' && *p <= 'z' ? *p - 'a' + 10 : *p >= 'A' && *p <= 'Z' ? *p - 'A' + 10 : 99;
        if (d >= base) return false;
        if (v > (UINT64_MAX - (uint64_t)d) / (uint64_t)base) return false;
        v = v * (uint64_t)base + (uint64_t)d;
    }
    if (kind == T_U64) {
        if (neg && v) return false;
        *out = v_raw(T_U64, (int64_t)v);
        return true;
    }
    if (v > (uint64_t)INT64_MAX + neg) return false;
    *out = v_int(neg ? (int64_t)(0 - v) : (int64_t)v);
    return coerce_value(out, (Coerce)(kind - T_INT + CO_INT));
}

static bool word_is(const char *p, const char *end, const char *word) {
    for (; *word; word++, p++)
        if (p == end || (*p | 32) != *word) return false;
    return p == end;
}

static bool parse_float_text(const char *p, const char *end, double *out) {
    const char *start = p;
    if (p < end && (*p == '-' || *p == '+')) p++;
    if (word_is(p, end, "inf") || word_is(p, end, "infinity")) {
        *out = *start == '-' ? -INFINITY : INFINITY;
        return true;
    }
    if (word_is(p, end, "nan")) {
        *out = NAN;
        return true;
    }
    int digits = 0;
    while (p < end && *p >= '0' && *p <= '9') p++, digits++;
    if (p < end && *p == '.') p++;
    while (p < end && *p >= '0' && *p <= '9') p++, digits++;
    if (!digits) return false;
    if (p < end && (*p | 32) == 'e') {
        p++;
        if (p < end && (*p == '-' || *p == '+')) p++;
        if (p == end) return false;
        while (p < end && *p >= '0' && *p <= '9') p++;
        if (!(p[-1] >= '0' && p[-1] <= '9')) return false;
    }
    if (p != end) return false;
    char small[64], *text = small;
    size_t n = (size_t)(end - start);
    if (n >= sizeof small) text = xmalloc(n + 1);
    memcpy(text, start, n);
    text[n] = 0;
    *out = strtod(text, NULL);
    if (text != small) free(text);
    return true;
}

static Value parse_error(void) { return v_err(v_str(str_intern_c("parse error"))); }

N(str_parse) {
    UNUSED;
    Str *s = trimmed(args[0].s, NULL, true, true).s;
    const char *p = s->data, *end = p + SLEN(s);
    Type *t = args[1].type;
    Value v;
    double d;
    int kind = t->kind == TY_BUILTIN ? t->tag : 0;
    if (kind >= T_INT && kind <= T_U64) {
        if (!parse_int_text(p, end, 10, &v, kind)) RETURN(parse_error());
        RETURN(v_ok(v));
    }
    switch (kind) {
    case T_FLOAT: case T_F32:
        if (!parse_float_text(p, end, &d)) RETURN(parse_error());
        v = v_float(kind == T_F32 ? (double)(float)d : d);
        v.tag = (uint64_t)kind;
        RETURN(v_ok(v));
    case T_BOOL:
        if (str_is(s, "true")) RETURN(v_ok(v_bool(true)));
        if (str_is(s, "false")) RETURN(v_ok(v_bool(false)));
        RETURN(parse_error());
    case T_STR: RETURN(v_ok(args[0]));
    default: vm_panic("cannot parse a string as `%.*s`", STRARG(type_display_name(t)));
    }
}

N(str_parse_radix) {
    UNUSED;
    Str *s = args[0].s;
    int64_t base = args[1].i;
    Value v;
    if (base < 2 || base > 36) vm_panic("the base must be between 2 and 36");
    if (!parse_int_text(s->data, s->data + SLEN(s), (int)base, &v, T_INT)) RETURN(parse_error());
    RETURN(v_ok(v));
}

N(str_from_code) {
    UNUSED;
    char b[4];
    int64_t cp = args[0].i;
    if (cp < 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000)) vm_panic("%lld is not a valid code point", (long long)cp);
    RETURN(v_str(str_char(b, utf8_encode((uint32_t)cp, b))));
}

N(str_from_utf8) {
    UNUSED;
    Vec *v = args[0].vec;
    const char *p = (const char *)v->bytes;
    if (!utf8_valid(p, v->len)) RETURN(v_err(v_str(str_intern_c("invalid UTF-8"))));
    RETURN(v_ok(v_str(str_new(p, v->len))));
}

N(str_from_utf8_lossy) { UNUSED; RETURN(v_str(str_lossy((const char *)args[0].vec->bytes, args[0].vec->len))); }

/* ------------------------------------------------------------------ */
/* Numbers                                                             */
/* ------------------------------------------------------------------ */

N(int_pow) {
    UNUSED;
    Value base = args[0];
    int64_t e = args[1].i, result = 1, b = base.i;
    if (e < 0) RETURN(v_raw(base.tag, 0));
    bool over = false;
    if (base.tag == T_U64) {
        uint64_t r = 1, x = base.u;
        while (e > 0) {
            if (e & 1) {
                over |= x != 0 && r > UINT64_MAX / x;
                r *= x;
            }
            if (e >>= 1) {
                over |= x > UINT32_MAX;
                x *= x;
            }
        }
        if (over && !vm.wrapping) vm_panic("integer overflow");
        RETURN(v_raw(T_U64, (int64_t)r));
    }
    while (e > 0) {
        if (e & 1) over |= mul_overflow(result, b, &result);
        if (e >>= 1) over |= mul_overflow(b, b, &b);
    }
    Value v = v_int(result);
    if (!over && !coerce_value(&v, (Coerce)(base.tag - T_INT + CO_INT))) over = true;
    if (over && !vm.wrapping) vm_panic("integer overflow");
    RETURN(v);
}

N(int_to_radix) {
    UNUSED;
    int64_t base = args[1].i;
    if (base < 2 || base > 36) vm_panic("the base must be between 2 and 36");
    uint64_t u = args[0].u;
    bool neg = args[0].tag != T_U64 && args[0].i < 0;
    if (neg) u = 0 - u;
    char buf[66], *p = buf + sizeof buf;
    do *--p = "0123456789abcdefghijklmnopqrstuvwxyz"[u % (uint64_t)base];
    while (u /= (uint64_t)base);
    if (neg) *--p = '-';
    RETURN(v_str(str_new(p, buf + sizeof buf - p)));
}

/* Arithmetic that wraps around instead of failing. */
static Value wrap_to(uint64_t tag, uint64_t u) {
    switch (tag) {
    case T_I8: return v_raw(tag, (int8_t)u);
    case T_I16: return v_raw(tag, (int16_t)u);
    case T_I32: return v_raw(tag, (int32_t)u);
    case T_U8: return v_raw(tag, (uint8_t)u);
    case T_U16: return v_raw(tag, (uint16_t)u);
    case T_U32: return v_raw(tag, (uint32_t)u);
    default: return v_raw(tag, (int64_t)u);
    }
}
N(int_wrapping_add) { UNUSED; RETURN(wrap_to(args[0].tag, args[0].u + args[1].u)); }
N(int_wrapping_sub) { UNUSED; RETURN(wrap_to(args[0].tag, args[0].u - args[1].u)); }
N(int_wrapping_mul) { UNUSED; RETURN(wrap_to(args[0].tag, args[0].u * args[1].u)); }

/* wrap(T): keeps the low bits, like a cast in C */
N(int_wrap) {
    UNUSED;
    Type *t = args[1].type;
    if (t->kind != TY_BUILTIN || t->tag < T_INT || t->tag > T_U64) vm_panic("`wrap` needs an integer type");
    RETURN(wrap_to(t->tag, args[0].u));
}

static int bits_in(uint64_t tag) {
    switch (tag) {
    case T_I8: case T_U8: return 8;
    case T_I16: case T_U16: return 16;
    case T_I32: case T_U32: return 32;
    default: return 64;
    }
}

static uint64_t bit_pattern(Value v) {
    int n = bits_in(v.tag);
    return n == 64 ? v.u : v.u & ((1ULL << n) - 1);
}

N(int_count_ones) {
    UNUSED;
    int n = 0;
    for (uint64_t u = bit_pattern(args[0]); u; u &= u - 1) n++;
    RETURN(v_int(n));
}

N(int_leading_zeros) {
    UNUSED;
    int n = bits_in(args[0].tag);
    for (uint64_t u = bit_pattern(args[0]); u; u >>= 1) n--;
    RETURN(v_int(n));
}

N(int_trailing_zeros) {
    UNUSED;
    uint64_t u = bit_pattern(args[0]);
    int n = 0;
    if (!u) RETURN(v_int(bits_in(args[0].tag)));
    while (!(u & 1)) u >>= 1, n++;
    RETURN(v_int(n));
}

/* The bits of a float64 as an integer, and back. */
N(float32_to_bits) {
    UNUSED;
    union { float f; uint32_t u; } x = {.f = (float)args[0].f};
    RETURN(v_raw(T_U32, (int64_t)x.u));
}

N(float32_from_bits) {
    UNUSED;
    union { uint32_t u; float f; } x = {.u = (uint32_t)args[0].u};
    Value v = v_float(x.f);
    v.tag = T_F32;
    RETURN(v);
}

N(float_to_bits) { UNUSED; RETURN(v_raw(T_U64, args[0].i)); }
N(float_from_bits) {
    UNUSED;
    Value v = args[0];
    v.tag = T_FLOAT;
    RETURN(v);
}

static Value rounded(double d) {
    if (!isfinite(d)) vm_panic("cannot convert %s to an int", isnan(d) ? "nan" : d > 0 ? "inf" : "-inf");
    if (d < -9223372036854775808.0 || d >= 9223372036854775808.0) vm_panic("integer overflow");
    return v_int((int64_t)d);
}

N(float_floor) { UNUSED; RETURN(rounded(floor(args[0].f))); }
N(float_ceil) { UNUSED; RETURN(rounded(ceil(args[0].f))); }
N(float_round) { UNUSED; RETURN(rounded(round(args[0].f))); }
N(float_trunc) { UNUSED; RETURN(rounded(trunc(args[0].f))); }

#define FLOAT_FN(name, expr)                                                                          \
    N(float_##name) {                                                                                 \
        UNUSED;                                                                                       \
        double x = args[0].f;                                                                         \
        RETURN(v_float(expr));                                                                        \
    }
#define FLOAT_FN2(name, expr)                                                                         \
    N(float_##name) {                                                                                 \
        UNUSED;                                                                                       \
        double x = args[0].f, y = args[1].f;                                                          \
        RETURN(v_float(expr));                                                                        \
    }
FLOAT_FN(sqrt, sqrt(x))
FLOAT_FN(cbrt, cbrt(x))
FLOAT_FN(sin, sin(x))
FLOAT_FN(cos, cos(x))
FLOAT_FN(tan, tan(x))
FLOAT_FN(asin, asin(x))
FLOAT_FN(acos, acos(x))
FLOAT_FN(atan, atan(x))
FLOAT_FN(sinh, sinh(x))
FLOAT_FN(cosh, cosh(x))
FLOAT_FN(tanh, tanh(x))
FLOAT_FN(exp, exp(x))
FLOAT_FN(expm1, expm1(x))
FLOAT_FN(ln, x > 0 ? log(x) : x == 0 ? -INFINITY : NAN)
FLOAT_FN(ln1p, log1p(x))
FLOAT_FN(log2, x > 0 ? log2(x) : x == 0 ? -INFINITY : NAN)
FLOAT_FN(log10, x > 0 ? log10(x) : x == 0 ? -INFINITY : NAN)
FLOAT_FN(gamma, tgamma(x))
FLOAT_FN(erf, erf(x))
FLOAT_FN2(pow, pow(x, y))
FLOAT_FN2(atan2, atan2(x, y))
FLOAT_FN2(hypot, hypot(x, y))
FLOAT_FN2(fmod, fmod(x, y))

/* ------------------------------------------------------------------ */
/* Vec                                                                 */
/* ------------------------------------------------------------------ */

N(vec_len) { UNUSED; RETURN(v_int(args[0].vec->len)); }
N(vec_is_empty) { UNUSED; RETURN(v_bool(args[0].vec->len == 0)); }

N(vec_push_) {
    UNUSED;
    vec_push(args[0].vec, args[1]);
    return NR_OK;
}

N(vec_pop) {
    UNUSED;
    Vec *v = args[0].vec;
    if (v->len == 0) RETURN(v_none());
    Value last = vec_get(v, v->len - 1);
    v->len--;
    RETURN(v_some(last));
}

/* Makes sure that raw access to `v->v` is possible. */
static Vec *general(Vec *v) {
    if (v->h.flags & VEC_BYTES) vec_unpack(v);
    return v;
}

N(vec_insert) {
    UNUSED;
    Vec *v = args[0].vec;
    int64_t i = args[1].i;
    if (i < 0) i += v->len;
    if (i < 0 || i > v->len) vm_panic("index out of range");
    vec_push(v, args[2]);
    if (v->h.flags & VEC_BYTES) {
        memmove(v->bytes + i + 1, v->bytes + i, (size_t)(v->len - 1 - i));
        v->bytes[i] = (uint8_t)args[2].i;
    } else {
        memmove(v->v + i + 1, v->v + i, (size_t)(v->len - 1 - i) * sizeof(Value));
        v->v[i] = args[2];
    }
    return NR_OK;
}

N(vec_remove) {
    UNUSED;
    Vec *v = args[0].vec;
    int64_t i = args[1].i;
    if (i < 0) i += v->len;
    if (i < 0 || i >= v->len) vm_panic("index out of range");
    Value old = vec_get(v, i);
    v->len--;
    if (v->h.flags & VEC_BYTES) memmove(v->bytes + i, v->bytes + i + 1, (size_t)(v->len - i));
    else memmove(v->v + i, v->v + i + 1, (size_t)(v->len - i) * sizeof(Value));
    RETURN(old);
}

/* swap_remove(i): constant time, moves the last element into the gap */
N(vec_swap_remove) {
    UNUSED;
    Vec *v = args[0].vec;
    int64_t i = args[1].i;
    if (i < 0) i += v->len;
    if (i < 0 || i >= v->len) vm_panic("index out of range");
    Value old = vec_get(v, i);
    vec_set(v, i, vec_get(v, v->len - 1));
    v->len--;
    RETURN(old);
}

N(vec_swap) {
    UNUSED;
    Vec *v = args[0].vec;
    int64_t i = args[1].i, j = args[2].i;
    if (i < 0) i += v->len;
    if (j < 0) j += v->len;
    if (i < 0 || i >= v->len || j < 0 || j >= v->len) vm_panic("index out of range");
    Value a = vec_get(v, i), b = vec_get(v, j);
    vec_set(v, i, b);
    vec_set(v, j, a);
    return NR_OK;
}

N(vec_truncate) {
    UNUSED;
    if (args[1].i >= 0 && args[1].i < args[0].vec->len) args[0].vec->len = args[1].i;
    return NR_OK;
}

N(vec_clear) {
    UNUSED;
    args[0].vec->len = 0;
    return NR_OK;
}

static Value slice_of(Value v, int64_t a, int64_t b) {
    Range r = {.h = {.kind = T_RANGE, .aux = T_INT}, .start = a, .end = b};
    return value_slice(v, &r);
}

N(vec_extend) {
    UNUSED;
    Vec *v = args[0].vec, *o = args[1].vec;
    int64_t n = o->len;
    if (v->h.flags & VEC_BYTES && o->h.flags & VEC_BYTES) {
        vec_reserve(v, v->len + n);
        memmove(v->bytes + v->len, o->bytes, (size_t)n);
        v->len += n;
        return NR_OK;
    }
    if (v->len + n > v->cap) vec_reserve(v, v->len + n > v->cap * 2 ? v->len + n : v->cap * 2);
    for (int64_t i = 0; i < n; i++) vec_push(v, vec_get(o, i));
    return NR_OK;
}

N(vec_first) { UNUSED; RETURN(args[0].vec->len ? v_some(vec_get(args[0].vec, 0)) : v_none()); }
N(vec_last) { UNUSED; RETURN(args[0].vec->len ? v_some(vec_get(args[0].vec, args[0].vec->len - 1)) : v_none()); }

N(vec_get_) {
    UNUSED;
    int64_t i = args[1].i;
    RETURN(i >= 0 && i < args[0].vec->len ? v_some(vec_get(args[0].vec, i)) : v_none());
}

static int64_t index_of(Value list, Value x, int64_t from) {
    Vec *v = list.vec;
    if (from < 0) from = 0;
    if (v->h.flags & VEC_BYTES && IS_INT(x)) {
        if (x.i < 0 || x.i > 255 || from >= v->len) return -1;
        const uint8_t *at = memchr(v->bytes + from, (int)x.i, (size_t)(v->len - from));
        return at ? at - v->bytes : -1;
    }
    if (IS_INT(x) || x.tag == T_BOOL) {
        for (int64_t i = from; i < v->len; i++) {
            Value e = vec_get(v, i);
            if (e.tag == x.tag ? e.i == x.i : value_eq(e, x)) return i;
        }
        return -1;
    }
    for (int64_t i = from; i < v->len; i++)
        if (value_eq(vec_get(v, i), x)) return i;
    return -1;
}

/* v.is_bytes(): does it consist of uint8 values? */
N(vec_is_bytes) {
    UNUSED;
    Vec *v = args[0].vec;
    if (v->h.flags & VEC_BYTES) RETURN(v_bool(true));
    for (int64_t i = 0; i < v->len; i++)
        if (v->v[i].tag != T_U8) RETURN(v_bool(false));
    RETURN(v_bool(v->len > 0));
}

/* v.copy_from(items, at): overwrites elements, and appends what is beyond */
N(vec_copy_from) {
    UNUSED;
    Vec *v = args[0].vec, *o = args[1].vec;
    int64_t at = args[2].i, n = o->len;
    if (at < 0 || at > v->len) vm_panic("index out of range");
    if (v->h.flags & VEC_BYTES && o->h.flags & VEC_BYTES) {
        if (at + n > v->len) vec_reserve(v, at + n);
        memmove(v->bytes + at, o->bytes, (size_t)n);
        if (at + n > v->len) v->len = at + n;
        return NR_OK;
    }
    for (int64_t i = 0; i < n; i++) {
        if (at + i < v->len) vec_set(v, at + i, vec_get(o, i));
        else vec_push(v, vec_get(o, i));
    }
    return NR_OK;
}

N(vec_contains) { UNUSED; RETURN(v_bool(index_of(args[0], args[1], 0) >= 0)); }
N(vec_index_of) {
    UNUSED;
    int64_t i = index_of(args[0], args[1], args[2].i);
    RETURN(i < 0 ? v_none() : v_some(v_int(i)));
}

N(vec_slice) { UNUSED; RETURN(value_slice(args[0], args[1].range)); }
N(vec_take) { UNUSED; RETURN(slice_of(args[0], 0, args[1].i < 0 ? 0 : args[1].i < args[0].vec->len ? args[1].i : args[0].vec->len)); }
N(vec_skip) { UNUSED; RETURN(slice_of(args[0], args[1].i < 0 ? 0 : args[1].i < args[0].vec->len ? args[1].i : args[0].vec->len, args[0].vec->len)); }
N(vec_to_vec) { UNUSED; RETURN(slice_of(args[0], 0, args[0].vec->len)); }

N(vec_reverse) {
    UNUSED;
    Vec *v = args[0].vec, *out = vec_new(v->len);
    for (int64_t i = v->len - 1; i >= 0; i--) vec_push(out, vec_get(v, i));
    RETURN(v_obj(out));
}

N(vec_dedup) {
    UNUSED;
    Vec *out = vec_new(0);
    Value list = args[0];
    gc_root(v_obj(out));
    for (int64_t i = 0; i < list.vec->len; i++) {
        Value x = vec_get(list.vec, i);
        if (!out->len || !value_eq(vec_get(out, out->len - 1), x)) vec_push(out, x);
    }
    gc_unroot(1);
    RETURN(v_obj(out));
}

N(vec_enumerate) {
    UNUSED;
    Vec *v = args[0].vec, *out = vec_new(v->len);
    for (int64_t i = 0; i < v->len; i++) vec_push(out, pair_of(v_int(i), vec_get(v, i)));
    RETURN(v_obj(out));
}

N(vec_zip) {
    UNUSED;
    Vec *a = args[0].vec, *b = args[1].vec;
    int64_t n = a->len < b->len ? a->len : b->len;
    Vec *out = vec_new(n);
    for (int64_t i = 0; i < n; i++) vec_push(out, pair_of(vec_get(a, i), vec_get(b, i)));
    RETURN(v_obj(out));
}

N(vec_join) {
    UNUSED;
    SB b = {0};
    Value list = args[0];
    Str *sep = args[1].s;
    for (int64_t i = 0; i < list.vec->len; i++) {
        if (i) sb_putstr(&b, sep);
        Value x = vec_get(list.vec, i);
        if (x.tag == T_STR) sb_putstr(&b, x.s);
        else format_value(&b, x);
    }
    RETURN(v_str(sb_finish(&b)));
}

static Value extreme(Value list, int want) {
    Value best = vec_get(list.vec, 0);
    for (int64_t i = 1; i < list.vec->len; i++) {
        Value x = vec_get(list.vec, i);
        if (value_cmp(x, best) == want) best = x;
    }
    return v_some(best);
}

N(vec_min) { UNUSED; RETURN(args[0].vec->len ? extreme(args[0], -1) : v_none()); }
N(vec_max) { UNUSED; RETURN(args[0].vec->len ? extreme(args[0], 1) : v_none()); }

N(vec_sum) {
    UNUSED;
    Vec *v = args[0].vec;
    int64_t total = 0;
    double d = 0;
    bool is_float = false;
    uint64_t tag = v->len ? vec_get(v, 0).tag : T_INT;
    for (int64_t i = 0; i < v->len; i++) {
        Value x = vec_get(v, i);
        if (!IS_NUM(x)) vm_panic("cannot add up values of type %.*s", STRARG(type_name_of(x)));
        if (IS_FLOAT(x) || is_float) {
            if (!is_float) d = (double)total;
            is_float = true;
            d += IS_FLOAT(x) ? x.f : (double)x.i;
        } else if (add_overflow(total, x.i, &total) && !vm.wrapping) {
            vm_panic("integer overflow");
        }
    }
    if (is_float) RETURN(v_float(d));
    Value sum = v_int(total);
    if (tag != T_INT) coerce_or_panic(&sum, (Coerce)(tag - T_INT + CO_INT));
    RETURN(sum);
}

/* A stable merge sort. Comparing may run AXON code, so both arrays belong to
 * rooted vectors, and one of them always holds all the elements. */
N(vec_sort) {
    UNUSED;
    Value copy = slice_of(args[0], 0, args[0].vec->len), other;
    int64_t n = copy.vec->len;
    if (n < 2) RETURN(copy);
    general(copy.vec);
    bool ints = true;
    for (int64_t i = 0; i < n && ints; i++) ints = copy.vec->v[i].tag == T_INT;
    other = slice_of(copy, 0, n);
    general(other.vec);
    gc_root(copy);
    gc_root(other);
    Value *a = copy.vec->v, *b = other.vec->v;
#define SORT(in_order)                                                                                \
    for (int64_t i = 0; i < n; i += 8) { /* short runs by insertion */                                \
        int64_t end = i + 8 < n ? i + 8 : n;                                                          \
        for (int64_t j = i + 1; j < end; j++) {                                                       \
            Value x = a[j], y;                                                                        \
            int64_t k = j;                                                                            \
            while (k > i && (y = a[k - 1], !(in_order(y, x)))) {                                      \
                a[k] = y;                                                                             \
                k--;                                                                                  \
                a[k] = x;                                                                             \
            }                                                                                         \
        }                                                                                             \
    }                                                                                                 \
    for (int64_t width = 8; width < n; width *= 2) {                                                  \
        for (int64_t lo = 0; lo < n; lo += 2 * width) {                                               \
            int64_t mid = lo + width < n ? lo + width : n, hi = lo + 2 * width < n ? lo + 2 * width : n; \
            int64_t i = lo, j = mid, k = lo;                                                          \
            while (i < mid && j < hi) {                                                               \
                if (in_order(a[i], a[j])) b[k++] = a[i++];                                            \
                else b[k++] = a[j++];                                                                 \
            }                                                                                         \
            while (i < mid) b[k++] = a[i++];                                                          \
            while (j < hi) b[k++] = a[j++];                                                           \
        }                                                                                             \
        Value *t = a;                                                                                 \
        a = b;                                                                                        \
        b = t;                                                                                        \
    }
#define INT_ORDER(x, y) (x.i <= y.i)
#define ANY_ORDER(x, y) (value_cmp(x, y) <= 0)
    if (ints) {
        SORT(INT_ORDER)
    } else {
        SORT(ANY_ORDER)
    }
    gc_unroot(2);
    RETURN(a == copy.vec->v ? copy : other);
}

N(vec_fill) {
    UNUSED;
    for (int64_t i = 0; i < args[0].vec->len; i++) vec_set(args[0].vec, i, args[1]);
    return NR_OK;
}

N(vec_with_capacity) { UNUSED; RETURN(v_obj(vec_new(args[0].i < 0 ? 0 : args[0].i))); }

/* Vec.zeros(n): n zero bytes, stored compactly */
N(vec_zeros) {
    UNUSED;
    if (args[0].i < 0) vm_panic("the length of a list must be a non-negative integer");
    Vec *v = vec_bytes(NULL, args[0].i);
    if (args[0].i) memset(v->bytes, 0, (size_t)args[0].i);
    RETURN(v_obj(v));
}

/* ------------------------------------------------------------------ */
/* Map                                                                 */
/* ------------------------------------------------------------------ */

N(map_new_) { UNUSED; RETURN(v_obj(map_new())); }
N(map_len) { UNUSED; RETURN(v_int(args[0].map->count)); }
N(map_is_empty) { UNUSED; RETURN(v_bool(args[0].map->count == 0)); }

N(map_get) {
    UNUSED;
    Value *v = map_find(args[0].map, args[1]);
    RETURN(v ? v_some(*v) : v_none());
}

N(map_get_or) {
    UNUSED;
    Value otherwise = args[2], *v = map_find(args[0].map, args[1]);
    RETURN(v ? *v : otherwise);
}

N(map_insert) {
    UNUSED;
    map_set(args[0].map, args[1], args[2]);
    return NR_OK;
}

N(map_remove_) {
    UNUSED;
    Value old;
    RETURN(map_remove(args[0].map, args[1], &old) ? v_some(old) : v_none());
}

N(map_clear_) {
    UNUSED;
    map_clear(args[0].map);
    return NR_OK;
}

N(map_contains_key) { UNUSED; RETURN(v_bool(map_find(args[0].map, args[1]) != NULL)); }

#define EACH_ENTRY(m, e)                                                                              \
    for (MapEntry *e = (m)->ent; e < (m)->ent + (m)->nent; e++)                                       \
        if (e->key.tag != T_UNSET)

N(map_keys) {
    UNUSED;
    Vec *out = vec_new(args[0].map->count);
    EACH_ENTRY(args[0].map, e) vec_push(out, e->key);
    RETURN(v_obj(out));
}

N(map_values) {
    UNUSED;
    Vec *out = vec_new(args[0].map->count);
    EACH_ENTRY(args[0].map, e) vec_push(out, e->val);
    RETURN(v_obj(out));
}

N(map_entries) {
    UNUSED;
    Vec *out = vec_new(args[0].map->count);
    EACH_ENTRY(args[0].map, e) vec_push(out, pair_of(e->key, e->val));
    RETURN(v_obj(out));
}

/* ------------------------------------------------------------------ */
/* Option and Result                                                   */
/* ------------------------------------------------------------------ */

N(option_is_some) { UNUSED; RETURN(v_bool(args[0].tag != T_NONE)); }
N(option_is_none) { UNUSED; RETURN(v_bool(args[0].tag == T_NONE)); }
N(option_unwrap) {
    UNUSED;
    if (args[0].tag == T_NONE) vm_panic("called unwrap on a none value");
    RETURN(v_unwrap(args[0]));
}
N(option_expect) {
    UNUSED;
    if (args[0].tag == T_NONE) vm_panic_str(value_to_str(args[1]));
    RETURN(v_unwrap(args[0]));
}
N(option_unwrap_or) { UNUSED; RETURN(args[0].tag == T_NONE ? args[1] : v_unwrap(args[0])); }
N(option_ok_or) { UNUSED; RETURN(args[0].tag == T_NONE ? v_err(args[1]) : v_ok(v_unwrap(args[0]))); }

#define IS_OK(v) (LAYER(v) == W_OK)
N(result_is_ok) { UNUSED; RETURN(v_bool(IS_OK(args[0]))); }
N(result_is_err) { UNUSED; RETURN(v_bool(!IS_OK(args[0]))); }
N(result_unwrap) {
    UNUSED;
    if (!IS_OK(args[0])) {
        Str *text = value_to_str(v_unwrap(args[0]));
        vm_panic("called unwrap on an Err value: %.*s", STRARG(text));
    }
    RETURN(v_unwrap(args[0]));
}
N(result_expect) {
    UNUSED;
    if (!IS_OK(args[0])) {
        Str *msg = value_to_str(args[1]), *text = value_to_str(v_unwrap(args[0]));
        vm_panic("%.*s: %.*s", STRARG(msg), STRARG(text));
    }
    RETURN(v_unwrap(args[0]));
}
N(result_unwrap_err) {
    UNUSED;
    if (IS_OK(args[0])) vm_panic("called unwrap_err on an Ok value");
    RETURN(v_unwrap(args[0]));
}
N(result_unwrap_or) { UNUSED; RETURN(IS_OK(args[0]) ? v_unwrap(args[0]) : args[1]); }
N(result_ok) { UNUSED; RETURN(IS_OK(args[0]) ? v_some(v_unwrap(args[0])) : v_none()); }
N(result_err) { UNUSED; RETURN(IS_OK(args[0]) ? v_none() : v_some(v_unwrap(args[0]))); }

/* ------------------------------------------------------------------ */
/* Types and reflection                                                */
/* ------------------------------------------------------------------ */

N(type_name_) { UNUSED; RETURN(v_str(type_display_name(args[0].type))); }

/* "int", "str", "Vec", ... for built-in types, or "struct", "enum", "trait",
 * "tuple", "function", "any" */
N(type_kind) {
    UNUSED;
    static const char *const names[] = {[TY_STRUCT] = "struct", [TY_ENUM] = "enum", [TY_TRAIT] = "trait",
                                        [TY_TUPLE] = "tuple", [TY_FN] = "function"};
    Type *t = args[0].type->base ? args[0].type->base : args[0].type;
    int kind = t == vm.types[T_TUPLE] ? TY_TUPLE : t == vm.types[T_FN] ? TY_FN : t->kind;
    RETURN(v_str(kind == TY_BUILTIN ? t->name : str_intern_c(names[kind])));
}

N(type_base) { UNUSED; RETURN(v_obj(args[0].type->base ? args[0].type->base : args[0].type)); }

N(type_args) {
    UNUSED;
    Type *t = args[0].type;
    Vec *out = vec_new(t->nargs);
    for (int i = 0; i < t->nargs; i++) vec_push(out, v_obj(t->args[i]));
    RETURN(v_obj(out));
}

static Value field_list(Field *field, int n, Value types) {
    Vec *out = vec_new(n);
    for (int i = 0; i < n; i++) {
        Str *name = field[i].name ? field[i].name : str_printf("%d", i);
        vec_push(out, pair_of(v_str(name), types.tag == T_TUPLE ? types.tup->v[i] : v_obj(vm.t_any)));
    }
    return v_obj(out);
}

/* The fields of a struct: (name, type) in order of declaration. */
N(type_fields) {
    UNUSED;
    Type *t = args[0].type->base ? args[0].type->base : args[0].type;
    if (t->kind != TY_STRUCT) RETURN(v_obj(vec_new(0)));
    RETURN(field_list(t->field, t->nfields, type_field_types(t)));
}

/* The variants of an enum: (name, payload fields). */
N(type_variants) {
    UNUSED;
    Type *t = args[0].type->base ? args[0].type->base : args[0].type;
    Vec *out = vec_new(t->nvariants);
    for (int i = 0; i < t->nvariants; i++) {
        Variant *v = t->variant[i];
        vec_push(out, pair_of(v_str(v->name), field_list(v->field, (int)v->h.aux, variant_field_types(v))));
    }
    RETURN(v_obj(out));
}

N(type_implements_) {
    UNUSED;
    Type *trait = args[1].type;
    if (trait->kind != TY_TRAIT) vm_panic("`%.*s` is not a trait", STRARG(type_display_name(trait)));
    RETURN(v_bool(type_implements(args[0].type, trait)));
}

/* The value of a field that is missing from the input: its default, or none
 * for an optional field. Err names a field that has neither. */
static bool default_field(Type *t, int i, Value *out) {
    Field *f = &t->field[i];
    if (f->has_default == DEF_CONST) *out = f->def;
    else if (f->has_default == DEF_CODE) *out = vm_call(f->def, 0, NULL);
    else if ((f->coerce & 15) == CO_OPTION) *out = v_none();
    else return false;
    return true;
}

/* reflect.make_struct(T, values: Map(str, any)) -> any!str */
N(reflect_make_struct) {
    UNUSED;
    Type *t = args[0].type->base ? args[0].type->base : args[0].type;
    Map *m = args[1].map;
    if (t->kind != TY_STRUCT) vm_panic("`%.*s` is not a struct", STRARG(type_display_name(t)));
    Struct *s = struct_new(t);
    gc_root(v_obj(s));
    for (int i = 0; i < t->nfields; i++) {
        Value *given = map_find(m, v_str(t->field[i].name)), v;
        if (given) v = *given;
        else if (!default_field(t, i, &v)) {
            gc_unroot(1);
            RETURN(v_errf("missing field `%.*s`", STRARG(t->field[i].name)));
        }
        if (!coerce_value(&v, t->field[i].coerce)) {
            gc_unroot(1);
            RETURN(v_errf("field `%.*s` cannot hold a value of type %.*s", STRARG(t->field[i].name), STRARG(type_name_of(v))));
        }
        s->f[i] = v;
    }
    gc_unroot(1);
    RETURN(v_ok(v_obj(s)));
}

/* reflect.make_variant(T, name, payload: Vec(any)) -> any!str */
N(reflect_make_variant) {
    UNUSED;
    Type *t = args[0].type->base ? args[0].type->base : args[0].type;
    Str *name = args[1].s;
    Vec *payload = args[2].vec;
    for (int i = 0; i < t->nvariants; i++) {
        Variant *var = t->variant[i];
        if (!str_eq(var->name, name)) continue;
        if (payload->len != var->h.aux)
            RETURN(v_errf("variant `%.*s` takes %u values but %lld were given", STRARG(name), var->h.aux, (long long)payload->len));
        if (!var->h.aux) RETURN(v_ok(var->unit));
        Enum *e = enum_new(var);
        for (uint32_t j = 0; j < var->h.aux; j++) {
            Value v = vec_get(payload, j);
            if (!coerce_value(&v, var->field[j].coerce))
                RETURN(v_errf("variant `%.*s` cannot hold a value of type %.*s", STRARG(name), STRARG(type_name_of(v))));
            e->v[j] = v;
        }
        RETURN(v_ok(v_obj(e)));
    }
    RETURN(v_errf("`%.*s` has no variant `%.*s`", STRARG(type_display_name(t)), STRARG(name)));
}

/* The field values of a struct, or the payload of a variant. */
N(reflect_values) {
    UNUSED;
    Value v = args[0];
    Vec *out = vec_new(IS_OBJ(v) && !LAYER(v) ? v.o->aux : 0);
    if (v.tag == T_STRUCT)
        for (uint32_t i = 0; i < v.o->aux; i++) vec_push(out, v.st->f[i]);
    else if (v.tag == T_ENUM)
        for (uint32_t i = 0; i < v.o->aux; i++) vec_push(out, v.en->v[i]);
    else if (v.tag == T_TUPLE)
        for (uint32_t i = 0; i < v.o->aux; i++) vec_push(out, v.tup->v[i]);
    RETURN(v_obj(out));
}

/* reflect.to_map(struct) -> Map(str, any) */
N(reflect_to_map) {
    UNUSED;
    if (args[0].tag != T_STRUCT) vm_panic("a value of type %.*s has no fields", STRARG(type_name_of(args[0])));
    Struct *s = args[0].st;
    Map *m = map_new();
    for (int i = 0; i < s->type->nfields; i++) map_set(m, v_str(s->type->field[i].name), s->f[i]);
    RETURN(v_obj(m));
}

/* reflect.make_tuple(values: Vec(any)) */
N(reflect_make_tuple) {
    UNUSED;
    Vec *v = args[0].vec;
    if (v->len == 0) RETURN(v_void());
    Tuple *t = tuple_new((int)v->len);
    for (int64_t i = 0; i < v->len; i++) t->v[i] = vec_get(v, i);
    RETURN(v_obj(t));
}

N(reflect_variant_name) {
    UNUSED;
    if (args[0].tag != T_ENUM) vm_panic("a value of type %.*s has no variant", STRARG(type_name_of(args[0])));
    RETURN(v_str(args[0].en->var->name));
}

/* reflect.get_method(T, name) -> any?: a function of an `impl` block */
N(reflect_method) {
    UNUSED;
    Value *m = type_method(args[0].type, str_intern_str(args[1].s));
    if (!m) RETURN(v_none());
    RETURN(v_some(m->tag == T_DECL ? decl_value(m->decl) : *m));
}

/* reflect.call(f, args): calls a function with the elements of a list */
N(reflect_call) {
    UNUSED;
    Vec *v = args[1].vec;
    if (v->len > 250) vm_panic("too many arguments");
    vm.pending_fn = args[0];
    vm.pending_nargs = (int)v->len;
    for (int i = 0; i < (int)v->len; i++) vm.pending_args[i] = vec_get(v, i);
    vm.pending_flags = 0;
    return NR_CALL;
}

/* ------------------------------------------------------------------ */
/* Tasks and channels                                                  */
/* ------------------------------------------------------------------ */

N(task_join) {
    UNUSED;
    Task *t = args[0].task;
    if (t->state < TASK_DONE) {
        task_wait(-1, 0, -1);
        waitlist_add(&t->joiners, vm.cur);
        return NR_BLOCK;
    }
    task_observe(t);
    if (t->failure) vm_panic("%s: %.*s", t->cancelled ? "the joined task was cancelled" : "the joined task panicked", STRARG(t->failure));
    RETURN(t->result);
}

N(task_cancel_) {
    UNUSED;
    task_cancel(args[0].task);
    return NR_OK;
}

N(task_is_done) { UNUSED; RETURN(v_bool(args[0].task->state >= TASK_DONE)); }
N(task_id) { UNUSED; RETURN(v_int(args[0].task->id)); }
N(task_current_id) { UNUSED; RETURN(v_int(vm.cur->id)); }

N(task_yield_now) {
    UNUSED;
    *ret = v_void();
    return NR_YIELD;
}

/* spawn(f): like `task do f()` */
N(task_spawn_) { UNUSED; RETURN(v_obj(task_spawn(args[0]))); }

N(time_sleep) {
    UNUSED;
    if (vm.cur->timed_out) {
        vm.cur->timed_out = false;
        return NR_OK;
    }
    if (args[0].f <= 0) return NR_YIELD;
    double ns = args[0].f * 1e6;
    return task_wait(-1, 0, mono_now() + (ns < 9e18 ? (int64_t)ns : INT64_MAX / 2));
}

N(chan_new_) {
    UNUSED;
    if (args[0].i < 0) vm_panic("the size of a buffer cannot be negative");
    RETURN(v_obj(chan_new(args[0].i)));
}

N(chan_send_) {
    UNUSED;
    if (chan_send(args[0].chan, args[1])) return NR_OK;
    task_wait(-1, 0, -1);
    waitlist_add(&args[0].chan->sendq, vm.cur);
    return NR_BLOCK;
}

N(chan_try_send) {
    UNUSED;
    RETURN(v_bool(chan_send(args[0].chan, args[1])));
}

N(chan_recv_) {
    UNUSED;
    if (args[0].chan->closed && !args[0].chan->len) vm_panic("cannot receive from a closed channel");
    return chan_receive(args[0].chan, ret);
}

N(chan_next) {
    UNUSED;
    if (args[0].chan->closed && !args[0].chan->len) RETURN(v_none());
    int status = chan_receive(args[0].chan, ret);
    if (status == NR_OK) *ret = v_some(*ret);
    return status;
}

N(chan_try_recv) {
    UNUSED;
    Chan *c = args[0].chan;
    if (c->cap == 0 && !c->len) { /* let a waiting sender hand over its value */
        for (int i = c->sendq.head; i < c->sendq.n && !c->len; i++) {
            Waiter w = c->sendq.v[i];
            if (w.task->state == TASK_WAITING && w.task->wait_token == w.token) {
                c->cap = 1;
                waitlist_wake_one(&c->sendq);
                c->cap = 0;
                break;
            }
        }
    }
    Value v;
    RETURN(chan_recv(c, &v) > 0 ? v_some(v) : v_none());
}

N(chan_len) { UNUSED; RETURN(v_int(args[0].chan->len)); }
N(chan_close_) {
    UNUSED;
    chan_close(args[0].chan);
    return NR_OK;
}
N(chan_is_closed) { UNUSED; RETURN(v_bool(args[0].chan->closed)); }

/* ------------------------------------------------------------------ */
/* Ranges, handles, functions                                          */
/* ------------------------------------------------------------------ */

static int64_t range_len(const Range *r) {
    if (r->h.flags & (RANGE_NO_END | RANGE_NO_START)) vm_panic("the range has no end");
    int64_t n;
    if (r->end < r->start) return 0;
    if (sub_overflow(r->end, r->start, &n)) vm_panic("the range is too long");
    return n + (r->h.flags & RANGE_INCL ? 1 : 0);
}

N(range_len_) { UNUSED; RETURN(v_int(range_len(args[0].range))); }

N(range_contains) {
    UNUSED;
    Range *r = args[0].range;
    int64_t i = args[1].i;
    bool ok = r->h.flags & RANGE_NO_START || i >= r->start;
    ok = ok && (r->h.flags & RANGE_NO_END || i < r->end || (r->h.flags & RANGE_INCL && i == r->end));
    RETURN(v_bool(ok));
}

N(range_to_vec) {
    UNUSED;
    Range *r = args[0].range;
    int64_t n = range_len(r);
    Vec *out = vec_new(n);
    for (int64_t i = 0; i < n; i++) vec_push(out, v_raw(r->h.aux, r->start + i));
    RETURN(v_obj(out));
}

N(range_is_inclusive) { UNUSED; RETURN(v_bool(args[0].range->h.flags & RANGE_INCL)); }
N(range_is_bounded) { UNUSED; RETURN(v_bool(!(args[0].range->h.flags & (RANGE_NO_END | RANGE_NO_START)))); }

N(fn_name) {
    UNUSED;
    Value v = args[0];
    if (v.tag == T_BOUND) v = v_obj(v.bound->fn);
    RETURN(v_str(v.tag == T_VARIANT ? v.var->name : v.fn->p->name));
}

N(fn_param_count) {
    UNUSED;
    Value v = args[0];
    if (v.tag == T_VARIANT) RETURN(v_int(v.o->aux));
    RETURN(v_int(v.tag == T_BOUND ? v.bound->fn->p->nparams - 1 : v.fn->p->nparams));
}

/* The names and types of the parameters, without `self`. */
N(fn_params) {
    UNUSED;
    Value v = args[0];
    Closure *f = v.tag == T_BOUND ? v.bound->fn : v.tag == T_FN ? v.fn : NULL;
    Vec *out = vec_new(0);
    if (!f || !f->p->node || f->p->node->kind != N_FN) RETURN(v_obj(out));
    Node *n = f->p->node;
    TypeCtx c = {.m = f->p->module, .generics = {n->a, f->p->generics}, .self = f->p->owner};
    for (int i = v.tag == T_BOUND; i < n->n; i++) {
        Type *t = n->list[i]->a ? type_eval(&c, n->list[i]->a) : NULL;
        vec_push(out, pair_of(v_str(n->list[i]->name ? n->list[i]->name : vm.empty), v_obj(t ? t : vm.t_any)));
    }
    RETURN(v_obj(out));
}

N(tuple_len) { UNUSED; RETURN(v_int(args[0].o->aux)); }

static const NativeDef defs[] = {
    {"core.print", n_print},
    {"core.println", n_println},
    {"core.eprint", n_eprint},
    {"core.eprintln", n_eprintln},
    {"core.read_line", n_read_line},
    {"core.panic", n_panic},
    {"core.assert", n_assert},
    {"core.assert_eq", n_assert_eq},
    {"core.type_of", n_type_of},
    {"core.type_name_of", n_type_name_of},
    {"core.hash", n_hash},
    {"core.same", n_same},
    {"core.compare", n_compare},
    {"core.catch_panic", n_catch_panic},
    {"core.sleep", time_sleep},
    {"core.any.to_string", n_any_to_string},
    {"core.any.clone", n_any_clone},
    {"sync.hold", n_hold},
    {"io.flush", n_flush},
    {"io.read_input", n_read_input},
    {"io.read_stdin", n_read_stdin},
    {"io.is_terminal", n_is_terminal},
    {"io.start_capture", n_start_capture},
    {"io.end_capture", n_end_capture},

    {"core.str.len", str_len},
    {"core.str.is_empty", str_is_empty},
    {"core.str.trim", str_trim},
    {"core.str.trim_start", str_trim_start},
    {"core.str.trim_end", str_trim_end},
    {"core.str.to_upper", str_to_upper},
    {"core.str.to_lower", str_to_lower},
    {"core.str.contains", str_contains},
    {"core.str.starts_with", str_starts_with},
    {"core.str.ends_with", str_ends_with},
    {"core.str.strip_prefix", str_strip_prefix},
    {"core.str.strip_suffix", str_strip_suffix},
    {"core.str.find", str_find},
    {"core.str.rfind", str_rfind},
    {"core.str.count", str_count},
    {"core.str.split", str_split},
    {"core.str.split_once", str_split_once},
    {"core.str.rsplit_once", str_rsplit_once},
    {"core.str.lines", str_lines},
    {"core.str.replace", str_replace},
    {"core.str.repeat", str_repeat},
    {"core.str.chars", str_chars},
    {"core.str.char_count", str_char_count},
    {"core.str.codes", str_codes},
    {"core.str.code", str_code},
    {"core.str.byte_at", str_byte_at},
    {"core.str.scan", str_scan},
    {"core.str.bytes", str_bytes},
    {"core.str.slice", str_slice_range},
    {"core.str.sub", str_sub},
    {"core.str.reverse", str_reversed},
    {"core.str.is_digit", str_is_digit},
    {"core.str.is_alpha", str_is_alpha},
    {"core.str.is_alnum", str_is_alnum},
    {"core.str.is_space", str_is_space},
    {"core.str.is_upper", str_is_upper},
    {"core.str.is_lower", str_is_lower},
    {"core.str.is_hex", str_is_hex},
    {"core.str.is_ascii", str_is_ascii},
    {"core.str.parse", str_parse},
    {"core.str.parse_radix", str_parse_radix},
    {"core.str.from_code", str_from_code},
    {"core.str.from_utf8", str_from_utf8},
    {"core.str.from_utf8_lossy", str_from_utf8_lossy},

    {"core.int.pow", int_pow},
    {"core.int.to_radix", int_to_radix},
    {"core.int.wrapping_add", int_wrapping_add},
    {"core.int.wrapping_sub", int_wrapping_sub},
    {"core.int.wrapping_mul", int_wrapping_mul},
    {"core.int.wrap", int_wrap},
    {"core.int.count_ones", int_count_ones},
    {"core.int.leading_zeros", int_leading_zeros},
    {"core.int.trailing_zeros", int_trailing_zeros},

    {"core.float64.floor", float_floor},
    {"core.float64.ceil", float_ceil},
    {"core.float64.round", float_round},
    {"core.float64.to_int", float_trunc},
    {"core.float32.to_bits", float32_to_bits},
    {"core.float32.from_bits", float32_from_bits},
    {"core.float64.to_bits", float_to_bits},
    {"core.float64.from_bits", float_from_bits},
    {"core.float64.sqrt", float_sqrt},
    {"core.float64.pow", float_pow},
    {"math.sqrt", float_sqrt},
    {"math.cbrt", float_cbrt},
    {"math.sin", float_sin},
    {"math.cos", float_cos},
    {"math.tan", float_tan},
    {"math.asin", float_asin},
    {"math.acos", float_acos},
    {"math.atan", float_atan},
    {"math.atan2", float_atan2},
    {"math.sinh", float_sinh},
    {"math.cosh", float_cosh},
    {"math.tanh", float_tanh},
    {"math.exp", float_exp},
    {"math.expm1", float_expm1},
    {"math.log", float_ln},
    {"math.log1p", float_ln1p},
    {"math.log2", float_log2},
    {"math.log10", float_log10},
    {"math.pow", float_pow},
    {"math.hypot", float_hypot},
    {"math.fmod", float_fmod},
    {"math.gamma", float_gamma},
    {"math.erf", float_erf},
    {"math.floor", float_floor},
    {"math.ceil", float_ceil},
    {"math.round", float_round},
    {"math.trunc", float_trunc},

    {"core.Vec.with_capacity", vec_with_capacity},
    {"core.Vec.zeros", vec_zeros},
    {"core.Vec.len", vec_len},
    {"core.Vec.is_empty", vec_is_empty},
    {"core.Vec.push", vec_push_},
    {"core.Vec.pop", vec_pop},
    {"core.Vec.insert", vec_insert},
    {"core.Vec.remove", vec_remove},
    {"core.Vec.swap_remove", vec_swap_remove},
    {"core.Vec.swap", vec_swap},
    {"core.Vec.truncate", vec_truncate},
    {"core.Vec.clear", vec_clear},
    {"core.Vec.extend", vec_extend},
    {"core.Vec.first", vec_first},
    {"core.Vec.last", vec_last},
    {"core.Vec.get", vec_get_},
    {"core.Vec.get_mut", vec_get_},
    {"core.Vec.contains", vec_contains},
    {"core.Vec.index_of", vec_index_of},
    {"core.Vec.copy_from", vec_copy_from},
    {"core.Vec.is_bytes", vec_is_bytes},
    {"core.Vec.slice", vec_slice},
    {"core.Vec.take", vec_take},
    {"core.Vec.skip", vec_skip},
    {"core.Vec.to_vec", vec_to_vec},
    {"core.Vec.reverse", vec_reverse},
    {"core.Vec.dedup", vec_dedup},
    {"core.Vec.enumerate", vec_enumerate},
    {"core.Vec.zip", vec_zip},
    {"core.Vec.join", vec_join},
    {"core.Vec.min", vec_min},
    {"core.Vec.max", vec_max},
    {"core.Vec.sum", vec_sum},
    {"core.Vec.sort", vec_sort},
    {"core.Vec.fill", vec_fill},

    {"core.Map.new", map_new_},
    {"core.Map.len", map_len},
    {"core.Map.is_empty", map_is_empty},
    {"core.Map.get", map_get},
    {"core.Map.get_mut", map_get},
    {"core.Map.get_or", map_get_or},
    {"core.Map.insert", map_insert},
    {"core.Map.remove", map_remove_},
    {"core.Map.clear", map_clear_},
    {"core.Map.contains_key", map_contains_key},
    {"core.Map.keys", map_keys},
    {"core.Map.values", map_values},
    {"core.Map.entries", map_entries},

    {"core.Option.is_some", option_is_some},
    {"core.Option.is_none", option_is_none},
    {"core.Option.unwrap", option_unwrap},
    {"core.Option.expect", option_expect},
    {"core.Option.unwrap_or", option_unwrap_or},
    {"core.Option.ok_or", option_ok_or},
    {"core.Result.is_ok", result_is_ok},
    {"core.Result.is_err", result_is_err},
    {"core.Result.unwrap", result_unwrap},
    {"core.Result.expect", result_expect},
    {"core.Result.unwrap_err", result_unwrap_err},
    {"core.Result.unwrap_or", result_unwrap_or},
    {"core.Result.ok", result_ok},
    {"core.Result.err", result_err},

    {"core.type.name", type_name_},
    {"core.type.kind", type_kind},
    {"core.type.base", type_base},
    {"core.type.args", type_args},
    {"core.type.fields", type_fields},
    {"core.type.variants", type_variants},
    {"core.type.implements", type_implements_},
    {"reflect.make_struct", reflect_make_struct},
    {"reflect.make_variant", reflect_make_variant},
    {"reflect.make_tuple", reflect_make_tuple},
    {"reflect.values", reflect_values},
    {"reflect.to_map", reflect_to_map},
    {"reflect.variant_name", reflect_variant_name},
    {"reflect.method", reflect_method},
    {"reflect.call", reflect_call},

    {"core.Task.join", task_join},
    {"core.Task.cancel", task_cancel_},
    {"core.Task.is_done", task_is_done},
    {"core.Task.id", task_id},
    {"task.current_id", task_current_id},
    {"task.yield_now", task_yield_now},
    {"task.spawn", task_spawn_},
    {"core.Channel.new", chan_new_},
    {"core.Channel.send", chan_send_},
    {"core.Channel.try_send", chan_try_send},
    {"core.Channel.recv", chan_recv_},
    {"core.Channel.next", chan_next},
    {"core.Channel.try_recv", chan_try_recv},
    {"core.Channel.len", chan_len},
    {"core.Channel.close", chan_close_},
    {"core.Channel.is_closed", chan_is_closed},

    {"core.Range.len", range_len_},
    {"core.Range.contains", range_contains},
    {"core.Range.to_vec", range_to_vec},
    {"core.Range.is_inclusive", range_is_inclusive},
    {"core.Range.is_bounded", range_is_bounded},
    {"core.Function.name", fn_name},
    {"core.Function.param_count", fn_param_count},
    {"core.Function.params", fn_params},
    {"core.Tuple.len", tuple_len},
    {NULL, NULL},
};

void natives_core_init(void) { natives_register(defs); }

void natives_init(void) {
    natives_core_init();
    natives_sys_init();
    natives_net_init();
    natives_ast_init();
    natives_regex_init();
    natives_gzip_init();
    natives_ffi_init();
}
