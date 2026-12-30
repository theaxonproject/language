/* natives_net.c - TCP, UDP and TLS. The AXON side is lib/net.ax.
 *
 * All sockets are non-blocking: an operation that cannot proceed parks the
 * task until the socket is ready. Deadlines are absolute points of the
 * monotonic clock in nanoseconds, or -1 for none.
 *
 * TLS uses the OpenSSL library of the system, which is loaded when the first
 * encrypted connection is made; the interpreter itself has no dependency. */
#include "axon.h"

#include <errno.h>
#include <fcntl.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <io.h>
typedef SOCKET Sock;
#define BAD_SOCKET INVALID_SOCKET
#define sock_close closesocket
#define SHUT_WR SD_SEND
#define SHUT_RDWR SD_BOTH
#define SHUT_RD SD_RECEIVE
#else
#include <dlfcn.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int Sock;
#define BAD_SOCKET (-1)
#define sock_close close
#endif

#define N(name) static int name(Value *args, int nargs, Value *ret)
#define UNUSED (void)args, (void)nargs, (void)ret
#define RETURN(v)                                                                                     \
    do {                                                                                              \
        *ret = (v);                                                                                   \
        return NR_OK;                                                                                 \
    } while (0)

/* ------------------------------------------------------------------ */
/* Errors and set-up                                                   */
/* ------------------------------------------------------------------ */

static int last_error(void) {
#ifdef _WIN32
    switch (WSAGetLastError()) {
    case WSAEWOULDBLOCK: case WSAEINPROGRESS: return EAGAIN;
    case WSAECONNREFUSED: return ECONNREFUSED;
    case WSAECONNRESET: return ECONNRESET;
    case WSAECONNABORTED: return ECONNABORTED;
    case WSAETIMEDOUT: return ETIMEDOUT;
    case WSAEADDRINUSE: return EADDRINUSE;
    case WSAEADDRNOTAVAIL: return EADDRNOTAVAIL;
    case WSAEACCES: return EACCES;
    case WSAEINVAL: return EINVAL;
    case WSAENETUNREACH: return ENETUNREACH;
    case WSAEHOSTUNREACH: return EHOSTUNREACH;
    case WSAENOTCONN: return ENOTCONN;
    case WSAEINTR: return EINTR;
    default: return EIO;
    }
#else
    return errno;
#endif
}

static bool would_block(int e) {
#if EAGAIN != EWOULDBLOCK
    if (e == EWOULDBLOCK) return true;
#endif
    return e == EAGAIN || e == EINPROGRESS;
}

static void net_start(void) {
#ifdef _WIN32
    static bool started;
    WSADATA data;
    if (!started) WSAStartup(MAKEWORD(2, 2), &data);
    started = true;
#endif
}

static void make_nonblocking(Sock s) {
#ifdef _WIN32
    u_long on = 1;
    ioctlsocket(s, FIONBIO, &on);
    SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
#else
    fcntl(s, F_SETFD, FD_CLOEXEC);
    fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
#endif
}

static void set_option(Sock s, int level, int name, int value) { setsockopt(s, level, name, (const char *)&value, sizeof value); }

static bool expired(int64_t deadline) { return deadline >= 0 && mono_now() >= deadline; }
static Value timeout_error(void) { return error_value("timed_out", "the operation timed out"); }
static bool is_socket(Handle *h) { return h->h.aux == HANDLE_SOCKET || h->h.aux == HANDLE_TLS; }
#define NEED_SOCKET(h)                                                                                \
    if (!is_socket(h)) RETURN(error_value("closed", "the connection is closed"))

/* ------------------------------------------------------------------ */
/* Addresses                                                           */
/* ------------------------------------------------------------------ */

typedef union Address {
    struct sockaddr any;
    struct sockaddr_in v4;
    struct sockaddr_in6 v6;
    struct sockaddr_storage storage;
} Address;

/* Reads a numeric address; false when it is a name. */
static bool parse_address(const Str *text, int64_t port, Address *out, socklen_t *len) {
    char buf[80];
    memset(out, 0, sizeof *out);
    if (SLEN(text) >= (int64_t)sizeof buf) return false;
    memcpy(buf, text->data, (size_t)SLEN(text));
    buf[SLEN(text)] = 0;
    if (inet_pton(AF_INET, buf, &out->v4.sin_addr) == 1) {
        out->v4.sin_family = AF_INET;
        out->v4.sin_port = htons((uint16_t)port);
        *len = sizeof out->v4;
        return true;
    }
    if (inet_pton(AF_INET6, buf, &out->v6.sin6_addr) == 1) {
        out->v6.sin6_family = AF_INET6;
        out->v6.sin6_port = htons((uint16_t)port);
        *len = sizeof out->v6;
        return true;
    }
    return false;
}

static Value address_value(const Address *a) {
    char buf[80] = "";
    int port = 0;
    if (a->any.sa_family == AF_INET) {
        inet_ntop(AF_INET, (void *)&a->v4.sin_addr, buf, sizeof buf);
        port = ntohs(a->v4.sin_port);
    } else if (a->any.sa_family == AF_INET6) {
        inet_ntop(AF_INET6, (void *)&a->v6.sin6_addr, buf, sizeof buf);
        port = ntohs(a->v6.sin6_port);
    }
    Tuple *t = tuple_new(2);
    t->v[0] = v_str(str_c(buf));
    t->v[1] = v_int(port);
    return v_obj(t);
}

/* net.resolve(host) -> Vec(str)!E: the numeric addresses of a host */
N(net_resolve) {
    UNUSED;
    struct addrinfo hints = {.ai_socktype = SOCK_STREAM}, *list;
    char *host = str_cstr(args[0].s);
    net_start();
    int e = getaddrinfo(host, NULL, &hints, &list);
    free(host);
    if (e != 0) RETURN(error_value("host_not_found", "cannot find the host %.*s: %s", STRARG(args[0].s), gai_strerror(e)));
    Vec *out = vec_new(4);
    for (struct addrinfo *a = list; a; a = a->ai_next) {
        Address address;
        if (a->ai_addrlen > sizeof address) continue;
        memcpy(&address, a->ai_addr, a->ai_addrlen);
        Value v = address_value(&address);
        if (SLEN(v.tup->v[0].s)) vec_push(out, v.tup->v[0]);
    }
    freeaddrinfo(list);
    RETURN(v_ok(v_obj(out)));
}

/* ------------------------------------------------------------------ */
/* Connections                                                         */
/* ------------------------------------------------------------------ */

static Value bad_address(const Str *ip) { return error_value("invalid_input", "invalid address %.*s", STRARG(ip)); }

/* net.connect_to(ip, port) -> Handle!E: begins to connect; `finish_connect`
 * waits until the connection has been established */
N(net_connect) {
    UNUSED;
    Address address;
    socklen_t len;
    net_start();
    if (!parse_address(args[0].s, args[1].i, &address, &len)) RETURN(bad_address(args[0].s));
    Sock s = socket(address.any.sa_family, SOCK_STREAM, 0);
    if (s == BAD_SOCKET) RETURN(os_error(last_error()));
    make_nonblocking(s);
    set_option(s, IPPROTO_TCP, TCP_NODELAY, 1);
    if (connect(s, &address.any, len) != 0) {
        int e = last_error();
        if (!would_block(e)) {
            sock_close(s);
            RETURN(os_error(e));
        }
    }
    RETURN(v_ok(v_obj(handle_new(HANDLE_SOCKET, (int64_t)s, NULL))));
}

N(net_finish_connect) {
    UNUSED;
    Handle *h = args[0].handle;
    NEED_SOCKET(h);
    Sock s = (Sock)h->fd;
    int e = 0;
    socklen_t n = sizeof e;
    if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&e, &n) != 0) e = last_error();
#ifdef _WIN32
    if (e == WSAECONNREFUSED) e = ECONNREFUSED;
    else if (e == WSAETIMEDOUT) e = ETIMEDOUT;
#endif
    if (e) RETURN(os_error(e));
    Address peer;
    n = sizeof peer;
    if (getpeername(s, &peer.any, &n) == 0) RETURN(v_ok(v_void()));
    if (expired(args[1].i)) RETURN(timeout_error());
    return task_wait(h->fd, WAIT_WRITE, args[1].i);
}

/* net.listen_on(ip, port, backlog) -> Handle!E */
N(net_listen) {
    UNUSED;
    Address address;
    socklen_t len;
    net_start();
    if (!parse_address(args[0].s, args[1].i, &address, &len)) RETURN(bad_address(args[0].s));
    Sock s = socket(address.any.sa_family, SOCK_STREAM, 0);
    if (s == BAD_SOCKET) RETURN(os_error(last_error()));
    make_nonblocking(s);
#ifdef _WIN32
    set_option(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
    set_option(s, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
    if (bind(s, &address.any, len) != 0 || listen(s, (int)args[2].i) != 0) {
        int e = last_error();
        sock_close(s);
        RETURN(os_error(e));
    }
    RETURN(v_ok(v_obj(handle_new(HANDLE_SOCKET, (int64_t)s, NULL))));
}

N(net_accept) {
    UNUSED;
    Handle *h = args[0].handle;
    NEED_SOCKET(h);
    Sock s = accept((Sock)h->fd, NULL, NULL);
    if (s == BAD_SOCKET) {
        int e = last_error();
        if (would_block(e) || e == ECONNABORTED || e == EINTR) {
            if (expired(args[1].i)) RETURN(timeout_error());
            return task_wait(h->fd, WAIT_READ, args[1].i);
        }
        RETURN(os_error(e));
    }
    make_nonblocking(s);
    set_option(s, IPPROTO_TCP, TCP_NODELAY, 1);
    RETURN(v_ok(v_obj(handle_new(HANDLE_SOCKET, (int64_t)s, NULL))));
}

/* ------------------------------------------------------------------ */
/* TLS                                                                 */
/* ------------------------------------------------------------------ */

typedef struct SslFunctions {
    void *(*TLS_client_method)(void);
    void *(*TLS_server_method)(void);
    void *(*SSL_CTX_new)(void *method);
    void (*SSL_CTX_free)(void *ctx);
    void (*SSL_CTX_set_verify)(void *ctx, int mode, void *callback);
    int (*SSL_CTX_set_default_verify_paths)(void *ctx);
    int (*SSL_CTX_load_verify_locations)(void *ctx, const char *file, const char *dir);
    int (*SSL_CTX_use_certificate_chain_file)(void *ctx, const char *file);
    int (*SSL_CTX_use_PrivateKey_file)(void *ctx, const char *file, int type);
    long (*SSL_CTX_ctrl)(void *ctx, int cmd, long larg, void *parg);
    void *(*SSL_new)(void *ctx);
    void (*SSL_free)(void *ssl);
    int (*SSL_set_fd)(void *ssl, int fd);
    long (*SSL_ctrl)(void *ssl, int cmd, long larg, void *parg);
    int (*SSL_set1_host)(void *ssl, const char *host);
    void (*SSL_set_connect_state)(void *ssl);
    void (*SSL_set_accept_state)(void *ssl);
    int (*SSL_do_handshake)(void *ssl);
    int (*SSL_read)(void *ssl, void *buf, int n);
    int (*SSL_write)(void *ssl, const void *buf, int n);
    int (*SSL_shutdown)(void *ssl);
    int (*SSL_get_error)(const void *ssl, int ret);
    long (*SSL_get_verify_result)(const void *ssl);
    const char *(*SSL_get_version)(const void *ssl);
    unsigned long (*ERR_get_error)(void);
    void (*ERR_error_string_n)(unsigned long e, char *buf, size_t n);
    void (*ERR_clear_error)(void);
    const char *(*X509_verify_cert_error_string)(long n);
} SslFunctions;
static SslFunctions ssl;

typedef struct Tls {
    void *ctx, *ssl;
} Tls;

static void *load_library(const char *name) {
#ifdef _WIN32
    return (void *)LoadLibraryA(name);
#else
    return dlopen(name, RTLD_NOW | RTLD_GLOBAL);
#endif
}

static bool find_functions(void *libssl, void *libcrypto) {
    static const char *const names[] = {
        "TLS_client_method", "TLS_server_method", "SSL_CTX_new", "SSL_CTX_free", "SSL_CTX_set_verify",
        "SSL_CTX_set_default_verify_paths", "SSL_CTX_load_verify_locations", "SSL_CTX_use_certificate_chain_file",
        "SSL_CTX_use_PrivateKey_file", "SSL_CTX_ctrl", "SSL_new", "SSL_free", "SSL_set_fd", "SSL_ctrl", "SSL_set1_host",
        "SSL_set_connect_state", "SSL_set_accept_state", "SSL_do_handshake", "SSL_read", "SSL_write", "SSL_shutdown",
        "SSL_get_error", "SSL_get_verify_result", "SSL_get_version", "ERR_get_error", "ERR_error_string_n",
        "ERR_clear_error", "X509_verify_cert_error_string"};
    void *found[COUNT_OF(names)];
    _Static_assert(sizeof found == sizeof ssl, "one name for each function");
    for (int i = 0; i < COUNT_OF(names); i++) {
#ifdef _WIN32
        found[i] = (void *)GetProcAddress((HMODULE)libssl, names[i]);
        if (!found[i]) found[i] = (void *)GetProcAddress((HMODULE)libcrypto, names[i]);
#else
        found[i] = dlsym(libssl, names[i]);
        if (!found[i] && libcrypto) found[i] = dlsym(libcrypto, names[i]);
#endif
        if (!found[i]) return false;
    }
    memcpy(&ssl, found, sizeof ssl);
    return true;
}

/* Loads OpenSSL; false when the system has none. */
static bool tls_load(void) {
    static int state;
    static const char *const libs[][2] = {
#if defined(_WIN32)
        {"libcrypto-3-x64.dll", "libssl-3-x64.dll"},
        {"libcrypto-3-arm64.dll", "libssl-3-arm64.dll"},
        {"libcrypto-3.dll", "libssl-3.dll"},
        {"libcrypto-1_1-x64.dll", "libssl-1_1-x64.dll"},
#elif defined(__APPLE__)
        {"/opt/homebrew/opt/openssl@3/lib/libcrypto.3.dylib", "/opt/homebrew/opt/openssl@3/lib/libssl.3.dylib"},
        {"/usr/local/opt/openssl@3/lib/libcrypto.3.dylib", "/usr/local/opt/openssl@3/lib/libssl.3.dylib"},
        {"/opt/local/lib/libcrypto.3.dylib", "/opt/local/lib/libssl.3.dylib"},
#else
        {"libcrypto.so.3", "libssl.so.3"},
        {"libcrypto.so.1.1", "libssl.so.1.1"},
        {"libcrypto.so", "libssl.so"},
#endif
    };
    if (state) return state > 0;
    for (int i = 0; i < COUNT_OF(libs) && state <= 0; i++) {
        void *crypto = load_library(libs[i][0]), *lib = load_library(libs[i][1]);
        if (lib && find_functions(lib, crypto)) state = 1;
    }
    if (!state) state = -1;
    return state > 0;
}

static Value tls_error(const char *what) {
    char buf[200] = "unknown error";
    unsigned long e = ssl.ERR_get_error();
    if (e) ssl.ERR_error_string_n(e, buf, sizeof buf);
    ssl.ERR_clear_error();
    return error_value("tls", "%s: %s", what, buf);
}

static Value tls_missing(void) {
    return error_value("unsupported", "encrypted connections need the OpenSSL library (version 1.1 or 3), which was not found");
}

/* Turns a connected socket into a TLS connection; the handshake is next. */
static void attach_tls(Handle *h, void *ctx, void *s) {
    Tls *t = xcalloc(1, sizeof *t);
    t->ctx = ctx;
    t->ssl = s;
    h->ptr = t;
    h->h.aux = HANDLE_TLS;
}

/* net.tls_client(h, host, verify, ca_file: str?) -> void!E */
N(net_tls_client) {
    UNUSED;
    Handle *h = args[0].handle;
    NEED_SOCKET(h);
    if (!tls_load()) RETURN(tls_missing());
    ssl.ERR_clear_error();
    void *ctx = ssl.SSL_CTX_new(ssl.TLS_client_method());
    if (!ctx) RETURN(tls_error("cannot use TLS"));
    ssl.SSL_CTX_ctrl(ctx, 123 /* SSL_CTRL_SET_MIN_PROTO_VERSION */, 0x0303 /* TLS 1.2 */, NULL);
    if (args[2].i) {
        ssl.SSL_CTX_set_verify(ctx, 1 /* SSL_VERIFY_PEER */, NULL);
        ssl.SSL_CTX_set_default_verify_paths(ctx);
        if (args[3].tag != T_NONE) {
            char *file = str_cstr(v_unwrap(args[3]).s);
            int ok = ssl.SSL_CTX_load_verify_locations(ctx, file, NULL);
            free(file);
            if (!ok) {
                Value e = tls_error("cannot read the certificates of trusted authorities");
                ssl.SSL_CTX_free(ctx);
                RETURN(e);
            }
        }
    }
    void *s = ssl.SSL_new(ctx);
    char *host = str_cstr(args[1].s);
    ssl.SSL_set_fd(s, (int)h->fd);
    Address numeric;
    socklen_t len;
    if (!parse_address(args[1].s, 0, &numeric, &len))
        ssl.SSL_ctrl(s, 55 /* SSL_CTRL_SET_TLSEXT_HOSTNAME */, 0, host);
    if (args[2].i) ssl.SSL_set1_host(s, host);
    free(host);
    ssl.SSL_set_connect_state(s);
    attach_tls(h, ctx, s);
    RETURN(v_ok(v_void()));
}

/* net.tls_context(certificate_file, key_file) -> handle!E: what the connections
 * to a server have in common */
N(net_tls_context) {
    UNUSED;
    if (!tls_load()) RETURN(tls_missing());
    ssl.ERR_clear_error();
    void *ctx = ssl.SSL_CTX_new(ssl.TLS_server_method());
    if (!ctx) RETURN(tls_error("cannot use TLS"));
    ssl.SSL_CTX_ctrl(ctx, 123, 0x0303, NULL);
    char *cert = str_cstr(args[0].s), *key = str_cstr(args[1].s);
    bool ok = ssl.SSL_CTX_use_certificate_chain_file(ctx, cert) == 1 && ssl.SSL_CTX_use_PrivateKey_file(ctx, key, 1 /* PEM */) == 1;
    free(cert);
    free(key);
    if (!ok) {
        Value e = tls_error("cannot use the certificate");
        ssl.SSL_CTX_free(ctx);
        RETURN(e);
    }
    RETURN(v_ok(v_obj(handle_new(HANDLE_TLS_CONTEXT, -1, ctx))));
}

/* net.tls_server(h, context) -> void!E */
N(net_tls_server) {
    UNUSED;
    Handle *h = args[0].handle, *context = args[1].handle;
    NEED_SOCKET(h);
    if (context->h.aux != HANDLE_TLS_CONTEXT) RETURN(error_value("closed", "the server is closed"));
    void *s = ssl.SSL_new(context->ptr);
    ssl.SSL_set_fd(s, (int)h->fd);
    ssl.SSL_set_accept_state(s);
    attach_tls(h, NULL, s);
    RETURN(v_ok(v_void()));
}

/* What to do after a TLS operation returned n <= 0: wait for the socket, or
 * report the failure in *ret. A closed connection counts as `end`. */
static int tls_failed(Handle *h, int n, int64_t deadline, const char *what, Value end, Value *ret) {
    Tls *t = h->ptr;
    int e = ssl.SSL_get_error(t->ssl, n);
    if (e == 2 || e == 3) { /* SSL_ERROR_WANT_READ, SSL_ERROR_WANT_WRITE */
        if (expired(deadline)) RETURN(timeout_error());
        return task_wait(h->fd, e == 2 ? WAIT_READ : WAIT_WRITE, deadline);
    }
    if (e == 6) RETURN(end); /* SSL_ERROR_ZERO_RETURN */
    if (e == 5) {            /* SSL_ERROR_SYSCALL */
        int code = last_error();
        ssl.ERR_clear_error();
        if (n == 0 || code == 0) RETURN(error_value("connection_closed", "the connection was closed unexpectedly"));
        RETURN(os_error(code));
    }
    long verify = ssl.SSL_get_verify_result(t->ssl);
    if (verify != 0) {
        ssl.ERR_clear_error();
        RETURN(error_value("tls", "the certificate of the server cannot be trusted: %s", ssl.X509_verify_cert_error_string(verify)));
    }
    RETURN(tls_error(what));
}

N(net_tls_handshake) {
    UNUSED;
    Handle *h = args[0].handle;
    if (h->h.aux != HANDLE_TLS) RETURN(error_value("closed", "the connection is closed"));
    ssl.ERR_clear_error();
    int n = ssl.SSL_do_handshake(((Tls *)h->ptr)->ssl);
    if (n == 1) RETURN(v_ok(v_void()));
    return tls_failed(h, n, args[1].i, "the TLS handshake failed", error_value("connection_closed", "the connection was closed"), ret);
}

N(net_tls_version) {
    UNUSED;
    Handle *h = args[0].handle;
    if (h->h.aux != HANDLE_TLS) RETURN(v_none());
    RETURN(v_some(v_str(str_c(ssl.SSL_get_version(((Tls *)h->ptr)->ssl)))));
}

void net_close(Handle *h) {
    if (h->h.aux == HANDLE_TLS_CONTEXT) {
        ssl.SSL_CTX_free(h->ptr);
        return;
    }
    if (h->h.aux == HANDLE_TLS) {
        Tls *t = h->ptr;
        ssl.SSL_shutdown(t->ssl);
        ssl.SSL_free(t->ssl);
        ssl.SSL_CTX_free(t->ctx);
        ssl.ERR_clear_error();
        free(t);
    }
    sock_close((Sock)h->fd);
}

/* ------------------------------------------------------------------ */
/* Sending and receiving                                               */
/* ------------------------------------------------------------------ */

/* net.receive(h, n, deadline) -> Vec(uint8)!E: no bytes at the end */
N(net_receive) {
    UNUSED;
    Handle *h = args[0].handle;
    int64_t want = args[1].i;
    NEED_SOCKET(h);
    if (want < 1) want = 1;
    if (want > 1 << 20) want = 1 << 20;
    static char buf[1 << 16];
    if (want > (int64_t)sizeof buf) want = sizeof buf;
    int n;
    if (h->h.aux == HANDLE_TLS) {
        ssl.ERR_clear_error();
        n = ssl.SSL_read(((Tls *)h->ptr)->ssl, buf, (int)want);
        if (n <= 0) return tls_failed(h, n, args[2].i, "cannot receive", v_ok(v_obj(vec_bytes(NULL, 0))), ret);
    } else {
        do n = (int)recv((Sock)h->fd, buf, (size_t)want, 0);
        while (n < 0 && last_error() == EINTR);
        if (n < 0) {
            int e = last_error();
            if (!would_block(e)) RETURN(os_error(e));
            if (expired(args[2].i)) RETURN(timeout_error());
            return task_wait(h->fd, WAIT_READ, args[2].i);
        }
    }
    RETURN(v_ok(v_obj(vec_bytes(buf, n))));
}

/* net.transmit(h, data, from, deadline) -> int!E: how much was sent */
N(net_transmit) {
    UNUSED;
    Handle *h = args[0].handle;
    const char *data;
    int64_t len, from = args[2].i;
    NEED_SOCKET(h);
    if (!data_bytes(args[1], &data, &len)) vm_panic("expected a str or Vec(uint8) but found %.*s", STRARG(type_name_of(args[1])));
    if (from >= len) RETURN(v_ok(v_int(0)));
    int64_t want = len - from > 1 << 24 ? 1 << 24 : len - from;
    int n;
    if (h->h.aux == HANDLE_TLS) {
        if (want > 16384) want = 16384;
        ssl.ERR_clear_error();
        n = ssl.SSL_write(((Tls *)h->ptr)->ssl, data + from, (int)want);
        if (n <= 0) return tls_failed(h, n, args[3].i, "cannot send", error_value("connection_closed", "the connection was closed"), ret);
    } else {
#ifdef MSG_NOSIGNAL
        int flags = MSG_NOSIGNAL;
#else
        int flags = 0;
#endif
        do n = (int)send((Sock)h->fd, data + from, (size_t)want, flags);
        while (n < 0 && last_error() == EINTR);
        if (n < 0) {
            int e = last_error();
            if (!would_block(e)) RETURN(os_error(e));
            if (expired(args[3].i)) RETURN(timeout_error());
            return task_wait(h->fd, WAIT_WRITE, args[3].i);
        }
    }
    RETURN(v_ok(v_int(n)));
}

/* net.stop_sending(h): the other side sees the end of the data */
N(net_stop_sending) {
    UNUSED;
    Handle *h = args[0].handle;
    if (h->h.aux == HANDLE_TLS) ssl.SSL_shutdown(((Tls *)h->ptr)->ssl);
    if (is_socket(h)) shutdown((Sock)h->fd, SHUT_WR);
    return NR_OK;
}

N(net_close_socket) {
    UNUSED;
    if (is_socket(args[0].handle)) handle_close(args[0].handle);
    return NR_OK;
}

N(net_is_open) { UNUSED; RETURN(v_bool(is_socket(args[0].handle))); }

/* net.socket_address(h, peer: bool) -> (str, int)!E */
N(net_socket_address) {
    UNUSED;
    Handle *h = args[0].handle;
    Address a;
    socklen_t n = sizeof a;
    NEED_SOCKET(h);
    int bad = args[1].i ? getpeername((Sock)h->fd, &a.any, &n) : getsockname((Sock)h->fd, &a.any, &n);
    if (bad) RETURN(os_error(last_error()));
    RETURN(v_ok(address_value(&a)));
}

/* ------------------------------------------------------------------ */
/* UDP                                                                 */
/* ------------------------------------------------------------------ */

/* net.bind_udp(ip, port) -> Handle!E */
N(net_bind_udp) {
    UNUSED;
    Address address;
    socklen_t len;
    net_start();
    if (!parse_address(args[0].s, args[1].i, &address, &len)) RETURN(bad_address(args[0].s));
    Sock s = socket(address.any.sa_family, SOCK_DGRAM, 0);
    if (s == BAD_SOCKET) RETURN(os_error(last_error()));
    make_nonblocking(s);
    set_option(s, SOL_SOCKET, SO_BROADCAST, 1);
    if (bind(s, &address.any, len) != 0) {
        int e = last_error();
        sock_close(s);
        RETURN(os_error(e));
    }
    RETURN(v_ok(v_obj(handle_new(HANDLE_SOCKET, (int64_t)s, NULL))));
}

/* net.receive_from(h, deadline) -> (Vec(uint8), (str, int))!E */
N(net_receive_from) {
    UNUSED;
    Handle *h = args[0].handle;
    static char buf[1 << 16];
    Address from;
    socklen_t n = sizeof from;
    NEED_SOCKET(h);
    long got = (long)recvfrom((Sock)h->fd, buf, sizeof buf, 0, &from.any, &n);
    if (got < 0) {
        int e = last_error();
        if (!would_block(e) && e != EINTR) RETURN(os_error(e));
        if (expired(args[1].i)) RETURN(timeout_error());
        return task_wait(h->fd, WAIT_READ, args[1].i);
    }
    Tuple *t = tuple_new(2);
    t->v[0] = v_obj(vec_bytes(buf, got));
    t->v[1] = address_value(&from);
    RETURN(v_ok(v_obj(t)));
}

/* net.send_to(h, data, ip, port) -> int!E */
N(net_send_to) {
    UNUSED;
    Handle *h = args[0].handle;
    const char *data;
    int64_t len;
    Address to;
    socklen_t n;
    NEED_SOCKET(h);
    if (!data_bytes(args[1], &data, &len)) vm_panic("expected a str or Vec(uint8) but found %.*s", STRARG(type_name_of(args[1])));
    if (!parse_address(args[2].s, args[3].i, &to, &n)) RETURN(bad_address(args[2].s));
    long sent = (long)sendto((Sock)h->fd, data, (size_t)len, 0, &to.any, n);
    if (sent < 0) {
        int e = last_error();
        if (would_block(e)) return task_wait(h->fd, WAIT_WRITE, -1);
        RETURN(os_error(e));
    }
    RETURN(v_ok(v_int(sent)));
}

static const NativeDef defs[] = {
    {"net.resolve", net_resolve},
    {"net.connect_to", net_connect},
    {"net.finish_connect", net_finish_connect},
    {"net.listen_on", net_listen},
    {"net.accept_from", net_accept},
    {"net.tls_client", net_tls_client},
    {"net.tls_context", net_tls_context},
    {"net.tls_server", net_tls_server},
    {"net.tls_handshake", net_tls_handshake},
    {"net.tls_version", net_tls_version},
    {"net.receive", net_receive},
    {"net.transmit", net_transmit},
    {"net.stop_sending", net_stop_sending},
    {"net.close_socket", net_close_socket},
    {"net.is_open", net_is_open},
    {"net.socket_address", net_socket_address},
    {"net.bind_udp", net_bind_udp},
    {"net.receive_from", net_receive_from},
    {"net.send_to", net_send_to},
    {NULL, NULL},
};

void natives_net_init(void) { natives_register(defs); }
