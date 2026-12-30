/* main.c - the `axon` executable.
 *
 * One binary holds the interpreter, the standard library and all tools. The
 * tools are AXON programs from tools/: `axon check x.ax` runs tools/axc.ax,
 * and a copy or link of the binary called `axfmt` runs tools/axfmt.ax. A
 * program that has been checked by such a tool runs in the same process, but
 * the tool leaves the stage first (see Runtime.exec in lib/runtime.ax). */
#include "axon.h"

#include <signal.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

/* ------------------------------------------------------------------ */
/* Files of the distribution                                           */
/* ------------------------------------------------------------------ */

char *file_read_all(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t cap = 65536, n = 0;
    char *text = xmalloc(cap);
    for (;;) {
        size_t got = fread(text + n, 1, cap - n - 1, f);
        n += got;
        if (got == 0) break;
        if (n == cap - 1) text = xrealloc(text, cap *= 2);
    }
    bool bad = ferror(f);
    fclose(f);
    if (bad) {
        free(text);
        return NULL;
    }
    text[n] = 0;
    *len = n;
    return text;
}

#ifdef AXON_STAGE1 /* the interpreter that generates the embedded files; see Makefile */
const EmbeddedFile embedded_files[] = {{NULL, NULL, 0}};
const int embedded_count = 0;
#endif

char *stdlib_read(const char *path, size_t *len) {
    const char *home = getenv("AXON_HOME");
    if (home && *home) {
        char *full = path_join(home, path), *text = file_read_all(full, len);
        free(full);
        if (text) return text;
    }
    for (int lo = 0, hi = embedded_count; lo < hi;) { /* sorted by path */
        int mid = (lo + hi) / 2, c = strcmp(path, embedded_files[mid].path);
        if (c == 0) {
            const EmbeddedFile *f = &embedded_files[mid];
            char *text = xmalloc((size_t)f->len + 1);
            memcpy(text, f->data, f->len);
            text[f->len] = 0;
            *len = f->len;
            return text;
        }
        if (c < 0) hi = mid;
        else lo = mid + 1;
    }
    return NULL;
}

/* `axc compile` appends a program to a copy of the executable:
 *
 *   for each file: path length (4 bytes), path, content length (4), content
 *   the length of all that (4 bytes), then the 8 bytes "AXBUNDLE"
 *
 * The file `main` contains the path of the main program, `release` exists if
 * overflows wrap around, and `x.ax#hints` holds what the type checker found
 * out about `x.ax`. Programs can add files that only exist in memory with
 * runtime.provide. */
static char *bundle;
static size_t bundle_len;
static bool compiled; /* this is a compiled program: its files are complete */

static uint32_t get32(const char *p) {
    const unsigned char *u = (const unsigned char *)p;
    return u[0] | (uint32_t)u[1] << 8 | (uint32_t)u[2] << 16 | (uint32_t)u[3] << 24;
}

static void put32(char *p, size_t n) {
    for (int i = 0; i < 4; i++) p[i] = (char)(n >> (8 * i));
}

bool bundle_load(void) {
    char tail[12];
    FILE *f = vm.exe_path ? fopen(vm.exe_path, "rb") : NULL;
    if (!f) return false;
    bool ok = fseek(f, -12, SEEK_END) == 0 && fread(tail, 1, 12, f) == 12 && memcmp(tail + 4, "AXBUNDLE", 8) == 0;
    if (ok) {
        bundle_len = get32(tail);
        bundle = xmalloc(bundle_len + 1);
        ok = fseek(f, -12 - (long)bundle_len, SEEK_END) == 0 && fread(bundle, 1, bundle_len, f) == bundle_len;
    }
    fclose(f);
    if (!ok) bundle_len = 0;
    compiled = ok;
    return ok;
}

bool bundle_complete(void) { return compiled; }

/* Adds a file that is found before the ones with the same name. */
void bundle_add(const char *path, const char *text, size_t len) {
    size_t n = strlen(path), size = 8 + n + len;
    char *all = xmalloc(size + bundle_len + 1);
    put32(all, n);
    memcpy(all + 4, path, n);
    put32(all + 4 + n, len);
    memcpy(all + 8 + n, text, len);
    if (bundle_len) memcpy(all + size, bundle, bundle_len);
    free(bundle);
    bundle = all;
    bundle_len += size;
}

char *bundle_read(const char *path, size_t *len) {
    size_t want = strlen(path);
    for (size_t i = 0; i + 8 <= bundle_len;) {
        size_t n = get32(bundle + i), size = get32(bundle + i + 4 + n);
        if (n == want && memcmp(bundle + i + 4, path, n) == 0) {
            char *text = xmalloc(size + 1);
            memcpy(text, bundle + i + 8 + n, size);
            text[size] = 0;
            *len = size;
            return text;
        }
        i += 8 + n + size;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Running programs                                                    */
/* ------------------------------------------------------------------ */

static void on_interrupt(int sig) {
    if (vm.interrupted) _exit(130); /* a second time: at once */
    vm.interrupted = 1;
    vm.budget = 0;
    signal(sig, on_interrupt);
}

static char *find_executable(const char *argv0) {
#if defined(_WIN32)
    char buf[4096];
    DWORD n = GetModuleFileNameA(NULL, buf, sizeof buf);
    if (n > 0 && n < sizeof buf) return xstrdup(buf);
#elif defined(__linux__)
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n > 0) {
        buf[n] = 0;
        return xstrdup(buf);
    }
#elif defined(__APPLE__)
    char buf[4096];
    uint32_t size = sizeof buf;
    if (_NSGetExecutablePath(buf, &size) == 0) return xstrdup(buf);
#endif
    return xstrdup(argv0);
}

/* Prints the errors of all modules, those of imported ones first. */
static void print_errors(void) {
    for (int i = vm.nmodules - 1; i >= 0; i--)
        if (vm.modules[i]->diags.n) module_check_errors(vm.modules[i]);
}

typedef struct Program {
    const char *path;
    Module *module;
    bool ok;
} Program;

static void load_program(void *arg) {
    Program *p = arg;
    Str *name = str_intern_c("main");
    size_t len;
    if (strncmp(p->path, "tools/", 6) == 0) {
        char *text = stdlib_read(p->path, &len);
        if (!text) return;
        p->module = module_from_text(name, p->path, text, len, true);
        free(text);
    } else {
        p->module = module_open(p->path, name);
        if (!p->module) return;
    }
    p->ok = module_compile_all(p->module);
    if (!p->ok) print_errors();
}

static int run_file(const char *path, Value args) {
    Program p = {.path = path};
    vm.argv = args;
    if (!vm_protect(load_program, &p)) {
        vm_report_panic();
        return 101;
    }
    if (!p.module) {
        fprintf(stderr, "axon: cannot read %s\n", path);
        return 2;
    }
    return p.ok ? vm_run_main(p.module) : 1;
}

/* Words that select a tool; everything else goes to `axc`. */
static const char *const tools[] = {"axc", "axfmt", "axlint", "axbuild", "axpkg", "axls", "axrepl", "axup"};

static const char *tool_named(const char *name) {
    size_t n = strlen(name);
    if (n > 4 && strcmp(name + n - 4, ".exe") == 0) n -= 4;
    for (int i = 0; i < COUNT_OF(tools); i++)
        if (strlen(tools[i]) == n && memcmp(tools[i], name, n) == 0) return tools[i];
    return NULL;
}

static const char *base_name(const char *path) {
    const char *base = path;
    for (; *path; path++)
        if (*path == '/' || *path == '\\') base = path + 1;
    return base;
}

static Value arg_list(char **argv, int n) {
    Vec *v = vec_new(n);
    for (int i = 0; i < n; i++) vec_push(v, v_str(str_c(argv[i])));
    return v_obj(v);
}

int main(int argc, char **argv) {
    int status;
#ifdef _WIN32
    _setmode(0, _O_BINARY);
    _setmode(1, _O_BINARY);
    _setmode(2, _O_BINARY);
    SetConsoleOutputCP(CP_UTF8);
#else
    signal(SIGPIPE, SIG_IGN);
#endif
    signal(SIGINT, on_interrupt);
    vm.exe_path = find_executable(argc ? argv[0] : "axon");
    vm_init();
    int first = 1;
    if (bundle_load()) {
        size_t len;
        vm.wrapping = bundle_read("release", &len) != NULL;
        char *program = bundle_read("main", &len);
        status = run_file(program ? program : "main.ax", arg_list(argv + 1, argc - 1));
    } else if (argc > 2 && strcmp(argv[1], "--unchecked") == 0) { /* for bootstrapping and debugging */
        status = run_file(argv[2], arg_list(argv + 3, argc - 3));
    } else {
        const char *tool = argc ? tool_named(base_name(argv[0])) : NULL;
        if (!tool && argc > 1 && (tool = tool_named(argv[1]))) first = 2;
        if (!tool) tool = argc > 1 ? "axc" : "axrepl";
        char path[32];
        snprintf(path, sizeof path, "tools/%s.ax", tool);
        status = run_file(path, arg_list(argv + first, argc - first));
        if (vm.program) { /* the tool asked for a program to be run */
            char *program = str_cstr(vm.program);
            vm.program = NULL;
            status = run_file(program, vm.program_args);
        }
    }
    vm_exit(status);
}
