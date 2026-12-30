/* natives_sys.c - files, processes, time, random bytes, hash functions, and
 * access to the interpreter itself. The AXON side is lib/io.ax, process.ax,
 * time.ax, random.ax, crypto.ax and runtime.ax.
 *
 * Operations that can fail return Err((kind, message)); the library turns that
 * into its error types. */
#include "axon.h"
#include "ast.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <direct.h>
#include <io.h>
#include <process.h>
#include <wincrypt.h>
#else
#include <dirent.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
extern char **environ;
#endif

#define N(name) static int name(Value *args, int nargs, Value *ret)
#define UNUSED (void)args, (void)nargs, (void)ret
#define RETURN(v)                                                                                     \
    do {                                                                                              \
        *ret = (v);                                                                                   \
        return NR_OK;                                                                                 \
    } while (0)

/* ------------------------------------------------------------------ */
/* Errors                                                              */
/* ------------------------------------------------------------------ */

static Value tuple_of(int n, const Value *v) {
    Tuple *t = tuple_new(n);
    memcpy(t->v, v, (size_t)n * sizeof(Value));
    return v_obj(t);
}

Value error_value(const char *kind, const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    Value parts[2] = {v_str(str_intern_c(kind)), v_str(str_c(msg))};
    return v_err(tuple_of(2, parts));
}

Value os_error(int code) {
    const char *kind = "other";
    switch (code) {
    case ENOENT: kind = "not_found"; break;
    case EACCES: case EPERM: kind = "permission_denied"; break;
    case EEXIST: kind = "already_exists"; break;
    case ENOTDIR: kind = "not_a_directory"; break;
    case EISDIR: kind = "is_a_directory"; break;
    case ENOTEMPTY: kind = "not_empty"; break;
    case EINVAL: kind = "invalid_input"; break;
    case ETIMEDOUT: kind = "timed_out"; break;
    case ECONNREFUSED: kind = "connection_refused"; break;
    case EPIPE: case ECONNRESET: case ECONNABORTED: kind = "connection_closed"; break;
    case EADDRINUSE: kind = "address_in_use"; break;
    default: break;
    }
    return error_value(kind, "%s", strerror(code));
}

/* ------------------------------------------------------------------ */
/* Paths                                                               */
/* ------------------------------------------------------------------ */

/* A NUL-terminated copy of a path that lives until the next few calls. */
static const char *cpath(const Str *s) {
    static char *slots[4];
    static int next;
    next = (next + 1) & 3;
    free(slots[next]);
    slots[next] = str_cstr(s);
    if (memchr(s->data, 0, (size_t)SLEN(s))) slots[next][0] = 0; /* such a file cannot exist */
    return slots[next];
}

#ifdef _WIN32
static wchar_t *wpath(const Str *s) {
    static wchar_t *slots[4];
    static int next;
    const char *p = cpath(s);
    int n = MultiByteToWideChar(CP_UTF8, 0, p, -1, NULL, 0);
    next = (next + 1) & 3;
    free(slots[next]);
    slots[next] = xmalloc((size_t)n * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, p, -1, slots[next], n);
    return slots[next];
}

static Str *from_wide(const wchar_t *w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *p;
    Str *s = str_alloc(n - 1, &p);
    char *tmp = xmalloc((size_t)n);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, tmp, n, NULL, NULL);
    memcpy(p, tmp, (size_t)n - 1);
    free(tmp);
    return s;
}

static Value windows_error(void) {
    DWORD e = GetLastError();
    int code = e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? ENOENT : e == ERROR_ACCESS_DENIED ? EACCES
               : e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS ? EEXIST : e == ERROR_DIR_NOT_EMPTY ? ENOTEMPTY : 0;
    if (code) return os_error(code);
    return error_value("other", "Windows error %lu", (unsigned long)e);
}
#endif

/* ------------------------------------------------------------------ */
/* Files                                                               */
/* ------------------------------------------------------------------ */

typedef struct Child {
    int64_t pid;
    int64_t poll_fd; /* becomes readable when the process ends, or -1 */
    bool done;
    int status;
} Child;

void net_close(Handle *h);

void handle_close(Handle *h) {
    switch (h->h.aux) {
    case HANDLE_FILE:
        if (h->fd > 2) close((int)h->fd);
        break;
    case HANDLE_SOCKET: case HANDLE_TLS: case HANDLE_TLS_CONTEXT: net_close(h); break;
    case HANDLE_PROCESS: {
        Child *c = h->ptr;
#ifdef _WIN32
        CloseHandle((HANDLE)(intptr_t)c->pid);
#else
        if (c->poll_fd >= 0) close((int)c->poll_fd);
        if (!c->done) waitpid((pid_t)c->pid, &c->status, WNOHANG);
#endif
        free(c);
        break;
    }
    default: break;
    }
    h->h.aux = HANDLE_CLOSED;
    h->ptr = NULL;
}

/* io.open(path, mode) with the modes of C: "r", "w", "a", "x", and "+" */
N(io_open) {
    UNUSED;
    const char *mode = cpath(args[1].s);
    int flags;
    bool plus = strchr(mode, '+') != NULL;
    switch (mode[0]) {
    case 'r': flags = plus ? O_RDWR : O_RDONLY; break;
    case 'w': flags = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC; break;
    case 'a': flags = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND; break;
    case 'x': flags = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_EXCL; break;
    default: vm_panic("invalid mode \"%s\" for opening a file", mode);
    }
#ifdef _WIN32
    int fd = _wopen(wpath(args[0].s), flags | O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
#else
    int fd = open(cpath(args[0].s), flags | O_CLOEXEC, 0666);
#endif
    if (fd < 0) RETURN(os_error(errno));
#ifndef _WIN32
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {
        close(fd);
        RETURN(os_error(EISDIR));
    }
#endif
    RETURN(v_ok(v_obj(handle_new(HANDLE_FILE, fd, NULL))));
}

static Value closed_error(void) { return error_value("closed", "the file is closed"); }

/* Must the task wait before it can use a descriptor? True for empty pipes, and
 * on other systems than Windows also for terminals. */
bool must_wait(int fd, int events) {
#ifdef _WIN32
    DWORD available;
    if (!(events & WAIT_READ)) return false;
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (GetFileType(h) != FILE_TYPE_PIPE || !PeekNamedPipe(h, NULL, 0, NULL, &available, NULL)) return false;
    if (available) return false;
    task_wait(-1, 0, mono_now() + 2000000);
    return true;
#else
    struct pollfd p = {fd, events & WAIT_READ ? POLLIN : POLLOUT, 0};
    if (poll(&p, 1, 0) != 0) return false;
    task_wait(fd, events, -1);
    return true;
#endif
}

/* io.read(h, n) -> Vec(uint8)!E: at most n bytes, none at the end */
N(io_read) {
    UNUSED;
    Handle *h = args[0].handle;
    int64_t n = args[1].i;
    vm.cur->timed_out = false;
    if (h->h.aux != HANDLE_FILE) RETURN(closed_error());
    if (n < 0) n = 0;
    if (n > 1 << 24) n = 1 << 24;
    if (must_wait((int)h->fd, WAIT_READ)) return NR_BLOCK;
    Vec *v = vec_bytes(NULL, n);
    long got;
    do got = (long)read((int)h->fd, v->bytes, (unsigned)n);
    while (got < 0 && errno == EINTR);
    if (got < 0) RETURN(os_error(errno));
    v->len = got;
    RETURN(v_ok(v_obj(v)));
}

/* Text or bytes to be written. */
bool data_bytes(Value v, const char **data, int64_t *len) {
    if (v.tag == T_STR) {
        *data = v.s->data;
        *len = SLEN(v.s);
        return true;
    }
    if (!value_to_bytes(&v)) return false;
    *data = (const char *)v.vec->bytes;
    *len = v.vec->len;
    return true;
}

/* io.write(h, data, from) -> int!E: the number of bytes written, which can be
 * less than there are */
N(io_write) {
    UNUSED;
    Handle *h = args[0].handle;
    const char *data;
    int64_t len, from = args[2].i;
    if (h->h.aux != HANDLE_FILE) RETURN(closed_error());
    if (!data_bytes(args[1], &data, &len)) vm_panic("expected a str or Vec(uint8) but found %.*s", STRARG(type_name_of(args[1])));
    if (from >= len) RETURN(v_ok(v_int(0)));
    if (h->fd == 1 || h->fd == 2) {
        out_write((int)h->fd, data + from, (size_t)(len - from));
        RETURN(v_ok(v_int(len - from)));
    }
    int64_t n = len - from > 1 << 24 ? 1 << 24 : len - from;
    for (;;) {
        long done = (long)write((int)h->fd, data + from, (unsigned)n);
        if (done >= 0) RETURN(v_ok(v_int(done)));
        if (errno == EINTR) continue;
        if (errno == EAGAIN) return task_wait(h->fd, WAIT_WRITE, -1);
        RETURN(os_error(errno));
    }
}

/* io.seek(h, offset, whence) with whence 0 = start, 1 = current, 2 = end */
N(io_seek) {
    UNUSED;
    if (args[0].handle->h.aux != HANDLE_FILE) RETURN(closed_error());
#ifdef _WIN32
    int64_t at = _lseeki64((int)args[0].handle->fd, args[1].i, (int)args[2].i);
#else
    int64_t at = lseek((int)args[0].handle->fd, (off_t)args[1].i, (int)args[2].i);
#endif
    if (at < 0) RETURN(os_error(errno));
    RETURN(v_ok(v_int(at)));
}

N(io_sync) {
    UNUSED;
    if (args[0].handle->h.aux != HANDLE_FILE) RETURN(closed_error());
#ifdef _WIN32
    int bad = _commit((int)args[0].handle->fd);
#else
    int bad = fsync((int)args[0].handle->fd);
#endif
    if (bad) RETURN(os_error(errno));
    RETURN(v_ok(v_void()));
}

N(io_close) {
    UNUSED;
    if (args[0].handle->fd == 1) out_flush();
    handle_close(args[0].handle);
    return NR_OK;
}

N(io_is_open) { UNUSED; RETURN(v_bool(args[0].handle->h.aux != HANDLE_CLOSED)); }

/* io.std(fd): the standard streams as handles */
N(io_std) { UNUSED; RETURN(v_obj(handle_new(HANDLE_FILE, args[0].i, NULL))); }

static char *read_path(const Str *path, size_t *len, int *err) {
#ifdef _WIN32
    FILE *f = _wfopen(wpath(path), L"rb");
#else
    FILE *f = fopen(cpath(path), "rb");
#endif
    if (!f) {
        *err = errno;
        return NULL;
    }
    size_t cap = 4096, n = 0;
    if (fseek(f, 0, SEEK_END) == 0) {
        long size = ftell(f);
        if (size > 0) cap = (size_t)size + 1;
        fseek(f, 0, SEEK_SET);
    }
    char *text = xmalloc(cap);
    errno = 0;
    for (;;) {
        size_t got = fread(text + n, 1, cap - n, f);
        n += got;
        if (n < cap) break;
        text = xrealloc(text, cap *= 2);
    }
    bool bad = ferror(f);
    *err = errno ? errno : EIO;
    fclose(f);
    if (bad) {
        free(text);
        return NULL;
    }
    *len = n;
    return text;
}

N(io_read_file) {
    UNUSED;
    size_t n;
    int err;
    char *p = read_path(args[0].s, &n, &err);
    if (!p) RETURN(os_error(err));
    Vec *v = vec_bytes(p, (int64_t)n);
    free(p);
    RETURN(v_ok(v_obj(v)));
}

N(io_read_text) {
    UNUSED;
    size_t n;
    int err;
    char *p = read_path(args[0].s, &n, &err);
    if (!p) RETURN(os_error(err));
    bool ok = n < UINT32_MAX && utf8_valid(p, (int64_t)n);
    Str *s = ok ? str_new(p, (int64_t)n) : NULL;
    free(p);
    if (!ok) RETURN(error_value("invalid_data", "the file is not valid UTF-8 text"));
    RETURN(v_ok(v_str(s)));
}

/* io.write_file(path, data, append) */
N(io_write_file) {
    UNUSED;
    const char *data;
    int64_t len;
    if (!data_bytes(args[1], &data, &len)) vm_panic("expected a str or Vec(uint8) but found %.*s", STRARG(type_name_of(args[1])));
#ifdef _WIN32
    FILE *f = _wfopen(wpath(args[0].s), args[2].i ? L"ab" : L"wb");
#else
    FILE *f = fopen(cpath(args[0].s), args[2].i ? "ab" : "wb");
#endif
    if (!f) RETURN(os_error(errno));
    errno = 0;
    size_t done = fwrite(data, 1, (size_t)len, f);
    int err = errno;
    if (fclose(f) != 0 && !err) err = errno;
    if (done != (size_t)len || err) RETURN(os_error(err ? err : EIO));
    RETURN(v_ok(v_void()));
}

#ifdef _WIN32
/* Links have to be recognized: whoever removes a directory with everything in
 * it must not remove what they point to. */
static bool is_link(const wchar_t *path) {
    WIN32_FIND_DATAW found;
    HANDLE h = FindFirstFileW(path, &found);
    if (h == INVALID_HANDLE_VALUE) return false;
    FindClose(h);
    return (found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
           (found.dwReserved0 == IO_REPARSE_TAG_SYMLINK || found.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT);
}

static bool remove_file(const wchar_t *path) {
    DWORD attributes = GetFileAttributesW(path);
    if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) && is_link(path))
        return RemoveDirectoryW(path);
    return DeleteFileW(path);
}

static bool make_link(const wchar_t *path, const wchar_t *target) {
    /* the target is relative to the directory of the link */
    wchar_t full[4096];
    size_t dir = 0, n = wcslen(target);
    if (target[0] != '/' && target[0] != '\\' && !(target[0] && target[1] == ':'))
        for (size_t i = 0; path[i]; i++)
            if (path[i] == '/' || path[i] == '\\') dir = i + 1;
    if (dir + n >= COUNT_OF(full)) {
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return false;
    }
    memcpy(full, path, dir * sizeof *full);
    memcpy(full + dir, target, (n + 1) * sizeof *full);
    DWORD attributes = GetFileAttributesW(full);
    bool is_dir = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
    /* 2 = also without special rights, if the system allows it */
    if (!CreateSymbolicLinkW(path, target, (is_dir ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0) | 2)) return false;
    if (is_link(path)) return true;
    SetLastError(ERROR_NOT_SUPPORTED); /* Wine only pretends to make links */
    return false;
}
#endif

/* io.stat(path, follow) -> (kind, size, modified, mode)!E */
N(io_stat) {
    UNUSED;
#ifdef _WIN32
    struct _stat64 st;
    if (_wstat64(wpath(args[0].s), &st) != 0) RETURN(os_error(errno));
    const char *kind = !args[1].i && is_link(wpath(args[0].s))  ? "symlink"
                       : (st.st_mode & _S_IFMT) == _S_IFDIR ? "dir" : (st.st_mode & _S_IFMT) == _S_IFREG ? "file" : "other";
    double modified = (double)st.st_mtime;
#else
    struct stat st;
    const char *path = cpath(args[0].s);
    if ((args[1].i ? stat(path, &st) : lstat(path, &st)) != 0) RETURN(os_error(errno));
    const char *kind = S_ISDIR(st.st_mode) ? "dir" : S_ISREG(st.st_mode) ? "file" : S_ISLNK(st.st_mode) ? "symlink" : "other";
#if defined(__APPLE__)
    double modified = (double)st.st_mtimespec.tv_sec + (double)st.st_mtimespec.tv_nsec / 1e9;
#else
    double modified = (double)st.st_mtim.tv_sec + (double)st.st_mtim.tv_nsec / 1e9;
#endif
#endif
    Value parts[4] = {v_str(str_intern_c(kind)), v_int((int64_t)st.st_size), v_float(modified), v_int((int64_t)(st.st_mode & 07777))};
    RETURN(v_ok(tuple_of(4, parts)));
}

/* io.list_dir(path) -> Vec(str)!E: names in no particular order */
N(io_list_dir) {
    UNUSED;
    Vec *out = vec_new(16);
#ifdef _WIN32
    WIN32_FIND_DATAW entry;
    Str *pattern = str_printf("%.*s\\*", STRARG(args[0].s));
    HANDLE h = FindFirstFileW(wpath(pattern), &entry);
    if (h == INVALID_HANDLE_VALUE) RETURN(windows_error());
    do {
        if (wcscmp(entry.cFileName, L".") != 0 && wcscmp(entry.cFileName, L"..") != 0) vec_push(out, v_str(from_wide(entry.cFileName)));
    } while (FindNextFileW(h, &entry));
    FindClose(h);
#else
    DIR *d = opendir(cpath(args[0].s));
    if (!d) RETURN(os_error(errno));
    for (struct dirent *e; (e = readdir(d));)
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0)
            vec_push(out, v_str(str_lossy(e->d_name, (int64_t)strlen(e->d_name))));
    closedir(d);
#endif
    RETURN(v_ok(v_obj(out)));
}

#ifdef _WIN32
#define CHECKED(windows, posix)                                                                       \
    UNUSED;                                                                                           \
    if (!(windows)) RETURN(windows_error());                                                          \
    RETURN(v_ok(v_void()))
#else
#define CHECKED(windows, posix)                                                                       \
    UNUSED;                                                                                           \
    if ((posix) != 0) RETURN(os_error(errno));                                                        \
    RETURN(v_ok(v_void()))
#endif

N(io_make_dir) { CHECKED(CreateDirectoryW(wpath(args[0].s), NULL), mkdir(cpath(args[0].s), 0777)); }
N(io_remove_file) { CHECKED(remove_file(wpath(args[0].s)), unlink(cpath(args[0].s))); }
N(io_remove_dir) { CHECKED(RemoveDirectoryW(wpath(args[0].s)), rmdir(cpath(args[0].s))); }
N(io_rename) {
    CHECKED(MoveFileExW(wpath(args[0].s), wpath(args[1].s), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED),
            rename(cpath(args[0].s), cpath(args[1].s)));
}
N(io_symlink) { CHECKED(make_link(wpath(args[1].s), wpath(args[0].s)), symlink(cpath(args[0].s), cpath(args[1].s))); }
N(io_chmod) { CHECKED(true, chmod(cpath(args[0].s), (mode_t)args[1].i)); }

N(io_read_link) {
    UNUSED;
#ifdef _WIN32
    RETURN(error_value("unsupported", "reading symbolic links is not supported on Windows"));
#else
    char buf[4096];
    ssize_t n = readlink(cpath(args[0].s), buf, sizeof buf);
    if (n < 0) RETURN(os_error(errno));
    RETURN(v_ok(v_str(str_lossy(buf, n))));
#endif
}

/* io.real_path(path): absolute, without symbolic links */
N(io_real_path) {
    UNUSED;
#ifdef _WIN32
    wchar_t buf[4096], *start = buf;
    HANDLE h = CreateFileW(wpath(args[0].s), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) RETURN(windows_error());
    DWORD n = GetFinalPathNameByHandleW(h, buf, COUNT_OF(buf), FILE_NAME_NORMALIZED);
    CloseHandle(h);
    if (n == 0 || n >= COUNT_OF(buf)) {
        if (!GetFullPathNameW(wpath(args[0].s), COUNT_OF(buf), buf, NULL)) RETURN(windows_error());
    } else if (wcsncmp(buf, L"\\\\?\\UNC\\", 8) == 0) {
        start = buf + 6; /* \\?\UNC\server\share is \\server\share */
        start[0] = '\\';
    } else if (wcsncmp(buf, L"\\\\?\\", 4) == 0) {
        start = buf + 4;
    }
    Str *s = from_wide(start);
    char *p = str_cstr(s);
    for (char *c = p; *c; c++)
        if (*c == '\\') *c = '/';
#else
    char *p = realpath(cpath(args[0].s), NULL);
    if (!p) RETURN(os_error(errno));
#endif
    Str *out = str_c(p);
    free(p);
    RETURN(v_ok(v_str(out)));
}

N(io_temp_dir) {
    UNUSED;
#ifdef _WIN32
    wchar_t buf[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH + 1, buf);
    if (n > 1 && buf[n - 1] == '\\') buf[n - 1] = 0;
    char *p = str_cstr(from_wide(buf));
    for (char *c = p; *c; c++)
        if (*c == '\\') *c = '/';
    Str *s = str_c(p);
    free(p);
    RETURN(v_str(s));
#else
    const char *dir = getenv("TMPDIR");
    RETURN(v_str(str_c(dir && *dir ? dir : "/tmp")));
#endif
}

/* ------------------------------------------------------------------ */
/* Processes                                                           */
/* ------------------------------------------------------------------ */

N(process_args) { UNUSED; RETURN(vm.argv.tag == T_VEC ? vm.argv : v_obj(vec_new(0))); }

N(process_exit) {
    UNUSED;
    vm_exit((int)args[0].i);
}

N(process_env) {
    UNUSED;
#ifdef _WIN32
    const wchar_t *v = _wgetenv(wpath(args[0].s));
    RETURN(v ? v_some(v_str(from_wide(v))) : v_none());
#else
    const char *v = getenv(cpath(args[0].s));
    RETURN(v ? v_some(v_str(str_lossy(v, (int64_t)strlen(v)))) : v_none());
#endif
}

/* process.set_env(name, value): removes the variable when the value is none */
N(process_set_env) {
    UNUSED;
    Str *value = args[1].tag == T_NONE ? NULL : v_unwrap(args[1]).s;
#ifdef _WIN32
    _wputenv_s(wpath(args[0].s), value ? wpath(value) : L"");
#else
    if (value) setenv(cpath(args[0].s), cpath(value), 1);
    else unsetenv(cpath(args[0].s));
#endif
    return NR_OK;
}

N(process_env_all) {
    UNUSED;
    Vec *out = vec_new(32);
#ifdef _WIN32
    char **list = _environ;
#else
    char **list = environ;
#endif
    for (char **e = list; e && *e; e++) {
        const char *eq = strchr(*e + 1, '=');
        if (!eq) continue;
        Value pair[2] = {v_str(str_lossy(*e, eq - *e)), v_str(str_lossy(eq + 1, (int64_t)strlen(eq + 1)))};
        vec_push(out, tuple_of(2, pair));
    }
    RETURN(v_obj(out));
}

N(process_cwd) {
    UNUSED;
    char *p = getcwd(NULL, 0);
    if (!p) RETURN(v_str(str_intern_c(".")));
    for (char *c = p; *c; c++)
        if (*c == '\\') *c = '/';
    Str *s = str_c(p);
    free(p);
    RETURN(v_str(s));
}

N(process_chdir) { CHECKED(SetCurrentDirectoryW(wpath(args[0].s)), chdir(cpath(args[0].s))); }
N(process_pid) { UNUSED; RETURN(v_int((int64_t)getpid())); }

N(process_platform) {
    UNUSED;
#if defined(_WIN32)
    RETURN(v_str(str_intern_c("windows")));
#elif defined(__APPLE__)
    RETURN(v_str(str_intern_c("macos")));
#elif defined(__linux__)
    RETURN(v_str(str_intern_c("linux")));
#else
    RETURN(v_str(str_intern_c("unix")));
#endif
}

/* process.cpu_count() -> int */
N(process_cpu_count) {
    UNUSED;
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    long n = (long)info.dwNumberOfProcessors;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
#endif
    RETURN(v_int(n > 0 ? n : 1));
}

N(process_arch) {
    UNUSED;
#if defined(__x86_64__) || defined(_M_X64)
    RETURN(v_str(str_intern_c("x86_64")));
#elif defined(__aarch64__) || defined(_M_ARM64)
    RETURN(v_str(str_intern_c("aarch64")));
#else
    RETURN(v_str(str_intern_c("unknown")));
#endif
}

enum { STREAM_INHERIT, STREAM_PIPE, STREAM_NULL, STREAM_STDOUT };

/* process.start(argv, dir, env, stdin, stdout, stderr) -> (process, stdin,
 * stdout, stderr)!E, where the streams are handles, or none if not piped */
#ifdef _WIN32
static void quote_arg(SB *b, const Str *s) { /* the rules of CommandLineToArgvW */
    bool plain = SLEN(s) > 0;
    for (int64_t i = 0; i < SLEN(s); i++) plain &= s->data[i] != ' ' && s->data[i] != '\t' && s->data[i] != '"';
    if (plain) {
        sb_putstr(b, s);
        return;
    }
    sb_putc(b, '"');
    int slashes = 0;
    for (int64_t i = 0; i < SLEN(s); i++) {
        char c = s->data[i];
        if (c == '"')
            for (int j = 0; j <= slashes; j++) sb_putc(b, '\\');
        slashes = c == '\\' ? slashes + 1 : 0;
        sb_putc(b, c);
    }
    for (int j = 0; j < slashes; j++) sb_putc(b, '\\');
    sb_putc(b, '"');
}

N(process_start) {
    UNUSED;
    Vec *argv = args[0].vec;
    if (argv->len == 0) vm_panic("a command needs at least the name of a program");
    SB line = {0};
    for (int64_t i = 0; i < argv->len; i++) {
        if (i) sb_putc(&line, ' ');
        quote_arg(&line, value_to_str(vec_get(argv, i)));
    }
    Str *command = sb_finish(&line);
    HANDLE ends[3], ours[3] = {NULL, NULL, NULL};
    SECURITY_ATTRIBUTES inherit = {sizeof inherit, NULL, TRUE};
    out_flush();
    for (int i = 0; i < 3; i++) {
        int mode = (int)args[3 + i].i;
        ends[i] = GetStdHandle(i == 0 ? STD_INPUT_HANDLE : i == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
        if (mode == STREAM_PIPE) {
            HANDLE r, w;
            if (!CreatePipe(&r, &w, &inherit, 1 << 16)) RETURN(windows_error());
            ends[i] = i == 0 ? r : w;
            ours[i] = i == 0 ? w : r;
            SetHandleInformation(ours[i], HANDLE_FLAG_INHERIT, 0);
        } else if (mode == STREAM_NULL) {
            ends[i] = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, NULL);
        } else if (mode == STREAM_STDOUT) {
            ends[i] = ends[1];
        }
    }
    wchar_t *env = NULL;
    if (args[2].tag != T_NONE) {
        Map *m = v_unwrap(args[2]).map;
        SB b = {0};
        for (MapEntry *e = m->ent; e < m->ent + m->nent; e++) {
            if (e->key.tag == T_UNSET) continue;
            sb_printf(&b, "%.*s=%.*s", STRARG(value_to_str(e->key)), STRARG(value_to_str(e->val)));
            sb_putc(&b, 0);
        }
        sb_putc(&b, 0);
        int n = MultiByteToWideChar(CP_UTF8, 0, b.data, (int)b.len, NULL, 0);
        env = xmalloc((size_t)(n + 1) * sizeof(wchar_t));
        MultiByteToWideChar(CP_UTF8, 0, b.data, (int)b.len, env, n);
        env[n] = 0;
        sb_free(&b);
    }
    STARTUPINFOW si = {.cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES, .hStdInput = ends[0], .hStdOutput = ends[1], .hStdError = ends[2]};
    PROCESS_INFORMATION pi;
    BOOL ok = CreateProcessW(NULL, wpath(command), NULL, NULL, TRUE, CREATE_UNICODE_ENVIRONMENT, env,
                             args[1].tag == T_NONE ? NULL : wpath(v_unwrap(args[1]).s), &si, &pi);
    Value failure = ok ? v_void() : windows_error();
    free(env);
    for (int i = 0; i < 3; i++)
        if (args[3 + i].i == STREAM_PIPE || args[3 + i].i == STREAM_NULL) CloseHandle(ends[i]);
    if (!ok) {
        for (int i = 0; i < 3; i++)
            if (ours[i]) CloseHandle(ours[i]);
        RETURN(failure);
    }
    CloseHandle(pi.hThread);
    Child *c = xcalloc(1, sizeof *c);
    c->pid = (int64_t)(intptr_t)pi.hProcess;
    c->poll_fd = -1;
    Value parts[4] = {v_obj(handle_new(HANDLE_PROCESS, (int64_t)pi.dwProcessId, c)), v_none(), v_none(), v_none()};
    for (int i = 0; i < 3; i++)
        if (ours[i]) parts[1 + i] = v_some(v_obj(handle_new(HANDLE_FILE, _open_osfhandle((intptr_t)ours[i], O_BINARY), NULL)));
    RETURN(v_ok(tuple_of(4, parts)));
}
#else
static void set_flags(int fd, bool nonblocking) {
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (nonblocking) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

N(process_start) {
    UNUSED;
    Vec *list = args[0].vec;
    if (list->len == 0) vm_panic("a command needs at least the name of a program");
    char **argv = xcalloc((size_t)list->len + 1, sizeof(char *)), **env = NULL;
    for (int64_t i = 0; i < list->len; i++) argv[i] = str_cstr(value_to_str(vec_get(list, i)));
    int nenv = 0;
    if (args[2].tag != T_NONE) {
        Map *m = v_unwrap(args[2]).map;
        env = xcalloc((size_t)m->count + 1, sizeof(char *));
        for (MapEntry *e = m->ent; e < m->ent + m->nent; e++)
            if (e->key.tag != T_UNSET) env[nenv++] = str_cstr(str_printf("%.*s=%.*s", STRARG(value_to_str(e->key)), STRARG(value_to_str(e->val))));
    }
    const char *dir = args[1].tag == T_NONE ? NULL : cpath(v_unwrap(args[1]).s);
    int pipes[3][2] = {{-1, -1}, {-1, -1}, {-1, -1}}, report[2], err = 0;
    out_flush();
    for (int i = 0; i < 3; i++) {
        if (args[3 + i].i != STREAM_PIPE) continue;
        if (pipe(pipes[i]) != 0) err = errno;
        else set_flags(pipes[i][i == 0], i == 0); /* our end */
    }
    if (pipe(report) != 0) err = errno;
    pid_t pid = err ? -1 : fork();
    if (pid == 0) {
        for (int i = 0; i < 3; i++) {
            int mode = (int)args[3 + i].i, fd = -1;
            if (mode == STREAM_PIPE) fd = pipes[i][i != 0];
            else if (mode == STREAM_NULL) fd = open("/dev/null", O_RDWR);
            else if (mode == STREAM_STDOUT) fd = 1;
            if (fd >= 0 && fd != i) dup2(fd, i);
        }
        for (int i = 0; i < 3; i++)
            if (pipes[i][i != 0] > 2) close(pipes[i][i != 0]);
        close(report[0]);
        fcntl(report[1], F_SETFD, FD_CLOEXEC);
        signal(SIGPIPE, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        if (!dir || chdir(dir) == 0) {
            if (env) environ = env;
            execvp(argv[0], argv);
        }
        int code = errno;
        if (write(report[1], &code, sizeof code) < 0) {}
        _exit(127);
    }
    if (pid < 0 && !err) err = errno;
    for (int64_t i = 0; argv[i]; i++) free(argv[i]);
    free(argv);
    for (int i = 0; i < nenv; i++) free(env[i]);
    free(env);
    for (int i = 0; i < 3; i++)
        if (pipes[i][i != 0] >= 0) close(pipes[i][i != 0]);
    if (pid > 0) { /* the report pipe closes when exec succeeds */
        int code;
        close(report[1]);
        ssize_t n;
        do n = read(report[0], &code, sizeof code);
        while (n < 0 && errno == EINTR);
        close(report[0]);
        if (n == (ssize_t)sizeof code) {
            err = code;
            waitpid(pid, NULL, 0);
        }
    }
    if (err) {
        for (int i = 0; i < 3; i++)
            if (pipes[i][i == 0] >= 0) close(pipes[i][i == 0]);
        RETURN(os_error(err));
    }
    Child *c = xcalloc(1, sizeof *c);
    c->pid = pid;
    c->poll_fd = -1;
#if defined(__linux__) && defined(SYS_pidfd_open)
    c->poll_fd = syscall(SYS_pidfd_open, pid, 0);
    if (c->poll_fd >= 0) fcntl((int)c->poll_fd, F_SETFD, FD_CLOEXEC);
#endif
    Value parts[4] = {v_obj(handle_new(HANDLE_PROCESS, pid, c)), v_none(), v_none(), v_none()};
    for (int i = 0; i < 3; i++)
        if (pipes[i][i == 0] >= 0) parts[1 + i] = v_some(v_obj(handle_new(HANDLE_FILE, pipes[i][i == 0], NULL)));
    RETURN(v_ok(tuple_of(4, parts)));
}
#endif

/* process.wait(h) -> int: the exit status, or 128 + the signal that ended it.
 * With `block` false, returns -1 while the process is running. */
N(process_wait) {
    UNUSED;
    Child *c = args[0].handle->ptr;
    if (args[0].handle->h.aux != HANDLE_PROCESS) vm_panic("the process handle is closed");
    vm.cur->timed_out = false;
    if (!c->done) {
#ifdef _WIN32
        DWORD code;
        if (WaitForSingleObject((HANDLE)(intptr_t)c->pid, 0) == WAIT_OBJECT_0) {
            GetExitCodeProcess((HANDLE)(intptr_t)c->pid, &code);
            c->done = true;
            c->status = (int)code;
        }
#else
        int status;
        pid_t got;
        do got = waitpid((pid_t)c->pid, &status, WNOHANG);
        while (got < 0 && errno == EINTR);
        if (got != 0) {
            c->done = true;
            c->status = got < 0 ? -1 : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
        }
#endif
        if (!c->done) {
            if (!args[1].i) RETURN(v_int(-1));
            if (c->poll_fd >= 0) return task_wait(c->poll_fd, WAIT_READ, -1);
            return task_wait(-1, 0, mono_now() + 2000000);
        }
    }
    RETURN(v_int(c->status));
}

N(process_kill) {
    UNUSED;
    Child *c = args[0].handle->ptr;
    if (args[0].handle->h.aux != HANDLE_PROCESS || c->done) return NR_OK;
#ifdef _WIN32
    TerminateProcess((HANDLE)(intptr_t)c->pid, 1);
#else
    kill((pid_t)c->pid, (int)args[1].i);
#endif
    return NR_OK;
}

N(process_handle_pid) { UNUSED; RETURN(v_int(args[0].handle->fd)); }

/* ------------------------------------------------------------------ */
/* Time and randomness                                                 */
/* ------------------------------------------------------------------ */

/* Nanoseconds since 1970. */
N(time_unix_nanos) {
    UNUSED;
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    int64_t ticks = (int64_t)ft.dwHighDateTime << 32 | ft.dwLowDateTime;
    RETURN(v_int((ticks - 116444736000000000) * 100));
#else
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    RETURN(v_int((int64_t)t.tv_sec * 1000000000 + t.tv_nsec));
#endif
}

N(time_monotonic_nanos) { UNUSED; RETURN(v_int(mono_now())); }

/* The difference of local time to UTC at a point in time, in seconds. */
N(time_local_offset) {
    UNUSED;
    time_t t = (time_t)args[0].i;
#ifdef _WIN32
    struct tm local, utc;
    if (localtime_s(&local, &t) || gmtime_s(&utc, &t)) RETURN(v_int(0));
    int days = local.tm_year != utc.tm_year ? (local.tm_year > utc.tm_year ? 1 : -1) : local.tm_yday - utc.tm_yday;
    RETURN(v_int(((days * 24 + local.tm_hour - utc.tm_hour) * 60 + local.tm_min - utc.tm_min) * 60));
#else
    struct tm local;
    if (!localtime_r(&t, &local)) RETURN(v_int(0));
    RETURN(v_int(local.tm_gmtoff));
#endif
}

/* The processor time used by the program, in nanoseconds. */
N(time_cpu_nanos) { UNUSED; RETURN(v_int((int64_t)((double)clock() * (1e9 / CLOCKS_PER_SEC)))); }

bool random_fill(void *out, size_t n) {
#ifdef _WIN32
    HCRYPTPROV p;
    if (!CryptAcquireContextA(&p, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) return false;
    bool ok = CryptGenRandom(p, (DWORD)n, out);
    CryptReleaseContext(p, 0);
    return ok;
#else
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char *p = out;
    while (n > 0) {
        ssize_t got = read(fd, p, n);
        if (got <= 0) {
            if (got < 0 && errno == EINTR) continue;
            break;
        }
        p += got;
        n -= (size_t)got;
    }
    close(fd);
    return n == 0;
#endif
}

/* Unpredictable bytes from the operating system. */
N(random_os_bytes) {
    UNUSED;
    if (args[0].i < 0) vm_panic("the number of bytes cannot be negative");
    Vec *v = vec_bytes(NULL, args[0].i);
    if (args[0].i && !random_fill(v->bytes, (size_t)args[0].i)) vm_panic("the operating system provides no random numbers");
    RETURN(v_obj(v));
}

/* ------------------------------------------------------------------ */
/* Hash functions                                                      */
/* ------------------------------------------------------------------ */

#define ROL(x, n) ((x) << (n) | (x) >> (32 - (n)))
#define ROR(x, n) ((x) >> (n) | (x) << (32 - (n)))
#define ROR64(x, n) ((x) >> (n) | (x) << (64 - (n)))

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static void sha256_block(uint32_t *h, const uint8_t *p) {
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
        0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
        0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
        0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
        0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
        0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t w[64], s[8];
    for (int i = 0; i < 16; i++) w[i] = be32(p + 4 * i);
    for (int i = 16; i < 64; i++) {
        uint32_t a = w[i - 15], b = w[i - 2];
        w[i] = w[i - 16] + (ROR(a, 7) ^ ROR(a, 18) ^ a >> 3) + w[i - 7] + (ROR(b, 17) ^ ROR(b, 19) ^ b >> 10);
    }
    memcpy(s, h, sizeof s);
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = s[7] + (ROR(s[4], 6) ^ ROR(s[4], 11) ^ ROR(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + k[i] + w[i];
        uint32_t t2 = (ROR(s[0], 2) ^ ROR(s[0], 13) ^ ROR(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
        memmove(s + 1, s, 7 * sizeof *s);
        s[4] += t1;
        s[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) h[i] += s[i];
}

static void sha1_block(uint32_t *h, const uint8_t *p) {
    uint32_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 16; i++) w[i] = be32(p + 4 * i);
    for (int i = 16; i < 80; i++) w[i] = ROL(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    for (int i = 0; i < 80; i++) {
        uint32_t f = i < 20 ? (b & c) | (~b & d) : i < 40 ? b ^ c ^ d : i < 60 ? (b & c) | (b & d) | (c & d) : b ^ c ^ d;
        uint32_t k = i < 20 ? 0x5A827999 : i < 40 ? 0x6ED9EBA1 : i < 60 ? 0x8F1BBCDC : 0xCA62C1D6;
        uint32_t t = ROL(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = ROL(b, 30);
        b = a;
        a = t;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
}

static void md5_block(uint32_t *h, const uint8_t *p) {
    static const uint8_t shift[16] = {7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21};
    static uint32_t k[64];
    if (!k[0])
        for (int i = 0; i < 64; i++) k[i] = (uint32_t)(int64_t)floor(fabs(sin(i + 1)) * 4294967296.0);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    for (int i = 0; i < 64; i++) {
        uint32_t f = i < 16 ? (b & c) | (~b & d) : i < 32 ? (d & b) | (~d & c) : i < 48 ? b ^ c ^ d : c ^ (b | ~d);
        int g = i < 16 ? i : i < 32 ? (5 * i + 1) % 16 : i < 48 ? (3 * i + 5) % 16 : 7 * i % 16;
        const uint8_t *q = p + 4 * g;
        f += a + k[i] + (q[0] | (uint32_t)q[1] << 8 | (uint32_t)q[2] << 16 | (uint32_t)q[3] << 24);
        a = d;
        d = c;
        c = b;
        b += ROL(f, shift[i / 16 * 4 + i % 4]);
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
}

static uint64_t sha512_k[80], sha512_start[8];

/* The constants of SHA-512 are the fractional parts of the cube roots and
 * square roots of the first primes, computed here with integer arithmetic. */
static uint64_t root_fraction(uint64_t prime, bool cube) {
    /* find x with x^2 = prime * 2^128 or x^3 = prime * 2^192, bit by bit */
    uint32_t x[4] = {0};
    for (int bit = 67; bit >= 0; bit--) {
        x[bit / 32] |= 1u << bit % 32;
        uint32_t product[12] = {1};
        int factors = cube ? 3 : 2;
        for (int f = 0; f < factors; f++) {
            uint32_t next[12] = {0};
            for (int i = 0; i < 9; i++) {
                uint64_t carry = 0;
                for (int j = 0; j < 3 || carry; j++) {
                    if (i + j >= 12) break;
                    uint64_t t = (uint64_t)product[i] * (j < 3 ? x[j] : 0) + next[i + j] + carry;
                    next[i + j] = (uint32_t)t;
                    carry = t >> 32;
                }
            }
            memcpy(product, next, sizeof product);
        }
        uint32_t target[12] = {0};
        target[cube ? 6 : 4] = (uint32_t)prime;
        int c = 0;
        for (int i = 11; i >= 0 && !c; i--) c = product[i] > target[i] ? 1 : product[i] < target[i] ? -1 : 0;
        if (c > 0) x[bit / 32] &= ~(1u << bit % 32);
    }
    return (uint64_t)x[1] << 32 | x[0];
}

static void sha512_init(void) {
    int n = 0;
    for (uint64_t p = 2; n < 80; p++) {
        bool prime = true;
        for (uint64_t d = 2; d * d <= p; d++) prime &= p % d != 0;
        if (!prime) continue;
        if (n < 8) sha512_start[n] = root_fraction(p, false);
        sha512_k[n++] = root_fraction(p, true);
    }
}

static void sha512_block(uint64_t *h, const uint8_t *p) {
    uint64_t w[80], s[8];
    for (int i = 0; i < 16; i++) w[i] = (uint64_t)be32(p + 8 * i) << 32 | be32(p + 8 * i + 4);
    for (int i = 16; i < 80; i++) {
        uint64_t a = w[i - 15], b = w[i - 2];
        w[i] = w[i - 16] + (ROR64(a, 1) ^ ROR64(a, 8) ^ a >> 7) + w[i - 7] + (ROR64(b, 19) ^ ROR64(b, 61) ^ b >> 6);
    }
    memcpy(s, h, sizeof s);
    for (int i = 0; i < 80; i++) {
        uint64_t t1 = s[7] + (ROR64(s[4], 14) ^ ROR64(s[4], 18) ^ ROR64(s[4], 41)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + sha512_k[i] + w[i];
        uint64_t t2 = (ROR64(s[0], 28) ^ ROR64(s[0], 34) ^ ROR64(s[0], 39)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
        memmove(s + 1, s, 7 * sizeof *s);
        s[4] += t1;
        s[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) h[i] += s[i];
}

/* crypto.digest(algorithm, data) -> Vec(uint8) */
N(crypto_digest) {
    UNUSED;
    const char *data;
    int64_t len;
    Str *name = args[0].s;
    if (!data_bytes(args[1], &data, &len)) vm_panic("expected a str or Vec(uint8) but found %.*s", STRARG(type_name_of(args[1])));
    bool md5 = str_is(name, "md5"), sha1 = str_is(name, "sha1"), big = str_is(name, "sha512");
    if (!md5 && !sha1 && !big && !str_is(name, "sha256")) vm_panic("unknown hash function `%.*s`", STRARG(name));
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    static const uint32_t old_start[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    uint64_t h64[8];
    if (md5 || sha1) memcpy(h, old_start, sizeof old_start);
    if (big && !sha512_k[0]) sha512_init();
    memcpy(h64, sha512_start, sizeof h64);
    const uint8_t *p = (const uint8_t *)data;
    int block = big ? 128 : 64;
    uint8_t tail[256] = {0};
    int64_t full = len / block, rest = len % block;
    if (rest) memcpy(tail, p + full * block, (size_t)rest);
    tail[rest] = 0x80;
    int tail_blocks = rest + 1 + (big ? 16 : 8) > block ? 2 : 1;
    uint64_t bits = (uint64_t)len * 8;
    for (int i = 0; i < 8; i++) {
        int at = tail_blocks * block - 1 - i;
        if (md5) at = tail_blocks * block - 8 + i;
        tail[at] = (uint8_t)(bits >> (8 * i));
    }
    for (int64_t i = 0; i < full + tail_blocks; i++) {
        const uint8_t *b = i < full ? p + i * block : tail + (i - full) * block;
        if (big) sha512_block(h64, b);
        else if (md5) md5_block(h, b);
        else if (sha1) sha1_block(h, b);
        else sha256_block(h, b);
    }
    int size = md5 ? 16 : sha1 ? 20 : big ? 64 : 32;
    uint8_t out[64];
    for (int i = 0; i < size; i++) {
        if (big) out[i] = (uint8_t)(h64[i / 8] >> (56 - 8 * (i % 8)));
        else if (md5) out[i] = (uint8_t)(h[i / 4] >> (8 * (i % 4)));
        else out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
    }
    RETURN(v_obj(vec_bytes(out, size)));
}

/* crypto.to_base64(data, alphabet, pad) -> str */
N(crypto_to_base64) {
    UNUSED;
    const char *data, *alphabet = args[1].s->data;
    int64_t n;
    if (!data_bytes(args[0], &data, &n)) vm_panic("expected a string or bytes");
    if (SLEN(args[1].s) != 64) vm_panic("the alphabet must have 64 characters");
    const uint8_t *in = (const uint8_t *)data;
    char *out;
    int64_t rest = n % 3, len = n / 3 * 4 + (rest ? args[2].i ? 4 : rest + 1 : 0);
    Str *s = str_alloc(len, &out);
    for (int64_t i = 0; i + 2 < n; i += 3) {
        uint32_t x = (uint32_t)in[i] << 16 | (uint32_t)in[i + 1] << 8 | in[i + 2];
        for (int j = 0; j < 4; j++) *out++ = alphabet[x >> (18 - 6 * j) & 63];
    }
    if (rest) {
        uint32_t x = (uint32_t)in[n - rest] << 16 | (rest == 2 ? (uint32_t)in[n - 1] << 8 : 0);
        for (int j = 0; j <= rest; j++) *out++ = alphabet[x >> (18 - 6 * j) & 63];
        if (args[2].i) for (int64_t j = rest; j < 3; j++) *out++ = '=';
    }
    RETURN(v_str(s));
}

/* crypto.from_base64(text, alphabet) -> Vec(uint8)? */
N(crypto_from_base64) {
    UNUSED;
    Str *text = args[0].s, *alphabet = args[1].s;
    int8_t value[256];
    memset(value, -1, sizeof value);
    if (SLEN(alphabet) != 64) vm_panic("the alphabet must have 64 characters");
    for (int i = 0; i < 64; i++) value[(uint8_t)alphabet->data[i]] = (int8_t)i;
    int64_t n = SLEN(text), count = 0, padding = 0;
    Vec *out = vec_bytes(NULL, n / 4 * 3 + 3);
    uint8_t *p = out->bytes;
    uint32_t bits = 0;
    for (int64_t i = 0; i < n; i++) {
        uint8_t c = (uint8_t)text->data[i];
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
        if (c == '=') {
            padding++;
            continue;
        }
        if (value[c] < 0 || padding) RETURN(v_none());
        bits = bits << 6 | (uint32_t)value[c];
        if (++count % 4 == 0) {
            *p++ = (uint8_t)(bits >> 16);
            *p++ = (uint8_t)(bits >> 8);
            *p++ = (uint8_t)bits;
        }
    }
    int64_t rest = count % 4;
    if (rest == 1 || padding > 2 || (padding && (count + padding) % 4)) RETURN(v_none());
    if (rest == 2) *p++ = (uint8_t)(bits >> 4);
    if (rest == 3) {
        *p++ = (uint8_t)(bits >> 10);
        *p++ = (uint8_t)(bits >> 2);
    }
    out->len = p - out->bytes;
    RETURN(v_some(v_obj(out)));
}

N(crypto_to_hex) {
    UNUSED;
    const char *data;
    char *out;
    int64_t n;
    if (!data_bytes(args[0], &data, &n)) vm_panic("expected a string or bytes");
    Str *s = str_alloc(n * 2, &out);
    for (int64_t i = 0; i < n; i++) {
        *out++ = "0123456789abcdef"[(uint8_t)data[i] >> 4];
        *out++ = "0123456789abcdef"[data[i] & 15];
    }
    RETURN(v_str(s));
}

N(crypto_from_hex) {
    UNUSED;
    Str *text = args[0].s;
    int64_t n = SLEN(text);
    if (n % 2) RETURN(v_none());
    Vec *out = vec_bytes(NULL, n / 2);
    for (int64_t i = 0; i < n; i++) {
        int c = (uint8_t)text->data[i], lower = c | 32;
        int digit = c >= '0' && c <= '9' ? c - '0' : lower >= 'a' && lower <= 'f' ? lower - 'a' + 10 : -1;
        if (digit < 0) RETURN(v_none());
        out->bytes[i / 2] = (uint8_t)(out->bytes[i / 2] << 4 | digit);
    }
    RETURN(v_some(v_obj(out)));
}

/* ------------------------------------------------------------------ */
/* Terminals                                                           */
/* ------------------------------------------------------------------ */

#ifdef _WIN32
static DWORD console_mode;
#else
static struct termios console_mode;
#endif
static bool is_raw;

static void leave_raw_mode(void) {
    if (!is_raw) return;
    is_raw = false;
#ifdef _WIN32
    SetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), console_mode);
#else
    tcsetattr(0, TCSADRAIN, &console_mode);
#endif
}

/* io.raw_mode(on) -> bool: every key arrives at once and is not shown; false
 * if there is no terminal */
N(io_raw_mode) {
    UNUSED;
    static bool registered;
    if (!args[0].i) {
        leave_raw_mode();
        RETURN(v_bool(true));
    }
    if (is_raw) RETURN(v_bool(true));
#ifdef _WIN32
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    if (!GetConsoleMode(in, &console_mode)) RETURN(v_bool(false));
    DWORD mode = console_mode & ~(DWORD)(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT);
    SetConsoleCP(CP_UTF8);
    if (!SetConsoleMode(in, mode | 0x0200 /* ENABLE_VIRTUAL_TERMINAL_INPUT */)) RETURN(v_bool(false));
#else
    if (tcgetattr(0, &console_mode) != 0) RETURN(v_bool(false));
    struct termios raw = console_mode;
    raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO | IEXTEN | ISIG);
    raw.c_iflag &= ~(tcflag_t)(IXON | ICRNL | INLCR);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(0, TCSADRAIN, &raw) != 0) RETURN(v_bool(false));
#endif
    if (!registered) atexit(leave_raw_mode);
    registered = is_raw = true;
    RETURN(v_bool(true));
}

/* io.terminal_size() -> (int, int)?: columns and lines */
N(io_terminal_size) {
    UNUSED;
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (!GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) RETURN(v_none());
    int columns = info.srWindow.Right - info.srWindow.Left + 1, lines = info.srWindow.Bottom - info.srWindow.Top + 1;
#else
    struct winsize size;
    if ((ioctl(1, TIOCGWINSZ, &size) != 0 && ioctl(0, TIOCGWINSZ, &size) != 0) || !size.ws_col) RETURN(v_none());
    int columns = size.ws_col, lines = size.ws_row;
#endif
    Value parts[2] = {v_int(columns), v_int(lines)};
    RETURN(v_some(tuple_of(2, parts)));
}

/* ------------------------------------------------------------------ */
/* The interpreter                                                     */
/* ------------------------------------------------------------------ */

N(runtime_version) { UNUSED; RETURN(v_str(str_intern_c(AXON_VERSION))); }
/* runtime.target() -> str: what this interpreter has been compiled for */
N(runtime_target) {
    UNUSED;
    RETURN(v_str(str_intern_c(AXON_TARGET)));
}

N(runtime_executable) { UNUSED; RETURN(v_str(str_c(vm.exe_path))); }

N(runtime_collect) {
    UNUSED;
    vm.debt = vm.limit + 1;
    vm.budget = 0; /* the collection happens at the next safepoint */
    return NR_OK;
}

/* runtime.memory() -> (bytes alive after the last collection, collections) */
N(runtime_memory) {
    UNUSED;
    Value parts[2] = {v_int(vm.live + vm.debt), v_int(vm.collections)};
    RETURN(tuple_of(2, parts));
}

N(runtime_set_wrapping) {
    UNUSED;
    vm.wrapping = args[0].i;
    return NR_OK;
}

/* runtime.provide(path, text): a file that only exists in memory */
N(runtime_provide) {
    UNUSED;
    char *path = xstrdup(cpath(args[0].s));
    bundle_add(path, args[1].s->data, (size_t)SLEN(args[1].s));
    free(path);
    return NR_OK;
}

N(runtime_set_coverage) {
    UNUSED;
    vm.coverage = args[0].i;
    return NR_OK;
}

/* runtime.coverage(module) -> Vec((line, count)): one entry for each statement */
N(runtime_coverage) {
    UNUSED;
    Module *m = args[0].mod;
    Vec *out = vec_new(m->ncover);
    gc_root(v_obj(out));
    for (int i = 0; i < m->ncover; i++) {
        Value parts[2] = {v_int(m->cover[i][0]), v_int(m->cover[i][1])};
        vec_push(out, tuple_of(2, parts));
    }
    gc_unroot(1);
    RETURN(v_obj(out));
}

/* runtime.path_of(module) -> str */
N(runtime_path_of) {
    UNUSED;
    RETURN(v_str(args[0].mod->path));
}

/* runtime.read_source(path): a file of the distribution, like "lib/json.ax" */
N(runtime_read_source) {
    UNUSED;
    size_t len;
    char *text = stdlib_read(cpath(args[0].s), &len);
    if (!text) RETURN(v_none());
    Str *s = str_lossy(text, (int64_t)len);
    free(text);
    RETURN(v_some(v_str(s)));
}

/* The paths of the files built into the executable. */
N(runtime_sources) {
    UNUSED;
    Vec *out = vec_new(embedded_count);
    for (int i = 0; i < embedded_count; i++) vec_push(out, v_str(str_c(embedded_files[i].path)));
    RETURN(v_obj(out));
}

/* runtime.exec(path, args, hints): runs a program as soon as the current one
 * has returned from its main function */
N(runtime_exec) {
    UNUSED;
    vm.program = args[0].s;
    vm.program_args = args[1];
    return NR_OK;
}

/* runtime.set_hints(path, [start, end, code, ...]): conversions that the type
 * checker found; the compiler applies them when the module is loaded */
N(runtime_set_hints) {
    UNUSED;
    Vec *v = args[1].vec;
    int n = (int)(v->len / 3);
    Hint *h = xcalloc((size_t)n, sizeof(Hint));
    for (int i = 0; i < n; i++)
        h[i] = (Hint){(uint32_t)vec_get(v, 3 * i).i, (uint32_t)vec_get(v, 3 * i + 1).i, (Coerce)vec_get(v, 3 * i + 2).i};
    module_set_hints(cpath(args[0].s), h, n);
    return NR_OK;
}

static Str *render_all(Module *m) {
    SB b = {0};
    for (int i = 0; i < m->diags.n; i++) diag_render(&b, &m->diags.v[i], false);
    for (int i = 0; i < m->nimports; i++)
        if (!m->imports[i]->is_std && m->imports[i]->diags.n && m->imports[i] != m) sb_putstr(&b, render_all(m->imports[i]));
    return sb_finish(&b);
}

/* runtime.load(path) -> Module!str: compiles a file and what it imports */
N(runtime_load) {
    UNUSED;
    char *path = xstrdup(cpath(args[0].s));
    Module *m = module_open(path, str_intern_c("main"));
    if (!m) {
        Value e = v_err(v_str(str_printf("cannot read %s", path)));
        free(path);
        RETURN(e);
    }
    free(path);
    if (!module_compile_all(m)) RETURN(v_err(v_str(render_all(m))));
    RETURN(v_ok(v_obj(m)));
}

/* runtime.start(module): a function that runs the top-level statements */
N(runtime_start) {
    UNUSED;
    Module *m = args[0].mod;
    if (m->started || !m->init) RETURN(v_none());
    m->started = true;
    RETURN(v_some(v_obj(m->init)));
}

N(runtime_imports) {
    UNUSED;
    Module *m = args[0].mod;
    Vec *out = vec_new(m->nimports);
    for (int i = 0; i < m->nimports; i++) vec_push(out, v_obj(m->imports[i]));
    RETURN(v_obj(out));
}

/* runtime.member(module, name) -> any? */
N(runtime_member) {
    UNUSED;
    Value *v = symtab_get(&args[0].mod->names, str_intern_str(args[1].s));
    RETURN(v ? v_some(decl_value(v->decl)) : v_none());
}

/* The value of an attribute's argument, which must be a literal. */
static Value attr_value(const Node *a) {
    if (a->kind == N_NAMED) a = a->a;
    bool neg = a->kind == N_NEG;
    if (neg) a = a->a;
    switch (a->kind) {
    case N_INT: return neg ? v_int(-a->val.i) : a->val;
    case N_FLOAT: return neg ? v_float(-a->val.f) : a->val;
    case N_STR: case N_CHAR: case N_BOOL: return a->val;
    case N_NAME: return v_str(a->name);
    default: return v_none();
    }
}

/* runtime.functions(module) -> Vec((name, function, attributes, line)): the
 * top-level functions; an attribute is a tuple of its name and arguments */
N(runtime_functions) {
    UNUSED;
    Module *m = args[0].mod;
    Vec *out = vec_new(0);
    for (int i = 0; i < m->ast->n; i++) {
        Node *f = m->ast->list[i];
        if (f->kind != N_FN || !f->name) continue;
        Value *v = symtab_get(&m->names, f->name);
        if (!v || v->decl->node != f) continue;
        Vec *attrs = vec_new(f->d ? f->d->n : 0);
        for (int j = 0; f->d && j < f->d->n; j++) {
            Node *a = f->d->list[j];
            Vec *values = vec_new(a->n);
            for (int k = 0; k < a->n; k++) vec_push(values, attr_value(a->list[k]));
            Value pair[2] = {v_str(a->name), v_obj(values)};
            vec_push(attrs, tuple_of(2, pair));
        }
        int line, col;
        source_pos(m->src, f->pos, &line, &col);
        Value parts[4] = {v_str(f->name), decl_value(v->decl), v_obj(attrs), v_int(line)};
        vec_push(out, tuple_of(4, parts));
    }
    RETURN(v_obj(out));
}

N(runtime_disassemble) {
    UNUSED;
    Module *m = args[0].mod;
    SB b = {0};
    for (int i = 0; i < m->nprotos; i++) disassemble(m->protos[i], &b);
    if (m->init) disassemble(m->init->p, &b);
    RETURN(v_str(sb_finish(&b)));
}

/* runtime.session() -> Module: an empty module that grows (the REPL) */
N(runtime_session) {
    UNUSED;
    Module *m = module_from_text(str_intern_c("repl"), "<repl>", "", 0, false);
    module_declare(m);
    RETURN(v_obj(m));
}

/* runtime.extend(session, text) -> (fn() -> any)?!str: compiles more text for
 * a session; the function runs its statements and returns the last value */
N(runtime_extend) {
    UNUSED;
    Closure *code;
    Str *defined;
    if (!session_compile(args[0].mod, args[1].s->data, (size_t)SLEN(args[1].s), &code, &defined)) RETURN(v_err(v_str(render_all(args[0].mod))));
    RETURN(v_ok(code ? v_some(v_obj(code)) : v_none()));
}

/* runtime.guard(f): like catch_panic, but also stops an interruption */
N(runtime_guard) {
    UNUSED;
    vm.pending_fn = args[0];
    vm.pending_nargs = 0;
    vm.pending_flags = FR_CATCH | FR_GUARD;
    return NR_CALL;
}

/* Where the last panic happened. */
N(runtime_last_trace) { UNUSED; RETURN(v_str(vm.panic_trace ? vm.panic_trace : vm.empty)); }

static const NativeDef defs[] = {
    {"io.open", io_open},
    {"io.read", io_read},
    {"io.write", io_write},
    {"io.seek", io_seek},
    {"io.sync", io_sync},
    {"io.close", io_close},
    {"io.is_open", io_is_open},
    {"io.std", io_std},
    {"io.read_file", io_read_file},
    {"io.read_text", io_read_text},
    {"io.write_file", io_write_file},
    {"io.stat", io_stat},
    {"io.list_dir", io_list_dir},
    {"io.make_dir", io_make_dir},
    {"io.remove_file", io_remove_file},
    {"io.remove_dir", io_remove_dir},
    {"io.move_path", io_rename},
    {"io.make_symlink", io_symlink},
    {"io.change_mode", io_chmod},
    {"io.read_link", io_read_link},
    {"io.real_path", io_real_path},
    {"io.system_temp_dir", io_temp_dir},

    {"process.args", process_args},
    {"process.exit", process_exit},
    {"process.env", process_env},
    {"process.set_env", process_set_env},
    {"process.env_all", process_env_all},
    {"process.cwd", process_cwd},
    {"process.change_dir", process_chdir},
    {"process.pid", process_pid},
    {"process.platform", process_platform},
    {"process.arch", process_arch},
    {"process.cpu_count", process_cpu_count},
    {"io.raw_mode", io_raw_mode},
    {"io.terminal_size", io_terminal_size},
    {"process.start_process", process_start},
    {"process.wait_process", process_wait},
    {"process.kill_process", process_kill},
    {"process.process_id", process_handle_pid},

    {"time.unix_nanos", time_unix_nanos},
    {"time.monotonic_nanos", time_monotonic_nanos},
    {"time.cpu_nanos", time_cpu_nanos},
    {"time.local_offset", time_local_offset},
    {"random.os_bytes", random_os_bytes},
    {"crypto.digest", crypto_digest},
    {"crypto.to_base64", crypto_to_base64},
    {"crypto.from_base64", crypto_from_base64},
    {"crypto.to_hex", crypto_to_hex},
    {"crypto.from_hex", crypto_from_hex},

    {"runtime.version", runtime_version},
    {"runtime.executable", runtime_executable},
    {"runtime.target", runtime_target},
    {"runtime.collect_garbage", runtime_collect},
    {"runtime.memory", runtime_memory},
    {"runtime.set_wrapping", runtime_set_wrapping},
    {"runtime.read_source", runtime_read_source},
    {"runtime.sources", runtime_sources},
    {"runtime.exec", runtime_exec},
    {"runtime.provide", runtime_provide},
    {"runtime.set_coverage", runtime_set_coverage},
    {"runtime.coverage", runtime_coverage},
    {"runtime.path_of", runtime_path_of},
    {"runtime.set_hints", runtime_set_hints},
    {"runtime.load", runtime_load},
    {"runtime.start", runtime_start},
    {"runtime.imports", runtime_imports},
    {"runtime.member", runtime_member},
    {"runtime.functions", runtime_functions},
    {"runtime.disassemble", runtime_disassemble},
    {"runtime.session", runtime_session},
    {"runtime.extend", runtime_extend},
    {"runtime.guard", runtime_guard},
    {"runtime.last_trace", runtime_last_trace},
    {NULL, NULL},
};

void natives_sys_init(void) { natives_register(defs); }
