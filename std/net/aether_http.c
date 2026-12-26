#include "aether_http.h"
#include "aether_http_internal.h"
#include "../../runtime/config/aether_optimization_config.h"
#include "../../runtime/aether_resource_caps.h"
#include "../../runtime/aether_sandbox.h"   /* a Unix-socket request's fs_write check */
#include "../../runtime/utils/aether_thread.h"
#include "../../runtime/utils/aether_compiler.h"
#include <string.h>   /* strcmp: http_method_idempotent */

/* The helpers below do no networking and other modules link against
 * them (the proxy times its upstreams with the clock and validates the
 * header names it forwards), so they are built whether networking is or
 * not (#2517). */

/* A millisecond clock pinned for one pass of an event loop.
 *
 * A driver reads the clock several times per request: arming a deadline,
 * computing the next timeout, expiring idle pooled connections, recording when
 * an upstream was picked. Each read is a counter the kernel serialises, and on
 * a single core arch_counter_get_cntvct is 4.9% of this path's profile -- the
 * largest entry that is not TCP receive processing.
 *
 * Within one pass those readers do not need different answers: the pass takes
 * microseconds and every deadline they compare against is milliseconds or
 * seconds away. So the driver pins one value for the pass and they share it.
 *
 * Defined here rather than in a header because a static thread-local in a
 * header is a separate variable per translation unit, and the thread that pins
 * it is not in the file that reads it. A thread that never pins reads the real
 * clock, which is every thread but a driver. */
#if defined(AETHER_NO_THREADING)
/* A cooperative build has no thread-locals (AETHER_TLS_SHARED is empty there,
 * which made this one value for every task of a runtime with task contexts):
 * the pin is a block of the calling task's execution context instead
 * (aether_context_local, docs/design/task-execution-contexts.md). With no
 * memory for the block, the task does not pin and reads the real clock. */
#include "../../runtime/actors/aether_panic.h"   /* aether_context_local */
static const char aether_http_pinned_key = 0;
static uint64_t* http_pinned_here(void) {
    return (uint64_t*)aether_context_local(&aether_http_pinned_key, sizeof(uint64_t), NULL);
}

void http_clock_pin(void) {
    uint64_t* pin = http_pinned_here();
    if (!pin) return;
    uint64_t ms = aether_now_ns() / 1000000ULL;
    *pin = ms ? ms : 1;
}

void http_clock_unpin(void) {
    uint64_t* pin = http_pinned_here();
    if (pin) *pin = 0;
}

uint64_t http_clock_ms(void) {
    uint64_t* pin = http_pinned_here();
    return pin && *pin ? *pin : (aether_now_ns() / 1000000ULL);
}
#else
AETHER_TLS_SHARED uint64_t aether_http_pinned_ms = 0;

void http_clock_pin(void) {
    uint64_t ms = aether_now_ns() / 1000000ULL;
    /* Zero means "not pinned", so a clock reading exactly zero pins a
     * millisecond later rather than not at all. */
    aether_http_pinned_ms = ms ? ms : 1;
}

void http_clock_unpin(void) { aether_http_pinned_ms = 0; }

uint64_t http_clock_ms(void) {
    return aether_http_pinned_ms ? aether_http_pinned_ms
                                 : (aether_now_ns() / 1000000ULL);
}
#endif

/* A header name has to be a token, and a value has to be free of the bytes
 * that end a line.
 *
 * Without this, a value carrying CR LF is written into the request head
 * verbatim and becomes additional headers: a caller that builds a value out
 * of anything a user supplied hands that user the rest of the request, and a
 * doubled CR LF ends the head entirely and starts a second request the peer
 * will answer (CWE-93). The header is rejected rather than repaired, because
 * silently sending something other than what was asked for is its own bug.
 */
/* RFC 9110 token characters: letters, digits, and "!#$%&'*+-.^_`|~".
 *
 * A table, because the proxy validates every character of every header name it
 * forwards, and the readable spelling of this test costs an isalnum call plus
 * a strchr across sixteen punctuation marks per character. Fixing the set here
 * also pins it to the grammar: isalnum answers for the active locale, and a
 * header name is a token in every locale. */
static const unsigned char http_tchar[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 1, 0, 1, 1, 1, 1, 1, 0, 0, 1, 1, 0, 1, 1, 0,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0,
    0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 0, 1, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
};

int http_header_name_ok(const char* name) {
    if (!name || !*name) return 0;
    for (const unsigned char* c = (const unsigned char*)name; *c; c++) {
        if (!http_tchar[*c]) return 0;
    }
    return 1;
}

int http_header_value_ok(const char* value) {
    if (!value) return 0;
    for (const unsigned char* c = (const unsigned char*)value; *c; c++) {
        if (*c == '\r' || *c == '\n') return 0;
    }
    return 1;
}

/* RFC 9110 9.2.2. Method names are case-sensitive (9.1), so "get" is not
 * GET and is not sent twice. */
int http_method_idempotent(const char* method) {
    if (!method) return 0;
    return strcmp(method, "GET") == 0 || strcmp(method, "HEAD") == 0 ||
           strcmp(method, "OPTIONS") == 0 || strcmp(method, "TRACE") == 0 ||
           strcmp(method, "PUT") == 0 || strcmp(method, "DELETE") == 0;
}

/* The one reader for the numbers std.net takes off the wire or out of a URL
 * (#3520): Content-Length, a chunk size, a port. Each reader it replaces
 * accepted something the others did not: strtoll a sign, leading spaces and
 * "0x", atoi any tail at all, and the decoder's own loop wrapped past 16
 * digits. Two readings of one number are two answers about where a message
 * ends, which is what request smuggling is built from.
 *
 * More digits than `max` itself has are refused even when the extra ones are
 * leading zeros. No sender pads a length that far, and a reader that stops
 * part way into a padded value, as the request head check did when it copied
 * a value into a 256 byte buffer, reads a different number from one that
 * does not. */
int http_parse_count(const char* s, size_t n, int base, uint64_t max, uint64_t* out) {
    if (!s || !out || n == 0 || (base != 10 && base != 16)) return -1;
    size_t digits = 1;
    for (uint64_t m = max; m >= (uint64_t)base; m /= (uint64_t)base) digits++;
    if (n > digits) return -1;
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        uint64_t d;
        if (c >= '0' && c <= '9') d = (uint64_t)(c - '0');
        else if (base == 16 && c >= 'a' && c <= 'f') d = (uint64_t)(c - 'a' + 10);
        else if (base == 16 && c >= 'A' && c <= 'F') d = (uint64_t)(c - 'A' + 10);
        else return -1;
        if (d > max || v > (max - d) / (uint64_t)base) return -1;
        v = v * (uint64_t)base + d;
    }
    *out = v;
    return 0;
}

/* One Transfer-Encoding field value's codings, read on top of the fields
 * before it: a field that may appear more than once is one comma-separated
 * list across all of them (RFC 9110 5.3). An element is a coding's name, a
 * token, then its parameters after a ';'; an empty element is no element
 * (RFC 9110 5.6.1). chunked takes no parameters (RFC 9112 7). */
void http_te_codings_add(HttpTeCodings* t, const char* v, size_t n) {
    size_t i = 0;
    while (i <= n) {
        size_t a = i;
        while (i < n && v[i] != ',') i++;
        size_t b = i++;
        while (a < b && (v[a] == ' ' || v[a] == '\t')) a++;
        while (b > a && (v[b - 1] == ' ' || v[b - 1] == '\t')) b--;
        if (a == b) continue;
        size_t e = a;
        while (e < b && http_tchar[(unsigned char)v[e]]) e++;
        /* Case-insensitive: of the token bytes, only a letter becomes one
         * with 0x20 set. */
        int chunked = e - a == 7;
        for (size_t k = 0; chunked && k < 7; k++)
            chunked = (v[a + k] | 0x20) == "chunked"[k];
        size_t p = e;
        while (p < b && (v[p] == ' ' || v[p] == '\t')) p++;
        if (e == a || (p < b && (v[p] != ';' || chunked))) t->malformed = 1;
        t->codings++;
        t->chunked += chunked;
        t->chunked_last = chunked;
    }
}

int http_te_is_chunked(const HttpTeCodings* t) {
    return !t->malformed && t->chunked == 1 && t->chunked_last;
}

int http_parse_port(const char* s, size_t n) {
    uint64_t v = 0;
    if (http_parse_count(s, n, 10, 65535, &v) != 0 || v == 0) return -1;
    return (int)v;
}

#if !AETHER_HAS_NETWORKING
HttpResponse* http_get_raw(const char* u) { (void)u; return NULL; }
HttpResponse* http_get_with_timeout_ns_raw(const char* u, int64_t ns) { (void)u; (void)ns; return NULL; }
HttpResponse* http_post_raw(const char* u, const char* b, const char* c) { (void)u; (void)b; (void)c; return NULL; }
HttpResponse* http_put_raw(const char* u, const char* b, const char* c) { (void)u; (void)b; (void)c; return NULL; }
HttpResponse* http_delete_raw(const char* u) { (void)u; return NULL; }
void http_response_free(HttpResponse* r) { (void)r; }
int http_response_status(HttpResponse* r) { (void)r; return 0; }
const char* http_response_body(HttpResponse* r) { (void)r; return (const char*)string_empty(); }
int http_response_body_length(HttpResponse* r) { (void)r; return 0; }
const char* http_response_headers(HttpResponse* r) { (void)r; return ""; }
const char* http_response_error(HttpResponse* r) { (void)r; return "networking disabled at build time"; }
int http_response_ok(HttpResponse* r) { (void)r; return 0; }
struct HttpClientRequest { int unused; };
HttpClientRequest* http_request_raw(const char* m, const char* u) { (void)m; (void)u; return NULL; }
/* No arena to bump-allocate from in a build without networking, so this is
 * the plain constructor, which is itself a stub here. */
HttpClientRequest* http_request_raw_arena(const char* m, const char* u, struct HttpArena* a) { (void)a; return http_request_raw(m, u); }
int http_request_set_header_raw(HttpClientRequest* r, const char* n, const char* v) { (void)r; (void)n; (void)v; return -1; }
int http_request_set_body_raw(HttpClientRequest* r, const char* b, int l, const char* c) { (void)r; (void)b; (void)l; (void)c; return -1; }
int http_request_set_timeout_raw(HttpClientRequest* r, int s) { (void)r; (void)s; return -1; }
int http_request_set_timeout_ns_raw(HttpClientRequest* r, int64_t ns) { (void)r; (void)ns; return -1; }
int http_request_set_max_response_raw(HttpClientRequest* r, int64_t m) { (void)r; (void)m; return -1; }
int http_client_set_max_response_raw(int64_t m) { (void)m; return -1; }
void http_client_limits(HttpClientLimits* out) { if (out) out->max_response = HTTP_CLIENT_DEFAULT_MAX_RESPONSE; }
int http_request_set_follow_redirects_raw(HttpClientRequest* r, int n) { (void)r; (void)n; return -1; }
int http_request_set_insecure_raw(HttpClientRequest* r, int on) { (void)r; (void)on; return -1; }
int http_request_set_cafile_raw(HttpClientRequest* r, const char* p) { (void)r; (void)p; return -1; }
int http_request_set_partial_chain_raw(HttpClientRequest* r, int on) { (void)r; (void)on; return -1; }
int http_request_set_tls_backend_raw(HttpClientRequest* r, const char* n) { (void)r; (void)n; return -1; }
int http_request_use_env_proxy_raw(HttpClientRequest* r, int on) { (void)r; (void)on; return -1; }
int http_request_use_http_proxy_raw(HttpClientRequest* r, const char* u) { (void)r; (void)u; return -1; }
int http_request_ignore_http_proxy_raw(HttpClientRequest* r) { (void)r; return -1; }
void http_request_free_raw(HttpClientRequest* r) { (void)r; }
HttpResponse* http_send_raw(HttpClientRequest* r) { (void)r; return NULL; }
const char* http_response_header_raw(HttpResponse* r, const char* n) { (void)r; (void)n; return ""; }
const char* http_response_effective_url_raw(HttpResponse* r) { (void)r; return ""; }
const char* http_response_redirect_error_raw(HttpResponse* r) { (void)r; return ""; }
int http_request_set_stream_raw(HttpClientRequest* r, int on) { (void)r; (void)on; return -1; }
int http_request_set_unix_socket_raw(HttpClientRequest* r, const char* p) { (void)r; (void)p; return -1; }
HttpTakeConnResult http_response_take_conn_raw(HttpResponse* r) {
    (void)r;
    HttpTakeConnResult out = { NULL, (void*)string_empty(), "networking disabled at build time" };
    return out;
}
int http_response_is_stream_raw(HttpResponse* r) { (void)r; return 0; }
const char* http_response_read_chunk_raw(HttpResponse* r, int max) { (void)r; (void)max; return (const char*)string_empty(); }
/* Linked by the proxy, which is built without networking too (#2517). */
const char* http_response_body_str(HttpResponse* r) { (void)r; return ""; }
HttpClientPool* http_client_pool_new_raw(void) { return NULL; }
HttpClientPool* http_client_pool_new_pinned_raw(void) { return NULL; }
void http_client_pool_free_raw(HttpClientPool* p) { (void)p; }
void http_client_pool_clear_raw(HttpClientPool* p) { (void)p; }
const char* http_client_pool_configure_raw(HttpClientPool* p, int i, int h, int64_t ns) { (void)p; (void)i; (void)h; (void)ns; return "networking disabled at build time"; }
int http_client_pool_idle_count_raw(HttpClientPool* p) { (void)p; return 0; }
long long http_client_pool_rx_buffer_allocs_raw(HttpClientPool* p) { (void)p; return 0; }
void http_client_pool_caps_raw(HttpClientPool* p, int* i, int* h) { (void)p; if (i) *i = 0; if (h) *h = 0; }
void http_client_pool_size_for_proxy(HttpClientPool* p) { (void)p; }
int http_request_set_pool_raw(HttpClientRequest* r, HttpClientPool* p) { (void)r; (void)p; return -1; }
#else

#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <string.h>
#include <stdatomic.h>
#include <time.h>
#include <limits.h>
#if !defined(_WIN32)
#include <sys/resource.h>
#endif
#include <stdint.h>   /* INT64_MAX, for the pool expiry watermark */
#include <errno.h>    /* errno and its codes, read on every platform */

#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #ifdef _MSC_VER
        #pragma comment(lib, "ws2_32.lib")
    #endif
    #define close closesocket
#else
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <netinet/tcp.h>  /* TCP_NODELAY on an upstream this driver dials */
    #include <netdb.h>
    #include <unistd.h>
    #include <arpa/inet.h>
    #include <poll.h>        /* poll: no FD_SETSIZE bound, unlike select   */
    #include <fcntl.h>       /* fcntl, O_NONBLOCK for connect-with-timeout */
    #include <sys/select.h>  /* select(), fd_set                          */
    #include <sys/time.h>    /* struct timeval                            */
#endif
#include "aether_net_addr.h"

/* ---- pure-Aether TLS 1.3 client bridge (#1849) --------------------------
 *
 * HTTPS in this file is otherwise entirely under AETHER_HAS_OPENSSL, so a
 * cross-compiled binary -- which never links OpenSSL, because zig bundles
 * none -- could not make an https request at all. It failed with a named
 * error rather than silently, but a cross-built HTTPS client was simply
 * impossible, which is what blocked shipping an engine as a .dylib/.so built
 * on one box for another.
 *
 * std.cryptography.tls13_client already implements the whole client: full
 * certificate verification, hostname pinning, chain-to-a-trusted-anchor, and
 * RFC 8448 known-answer tests. It is Aether, and this is C, so the two are
 * joined the same way the SERVER side already joins them (#1813): weak stubs
 * here, overridden at link time by the @c_callback exports in the Aether
 * module when a program imports it.
 *
 * Weak rather than a build flag because the C must link and behave whether or
 * not the Aether module is present -- a program that never imports
 * tls13_client gets these stubs, and `pure_tls_available()` reports false so
 * https fails with a message naming the fix instead of crashing.
 */
#if defined(__GNUC__) || defined(__clang__)
#define AETHER_WEAK __attribute__((weak))
#else
#define AETHER_WEAK
#endif

/* Establish TLS over an ALREADY-CONNECTED socket. The socket may be a direct
 * connection or a forward-proxy CONNECT tunnel -- http_dial completes the
 * tunnel before calling this, so proxying needs no separate path.
 *
 * verify_mode: a bit set. 0 = full verification; 1 = skip it (set_insecure);
 * 2 = any certificate in the trust store ends a path, not only a self-signed
 * root (set_partial_chain, #3311).
 * cafile: a pinned CA bundle path (set_cafile), or NULL for the default store.
 * Returns an opaque connection, or NULL on failure. */
AETHER_WEAK void* aether_pure_tls_client_connect(int fd, const char* host,
                                                 int verify_mode,
                                                 const char* cafile) {
    (void)fd; (void)host; (void)verify_mode; (void)cafile;
    return NULL;
}
/* `len` once every byte is out, HTTP_PT_TIMED_OUT (-2) for a write that
 * waited out the socket's send timeout, -1 for any other failure. */
AETHER_WEAK int aether_pure_tls_client_send(void* conn, const void* buf, int len) {
    (void)conn; (void)buf; (void)len;
    return -1;
}
/* The bytes read, 0 at the server's close, HTTP_PT_TIMED_OUT (-2) for
 * a read that waited out the socket's timeout, HTTP_PT_RECV_RESET (-3) for
 * one the peer's reset ended, -1 for any other failure. */
AETHER_WEAK int aether_pure_tls_client_recv(void* conn, void* buf, int len) {
    (void)conn; (void)buf; (void)len;
    return -1;
}
AETHER_WEAK void aether_pure_tls_client_close(void* conn) {
    (void)conn;
}
/* Distinguishes "the Aether module is linked" from "a connect attempt failed",
 * so the error can name the actual fix. */
AETHER_WEAK int aether_pure_tls_client_available(void) {
    return 0;
}

/* #2297: the implementation a program registered (aether_callback_lookup),
 * else the symbol above: the weak stub, or, when the runtime is linked into
 * the program, the program's strong override. A shared runtime binds its
 * own calls to its own stubs, so the registration is what reaches the
 * program's tls13_client there. */
#include "../../runtime/aether_callbacks.h"
typedef void* (*pt_client_connect_fn)(int, const char*, int, const char*);
typedef int   (*pt_client_io_fn)(void*, void*, int);
typedef int   (*pt_client_send_fn)(void*, const void*, int);
typedef void  (*pt_client_close_fn)(void*);
typedef int   (*pt_client_available_fn)(void);
static void* pt_client_connect(int fd, const char* host, int verify_mode, const char* cafile) {
    pt_client_connect_fn f = (pt_client_connect_fn)aether_callback_lookup("aether_pure_tls_client_connect");
    return f ? f(fd, host, verify_mode, cafile)
             : aether_pure_tls_client_connect(fd, host, verify_mode, cafile);
}
static int pt_client_send(void* conn, const void* buf, int len) {
    pt_client_send_fn f = (pt_client_send_fn)aether_callback_lookup("aether_pure_tls_client_send");
    return f ? f(conn, buf, len) : aether_pure_tls_client_send(conn, buf, len);
}
static int pt_client_recv(void* conn, void* buf, int len) {
    pt_client_io_fn f = (pt_client_io_fn)aether_callback_lookup("aether_pure_tls_client_recv");
    return f ? f(conn, buf, len) : aether_pure_tls_client_recv(conn, buf, len);
}
static void pt_client_close(void* conn) {
    pt_client_close_fn f = (pt_client_close_fn)aether_callback_lookup("aether_pure_tls_client_close");
    if (f) f(conn); else aether_pure_tls_client_close(conn);
}
static int pt_client_available(void) {
    pt_client_available_fn f = (pt_client_available_fn)aether_callback_lookup("aether_pure_tls_client_available");
    return f ? f() : aether_pure_tls_client_available();
}

/* Why the last pure handshake on this thread failed.
 *
 * The connect callback hands back only a pointer, so before this every pure
 * failure -- an untrusted chain, a wrong hostname, a TLS 1.2-only server, no
 * trust store at all -- reached the caller as one generic sentence that
 * guessed at the cause. tls13_client knows the real reason; it gives it as
 * the callback's reason (aether_callback_set_reason, thread-local, #3426)
 * just before returning NULL, and http_dial copies it into the request's
 * error. The handshake runs synchronously on the dialling thread, so two
 * requests on two threads cannot see each other's reason, and no lock is
 * needed. Cleared before each connect so a stale reason is never reported
 * for a later failure that did not set one. It went through a function of
 * this file, which linked the whole HTTP client into every program that
 * imported the pure client. */

/* Which TLS client backend an https request uses (#1298).
 *
 * A request names one with http_request_set_tls_backend_raw ("aether" or
 * "openssl"). Otherwise: a build without OpenSSL has only the pure-Aether
 * client; a build WITH it keeps OpenSSL as the default and switches to the
 * pure client when AETHER_PURE_TLS is 1 or true -- the same variable that
 * selects the pure TLS server (aether_http_server.c), so one setting moves a
 * process onto the pure stack in both directions. Read per request rather
 * than cached, so the pool key and the dial always agree on the answer for a
 * given request. Defined after struct HttpClientRequest. */
#define HTTP_TLS_BACKEND_DEFAULT 0
#define HTTP_TLS_BACKEND_AETHER  1
#define HTTP_TLS_BACKEND_OPENSSL 2
static int http_client_use_pure_tls(const HttpClientRequest* req);

#ifdef AETHER_HAS_OPENSSL
    #include <openssl/ssl.h>
    #include <openssl/err.h>
    #include <openssl/x509v3.h>
/* The hostname check: no partial-label wildcards ("f*.example.com"), and
 * never the subject CN (#3313), only the SANs, as the pure-Aether backend
 * reads them (RFC 9525), so both backends accept the same servers. Every
 * OpenSSL from 1.1.0 has the flag. */
#ifdef X509_CHECK_FLAG_NEVER_CHECK_SUBJECT
#define AETHER_HOSTFLAGS (X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS | X509_CHECK_FLAG_NEVER_CHECK_SUBJECT)
#else
#define AETHER_HOSTFLAGS X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS
#endif
#endif

/* Read and set by whichever thread makes the first request, so atomic, as
 * the server's is (#3680). Two threads that both find it clear both start
 * Winsock, which counts its starts. */
static _Atomic int http_initialized = 0;

static void http_init(void) {
    if (http_initialized) return;
    #ifdef _WIN32
    WSADATA wsa_data;
    WSAStartup(MAKEWORD(2, 2), &wsa_data);
    #endif
    http_initialized = 1;
}

// -----------------------------------------------------------------
// URL parsing
// -----------------------------------------------------------------

// Parse `url` into (host, port, path, use_tls), `path` being the request
// target: the path and the query, without the fragment.
//   https://foo.example/bar  →  host="foo.example" port=443 path="/bar" use_tls=1
//   http://foo:8080/         →  host="foo"         port=8080 path="/"   use_tls=0
//   http://foo:8080?q=1#f    →  host="foo"         port=8080 path="/?q=1"
// Returns 1 on success, 0 on malformed input. The path is copied whole or
// refused, never cut: a path cut to the buffer was sent anyway and answered
// for the wrong thing (#2674).
int parse_url(const char* url, char* host, size_t host_size,
                     int* port, char* path, size_t path_size, int* use_tls) {
    if (!url || !host || !port || !use_tls || host_size == 0 ||
        (path && path_size == 0)) return 0;

    const char* start;
    *use_tls = 0;

    if (strncmp(url, "http://", 7) == 0) {
        start = url + 7;
        *port = 80;
    } else if (strncmp(url, "https://", 8) == 0) {
        start = url + 8;
        *port = 443;
        *use_tls = 1;
    } else {
        /* No scheme is no URL. This used to read as plain HTTP on port 80,
         * so http.get("api.example.com/token") went out in cleartext with
         * nothing to say the program had not asked for that; CodeQL's
         * cpp/non-https-url found the same default in
         * http_resolve_location. The caller says which it means. */
        return 0;
    }

    /* The authority ends at the path, the query or the fragment, whichever
     * comes first. An IPv6 host is bracketed ("[::1]:8443") and comes back
     * without the brackets; every user of `host` (the resolver, SNI, the
     * sandbox resource, the Host header) wants it bare or brackets it again
     * itself. */
    size_t alen = aether_url_authority_len(start);
    const char* port_at = NULL;
    size_t port_len = 0;
    if (aether_addr_split_authority(start, alen, host, host_size, &port_at, &port_len) != 0)
        return 0;
    /* The whole port, digits only, in 1..65535: atoi read "80abc" as 80 and
     * passed 65616 to a resolver that may keep only its low 16 bits, which
     * is port 80 again (#3520). */
    if (port_at && (*port = http_parse_port(port_at, port_len)) < 0) return 0;
    if (path && !aether_url_request_target(path, path_size, start + alen)) return 0;

    return 1;
}

int parse_url_alloc(const char* url, char* host, size_t host_size,
                    int* port, char** path_out, int* use_tls) {
    if (!path_out) return 0;
    *path_out = NULL;
    if (!url) return 0;
    /* The target is a tail of the URL, with a "/" before it when its path is
     * empty: never more than the URL and one byte. */
    size_t cap = strlen(url) + 2;
    char* path = (char*)malloc(cap);
    if (!path) return 0;
    if (!parse_url(url, host, host_size, port, path, cap, use_tls)) {
        free(path);
        return 0;
    }
    *path_out = path;
    return 1;
}

// -----------------------------------------------------------------
// Windows trust anchors, the same for both HTTPS clients (#2675)
// -----------------------------------------------------------------
//
// In aether_tls_trust.c (#3426), which the pure-Aether client reads too,
// without linking this file.
#include "aether_tls_trust.h"

// -----------------------------------------------------------------
// OpenSSL context: lazy init, shared across all HTTPS calls
// -----------------------------------------------------------------

#ifdef AETHER_HAS_OPENSSL

static _Atomic(SSL_CTX*) g_ssl_ctx;

/* The key exchange policy (aether_cryptography.c), applied to one OpenSSL
 * connection, client or server: KX_PQ keeps only groups with ML-KEM in them,
 * KX_PQ1024 only CNSA 2.0's ML-KEM-1024 ones, and either needs TLS 1.3 (1.2
 * has no ML-KEM group). Per connection rather than per SSL_CTX, so a context
 * made before the policy was set (the client's is cached for the process)
 * cannot carry an older policy into a new connection. An OpenSSL without
 * these groups (before 3.5, LibreSSL) refuses the list, and the connection
 * is refused with it: a policy is never quietly dropped. 0, or -1 and why. */
int aether_tls_kx_policy_client(void);
int aether_tls_kx_policy_server(void);
int aether_tls_kx_apply(SSL* ssl, int policy, const char** why) {
    const char* groups = NULL;
    if (policy == 1) groups = "X25519MLKEM768:SecP256r1MLKEM768:SecP384r1MLKEM1024:MLKEM768:MLKEM1024";
    else if (policy == 2) groups = "SecP384r1MLKEM1024:MLKEM1024";
    else return 0;
    if (SSL_set_min_proto_version(ssl, TLS1_3_VERSION) != 1) {
        *why = "the key exchange policy needs TLS 1.3, which this OpenSSL cannot set";
        return -1;
    }
    ERR_clear_error();
    if (SSL_set1_groups_list(ssl, groups) != 1) {
        ERR_clear_error();
        *why = policy == 1
            ? "the key exchange policy KX_PQ needs ML-KEM groups, which this OpenSSL does not have (OpenSSL 3.5 or later)"
            : "the key exchange policy KX_PQ1024 needs the ML-KEM-1024 groups, which this OpenSSL does not have (OpenSSL 3.5 or later)";
        return -1;
    }
    return 0;
}

/* An OpenSSL client write to a peer that has gone raises SIGPIPE, which ends
 * a process that has not ignored it (the HTTP server does; a client need
 * not). OpenSSL writes a socket with write(), so std.net's MSG_NOSIGNAL never
 * reaches it, and a server that hung up during the handshake (one whose key
 * exchange policy the client could not meet) killed the client with no word.
 * macOS and the BSDs carry the refusal on the socket (SO_NOSIGPIPE, set on
 * the fd before OpenSSL has it); elsewhere SIGPIPE is blocked in this thread
 * around each OpenSSL call that may write, and one it raised is taken off
 * the queue before the mask is restored, as curl does. The write then fails
 * with EPIPE, an error the caller reports. */
#if !defined(_WIN32)
#include <signal.h>
#endif
void aether_tls_fd_no_sigpipe(int fd) {
#if defined(SO_NOSIGPIPE)
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#else
    (void)fd;
#endif
}
#if !defined(_WIN32) && !defined(SO_NOSIGPIPE)
#define AE_TLS_PIPE_GUARD 1
typedef struct { sigset_t old; int was_pending; } AeTlsPipeGuard;
static void aether_tls_pipe_block(AeTlsPipeGuard* g) {
    sigset_t s, pend;
    sigemptyset(&s);
    sigaddset(&s, SIGPIPE);
    sigemptyset(&pend);
    sigpending(&pend);
    g->was_pending = sigismember(&pend, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &s, &g->old);
}
static void aether_tls_pipe_restore(AeTlsPipeGuard* g) {
    if (!g->was_pending) {
        sigset_t s, pend;
        sigemptyset(&s);
        sigaddset(&s, SIGPIPE);
        sigemptyset(&pend);
        if (sigpending(&pend) == 0 && sigismember(&pend, SIGPIPE)) {
            struct timespec zero = { 0, 0 };
            while (sigtimedwait(&s, NULL, &zero) < 0 && errno == EINTR) {}
        }
    }
    pthread_sigmask(SIG_SETMASK, &g->old, NULL);
}
#define AE_TLS_PIPE_BLOCK AeTlsPipeGuard ae_pipe_guard_; aether_tls_pipe_block(&ae_pipe_guard_)
#define AE_TLS_PIPE_RESTORE aether_tls_pipe_restore(&ae_pipe_guard_)
#else
#define AE_TLS_PIPE_BLOCK do {} while (0)
#define AE_TLS_PIPE_RESTORE do {} while (0)
#endif

/* SSL_connect and SSL_write with SIGPIPE held off, for the WebSocket client
 * in aether_http_server.c (which shares this file's client CTX). */
int aether_tls_connect_nopipe(SSL* ssl) {
    AE_TLS_PIPE_BLOCK;
    int r = SSL_connect(ssl);
    AE_TLS_PIPE_RESTORE;
    return r;
}
int aether_tls_write_nopipe(SSL* ssl, const void* buf, int len) {
    AE_TLS_PIPE_BLOCK;
    int r = SSL_write(ssl, buf, len);
    AE_TLS_PIPE_RESTORE;
    return r;
}

#ifdef _WIN32
/* One certificate of the ROOT store into the context's X509_STORE. One that
 * OpenSSL cannot parse, or that is there already, is passed over. */
static void x509_store_add_der(const unsigned char* der, size_t len, void* arg) {
    const unsigned char* p = der;
    X509* x = d2i_X509(NULL, &p, (long)len);
    if (!x) return;
    X509_STORE_add_cert((X509_STORE*)arg, x);
    X509_free(x);
}

// The trust anchors on Windows, which OpenSSL has no useful default for there,
// chosen as the pure-Aether client chooses them (see "Windows trust anchors"
// above): when SSL_CERT_FILE or SSL_CERT_DIR is set, what they name and
// nothing else; otherwise every certificate of the ROOT system store and the
// first bundle file of the shared list. Returns 1 when anything was loaded.
//
// An SSL_CERT_FILE that did not load used to fall through to the bundle
// files, while the pure client failed closed on it; now both fail closed.
static int load_windows_trust(SSL_CTX* ctx) {
    const char* file = getenv("SSL_CERT_FILE");
    const char* dir = getenv("SSL_CERT_DIR");
    if (file && !file[0]) file = NULL;
    if (dir && !dir[0]) dir = NULL;
    int loaded = 0;
    if (file || dir) {
        if (file && SSL_CTX_load_verify_locations(ctx, file, NULL) == 1) loaded = 1;
        if (dir && SSL_CTX_load_verify_locations(ctx, NULL, dir) == 1) loaded = 1;
    } else {
        loaded = aether_tls_windows_root_store_each(x509_store_add_der, SSL_CTX_get_cert_store(ctx)) > 0;
        char bundle[MAX_PATH + 64];
        if (aether_tls_windows_ca_bundle(bundle, sizeof(bundle))[0] &&
            SSL_CTX_load_verify_locations(ctx, bundle, NULL) == 1) loaded = 1;
    }
    /* What failed to load (a duplicate, a missing file) is no error of any
     * request, and must not be reported as the cause of one later. */
    ERR_clear_error();
    return loaded;
}
#endif  // _WIN32

/* Security level 2 at least (#3312): RSA, DSA and DH keys of 2048 bits or
 * more and elliptic curves of 224 bits or more, in the certificate chain and
 * the handshake, whatever level the distribution configures (OpenSSL's own
 * default, level 1, accepts RSA-1024; Debian and Ubuntu raise it to 2). A
 * system set higher stays higher. The pure-Aether TLS backend refuses the
 * same keys, so which backend a program runs on does not change which peers
 * it accepts. */
static void tls_min_security_level(SSL_CTX* ctx) {
#if !defined(LIBRESSL_VERSION_NUMBER) || LIBRESSL_VERSION_NUMBER >= 0x3060000fL
    if (SSL_CTX_get_security_level(ctx) < 2) SSL_CTX_set_security_level(ctx, 2);
#else
    (void)ctx;
#endif
}

// Get (or lazily create) the shared SSL_CTX. Benign race on first call —
// compare-exchange ensures at most one SSL_CTX is installed even if two
// threads reach here simultaneously. Returns NULL on OpenSSL error.
//
// Not static: the WebSocket client in aether_http_server.c dials wss:// with
// the same trust setup. Sharing this rather than building a second client CTX
// there keeps one place where the trust store is decided -- the Windows trust
// anchors above were hard enough to get right once (#1107, #1110, #2675) that
// a second copy would be a liability. The caller must NOT free it; the CTX is
// process-wide and outlives any one connection.
static SSL_CTX* get_ssl_ctx(void);
SSL_CTX* aether_http_client_ssl_ctx(void) { return get_ssl_ctx(); }

static SSL_CTX* get_ssl_ctx(void) {
    SSL_CTX* ctx = atomic_load(&g_ssl_ctx);
    if (ctx) return ctx;

    ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) return NULL;
    tls_min_security_level(ctx);
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);

#ifdef _WIN32
    // Windows OpenSSL builds typically have no compiled-in CA path: the
    // anchors are the ones load_windows_trust finds. Only when it finds none
    // (an empty store and no bundle file) does the default-paths call get a
    // turn, for a build whose compiled-in OPENSSLDIR does hold certificates.
    if (!load_windows_trust(ctx)) {
        SSL_CTX_set_default_verify_paths(ctx);
    }
#else
    // Linux/macOS: the system trust store lives at the path OpenSSL was
    // compiled with — /etc/ssl/certs and the macOS keychain bridge.
#ifdef LIBRESSL_VERSION_NUMBER
    // LibreSSL (OpenBSD's libcrypto) does not read SSL_CERT_FILE or
    // SSL_CERT_DIR in SSL_CTX_set_default_verify_paths, where OpenSSL does and
    // the pure-Aether client does. Name them here, with the same rule: when
    // either is set it is the whole store, and one that cannot be loaded
    // leaves no anchors, so the handshake fails closed.
    const char* env_file = getenv("SSL_CERT_FILE");
    const char* env_dir = getenv("SSL_CERT_DIR");
    if (env_file && !env_file[0]) env_file = NULL;
    if (env_dir && !env_dir[0]) env_dir = NULL;
    if (env_file || env_dir) {
        if (env_file) SSL_CTX_load_verify_locations(ctx, env_file, NULL);
        if (env_dir) SSL_CTX_load_verify_locations(ctx, NULL, env_dir);
        ERR_clear_error();
    } else {
        SSL_CTX_set_default_verify_paths(ctx);
    }
#else
    SSL_CTX_set_default_verify_paths(ctx);
#endif
#endif

    SSL_CTX* expected = NULL;
    if (!atomic_compare_exchange_strong(&g_ssl_ctx, &expected, ctx)) {
        SSL_CTX_free(ctx);
        ctx = expected;
    }
    return ctx;
}

// Flush OpenSSL's error queue into a newly allocated string. Used only
// on error paths to surface the underlying OpenSSL reason.
static char* ssl_err_string(const char* prefix) {
    unsigned long err = ERR_get_error();
    const char* detail = err ? ERR_reason_error_string(err) : NULL;
    size_t plen = strlen(prefix);
    size_t dlen = detail ? strlen(detail) : 0;
    char* msg = (char*)malloc(plen + (dlen ? dlen + 3 : 0) + 1);
    if (!msg) return NULL;
    memcpy(msg, prefix, plen);
    if (dlen) {
        memcpy(msg + plen, ": ", 2);
        memcpy(msg + plen + 2, detail, dlen);
        msg[plen + 2 + dlen] = '\0';
    } else {
        msg[plen] = '\0';
    }
    return msg;
}

#endif // AETHER_HAS_OPENSSL

// -----------------------------------------------------------------
// Transport abstraction
//
// `Transport` wraps either a raw socket or an SSL* connection so the
// request/response loop doesn't need to branch on protocol everywhere.
// send/recv callbacks match the BSD socket signatures so plaintext
// paths can use them as-is.
// -----------------------------------------------------------------


static int transport_send(Transport* t, const void* buf, int len) {
#ifdef AETHER_HAS_OPENSSL
    if (t->ssl) {
        /* An empty error queue, as transport_recv leaves it: a failed write
         * is classified by SSL_get_error too (http_io_failure_kind). */
        ERR_clear_error();
        AE_TLS_PIPE_BLOCK;
        int n = SSL_write(t->ssl, buf, len);
        AE_TLS_PIPE_RESTORE;
        return n;
    }
#endif
    if (t->pure_tls) return pt_client_send(t->pure_tls, buf, len);
    /* EPIPE, not SIGPIPE, for a peer that has gone (a pooled connection
     * the server closed): Linux per send, macOS and the BSDs on the socket
     * (SO_NOSIGPIPE, where a Unix-socket dial sets it). */
#if defined(MSG_NOSIGNAL)
    return (int)send(t->sockfd, buf, len, MSG_NOSIGNAL);
#else
    return (int)send(t->sockfd, buf, len, 0);
#endif
}

static int transport_recv(Transport* t, void* buf, int len) {
#ifdef AETHER_HAS_OPENSSL
    if (t->ssl) {
        /* SSL_get_error answers by this thread's error queue, which must be
         * empty before the call it is asked about (http_io_failure_kind,
         * #3846): an entry left by anything earlier reads as this read's. */
        ERR_clear_error();
        return SSL_read(t->ssl, buf, len);
    }
#endif
    if (t->pure_tls) return pt_client_recv(t->pure_tls, buf, len);
    return (int)recv(t->sockfd, buf, len, 0);
}

static void transport_close(Transport* t) {
    /* A retired connection takes its kept receive buffer with it (#2160). */
    if (t->rxbuf) {
        aether_caps_free(t->rxbuf, t->rxcap);
        t->rxbuf = NULL;
        t->rxcap = 0;
    }
#ifdef AETHER_HAS_OPENSSL
    if (t->ssl) {
        {
            AE_TLS_PIPE_BLOCK;
            SSL_shutdown(t->ssl);
            AE_TLS_PIPE_RESTORE;
        }
        SSL_free(t->ssl);
        t->ssl = NULL;
    }
    /* Free the per-request CTX (set_cafile pin) AFTER the SSL that used it. */
    if (t->owned_ctx) {
        SSL_CTX_free(t->owned_ctx);
        t->owned_ctx = NULL;
    }
#endif
    /* The pure connection owns the socket once the handshake succeeds, so it
     * closes the fd itself; clearing sockfd here stops the close() below from
     * closing a descriptor twice (and, worse, one the process may have already
     * reused). */
    if (t->pure_tls) {
        pt_client_close(t->pure_tls);
        t->pure_tls = NULL;
        t->sockfd = -1;
    }
    if (t->sockfd >= 0) {
        close(t->sockfd);
        t->sockfd = -1;
    }
}

// -----------------------------------------------------------------
// Streaming response bodies (#1004)
//
// A streaming response keeps its transport open after the header block
// and delivers the body incrementally, so a multi-megabyte download never
// materialises whole in memory: peak usage is one read window plus the
// small `pending` buffer, not O(Content-Length). The HttpStream carries
// the open transport, the body framing (Content-Length, chunked, or
// read-until-close), and `pending` — raw socket bytes already read but not
// yet decoded/delivered (the over-read past the header terminator, and
// chunk-framing bytes that straddle recv boundaries).
// -----------------------------------------------------------------

struct HttpStream {
    Transport t;
    int  chunked;             /* Transfer-Encoding: chunked */
    int  read_until_close;    /* no Content-Length and not chunked: body ends at EOF */
    long long content_remaining; /* Content-Length framing: undelivered body bytes */
    /* chunked decode state machine: 0=read size line, 1=deliver chunk data,
     * 2=consume the CRLF that trails a chunk's data, 3=read the trailer
     * section after the last chunk. */
    int  chunk_state;
    long long chunk_remaining; /* chunked: undelivered payload bytes in current chunk */
    int  eof;                 /* body fully delivered (nothing more will arrive) */
    int  err;                 /* transport error mid-body */
    char* pending;            /* raw bytes read from transport, not yet consumed */
    int   pending_pos;
    int   pending_len;
    int   pending_cap;
};

// -----------------------------------------------------------------
// Connection owners: an idle pool per owner (#1653)
//
// HTTP/1.1 connections are persistent, and a client that closes after every
// response pays a TCP handshake (and a TLS handshake) per request. Measured
// against nginx, that churn was the whole of std.http.server.lb's 3.7x deficit
// and its 8% dropped requests: the proxy dialled its upstream once per
// request.
//
// Who may reuse a connection is the owner's to say, not the process's. The
// pool used to be one per process, keyed by origin, so a connection one
// caller had authenticated served the next request from anyone in the
// program: NTLM and Negotiate authenticate the CONNECTION, and a recording
// proxy forwarding for several clients sent an anonymous client's request as
// the user another client had logged in (servirtium-vcr, 2026-11-23). Now a
// pool is a value, HttpClientPool, made by http_client_pool_new_raw and
// handed to each request that may share its connections
// (http_request_set_pool_raw). A request with no pool has a connection of
// its own, closed after its response. A pinned pool
// (http_client_pool_new_pinned_raw) holds at most one connection and never
// lets it expire, so a sequence of requests through it rides one connection:
// what a proxy needs to mirror one client connection upstream.
//
// A connection is only returned to its pool when the response framing was
// definite (Content-Length or chunked) and neither side asked to close, so
// nothing is ever reused when the connection itself was the message
// delimiter. Within a pool, entries are keyed by everything that makes two
// connections non-interchangeable: origin, the proxy actually dialled, TLS,
// and the verification the caller asked for. A pooled socket the peer closed
// while idle is indistinguishable from a live one until it is used, so the
// request path retries once on a fresh connection when a reused one fails
// before any response byte arrives.
//
// One pool may be used from several threads at once: its list is under its
// own lock, and a connection is out of the list while a request has it, so
// no two requests ever hold the same connection.
// -----------------------------------------------------------------

#define HTTP_POOL_KEY_MAX 512

typedef struct HttpIdleConn {
    Transport t;
    char      key[HTTP_POOL_KEY_MAX];
    int64_t   idle_since_ms;
    struct HttpIdleConn* next;
} HttpIdleConn;

struct HttpClientPool {
#if defined(AETHER_NO_THREADING)
    /* A cooperative build's mutex is a no-op, and with task contexts several
     * tasks may send through one pool at once, so the pool takes a real
     * lock: the context lock, whose waiter relaxes through the port
     * (aether_frames.h). Held only for list work and the closes of expired
     * entries. */
    atomic_flag     flag;
#else
    pthread_mutex_t mutex;
#endif
    HttpIdleConn*   head;
    int             count;
    int             enabled;
    int             max_idle;
    int             max_per_key;
    /* How long an unused connection is kept; 0 keeps it until it is used,
     * cleared or the pool is freed (a pinned pool's setting). */
    int64_t         idle_ms;
    /* When the oldest pooled connection becomes eligible for expiry, or
     * INT64_MAX when there is nothing to expire (#1719).
     *
     * Taking and putting both swept the whole idle list on every request,
     * under the pool lock. With the default 15s idle window and a proxy
     * reusing its upstreams continuously, that sweep frees nothing on the
     * overwhelming majority of calls. Tracking the earliest deadline lets
     * both skip the walk until that time arrives. A lower bound, not an
     * exact answer: a stale-early value costs one redundant sweep, never a
     * missed expiry. */
    int64_t         next_expiry_ms;
    /* Receive buffers requests through this pool allocated from nothing
     * (#2160); see http_client_pool_rx_buffer_allocs_raw. */
    atomic_llong    rx_fresh_allocs;
    /* A pinned pool (http_client_pool_new_pinned_raw), and whether a request
     * through it is in flight (http_send_raw). */
    int             pinned;
    atomic_int      busy;
};

#if defined(AETHER_NO_THREADING)
#include "../../runtime/actors/aether_frames.h"   /* aether_context_lock */
#define http_pool_enter(p) aether_context_lock(&(p)->flag)
#define http_pool_leave(p) aether_context_unlock(&(p)->flag)
#else
#define http_pool_enter(p) pthread_mutex_lock(&(p)->mutex)
#define http_pool_leave(p) pthread_mutex_unlock(&(p)->mutex)
#endif

static int64_t http_now_ms(void) { return (int64_t)http_clock_ms(); }

static HttpClientPool* http_pool_make(int max_idle, int max_per_key, int64_t idle_ms) {
    HttpClientPool* p = (HttpClientPool*)calloc(1, sizeof(HttpClientPool));
    if (!p) return NULL;
#if defined(AETHER_NO_THREADING)
    atomic_flag_clear(&p->flag);
#else
    if (pthread_mutex_init(&p->mutex, NULL) != 0) { free(p); return NULL; }
#endif
    p->enabled = 1;
    p->max_idle = max_idle;
    p->max_per_key = max_per_key;
    p->idle_ms = idle_ms;
    p->next_expiry_ms = INT64_MAX;
    atomic_init(&p->rx_fresh_allocs, 0);
    atomic_init(&p->busy, 0);
    return p;
}

/* A client's pool: up to 64 idle connections, 8 to one origin, each kept
 * 15 s unused. */
HttpClientPool* http_client_pool_new_raw(void) {
    return http_pool_make(64, 8, 15000);
}

/* One connection, kept until it is used, cleared or freed. */
HttpClientPool* http_client_pool_new_pinned_raw(void) {
    HttpClientPool* p = http_pool_make(1, 1, 0);
    if (p) p->pinned = 1;
    return p;
}

/* Everything that makes two connections non-interchangeable: the origin, the
 * endpoint actually dialled (proxy or origin), TLS and which backend carries
 * it (`use_tls` is 0 plain, 1 OpenSSL, 2 pure-Aether), and the verification the
 * caller asked for (`verify`: http_req_verify_mode's bits). A connection
 * opened with a pinned CA, with verification off or with partial chains
 * trusted must never be handed to a request that did not ask for that. */
static void http_pool_key(char* out, size_t n, const char* host, int port,
                          int use_tls, const char* dial_host, int dial_port,
                          int verify, const char* cafile) {
    const char* h  = host      ? host      : "";
    const char* dh = dial_host ? dial_host : "";
    const char* ca = cafile    ? cafile    : "";
    size_t hl = strlen(h), dhl = strlen(dh), cal = strlen(ca);

    /* This string is the pool's identity for a connection, so the bytes have
     * to be exactly what the format produced. Anything that would not fit, or
     * a port that is not a plain number, goes back through snprintf rather
     * than being rendered differently here. */
    if (port < 0 || dial_port < 0 || hl + dhl + cal + 48 > n) {
        snprintf(out, n, "%s:%d|%s:%d|%d|%d|%s",
                 h, port, dh, dial_port,
                 use_tls, verify & 3, ca);
        return;
    }

    char* p = out;
    memcpy(p, h, hl); p += hl;
    *p++ = ':';
    p += http_write_dec(p, (unsigned long long)port);
    *p++ = '|';
    memcpy(p, dh, dhl); p += dhl;
    *p++ = ':';
    p += http_write_dec(p, (unsigned long long)dial_port);
    *p++ = '|';
    *p++ = (char)('0' + (use_tls >= 0 && use_tls <= 9 ? use_tls : 1));
    *p++ = '|';
    *p++ = (char)('0' + (verify & 3));
    *p++ = '|';
    memcpy(p, ca, cal); p += cal;
    *p = '\0';
}

/* Caller holds the lock. Drops every entry idle past the timeout.
 *
 * Returns immediately when the earliest deadline is still in the future, which
 * is the common case on a busy proxy -- see next_expiry_ms. When it does
 * sweep, it recomputes that watermark from the survivors. */
static void http_pool_expire_locked(HttpClientPool* p, int64_t now) {
    if (p->idle_ms <= 0 || now < p->next_expiry_ms) return;

    int64_t earliest = INT64_MAX;
    HttpIdleConn** link = &p->head;
    while (*link) {
        HttpIdleConn* c = *link;
        if (now - c->idle_since_ms >= p->idle_ms) {
            *link = c->next;
            p->count--;
            transport_close(&c->t);
            free(c);
            continue;
        }
        int64_t due = c->idle_since_ms + p->idle_ms;
        if (due < earliest) earliest = due;
        link = &c->next;
    }
    p->next_expiry_ms = earliest;
}

/* Take an idle connection for `key` from `p`, newest first (the most recently
 * used is the one the peer is least likely to have closed). Returns 1 on a
 * hit. No pool, no hit. */
static int http_pool_take(HttpClientPool* p, const char* key, Transport* out) {
    if (!p) return 0;
    int found = 0;
    http_pool_enter(p);
    if (p->enabled) {
        http_pool_expire_locked(p, http_now_ms());
        HttpIdleConn** link = &p->head;
        while (*link) {
            HttpIdleConn* c = *link;
            if (strcmp(c->key, key) == 0) {
                *link = c->next;
                p->count--;
                *out = c->t;
                free(c);
                found = 1;
                break;
            }
            link = &c->next;
        }
    }
    http_pool_leave(p);
    return found;
}

/* Has the peer closed this idle connection, or sent on it, while it sat in
 * the pool (#3824)? An idle connection has nothing to say, so readable is
 * the end, a reset, or bytes no request asked for; any of them makes it unfit
 * to carry a request. Asked without waiting: a poll that finds it readable,
 * then a one-byte peek, so a connection that is merely quiet costs one poll.
 *
 * This is how a request that may not be sent twice gets a pooled connection
 * at all. Its failure at the read is not retried, because the upstream may
 * have taken it whole before the connection ended; without the check, an
 * upstream that closed an idle connection a while ago would turn the next
 * POST into a 502 where a fresh dial answers it. Go's transport does the
 * same with its reader on idle connections (errServerClosedIdle). A close
 * between this check and the write still loses that request, and is the
 * upstream's to answer: RFC 9110 9.2.2 leaves no other choice. */
static int http_idle_conn_closed(const Transport* t) {
    if (t->sockfd < 0) return 1;
#ifdef _WIN32
    /* One socket, so Winsock's fd_set (an array of handles, not a bitmap)
     * has no FD_SETSIZE hazard. */
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET((SOCKET)t->sockfd, &rfds);
    struct timeval tv = { 0, 0 };
    if (select(t->sockfd + 1, &rfds, NULL, NULL, &tv) <= 0) return 0;
    char b;
    int n = recv((SOCKET)t->sockfd, &b, 1, MSG_PEEK);
    if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK) return 0;
#else
    struct pollfd p = { .fd = t->sockfd, .events = POLLIN, .revents = 0 };
    if (poll(&p, 1, 0) <= 0) return 0;
    char b;
    ssize_t n = recv(t->sockfd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
#endif
    return 1;
}

/* http_pool_take for a request that may not be sent twice: each connection
 * taken is checked first (http_idle_conn_closed), and one the peer has closed
 * is closed here and the next one taken, as it would have failed the same
 * way. */
static int http_pool_take_open(HttpClientPool* p, const char* key, Transport* out) {
    while (http_pool_take(p, key, out)) {
        if (!http_idle_conn_closed(out)) return 1;
        transport_close(out);
    }
    return 0;
}

/* Hand a still-usable connection back to `p`. Takes ownership either way: with
 * no pool, or over the caps, it is closed here rather than returned to the
 * caller to close. */
static void http_pool_put(HttpClientPool* p, const char* key, Transport* t) {
    if (!p || t->sockfd < 0) {
        transport_close(t);
        return;
    }
    HttpIdleConn* c = (HttpIdleConn*)malloc(sizeof(HttpIdleConn));
    if (!c) {
        transport_close(t);
        return;
    }
    int64_t now = http_now_ms();
    http_pool_enter(p);
    if (!p->enabled) {
        http_pool_leave(p);
        free(c);
        transport_close(t);
        return;
    }
    http_pool_expire_locked(p, now);
    /* Only whether the per-key cap is REACHED matters, not the exact count, so
     * stop at the cap instead of walking to the end -- and skip the walk
     * entirely when the global cap already rejects this connection. The
     * per-key cap cannot bind when it is at or above the global cap: the
     * entries sharing a key are a subset of the pool. Under a proxy the two
     * caps are equal, and skipping the walk there is what keeps this loop
     * from growing with the pool (strcmp was 1.9% of the proxy's profile). */
    int per_key = 0;
    if (p->count < p->max_idle && p->max_per_key < p->max_idle) {
        for (HttpIdleConn* e = p->head; e; e = e->next) {
            if (strcmp(e->key, key) == 0 && ++per_key >= p->max_per_key)
                break;
        }
    }
    if (p->count >= p->max_idle || per_key >= p->max_per_key) {
        http_pool_leave(p);
        free(c);
        transport_close(t);
        return;
    }
    c->t = *t;
    /* A bounded copy, not a formatted one: this runs once per proxied
     * request, and snprintf put 15% of this path's last-level write misses
     * in vfprintf. Truncation behaves as the format did. */
    size_t kl = strlen(key);
    if (kl >= sizeof(c->key)) kl = sizeof(c->key) - 1;
    memcpy(c->key, key, kl);
    c->key[kl] = '\0';
    c->idle_since_ms = now;
    c->next = p->head;
    p->head = c;
    p->count++;
    /* On an empty pool the watermark is INT64_MAX, and this entry is now the
     * only deadline there is. Lowering it here is what re-arms the sweep. */
    if (p->idle_ms > 0 && c->idle_since_ms + p->idle_ms < p->next_expiry_ms)
        p->next_expiry_ms = c->idle_since_ms + p->idle_ms;
    http_pool_leave(p);
    /* The pool entry owns everything the Transport did now, so the
     * caller's copy must stop pointing at any of it: a later
     * transport_close on the caller's struct would otherwise close the
     * socket or free the kept receive buffer (#2160) out from under
     * the pooled connection -- a double free the next take would
     * then walk into. */
    t->sockfd = -1;
    t->rxbuf = NULL;
    t->rxcap = 0;
#ifdef AETHER_HAS_OPENSSL
    t->ssl = NULL;
    t->owned_ctx = NULL;
#endif
}

/* Close and drop every idle connection `pool` holds. Its settings stay. */
void http_client_pool_clear_raw(HttpClientPool* pool) {
    if (!pool) return;
    http_pool_enter(pool);
    HttpIdleConn* c = pool->head;
    pool->head = NULL;
    pool->count = 0;
    pool->next_expiry_ms = INT64_MAX;   /* nothing left to expire */
    http_pool_leave(pool);
    while (c) {
        HttpIdleConn* next = c->next;
        transport_close(&c->t);
        free(c);
        c = next;
    }
}

/* Close every connection `pool` holds and free it. A request still in flight
 * through it must have returned first: its connection goes back to the pool
 * it was sent through. */
void http_client_pool_free_raw(HttpClientPool* pool) {
    if (!pool) return;
    http_client_pool_clear_raw(pool);
#if !defined(AETHER_NO_THREADING)
    pthread_mutex_destroy(&pool->mutex);
#endif
    free(pool);
}

/* The pool's current caps, for reporting and for tests that need to know
 * whether mounting a proxy resized it. */
void http_client_pool_caps_raw(HttpClientPool* pool, int* max_idle, int* max_per_host) {
    if (!pool) {
        if (max_idle) *max_idle = 0;
        if (max_per_host) *max_per_host = 0;
        return;
    }
    http_pool_enter(pool);
    if (max_idle)     *max_idle = pool->max_idle;
    if (max_per_host) *max_per_host = pool->max_per_key;
    http_pool_leave(pool);
}

/* Size a pool for a reverse proxy rather than for a client.
 *
 * A client's caps suit a program fetching pages: a few connections per host,
 * since holding more would waste descriptors it will never use. A reverse
 * proxy is the opposite. Every request in flight holds one upstream
 * connection and returns it on completion, so a proxy serving N concurrent
 * requests needs about N of them; with the client default of 8 per host,
 * every connection past the eighth was closed on release and dialled again.
 *
 * That churn was not visible as CPU in any profile. It showed up as TCP
 * segments: 5.61 per request against nginx's 4.02, with a TIME_WAIT socket
 * created every sixth request.
 *
 * The size comes from the descriptor budget rather than a constant, because
 * that is the resource being spent and it is what differs between a container
 * with 256 descriptors and a tuned host with a million. A quarter of the
 * budget leaves the rest for the connections being served. Caps are only ever
 * raised: an owner who has configured the pool deliberately keeps its
 * settings. */
void http_client_pool_size_for_proxy(HttpClientPool* pool) {
    if (!pool) return;
    int budget = 1024;
#if !defined(_WIN32)
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur > 0) {
        budget = (rl.rlim_cur > (rlim_t)INT_MAX) ? INT_MAX : (int)rl.rlim_cur;
    }
#endif
    int want = budget / 4;
    if (want < 64)   want = 64;
    if (want > 1024) want = 1024;

    http_pool_enter(pool);
    if (pool->enabled) {
        if (pool->max_idle < want)    pool->max_idle = want;
        /* One backend may legitimately take the whole pool: a proxy with a
         * single upstream is the ordinary case, and a per-host cap below the
         * total would reintroduce exactly the churn this removes. */
        if (pool->max_per_key < want) pool->max_per_key = want;
    }
    http_pool_leave(pool);
}

/* Reconfigure `pool`. `max_idle` 0 turns reuse off (and clears what is held);
 * `idle_ns` 0 keeps an unused connection until it is used or cleared;
 * negative values leave that setting untouched. */
const char* http_client_pool_configure_raw(HttpClientPool* pool, int max_idle,
                                           int max_per_host, int64_t idle_ns) {
    if (!pool) return "no pool";
    http_pool_enter(pool);
    if (max_idle >= 0) {
        pool->max_idle = max_idle;
        pool->enabled = max_idle > 0;
    }
    if (max_per_host >= 0) pool->max_per_key = max_per_host;
    if (idle_ns >= 0) {
        int64_t ms = idle_ns / 1000000LL;
        pool->idle_ms = idle_ns == 0 ? 0 : (ms > 0 ? ms : 1);
        /* The expiry watermark was derived from the PREVIOUS window, so
         * shortening the window would leave a deadline further out than the new
         * setting allows and delay every eviction. Force the next pool
         * operation to sweep and recompute it. */
        pool->next_expiry_ms = INT64_MIN;
    }
    int enabled = pool->enabled;
    http_pool_leave(pool);
    if (!enabled) http_client_pool_clear_raw(pool);
    return "";
}

/* How many receive buffers requests through `pool` have had to allocate from
 * nothing (#2160). A response read on a pooled connection that kept its
 * buffer does not count; one read on a fresh connection, or on one whose
 * buffer was not worth keeping, does. It is how the reuse is observed rather
 * than assumed: N requests over one pooled connection allocate once, and a
 * regression that drops the buffer again shows up as N. */
long long http_client_pool_rx_buffer_allocs_raw(HttpClientPool* pool) {
    return pool ? (long long)atomic_load(&pool->rx_fresh_allocs) : 0;
}

static void http_pool_note_rx_alloc(HttpClientPool* pool) {
    if (pool) atomic_fetch_add(&pool->rx_fresh_allocs, 1);
}

int http_client_pool_idle_count_raw(HttpClientPool* pool) {
    if (!pool) return 0;
    http_pool_enter(pool);
    int n = pool->count;
    http_pool_leave(pool);
    return n;
}

static void http_stream_free(struct HttpStream* s) {
    if (!s) return;
    transport_close(&s->t);
    free(s->pending);
    free(s);
}

/* Compact the unconsumed region to the front of `pending`, then read one more
 * window from the transport onto the end. Returns the unconsumed byte count
 * afterward: >0 = have data, 0 = clean EOF (nothing more will arrive),
 * -1 = transport error (sets s->err). */
static int stream_pump(struct HttpStream* s) {
    int avail = s->pending_len - s->pending_pos;
    if (s->pending_pos > 0) {
        if (avail > 0) memmove(s->pending, s->pending + s->pending_pos, (size_t)avail);
        s->pending_len = avail;
        s->pending_pos = 0;
    }
    if (s->pending_cap - s->pending_len < 8192) {
        int ncap = s->pending_cap ? s->pending_cap * 2 : 16384;
        while (ncap - s->pending_len < 8192) ncap *= 2;
        char* nb = (char*)realloc(s->pending, (size_t)ncap);
        if (!nb) { s->err = 1; return -1; }
        s->pending = nb;
        s->pending_cap = ncap;
    }
    int n = transport_recv(&s->t, s->pending + s->pending_len,
                           s->pending_cap - s->pending_len);
    if (n < 0) { s->err = 1; return -1; }
    if (n > 0) s->pending_len += n;
    return s->pending_len - s->pending_pos;  /* n==0 -> whatever remains buffered */
}

/* Consume the CRLF that ends a chunk's data at the current read position,
 * pumping if needed. Returns 1 on success, 0 on anything else, malformed
 * framing or EOF (sets s->err). A bare LF or a bare CR is refused, as the
 * buffered walk refuses it (http_chunked_walk, #3520): taking either for the
 * end of the data is reading one body two ways. */
static int stream_consume_crlf(struct HttpStream* s) {
    for (;;) {
        int avail = s->pending_len - s->pending_pos;
        if (avail >= 1 && s->pending[s->pending_pos] != '\r') { s->err = 1; return 0; }
        if (avail >= 2) {
            if (s->pending[s->pending_pos + 1] != '\n') { s->err = 1; return 0; }
            s->pending_pos += 2;
            return 1;
        }
        int r = stream_pump(s);
        if (r < 0) return 0;
        if (r == avail) { s->err = 1; return 0; }  /* EOF, no terminator */
    }
}

/* The longest chunk-size line or trailer line read. One with no end in sight
 * is refused rather than waited on. */
#define HTTP_CHUNK_LINE_MAX 1024

/* The trailer section after the last chunk, read to the empty line that ends
 * it, pumping as needed:
 *
 *     trailer-section = *( field-line CRLF ), then CRLF        RFC 9112 7.1
 *
 * by the buffered walk's rules (http_chunked_walk): each line at most
 * HTTP_CHUNK_LINE_MAX bytes, ending in CRLF, with no other CR. The fields are
 * not used, but where the section ends is where the body does. Returns 1 at
 * its end, 0 on malformed framing or EOF (sets s->err). The stream reader
 * used to take the CRLF after the last chunk and ignore the rest, so a
 * trailer line read as malformed framing and a bare LF ended the body. */
static int stream_read_trailers(struct HttpStream* s) {
    for (;;) {
        int start = s->pending_pos, avail = s->pending_len - s->pending_pos;
        const char* line = avail > 0 ? s->pending + start : NULL;
        const char* lf = line ? (const char*)memchr(line, '\n', (size_t)avail) : NULL;
        if (lf) {
            size_t n = (size_t)(lf - line);
            if (n > HTTP_CHUNK_LINE_MAX || n == 0 || line[n - 1] != '\r' ||
                memchr(line, '\r', n - 1)) {
                s->err = 1;
                return 0;
            }
            s->pending_pos = start + (int)n + 1;
            if (n == 1) return 1;
            continue;
        }
        if (avail > HTTP_CHUNK_LINE_MAX) { s->err = 1; return 0; }
        int r = stream_pump(s);
        if (r < 0) return 0;
        if (r == avail) { s->err = 1; return 0; }  /* EOF inside the trailers */
    }
}

/* The largest chunk size: one a size_t and a long long both hold. */
#define HTTP_CHUNK_SIZE_MAX ((uint64_t)INT64_MAX)

static int http_chunk_ws(char c) { return c == ' ' || c == '\t'; }

/* One chunk-size line, `n` bytes up to (not counting) its LF:
 *
 *     chunk-size [ chunk-ext ] CRLF                          RFC 9112 7.1
 *     chunk-ext  = *( BWS ";" BWS name [ BWS "=" BWS value ] )
 *     name = token, value = token / quoted-string
 *
 * 0 with the size in *size, or -1 for anything else (#3520). The client, its
 * stream reader and the server all read sizes here. The client and the
 * server walk the rest of a chunked body with http_chunked_walk, and the
 * stream reader, which reads as the bytes arrive, keeps to the same rules
 * (stream_consume_crlf, stream_read_trailers): a CRLF after each chunk's
 * data, and trailer lines to the empty line, each at most
 * HTTP_CHUNK_LINE_MAX bytes. So no two of them frame one body two ways. An
 * extension is read to its end rather than skipped to the LF, so a CR or a
 * stray byte inside one is refused instead of being somewhere a front end
 * and this reader disagree about the line. */
static int http_chunk_size_line(const char* line, size_t n, uint64_t* size) {
    if (n == 0 || line[n - 1] != '\r') return -1;
    n--;
    size_t i = 0;
    while (i < n && isxdigit((unsigned char)line[i])) i++;
    if (http_parse_count(line, i, 16, HTTP_CHUNK_SIZE_MAX, size) != 0) return -1;
    while (i < n) {
        while (i < n && http_chunk_ws(line[i])) i++;
        if (i == n || line[i] != ';') return -1;
        i++;
        while (i < n && http_chunk_ws(line[i])) i++;
        size_t name_at = i;
        while (i < n && http_tchar[(unsigned char)line[i]]) i++;
        if (i == name_at) return -1;
        size_t after_name = i;
        while (i < n && http_chunk_ws(line[i])) i++;
        if (i == n || line[i] != '=') { i = after_name; continue; }
        i++;
        while (i < n && http_chunk_ws(line[i])) i++;
        if (i < n && line[i] == '"') {
            /* quoted-string: qdtext / quoted-pair, then the closing quote. */
            i++;
            for (;;) {
                if (i == n) return -1;
                unsigned char c = (unsigned char)line[i];
                if (c == '"') { i++; break; }
                if (c == '\\') {
                    if (++i == n) return -1;
                    c = (unsigned char)line[i];
                    if (c != '\t' && (c < 0x20 || c == 0x7f)) return -1;
                } else if (c != '\t' && (c < 0x20 || c == 0x7f)) {
                    return -1;
                }
                i++;
            }
        } else {
            size_t value_at = i;
            while (i < n && http_tchar[(unsigned char)line[i]]) i++;
            if (i == value_at) return -1;
        }
    }
    return 0;
}

/* The chunked body at `buf`, `len` bytes of it read so far, walked with the
 * one grammar. 1 when all of it is there, with *frame_len the bytes it takes
 * (its trailer section and the CRLF that ends it included); 0 when more has
 * to arrive; -1 when it is not chunked framing. With `out`, the data of each
 * chunk is copied there as well and *out_len is the payload's length. When
 * more has to arrive, *out_len is the payload so far, what there is of the
 * chunk being read included (nothing is copied then): a response limit
 * counts it (#3750).
 *
 * Framing and decoding are this one walk, so the length a server buffers and
 * the bytes it then decodes cannot disagree: they did, when the framing check
 * read sizes with strtoll and the decoder with a loop of its own, and "0x5"
 * framed as five bytes decoded as the last chunk (#3520). */
static int http_chunked_walk_from(const char* buf, size_t len, size_t* frame_len,
                                  char* out, size_t* out_len,
                                  size_t* resume_off, size_t* resume_decoded) {
    /* With `resume_*`, the walk starts at the chunk boundary a previous call
     * on a shorter prefix of the same body reached (and `out` is NULL). */
    size_t off = resume_off ? *resume_off : 0;
    size_t oi = resume_decoded ? *resume_decoded : 0;
    for (;;) {
        const char* lf = (const char*)memchr(buf + off, '\n', len - off);
        if (!lf) {
            if (out_len) *out_len = oi;
            return len - off > HTTP_CHUNK_LINE_MAX ? -1 : 0;
        }
        size_t line_len = (size_t)(lf - (buf + off));
        uint64_t size = 0;
        if (line_len > HTTP_CHUNK_LINE_MAX ||
            http_chunk_size_line(buf + off, line_len, &size) != 0) return -1;
        off += line_len + 1;
        if (size == 0) break;
        if ((uint64_t)(len - off) < size + 2) {
            /* What is there of the CRLF after the data has to be one. */
            if ((uint64_t)(len - off) > size && buf[off + size] != '\r') return -1;
            if (out_len) {
                uint64_t have = (uint64_t)(len - off);
                *out_len = oi + (size_t)(have < size ? have : size);
            }
            return 0;
        }
        if (out) memcpy(out + oi, buf + off, (size_t)size);
        oi += (size_t)size;
        off += (size_t)size;
        if (buf[off] != '\r' || buf[off + 1] != '\n') return -1;
        off += 2;
        if (resume_off) *resume_off = off;
        if (resume_decoded) *resume_decoded = oi;
    }
    /* trailer-section = *( field-line CRLF ), then the CRLF that ends it. The
     * fields are not used, but where the section ends is framing, so each
     * line ends in CRLF and carries no CR of its own. */
    for (;;) {
        const char* lf = (const char*)memchr(buf + off, '\n', len - off);
        if (!lf) {
            if (out_len) *out_len = oi;
            return len - off > HTTP_CHUNK_LINE_MAX ? -1 : 0;
        }
        size_t line_len = (size_t)(lf - (buf + off));
        if (line_len > HTTP_CHUNK_LINE_MAX || line_len == 0 ||
            buf[off + line_len - 1] != '\r' ||
            memchr(buf + off, '\r', line_len - 1)) return -1;
        off += line_len + 1;
        if (line_len == 1) break;
    }
    *frame_len = off;
    if (out_len) *out_len = oi;
    return 1;
}

static int http_chunked_walk(const char* buf, size_t len, size_t* frame_len,
                             char* out, size_t* out_len) {
    return http_chunked_walk_from(buf, len, frame_len, out, out_len, NULL, NULL);
}

/* Parse a chunk-size line, pumping until its LF is available. Sets *out to
 * the parsed size and advances past the line. Returns 1 on success, 0 on
 * malformed framing / EOF (sets s->err). */
static int stream_read_chunk_size(struct HttpStream* s, long long* out) {
    for (;;) {
        /* find the LF in the unconsumed region */
        int start = s->pending_pos, end = s->pending_len, nl = -1;
        for (int i = start; i < end; i++) {
            if (s->pending[i] == '\n') { nl = i; break; }
        }
        if (nl >= 0) {
            uint64_t sz = 0;
            if (nl - start > HTTP_CHUNK_LINE_MAX ||
                http_chunk_size_line(s->pending + start, (size_t)(nl - start), &sz) != 0) {
                s->err = 1;
                return 0;
            }
            s->pending_pos = nl + 1;  /* consume through the LF */
            *out = (long long)sz;
            return 1;
        }
        if (end - start > HTTP_CHUNK_LINE_MAX) { s->err = 1; return 0; }
        int prev = s->pending_len - s->pending_pos;
        int r = stream_pump(s);
        if (r < 0) return 0;
        if (r == prev) { s->err = 1; return 0; }  /* EOF without a size line */
    }
}

/* Deliver up to `max` decoded body bytes into `out`. Returns bytes delivered
 * (>0), 0 at clean end-of-body, or -1 on transport / framing error. */
static int stream_read_decoded(struct HttpStream* s, char* out, int max) {
    if (s->err) return -1;
    if (s->eof) return 0;
    if (max <= 0) return 0;

    if (!s->chunked) {
        int avail = s->pending_len - s->pending_pos;
        if (avail == 0) {
            int r = stream_pump(s);
            if (r < 0) return -1;
            avail = s->pending_len - s->pending_pos;
            if (avail == 0) { s->eof = 1; return 0; }  /* EOF (or content-length short) */
        }
        int give = avail < max ? avail : max;
        if (!s->read_until_close && (long long)give > s->content_remaining)
            give = (int)s->content_remaining;
        memcpy(out, s->pending + s->pending_pos, (size_t)give);
        s->pending_pos += give;
        if (!s->read_until_close) {
            s->content_remaining -= give;
            if (s->content_remaining <= 0) s->eof = 1;
        }
        return give;
    }

    /* Chunked: run the state machine until `out` fills, the body ends, or
     * it has payload to give and the next step would wait on the transport.
     * A stream is read as it arrives: a followed log or an event feed sends
     * a chunk and then nothing until the next event, and a read that waited
     * for `max` bytes held the first event until enough others came. */
    int produced = 0;
    while (produced < max && !s->eof) {
        if (produced > 0) {
            int avail = s->pending_len - s->pending_pos;
            if (avail == 0) break;
            if (s->chunk_state == 2 && avail < 2) break;
            if (s->chunk_state == 0 &&
                !memchr(s->pending + s->pending_pos, '\n', (size_t)avail)) break;
            if (s->chunk_state == 3) break;
        }
        if (s->chunk_state == 3) {  /* the trailer section, after the last chunk */
            if (!stream_read_trailers(s)) return produced ? produced : -1;
            s->eof = 1;
            break;
        }
        if (s->chunk_state == 1) {  /* deliver chunk payload */
            if (s->chunk_remaining == 0) { s->chunk_state = 2; continue; }
            int avail = s->pending_len - s->pending_pos;
            if (avail == 0) {
                int r = stream_pump(s);
                if (r < 0) return produced ? produced : -1;
                avail = s->pending_len - s->pending_pos;
                if (avail == 0) { s->err = 1; return produced ? produced : -1; }  /* truncated */
            }
            int give = avail;
            if ((long long)give > s->chunk_remaining) give = (int)s->chunk_remaining;
            if (give > max - produced) give = max - produced;
            memcpy(out + produced, s->pending + s->pending_pos, (size_t)give);
            s->pending_pos += give;
            s->chunk_remaining -= give;
            produced += give;
            if (s->chunk_remaining == 0) s->chunk_state = 2;
            continue;
        }
        if (s->chunk_state == 2) {  /* trailing CRLF after chunk data */
            if (!stream_consume_crlf(s)) return produced ? produced : -1;
            s->chunk_state = 0;
            continue;
        }
        /* chunk_state == 0: read the next size line */
        long long sz = 0;
        if (!stream_read_chunk_size(s, &sz)) return produced ? produced : -1;
        if (sz == 0) {
            /* terminal chunk: the trailer section, to the empty line that
             * ends it, then the end of the body. */
            s->chunk_state = 3;
            continue;
        }
        s->chunk_remaining = sz;
        s->chunk_state = 1;
    }
    return produced;
}

// -----------------------------------------------------------------
// v2 request builder — opaque struct + per-field setters. The v1
// one-liners (http_get_raw / http_post_raw / etc.) build a request
// internally and call http_send_raw, so all paths funnel through
// the same socket / TLS code below.
// -----------------------------------------------------------------

/* One allocation per header, not three (#1739).
 *
 * `name` and `value` point into the same block as the node, laid out
 * immediately after it: [HttpHeader][name\0][value\0]. A proxied request
 * forwards on the order of seven headers, and at a calloc plus two strdups
 * each that was 21 of the 76 allocations a proxied request made. They are
 * written once at insertion and never reassigned, so there is nothing to
 * grow and the node's own free() releases all three.
 *
 * The pointers stay rather than being computed from the node, because every
 * reader is `h->name` / `h->value` and this keeps them working unchanged. */
typedef struct HttpHeader {
    /* Set when this node came from a request's arena, so freeing the request
     * leaves it alone: the arena releases it wholesale. */
    int arena_backed;
    char* name;
    char* value;
    struct HttpHeader* next;
} HttpHeader;

struct HttpClientRequest {
    /* Optional. When set, header nodes are bump-allocated from it and freed
     * by whoever owns it, not by http_request_free_raw. */
    struct HttpArena* arena;
    /* The struct came out of that arena, so it must not be handed to free():
     * the allocator never gave it out. `method_owned` and `url_owned` say the
     * same of those two pointers separately, because the redirect path
     * replaces the URL with one it allocated itself. */
    int   arena_backed;
    int   method_owned;
    int   url_owned;
    char* method;        /* "GET", "POST", etc. — owned, NUL-terminated */
    char* url;           /* full URL — owned, NUL-terminated */
    HttpHeader* headers; /* singly-linked, in insertion order */
    HttpHeader* headers_tail; /* last node, so insertion is O(1) (#1739) */
    char* body;          /* may be NULL; binary-safe via body_len */
    int   body_len;      /* explicit length; 0 if no body */
    char* content_type;  /* may be NULL; defaults applied at send time */
    int64_t timeout_ns;  /* 0 = no timeout (block forever). Whole-ns
                          * precision; the platform timeout calls
                          * (select tv, SO_RCVTIMEO timeval, Winsock
                          * DWORD ms) slice this down to whatever
                          * granularity they support. */
    int   max_redirects; /* 0 = don't follow (default); N>0 = follow up to N hops */
    /* The most of a response this request holds (#3750), when
     * max_response_set; else the client's default (http_client_limits). */
    int64_t max_response;
    int   max_response_set;
    int   insecure;      /* 0 = verify peer cert + hostname (default); 1 = skip
                          * both for THIS connection only (curl -k equivalent).
                          * Relaxed per-SSL, never on the shared SSL_CTX. */
    char* cafile;        /* owned, NUL-terminated PEM path, or NULL. When set
                          * (and !insecure), verify the peer against THIS CA
                          * bundle instead of the system store — pin a private/
                          * self-signed CA while KEEPING peer + hostname
                          * verification on. Applied per-connection via a
                          * per-SSL X509_STORE, never on the shared SSL_CTX
                          * (#1107). */
    int   partial_chain; /* 1: any certificate in the trust store (the system
                          * one, or set_cafile's) ends a path, not only a
                          * self-signed root: OpenSSL's X509_V_FLAG_PARTIAL_CHAIN
                          * and the pure client's TRUST_PARTIAL_CHAIN (#3311).
                          * Off by default; per-SSL, never on a shared CTX. */
    int   stream;        /* 0 = buffer the whole body (default); 1 = streaming:
                          * read only the header block and hand the open
                          * transport to an HttpStream for incremental reads (#1004). */
    /* Forward-proxy control. Default is DIRECT (no proxy, env ignored) — the
     * hardened stance that avoids the httpoxy (CVE-2016-5385) ambient-authority
     * footgun. Precedence, highest first:
     *   PROXY_MODE_IGNORE (3)   force direct, ignore everything
     *   PROXY_MODE_EXPLICIT (2) use proxy_url, env ignored entirely
     *   PROXY_MODE_ENV (1)      follow HTTP(S)_PROXY/NO_PROXY, guarded
     *   PROXY_MODE_DIRECT (0)   default: no proxy */
    int   proxy_mode;
    char* proxy_url;     /* owned; set only for PROXY_MODE_EXPLICIT */
    char* unix_socket;   /* owned, or NULL. When set, every connection this
                          * request makes goes to the AF_UNIX stream socket at
                          * this path instead of the URL's host and port, which
                          * still name the Host header and TLS's server name
                          * (curl's --unix-socket). No proxy applies. */
    int   tls_backend;   /* HTTP_TLS_BACKEND_*: DEFAULT follows AETHER_PURE_TLS
                          * and the build; AETHER or OPENSSL is the program's
                          * choice for this request (set_tls_backend, #1298). */
    HttpClientPool* pool; /* not owned, or NULL: the owner whose connections
                          * this request may take and gives its own back to
                          * (http_request_set_pool_raw). NULL: a connection of
                          * its own, closed after the response. */
};

static int http_client_use_pure_tls(const HttpClientRequest* req) {
    if (req && req->tls_backend == HTTP_TLS_BACKEND_AETHER) return 1;
    if (req && req->tls_backend == HTTP_TLS_BACKEND_OPENSSL) return 0;
#ifndef AETHER_HAS_OPENSSL
    return 1;
#else
    const char* v = getenv("AETHER_PURE_TLS");
    return v && (strcmp(v, "1") == 0 || strcasecmp(v, "true") == 0);
#endif
}

/* Proxy-mode ladder (see struct HttpClientRequest.proxy_mode). */
#define PROXY_MODE_DIRECT   0
#define PROXY_MODE_ENV      1
#define PROXY_MODE_EXPLICIT 2
#define PROXY_MODE_IGNORE   3

HttpClientRequest* http_request_raw(const char* method, const char* url) {
    if (!url || !*url) return NULL;
    /* The method is a token and the URL cannot carry a line ending, for the
     * same reason a header value cannot: both are written into the request
     * line, so a CR LF in either ends that line early and everything after it
     * is read by the peer as headers of its own (CWE-93). A URL built from
     * anything a user supplied is the ordinary way this happens. */
    if (!http_header_name_ok(method)) return NULL;
    if (!http_header_value_ok(url)) return NULL;
    HttpClientRequest* req = (HttpClientRequest*)calloc(1, sizeof(HttpClientRequest));
    if (!req) return NULL;
    req->method = strdup(method);
    req->url    = strdup(url);
    req->method_owned = 1;
    req->url_owned    = 1;
    if (!req->method || !req->url) {
        http_request_free_raw(req);
        return NULL;
    }
    return req;
}

HttpClientRequest* http_request_raw_arena(const char* method, const char* url,
                                          HttpArena* arena) {
    if (!url || !*url) return NULL;
    if (!http_header_name_ok(method)) return NULL;
    if (!http_header_value_ok(url)) return NULL;

    size_t ml = strlen(method), ul = strlen(url);
    char* block = arena ? (char*)http_arena_alloc(
                      arena, sizeof(HttpClientRequest) + ml + 1 + ul + 1)
                        : NULL;
    if (!block) {
        HttpClientRequest* req = http_request_raw(method, url);
        if (req) req->arena = arena;
        return req;
    }

    HttpClientRequest* req = (HttpClientRequest*)block;
    memset(req, 0, sizeof(*req));
    req->arena = arena;
    req->arena_backed = 1;
    req->method = block + sizeof(HttpClientRequest);
    memcpy(req->method, method, ml + 1);
    req->url = req->method + ml + 1;
    memcpy(req->url, url, ul + 1);
    return req;
}

/* ---- the outbound-request arena ---- */

int http_arena_init(HttpArena* a, size_t cap) {
    if (!a) return -1;
    a->block = (char*)malloc(cap);
    if (!a->block) { a->cap = a->used = 0; a->overflowed = 0; return -1; }
    a->cap = cap;
    a->used = 0;
    a->overflowed = 0;
    return 0;
}

/* Bump, aligned for anything this allocates. Returns NULL when the request
 * does not fit, and the caller falls back to malloc for that one: a header
 * block larger than the arena is a request worth serving, not worth failing. */
void* http_arena_alloc(HttpArena* a, size_t n) {
    if (!a || !a->block) return NULL;
    size_t aligned = (n + (sizeof(void*) - 1)) & ~(sizeof(void*) - 1);
    if (a->used + aligned > a->cap) { a->overflowed = 1; return NULL; }
    void* p = a->block + a->used;
    a->used += aligned;
    return p;
}

size_t http_arena_avail(const HttpArena* a) {
    if (!a || !a->block || a->used > a->cap) return 0;
    return a->cap - a->used;
}

void http_arena_reset(HttpArena* a) {
    if (!a) return;
    a->used = 0;
    a->overflowed = 0;
}

void http_arena_free(HttpArena* a) {
    if (!a) return;
    free(a->block);
    a->block = NULL;
    a->cap = a->used = 0;
}

void http_request_use_arena(HttpClientRequest* req, HttpArena* arena) {
    if (req) req->arena = arena;
}

int http_request_set_header_raw(HttpClientRequest* req, const char* name, const char* value) {
    if (!req) return -1;
    if (!http_header_name_ok(name) || !http_header_value_ok(value)) return -1;
    size_t nl = strlen(name), vl = strlen(value);
    size_t need = sizeof(HttpHeader) + nl + 1 + vl + 1;
    /* One allocation holds the node, the name and the value. From the arena
     * when this request has one, which makes it a pointer bump. */
    HttpHeader* h = req->arena ? (HttpHeader*)http_arena_alloc(req->arena, need) : NULL;
    int from_arena = h != NULL;
    if (!h) h = (HttpHeader*)malloc(need);
    if (!h) return -1;
    h->arena_backed = from_arena;
    h->name = (char*)(h + 1);
    memcpy(h->name, name, nl + 1);
    h->value = h->name + nl + 1;
    memcpy(h->value, value, vl + 1);
    h->next = NULL;
    /* Append at the tail so emission order matches insertion order;
     * keeps tests deterministic and avoids surprises with servers
     * that care about header ordering (rare but exists). The tail is
     * tracked rather than walked to: appending N headers by walking cost
     * N(N+1)/2 traversals for a list that is only ever appended to. */
    if (req->headers_tail) {
        req->headers_tail->next = h;
    } else {
        req->headers = h;
    }
    req->headers_tail = h;
    return 0;
}

int http_request_set_body_raw(HttpClientRequest* req, const char* body, int len, const char* content_type) {
    if (!req || len < 0) return -1;
    /* The content type is written into the request head as a header value,
     * so it gets the check every other header value gets (#3741). A CR or LF
     * in it would end the Content-Type line and start another header, or a
     * second request. Refused before anything changes, so a refused call
     * leaves the request as it was. */
    if (content_type && !http_header_value_ok(content_type)) return -1;
    /* Replace any prior body. Cap-aware (#343): req->body_len holds
     * the original allocation size and is reset to 0 below before
     * the next aether_caps_malloc. */
    aether_caps_free(req->body, (size_t)req->body_len);
    req->body = NULL; req->body_len = 0;
    free(req->content_type); req->content_type = NULL;
    if (len > 0) {
        if (!body) return -1;
        /* `body` may be either an AetherString* (when the caller
         * passed an Aether string variable — common for binary
         * payloads from fs.read_binary) or a plain char* (string
         * literals). Without this unwrap, a 10-byte AetherString
         * input would copy the 24-byte struct header (magic +
         * refcount + length + capacity + data-ptr) into our body
         * buffer, and the wire would carry that header. Same shape
         * the std.fs / std.cryptography / std.zlib externs use. */
        /* Raw bytes: std.http.client.set_body passes a byte[] slice's data
         * pointer through a `ptr`-typed extern (#2301). This used to check
         * for an AetherString header, but on raw bytes that misreads a
         * payload beginning DE C0 57 AE (the header magic) as a header and
         * copies from a pointer taken out of the bytes that follow. */
        const char* src = body;
        /* Cap-aware (#343): caller-supplied length, untrusted on
         * --emit=lib paths. The matching aether_caps_free passes
         * req->body_len as the size. */
        req->body = (char*)aether_caps_malloc((size_t)len);
        if (!req->body) return -1;
        memcpy(req->body, src, (size_t)len);
        req->body_len = len;
    }
    if (content_type) {
        req->content_type = strdup(content_type);
        if (!req->content_type) return -1;
    }
    return 0;
}

int http_request_set_timeout_raw(HttpClientRequest* req, int seconds) {
    if (!req || seconds < 0) return -1;
    req->timeout_ns = (int64_t)seconds * 1000000000LL;
    return 0;
}

int http_request_set_timeout_ns_raw(HttpClientRequest* req, int64_t timeout_ns) {
    if (!req || timeout_ns < 0) return -1;
    req->timeout_ns = timeout_ns;
    return 0;
}

/* The client's limits (#3750): HTTP_CLIENT_DEFAULT_MAX_RESPONSE until a
 * program sets another, for every request that sets none. Atomic: any
 * thread may set it while others send. */
static _Atomic int64_t http_client_max_response = HTTP_CLIENT_DEFAULT_MAX_RESPONSE;

int http_client_set_max_response_raw(int64_t max_bytes) {
    if (max_bytes < 0) return -1;
    atomic_store(&http_client_max_response, max_bytes);
    return 0;
}

void http_client_limits(HttpClientLimits* out) {
    if (!out) return;
    out->max_response = atomic_load(&http_client_max_response);
}

int http_request_set_max_response_raw(HttpClientRequest* req, int64_t max_bytes) {
    if (!req || max_bytes < 0) return -1;
    req->max_response = max_bytes;
    req->max_response_set = 1;
    return 0;
}

/* The most of a response `req` holds, 0 for no bound. */
static int64_t http_request_max_response(const HttpClientRequest* req) {
    if (req && req->max_response_set) return req->max_response;
    return atomic_load(&http_client_max_response);
}

int64_t http_request_max_response_of(const HttpClientRequest* req) {
    return http_request_max_response(req);
}

/* The error a response past `max` fails with, saying which limit and how
 * to change it: the blocking client's, and the proxy event loop's for an
 * upstream's answer (#3750), which the proxy reads by its prefix. */
void http_response_too_large_text(int64_t max, char* out, size_t cap) {
    snprintf(out, cap,
             HTTP_CLIENT_TOO_LARGE_PREFIX " of %lld bytes "
             "(set_max_response, or set_stream to read it in pieces)",
             (long long)max);
}

static AetherString* http_response_too_large_error(int64_t max) {
    char msg[192];
    http_response_too_large_text(max, msg, sizeof(msg));
    return string_new(msg);
}

int http_request_set_follow_redirects_raw(HttpClientRequest* req, int max_hops) {
    if (!req || max_hops < 0) return -1;
    req->max_redirects = max_hops;
    return 0;
}

/* Skip TLS peer + hostname verification for this request only (curl -k /
 * wget --no-check-certificate). `on` non-zero enables it; 0 (the default)
 * verifies. The relaxation is applied per-SSL in the TLS path below, never on
 * the process-wide SSL_CTX singleton — so one insecure request cannot silently
 * downgrade verification for every other request in the process. */
int http_request_set_insecure_raw(HttpClientRequest* req, int on) {
    if (!req) return -1;
    req->insecure = on ? 1 : 0;
    return 0;
}

/* Trust partial chains for THIS request (#3311): any certificate in the trust
 * store, the system one or set_cafile's, ends a path, not only a self-signed
 * root. For a deployment that distributes an intermediate CA alone (a private
 * PKI that hands out the issuing CA, or pinning one CA below a public root).
 * Peer and hostname verification stay on, and a trusted certificate that is
 * not a root must still be a CA. Both backends: OpenSSL's
 * X509_V_FLAG_PARTIAL_CHAIN, set per SSL, and the pure client's
 * TRUST_PARTIAL_CHAIN. `on` non-zero enables it; 0 (the default) does not. */
int http_request_set_partial_chain_raw(HttpClientRequest* req, int on) {
    if (!req) return -1;
    req->partial_chain = on ? 1 : 0;
    return 0;
}

/* The verification a request asked for, as the bridge's verify_mode bit set
 * (1 = skip, 2 = partial chains). It is part of a pooled connection's
 * identity as well. */
static int http_req_verify_mode(const HttpClientRequest* req) {
    if (!req) return 0;
    return (req->insecure ? 1 : 0) | (req->partial_chain ? 2 : 0);
}

/* Pin a custom CA for THIS request: verify the peer certificate against the PEM
 * bundle at `path` instead of the system trust store, while keeping peer and
 * hostname verification ON (#1107). This is the "verify, but against THIS cert"
 * knob — strictly stronger than set_insecure, for machine-to-machine calls to a
 * host with a private/self-signed CA (e.g. a Proxmox VE API). Applied
 * per-connection in the TLS path via a per-SSL X509_STORE, never on the shared
 * SSL_CTX. Passing NULL/empty clears the pin (revert to the system store).
 * `path` is copied. Returns 0, or -1 on a null request. */
int http_request_set_cafile_raw(HttpClientRequest* req, const char* path) {
    if (!req) return -1;
    free(req->cafile);
    req->cafile = (path && *path) ? strdup(path) : NULL;
    return 0;
}

/* Choose THIS request's TLS client backend (#1298): "aether" (the pure-Aether
 * TLS 1.3 client, std.cryptography.tls13_client) or "openssl"; "" goes back to
 * the default (OpenSSL where it is built in, unless AETHER_PURE_TLS selects
 * the pure client). The choice is part of the pooled connection's identity.
 * Returns 0; -1 on a null request; -2 for any other name; -3 when the build
 * has no OpenSSL; -4 when the pure client is not linked into the program. */
int http_request_set_tls_backend_raw(HttpClientRequest* req, const char* name) {
    if (!req) return -1;
    if (!name || !*name) {
        req->tls_backend = HTTP_TLS_BACKEND_DEFAULT;
        return 0;
    }
    if (strcmp(name, "aether") == 0) {
        if (!pt_client_available()) return -4;
        req->tls_backend = HTTP_TLS_BACKEND_AETHER;
        return 0;
    }
    if (strcmp(name, "openssl") == 0) {
#ifdef AETHER_HAS_OPENSSL
        req->tls_backend = HTTP_TLS_BACKEND_OPENSSL;
        return 0;
#else
        return -3;
#endif
    }
    return -2;
}

/* #1004: enable streaming response bodies for THIS request. When on, the
 * response returned by http_send_raw carries an open HttpStream instead of a
 * buffered body; the caller pulls the body via http_response_read_chunk_raw
 * and must free the response (which closes the transport) when done. */
int http_request_set_stream_raw(HttpClientRequest* req, int on) {
    if (!req) return -1;
    req->stream = on ? 1 : 0;
    return 0;
}

/* Send THIS request over the Unix-domain stream socket at `path` (a Docker
 * or Podman Engine API socket, say) instead of dialling the URL's host: the
 * URL still gives the request target, the Host header and, for https, the
 * server name. NULL or "" goes back to dialling the host. The connect needs
 * fs_write on `path` in an enforce block (aether_net_dial_unix). */
int http_request_set_unix_socket_raw(HttpClientRequest* req, const char* path) {
    if (!req) return -1;
    char* kept = NULL;
    if (path && path[0]) {
        kept = strdup(path);
        if (!kept) return -1;
    }
    free(req->unix_socket);
    req->unix_socket = kept;
    return 0;
}

/* Send this request through `pool`: take an idle connection from it when it
 * holds one that fits, and give the connection back to it after a response
 * that leaves it reusable. NULL: a connection of the request's own. The
 * request does not own the pool; the pool must outlive the send. */
int http_request_set_pool_raw(HttpClientRequest* req, HttpClientPool* pool) {
    if (!req) return -1;
    req->pool = pool;
    return 0;
}

/* ---- Forward-proxy control (aether#1012 part 2) ------------------------------
 *
 * Default is DIRECT: std.http.client does NOT follow $HTTP_PROXY unless the
 * program opts in. This is the deliberate inverse of Go/PHP/Python's original
 * default-follow, which produced the httpoxy vulnerability class
 * (CVE-2016-5385): a CGI/serverless environment maps an attacker-controlled
 * `Proxy:` request header to $HTTP_PROXY, silently redirecting outbound
 * traffic. Hardened-by-default means there is no ambient env-follow path to
 * exploit; env-following is an explicit verb, not a default anyone falls into.
 *
 * Precedence (highest first): ignore > explicit > env > direct. */

/* use_env_proxy: follow $HTTP_PROXY/$HTTPS_PROXY/$NO_PROXY (Go-compatible),
 * WITH the httpoxy + SSRF guards applied at connect time (see
 * resolve_proxy_for). `on` non-zero enables; 0 reverts to direct. */
int http_request_use_env_proxy_raw(HttpClientRequest* req, int on) {
    if (!req) return -1;
    req->proxy_mode = on ? PROXY_MODE_ENV : PROXY_MODE_DIRECT;
    return 0;
}

/* use_http_proxy: pin an explicit proxy (`http://host:port`). This OVERRIDES
 * env entirely — $HTTP_PROXY is never consulted — so a team-controlled proxy
 * (recorder / toxiproxy) is immune to whatever the shell/CI has set. Passing
 * an empty/NULL url reverts to direct. */
int http_request_use_http_proxy_raw(HttpClientRequest* req, const char* proxy_url) {
    if (!req) return -1;
    free(req->proxy_url);
    req->proxy_url = NULL;
    if (!proxy_url || !*proxy_url) {
        req->proxy_mode = PROXY_MODE_DIRECT;
        return 0;
    }
    req->proxy_url = strdup(proxy_url);
    if (!req->proxy_url) return -1;
    req->proxy_mode = PROXY_MODE_EXPLICIT;
    return 0;
}

/* ignore_http_proxy: force a direct connection regardless of env or any proxy
 * a higher layer set. The determinism escape hatch (e.g. VCR record mode that
 * must capture the origin, not a proxy's view). */
int http_request_ignore_http_proxy_raw(HttpClientRequest* req) {
    if (!req) return -1;
    free(req->proxy_url);
    req->proxy_url = NULL;
    req->proxy_mode = PROXY_MODE_IGNORE;
    return 0;
}

void http_request_free_raw(HttpClientRequest* req) {
    if (!req) return;
    if (req->method_owned) free(req->method);
    if (req->url_owned) free(req->url);
    /* Body was alloc'd via aether_caps_malloc in
     * http_request_set_body_raw; pair the free with the recorded
     * length so cap accounting stays at current-usage. */
    aether_caps_free(req->body, (size_t)req->body_len);
    free(req->content_type);
    free(req->proxy_url);
    free(req->cafile);
    free(req->unix_socket);
    HttpHeader* h = req->headers;
    while (h) {
        HttpHeader* next = h->next;
        /* Arena-backed nodes are released by resetting the arena, which the
         * caller that owns it does. Freeing one here would hand the allocator
         * a pointer into the middle of a block it never gave out. */
        if (!h->arena_backed) free(h);
        h = next;
    }
    req->headers = NULL;
    req->headers_tail = NULL;
    if (req->arena_backed) return;
    free(req);
}

/* Forward decls — defined below the static request() function. */
static int header_already_set(const HttpClientRequest* req, const char* name);
static char* http_extract_response_header(const char* hdr_block, const char* name);

/* Has the whole chunked body at `buf` arrived? 1 when it has, with
 * *frame_len the bytes it occupies, framing and trailers included; 0 when
 * more has to arrive; -1 when it is not chunked framing, which no amount of
 * further reading mends. Walks chunk headers rather than searching for
 * "0\r\n\r\n", which can appear inside chunk data.
 *
 * The length matters as much as the fact: anything after it belongs to
 * whatever the peer sent next, and a caller that assumes the body runs to the
 * end of what it has read would swallow a pipelined message. */
int http_chunked_frame(const char* buf, size_t len, size_t* frame_len) {
    size_t n = 0;
    int rc = http_chunked_walk(buf, len, &n, NULL, NULL);
    if (frame_len) *frame_len = rc == 1 ? n : 0;
    return rc;
}

static void http_socket_set_nonblocking(int fd, int on);

/* The status code from a response header block. */
/* The status code from a status line, or 0 when the line does not carry one.
 *
 * It is exactly three digits (RFC 9112 4). Reading it with atoi instead
 * accepts anything that starts with a digit and wraps on overflow, so an
 * upstream answering "HTTP/1.1 999999999999 Weird" handed the caller a status
 * of -727379969, and a proxy copied that onto the response it sent back. */
static int response_status_of(const char* header_block) {
    const char* sp = strchr(header_block, ' ');
    if (!sp) return 0;
    const unsigned char* d = (const unsigned char*)sp + 1;
    if (!isdigit(d[0]) || !isdigit(d[1]) || !isdigit(d[2])) return 0;
    /* A code is 100 through 599 (RFC 9110 15), and the reason, if any,
     * follows a space (RFC 9112 4): "HTTP/0 011.2 OK" read as status 11,
     * which a proxy then wrote back as "HTTP/1.1 11". */
    if (d[0] < '1' || d[0] > '5') return 0;
    if (d[3] != '\0' && d[3] != ' ' && d[3] != '\r' && d[3] != '\n') return 0;
    return (d[0] - '0') * 100 + (d[1] - '0') * 10 + (d[2] - '0');
}

/* RFC 9110: 1xx, 204 and 304 carry no body, and neither does any response to
 * HEAD, whatever the headers say. */
static int no_body_expected(int status, const char* method) {
    if (method && strcmp(method, "HEAD") == 0) return 1;
    if (status >= 100 && status < 200) return 1;
    return status == 204 || status == 304;
}

/* A response's header section, the `n` bytes at `buf` up to and including
 * the empty line that ends it, with each NUL and each CR not followed by LF
 * replaced by SP, in place. A recipient either refuses such a message or
 * replaces each of those with SP before it processes or forwards it (RFC
 * 9110 5.5, RFC 9112 2.2). Replaced, a CR ends nothing, so a field cannot
 * carry another field or a request line behind it, and a response that was
 * readable stays readable (#3572; #3556 refused it). The client found the
 * end of the section with strstr, which stops at a NUL, and read its fields
 * as C strings: a NUL hid the section and handed the whole response back as
 * a status-0 body, and a bare CR in a Location went out inside the request
 * line of the redirect. */
static size_t http_head_section_repair(char* buf, size_t n) {
    size_t replaced = 0;
    for (size_t i = 0; i < n; i++) {
        if (buf[i] == '\0' || (buf[i] == '\r' && (i + 1 >= n || buf[i + 1] != '\n'))) {
            buf[i] = ' ';
            replaced++;
        }
    }
    return replaced;
}

// -----------------------------------------------------------------
// Forward-proxy resolution (aether#1012 part 2)
// -----------------------------------------------------------------

/* Is `env` a case-insensitive key present and non-empty? Returns its value or
 * NULL. Checks both cases (HTTP_PROXY and http_proxy). */
static const char* proxy_env(const char* upper, const char* lower) {
    const char* v = getenv(lower);          /* lowercase preferred (curl-compat) */
    if (v && *v) return v;
    v = getenv(upper);
    return (v && *v) ? v : NULL;
}

/* httpoxy (CVE-2016-5385) guard: under a CGI/serverless invocation the
 * `Proxy:` request header is mapped to $HTTP_PROXY, so an attacker can inject
 * a proxy. Detect that context and refuse the UPPERCASE HTTP_PROXY there (the
 * lowercase http_proxy is not settable via the CGI header map, so it stays
 * usable — same split Go's net/http/httpproxy adopted). */
static int running_under_cgi(void) {
    return getenv("REQUEST_METHOD") != NULL || getenv("GATEWAY_INTERFACE") != NULL;
}

/* SSRF hardening: reject a proxy that points at a loopback / link-local /
 * cloud-metadata address, so a stray or hostile env var can't redirect
 * outbound traffic to 127.0.0.1, 169.254.169.254 (IMDS), etc. Returns 1 if the
 * literal IP host is dangerous. Hostnames (not IP literals) pass — resolving
 * and re-checking every A record is a heavier follow-up; the common exploit
 * uses a bare IP. */
static int proxy_host_is_dangerous(const char* host) {
    if (!host || !*host) return 1;
    struct in_addr a4;
    if (inet_pton(AF_INET, host, &a4) == 1) {
        uint32_t h = ntohl(a4.s_addr);
        if ((h >> 24) == 127) return 1;                 /* 127.0.0.0/8 loopback */
        if ((h >> 24) == 0)   return 1;                 /* 0.0.0.0/8 */
        if ((h & 0xFFFF0000u) == 0xA9FE0000u) return 1; /* 169.254.0.0/16 link-local (IMDS) */
        return 0;
    }
#ifdef AF_INET6
    struct in6_addr a6;
    if (inet_pton(AF_INET6, host, &a6) == 1) {
        static const unsigned char loop[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
        if (memcmp(&a6, loop, 16) == 0) return 1;       /* ::1 */
        if ((a6.s6_addr[0] & 0xFE) == 0xFC) return 1;   /* fc00::/7 ULA */
        if (a6.s6_addr[0] == 0xFE && (a6.s6_addr[1] & 0xC0) == 0x80) return 1; /* fe80::/10 */
        return 0;
    }
#endif
    return 0; /* a hostname; allowed */
}

/* Does `target_host` match any entry of a NO_PROXY list ("host,.dom,10.0.0.1")?
 * Suffix match on a leading dot; exact otherwise; "*" matches all. */
static int host_in_no_proxy(const char* target_host, const char* no_proxy) {
    if (!no_proxy || !*no_proxy || !target_host) return 0;
    size_t tlen = strlen(target_host);
    const char* p = no_proxy;
    while (*p) {
        while (*p == ',' || *p == ' ' || *p == '\t') p++;
        const char* start = p;
        while (*p && *p != ',') p++;
        const char* end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
        size_t elen = (size_t)(end - start);
        if (elen == 1 && start[0] == '*') return 1;
        if (elen > 0) {
            if (start[0] == '.') {              /* ".example.com" → suffix */
                if (tlen >= elen &&
                    strncasecmp(target_host + (tlen - elen), start, elen) == 0) return 1;
            } else if (elen == tlen &&
                       strncasecmp(target_host, start, elen) == 0) {
                return 1;
            }
        }
    }
    return 0;
}

/* A proxy URL, [http://]host[:port], in `host` and *port; 3128 when it names
 * no port. An https:// one is read the same way: this client does not speak
 * TLS to its proxy, so the scheme names nothing more. The authority is split
 * by the rule a target URL's is (aether_url_authority_len, then
 * aether_addr_split_authority), so "http://proxy:3128?x" is port 3128 and an
 * IPv6 host comes back without its brackets, as parse_url gives one: split at
 * its first ':', "http://[::1]:3128" was refused as malformed (#3552). 0, or
 * -1 for a URL that is not one or a host that does not fit. */
int http_parse_proxy_url(const char* url, char* host, size_t host_size, int* port) {
    if (!url || !host || host_size == 0 || !port) return -1;
    const char* s = url;
    if (strncmp(s, "http://", 7) == 0) s += 7;
    else if (strncmp(s, "https://", 8) == 0) s += 8;
    size_t alen = aether_url_authority_len(s);
    const char* port_at = NULL;
    size_t port_len = 0;
    if (aether_addr_split_authority(s, alen, host, host_size, &port_at, &port_len) != 0 ||
        host[0] == '\0') return -1;
    int p = 3128;
    if (port_at && (p = http_parse_port(port_at, port_len)) < 0) return -1;
    *port = p;
    return 0;
}

/* Resolve the effective proxy for a request+target, applying the precedence
 * ladder and all guards. On "use a proxy" writes proxy_host/proxy_port and
 * returns 1; returns 0 for a direct connection; returns -1 with *err set on a
 * rejected/malformed proxy (caller surfaces it). */
static int resolve_proxy_for(HttpClientRequest* req, const char* target_host, int use_tls,
                             char* proxy_host, size_t phost_size, int* proxy_port,
                             const char** err) {
    *err = NULL;
    if (req->proxy_mode == PROXY_MODE_IGNORE || req->proxy_mode == PROXY_MODE_DIRECT) {
        return 0;
    }

    const char* proxy_url = NULL;
    if (req->proxy_mode == PROXY_MODE_EXPLICIT) {
        proxy_url = req->proxy_url;             /* env-immune, no guards beyond parse */
    } else { /* PROXY_MODE_ENV */
        const char* no_proxy = proxy_env("NO_PROXY", "no_proxy");
        if (host_in_no_proxy(target_host, no_proxy)) return 0;
        if (use_tls) {
            proxy_url = proxy_env("HTTPS_PROXY", "https_proxy");
        } else {
            /* httpoxy: only the UPPERCASE HTTP_PROXY is CGI-injectable; refuse
             * it under CGI, still honor lowercase http_proxy. */
            const char* lower = getenv("https_proxy"); (void)lower;
            const char* lp = getenv("http_proxy");
            const char* up = getenv("HTTP_PROXY");
            if (lp && *lp)               proxy_url = lp;
            else if (up && *up && !running_under_cgi()) proxy_url = up;
            else                          proxy_url = NULL;
        }
        if (!proxy_url) return 0;
    }

    int pport = 0;
    if (http_parse_proxy_url(proxy_url, proxy_host, phost_size, &pport) != 0) {
        *err = "malformed proxy URL";
        return -1;
    }

    /* SSRF guard applies to the ENV path (untrusted); an explicit
     * use_http_proxy is a code-visible grant, so it is trusted as-is. */
    if (req->proxy_mode == PROXY_MODE_ENV && proxy_host_is_dangerous(proxy_host)) {
        *err = "proxy from environment points at a loopback/link-local address (blocked)";
        return -1;
    }
    *proxy_port = pport;
    return 1;
}

// -----------------------------------------------------------------
// Core request, operating on an HttpClientRequest. v1 wrappers build a
// throwaway HttpClientRequest and discard it after send.
// -----------------------------------------------------------------

/* Send / receive timeouts for this request.
 *
 * SO_RCVTIMEO / SO_SNDTIMEO take different shapes on the two families: POSIX
 * a `struct timeval`, Winsock a DWORD of milliseconds. Passing a timeval to
 * Winsock makes it read tv_sec as milliseconds, so `set_timeout(35)` would
 * become a 35ms recv timeout that fires before any upstream can answer.
 * Both shapes keep sub-second precision; Winsock rounds up so a sub-ms value
 * cannot land on 0, which it reads as "infinite". */
static void http_apply_timeouts(int sockfd, int64_t timeout_ns) {
    if (timeout_ns < 0) timeout_ns = 0;   /* 0 clears: block indefinitely */
#ifdef _WIN32
    int64_t ms_total = (timeout_ns + 999999LL) / 1000000LL;
    if (ms_total > 0xFFFFFFFFLL) ms_total = 0xFFFFFFFFLL;
    DWORD rwtv_ms = (DWORD)ms_total;
    setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rwtv_ms, sizeof(rwtv_ms));
    setsockopt(sockfd, SOL_SOCKET, SO_SNDTIMEO, (const char*)&rwtv_ms, sizeof(rwtv_ms));
#else
    struct timeval rwtv;
    rwtv.tv_sec  = (time_t)(timeout_ns / 1000000000LL);
    rwtv.tv_usec = (long)((timeout_ns / 1000LL) % 1000000LL);
    setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rwtv, sizeof(rwtv));
    setsockopt(sockfd, SOL_SOCKET, SO_SNDTIMEO, (const char*)&rwtv, sizeof(rwtv));
#endif
}

/* Apply timeouts only when they differ from what the socket already carries.
 *
 * The unguarded http_apply_timeouts stays for the dial path, where the socket
 * is new and its option state is genuinely unknown. This form is for the reuse
 * path, where the answer is usually "already correct" -- see the comment on
 * Transport::applied_timeout_ns for the measurement. */
static void transport_apply_timeouts(Transport* t, int64_t timeout_ns) {
    int64_t want = timeout_ns < 0 ? 0 : timeout_ns;
    if (t->applied_timeout_ns == want) return;
    http_apply_timeouts(t->sockfd, want);
    t->applied_timeout_ns = want;
}

/* Where the proxy event loop runs (POSIX with threads), and so where its
 * resolver does (#3267). */
#if !defined(_WIN32) && !defined(__wasi__) && !defined(__EMSCRIPTEN__) && AETHER_HAS_THREADS
#define HTTP_RESOLVER 1
#else
#define HTTP_RESOLVER 0
#endif

#if HTTP_RESOLVER
/* The proxy event loop's name lookups (#3267, #3275, #3276, #3277).
 *
 * getaddrinfo blocks, for seconds when a name does not exist or the resolver
 * is slow, and a driver thread holds many connections, so it may not wait on
 * one. The loop asks here instead (http_resolver_answer). A lookup it has to
 * wait for runs on a thread of this resolver's while the driver goes on with
 * its other connections, and the answer wakes it (`answered`) for the dial
 * to go ahead; the connection stays on the loop. Dials waiting on one name
 * share one lookup.
 *
 * Answers are kept, so a name is looked up once and not on every dial. One
 * older than HTTP_RESOLVE_VALID_MS is still used, and looked up again behind
 * the dial, so a changed record is seen about that soon with no dial waiting
 * on it; one older than HTTP_RESOLVE_KEEP_MS is too old to use, and the dial
 * waits for a fresh one, unless the last lookup failed: while lookups of the
 * name fail, the last answer stays in use up to HTTP_RESOLVE_STALE_MS old,
 * a DNS outage served stale as RFC 8767 serves it (#3286). A lookup that
 * says the name does not exist (aether_addr_resolve's -2) is no outage: the
 * answer goes with it. A name with no answer fails its dials for
 * HTTP_RESOLVE_NEGATIVE_MS, then is asked again. At most HTTP_RESOLVE_MAX
 * names are kept, the least recently used given up first, in a hash table:
 * two names never take each other's place. A lookup waits for a thread only
 * while all HTTP_RESOLVE_THREADS are busy (#3284).
 *
 * A resolver belongs to one loop and lives as long as it: its threads start
 * when a lookup first has to wait, and stop with the loop. Nothing else uses
 * it, so a program that does not run the loop starts no thread and makes no
 * lookup it did not ask for (#3276), and adding an upstream looks nothing up
 * (#3277). POSIX only, as the loop is. */
#define HTTP_RESOLVE_VALID_MS    10000
#define HTTP_RESOLVE_KEEP_MS     300000
#define HTTP_RESOLVE_STALE_MS    86400000  /* a day; RFC 8767 suggests one to three */
#define HTTP_RESOLVE_NEGATIVE_MS 1000
#define HTTP_RESOLVE_MAX         1024
#define HTTP_RESOLVE_BUCKETS     1024      /* a power of two */
#define HTTP_RESOLVE_THREADS     4

enum { RESOLVE_IDLE, RESOLVE_QUEUED, RESOLVE_ASKING };

typedef struct HttpResolveName {
    struct HttpResolveName* chain;         /* the rest of its bucket */
    struct HttpResolveName* newer;         /* use order, the newest first */
    struct HttpResolveName* older;
    struct HttpResolveName* queue_next;    /* queued for a thread */
    char*          host;                   /* fixed once made */
    int            port;
    unsigned       hash;
    int            state;                  /* RESOLVE_* */
    int            waited;                 /* a dial waits on this lookup */
    int            failed;                 /* the last lookup failed */
    int64_t        at_ms;                  /* answered; 0: never */
    int64_t        tried_ms;               /* the last lookup ended */
    AetherAddrList addrs;
} HttpResolveName;

struct HttpResolver {
    pthread_mutex_t  lock;
    pthread_cond_t   work;
    HttpResolveName* buckets[HTTP_RESOLVE_BUCKETS];
    HttpResolveName* newest;
    HttpResolveName* oldest;
    int              count;
    HttpResolveName* queue_head;
    HttpResolveName* queue_tail;
    int              queued;          /* names on the queue */
    pthread_t        threads[HTTP_RESOLVE_THREADS];
    int              thread_count;
    int              idle_threads;    /* waiting for work, a signalled one too */
    int              stopping;
    int            (*lookup)(const char* host, int port, AetherAddrList* out);
    int64_t        (*now)(void);     /* http_now_ms; a test's clock (http_resolver_set_clock) */
    void           (*answered)(void* ctx, unsigned name);
    void*            ctx;
};

static int resolve_lookup_default(const char* host, int port, AetherAddrList* out) {
    return aether_addr_resolve(host, port, out);
}

static unsigned resolve_hash(const char* host, int port) {
    unsigned h = 2166136261u;
    for (const char* p = host; *p; p++) h = (h ^ (unsigned char)*p) * 16777619u;
    return (h ^ (unsigned)port) * 16777619u;
}

unsigned http_resolver_name(const char* host, int port) {
    return host ? resolve_hash(host, port) : 0;
}

static HttpResolveName** resolve_bucket(HttpResolver* r, unsigned hash) {
    return &r->buckets[hash & (HTTP_RESOLVE_BUCKETS - 1)];
}

static HttpResolveName* resolve_find(HttpResolver* r, const char* host, int port,
                                     unsigned hash) {
    for (HttpResolveName* n = *resolve_bucket(r, hash); n; n = n->chain)
        if (n->hash == hash && n->port == port && strcmp(n->host, host) == 0) return n;
    return NULL;
}

static void resolve_unlink_use(HttpResolver* r, HttpResolveName* n) {
    if (n->newer) n->newer->older = n->older; else r->newest = n->older;
    if (n->older) n->older->newer = n->newer; else r->oldest = n->newer;
    n->newer = n->older = NULL;
}

static void resolve_link_newest(HttpResolver* r, HttpResolveName* n) {
    n->newer = NULL;
    n->older = r->newest;
    if (r->newest) r->newest->newer = n; else r->oldest = n;
    r->newest = n;
}

/* Room for one more name: the least recently used that no lookup holds goes.
 * 0 when every name is held by one. Locked. */
static int resolve_make_room(HttpResolver* r) {
    if (r->count < HTTP_RESOLVE_MAX) return 1;
    for (HttpResolveName* n = r->oldest; n; n = n->newer) {
        if (n->state != RESOLVE_IDLE) continue;
        HttpResolveName** pp = resolve_bucket(r, n->hash);
        while (*pp != n) pp = &(*pp)->chain;
        *pp = n->chain;
        resolve_unlink_use(r, n);
        free(n->host);
        free(n);
        r->count--;
        return 1;
    }
    return 0;
}

static void* resolve_main(void* arg);

/* Queue `n` for a lookup, starting a thread when the names queued would
 * outnumber the threads free to take them: a signalled thread counts as free
 * until it wakes, so "none free" started too few, and a second name waited
 * behind a slow first with thread slots to spare (#3284). 0 when no thread
 * runs to take it. Locked. */
static int resolve_ask(HttpResolver* r, HttpResolveName* n) {
    if (r->queued + 1 > r->idle_threads && r->thread_count < HTTP_RESOLVE_THREADS &&
        pthread_create(&r->threads[r->thread_count], NULL, resolve_main, r) == 0)
        r->thread_count++;
    if (r->thread_count == 0) return 0;
    n->state = RESOLVE_QUEUED;
    n->queue_next = NULL;
    if (r->queue_tail) r->queue_tail->queue_next = n; else r->queue_head = n;
    r->queue_tail = n;
    r->queued++;
    pthread_cond_signal(&r->work);
    return 1;
}

/* A resolver thread: the queued names, one lookup at a time, each outside
 * the lock. A name being looked up is never given up (resolve_make_room) and
 * its host never changes, so the lookup reads it unlocked. */
static void* resolve_main(void* arg) {
    HttpResolver* r = (HttpResolver*)arg;
    pthread_mutex_lock(&r->lock);
    for (;;) {
        while (!r->queue_head && !r->stopping) {
            r->idle_threads++;
            pthread_cond_wait(&r->work, &r->lock);
            r->idle_threads--;
        }
        if (r->stopping) break;
        HttpResolveName* n = r->queue_head;
        r->queue_head = n->queue_next;
        if (!r->queue_head) r->queue_tail = NULL;
        r->queued--;
        n->queue_next = NULL;
        n->state = RESOLVE_ASKING;
        int (*lookup)(const char*, int, AetherAddrList*) = r->lookup;
        pthread_mutex_unlock(&r->lock);

        AetherAddrList addrs;
        int rc = lookup(n->host, n->port, &addrs);
        int ok = rc == 0 && addrs.n > 0;

        pthread_mutex_lock(&r->lock);
        int64_t now = r->now();
        if (ok) {
            n->addrs = addrs;
            n->at_ms = now;
        } else if (rc == -2) {
            n->at_ms = 0;           /* the name is gone, and its answer with it */
        }
        n->failed = !ok;
        n->tried_ms = now;
        n->state = RESOLVE_IDLE;
        int wake = n->waited;
        unsigned name = n->hash;
        n->waited = 0;
        if (wake && r->answered) {
            /* Outside the lock: the loop's side takes its own. By its hash,
             * not the name itself, which another thread may give up once
             * the lock is let go (resolve_make_room). */
            pthread_mutex_unlock(&r->lock);
            r->answered(r->ctx, name);
            pthread_mutex_lock(&r->lock);
        }
    }
    pthread_mutex_unlock(&r->lock);
    return NULL;
}

HttpResolver* http_resolver_new(void (*answered)(void* ctx, unsigned name), void* ctx) {
    HttpResolver* r = (HttpResolver*)calloc(1, sizeof(HttpResolver));
    if (!r) return NULL;
    if (pthread_mutex_init(&r->lock, NULL) != 0) { free(r); return NULL; }
    if (pthread_cond_init(&r->work, NULL) != 0) {
        pthread_mutex_destroy(&r->lock);
        free(r);
        return NULL;
    }
    r->lookup = resolve_lookup_default;
    r->now = http_now_ms;
    r->answered = answered;
    r->ctx = ctx;
    return r;
}

void http_resolver_set_lookup(HttpResolver* r,
                              int (*lookup)(const char* host, int port, AetherAddrList* out)) {
    if (!r) return;
    pthread_mutex_lock(&r->lock);
    r->lookup = lookup ? lookup : resolve_lookup_default;
    pthread_mutex_unlock(&r->lock);
}

void http_resolver_set_clock(HttpResolver* r, int64_t (*now)(void)) {
    if (!r) return;
    pthread_mutex_lock(&r->lock);
    r->now = now ? now : http_now_ms;
    pthread_mutex_unlock(&r->lock);
}

void http_resolver_free(HttpResolver* r) {
    if (!r) return;
    pthread_mutex_lock(&r->lock);
    r->stopping = 1;
    pthread_cond_broadcast(&r->work);
    pthread_mutex_unlock(&r->lock);
    /* A lookup under way ends first: getaddrinfo cannot be cut short. Nobody
     * asks any more (the loop's drivers stopped first), so the count holds. */
    for (int i = 0; i < r->thread_count; i++) pthread_join(r->threads[i], NULL);
    for (int b = 0; b < HTTP_RESOLVE_BUCKETS; b++) {
        HttpResolveName* n = r->buckets[b];
        while (n) {
            HttpResolveName* next = n->chain;
            free(n->host);
            free(n);
            n = next;
        }
    }
    pthread_cond_destroy(&r->work);
    pthread_mutex_destroy(&r->lock);
    free(r);
}

static int resolve_numeric(const char* host, int port, AetherAddrList* out);

int http_resolver_answer(HttpResolver* r, const char* host, int port,
                         AetherAddrList* out) {
    if (!r || !host || !out) return -1;
    if (resolve_numeric(host, port, out)) return 1;
    unsigned hash = resolve_hash(host, port);
    int got;
    pthread_mutex_lock(&r->lock);
    int64_t now = r->now();
    HttpResolveName* n = resolve_find(r, host, port, hash);
    if (n) {
        if (r->newest != n) {
            resolve_unlink_use(r, n);
            resolve_link_newest(r, n);
        }
    } else {
        char* copy = strdup(host);
        if (copy && resolve_make_room(r)) n = (HttpResolveName*)calloc(1, sizeof(*n));
        if (!n) {
            free(copy);
            pthread_mutex_unlock(&r->lock);
            return -1;
        }
        n->host = copy;
        n->port = port;
        n->hash = hash;
        HttpResolveName** b = resolve_bucket(r, hash);
        n->chain = *b;
        *b = n;
        resolve_link_newest(r, n);
        r->count++;
    }
    /* The last answer, unless it is too old: past HTTP_RESOLVE_KEEP_MS while
     * lookups go through, past HTTP_RESOLVE_STALE_MS while they fail
     * (#3286). A name that does not exist has none (resolve_main). */
    int64_t age = now - n->at_ms;
    if (n->at_ms && (age < HTTP_RESOLVE_KEEP_MS ||
                     (n->failed && age < HTTP_RESOLVE_STALE_MS))) {
        *out = n->addrs;
        got = 1;
        /* Due again: looked up behind this dial, which goes ahead. */
        if (n->state == RESOLVE_IDLE && now - n->tried_ms >= HTTP_RESOLVE_VALID_MS)
            resolve_ask(r, n);
    } else if (n->state == RESOLVE_IDLE && n->failed &&
               now - n->tried_ms < HTTP_RESOLVE_NEGATIVE_MS) {
        got = -1;
    } else if (n->state == RESOLVE_IDLE && !resolve_ask(r, n)) {
        got = -1;                        /* no thread to look it up on */
    } else {
        n->waited = 1;
        got = 0;
    }
    pthread_mutex_unlock(&r->lock);
    return got;
}

/* `host`:`port` into `out` without asking a resolver: a lookup with
 * AI_NUMERICHOST only parses, and a localhost. name is loopback. 1 for
 * either, else 0. */
static int resolve_numeric(const char* host, int port, AetherAddrList* out) {
    char bare[256];
    out->n = 0;
    if (!aether_addr_unbracket(host, bare, sizeof bare) || !bare[0]) return 0;
    if (aether_addr_is_localhost_name(bare)) {
        aether_addr_loopback(port, out);
        return 1;
    }
    char port_str[16];
    snprintf(port_str, sizeof port_str, "%d", port);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags    = AI_NUMERICHOST;
    if (getaddrinfo(bare, port_str, &hints, &res) == 0 && res) {
        for (struct addrinfo* r = res; r && out->n < AETHER_ADDR_MAX; r = r->ai_next) {
            if (r->ai_family != AF_INET && r->ai_family != AF_INET6) continue;
            if ((size_t)r->ai_addrlen > sizeof out->ss[0]) continue;
            memset(&out->ss[out->n], 0, sizeof out->ss[0]);
            memcpy(&out->ss[out->n], r->ai_addr, r->ai_addrlen);
            out->len[out->n] = (socklen_t)r->ai_addrlen;
            out->n++;
        }
        freeaddrinfo(res);
    }
    return out->n > 0;
}
#else
HttpResolver* http_resolver_new(void (*answered)(void* ctx, unsigned name), void* ctx) {
    (void)answered; (void)ctx;
    return NULL;
}
void http_resolver_set_lookup(HttpResolver* r,
                              int (*lookup)(const char* host, int port, AetherAddrList* out)) {
    (void)r; (void)lookup;
}
void http_resolver_free(HttpResolver* r) { (void)r; }
void http_resolver_set_clock(HttpResolver* r, int64_t (*now)(void)) { (void)r; (void)now; }
unsigned http_resolver_name(const char* host, int port) {
    (void)host; (void)port;
    return 0;
}
int http_resolver_answer(HttpResolver* r, const char* host, int port,
                         AetherAddrList* out) {
    (void)r; (void)host; (void)port;
    if (out) out->n = 0;
    return -1;
}
#endif

/* Resolve `host`:`port` into `out`, at most once per request (#1719).
 *
 * `*resolved` is the caller's once-flag: 0 on entry means "not yet", and it is
 * set on success so a second call is free. Returns 1 on success (including the
 * cached case), 0 when the name does not resolve.
 *
 * Resolve via getaddrinfo, NOT gethostbyname: gethostbyname returns a pointer
 * into a shared, process-static `struct hostent`, so two client calls resolving
 * at once on different threads -- e.g. a request handler that dials out while
 * serving (serve-and-dial), where the inner call runs on a server worker thread
 * -- race on that static buffer and can corrupt each other's resolved address.
 * getaddrinfo is thread-safe and returns caller-owned memory freed with
 * freeaddrinfo. Every address the name has is kept, IPv6 and IPv4 alike, in
 * getaddrinfo's preference order, so the dial can try each in turn.
 *
 * A failed resolve leaves *resolved at 0, so a later caller retries rather than
 * reading an uninitialised address. */
static int resolve_dial_addr(const char* host, int port,
                             AetherAddrList* out, int* resolved) {
    if (*resolved) return 1;
    if (aether_addr_resolve(host, port, out) != 0) return 0;
    *resolved = 1;
    return 1;
}

/* Set *err to a heap copy of `msg`, for the dial helper's error returns. */
static void ae_set_err(char** out_err, const char* msg) {
    if (!out_err) return;
    *out_err = msg ? strdup(msg) : NULL;
}

/* Open one connection to one of `addrs`: socket, connect (with the request's
 * timeout when set), the forward-proxy CONNECT tunnel for HTTPS, and the TLS
 * handshake. On success `out` holds a ready transport and 0 is returned; on
 * failure nothing is left open, *err holds a message the caller frees, and
 * the return is -1.
 *
 * Split out of http_request_internal so a pooled connection that turns out to
 * be dead can be redialled without duplicating any of this (#1653). */
/* Why HTTPS cannot run in this program, or NULL when it can: the
 * pure-Aether client is selected (set_tls_backend "aether", AETHER_PURE_TLS=1,
 * or a build without OpenSSL) but not linked. The program's to fix, and known
 * before any network is touched. (set_tls_backend itself refuses "aether"
 * when the client is not linked; this catches the other two routes.) */
static const char* http_tls_backend_missing(const HttpClientRequest* req) {
    if (!http_client_use_pure_tls(req) || pt_client_available()) return NULL;
    if (req && req->tls_backend == HTTP_TLS_BACKEND_AETHER) {
        return "set_tls_backend(\"aether\") selects the pure-Aether TLS client, "
               "but it is not linked into this program. Add "
               "`import std.cryptography.tls13_client` to the program.";
    }
#ifdef AETHER_HAS_OPENSSL
    return "AETHER_PURE_TLS selects the pure-Aether TLS client, but it is "
           "not linked into this program. Add "
           "`import std.cryptography.tls13_client` to the program, or "
           "unset AETHER_PURE_TLS to use OpenSSL.";
#else
    return "HTTPS requested but this build has no TLS backend: it was "
           "built without OpenSSL (every --target= cross-build is), and "
           "the pure-Aether client is not linked. Add "
           "`import std.cryptography.tls13_client` to the program.";
#endif
}

/* The longest head a CONNECT reply may have. */
#define HTTP_CONNECT_REPLY_MAX 4096

/* The reply to a CONNECT on `fd`, read to the empty line that ends its head
 * and not a byte further (#3557). What follows the head is the tunnel's: the
 * TLS handshake reads it from the socket. The reader took whatever one recv
 * gave and dropped what came after the head, so bytes a proxy sent behind
 * its 200 were lost to the handshake. Each round peeks at what has arrived
 * and takes only what belongs to the head, so the socket keeps the rest.
 *
 * The status is read by the strict rule every response's is
 * (response_status_of: exactly three digits), from a status line that starts
 * "HTTP/1.", in a head whose NULs and bare CRs read as SP
 * (http_head_section_repair).
 * atoi took "2000" for 2000 and "20x" for 20, and a reply that was no HTTP
 * at all for status 0. Returns the status, or 0 with *why set: a reply that
 * ended, or a read that failed or timed out, before its head did; a head
 * longer than HTTP_CONNECT_REPLY_MAX; or a malformed one. */
int http_connect_reply_read(int fd, const char** why) {
    char head[HTTP_CONNECT_REPLY_MAX + 1];
    size_t len = 0;
    for (;;) {
        if (len == HTTP_CONNECT_REPLY_MAX) {
            *why = "proxy CONNECT: the reply's head is longer than 4096 bytes";
            return 0;
        }
        int n = (int)recv(fd, head + len, (int)(HTTP_CONNECT_REPLY_MAX - len), MSG_PEEK);
        if (n <= 0) {
            *why = "proxy CONNECT: no response from proxy";
            return 0;
        }
        /* The empty line may have begun in what was taken already. */
        size_t from = len >= 3 ? len - 3 : 0;
        const char* end = http_find_header_end(head + from, len + (size_t)n - from);
        size_t take = end ? (size_t)(end + 4 - (head + len)) : (size_t)n;
        for (size_t got = 0; got < take; ) {
            int r = (int)recv(fd, head + len + got, (int)(take - got), 0);
            if (r <= 0) {
                *why = "proxy CONNECT: no response from proxy";
                return 0;
            }
            got += (size_t)r;
        }
        len += take;
        if (end) break;
    }
    head[len] = '\0';
    /* A NUL or a bare CR is read as SP, as in every response's head. */
    http_head_section_repair(head, len);
    int status = 0;
    if (strncmp(head, "HTTP/1.", 7) != 0 || (status = response_status_of(head)) == 0) {
        *why = "proxy CONNECT: malformed reply from the proxy";
        return 0;
    }
    return status;
}

static int http_dial(HttpClientRequest* req, AetherAddrList* addrs,
                     const char* dial_host, int dial_port,
                     const char* host, int port, int use_tls, int via_proxy,
                     Transport* out, char** out_err) {
    /* Each address the dial host resolved to, as aether_net_dial_addrs
     * describes: a short first try on all but the last, the request's
     * timeout across all of them, and the family that connected tried first
     * next time. */
    const char* why = NULL;
    /* A request bound to a Unix socket connects there, whatever the URL's
     * host (`addrs` is unused: nothing was resolved). */
    int sockfd = req->unix_socket
        ? aether_net_dial_unix(req->unix_socket, &why)
        : aether_net_dial_addrs(dial_host, dial_port, addrs,
                                req->timeout_ns > 0 ? req->timeout_ns : 0, 0, &why);
    if (sockfd < 0) {
        ae_set_err(out_err, why);
        return -1;
    }

    if (req->timeout_ns > 0) {
        /* Apply send/recv timeouts equal to the configured value.
         *
         * SO_RCVTIMEO / SO_SNDTIMEO take different shapes on the two
         * families:
         *   - POSIX: pointer to `struct timeval` (seconds + microseconds)
         *   - Winsock: pointer to a 32-bit DWORD in milliseconds
         *
         * Passing a struct timeval to Winsock causes it to interpret
         * the first 4 bytes (tv_sec) as a millisecond count — so
         * `set_timeout(35)` would degrade to a 35-millisecond recv
         * timeout, which fires almost instantly and surfaces as
         * "recv timeout or I/O error" before any sane upstream can
         * even respond. Use the right type per platform.
         *
         * Both shapes carry sub-second precision: POSIX gets the full
         * microsecond resolution via tv_usec; Winsock rounds up to
         * the next whole millisecond (sub-ms DWORD=0 is ambiguous
         * with "infinite"). */
        http_apply_timeouts(sockfd, req->timeout_ns);
    }

    out->sockfd = sockfd;
    /* The dial path below applies the timeouts unconditionally on a fresh
     * socket; record the value so a later reuse can skip re-applying it. */
    out->applied_timeout_ns = req->timeout_ns < 0 ? 0 : req->timeout_ns;

    /* HTTPS via a forward proxy: establish a CONNECT tunnel over the raw socket
     * BEFORE the TLS handshake, so TLS runs end-to-end through the proxy (the
     * proxy is a blind pipe; it does not terminate TLS). HTTP via proxy needs no
     * tunnel — it uses an absolute-form request line, handled below. */
    if (via_proxy && use_tls) {
        char creq[512];
        char authority[300];
        aether_addr_authority(authority, sizeof authority, host, port);
        int cn = snprintf(creq, sizeof(creq),
                          "CONNECT %s HTTP/1.1\r\nHost: %s\r\n"
                          "Proxy-Connection: keep-alive\r\n\r\n",
                          authority, authority);
        if (cn <= 0 || cn >= (int)sizeof(creq) ||
            send(sockfd, creq, (size_t)cn, 0) != cn) {
            close(sockfd);
            ae_set_err(out_err, "proxy CONNECT: send failed");
            return -1;
        }
        /* The proxy's reply, to the end of its head and not a byte further.
         * A 2xx means the tunnel is open; anything else is a proxy refusal. */
        int pstatus = http_connect_reply_read(sockfd, &why);
        if (pstatus == 0) {
            close(sockfd);
            ae_set_err(out_err, why);
            return -1;
        }
        if (pstatus < 200 || pstatus >= 300) {
            close(sockfd);
            char emsg[128];
            snprintf(emsg, sizeof(emsg),
                     "proxy CONNECT refused (status %d)", pstatus);
            ae_set_err(out_err, emsg);
            return -1;
        }
        /* Tunnel open. TLS handshake below runs against `host` end-to-end. */
    }

    out->pure_tls = NULL;

    /* The pure-Aether TLS 1.3 client (#1849). Always the backend in a build
     * without OpenSSL -- every `ae build --target=` cross-compile, because zig
     * bundles no TLS -- and selectable with AETHER_PURE_TLS=1 in a build that
     * has it (see http_client_use_pure_tls). The socket is already connected,
     * and already tunnelled when a forward proxy applies, so the handshake
     * runs end-to-end against `host` either way and proxying needs no
     * separate path.
     *
     * Verification is the pure client's own: certificate chain to a trusted
     * anchor, validity window, and hostname/SAN pinned to `host`. set_insecure
     * skips it; set_cafile pins a couriered bundle. */
    if (use_tls && http_client_use_pure_tls(req)) {
        /* http_request_internal has said so before dialling; a dial from
         * anywhere else must not reach the handshake without a client. */
        const char* missing = http_tls_backend_missing(req);
        if (missing) {
            close(sockfd);
            ae_set_err(out_err, missing);
            return -1;
        }
        aether_callback_set_reason(NULL);
        void* pc = pt_client_connect(sockfd, host,
                                     http_req_verify_mode(req),
                                     req ? req->cafile : NULL);
        if (!pc) {
            /* Not close(sockfd): the descriptor was handed over, and the pure
             * client closes it on every failure path (connect_full's error
             * returns, the adopt itself). Closing it again here closed a
             * NUMBER, which another thread may already have been given for a
             * fresh socket of its own.
             *
             * tls13_client leaves the reason as the callback's. Only a
             * failure before it got that far (out of memory, an unusable
             * socket) arrives without one. */
            char emsg[640];
            const char* reason = aether_callback_reason();
            if (reason[0]) {
                snprintf(emsg, sizeof(emsg), "TLS handshake failed (pure-Aether TLS 1.3): %s",
                         reason);
            } else {
                snprintf(emsg, sizeof(emsg),
                         "TLS handshake failed (pure-Aether TLS 1.3): the connection "
                         "could not be set up");
            }
            ae_set_err(out_err, emsg);
            return -1;
        }
        /* The pure connection owns the socket from here; transport_close
         * releases both through aether_pure_tls_client_close. */
        out->pure_tls = pc;
        out->sockfd   = sockfd;
        out->nonblocking = -1;
        out->applied_timeout_ns = -1;
        return 0;
    }

#ifdef AETHER_HAS_OPENSSL
    out->ssl = NULL;
    out->owned_ctx = NULL;

    if (use_tls) {
        /* Custom-CA pin (set_cafile): build a DEDICATED SSL_CTX whose trust
         * store is loaded from the couriered CA, instead of the shared
         * system-store CTX. Loading the CA onto the CTX's own verify store via
         * SSL_CTX_load_verify_locations is the portable, version-agnostic trust
         * idiom — it's exactly what `openssl s_client -CAfile` does, and it
         * verifies identically across OpenSSL 1.1/3.x and LibreSSL. (The prior
         * per-SSL SSL_set1_verify_cert_store approach verified on OpenSSL 3.x
         * but did not reliably become the *trust* store on every TLS library,
         * so a couriered CA that `openssl -CAfile` accepted still failed
         * `certificate verify failed` on some builds — #1110.) The per-request
         * CTX is owned by the transport and freed in transport_close after the
         * SSL. When no cafile is set we keep the shared process-wide CTX. */
        SSL_CTX* ctx;
        if (req->cafile) {
            ctx = SSL_CTX_new(TLS_client_method());
            if (ctx) {
                tls_min_security_level(ctx);
                SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
                SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
                if (SSL_CTX_load_verify_locations(ctx, req->cafile, NULL) != 1) {
                    SSL_CTX_free(ctx);
                    close(sockfd);
                    char* msg = ssl_err_string("custom CA (set_cafile) load failed");
                    ae_set_err(out_err, msg ? msg : "custom CA load failed");
                    free(msg);
                    return -1;
                }
            }
            out->owned_ctx = ctx;   /* transport frees it (NULL is a no-op) */
        } else {
            ctx = get_ssl_ctx();
        }
        if (!ctx) {
            close(sockfd);
            char* msg = ssl_err_string("TLS context init failed");
            ae_set_err(out_err, msg ? msg : "TLS context init failed");
            free(msg);
            return -1;
        }

        SSL* ssl = SSL_new(ctx);
        if (!ssl) {
            if (out->owned_ctx) { SSL_CTX_free(out->owned_ctx); out->owned_ctx = NULL; }
            close(sockfd);
            char* msg = ssl_err_string("SSL_new failed");
            ae_set_err(out_err, msg ? msg : "SSL_new failed");
            free(msg);
            return -1;
        }
        {
            const char* why = NULL;
            if (aether_tls_kx_apply(ssl, aether_tls_kx_policy_client(), &why) != 0) {
                SSL_free(ssl);
                if (out->owned_ctx) { SSL_CTX_free(out->owned_ctx); out->owned_ctx = NULL; }
                close(sockfd);
                ae_set_err(out_err, why);
                return -1;
            }
        }

        // SNI: server-name indication so virtual-hosted TLS services
        // return the right cert.
        SSL_set_tlsext_host_name(ssl, host);

        if (req->insecure) {
            // Per-request opt-out (set_insecure): skip peer verification AND
            // the hostname pin for THIS connection only. The shared SSL_CTX
            // (which set SSL_VERIFY_PEER) is untouched, so every other request
            // still verifies. Mirrors curl -k / wget --no-check-certificate.
            SSL_set_verify(ssl, SSL_VERIFY_NONE, NULL);
        } else {
            // Verify the cert's SAN matches the host we connected to (never the
            // subject CN, #3313: the pure-Aether backend reads SANs only, as
            // RFC 9525 and browsers do, and the backends must accept the same
            // servers). For an IP literal (e.g. a Proxmox API at
            // https://192.168.0.204:8006),
            // set1_ip_asc pins the IP SAN; for a DNS name, set1_host pins the
            // DNS SAN. Using the IP-specific call for IP literals is correct
            // across OpenSSL versions (older set1_host did not auto-detect IPs).
            // The trust anchor for THIS connection is either the shared system
            // store or, when set_cafile was called, the couriered CA loaded onto
            // the per-request CTX above (#1107/#1110) — peer + hostname
            // verification stay ON either way, so a pinned request is strictly
            // stronger than set_insecure and fails closed if the CA doesn't
            // cover the presented cert.
            X509_VERIFY_PARAM* vpm = SSL_get0_param(ssl);
            X509_VERIFY_PARAM_set_hostflags(vpm, AETHER_HOSTFLAGS);
            // set_partial_chain (#3311): any trusted certificate ends a
            // path, as on the pure backend; this SSL's param only.
            if (req->partial_chain) {
                X509_VERIFY_PARAM_set_flags(vpm, X509_V_FLAG_PARTIAL_CHAIN);
            }
            struct in_addr in4;
            struct in6_addr in6;
            if (inet_pton(AF_INET, host, &in4) == 1 ||
                inet_pton(AF_INET6, host, &in6) == 1) {
                X509_VERIFY_PARAM_set1_ip_asc(vpm, host);
            } else {
                X509_VERIFY_PARAM_set1_host(vpm, host, 0);
            }
        }

        aether_tls_fd_no_sigpipe(sockfd);
        SSL_set_fd(ssl, sockfd);
        int connect_result;
        {
            AE_TLS_PIPE_BLOCK;
            connect_result = SSL_connect(ssl);
            AE_TLS_PIPE_RESTORE;
        }
        if (connect_result != 1) {
            int ssl_err = SSL_get_error(ssl, connect_result);
            (void)ssl_err;
            SSL_free(ssl);
            if (out->owned_ctx) { SSL_CTX_free(out->owned_ctx); out->owned_ctx = NULL; }
            close(sockfd);
            char* msg = ssl_err_string("TLS handshake failed");
            ae_set_err(out_err, msg ? msg : "TLS handshake failed");
            free(msg);
            return -1;
        }

        out->ssl = ssl;
    }
#endif
    return 0;
}


/* The Transfer-Encoding fields of the header block [block, end): how many
 * there are, and in *chunked whether their codings, read as one list across
 * every field, end in chunked (http_te_is_chunked). Each line is read as
 * http_find_header_span reads it, anchored, the value where it lies with the
 * whitespace around it dropped.
 *
 * The client's three readers of a response (the framing of a buffered one,
 * its decoding, and the stream reader) searched the first field for the word
 * "chunked" (#3670): "xchunked" and "chunked, gzip" were decoded as chunked,
 * and chunked in a second field was not seen. When there is a field and its
 * final coding is not chunked, the body runs to the close of the connection
 * and Content-Length says nothing (RFC 9112 6.3). */
int http_te_in_block(const char* block, const char* end, int* chunked) {
    static const char name[] = "transfer-encoding";
    HttpTeCodings te = { 0, 0, 0, 0 };
    int fields = 0;
    for (const char* line = block; line && line < end; ) {
        const char* eol = (const char*)memchr(line, '\n', (size_t)(end - line));
        const char* line_end = eol ? eol : end;
        size_t n = (size_t)(line_end - line);
        if (n && line[n - 1] == '\r') n--;
        if (n > 17 && line[17] == ':') {
            size_t k = 0;
            for (; k < 17; k++) {
                unsigned char c = (unsigned char)line[k];
                if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + 32);
                if (c != (unsigned char)name[k]) break;
            }
            if (k == 17) {
                const char* v = line + 18;
                const char* v_end = line + n;
                while (v < v_end && (*v == ' ' || *v == '\t')) v++;
                while (v_end > v && (v_end[-1] == ' ' || v_end[-1] == '\t')) v_end--;
                http_te_codings_add(&te, v, (size_t)(v_end - v));
                fields++;
            }
        }
        if (!eol) break;
        line = eol + 1;
    }
    if (chunked) *chunked = fields > 0 && http_te_is_chunked(&te);
    return fields;
}

/* Find a header by name in a header block, anchored to the start of each line.
 *
 * Anchoring matters: a substring search over the whole block also matches
 * inside another header's value, so a message carrying
 * `X-Note: Content-Length: 9` would have had that read as its framing.
 *
 * Shared by the client and the server: a response frames its body the same way
 * a request does, and two scanners would be two chances to disagree.
 *
 * Returns how many times the header appears, writes the first value into
 * `out`, and sets *differing when two of them disagree. A framing header that
 * appears twice with two answers has no single answer at all.
 */
int http_find_header_span(const char* block, const char* end,
                          const char* name, char* out, size_t out_cap,
                          int* differing,
                          const char** out_v, size_t* out_vl) {
    size_t name_len = strlen(name);
    int count = 0;
    if (differing) *differing = 0;
    if (out && out_cap) out[0] = '\0';

    for (const char* line = block; line && line < end; ) {
        const char* eol = (const char*)memchr(line, '\n', (size_t)(end - line));
        const char* line_end = eol ? eol : end;
        size_t line_len = (size_t)(line_end - line);
        if (line_len && line[line_len - 1] == '\r') line_len--;

        /* Where the colon has to fall, and the first letter, reject almost
         * every line for two loads. strncasecmp is a call that lowercases as
         * it walks, and this scan runs over every header of every response.
         * The first-letter test can only be over-permissive, never wrong: two
         * bytes equal ignoring case always agree on it. */
        if (line_len > name_len && line[name_len] == ':'
            && (((unsigned char)line[0] | 0x20)
                == ((unsigned char)name[0] | 0x20))
            && strncasecmp(line, name, name_len) == 0) {
            const char* v = line + name_len + 1;
            const char* v_end = line + line_len;
            while (v < v_end && (*v == ' ' || *v == '\t')) v++;
            while (v_end > v && (v_end[-1] == ' ' || v_end[-1] == '\t')) v_end--;
            size_t vl = (size_t)(v_end - v);

            /* The span is the value where it lies, so a caller that only
             * needs to look at it is not limited by any buffer size. */
            if (count == 0) {
                if (out_v)  *out_v  = v;
                if (out_vl) *out_vl = vl;
            }

            if (out || differing) {
                char value[256];
                size_t cv = vl < sizeof(value) - 1 ? vl : sizeof(value) - 1;
                memcpy(value, v, cv);
                value[cv] = '\0';

                if (count == 0) {
                    if (out && out_cap) {
                        size_t copy = cv < out_cap - 1 ? cv : out_cap - 1;
                        memcpy(out, value, copy);
                        out[copy] = '\0';
                    }
                } else if (differing && out && strcmp(out, value) != 0) {
                    *differing = 1;
                }
            }
            count++;
        }
        if (!eol) break;
        line = eol + 1;
    }
    return count;
}

int http_find_header_in_block(const char* block, const char* end,
                            const char* name, char* out, size_t out_cap,
                            int* differing) {
    return http_find_header_span(block, end, name, out, out_cap, differing,
                                 NULL, NULL);
}

/* Has a complete HTTP/1.1 response accumulated in `buf`?
 *
 * Reading to end of connection only works when the connection is the
 * delimiter, which is what made every request cost a fresh one (#1653). This
 * reads to the end of THIS response: the header block, then exactly the body
 * its framing declares. `f` carries what has been worked out so far across
 * calls and starts zeroed.
 *
 * Shared deliberately. A caller that cannot block reads the same bytes in a
 * different order, and a second copy of response framing would be a second
 * place for chunked, Content-Length and the no-body statuses to disagree.
 */

const char* http_find_header_end(const char* buf, size_t len) {
    if (!buf || len < 4) return NULL;
    const char* p = buf;
    /* A match has to start at or before this, so that all four bytes exist. */
    const char* last = buf + len - 3;
    while (p < last) {
        const char* cr = (const char*)memchr(p, '\r', (size_t)(last - p));
        if (!cr) return NULL;
        if (cr[1] == '\n' && cr[2] == '\r' && cr[3] == '\n') return cr;
        p = cr + 1;
    }
    return NULL;
}

/* The status of the head at `p`, whose header section ends at `end`: the
 * three digits after the first SP of its status line, 0 if there are none.
 * Bounded, as the buffer need not be NUL-terminated yet. */
static int head_status_bounded(const char* p, const char* end) {
    const char* sp = (const char*)memchr(p, ' ', (size_t)(end - p));
    if (!sp || end - sp < 5) return 0;
    const unsigned char* d = (const unsigned char*)sp + 1;
    if (!isdigit(d[0]) || !isdigit(d[1]) || !isdigit(d[2]) || isdigit(d[3])) return 0;
    return (d[0] - '0') * 100 + (d[1] - '0') * 10 + (d[2] - '0');
}

/* How many bytes at the front of `buf` are whole interim responses: heads
 * with a 1xx status other than 101 (100 Continue, 102, 103 Early Hints).
 * A client parses any number of those before the final response and
 * otherwise ignores them (RFC 9110 15.2); 101 Switching Protocols is
 * final. Read as the response, a `100 Continue` sent to a request with
 * `Expect: 100-continue` came back as the answer, and the real one was
 * left unread. Each skipped head is repaired as a final one is (#3572). */
static size_t http_interim_scan(const char* buf, size_t len) {
    size_t off = 0;
    for (;;) {
        const char* hend = http_find_header_end(buf + off, len - off);
        if (!hend) return off;
        int st = head_status_bounded(buf + off, hend);
        if (st < 100 || st > 199 || st == 101) return off;
        off = (size_t)((hend + 4) - buf);
    }
}

static size_t http_interim_prefix(char* buf, size_t len, size_t* replaced) {
    size_t off = http_interim_scan(buf, len);
    size_t r = http_head_section_repair(buf, off);
    if (replaced) *replaced = r;
    return off;
}

static int http_response_is_complete(HttpRespFraming* f, char* buf, size_t len,
                                     const char* method) {
    if (!f->header_bytes) {
        /* The final response's head, past any interim ones. */
        size_t interim_replaced = 0;
        size_t skip = http_interim_prefix(buf, len, &interim_replaced);
        /* Sticky: an interim head repaired on an earlier call, before the
         * final head was whole, is repaired all the same. */
        if (interim_replaced) f->repaired = 1;
        char* hend = (char*)http_find_header_end(buf + skip, len - skip);
        if (!hend) return 0;
        f->header_bytes = (size_t)((hend + 4) - buf);
        /* Read with its NULs and bare CRs as SP (#3572), here where the
         * section is first whole, so the framing and every reader after it
         * read the same fields. What was replaced is recorded: the head is
         * no longer the upstream's bytes, and a reader that would relay
         * them as they came (the proxy's pass-through) cannot see where a
         * bare CR stood, so it is told. */
        if (http_head_section_repair(buf + skip, f->header_bytes - skip) > 0) f->repaired = 1;
        const char* head = buf + skip;

        /* Read Transfer-Encoding where it lies, every field of it as one
         * list (#3670). Copying it out meant an allocation and a free per
         * response, and any buffer it was copied into would have put a
         * length limit on a header whose contents decide how the body is
         * framed. A final coding other than chunked leaves the framing
         * indefinite: the body runs to the close, and Content-Length is not
         * read (RFC 9112 6.3). */
        int te_chunked = 0;
        int te_fields = http_te_in_block(head, hend, &te_chunked);
        if (te_chunked) {
            f->chunked = 1;
            f->definite = 1;
        } else if (te_fields == 0) {
            /* Anchored, and counted: a response naming two different lengths
             * has not said where its body ends, and picking one leaves the
             * bytes of the other in a connection this client may hand to the
             * next request. */
            char cl[64];
            int differing = 0;
            const char* clv = NULL;
            size_t clv_len = 0;
            int count = http_find_header_span(head, hend, "Content-Length",
                                              cl, sizeof(cl), &differing,
                                              &clv, &clv_len);
            if (count > 0) {
                /* The whole value where it lies, read strictly: the copy in
                 * `cl` stops at 63 bytes, and strtoll took a sign (#3520). */
                uint64_t declared = 0;
                if (differing ||
                    http_parse_count(clv, clv_len, 10, (uint64_t)(SIZE_MAX / 2),
                                     &declared) != 0) {
                    f->invalid = 1;
                } else {
                    f->body_target = f->header_bytes + (size_t)declared;
                    f->definite = 1;
                }
            }
        }
        if (no_body_expected(response_status_of(head), method)) {
            f->body_target = f->header_bytes;
            f->definite = 1;
            f->chunked = 0;
        }
    }
    if (f->invalid) return 1;      /* stop reading; the driver reports it */
    if (!f->definite) return 0;
    if (f->chunked) {
        size_t frame = 0;
        int rc = http_chunked_walk_from(buf + f->header_bytes, len - f->header_bytes, &frame,
                                        NULL, &f->body_decoded,
                                        &f->chunk_resume_off, &f->chunk_resume_decoded);
        /* Framing that is not chunked framing has not said where the body
         * ends either: reading on would wait for an end that never comes. */
        if (rc < 0) f->invalid = 1;
        return rc != 0;
    }
    return len >= f->body_target;
}

/* Serialise a request head into a fresh capability-gated buffer.
 *
 * Shared so that a driver which sends without blocking puts exactly the same
 * bytes on the wire as the blocking one. Returns NULL on allocation failure,
 * with nothing to free; on success the caller owns the buffer and frees it
 * with aether_caps_free(buf, *out_cap).
 */

char* http_build_request_head(const HttpReqHead* p,
                                     size_t* out_len, size_t* out_cap) {
    char*  buf = NULL;
    size_t cap = 0;
    char*  r = http_build_request_head_into(p, &buf, &cap, out_len);
    if (out_cap) *out_cap = cap;
    return r;
}

/* The same builder, over a buffer the caller keeps.
 *
 * A connection serving many requests built this head into a fresh allocation
 * every time and released it a moment later. The head of one request is the
 * same size as the head of the next, so after the first there is nothing to
 * allocate: the buffer is reused at whatever size it reached.
 *
 * `*buf` is NULL on the first call and the caller's afterwards, released with
 * aether_caps_free and `*cap` when the connection ends -- through the cap,
 * because that is how it was taken. */
char* http_build_request_head_into(const HttpReqHead* p,
                                     char** io_buf, size_t* io_cap,
                                     size_t* out_len) {
    size_t hdr_cap = *io_cap;
    char*  hdr     = *io_buf;
    if (!hdr) {
        hdr_cap = 1024;
        /* #461: gate the request-header build buffer through the cap. */
        hdr = (char*)aether_caps_malloc(hdr_cap);
        if (!hdr) return NULL;
    }
    size_t hdr_len = 0;

    /* Helper: append a NUL-terminated string into hdr, growing as
     * needed. Returns 0 on success, -1 on OOM. */
    #define HDR_APPEND_N(s, len) do { \
        const char* _s = (s); \
        size_t _slen = (len); \
        if (hdr_len + _slen + 1 > hdr_cap) { \
            size_t _nc = hdr_cap; \
            while (_nc < hdr_len + _slen + 1) _nc *= 2; \
            char* _nh = (char*)aether_caps_realloc(hdr, hdr_cap, _nc); \
            if (!_nh) { aether_caps_free(hdr, hdr_cap); \
                        *io_buf = NULL; *io_cap = 0; return NULL; } \
            hdr = _nh; hdr_cap = _nc; \
        } \
        memcpy(hdr + hdr_len, _s, _slen); \
        hdr_len += _slen; \
        hdr[hdr_len] = '\0'; \
    } while (0)

    /* A literal's length is known while compiling; measuring it again at run
     * time is work this path takes once per header emitted. */
    #define HDR_APPEND_LIT(s) HDR_APPEND_N("" s, sizeof(s) - 1)
    #define HDR_APPEND_STR(s) do { const char* _t = (s); HDR_APPEND_N(_t, strlen(_t)); } while (0)

    /* Request line. For plain HTTP through a forward proxy, use the absolute
     * form (`GET http://p->host[:p->port]/p->path HTTP/1.1`) so the proxy knows the
     * origin. Direct requests, and HTTPS-through-a-CONNECT-tunnel (which talks
     * end-to-end to the origin), use the origin form (`GET /p->path`). */
    HDR_APPEND_STR(p->method); HDR_APPEND_LIT(" ");
    if (p->via_proxy && !p->use_tls) {
        char absline[1408];
        char authority[300];
        aether_addr_authority(authority, sizeof authority, p->host, p->port == 80 ? -1 : p->port);
        snprintf(absline, sizeof(absline), "http://%s%s", authority, p->path);
        HDR_APPEND_STR(absline);
    } else {
        HDR_APPEND_STR(p->path);
    }
    HDR_APPEND_LIT(" HTTP/1.1\r\n");

    /* Built-in Host (overridable via set_header).
     *
     * The authority, which includes the port whenever it is not the default
     * for the scheme (RFC 9110 7.2). Sending the bare host to a server on
     * another port names a different authority than the one being addressed,
     * which a virtual-hosted server routes on. An IPv6 literal host is
     * bracketed, as in the URL. */
    if (!header_already_set(p->req, "Host")) {
        HDR_APPEND_LIT("Host: ");
        int host_v6 = strchr(p->host, ':') != NULL;
        if (host_v6) HDR_APPEND_LIT("[");
        HDR_APPEND_STR(p->host);
        if (host_v6) HDR_APPEND_LIT("]");
        if (p->port != (p->use_tls ? 443 : 80)) {
            char port_suffix[24];
            size_t pn = 0;
            port_suffix[pn++] = ':';
            pn += http_write_dec(port_suffix + pn, (unsigned long long)p->port);
            HDR_APPEND_N(port_suffix, pn);
        }
        HDR_APPEND_LIT("\r\n");
    }

    /* Built-in Content-Length when p->body present (overridable, but
     * setting it manually is almost always a bug — we still emit
     * ours unless the caller explicitly overrode it). */
    if (p->body && p->body_len > 0 && !header_already_set(p->req, "Content-Length")) {
        char clen[48];
        size_t cn = 16;
        memcpy(clen, "Content-Length: ", 16);
        cn += http_write_dec(clen + cn, (unsigned long long)p->body_len);
        clen[cn++] = '\r'; clen[cn++] = '\n';
        HDR_APPEND_N(clen, cn);
    }

    /* Built-in Content-Type when p->body present, only if neither the
     * builder's p->content_type nor an explicit Content-Type header is set. */
    if (p->body && p->body_len > 0 && p->content_type
        && !header_already_set(p->req, "Content-Type")) {
        HDR_APPEND_LIT("Content-Type: "); HDR_APPEND_STR(p->content_type); HDR_APPEND_LIT("\r\n");
    } else if (p->body && p->body_len > 0 && !p->content_type
        && !header_already_set(p->req, "Content-Type")) {
        HDR_APPEND_LIT("Content-Type: application/x-www-form-urlencoded\r\n");
    }

    /* Persistent by default: the connection goes back to the idle pool when
     * the response framing is definite. A caller who sets their own
     * Connection header still gets exactly that. */
    if (!header_already_set(p->req, "Connection")) {
        HDR_APPEND_STR(p->keep_alive ? "Connection: keep-alive\r\n"
                                 : "Connection: close\r\n");
    }

    /* Caller-provided headers, in insertion order. */
    for (HttpHeader* h = p->req->headers; h; h = h->next) {
        HDR_APPEND_STR(h->name); HDR_APPEND_LIT(": "); HDR_APPEND_STR(h->value); HDR_APPEND_LIT("\r\n");
    }

    /* End-of-headers blank line. */
    HDR_APPEND_LIT("\r\n");

    #undef HDR_APPEND_STR
    #undef HDR_APPEND_LIT
    #undef HDR_APPEND_N

    *out_len = hdr_len;
    /* The buffer goes back to the caller at whatever size it reached, so the
     * next request on this connection builds into it without allocating. */
    *io_buf = hdr;
    *io_cap = hdr_cap;
    return hdr;
}

/* Fill status, headers and body from a complete response buffer.
 *
 * Shared with any driver that accumulates the same bytes without blocking, so
 * de-chunking and the header/body split cannot come out differently depending
 * on who read the socket. `buf` is modified in place: the header terminator is
 * NUL-terminated so the header block can be handed out as a string.
 */
void http_response_fill_from_bytes(HttpResponse* response,
                                          char* buf, size_t len) {
    /* The final response, past any interim 1xx ones (http_interim_prefix). */
    size_t interim = http_interim_prefix(buf, len, NULL);
    buf += interim;
    len -= interim;
    /* Found as the framing found it, past any NUL (#3556): strstr stopped at
     * one, and the whole response came back as the body of a status-0
     * response with no error. */
    char* header_end = (char*)http_find_header_end(buf, len);
    if (!header_end) {
        response->body = string_new_with_length(buf, len);
        /* No head at all: nothing, or bytes that are not HTTP, before the
         * peer closed. It came back as status 0 with no error, which the
         * reverse proxy copied onto its own reply as "HTTP/1.1 0" (#3749,
         * found by the proxy-response fuzzer), and a client read as a
         * response. It is an error, as a head with no status is. */
        if (!response->error)
            response->error = string_new(len ? "the response has no complete head"
                                             : "the connection closed with no response");
        return;
    }
    size_t header_bytes = (size_t)((header_end + 4) - buf);
    /* Its NULs and bare CRs read as SP (#3572), so no field carries
     * another behind a CR and no NUL ends one early. */
    http_head_section_repair(buf, header_bytes);
    size_t body_bytes = len >= header_bytes ? len - header_bytes : 0;
    *header_end = '\0';
    char* status_line = buf;
    response->status_code = response_status_of(status_line);
    if (response->status_code == 0 && !response->error) {
        /* Headers arrived, but the first line does not carry a status, so
         * this is not a response to hand back as a success: a proxy would
         * copy the absent status straight onto its own reply. */
        response->error = string_new("malformed status line in response");
    }

    response->headers = string_new(buf);

    /* De-chunk a `Transfer-Encoding: chunked` body so consumers see
     * the decoded payload, not the raw chunk framing
     * (`13\r\n…\r\n0\r\n\r\n`). Without this, any unknown-length /
     * streamed upstream response (no Content-Length) came back
     * framed — corrupting e.g. VCR record-mode tapes
     * (vcr_record_chunked_dechunk_wish.md). Gated on the header, so
     * only chunked bodies — already garbled today — change shape;
     * on malformed framing we keep the raw bytes. */
    const char* body_start = header_end + 4;
    char* dechunked = NULL;
    size_t dechunked_len = 0;
    int te_chunked = 0;
    (void)http_te_in_block(buf, header_end, &te_chunked);   /* #3670 */
    if (te_chunked) {
        dechunked = http_dechunk(body_start, body_bytes, &dechunked_len);
    }
    if (dechunked) {
        response->body = string_new_with_length(dechunked, dechunked_len);
        free(dechunked);
    } else {
        response->body = string_new_with_length(body_start, body_bytes);
    }
}

/* An empty response object, the shape every path starts from. Shared so a
 * driver filling one in from bytes it read itself starts from exactly what
 * the blocking path starts from. */
HttpResponse* http_response_alloc_empty(void) {
    HttpResponse* response = (HttpResponse*)malloc(sizeof(HttpResponse));
    if (!response) return NULL;
    response->status_code = 0;
    response->body = NULL;
    response->headers = NULL;
    response->error = NULL;
    response->redirect_error = NULL;
    response->effective_url = NULL;
    response->stream = NULL;
    return response;
}

/* A response that says the exchange failed before an answer came, as the
 * blocking path's does for a refused dial, a failed send or a connection
 * closed mid-answer: no status, `why` as its error. A driver that gave up on
 * the upstream hands this to the proxy exchange, which counts the failure,
 * retries where it may and otherwise turns it into the 502 or 504 the client
 * is owed. */
HttpResponse* http_response_alloc_failed(const char* why) {
    HttpResponse* response = http_response_alloc_empty();
    if (!response) return NULL;
    response->error = string_new(why ? why : "upstream failed");
    return response;
}

/* ---- What a driver needs to read from an outbound request ---- */

const char* http_request_method_of(const HttpClientRequest* req) {
    return req ? req->method : NULL;
}

const char* http_request_url_of(const HttpClientRequest* req) {
    return req ? req->url : NULL;
}

const char* http_request_body_of(const HttpClientRequest* req, int* out_len) {
    if (out_len) *out_len = req ? req->body_len : 0;
    return req ? req->body : NULL;
}

HttpClientPool* http_request_pool_of(const HttpClientRequest* req) {
    return req ? req->pool : NULL;
}

const char* http_request_content_type_of(const HttpClientRequest* req) {
    return req ? req->content_type : NULL;
}

/* ---- Upstream connections for a driver that cannot block ----
 *
 * The blocking client dials inside its own call and waits there. A driver
 * running many connections on one thread cannot: it needs the descriptor
 * before the connection is established, so it can wait for that the same way
 * it waits for everything else.
 *
 * The idle pool is the same pool the blocking path uses, so a connection one
 * of them finishes with is available to the other, and a reused connection is
 * ready to write immediately.
 */
/* The idle pool is shared with the blocking client, which reads its sockets
 * expecting them to block. A driver that cannot block needs the opposite, so
 * the mode belongs to the borrower and is set when it takes one.
 *
 * It is only set when it differs. A pooled connection remembers the mode it
 * carries, so a proxy, where the same borrower takes the same connections
 * over and over, changes it once and never again; setting it unconditionally
 * cost two fcntl calls per borrow in each direction, four per request, on
 * sockets that were already right. */
static void http_socket_set_nonblocking(int fd, int on) {
    if (fd < 0) return;
#ifdef _WIN32
    u_long nb = on ? 1 : 0;
    ioctlsocket(fd, FIONBIO, &nb);
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return;
    int want = on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    if (want != flags) fcntl(fd, F_SETFL, want);
#endif
}

int http_upstream_acquire(HttpClientPool* pool, const char* host, int port,
                          HttpUpstreamConn* out) {
    return http_upstream_acquire_ex(pool, host, port, 1, out);
}

/* A fresh transport on `out`, the pool key kept. No descriptor until one is
 * dialled or taken from the pool: -1, which is what every caller tests
 * (sockfd >= 0). It was 0, so a dial that failed before it made a socket (a
 * name that does not resolve) left descriptor 0 behind as this connection's,
 * and the proxy event loop closed it when the connection ended: the
 * program's stdin, or whatever connection held 0 by then (#3248). */
static void upstream_reset(HttpUpstreamConn* out) {
    out->t.sockfd = -1;
    out->t.nonblocking = 0;
    out->t.applied_timeout_ns = -1;
    /* Set by hand like its neighbours: transport_close frees whatever is
     * here, so an uninitialised pointer would be freed. */
    out->t.rxbuf = NULL;
    out->t.rxcap = 0;
#ifdef AETHER_HAS_OPENSSL
    out->t.ssl = NULL;
    out->t.owned_ctx = NULL;
#endif
    out->reused = 0;
    out->connecting = 0;
    out->addr_n_tried = 0;
    out->addr_total = 0;
    out->dial_host[0] = '\0';
    out->dial_port = 0;
    out->resolver = NULL;
    out->lookup = 0;
}

/* FNV-1a over an address's family, port and bytes: what tells one resolved
 * address from another. */
static unsigned upstream_addr_hash(const struct sockaddr_storage* a) {
    const unsigned char* p;
    size_t n;
    unsigned h = 2166136261u;
    if (a->ss_family == AF_INET6) {
        const struct sockaddr_in6* a6 = (const struct sockaddr_in6*)a;
        p = (const unsigned char*)&a6->sin6_addr; n = 16;
        h = (h ^ 6u) * 16777619u;
        h = (h ^ (unsigned)a6->sin6_port) * 16777619u;
    } else {
        const struct sockaddr_in* a4 = (const struct sockaddr_in*)a;
        p = (const unsigned char*)&a4->sin_addr; n = 4;
        h = (h ^ 4u) * 16777619u;
        h = (h ^ (unsigned)a4->sin_port) * 16777619u;
    }
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

/* Dial `host` over the resolved addresses this connection has not tried yet.
 * Non-blocking, so only an address that fails at once (no route to that
 * family, a refusal the kernel already knows) moves on here; one still
 * connecting is the answer, and http_upstream_redial carries on from the
 * rest if it then fails -- the usual case being a name whose IPv6 address
 * comes first and whose server listens on IPv4 alone. */
static int upstream_dial(const char* host, int port, HttpUpstreamConn* out) {
    AetherAddrList addrs;
    int resolved = 0;
#if HTTP_RESOLVER
    /* A caller that may not wait dials from its resolver's answer, and is
     * told when the answer is still to come or the name does not resolve
     * (#3267). */
    if (out->resolver) {
        int got = http_resolver_answer(out->resolver, host, port, &addrs);
        if (got <= 0) {
            out->lookup = got == 0 ? 1 : -1;
            return -1;
        }
        resolved = 1;
    }
#endif
    if (!resolve_dial_addr(host, port, &addrs, &resolved)) return -1;
    /* The family that last connected to this upstream first: a connect in
     * flight is waited on, not cut short, so the order is what keeps a slow
     * refusal (Windows takes about two seconds over ::1) to the first
     * connection rather than every one. */
    aether_net_order(host, port, &addrs);
    out->addr_total = addrs.n;
    out->dial_host[0] = '\0';
    size_t host_len = strlen(host);
    if (addrs.n > 1 && host_len < sizeof(out->dial_host)) {
        memcpy(out->dial_host, host, host_len + 1);
        out->dial_port = port;
    }

    for (int i = 0; i < addrs.n; i++) {
        unsigned h = upstream_addr_hash(&addrs.ss[i]);
        int seen = 0;
        for (int k = 0; k < out->addr_n_tried; k++) if (out->addr_tried[k] == h) seen = 1;
        if (seen) continue;
        if (out->addr_n_tried < (int)(sizeof(out->addr_tried) / sizeof(out->addr_tried[0])))
            out->addr_tried[out->addr_n_tried++] = h;

        int fd = (int)socket(addrs.ss[i].ss_family, SOCK_STREAM, 0);
        if (fd < 0) continue;
#ifdef _WIN32
        u_long nb = 1;
        ioctlsocket(fd, FIONBIO, &nb);
#else
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#endif
        int nodelay = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char*)&nodelay, sizeof(nodelay));

        out->t.sockfd = fd;
        out->t.nonblocking = 1;      /* dialled non-blocking just above */
        out->reused = 0;
        if (connect(fd, (struct sockaddr*)&addrs.ss[i], addrs.len[i]) == 0) {
            out->connecting = 0;
            if (out->dial_host[0])
                aether_net_note_family(out->dial_host, out->dial_port, addrs.ss[i].ss_family);
            return fd;
        }
#ifdef _WIN32
        int err = WSAGetLastError();
        int in_progress = (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS);
#else
        int in_progress = (errno == EINPROGRESS || errno == EWOULDBLOCK);
#endif
        if (in_progress) {
            out->connecting = 1;      /* finished when the descriptor is writable */
            return fd;
        }
        close(fd);
        out->t.sockfd = -1;
    }
    out->addr_n_tried = out->addr_total;   /* nothing left to redial to */
    return -1;
}

/* `allow_pool` is 0 when the caller has just been burned by a pooled
 * connection the upstream had closed. Taking another one from the same pool
 * could hand it a second corpse, and the retry after that is the one the
 * client never gets an answer from. */
static int upstream_acquire(HttpClientPool* pool, const char* host, int port,
                            int allow_pool, HttpResolver* resolver,
                            HttpUpstreamConn* out) {
    if (!out || !host || port <= 0) return -1;
    /* The owner it came from is the owner it goes back to
     * (http_upstream_release), whichever way it was got. */
    out->pool = pool;
    /* Field by field, not memset over the struct. Most of this object is a
     * 512 byte pool key, and blanking it wrote nine cache lines per request
     * that the very next line overwrites with about forty bytes. Those lines
     * are cold once more than a handful of connections are in flight, which
     * is where this path's last-level misses were coming from. Every field the
     * code goes on to read is still given the value the memset gave it. */
    upstream_reset(out);
    out->pool_key[0] = '\0';

    http_pool_key(out->pool_key, sizeof(out->pool_key), host, port, 0,
                  host, port, 0, NULL);
    if (allow_pool &&
        (allow_pool == HTTP_POOL_TAKE_CHECKED ? http_pool_take_open(pool, out->pool_key, &out->t)
                                              : http_pool_take(pool, out->pool_key, &out->t))) {
        out->reused = 1;
        out->connecting = 0;
        if (out->t.nonblocking != 1) {
            http_socket_set_nonblocking(out->t.sockfd, 1);
            out->t.nonblocking = 1;
        }
        return out->t.sockfd;
    }
    out->resolver = resolver;
    return upstream_dial(host, port, out);
}

int http_upstream_acquire_ex(HttpClientPool* pool, const char* host, int port,
                             int allow_pool, HttpUpstreamConn* out) {
    return upstream_acquire(pool, host, port, allow_pool, NULL, out);
}

int http_upstream_has_next(HttpUpstreamConn* c) {
    return c && !c->reused && c->addr_n_tried < c->addr_total;
}

int http_upstream_redial(const char* host, int port, HttpUpstreamConn* c) {
    if (!http_upstream_has_next(c) || !host) return -1;
    /* A fresh transport; the tried set carries over, and so does the
     * resolver a dial that may not wait asks (#3267). */
    unsigned tried[8];
    int n_tried = c->addr_n_tried;
    HttpResolver* resolver = c->resolver;
    memcpy(tried, c->addr_tried, sizeof tried);
    upstream_reset(c);
    memcpy(c->addr_tried, tried, sizeof tried);
    c->addr_n_tried = n_tried;
    c->resolver = resolver;
    return upstream_dial(host, port, c);
}

int http_upstream_acquire_nb(HttpClientPool* pool, const char* host, int port,
                             int allow_pool, HttpResolver* resolver,
                             HttpUpstreamConn* out) {
    return upstream_acquire(pool, host, port, allow_pool, resolver, out);
}

int http_upstream_lookup(const HttpUpstreamConn* c) {
    return c ? c->lookup : 0;
}

/* Did the connect this driver started actually succeed? A refused connection
 * makes the descriptor writable too, with the reason in SO_ERROR, so
 * writability alone is not the answer. */
int http_upstream_connected(HttpUpstreamConn* c) {
    if (!c || c->t.sockfd < 0) return -1;
    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(c->t.sockfd, SOL_SOCKET, SO_ERROR, (char*)&err, &len) != 0)
        return -1;
    if (err != 0) return -1;

    /* SO_ERROR is 0 for a connect that has finished and for one still in
     * flight alike, so on its own it cannot tell them apart. A socket with no
     * peer yet fails getpeername with ENOTCONN, which does.
     *
     * This matters because a caller is woken by a poller, and a poller may
     * wake it for another descriptor, or for no reason at all: both epoll and
     * kqueue are allowed to report spurious readiness. Reading any wakeup as
     * "the connect finished" writes the request into a socket that has no
     * peer, which fails with ENOTCONN and looks like the upstream refusing. */
    struct sockaddr_storage peer;
    socklen_t peerlen = sizeof(peer);
    if (getpeername(c->t.sockfd, (struct sockaddr*)&peer, &peerlen) != 0)
        return errno == ENOTCONN ? 0 : -1;

    c->connecting = 0;
    if (c->dial_host[0]) {
        aether_net_note_family(c->dial_host, c->dial_port, peer.ss_family);
        c->dial_host[0] = '\0';
    }
    return 1;
}

/* Does `v`, `vl` bytes not NUL-terminated, hold `needle`, ignoring case? */
static int http_span_has_ci(const char* v, size_t vl, const char* needle) {
    size_t nl = strlen(needle);
    for (size_t i = 0; i + nl <= vl; i++)
        if (strncasecmp(v + i, needle, nl) == 0) return 1;
    return 0;
}

/* One rule for both clients, so the proxy event loop stops pooling a
 * connection the upstream said it would close (#3259). The Connection value
 * is read where it lies: the loop asks this of every response it pools a
 * connection after, and copying the value out to look at it was an
 * allocation on each one that had the header (#3281). */
int http_response_head_keeps_conn(const char* head, size_t header_bytes) {
    if (!head || header_bytes < 4) return 0;
    /* The final response's head decides, not an interim one before it. */
    size_t interim = http_interim_scan(head, header_bytes);
    head += interim;
    header_bytes -= interim;
    if (header_bytes < 4) return 0;
    const char* end = head + header_bytes - 4;
    const char* status_end = (const char*)memchr(head, '\n', (size_t)(end - head));
    const char* v = NULL;
    size_t vl = 0;
    if (status_end &&
        http_find_header_span(status_end + 1, end, "Connection", NULL, 0, NULL, &v, &vl) > 0)
        return !http_span_has_ci(v, vl, "close");
    return strncmp(head, "HTTP/1.0", 8) != 0;   /* 1.0 closes unless it says otherwise */
}

/* Hand the connection back to the pool it was acquired for, or close it. A
 * connection is only worth keeping when the response that came over it ended
 * where its own framing said it would, which is the caller's decision to
 * make. Acquired with no pool, it is closed. */
void http_upstream_release(HttpUpstreamConn* c, int keep) {
    if (!c || c->t.sockfd < 0) return;
    if (keep && c->pool) {
        /* Left as it is: whoever takes it next sets what it needs, and in a
         * proxy that is this driver again. */
        http_pool_put(c->pool, c->pool_key, &c->t);
    } else {
        transport_close(&c->t);
    }
    c->t.sockfd = -1;
}

/* ---- The upstream exchange: write the request, read one response ----
 *
 * Everything on a client call that waits for the peer happens here, and
 * nothing else does. A driver that owns its thread loops until the exchange
 * says DONE, and never sees a WANT because a blocking transport does not
 * produce one. A driver that cannot block hands the descriptor to a poller on
 * a WANT and comes back. Both run this code, so there is one implementation
 * of what a request looks like on the wire and one of when a response has
 * finished arriving.
 *
 * The exchange does not own the transport and does not close it: whether a
 * failure is worth a redial is the driver's decision, and only the driver
 * knows whether the connection came from the pool.
 */


void http_exchange_init(HttpExchange* x, Transport* t,
                               const char* head, size_t head_len,
                               const char* body, int body_len,
                               const char* method) {
    memset(x, 0, sizeof(*x));
    x->t = t;
    x->head = head;
    x->head_len = head_len;
    x->body = body;
    x->body_len = body_len;
    x->method = method;
}

void http_exchange_set_timeout(HttpExchange* x, int64_t timeout_ns) {
    if (!x) return;
    x->deadline_ms = timeout_ns > 0
        ? http_now_ms() + (timeout_ns + 999999LL) / 1000000LL
        : 0;
}

/* Would this send/recv have blocked, rather than failed? */
static int http_io_would_block(void) {
#ifdef _WIN32
    int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

/* Why a read or a write on `t` just failed, by kind, read from the error
 * the failing call left (#3846): HTTP_IO_TIMED_OUT when it waited out the
 * socket's receive or send timeout (a would-block on a transport this
 * driver uses blocking, which is how POSIX reports SO_RCVTIMEO and
 * SO_SNDTIMEO, or Winsock's WSAETIMEDOUT), HTTP_IO_WOULD_BLOCK for a
 * non-blocking transport that cannot go on yet, HTTP_IO_RESET when the peer
 * reset or aborted the connection, and HTTP_IO_OTHER for anything else. A
 * timeout and a reset were one "recv timeout or I/O error", which the proxy
 * answers 504 for both. The kinds are in aether_http_internal.h.
 *
 * `n` is what the read or the write returned. A TLS read or write is
 * classified by the TLS layer's own answer, not by errno or
 * WSAGetLastError: a TLS failure that made no failing system call (a
 * protocol error, a bad record) leaves whatever an earlier call set there,
 * and a stale EAGAIN read as a timeout answered 504 and kept an idempotent
 * request from going again. OpenSSL's WANT_READ or WANT_WRITE is the
 * timeout, its SSL_ERROR_SYSCALL a failed system call whose error is this
 * call's, and anything else an I/O error; the pure-TLS client says a
 * timeout of a read or a write by HTTP_PT_TIMED_OUT and a reset by
 * HTTP_PT_RECV_RESET, as its socket recorded them, and any other failure is
 * an I/O error. */
static int http_os_failure_kind(int blocking);
int http_io_failure_kind(const Transport* t, int n) {
    /* -1 is a pure-TLS transport, which this client reads blocking. */
    int blocking = t->nonblocking != 1;
#ifdef AETHER_HAS_OPENSSL
    if (t->ssl) {
        int e = SSL_get_error(t->ssl, n);
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE)
            return blocking ? HTTP_IO_TIMED_OUT : HTTP_IO_WOULD_BLOCK;
        if (e == SSL_ERROR_SYSCALL && n < 0) return http_os_failure_kind(blocking);
        return HTTP_IO_OTHER;
    }
#endif
    if (t->pure_tls) {
        if (n == HTTP_PT_TIMED_OUT)
            return blocking ? HTTP_IO_TIMED_OUT : HTTP_IO_WOULD_BLOCK;
        if (n == HTTP_PT_RECV_RESET) return HTTP_IO_RESET;
        return HTTP_IO_OTHER;
    }
    return http_os_failure_kind(blocking);
}

/* The kind of the error a failed system call left (http_io_failure_kind). */
static int http_os_failure_kind(int blocking) {
#ifdef _WIN32
    int e = WSAGetLastError();
    if (e == WSAEWOULDBLOCK) return blocking ? HTTP_IO_TIMED_OUT : HTTP_IO_WOULD_BLOCK;
    if (e == WSAETIMEDOUT) return HTTP_IO_TIMED_OUT;
    if (e == WSAECONNRESET || e == WSAECONNABORTED) return HTTP_IO_RESET;
#else
    int e = errno;
    if (e == EAGAIN || e == EWOULDBLOCK) return blocking ? HTTP_IO_TIMED_OUT : HTTP_IO_WOULD_BLOCK;
    if (e == ETIMEDOUT) return HTTP_IO_TIMED_OUT;
    if (e == ECONNRESET || e == ECONNABORTED || e == EPIPE) return HTTP_IO_RESET;
#endif
    return HTTP_IO_OTHER;
}

/* What a read that failed before a response, or its head, arrived says, by
 * the kind of failure: the proxy answers 504 for a timeout ("timed out")
 * and 502 for the others (#3846). */
static const char* http_recv_failure_text(int kind, int head_only) {
    if (kind == HTTP_IO_TIMED_OUT)
        return head_only ? "request timed out before the response headers arrived"
                         : "request timed out before the response arrived";
    if (kind == HTTP_IO_RESET)
        return head_only ? "connection reset by the peer before the response headers arrived"
                         : "connection reset by the peer before the response arrived";
    return head_only ? "I/O error before the response headers arrived"
                     : "I/O error before the response arrived";
}

/* What a write that returned `n` (not a byte taken) means for the
 * exchange: a non-blocking transport that cannot go on yet waits for the
 * descriptor (WANT_WRITE); any other failure ends the write, its kind in
 * send_failure. Classified as a failed read is (http_io_failure_kind), by
 * the TLS layer's own answer on a TLS transport: a write on a connection a
 * protocol error ended makes no system call, and a stale EAGAIN read as
 * "not writable yet" kept the event loop waiting for writability until the
 * deadline. */
static int http_exchange_send_failed(HttpExchange* x, int n) {
    int kind = http_io_failure_kind(x->t, n);
    if (kind == HTTP_IO_WOULD_BLOCK) return AE_X_WANT_WRITE;
    x->send_failure = kind;
    return AE_X_ERROR;
}

/* Write the request head, then the body. Bodies are written raw so embedded
 * NULs survive. */
int http_exchange_send(HttpExchange* x) {
    while (x->head_sent < x->head_len) {
        int n = transport_send(x->t, x->head + x->head_sent,
                               (int)(x->head_len - x->head_sent));
        if (n > 0) { x->head_sent += (size_t)n; continue; }
        return http_exchange_send_failed(x, n);
    }
    while (x->body && x->body_sent < x->body_len) {
        int n = transport_send(x->t, x->body + x->body_sent,
                               x->body_len - x->body_sent);
        if (n > 0) { x->body_sent += n; continue; }
        return http_exchange_send_failed(x, n);
    }
    return AE_X_DONE;
}

/* Whether a request whose write ended in `r` (http_exchange_send's result,
 * not DONE) may be written again on a fresh connection (#3824). An
 * idempotent one may. Another may only when none of it went out: an
 * upstream that acts on the head and closes without reading the body ends
 * the write partway, after it has the request, and a second POST is a
 * second order. A write that waited out the socket's send timeout
 * (send_failure HTTP_IO_TIMED_OUT, on every platform) is not written again
 * either: the upstream is alive, only slow, and on Winsock a send that
 * timed out leaves the socket undefined, what it sent included, so a head
 * counted as unsent may have gone. A TLS write counts what the TLS layer
 * accepted, and a record it did not finish is one the upstream cannot
 * decrypt, so cannot act on. */
int http_exchange_send_retryable(const HttpExchange* x, int r) {
    if (http_method_idempotent(x->method)) return 1;
    return r == AE_X_ERROR && x->send_failure != HTTP_IO_TIMED_OUT &&
           x->head_sent == 0 && x->body_sent == 0;
}

/* Read until this response ends where its own framing says it does, or until
 * the peer closes, which is the framing when nothing else declares one. */
int http_exchange_recv(HttpExchange* x) {
    char chunk[8192];
    for (;;) {
        /* The caller's budget covers the whole response, not each recv: a
         * peer dripping one byte per interval never trips SO_RCVTIMEO. */
        if (x->deadline_ms && http_now_ms() >= x->deadline_ms) {
            x->timed_out = 1;
            return AE_X_ERROR;
        }
        int n = transport_recv(x->t, chunk, sizeof(chunk) - 1);
        if (n == 0) { x->peer_closed = 1; return AE_X_DONE; }
        if (n < 0) {
            int kind = http_io_failure_kind(x->t, n);
            if (kind == HTTP_IO_WOULD_BLOCK) return AE_X_WANT_READ;
            x->recv_failure = kind;
            if (kind == HTTP_IO_TIMED_OUT) {
                x->recv_timed_out = 1;
                /* A blocking transport's WANT is its receive timeout, which
                 * the blocking client has always read as a failed read. */
                if (http_io_would_block()) return AE_X_WANT_READ;
            }
            return AE_X_ERROR;
        }
        /* Past the response limit, the read ends there (#3750): a server
         * could make the client grow this buffer for as long as it kept
         * sending. The limit is on the head and the body's payload: a
         * chunked body's framing is not the response's size, and counted
         * it put a body of the limit's size in 512-byte chunks past it, so
         * a proxy refused what fit its cap. What the buffer holds of a
         * chunked body is bounded at twice the limit, framing and all, so
         * chunks of a byte each cannot grow it without bound either. */
        if (x->max_len) {
            size_t cap = x->max_len;
            if (x->framing.chunked)
                cap = x->max_len > (SIZE_MAX - 65536) / 2 ? SIZE_MAX : x->max_len * 2 + 65536;
            if (x->len + (size_t)n > cap) {
                x->too_large = 1;
                return AE_X_ERROR;
            }
        }

        if (x->len + (size_t)n + 1 > x->cap) {
            size_t new_cap = x->cap ? x->cap * 2 : 16384;
            if (x->cap == 0) http_pool_note_rx_alloc(x->rx_pool);
            while (new_cap < x->len + (size_t)n + 1) new_cap *= 2;
            /* #461: the response body is attacker-controlled (a malicious
             * server can flood it), so the doubling buffer is gated through
             * the capability allocator. `cap` carries the old size for the
             * realloc delta and for the error-path free. */
            char* grown = (char*)aether_caps_realloc(x->buf, x->cap, new_cap);
            if (!grown) { x->oom = 1; return AE_X_ERROR; }
            x->buf = grown;
            x->cap = new_cap;
        }
        memcpy(x->buf + x->len, chunk, (size_t)n);
        x->len += (size_t)n;
        x->buf[x->len] = '\0';

        int done = http_response_is_complete(&x->framing, x->buf, x->len, x->method);
        if (x->max_len && x->framing.chunked &&
            x->framing.header_bytes + x->framing.body_decoded > x->max_len) {
            x->too_large = 1;
            return AE_X_ERROR;
        }
        if (done) {
            x->complete = 1;
            return AE_X_DONE;
        }
    }
}

/* Finish with a connection the blocking path used: back to the pool with its
 * receive buffer, or closed and the buffer freed. The one place a request's
 * connection is disposed of once its response has been read. */
static void http_conn_finish(HttpClientPool* pool, int keep, const char* key,
                             Transport* t, char* buf, size_t cap) {
    if (keep && buf && cap <= HTTP_RX_KEEP_MAX && !t->rxbuf) {
        t->rxbuf = buf;
        t->rxcap = cap;
        buf = NULL;
    }
    if (buf) aether_caps_free(buf, cap);
    if (keep) http_pool_put(pool, key, t);
    else      transport_close(t);
}

static HttpResponse* http_request_internal(HttpClientRequest* req) {
    const char* method = req->method;
    const char* url    = req->url;
    const char* body   = req->body;          /* may be NULL */
    int   body_len     = req->body_len;
    const char* content_type = req->content_type;
    http_init();

    HttpResponse* response = (HttpResponse*)malloc(sizeof(HttpResponse));
    if (!response) return NULL;
    response->status_code = 0;
    response->body = NULL;
    response->headers = NULL;
    response->error = NULL;
    response->redirect_error = NULL;
    response->effective_url = NULL;
    response->stream = NULL;

    char host[256];
    /* Sized from the URL, as long as it needs: a fixed path[1024] cut a
     * longer path and sent the request anyway (#2674). Freed once the request
     * head is built, its only reader, and on each return before that. */
    char* path = NULL;
    int port;
    int use_tls;

    if (!parse_url_alloc(url, host, sizeof(host), &port, &path, &use_tls)) {
        response->error = string_new(
            url && strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0
                ? "URL has no scheme: write https:// (or http://) before the host"
                : "malformed URL");
        return response;
    }

    /* An https request the program cannot make (the pure-Aether client
     * selected but not linked, #1849) is the program's to fix: say so
     * before resolving or dialling, so the answer does not depend on the
     * network. It was found only after the TCP connect, and when the
     * connect failed first (a server not up yet, a loaded machine) the
     * request reported "connection failed" instead. */
    if (use_tls) {
        const char* missing = http_tls_backend_missing(req);
        if (missing) {
            free(path);
            response->error = string_new(missing);
            return response;
        }
    }

    /* Forward-proxy resolution (aether#1012). Default is direct. When a proxy
     * applies, we CONNECT to the proxy's host/port instead of the target's;
     * the original target host/port stay in `host`/`port` for the Host header,
     * the CONNECT line (https), and the absolute-form request line (http). */
    char connect_host[256];
    int  connect_port;
    int  via_proxy = 0;
    {
        char phost[256];
        int  pport = 0;
        const char* perr = NULL;
        /* A Unix socket is local: no proxy stands between. */
        int pr = req->unix_socket ? 0
               : resolve_proxy_for(req, host, use_tls,
                                   phost, sizeof(phost), &pport, &perr);
        if (pr < 0) {
            free(path);
            response->error = string_new(perr ? perr : "proxy error");
            return response;
        }
        if (pr == 1) {
            via_proxy = 1;
            snprintf(connect_host, sizeof(connect_host), "%s", phost);
            connect_port = pport;
        } else {
            snprintf(connect_host, sizeof(connect_host), "%s", host);
            connect_port = port;
        }
    }

    /* From here the socket connects to connect_host:connect_port (the proxy
     * when via_proxy, else the origin). Rebind the resolve/connect variables. */
    const char* dial_host = connect_host;
    int         dial_port = connect_port;
    /* Over a Unix socket the endpoint is the path, and the pool keys its
     * connections by it: port -1 marks it as no TCP endpoint. The sandbox
     * is asked here, for every request, not only when one dials: a pooled
     * connection opened outside an enforce block must not carry a request
     * made inside one past the check. */
    if (req->unix_socket) {
        dial_host = req->unix_socket;
        dial_port = -1;
        if (!aether_sandbox_check("fs_write", req->unix_socket)) {
            free(path);
            response->error = string_new(
                "denied by sandbox: a Unix socket connect needs fs_write on its path");
            return response;
        }
    } else {
        /* The same for TCP, as std.net's connect asks it: the endpoint the
         * socket goes to, and through a proxy the origin as well, since the
         * request reaches the origin all the same. Asked on every request,
         * so neither a pooled connection nor a redirect hop (each comes back
         * through here) gets past it. */
        char tcp_res[300];
        if (!aether_sandbox_check("tcp", aether_net_resource(tcp_res, sizeof tcp_res,
                                                             dial_host, dial_port)) ||
            (via_proxy &&
             !aether_sandbox_check("tcp", aether_net_resource(tcp_res, sizeof tcp_res,
                                                              host, port)))) {
            free(path);
            response->error = string_new(via_proxy
                ? "denied by sandbox: an HTTP request through a proxy needs tcp on the proxy and on the origin"
                : "denied by sandbox: an HTTP request needs tcp on its host and port");
            return response;
        }
    }

    /* The dial address, resolved lazily (#1719).
     *
     * Resolution used to run unconditionally, above the pool lookup, so every
     * request resolved the backend host and threw the answer away on a pooled
     * hit -- a lock-taking call per request for a result nobody used. Only the
     * two http_dial sites consume it, and the pool key is built from
     * dial_host/dial_port rather than the resolved address, so nothing before
     * a dial needs it.
     *
     * Both dial sites go through resolve_dial_addr, which resolves at most
     * once per request: the send-failure retry below re-dials a connection
     * that came from the pool, and that is precisely the path where the first
     * resolve was skipped.
     *
     * One deliberate behaviour change falls out of this: a request that hits a
     * live pooled connection now succeeds even if the host has since stopped
     * resolving, where before it failed with "could not resolve host". An open
     * connection does not need DNS, and holding an established socket hostage
     * to a resolver blip is the less useful behaviour -- it is also what nginx
     * does. A request that has to dial still fails exactly as it did. */
    AetherAddrList serv_addr;
    int serv_addr_resolved = 0;

    /* Zero-initialised so applied_timeout_ns starts at the "nothing applied"
     * sentinel rather than stack garbage, which the reuse guard would read as
     * a real value and wrongly skip the setsockopt. */
    Transport t = {0};
    t.applied_timeout_ns = -1;
    char pool_key[HTTP_POOL_KEY_MAX];
    /* The TLS backend is part of a connection's identity: 1 = OpenSSL,
     * 2 = pure-Aether. A pooled OpenSSL connection must never serve a request
     * that asked for the pure client, or the reverse. */
    int tls_kind = use_tls ? (http_client_use_pure_tls(req) ? 2 : 1) : 0;
    http_pool_key(pool_key, sizeof(pool_key), host, port, tls_kind,
                  dial_host, dial_port, http_req_verify_mode(req), req->cafile);
    /* A streaming response hands the transport to the caller, who may abandon
     * it mid-body, so those connections are never pooled in either direction.
     * A caller who set their own Connection header gets exactly that, and a
     * connection the peer is about to close is not worth keeping. */
    int pool_this = req->pool && !req->stream &&
                    !header_already_set(req, "Connection");
    int reused = 0;
    /* A request that may not be sent twice is not sent again after a failure
     * at the read (below), so its pooled connection is checked first
     * (http_pool_take_open, #3824). */
    int idempotent = http_method_idempotent(method);
    if (pool_this && (idempotent ? http_pool_take(req->pool, pool_key, &t)
                                 : http_pool_take_open(req->pool, pool_key, &t))) {
        /* This path reads with a timeout on the socket and expects it to
         * block. A driver may have left this connection non-blocking, where
         * a read that would wait returns EAGAIN, which this path reads as a
         * timeout. Put it back, and only when it differs. */
        if (t.nonblocking != 0) {
            http_socket_set_nonblocking(t.sockfd, 0);
            t.nonblocking = 0;
        }
        /* An idempotent request takes it without probing it first (#1719).
         *
         * This used to poll the socket before reusing it, one syscall on
         * every request through the pool, to catch a peer that had closed
         * during the idle window. For a request that may be sent again the
         * read path handles that case better: nothing coming back on a pooled
         * connection and it redials and resends. The poll only moved the
         * discovery earlier at the cost of asking the kernel every time. A
         * request that may not be sent again pays it (#3824).
         *
         * The other thing it caught — bytes waiting on a supposedly idle
         * connection, which would be read as the head of this response — is
         * caught below instead, by checking that what came back actually
         * starts a response. That costs nothing and is a stronger check: the
         * poll only knew that something was readable, not what it was. */
        reused = 1;
        transport_apply_timeouts(&t, req->timeout_ns);
    }
    if (!reused) {
        if (!(req->unix_socket || resolve_dial_addr(dial_host, dial_port, &serv_addr,
                               &serv_addr_resolved))) {
            free(path);
            response->error = string_new(via_proxy ? "could not resolve proxy host"
                                                   : "could not resolve host");
            return response;
        }

        char* dial_err = NULL;
        if (http_dial(req, &serv_addr, dial_host, dial_port, host, port, use_tls, via_proxy, &t, &dial_err) != 0) {
            free(path);
            response->error = string_new(dial_err ? dial_err : "connection failed");
            free(dial_err);
            return response;
        }
    }

    /* Build the header block in a heap-allocated growing buffer so
     * we're not bounded by a 4K stack array. Body goes out as a
     * separate transport_send so binary payloads with embedded NULs
     * survive (the previous "%s" snprintf path would have truncated
     * at the first NUL — wasn't a problem in practice because the
     * v1 wrappers only sent textual JSON, but v2 takes body+len). */
    size_t hdr_cap = 0, hdr_len = 0;
    HttpReqHead head_params = {
        req, method, path, host, port, via_proxy, use_tls,
        body, body_len, content_type, pool_this
    };
    char* hdr = http_build_request_head(&head_params, &hdr_len, &hdr_cap);
    free(path);   /* the head holds the request line now */
    path = NULL;
    if (!hdr) {
        transport_close(&t);
        response->error = string_new("out of memory building request");
        return response;
    }

    /* Accumulator for the buffered read below, declared here because the
     * reuse retry rewinds to `send_request` and has to reset it. */
    char*  full_response = NULL;
    size_t total_len = 0;
    size_t cap = 0;
    int    n = 0;
    int    recv_err = 0;
    int    timed_out = 0;   /* the whole-request budget ran out mid-response */
    int    waited_out = 0;  /* ... or a read waited its whole timeout (#3825) */
    int    recv_kind = HTTP_IO_OTHER;   /* why a failed read failed (#3846) */
    int    rx_complete_at_deadline = 0;  /* ... but the response had already ended */
    int    truncated = 0;
    HttpRespFraming framing = {0};
    /* A pooled connection the peer closed while it sat idle is
     * indistinguishable from a live one until it is used. Measured against an
     * upstream that closes after every response, 4% of requests landed in
     * that window. One redial covers it, bounded to a connection that came
     * from the pool. A failed write is retried for an idempotent method, and
     * for another only when none of the request went out
     * (http_exchange_send_retryable): an upstream may act on the head and
     * close without reading the body. A failure at the read with no
     * response byte is retried for an idempotent method only (#3824): the
     * upstream may have read the request whole and acted on it before the
     * connection ended, and RFC 9110 9.2.2 lets a client repeat only a
     * request whose repeat does no more. A non-idempotent one took its
     * connection checked (http_pool_take_open), so an idle close is found
     * before the write. */
    int retried = 0;
    HttpExchange tx;
    int send_r;

send_request:
    http_exchange_init(&tx, &t, hdr, hdr_len, body, body_len, method);
    /* A write that waited out SO_SNDTIMEO on this blocking transport is a
     * failed write of the timeout kind, which only an idempotent request
     * writes again (http_exchange_send_retryable). */
    send_r = http_exchange_send(&tx);
    if (send_r != AE_X_DONE) {
        if (reused && !retried && http_exchange_send_retryable(&tx, send_r)) {
            retried = 1;
            reused = 0;
            transport_close(&t);
            char* rd_err = NULL;
            /* This connection came from the pool, so the resolve above was
             * skipped; do it now. A failure here just means no retry. */
            if ((req->unix_socket || resolve_dial_addr(dial_host, dial_port, &serv_addr,
                                  &serv_addr_resolved))
                && http_dial(req, &serv_addr, dial_host, dial_port, host, port, use_tls, via_proxy, &t, &rd_err) == 0) {
                free(rd_err);
                goto send_request;
            }
            free(rd_err);
        }
        aether_caps_free(hdr, hdr_cap);
        transport_close(&t);
        response->error = string_new("send failed");
        return response;
    }

    /* Streaming mode (#1004): read only the header block, then hand the
     * still-open transport to an HttpStream so the caller pulls the body
     * incrementally (peak memory = one read window, not O(Content-Length)).
     * The buffered read-until-EOF path below is skipped. */
    if (req->stream) {
        /* A stream is never taken from the pool, so it never retries and the
         * request buffer is done with here. */
        aether_caps_free(hdr, hdr_cap);
        hdr = NULL;
        char   sbuf[8192];
        char*  hb = NULL;        /* headers + any over-read body bytes */
        size_t hlen = 0, hcap = 0;
        char*  hend = NULL;
        int    sn, serr = 0;
        /* The head is bounded as a buffered response is, in size by the
         * response limit and in time by the request's timeout as a whole
         * (#3750): it was read for as long as a server kept sending header
         * bytes, each inside the per-read timeout, into a buffer that grew
         * to match. */
        int64_t head_max = http_request_max_response(req);
        int64_t head_due = req->timeout_ns > 0
            ? (int64_t)http_now_ms() + (req->timeout_ns + 999999LL) / 1000000LL : 0;
        while ((sn = transport_recv(&t, sbuf, sizeof(sbuf))) > 0) {
            if (head_max > 0 && hlen + (size_t)sn > (size_t)head_max) {
                free(hb);
                transport_close(&t);
                response->error = http_response_too_large_error(head_max);
                return response;
            }
            if (head_due && (int64_t)http_now_ms() >= head_due) {
                free(hb);
                transport_close(&t);
                response->error = string_new("request timed out before the response headers arrived");
                return response;
            }
            if (hlen + (size_t)sn + 1 > hcap) {
                size_t nc = hcap ? hcap * 2 : 16384;
                while (nc < hlen + (size_t)sn + 1) nc *= 2;
                char* nb = (char*)realloc(hb, nc);
                if (!nb) {
                    free(hb);
                    transport_close(&t);
                    response->error = string_new("out of memory reading response headers");
                    return response;
                }
                hb = nb; hcap = nc;
            }
            memcpy(hb + hlen, sbuf, (size_t)sn);
            hlen += (size_t)sn;
            hb[hlen] = '\0';
            /* Found past any NUL, as the buffered reader finds it (#3556):
             * strstr stopped at a NUL in the header section, and this kept
             * reading for an end it had already been sent. */
            /* Interim 1xx heads first (http_interim_prefix): dropped, and
             * the final head read after them. */
            size_t interim = http_interim_scan(hb, hlen);
            if (interim) {
                memmove(hb, hb + interim, hlen - interim);
                hlen -= interim;
                hb[hlen] = '\0';
            }
            hend = (char*)http_find_header_end(hb, hlen);
            if (hend) break;
        }
        /* Read from the error the failed read left, before anything else
         * can change it: a timeout and a reset are told apart (#3846). */
        int skind = sn < 0 ? http_io_failure_kind(&t, sn) : HTTP_IO_OTHER;
        if (sn < 0) serr = 1;
        if (!hend) {
            free(hb);
            transport_close(&t);
            response->error = string_new(
                serr ? http_recv_failure_text(skind, 1)
                     : "connection closed before response headers");
            return response;
        }

        size_t header_bytes = (size_t)((hend + 4) - hb);
        size_t over_len     = hlen - header_bytes;   /* body bytes already read */
        http_head_section_repair(hb, header_bytes);  /* NULs and bare CRs as SP (#3572) */
        *hend = '\0';                                 /* isolate the header block */

        response->status_code = response_status_of(hb);
        response->headers = string_new(hb);

        /* Framing: chunked wins over Content-Length; neither => read-until-close.
         * A response that carries no body (one to HEAD, a 1xx, a 204, a 304)
         * ends here whatever those say, by the rule the buffered reader keeps
         * (http_response_is_complete, #3551): read by its headers, a HEAD
         * answered with a Content-Length waited for a body until the timeout,
         * and a 204 without one for the connection to close. A declared length
         * the reader cannot use is still refused, as the buffered reader
         * refuses it. */
        int no_body = no_body_expected(response->status_code, method);
        int       is_chunked = 0;
        long long clen = -1;
        /* Every Transfer-Encoding field as one list (#3670): chunked last is
         * chunked, and any other final coding is read to the close with its
         * Content-Length unread, as the buffered reader frames it. */
        int te_fields = http_te_in_block(hb, hend, &is_chunked);
        if (te_fields == 0) {
            char* cl = http_extract_response_header(hb, "Content-Length");
            if (cl) {
                /* Read as the buffered path reads it (#3520): strtoll took
                 * "5abc" as 5 and a negative length as read-until-close. */
                uint64_t declared = 0;
                int ok = http_parse_count(cl, strlen(cl), 10, (uint64_t)INT64_MAX,
                                          &declared) == 0;
                free(cl);
                if (!ok) {
                    free(hb);
                    transport_close(&t);
                    response->error = string_new(
                        HTTP_CLIENT_AMBIGUOUS_FRAMING);
                    return response;
                }
                clen = (long long)declared;
            }
        }

        struct HttpStream* st = (struct HttpStream*)calloc(1, sizeof(struct HttpStream));
        if (!st) {
            free(hb);
            transport_close(&t);
            response->error = string_new("out of memory");
            return response;
        }
        st->t = t;                 /* transfer ownership of the open transport */
        if (no_body) {
            /* Bytes past the header section are not this response's body,
             * and no read hands them out as one. They are kept all the same:
             * after a 101 Switching Protocols they are the first bytes of
             * the protocol switched to, which http_response_take_conn_raw
             * gives back with the connection. */
            st->eof = 1;
        } else if (is_chunked) {
            st->chunked = 1;
            st->chunk_state = 0;   /* start by reading a chunk-size line */
        } else if (clen >= 0) {
            st->content_remaining = clen;
            if (clen == 0) st->eof = 1;   /* declared empty body */
        } else {
            st->read_until_close = 1;
        }
        if (over_len > 0) {
            st->pending = (char*)malloc(over_len);
            if (!st->pending) {
                free(hb);
                http_stream_free(st);   /* closes the transport it now owns */
                response->error = string_new("out of memory");
                return response;
            }
            memcpy(st->pending, hend + 4, over_len);
            st->pending_len = (int)over_len;
            st->pending_cap = (int)over_len;
        }
        free(hb);
        response->stream = st;
        return response;           /* transport stays open, owned by the stream */
    }

    /* Read to the end of THIS response, not to end of connection: the header
     * block, then exactly the body its framing declares. Reading to EOF works
     * only when the connection is the delimiter, which is what made every
     * request cost a fresh connection (#1653). `body_target` is the total
     * byte count that ends the response, or 0 while it is still unknown.
     * The accumulator grows by doubling; a realloc per recv was quadratic on
     * large responses. */
    {
        HttpExchange rx;
        http_exchange_init(&rx, &t, NULL, 0, NULL, 0, method);
        rx.rx_pool = req->pool;   /* counts its fresh receive buffers */
        /* A connection from the pool may carry the buffer its last response
         * was read into (#2160). Hand it to the exchange empty, and let it
         * grow from there instead of from nothing. Ownership moves: the
         * connection no longer frees it. */
        if (t.rxbuf) {
            rx.buf = t.rxbuf;
            rx.cap = t.rxcap;
            rx.len = 0;
            t.rxbuf = NULL;
            t.rxcap = 0;
        }
        /* The caller's timeout is a budget for the whole response, not for
         * each recv: SO_RCVTIMEO alone let a peer that dribbles a byte just
         * inside the limit hold the request open indefinitely. */
        http_exchange_set_timeout(&rx, req->timeout_ns);
        int64_t max_response = http_request_max_response(req);
        rx.max_len = max_response > 0 ? (size_t)max_response : 0;
        int rc = http_exchange_recv(&rx);
        timed_out = rx.timed_out;
        /* The budget ran out, or the socket's receive timeout (the same
         * length, SO_RCVTIMEO) fired first (recv_timed_out, on every
         * platform): the upstream held the connection silent. */
        waited_out = rx.timed_out || rx.recv_timed_out;
        recv_kind = waited_out ? HTTP_IO_TIMED_OUT : rx.recv_failure;
        rx_complete_at_deadline = rx.complete || rx.peer_closed;
        full_response = rx.buf;
        total_len     = rx.len;
        cap           = rx.cap;
        framing       = rx.framing;
        /* A response that never said where its body ends is not one to hand
         * back: the bytes it did not account for belong to nothing, and on a
         * pooled connection they would be read as the head of the next
         * response. */
        if (rx.framing.invalid) {
            aether_caps_free(hdr, hdr_cap);
            aether_caps_free(full_response, cap);
            transport_close(&t);
            response->error = string_new(
                HTTP_CLIENT_AMBIGUOUS_FRAMING);
            return response;
        }
        if (rx.oom) {
            aether_caps_free(hdr, hdr_cap);
            aether_caps_free(full_response, cap);
            transport_close(&t);
            response->error = string_new("out of memory reading response");
            return response;
        }
        if (rx.too_large) {
            aether_caps_free(hdr, hdr_cap);
            aether_caps_free(full_response, cap);
            transport_close(&t);
            response->error = http_response_too_large_error(max_response);
            return response;
        }
        /* A WANT on a blocking transport is SO_RCVTIMEO firing, not a socket
         * with more to say later: this driver owns its thread and never asked
         * for a non-blocking one. Treating it as anything but a failed read
         * is what once let a timed-out request return an empty 0-status
         * response that the caller could not tell from a silent server. */
        if (rc == AE_X_ERROR || rc == AE_X_WANT_READ || rc == AE_X_WANT_WRITE)
            recv_err = 1;
        /* The response declared its own length and stopped short of it. The
         * body we hold is a prefix of the real one, and handing that back as
         * a successful response makes a truncated payload indistinguishable
         * from a complete one: a proxy forwards a short body as if it were
         * whole, and a caller parses whatever arrived. A response with no
         * declared framing is not this case, because there the close IS the
         * framing. */
        truncated = rx.framing.definite && !rx.complete;
        n = 0;
    }
    /* Nothing at all came back on a connection that came from the pool: the
     * peer had closed it, most likely while it sat idle. Redial once and send
     * again, for an idempotent method only (#3824): the peer may also have
     * read the request whole and closed without answering, and then a
     * second POST is a second order. A non-idempotent request gets the error,
     * as the event loop gives it, and the proxy answers 502. The desync case
     * below is the same reasoning: what came back was not an answer to this
     * request. */
    /* A pooled connection that answers with something that is not a response
     * was carrying bytes nobody asked for, and reading them as this
     * response's head would desynchronise everything after it. Same treatment
     * as no answer at all: retire the connection and ask again on a fresh
     * one. Only for a connection that came from the pool — a freshly dialled
     * one returning nonsense is the upstream's answer, not a stale socket. */
    /* Not after the request's timeout (#3825): an upstream that held the
     * connection silent for all of it did not close it, and it may be
     * working on the request. Sent again, the request cost a second whole
     * timeout before the proxy answered 504, and the upstream had it twice;
     * the event loop answers 504 at the first (ev_expire). */
    int desynced = reused && total_len > 0
                && (total_len < 5 || strncmp(full_response, "HTTP/", 5) != 0);

    if ((total_len == 0 || desynced) && reused && !retried && idempotent && !waited_out) {
        retried = 1;
        reused = 0;
        transport_close(&t);
        char* rd_err = NULL;
        /* Pooled connection, so the resolve was skipped; do it now. */
        if ((req->unix_socket || resolve_dial_addr(dial_host, dial_port, &serv_addr,
                              &serv_addr_resolved))
            && http_dial(req, &serv_addr, dial_host, dial_port, host, port, use_tls, via_proxy, &t, &rd_err) == 0) {
            free(rd_err);
            aether_caps_free(full_response, cap);
            full_response = NULL;
            total_len = 0;
            cap = 0;
            recv_err = 0;
            /* All of it: what the stale connection's bytes set (invalid,
             * repaired, body_decoded) says nothing of the redial's. */
            memset(&framing, 0, sizeof framing);
            goto send_request;
        }
        /* The redial failed too, so the upstream is gone rather than the
         * pooled connection being stale. Say that instead of handing back an
         * empty status-0 response. */
        aether_caps_free(hdr, hdr_cap);
        aether_caps_free(full_response, cap);
        response->error = string_new(rd_err ? rd_err : "connection failed");
        free(rd_err);
        return response;
    }

    aether_caps_free(hdr, hdr_cap);
    hdr = NULL;

    /* n < 0 means transport_recv hit an error; the most common one
     * (when the caller set a timeout) is recv-side EAGAIN/EWOULDBLOCK
     * from SO_RCVTIMEO firing. Without this, a timed-out request
     * silently returned an empty 0-status response — caller couldn't
     * tell timeout from a happy server returning nothing. */
    if (n < 0) {
        recv_err = 1;
    }

    // Zero-byte response: still need a valid empty string for the readers
    // below. Tiny allocation, done only on the empty path.
    if (!full_response) {
        full_response = (char*)aether_caps_malloc(1);
        if (!full_response) {
            transport_close(&t);
            response->error = string_new("out of memory");
            return response;
        }
        full_response[0] = '\0';
        cap = 1;  /* #461: record the 1-byte size so the frees below balance */
    }

    /* Whether the connection goes back to the pool is decided here, but it is
     * DONE by http_conn_finish at each exit below, after the body has been
     * copied out: the receive buffer goes back with it (#2160), and it is
     * still being read until then. */
    int keep_conn = 0;
    /* Hand the connection back only when this response ended where its own
     * framing said it would, and neither side asked to close. Anything else
     * (read-until-EOF framing, a truncated body, an I/O error) leaves the
     * next response's start position unknown, so the connection is retired. */
    {
        int keep = pool_this && !recv_err && framing.definite &&
                   (framing.chunked || total_len == framing.body_target);
        if (keep && framing.header_bytes > 0) {
            keep = http_response_head_keeps_conn(full_response, framing.header_bytes);
        } else {
            keep = 0;
        }
        keep_conn = keep;
    }

    /* If transport_recv reported an error AND we didn't get a complete
     * header block, this was a timeout / I/O error mid-recv. Tell the
     * caller — otherwise they'd see status=0 + empty body and not
     * know whether the request even reached the server. */
    const char* header_end = http_find_header_end(full_response, total_len);
    /* A response framed by the close (no Content-Length, no chunked) that
     * the deadline cut off is NOT complete: `truncated` cannot see it
     * (nothing declared a length) and its headers did arrive, so without
     * this it came back as a successful partial body with no error — the
     * silent truncation the deadline exists to make visible. */
    if (timed_out && !rx_complete_at_deadline) {
        http_conn_finish(req->pool, keep_conn, pool_key, &t, full_response, cap);
        response->error = string_new(
            "request timed out before the response ended");
        return response;
    }
    if (recv_err && !header_end) {
        http_conn_finish(req->pool, keep_conn, pool_key, &t, full_response, cap);
        /* By kind (#3846): a timeout, which the proxy answers 504, and a
         * reset or another I/O error, 502, were one "recv timeout or I/O
         * error" and all answered 504. */
        response->error = string_new(http_recv_failure_text(recv_kind, 0));
        return response;
    }
    /* A response that stopped short of the length it declared is an error
     * even though its headers arrived intact. Reporting only the no-headers
     * case meant a read that died mid-body came back as a successful short
     * response, which a caller cannot tell from a complete one. */
    if (truncated) {
        http_conn_finish(req->pool, keep_conn, pool_key, &t, full_response, cap);
        response->error = string_new(
            timed_out ? "request timed out: the response stopped short of its declared body length"
            : recv_err ? "response truncated: read failed before the declared body length"
                       : "response truncated: peer closed before the declared body length");
        return response;
    }
    /* Hand over exactly the body the response declared. A read can return
     * more than that (a pipelined reply, or bytes a mis-framed response left
     * behind), and counting those as body makes the payload something the
     * sender never described. Chunked framing carries its own end, so it is
     * left alone. */
    size_t deliver_len = total_len;
    if (framing.definite && !framing.chunked && framing.body_target > 0
        && framing.body_target < deliver_len)
        deliver_len = framing.body_target;
    http_response_fill_from_bytes(response, full_response, deliver_len);

    /* The body is a copy now, so the buffer is free to go back with the
     * connection for the next request on it. */
    http_conn_finish(req->pool, keep_conn, pool_key, &t, full_response, cap);
    return response;
}

/* Case-insensitive header-name match. Used both when emitting the
 * built-in headers (skip if caller already set one) and when looking
 * up a response header by name. */
static int http_strcaseeq(const char* a, const char* b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + 32);
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + 32);
        if (ca != cb) return 0;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

static int header_already_set(const HttpClientRequest* req, const char* name) {
    if (!req) return 0;
    for (HttpHeader* h = req->headers; h; h = h->next) {
        if (http_strcaseeq(h->name, name)) return 1;
    }
    return 0;
}

/* Look up the case-folded value of a response header from the raw
 * header block. Lighter than http_response_header_raw because it
 * works directly on the string buffer rather than the response
 * struct (so the redirect loop below can use it without releasing
 * intermediate responses). Returns a freshly-allocated copy the
 * caller must free, or NULL if the header isn't present. */
static char* http_extract_response_header(const char* hdr_block, const char* name) {
    if (!hdr_block || !name) return NULL;
    size_t name_len = strlen(name);
    const char* p = hdr_block;
    /* Skip the status line. */
    const char* nl = strchr(p, '\n');
    if (nl) p = nl + 1;
    while (*p) {
        const char* line_end = strchr(p, '\n');
        size_t line_len = line_end ? (size_t)(line_end - p) : strlen(p);
        const char* colon = memchr(p, ':', line_len);
        if (colon && (size_t)(colon - p) == name_len) {
            int match = 1;
            for (size_t i = 0; i < name_len; i++) {
                char a = p[i], b = name[i];
                if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
                if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
                if (a != b) { match = 0; break; }
            }
            if (match) {
                const char* v = colon + 1;
                while (v < p + line_len && (*v == ' ' || *v == '\t')) v++;
                size_t vlen = (size_t)((p + line_len) - v);
                while (vlen > 0 && (v[vlen - 1] == '\r' || v[vlen - 1] == ' ' ||
                                    v[vlen - 1] == '\t')) vlen--;
                char* out = (char*)malloc(vlen + 1);
                if (!out) return NULL;
                memcpy(out, v, vlen);
                out[vlen] = '\0';
                return out;
            }
        }
        if (!line_end) break;
        p = line_end + 1;
    }
    return NULL;
}

/* Decode HTTP/1.1 chunked transfer-encoding (RFC 9112 7.1). `in` /
 * `in_len` is the raw chunk-framed body; writes the decoded length to
 * *out_len and returns a malloc'd buffer (NUL-terminated for
 * convenience; *out_len excludes the NUL). Returns NULL on malformed or
 * incomplete framing so the caller can fall back to the raw bytes.
 * Binary-safe: the payload is copied by length, never scanned for NUL.
 * The walk is http_chunked_frame's own, so a body that frames decodes, and
 * one that does not frame does not decode either (#3520). Bytes after the
 * body's end are not part of it and are ignored. */
char* http_dechunk(const char* in, size_t in_len, size_t* out_len) {
    if (!in || !out_len) return NULL;
    char* out = (char*)malloc(in_len + 1);   /* decoded payload <= input */
    if (!out) return NULL;
    size_t frame_len = 0, oi = 0;
    if (http_chunked_walk(in, in_len, &frame_len, out, &oi) != 1) {
        free(out);
        return NULL;
    }
    out[oi] = '\0';
    *out_len = oi;
    return out;
}

/* A URI reference split into its parts (RFC 3986 3, by the regular
 * expression of its Appendix B):
 *
 *     [ scheme ":" ] [ "//" authority ] path [ "?" query ] [ "#" fragment ]
 *
 * Each part is a span of the string it came from, so an authority keeps its
 * brackets ("[::1]:8080") and its port as written. An absent part differs
 * from an empty one ("x?" has an empty query, "x" none), so each optional
 * part says whether it is there. */
typedef struct {
    const char* scheme;    size_t scheme_len;    int has_scheme;
    const char* authority; size_t authority_len; int has_authority;
    const char* path;      size_t path_len;
    const char* query;     size_t query_len;     int has_query;
    const char* fragment;  size_t fragment_len;  int has_fragment;
} HttpUriParts;

/* scheme = ALPHA *( ALPHA / DIGIT / "+" / "-" / "." )        RFC 3986 3.1 */
static int http_uri_scheme_ok(const char* s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        int alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!alpha && (i == 0 || !((c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.')))
            return 0;
    }
    return n > 0;
}

/* Split `s` into `u`. 0, or -1 when its first segment holds a ':' that does
 * not end a scheme: "1a:b" is neither a URI nor a relative reference (RFC
 * 3986 4.2), and reading it as a path would ask for something else. */
static int http_uri_split(const char* s, HttpUriParts* u) {
    memset(u, 0, sizeof *u);
    const char* p = s;
    size_t lead = strcspn(p, ":/?#");
    if (p[lead] == ':') {
        if (!http_uri_scheme_ok(p, lead)) return -1;
        u->scheme = p;
        u->scheme_len = lead;
        u->has_scheme = 1;
        p += lead + 1;
    }
    if (p[0] == '/' && p[1] == '/') {
        p += 2;
        u->authority = p;
        u->authority_len = aether_url_authority_len(p);
        u->has_authority = 1;
        p += u->authority_len;
    }
    u->path = p;
    u->path_len = strcspn(p, "?#");
    p += u->path_len;
    if (*p == '?') {
        p++;
        u->query = p;
        u->query_len = strcspn(p, "#");
        u->has_query = 1;
        p += u->query_len;
    }
    if (*p == '#') {
        p++;
        u->fragment = p;
        u->fragment_len = strlen(p);
        u->has_fragment = 1;
    }
    return 0;
}

/* remove_dot_segments (RFC 3986 5.2.4) over the `n` bytes at `in`, which it
 * may overwrite, into `out` (at least n + 1 bytes). Returns the output's
 * length. */
static size_t http_uri_remove_dots(char* in, size_t n, char* out) {
    size_t i = 0, o = 0;
    while (i < n) {
        const char* r = in + i;
        size_t rest = n - i;
        /* A: a "../" or "./" prefix goes. */
        if (rest >= 3 && memcmp(r, "../", 3) == 0) { i += 3; continue; }
        if (rest >= 2 && memcmp(r, "./", 2) == 0) { i += 2; continue; }
        /* B: "/./" and a final "/." become "/". */
        if (rest >= 3 && memcmp(r, "/./", 3) == 0) { i += 2; continue; }
        if (rest == 2 && memcmp(r, "/.", 2) == 0) { i += 1; in[i] = '/'; continue; }
        /* C: "/../" and a final "/.." become "/", and the last segment of
         * the output goes, with the "/" before it. */
        if ((rest >= 4 && memcmp(r, "/../", 4) == 0) || (rest == 3 && memcmp(r, "/..", 3) == 0)) {
            if (rest == 3) { i += 2; in[i] = '/'; } else { i += 3; }
            while (o > 0 && out[o - 1] != '/') o--;
            if (o > 0) o--;
            continue;
        }
        /* D: a lone "." or ".." goes. */
        if ((rest == 1 && r[0] == '.') || (rest == 2 && memcmp(r, "..", 2) == 0)) break;
        /* E: the first segment moves over, with its leading "/", up to the
         * next "/". */
        size_t k = r[0] == '/' ? 1 : 0;
        while (k < rest && r[k] != '/') k++;
        memcpy(out + o, r, k);
        o += k;
        i += k;
    }
    out[o] = '\0';
    return o;
}

/* Append the `n` bytes at `s` to `out` at *o. With `escape`, a space, a
 * control byte (C0 and DEL) and every byte past ASCII are written
 * percent-encoded: a URI holds none of them (RFC 3986 2.1), and a space or a
 * control would split or end the request line of the next hop. Browsers
 * and curl encode them the same way (WHATWG URL's C0 control percent-encode
 * set, #3572). A '%' already there stays. */
static void http_uri_put(char* out, size_t* o, const char* s, size_t n, int escape) {
    static const char hex[] = "0123456789ABCDEF";
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (escape && (c <= ' ' || c == 0x7f || c >= 0x80)) {
            out[(*o)++] = '%';
            out[(*o)++] = hex[c >> 4];
            out[(*o)++] = hex[c & 15];
        } else {
            out[(*o)++] = (char)c;
        }
    }
}

/* Resolve `ref` against the absolute URI `base` (RFC 3986 5.2.2), with the
 * merge of 5.2.3, then recompose it (5.3) with the scheme in lower case
 * (3.1). With `inherit_fragment`, a reference without a fragment takes the
 * base's, as a redirect does (RFC 9110 10.2.2). A malloc'd string, or NULL
 * when either does not split, the base has no scheme, or no memory. */
/* `ref` with every TAB, LF and CR removed, as a URL parser reads it (WHATWG
 * URL, the basic URL parser's "remove all ASCII tab or newline"). Leading
 * and trailing spaces stay, percent-encoded as any space is (#3552).
 * malloc'd, or NULL with no memory. */
static char* http_uri_reference_clean(const char* ref) {
    size_t n = strlen(ref);
    char* out = (char*)malloc(n + 1);
    if (!out) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        if (ref[i] == '\t' || ref[i] == '\n' || ref[i] == '\r') continue;
        out[o++] = ref[i];
    }
    out[o] = '\0';
    return out;
}

static char* http_uri_resolve_parts(const char* base, const HttpUriParts* bp, const char* ref,
                                    int inherit_fragment);

static char* http_uri_resolve_ex(const char* base, const char* ref, int inherit_fragment) {
    HttpUriParts b;
    if (!base || !ref || http_uri_split(base, &b) != 0 || !b.has_scheme) return NULL;
    /* The base's authority is copied into the result as it is, as the
     * reference's is, so it is held to the same rule below: one with a
     * control byte is no URI, and a relative Location against it resolved
     * to a URI carrying that byte (found by tests/fuzz/url). */
    for (size_t i = 0; b.has_authority && i < b.authority_len; i++) {
        unsigned char c = (unsigned char)b.authority[i];
        if (c < 0x20 || c == 0x7f) return NULL;
    }
    /* A Location went into the next hop's request line as it was, so a
     * control byte in it ended or split that line (#3556). It is read as a
     * browser reads it (#3572): a TAB, an LF or a CR is removed
     * (http_uri_reference_clean), and any other control byte in the path,
     * the query or the fragment is percent-encoded, as a space is
     * (http_uri_put). A host holds no control byte, so an
     * authority with one is no reference. The hop goes on, and no request
     * line it writes carries a byte a server reads as its end. */
    char* clean = http_uri_reference_clean(ref);
    if (!clean) return NULL;
    char* out = http_uri_resolve_parts(base, &b, clean, inherit_fragment);
    free(clean);
    return out;
}

static char* http_uri_resolve_parts(const char* base, const HttpUriParts* bp, const char* ref,
                                    int inherit_fragment) {
    HttpUriParts b = *bp, r;
    if (http_uri_split(ref, &r) != 0) return NULL;
    for (size_t i = 0; r.has_authority && i < r.authority_len; i++) {
        unsigned char c = (unsigned char)r.authority[i];
        if (c < 0x20 || c == 0x7f) return NULL;
    }

    /* T's parts, by 5.2.2: which of the two each comes from, and the path
     * built in `path`. A merged path, its dot segments removed, fits in the
     * two inputs together. */
    const HttpUriParts* from = &r;   /* the scheme's */
    const HttpUriParts* auth = &r;   /* the authority's */
    const HttpUriParts* query = &r;  /* the query's */
    size_t cap = strlen(base) + strlen(ref) + 2;
    char* merged = (char*)malloc(cap);
    char* path = (char*)malloc(cap);
    if (!merged || !path) { free(merged); free(path); return NULL; }
    size_t mlen = 0;
    const char* tpath = path;
    size_t tpath_len = 0;
    if (r.has_scheme || r.has_authority) {
        /* An absolute reference, or a network-path one ("//g"): its own
         * path, the base's scheme for the second. */
        if (!r.has_scheme) from = &b;
        memcpy(merged, r.path, r.path_len);
        mlen = r.path_len;
        tpath_len = http_uri_remove_dots(merged, mlen, path);
    } else if (r.path_len == 0) {
        /* The base's path as it is, and its query unless the reference
         * has one. */
        from = auth = &b;
        tpath = b.path;
        tpath_len = b.path_len;
        if (!r.has_query) query = &b;
    } else {
        from = auth = &b;
        if (r.path[0] != '/') {
            /* 5.2.3: the base's path up to its last "/", or "/" for a base
             * with an authority and an empty path, then the reference's. */
            if (b.has_authority && b.path_len == 0) {
                merged[mlen++] = '/';
            } else {
                size_t keep = b.path_len;
                while (keep > 0 && b.path[keep - 1] != '/') keep--;
                memcpy(merged, b.path, keep);
                mlen = keep;
            }
        }
        memcpy(merged + mlen, r.path, r.path_len);
        mlen += r.path_len;
        tpath_len = http_uri_remove_dots(merged, mlen, path);
    }
    const HttpUriParts* frag = &r;
    if (inherit_fragment && !r.has_fragment) frag = &b;

    /* 5.3. Escaping can triple the path, the query and the fragment. */
    size_t need = from->scheme_len + 1 + 2 + auth->authority_len +
                  3 * (tpath_len + query->query_len + frag->fragment_len) + 3;
    char* out = (char*)malloc(need);
    if (out) {
        size_t o = 0;
        for (size_t i = 0; i < from->scheme_len; i++) {
            unsigned char c = (unsigned char)from->scheme[i];
            out[o++] = (char)((c >= 'A' && c <= 'Z') ? c + 32 : c);
        }
        out[o++] = ':';
        if (auth->has_authority) {
            out[o++] = '/';
            out[o++] = '/';
            http_uri_put(out, &o, auth->authority, auth->authority_len, 0);
        }
        http_uri_put(out, &o, tpath, tpath_len, 1);
        if (query->has_query) {
            out[o++] = '?';
            http_uri_put(out, &o, query->query, query->query_len, 1);
        }
        if (frag->has_fragment) {
            out[o++] = '#';
            http_uri_put(out, &o, frag->fragment, frag->fragment_len, 1);
        }
        out[o] = '\0';
    }
    free(merged);
    free(path);
    return out;
}

char* http_uri_resolve(const char* base, const char* ref) {
    return http_uri_resolve_ex(base, ref, 0);
}

/* The URL a redirect's Location names, resolved against the URL that was
 * asked for (#3552). The base is read the way parse_url reads a request URL,
 * so one that starts with neither http:// nor https:// is refused. The
 * reference is resolved on the base's parts (RFC 3986 5.2), so the authority keeps its form, brackets of an IPv6 host included:
 * rebuilt from parse_url's host, http://[::1]:8080/a with Location /b went to
 * http://::1:8080/b, which parse_url refuses. And a relative reference
 * replaces the last segment of the base's path, not of its path and query:
 * http://h/a/b?x=/y with Location c went to /a/b?x=/c instead of /a/c. */
char* http_resolve_location(const char* base_url, const char* location) {
    if (!base_url || !location) return NULL;
    /* Not given http:// as it once was: that turned a redirect from a
     * scheme-less base into a cleartext request. */
    if (strncmp(base_url, "http://", 7) != 0 && strncmp(base_url, "https://", 8) != 0)
        return NULL;
    return http_uri_resolve_ex(base_url, location, 1);
}

/* Strip headers that should not be forwarded across a host change
 * (Authorization, Cookie, Proxy-Authorization). Modifies req in
 * place. Called on each redirect hop where the target host differs
 * from the previous host. */
static void http_strip_cross_host_headers(HttpClientRequest* req) {
    if (!req) return;
    HttpHeader** link = &req->headers;
    while (*link) {
        HttpHeader* h = *link;
        int strip = http_strcaseeq(h->name, "Authorization") ||
                    http_strcaseeq(h->name, "Cookie") ||
                    http_strcaseeq(h->name, "Proxy-Authorization");
        if (strip) {
            *link = h->next;
            free(h);      /* name and value live in this same block */
        } else {
            link = &h->next;
        }
    }
    /* Any of those unlinked nodes could have been the tail. Recomputed
     * once here rather than tracked through the loop: this runs only on a
     * redirect whose host differs, while the insert path it keeps O(1) runs
     * for every header of every request. */
    req->headers_tail = NULL;
    for (HttpHeader* t = req->headers; t; t = t->next) req->headers_tail = t;
}

/* v2 entry point. The v1 wrappers below build a throwaway request
 * and call this. Handles redirect-following when the request was
 * configured with max_redirects > 0 (issue #239). */
static HttpResponse* http_send_chain(HttpClientRequest* req);

/* Send `req`, following redirects if it asked to. A pinned pool lends its
 * connection to one request at a time: a request sent through it while
 * another is in flight goes out on a connection of its own, closed after its
 * response, so the pinned connection stays the one the sequence began on. */
HttpResponse* http_send_raw(HttpClientRequest* req) {
    if (!req) return NULL;
    HttpClientPool* pool = req->pool;
    if (!pool || !pool->pinned) return http_send_chain(req);
    int expect = 0;
    int claimed = atomic_compare_exchange_strong(&pool->busy, &expect, 1);
    if (!claimed) req->pool = NULL;
    HttpResponse* resp = http_send_chain(req);
    if (claimed) atomic_store(&pool->busy, 0);
    else req->pool = pool;
    return resp;
}

static HttpResponse* http_send_chain(HttpClientRequest* req) {
    HttpResponse* resp = http_request_internal(req);
    if (!resp) return NULL;

    /* Stash the URL of the originating request as the effective URL.
     * Overwritten below if redirects are followed. */
    if (req->url) resp->effective_url = string_new(req->url);

    /* If redirects aren't enabled, return the first response as-is. */
    if (req->max_redirects <= 0) return resp;

    /* No URL to resolve redirects against (strdup(NULL) below would be UB),
     * so there is nothing to follow: return the first response as-is. */
    if (!req->url) return resp;

    /* Track visited URLs for loop detection. Bounded by max_redirects
     * + 1 (the original URL). Static array is fine — max_redirects is
     * expected to be small (typically 5-10). */
    char* visited[64];
    int visited_count = 0;
    int max_track = req->max_redirects + 1;
    if (max_track > 64) max_track = 64;
    visited[visited_count++] = strdup(req->url);

    int hops_remaining = req->max_redirects;
    char* current_url = strdup(req->url);
    if (!current_url || !visited[0]) {
        // Can't follow redirects without a copy of the starting URL; return the
        // first response as-is rather than dereferencing a NULL current_url below.
        free(current_url);
        free(visited[0]);
        return resp;
    }

    while (hops_remaining > 0 && resp && resp->status_code >= 300 && resp->status_code < 400) {
        const char* hdrs = resp->headers ? string_to_cstr(resp->headers) : "";
        char* location = http_extract_response_header(hdrs, "Location");
        if (!location) break;  /* 3xx with no Location → return as-is. */

        char* next_url = http_resolve_location(current_url, location);
        free(location);
        if (!next_url) {
            /* Redirect-class error — record on redirect_error so the
             * v2 send_request wrapper preserves the response and the
             * caller can still inspect the terminal 3xx. Issue #239. */
            if (resp->redirect_error) string_release(resp->redirect_error);
            resp->redirect_error = string_new("malformed Location header");
            break;
        }

        /* Only an http or https URL is followed (the resolver writes the
         * scheme in lower case). Followed, any other ("ftp://x", "g:h") was
         * a request parse_url refused, and the 3xx was lost behind a
         * "malformed URL" error; it is kept now, as for any hop not taken. */
        int next_https = strncmp(next_url, "https://", 8) == 0;
        if (!next_https && strncmp(next_url, "http://", 7) != 0) {
            if (resp->redirect_error) string_release(resp->redirect_error);
            resp->redirect_error = string_new(
                "redirect rejected: the target is not an http or https URL");
            free(next_url);
            break;
        }

        /* Reject scheme downgrade: HTTPS origin → HTTP target. */
        int curr_https = strncmp(current_url, "https://", 8) == 0;
        if (curr_https && !next_https) {
            if (resp->redirect_error) string_release(resp->redirect_error);
            resp->redirect_error = string_new(
                "redirect rejected: scheme downgrade (https -> http)");
            free(next_url);
            break;
        }

        /* Loop detection: refuse to revisit a URL within this chain. */
        int looped = 0;
        for (int i = 0; i < visited_count; i++) {
            if (visited[i] && strcmp(visited[i], next_url) == 0) {
                looped = 1;
                break;
            }
        }
        if (looped) {
            if (resp->redirect_error) string_release(resp->redirect_error);
            resp->redirect_error = string_new(
                "redirect loop detected (hop limit may have been exceeded)");
            free(next_url);
            break;
        }

        /* Strip credentials when the redirect leaves the ORIGIN, which is
         * scheme + host + port together, not the host alone (#1741). The port
         * and TLS flag were parsed here and then never compared, so a redirect
         * from http://host:8080/ to http://host:9090/ replayed the caller's
         * Authorization and Cookie headers at a different service on the same
         * machine, owned by whoever holds that port. An http -> https upgrade
         * changes the origin the same way. This is curl's rule: any of the
         * three changing drops the credentials.
         *
         * parse_url always fills the port from the scheme (80 / 443) and lets
         * an explicit :port override it, so http://host and http://host:80
         * compare equal and only a real origin change strips.
         *
         * parse_url returns 1 on success — same inverted-check bug as
         * http_resolve_location had above; without that fix the strip path
         * never fired in practice (because parse_url always succeeds for
         * well-formed URLs). */
        /* Only the origins are compared, so no path is parsed; and the
         * headers stay only when both origins parse and match. With a
         * 1024-byte path buffer a long path failed the parse, which skipped
         * the strip and sent the credentials to the new host (#2674). */
        char curr_host[256], next_host[256];
        int curr_port = 0, next_port = 0, curr_tls = 0, next_tls = 0;
        int same_origin =
            parse_url(current_url, curr_host, sizeof(curr_host), &curr_port,
                      NULL, 0, &curr_tls) != 0 &&
            parse_url(next_url, next_host, sizeof(next_host), &next_port,
                      NULL, 0, &next_tls) != 0 &&
            strcmp(curr_host, next_host) == 0 &&
            curr_port == next_port && curr_tls == next_tls;
        if (!same_origin) http_strip_cross_host_headers(req);

        /* Move on. Record the new URL, swap the request URL, send,
         * release the prior response. */
        if (visited_count < max_track) {
            visited[visited_count++] = strdup(next_url);
        }
        free(current_url);
        current_url = strdup(next_url);

        if (req->url_owned) free(req->url);
        req->url = next_url;  /* takes ownership */
        req->url_owned = 1;

        http_response_free(resp);
        resp = http_request_internal(req);
        if (!resp) break;

        hops_remaining--;
    }

    /* If we exited the loop because we ran out of hops while still
     * looking at a 3xx response, surface that as a redirect_error so
     * the caller can inspect the terminal 3xx status / body without
     * the v2 wrapper auto-freeing the response. */
    if (resp && hops_remaining == 0 && resp->status_code >= 300 && resp->status_code < 400) {
        if (resp->redirect_error) string_release(resp->redirect_error);
        resp->redirect_error = string_new("redirect hop limit reached");
    }

    /* Stash the final URL as the effective URL on the response. */
    if (resp) {
        if (resp->effective_url) string_release(resp->effective_url);
        resp->effective_url = string_new(current_url);
    }

    free(current_url);
    for (int i = 0; i < visited_count; i++) free(visited[i]);

    return resp;
}

/* v1 wrappers — thin sugar over the v2 builder. timeout=0 preserves
 * the original "block forever" behaviour callers had before v2. */

HttpResponse* http_get_raw(const char* url) {
    HttpClientRequest* req = http_request_raw("GET", url);
    if (!req) return NULL;
    HttpResponse* resp = http_send_raw(req);
    http_request_free_raw(req);
    return resp;
}

// http_get_raw + per-call timeout. Closes the polling-loop pain
// where one hung site held the actor's whole AnalyzeNext handler
// hostage. Default `http_get_raw` blocks forever for backward
// compatibility; new callers should reach for this variant any time
// the URL is third-party or non-local.
HttpResponse* http_get_with_timeout_raw(const char* url, int timeout_ms) {
    HttpClientRequest* req = http_request_raw("GET", url);
    if (!req) return NULL;
    if (timeout_ms > 0) {
        // SO_RCVTIMEO / SO_SNDTIMEO storage is integer seconds; round
        // up so callers asking for 50ms get a 1s timeout rather than
        // accidentally disabling the timeout (0 = block forever). The
        // sub-second granularity gap is documented; ms-precision
        // timeouts are a separate change to the underlying field.
        int secs = (timeout_ms + 999) / 1000;
        http_request_set_timeout_raw(req, secs);
    }
    HttpResponse* resp = http_send_raw(req);
    http_request_free_raw(req);
    return resp;
}

HttpResponse* http_get_with_timeout_ns_raw(const char* url, int64_t timeout_ns) {
    HttpClientRequest* req = http_request_raw("GET", url);
    if (!req) return NULL;
    if (http_request_set_timeout_ns_raw(req, timeout_ns) != 0) {
        http_request_free_raw(req);
        return NULL;
    }
    HttpResponse* resp = http_send_raw(req);
    http_request_free_raw(req);
    return resp;
}

HttpResponse* http_post_raw(const char* url, const char* body, const char* content_type) {
    HttpClientRequest* req = http_request_raw("POST", url);
    if (!req) return NULL;
    /* A body the request refused (a content type with a line ending in it,
     * #3741) fails the call: sending the request without its body would
     * answer as though the POST had gone through. */
    if (body && http_request_set_body_raw(req, body, (int)strlen(body), content_type) != 0) {
        http_request_free_raw(req);
        return http_response_alloc_failed("invalid request body or content type");
    }
    HttpResponse* resp = http_send_raw(req);
    http_request_free_raw(req);
    return resp;
}

HttpResponse* http_put_raw(const char* url, const char* body, const char* content_type) {
    HttpClientRequest* req = http_request_raw("PUT", url);
    if (!req) return NULL;
    /* Same as http_post_raw: a refused body fails the call (#3741). */
    if (body && http_request_set_body_raw(req, body, (int)strlen(body), content_type) != 0) {
        http_request_free_raw(req);
        return http_response_alloc_failed("invalid request body or content type");
    }
    HttpResponse* resp = http_send_raw(req);
    http_request_free_raw(req);
    return resp;
}

HttpResponse* http_delete_raw(const char* url) {
    HttpClientRequest* req = http_request_raw("DELETE", url);
    if (!req) return NULL;
    HttpResponse* resp = http_send_raw(req);
    http_request_free_raw(req);
    return resp;
}

void http_response_free(HttpResponse* response) {
    if (!response) return;
    if (response->body) string_release(response->body);
    if (response->headers) string_release(response->headers);
    if (response->error) string_release(response->error);
    if (response->redirect_error) string_release(response->redirect_error);
    if (response->effective_url) string_release(response->effective_url);
    /* #1004: a streaming response owns its still-open transport; freeing the
     * response closes the socket/SSL and releases the pending buffer. This
     * also makes redirect-following safe for streaming requests: the redirect
     * loop frees each intermediate response before the next hop. */
    if (response->stream) http_stream_free(response->stream);
    free(response);
}

// Response accessors. All NULL-safe: callers can pass a NULL response
// (e.g. from an out-of-memory path) without crashing.

int http_response_status(HttpResponse* response) {
    if (!response) return 0;
    return response->status_code;
}

/* Returns an OWNED string: the response's body AetherString, retained so it
 * outlives http_response_free. Declared `@heap` on the Aether side, so codegen
 * releases the caller's ref at scope exit (aether_heap_str_free dispatches on
 * the magic header → string_release). This is what makes reading the body
 * AFTER response_free safe — a borrowed `->data` pointer would dangle, the
 * classic footgun in http-serve-and-dial-reentrancy-ask.md. On the empty/NULL
 * path we hand back a fresh empty AetherString rather than a literal "", so the
 * caller's uniform `@heap` release is always well-typed. */
const char* http_response_body(HttpResponse* response) {
    if (!response || !response->body) return (const char*)string_empty();
    string_retain(response->body);
    return (const char*)response->body;
}

int http_response_body_length(HttpResponse* response) {
    if (!response || !response->body) return 0;
    return (int)aether_string_length(response->body);
}

/* #1004: 1 if this response is streaming (body pulled incrementally via
 * http_response_read_chunk_raw), 0 if the body was buffered. */
int http_response_is_stream_raw(HttpResponse* response) {
    return (response && response->stream) ? 1 : 0;
}

/* Take the connection out of a streaming response, for a protocol that
 * carries on over it after the response head: a 101 Switching Protocols
 * (Docker's attach with `Upgrade: tcp`), or a 200 after which the server
 * speaks a raw stream both ways (Docker's exec start, attach without the
 * upgrade). Returns the socket as a std.tcp handle the caller now owns
 * (tcp.close), and the bytes already read past the head that no body read
 * consumed: the first of what the peer sent on the connection after its
 * head, which the caller reads before anything from the socket. After a
 * body read they are what is left undecoded, raw. The response keeps its
 * status and headers, reads no further, and still needs freeing.
 *
 * Only a plaintext connection can be handed over as a socket: one carrying
 * TLS has state no std.tcp handle can hold, so it is refused, and stays
 * with the response. */
struct TcpSocket* tcp_socket_from_fd_owned(int fd);
HttpTakeConnResult http_response_take_conn_raw(HttpResponse* response) {
    HttpTakeConnResult out = { NULL, NULL, "" };
    if (!response || !response->stream) {
        out._1 = (void*)string_empty();
        out._2 = "not a streaming response: send it with send_stream (or set_stream) to take its connection";
        return out;
    }
    struct HttpStream* st = response->stream;
    if (st->t.sockfd < 0) {
        out._1 = (void*)string_empty();
        out._2 = "the connection has already been taken or closed";
        return out;
    }
    int tls = st->t.pure_tls != NULL;
#ifdef AETHER_HAS_OPENSSL
    tls = tls || st->t.ssl != NULL;
#endif
    if (tls) {
        out._1 = (void*)string_empty();
        out._2 = "the connection carries TLS: only a plaintext connection can be taken as a socket";
        return out;
    }
    int avail = st->pending_len - st->pending_pos;
    AetherString* rest = avail > 0
        ? string_new_with_length(st->pending + st->pending_pos, (size_t)avail)
        : string_empty();
    if (!rest) {
        out._1 = (void*)string_empty();
        out._2 = "out of memory";
        return out;
    }
    int fd = st->t.sockfd;
    st->t.sockfd = -1;           /* the response no longer closes it */
    st->pending_pos = st->pending_len;
    st->eof = 1;
    struct TcpSocket* sock = tcp_socket_from_fd_owned(fd);   /* closes fd on failure */
    if (!sock) {
        string_release(rest);
        out._1 = (void*)string_empty();
        out._2 = "out of memory";
        return out;
    }
    out._0 = sock;
    out._1 = rest;
    return out;
}

/* #1004: pull the next decoded body window from a streaming response. Returns
 * a freshly-minted AetherString of up to `max` decoded body bytes (binary-safe
 * via its length). An EMPTY string means end-of-body OR a mid-stream transport
 * error; the two are disambiguated by http_response_error (set on error). For a
 * non-streaming or NULL response, returns an empty string. The caller owns the
 * returned string (`@heap` on the Aether side releases it at scope exit). */
const char* http_response_read_chunk_raw(HttpResponse* response, int max) {
    if (!response || !response->stream) return (const char*)string_empty();
    if (max <= 0) max = 65536;
    char* buf = (char*)malloc((size_t)max);
    if (!buf) {
        if (!response->error) response->error = string_new("out of memory");
        return (const char*)string_empty();
    }
    int n = stream_read_decoded(response->stream, buf, max);
    if (n < 0) {
        /* Mid-stream transport/framing error: surface via response->error so a
         * caller that sees an empty chunk can tell failure from clean EOF. */
        if (!response->error) response->error = string_new("stream read error");
        free(buf);
        return (const char*)string_empty();
    }
    AetherString* s = (n > 0) ? string_new_with_length(buf, (size_t)n) : string_empty();
    free(buf);
    return (const char*)s;
}

const char* http_response_headers(HttpResponse* response) {
    if (!response || !response->headers) return "";
    const char* s = string_to_cstr(response->headers);
    return s ? s : "";
}

const char* http_response_error(HttpResponse* response) {
    if (!response || !response->error) return "";
    const char* s = string_to_cstr(response->error);
    return s ? s : "";
}

int http_response_ok(HttpResponse* response) {
    if (!response) return 0;
    if (response->error) return 0;
    return response->status_code >= 200 && response->status_code < 300;
}

// Legacy accessor aliases — thin wrappers over the short names above.
int http_response_status_code(HttpResponse* response) {
    return http_response_status(response);
}

/* Borrowed-pointer variant, kept for the legacy `_str` accessor whose callers
 * copy-on-use (v1 wrappers, tinyweb). Unlike http_response_body (now `@heap`
 * owned), this returns a pointer into the response and does NOT retain, so it
 * must not be read after http_response_free. */
const char* http_response_body_str(HttpResponse* response) {
    if (!response || !response->body) return "";
    const char* s = string_to_cstr(response->body);
    return s ? s : "";
}

const char* http_response_headers_str(HttpResponse* response) {
    return http_response_headers(response);
}

/* Case-insensitive header lookup. Walks the raw header block stored
 * in response->headers (which still includes the HTTP status line as
 * the first "header"), splits each line at the first `:`, and matches
 * the name. Returns "" when the header isn't found.
 *
 * The returned pointer is into a per-response cache so it remains
 * valid until http_response_free(). Multiple values for the same
 * header are joined with ", " (RFC 7230 §3.2.2).
 *
 * Implementation: lazy single-pass. The cache is a singly-linked
 * list of (name, value) hung off the response — we don't pre-parse
 * into a hashmap because typical responses have <30 headers and the
 * lookup count per response is tiny. */
typedef struct HttpHeaderCache {
    char* name;
    char* value;
    struct HttpHeaderCache* next;
} HttpHeaderCache;

/* The longest joined value a lookup returns; the rest is dropped. */
#define HTTP_JOINED_HEADER_MAX 8192

const char* http_response_header_raw(HttpResponse* response, const char* name) {
    if (!response || !name || !*name) return "";
    if (!response->headers) return "";

    /* The response struct doesn't have a parsed-headers field; we
     * cache by attaching to a per-thread arena. Simpler and adequate:
     * just walk the raw block on every call. The cost is O(n) in
     * header bytes, but typical headers are well under 4 KB and the
     * call count per response is small (callers grab the few headers
     * they care about and move on). If a profiler ever shows this in
     * the hot path, swap in a per-response cache.
     *
     * Joining duplicate-named headers into ", "-separated value is
     * done in a thread-local accumulator below. */
#if defined(AETHER_NO_THREADING)
    /* A cooperative build: a raw thread-local would sit on every FreeRTOS
     * task's stack under ESP-IDF, so the accumulator is a block of the
     * calling task's execution context (aether_context_local), made at its
     * first header lookup. */
    static const char tls_joined_key = 0;
    char* tls_joined = (char*)aether_context_local(&tls_joined_key, HTTP_JOINED_HEADER_MAX, NULL);
    if (!tls_joined) aether_panic("http: no memory for this task's joined header value");
#define tls_joined_size ((size_t)HTTP_JOINED_HEADER_MAX)
#else
    static _Thread_local char tls_joined[HTTP_JOINED_HEADER_MAX];
#define tls_joined_size sizeof(tls_joined)
#endif
    tls_joined[0] = '\0';
    size_t joined_len = 0;

    const char* hdr = string_to_cstr(response->headers);
    if (!hdr) return "";

    /* Skip the status line (first line — "HTTP/1.1 200 OK"). */
    const char* p = strchr(hdr, '\n');
    if (!p) return "";
    p++;

    while (*p) {
        const char* line_end = strchr(p, '\n');
        size_t line_len = line_end ? (size_t)(line_end - p) : strlen(p);
        /* Trim trailing \r if present. */
        if (line_len > 0 && p[line_len - 1] == '\r') line_len--;

        const char* colon = (const char*)memchr(p, ':', line_len);
        if (colon) {
            size_t nlen = (size_t)(colon - p);
            /* Match the header name case-insensitively. */
            if (nlen == strlen(name)) {
                int eq = 1;
                for (size_t i = 0; i < nlen; i++) {
                    char ca = p[i], cb = name[i];
                    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + 32);
                    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + 32);
                    if (ca != cb) { eq = 0; break; }
                }
                if (eq) {
                    /* Skip ": " then trim leading spaces. */
                    const char* val = colon + 1;
                    size_t vlen = (size_t)((p + line_len) - val);
                    while (vlen > 0 && (*val == ' ' || *val == '\t')) { val++; vlen--; }
                    /* Append to the joined accumulator. */
                    if (joined_len > 0 && joined_len + 2 < tls_joined_size) {
                        memcpy(tls_joined + joined_len, ", ", 2);
                        joined_len += 2;
                    }
                    if (joined_len + vlen < tls_joined_size) {
                        memcpy(tls_joined + joined_len, val, vlen);
                        joined_len += vlen;
                        tls_joined[joined_len] = '\0';
                    }
                }
            }
        }

        if (!line_end) break;
        p = line_end + 1;
    }

    return tls_joined;
}
#undef tls_joined_size

const char* http_response_effective_url_raw(HttpResponse* response) {
    if (!response || !response->effective_url) return "";
    const char* s = string_to_cstr(response->effective_url);
    return s ? s : "";
}

const char* http_response_redirect_error_raw(HttpResponse* response) {
    if (!response || !response->redirect_error) return "";
    const char* s = string_to_cstr(response->redirect_error);
    return s ? s : "";
}

#endif // AETHER_HAS_NETWORKING
