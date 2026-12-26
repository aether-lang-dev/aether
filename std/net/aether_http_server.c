#include "aether_http_server.h"
#include "../../runtime/utils/aether_fatal.h"   /* aether_fatal_flush (#3435) */
#include "aether_http.h"
#include "../http/proxy/aether_proxy.h"
#include "aether_net.h"
#include "aether_http_pool.h"
#include "aether_http_park.h"
#include "aether_http_evloop.h"
#if defined(AETHER_NO_THREADING)
#include "../../runtime/actors/aether_panic.h"   /* aether_context_local: a cooperative build's per-task state */
#endif
#include "aether_http_internal.h"
#include "../../runtime/utils/aether_cpu_available.h"
#if !defined(_WIN32)
#include <signal.h>    /* pthread_sigmask / sigset_t for the embedded-server signal mask */
/* The portable thread shim, not raw <pthread.h> (see its header note).
 * It is real pthreads on POSIX, a CRITICAL_SECTION shim on Windows, and
 * no-op stubs where AETHER_HAS_THREADS is 0. Including <pthread.h> directly
 * broke wasm32-wasi (#1655): wasi-libc SHIPS a pthread.h even though its
 * pthread_create is a stub, so its real typedefs collided with the
 * threadless shim's in the same TU. */
#include "../../runtime/utils/aether_thread.h"
#endif
#include "../../runtime/config/aether_optimization_config.h"
#include "../../runtime/aether_resource_caps.h"
#include "../../runtime/utils/aether_wipe.h"
#include "../../runtime/utils/aether_spawn.h"
#include "../../runtime/aether_sandbox.h"   /* the files a server reads and writes */

/* HTTP/2 (#260 Tier 2). Pull in the wrapper header up front so
 * handle_one_request's h2c-upgrade dispatch (RFC 7540 §3.2) can
 * reach AetherH2Session + the h2c factory. The actual driver
 * (handle_h2_connection) is defined further down in this file under
 * the same #ifdef gate; forward-declare it here so the upgrade
 * path can hand the preloaded session over without ordering pain. */
#include "../http/server/h2/aether_h2_gate.h"   /* the libnghttp2 floor and its opt-in (#3750) */
#ifdef AETHER_HAS_NGHTTP2
#include "../http/server/h2/aether_h2.h"
typedef struct HttpConn HttpConn;
static void handle_h2_connection(struct HttpServer* server, HttpConn* conn,
                                 AetherH2Session* preloaded);
static int conn_buffered_is_h2_preface(HttpConn* conn);
#endif

/* The reason phrase the IANA status code registry (RFC 9110 section 15)
 * gives a code, or "" for a code it does not register. A status line may
 * carry an empty phrase (RFC 9112 section 4), so the server and the proxy
 * write that rather than a phrase nobody registered, and the client names a
 * failed status with it. No sockets involved, so it is the same table with or
 * without networking. */
const char* http_status_text(int code) {
    switch (code) {
        case 100: return "Continue";
        case 101: return "Switching Protocols";
        case 102: return "Processing";
        case 103: return "Early Hints";
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 203: return "Non-Authoritative Information";
        case 204: return "No Content";
        case 205: return "Reset Content";
        case 206: return "Partial Content";
        case 207: return "Multi-Status";
        case 208: return "Already Reported";
        case 226: return "IM Used";
        case 300: return "Multiple Choices";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 303: return "See Other";
        case 304: return "Not Modified";
        case 305: return "Use Proxy";
        case 307: return "Temporary Redirect";
        case 308: return "Permanent Redirect";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 402: return "Payment Required";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 406: return "Not Acceptable";
        case 407: return "Proxy Authentication Required";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 410: return "Gone";
        case 411: return "Length Required";
        case 412: return "Precondition Failed";
        case 413: return "Content Too Large";
        case 414: return "URI Too Long";
        case 415: return "Unsupported Media Type";
        case 416: return "Range Not Satisfiable";
        case 417: return "Expectation Failed";
        case 421: return "Misdirected Request";
        case 422: return "Unprocessable Content";
        case 423: return "Locked";
        case 424: return "Failed Dependency";
        case 425: return "Too Early";
        case 426: return "Upgrade Required";
        case 428: return "Precondition Required";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 451: return "Unavailable For Legal Reasons";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        case 505: return "HTTP Version Not Supported";
        case 506: return "Variant Also Negotiates";
        case 507: return "Insufficient Storage";
        case 508: return "Loop Detected";
        case 510: return "Not Extended";
        case 511: return "Network Authentication Required";
        default: return "";
    }
}

#if AETHER_HAS_NETWORKING && !defined(_WIN32) && !defined(__wasi__) && !defined(__EMSCRIPTEN__) && !defined(ESP_PLATFORM)
#include <sys/resource.h>   /* getrlimit: http_server_default_connection_bound */
#endif

/* The default bound on the connections a server holds in one place, when
 * the program set none: the process's open-file limit less 64 (the
 * server's own), divided by the descriptors each connection takes there,
 * between 16 and 32768. The proxy event loop's (loop_max_connections)
 * takes two, a proxied connection holding an upstream one too; the parking
 * lot's (park_max_connections) one. 4096 where there is no such limit to
 * read (Windows, and builds with no networking or no getrlimit). */
int http_server_default_connection_bound(int fds_per_connection) {
    if (fds_per_connection < 1) fds_per_connection = 1;
#if AETHER_HAS_NETWORKING && !defined(_WIN32) && !defined(__wasi__) && !defined(__EMSCRIPTEN__) && !defined(ESP_PLATFORM)
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0 || rl.rlim_cur == RLIM_INFINITY) return 32768;
    long long m = ((long long)rl.rlim_cur - 64) / fds_per_connection;
    if (m < 16) m = 16;
    if (m > 32768) m = 32768;
    return (int)m;
#else
    return 4096;
#endif
}

/* The defaults every server starts with, the one place they are set (#3750):
 * the table is in the header, by HttpServerLimits. */
void http_server_limits_default(HttpServerLimits* limits) {
    if (!limits) return;
    memset(limits, 0, sizeof(*limits));
    limits->idle_timeout_ms           = HTTP_DEFAULT_IDLE_TIMEOUT_MS;
    limits->tls_handshake_timeout_ms  = HTTP_DEFAULT_TLS_HANDSHAKE_TIMEOUT_MS;
    limits->head_timeout_ms           = HTTP_DEFAULT_HEAD_TIMEOUT_MS;
    limits->body_timeout_ms           = HTTP_DEFAULT_BODY_TIMEOUT_MS;
    limits->body_min_rate             = HTTP_DEFAULT_BODY_MIN_RATE;
    limits->body_rate_window_ms       = HTTP_DEFAULT_BODY_RATE_WINDOW_MS;
    limits->max_body                  = HTTP_DEFAULT_MAX_BODY;
    limits->max_chunked_body          = HTTP_DEFAULT_MAX_CHUNKED_BODY;
    limits->ws_max_message            = HTTP_WS_DEFAULT_MAX_MESSAGE;
    limits->h2_max_concurrent_streams = HTTP_H2_DEFAULT_MAX_CONCURRENT_STREAMS;
    limits->h2_max_header_list        = HTTP_H2_DEFAULT_MAX_HEADER_LIST;
    limits->h2_max_age_ms             = HTTP_H2_DEFAULT_MAX_AGE_MS;
    limits->per_ip_ipv6_prefix        = 64;
}

#if !AETHER_HAS_NETWORKING
// Stubs when networking is unavailable
HttpServer* http_server_create(int p) { (void)p; return NULL; }
int http_server_bind_raw(HttpServer* s, const char* h, int p) { (void)s; (void)h; (void)p; return -1; }
int http_server_port(HttpServer* s) { (void)s; return 0; }
const char* http_server_error(HttpServer* s) { (void)s; return "networking not built in"; }
void http_server_monitor_listening_raw(HttpServer* s, HttpMonitorClosure f) { (void)s; (void)f; }
void http_server_monitor_stopped_raw(HttpServer* s, HttpMonitorClosure f) { (void)s; (void)f; }
void http_server_monitor_null_raw(HttpServer* s) { (void)s; }
int http_server_monitor_tls(void) { return 0; }
int  http_server_has_monitor(HttpServer* s) { (void)s; return 1; }
void http_server_set_host(HttpServer* s, const char* h) { (void)s; (void)h; }
int http_server_start_raw(HttpServer* s) { (void)s; return -1; }
int http_server_start_background_raw(HttpServer* s) { (void)s; return -1; }
void http_server_stop(HttpServer* s) { (void)s; }
void http_server_free(HttpServer* s) { (void)s; }
const char* http_server_set_tls_backend_raw(HttpServer* s, const char* n) {
    (void)s; (void)n;
    return "networking is not available in this build";
}
const char* http_server_set_tls_raw(HttpServer* s, const char* c, const char* k) {
    (void)s; (void)c; (void)k; return "TLS unavailable: networking not built in";
}
void* http_server_tls_ctx_ref(HttpServer* s) { (void)s; return NULL; }
const char* http_server_set_tls_pem_raw(HttpServer* s, const char* c, const char* k) {
    (void)s; (void)c; (void)k; return "TLS unavailable: networking not built in";
}
const char* http_server_set_h2_raw(HttpServer* s, int m) {
    (void)s; (void)m; return "HTTP/2 unavailable: networking not built in";
}
const char* http_server_allow_h2_older_nghttp2_raw(HttpServer* s) {
    (void)s; return "HTTP/2 unavailable: networking not built in";
}
const char* http_server_set_multi_accept_raw(HttpServer* s, int on) {
    (void)s; (void)on; return "multi-accept unavailable: networking not built in";
}
const char* http_server_set_h2_concurrent_dispatch_raw(HttpServer* s, int n) {
    (void)s; (void)n; return "HTTP/2 unavailable: networking not built in";
}
const char* http_server_set_keepalive_raw(HttpServer* s, int e, int m, int64_t i) {
    (void)s; (void)e; (void)m; (void)i; return "keep-alive unavailable: networking not built in";
}
void http_server_drain_connection(HttpServer* s, int fd) { (void)s; (void)fd; }
void http_server_thread_enter(HttpServer* s) { (void)s; }
void http_server_thread_leave(HttpServer* s) { (void)s; }
const char* http_server_shutdown_graceful_raw(HttpServer* s, int64_t t) { (void)s; (void)t; return ""; }
const char* http_server_set_body_rate_window_raw(HttpServer* s, int64_t w) { (void)s; (void)w; return "HTTP server unavailable: networking not built in"; }
const char* http_server_set_health_probes_raw(HttpServer* s, const char* lp, const char* rp,
                                              HttpReadyCheck rc, void* ud) {
    (void)s; (void)lp; (void)rp; (void)rc; (void)ud; return "";
}
void http_server_use_request_hook(HttpServer* s, HttpRequestHook h, void* u) {
    (void)s; (void)h; (void)u;
}
void http_server_use_request_hook_loop_safe(HttpServer* s, HttpRequestHook h, void* u) {
    (void)s; (void)h; (void)u;
}
int http_server_evloop_connections(HttpServer* s) { (void)s; return 0; }
int64_t http_server_evloop_wakeups(HttpServer* s) { (void)s; return 0; }
int http_server_evloop_active(HttpServer* s) { (void)s; return 0; }
const char* http_server_set_access_log_raw(HttpServer* s, const char* f, const char* p) {
    (void)s; (void)f; (void)p; return "";
}
const char* http_server_set_metrics_raw(HttpServer* s, const char* e) { (void)s; (void)e; return ""; }
void http_server_sse(HttpServer* s, const char* p, HttpSseHandler h, void* u) {
    (void)s; (void)p; (void)h; (void)u;
}
int http_sse_send_event(HttpSseConn* c, const char* n, const char* d) {
    (void)c; (void)n; (void)d; return -1;
}
int http_sse_send_event_id(HttpSseConn* c, const char* n, const char* d, const char* i) {
    (void)c; (void)n; (void)d; (void)i; return -1;
}
int http_sse_send_event_full(HttpSseConn* c, const char* n, const char* d,
                             const char* i, int r) {
    (void)c; (void)n; (void)d; (void)i; (void)r; return -1;
}
HttpSseConn* http_response_sse_upgrade_raw(HttpServerResponse* r) { (void)r; return NULL; }
void http_sse_close(HttpSseConn* c) { (void)c; }
int http_sse_send_comment(HttpSseConn* c, const char* t) { (void)c; (void)t; return -1; }
HttpChunkedStream* http_response_begin_chunked_raw(HttpServerResponse* r) { (void)r; return NULL; }
int http_chunked_write(HttpChunkedStream* s, const void* d, int l) { (void)s; (void)d; (void)l; return -1; }
int http_chunked_end(HttpChunkedStream* s) { (void)s; return -1; }
void http_server_websocket(HttpServer* s, const char* p, HttpWsHandler h, void* u) {
    (void)s; (void)p; (void)h; (void)u;
}
int http_ws_send_text(HttpWsConn* w, const char* t) { (void)w; (void)t; return -1; }
int http_ws_send_binary(HttpWsConn* w, const void* d, int l) { (void)w; (void)d; (void)l; return -1; }
int http_ws_recv(HttpWsConn* w) { (void)w; return -1; }
int http_ws_recv_timeout(HttpWsConn* w, int t) { (void)w; (void)t; return -1; }
int http_ws_poll(HttpWsConn* w, int t) { (void)w; (void)t; return -1; }
int http_ws_fd(HttpWsConn* w) { (void)w; return -1; }
const char* http_ws_message_data(HttpWsConn* w) { (void)w; return ""; }
int http_ws_message_length(HttpWsConn* w) { (void)w; return 0; }
const char* http_ws_set_max_message_raw(HttpWsConn* w, int64_t m) { (void)w; (void)m; return "WebSocket unavailable: networking not built in"; }
const char* http_server_set_ws_max_message_raw(HttpServer* s, int64_t m) { (void)s; (void)m; return "WebSocket unavailable: networking not built in"; }
const char* http_server_set_max_body_raw(HttpServer* s, int64_t m) { (void)s; (void)m; return "HTTP server unavailable: networking not built in"; }
const char* http_server_set_head_timeout_raw(HttpServer* s, int64_t t) { (void)s; (void)t; return "HTTP server unavailable: networking not built in"; }
const char* http_server_set_body_timeout_raw(HttpServer* s, int64_t t, int64_t r) { (void)s; (void)t; (void)r; return "HTTP server unavailable: networking not built in"; }
const char* http_server_set_tls_handshake_timeout_raw(HttpServer* s, int64_t t) { (void)s; (void)t; return "HTTP server unavailable: networking not built in"; }
const char* http_server_set_h2_max_age_raw(HttpServer* s, int64_t t) { (void)s; (void)t; return "HTTP server unavailable: networking not built in"; }
const char* http_server_set_loop_max_connections_raw(HttpServer* s, int m) { (void)s; (void)m; return "HTTP server unavailable: networking not built in"; }
const char* http_ws_close(HttpWsConn* w, int c, const char* r) { (void)w; (void)c; (void)r; return "WebSocket unavailable: networking not built in"; }
const char* http_server_set_park_max_connections_raw(HttpServer* s, int m) { (void)s; (void)m; return "HTTP server unavailable: networking not built in"; }
const char* http_server_set_max_connections_per_ip_raw(HttpServer* s, int m, int p) { (void)s; (void)m; (void)p; return "HTTP server unavailable: networking not built in"; }
int  http_server_ip_acquire(struct HttpServer* s, int fd, HttpIpSlot* slot, int e) { (void)s; (void)fd; (void)e; if (slot) slot->held = 0; return 0; }
void http_server_ip_release(struct HttpServer* s, HttpIpSlot* slot) { (void)s; (void)slot; }
void http_server_add_route(HttpServer* s, const char* m, const char* p, HttpHandler h, void* u) { (void)s; (void)m; (void)p; (void)h; (void)u; }
void http_server_get(HttpServer* s, const char* p, HttpHandler h, void* u) { (void)s; (void)p; (void)h; (void)u; }
void http_server_post(HttpServer* s, const char* p, HttpHandler h, void* u) { (void)s; (void)p; (void)h; (void)u; }
void http_server_put(HttpServer* s, const char* p, HttpHandler h, void* u) { (void)s; (void)p; (void)h; (void)u; }
void http_server_delete(HttpServer* s, const char* p, HttpHandler h, void* u) { (void)s; (void)p; (void)h; (void)u; }
void http_server_use_middleware(HttpServer* s, HttpMiddleware m, void* u) { (void)s; (void)m; (void)u; }
void http_server_use_middleware_owned(HttpServer* s, HttpMiddleware m, void* u, void (*r)(void*)) {
    (void)s; (void)m; (void)u; (void)r;
}
void http_server_use_middleware_loop_safe(HttpServer* s, HttpMiddleware m, void* u,
                                          void (*r)(void*)) {
    (void)s; (void)m; (void)u; (void)r;
}
void http_server_use_response_transformer(HttpServer* s, HttpResponseTransformer x, void* u) {
    (void)s; (void)x; (void)u;
}
void http_server_use_response_transformer_owned(HttpServer* s, HttpResponseTransformer x, void* u,
                                                void (*r)(void*)) {
    (void)s; (void)x; (void)u; (void)r;
}
HttpRequest* http_parse_request(const char* r) { (void)r; return NULL; }
const char* http_get_header(HttpRequest* r, const char* k) { (void)r; (void)k; return NULL; }
int http_request_set_header(HttpRequest* r, const char* n, const char* v) { (void)r; (void)n; (void)v; return -1; }
void http_request_remove_header(HttpRequest* r, const char* n) { (void)r; (void)n; }
int http_request_set_path(HttpRequest* r, const char* p) { (void)r; (void)p; return -1; }
const char* http_get_query_param(HttpRequest* r, const char* k) { (void)r; (void)k; return NULL; }
const char* http_get_path_param(HttpRequest* r, const char* k) { (void)r; (void)k; return NULL; }
void http_request_free(HttpRequest* r) { (void)r; }
HttpServerResponse* http_response_create(void) { return NULL; }
void http_response_set_status(HttpServerResponse* r, int c) { (void)r; (void)c; }
int http_response_get_status(HttpServerResponse* r) { (void)r; return 0; }
void http_response_set_header(HttpServerResponse* r, const char* k, const char* v) { (void)r; (void)k; (void)v; }
void http_response_add_header(HttpServerResponse* r, const char* k, const char* v) { (void)r; (void)k; (void)v; }
void http_response_clear_headers(HttpServerResponse* r) { (void)r; }
void http_response_set_body(HttpServerResponse* r, const char* b) { (void)r; (void)b; }
void http_response_set_body_n(HttpServerResponse* r, const char* b, int n) { (void)r; (void)b; (void)n; }
void http_response_json(HttpServerResponse* r, const char* j) { (void)r; (void)j; }
void* http_response_accept_tunnel(HttpServerResponse* r) { (void)r; return NULL; }
char* http_response_serialize(HttpServerResponse* r) { (void)r; return NULL; }
void http_server_response_free(HttpServerResponse* r) { (void)r; }
int http_route_matches(const char* p, const char* u, HttpRequest* r) { (void)p; (void)u; (void)r; return 0; }
const char* http_mime_type(const char* p) { (void)p; return "application/octet-stream"; }
void http_serve_file(HttpServerResponse* r, const char* f) { (void)r; (void)f; }
void http_serve_static(HttpRequest* r, HttpServerResponse* s, void* d) { (void)r; (void)s; (void)d; }
void http_server_set_actor_handler(HttpServer* s, void (*sf)(void*), void (*snf)(void*, void*, size_t), void* (*spf)(int, void (*)(void*), size_t), void (*rf)(void*)) { (void)s; (void)sf; (void)snf; (void)spf; (void)rf; }
const char* http_request_method(HttpRequest* r) { (void)r; return ""; }
const char* http_request_path(HttpRequest* r) { (void)r; return ""; }
const char* http_request_body(HttpRequest* r) { (void)r; return ""; }
int64_t http_request_body_length(HttpRequest* r) { (void)r; return 0; }
int http_request_body_read_raw(HttpRequest* r, int64_t o, int m) { (void)r; (void)o; (void)m; return 0; }
int http_request_body_complete(HttpRequest* r) { (void)r; return 0; }
const char* http_get_request_body_read(void) { return ""; }
int http_get_request_body_read_length(void) { return 0; }
void http_release_request_body_read(void) {}
const char* http_request_query(HttpRequest* r) { (void)r; return ""; }
const char* http_request_remote_addr(HttpRequest* r) { (void)r; return ""; }
int http_request_remote_port(HttpRequest* r) { (void)r; return 0; }
int64_t http_request_conn_id(HttpRequest* r) { (void)r; return 0; }
void http_server_on_conn_close(HttpServer* s, void (*cb)(int64_t, void*), void* ud) { (void)s; (void)cb; (void)ud; }
const char* http_request_local_addr(HttpRequest* r) { (void)r; return ""; }
int http_request_local_port(HttpRequest* r) { (void)r; return 0; }
const char* http_request_scheme(HttpRequest* r) { (void)r; return "http"; }
int http_request_is_tls(HttpRequest* r) { (void)r; return 0; }
const char* http_request_http_version(HttpRequest* r) { (void)r; return ""; }
int http_request_header_count(HttpRequest* r) { (void)r; return 0; }
const char* http_request_header_name(HttpRequest* r, int i) { (void)r; (void)i; return ""; }
const char* http_request_header_value(HttpRequest* r, int i) { (void)r; (void)i; return ""; }
#else

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <limits.h>
#include <stdarg.h>   /* server_fail (#3131) */
#include <errno.h>
#include "../../runtime/utils/aether_thread.h"
#include "../../runtime/utils/aether_once.h"
#include "../../runtime/scheduler/multicore_scheduler.h"  // ActorBase for actor dispatch (#2509)

#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <sys/stat.h>          /* MinGW: stat / struct stat for #641 Range. */
    #ifdef _MSC_VER
        #pragma comment(lib, "ws2_32.lib")
    #endif
    #define close closesocket
    typedef int socklen_t;
    #ifndef strcasecmp
        #define strcasecmp _stricmp
    #endif
    #ifndef strdup
        #define strdup _strdup
    #endif
#else
    #include <sys/socket.h>
    #include <sys/stat.h>          /* fstat / struct stat / S_ISREG */
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <netinet/tcp.h>       /* TCP_CORK / TCP_NOPUSH for sendfile coalescing */
    #include <netdb.h>             /* getaddrinfo, for the WebSocket client dial */
    #include <unistd.h>
    #include <fcntl.h>
    #include <limits.h>
    #include <poll.h>
    #include <errno.h>
    /* Linux, macOS and FreeBSD sendfile(2) live in different headers with
     * different signatures. Only one is pulled in per platform.
     * AETHER_HTTP_HAS_SENDFILE marks the platforms conn_sendfile_drain
     * implements; everywhere else http_serve_file's staged file is read into
     * the body instead (sendfile_eligible). */
    #if defined(__linux__)
        #include <sys/sendfile.h>
        #define AETHER_HTTP_HAS_SENDFILE 1
    #elif defined(__APPLE__)
        #include <sys/uio.h>
        #define AETHER_HTTP_HAS_SENDFILE 1
    #elif defined(__FreeBSD__)
        #include <sys/types.h>
        #include <sys/uio.h>
        #define AETHER_HTTP_HAS_SENDFILE 1
    #endif
    // I/O polling is handled by aether_io_poller (included via multicore_scheduler.h)
#endif
#include "aether_net_addr.h"

/* A send to a peer that has gone fails with EPIPE rather than raising
 * SIGPIPE, which kills a process that has not ignored it: a WebSocket
 * client's, which no server start set up. Linux says so per call; macOS and
 * the BSDs per socket (SO_NOSIGPIPE, set where the client dials). */
#if defined(MSG_NOSIGNAL)
#define AE_SEND_NOSIGNAL MSG_NOSIGNAL
#else
#define AE_SEND_NOSIGNAL 0
#endif

/* The socket option under which the kernel spreads incoming connections
 * across the listeners bound to one port, which multi-accept is for
 * (#3194): SO_REUSEPORT on Linux and DragonFly, SO_REUSEPORT_LB on FreeBSD,
 * where nginx's reuseport works too. macOS, OpenBSD and NetBSD have
 * SO_REUSEPORT without the spreading, so one listener would take every
 * connection; multi-accept is refused there, as on Windows. */
#if (defined(__linux__) || defined(__DragonFly__)) && defined(SO_REUSEPORT)
#define AETHER_REUSEPORT_LB SO_REUSEPORT
#elif defined(__FreeBSD__) && defined(SO_REUSEPORT_LB)
#define AETHER_REUSEPORT_LB SO_REUSEPORT_LB
#endif

// -----------------------------------------------------------------------------
// Server-side TLS (#260 Tier 0)
// -----------------------------------------------------------------------------
// Connection-level transport abstraction so the rest of the server doesn't
// need to know whether each fd is plain or TLS-wrapped. plain_recv/plain_send
// when ssl == NULL; SSL_read/SSL_write when ssl is non-NULL. SSL_accept is
// driven once per accepted connection at the top of handle_client_connection
// before the HTTP parse begins.
//
// Built only when the project links OpenSSL. AETHER_HAS_OPENSSL is defined
// by Makefile when pkg-config finds the library — same gate std.cryptography
// and the http client (TLS) already use.
#ifdef AETHER_HAS_OPENSSL
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/pem.h>
/* x509v3.h for X509_VERIFY_PARAM_set1_host / the hostflags used when the
 * WebSocket client pins a wss:// certificate to its host. */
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

/* The HTTP client's shared SSL_CTX (aether_http.c). wss:// reuses it so the
 * trust store and TLS floor are decided in exactly one place. Do not free. */
SSL_CTX* aether_http_client_ssl_ctx(void);
/* The key exchange policy, applied to one connection (aether_http.c). */
int aether_tls_kx_apply(SSL* ssl, int policy, const char** why);
int aether_tls_kx_policy_client(void);
int aether_tls_kx_policy_server(void);
/* OpenSSL client calls with SIGPIPE held off (aether_http.c). */
void aether_tls_fd_no_sigpipe(int fd);
int aether_tls_connect_nopipe(SSL* ssl);
int aether_tls_write_nopipe(SSL* ssl, const void* buf, int len);
#endif

/* Pure TLS Server weak stubs (overridden when linking Aether std.cryptography.tls13_server) */
#if defined(__GNUC__) || defined(__clang__)
#define AETHER_WEAK __attribute__((weak))
#else
#define AETHER_WEAK
#endif

AETHER_WEAK void* aether_pure_tls_server_accept_creds(int fd, void* creds) {
    (void)creds;
    /* The bridge consumes fd even when no implementation is linked. */
    close(fd);
    return NULL;
}
AETHER_WEAK int aether_pure_tls_server_send(void* pure_conn, const void* buf, int len) {
    (void)pure_conn; (void)buf; (void)len;
    return -1;
}
AETHER_WEAK int aether_pure_tls_server_recv(void* pure_conn, void* buf, int len) {
    (void)pure_conn; (void)buf; (void)len;
    return -1;
}
/* What the pure server holds that a read returns without waiting on the
 * socket (#3384): the bytes of a record a recv could not hand over whole,
 * or 1 for a whole record already read; -1 for part of one (#3737). poll(2)
 * sees none of them. */
AETHER_WEAK int aether_pure_tls_server_pending(void* pure_conn) {
    (void)pure_conn;
    return 0;
}
/* 1 when std.cryptography.tls13_server is linked (its @c_callback overrides
 * this), so server_set_tls_backend("aether") can refuse up front instead of
 * every handshake failing (#1298). */
AETHER_WEAK int aether_pure_tls_server_available(void) {
    return 0;
}
AETHER_WEAK void aether_pure_tls_server_close(void* pure_conn) {
    (void)pure_conn;
}
/* The handshake with an absolute deadline, `budget_ms` from now (#3737),
 * and the bound on the reads of the next recv; std.cryptography.tls13_server
 * overrides both. Without them the handshake has each read's timeout only. */
AETHER_WEAK void* aether_pure_tls_server_accept_due(int fd, void* creds, int budget_ms, int idle_ms) {
    (void)budget_ms; (void)idle_ms;
    return aether_pure_tls_server_accept_creds(fd, creds);
}
AETHER_WEAK void aether_pure_tls_server_set_read_budget(void* pure_conn, int budget_ms, int idle_ms) {
    (void)pure_conn; (void)budget_ms; (void)idle_ms;
}

/* The pure server's parsed chain and key for this PEM text (#3362), or NULL
 * with the reason set when they do not load or are not a pair (#3328): the
 * callback's reason (aether_callback_set_reason, #3426), so the module
 * calls nothing of this file. std.cryptography.tls13_server overrides
 * both. */
AETHER_WEAK void* aether_pure_tls_server_load(const char* cert_pem, const char* key_pem) {
    (void)cert_pem; (void)key_pem;
    return NULL;
}
AETHER_WEAK void aether_pure_tls_server_free_creds(void* creds) {
    (void)creds;
}

/* #2297: the registered implementation (aether_callback_lookup), else the
 * symbol above; see the client side in aether_http.c. */
#include "../../runtime/aether_callbacks.h"
typedef void* (*pt_server_accept_fn)(int, void*);
typedef int   (*pt_server_send_fn)(void*, const void*, int);
typedef int   (*pt_server_recv_fn)(void*, void*, int);
typedef int   (*pt_server_pending_fn)(void*);
typedef void  (*pt_server_close_fn)(void*);
typedef int   (*pt_server_available_fn)(void);
static int pt_server_available(void) {
    pt_server_available_fn f = (pt_server_available_fn)aether_callback_lookup("aether_pure_tls_server_available");
    return f ? f() : aether_pure_tls_server_available();
}
static void* pt_server_accept(int fd, void* creds) {
    pt_server_accept_fn f = (pt_server_accept_fn)aether_callback_lookup("aether_pure_tls_server_accept_creds");
    return f ? f(fd, creds) : aether_pure_tls_server_accept_creds(fd, creds);
}
static int pt_server_send(void* c, const void* buf, int len) {
    pt_server_send_fn f = (pt_server_send_fn)aether_callback_lookup("aether_pure_tls_server_send");
    return f ? f(c, buf, len) : aether_pure_tls_server_send(c, buf, len);
}
/* -2 from the pure server is its socket's receive timeout, with the
 * connection kept (#3405): it is reported as SSL_read's is, -1 with the
 * timeout's error code, which conn_recv_timed_out reads, so a wait for a
 * next request ends and the connection is parked. */
static int pt_server_recv(void* c, void* buf, int len) {
    pt_server_recv_fn f = (pt_server_recv_fn)aether_callback_lookup("aether_pure_tls_server_recv");
    int n = f ? f(c, buf, len) : aether_pure_tls_server_recv(c, buf, len);
    if (n == -2) {
#if defined(_WIN32)
        WSASetLastError(WSAETIMEDOUT);
#else
        errno = EAGAIN;
#endif
        return -1;
    }
    return n;
}
static int pt_server_pending(void* c) {
    pt_server_pending_fn f = (pt_server_pending_fn)aether_callback_lookup("aether_pure_tls_server_pending");
    return f ? f(c) : aether_pure_tls_server_pending(c);
}
static void pt_server_close(void* c) {
    pt_server_close_fn f = (pt_server_close_fn)aether_callback_lookup("aether_pure_tls_server_close");
    if (f) f(c); else aether_pure_tls_server_close(c);
}
typedef void* (*pt_server_accept_due_fn)(int, void*, int, int);
typedef void  (*pt_server_set_read_budget_fn)(void*, int, int);
/* The handshake finished within budget_ms or failed (#3737); 0 for no bound
 * beyond each read's timeout. An implementation registered without this
 * entry point (#2297) is used through its plain accept. */
static void* pt_server_accept_due(int fd, void* creds, int budget_ms, int idle_ms) {
    pt_server_accept_due_fn f = (pt_server_accept_due_fn)aether_callback_lookup("aether_pure_tls_server_accept_due");
    if (f) return f(fd, creds, budget_ms, idle_ms);
    if (aether_callback_lookup("aether_pure_tls_server_accept_creds")) return pt_server_accept(fd, creds);
    return aether_pure_tls_server_accept_due(fd, creds, budget_ms, idle_ms);
}
static void pt_server_set_read_budget(void* c, int budget_ms, int idle_ms) {
    pt_server_set_read_budget_fn f = (pt_server_set_read_budget_fn)aether_callback_lookup("aether_pure_tls_server_set_read_budget");
    if (f) f(c, budget_ms, idle_ms); else aether_pure_tls_server_set_read_budget(c, budget_ms, idle_ms);
}
typedef void* (*pt_server_load_fn)(const char*, const char*);
typedef void  (*pt_server_free_creds_fn)(void*);
/* The pure server's creds for this chain and key, or NULL with *why (#3328,
 * #3362): what the OpenSSL path learns from loading them and
 * SSL_CTX_check_private_key, so both backends refuse the same setups when
 * the server is configured. */
static void* pt_server_load(const char* cert_pem, const char* key_pem, const char** why) {
    if (!pt_server_available()) {
        *why = "the pure-Aether TLS server is not linked: add "
               "`import std.cryptography.tls13_server` to the program";
        return NULL;
    }
    pt_server_load_fn f = (pt_server_load_fn)aether_callback_lookup("aether_pure_tls_server_load");
    aether_callback_set_reason(NULL);
    void* creds = f ? f(cert_pem, key_pem) : aether_pure_tls_server_load(cert_pem, key_pem);
    if (!creds) {
        const char* reason = aether_callback_reason();
        *why = reason[0] ? reason : "the pure-Aether TLS server cannot use this certificate and key";
    }
    return creds;
}
static void pt_server_free_creds(void* creds) {
    if (!creds) return;
    pt_server_free_creds_fn f = (pt_server_free_creds_fn)aether_callback_lookup("aether_pure_tls_server_free_creds");
    if (f) f(creds); else aether_pure_tls_server_free_creds(creds);
}

/* The pure server's creds, counted: the server holds one reference, and a
 * connection being accepted another, so a re-load on a running server frees
 * the creds it replaces after the last handshake that uses them (#3371). */
typedef struct {
    atomic_int refs;
    void* creds;
} PtCreds;
static PtCreds* pt_creds_new(void* creds) {
    PtCreds* p = (PtCreds*)malloc(sizeof(PtCreds));
    if (!p) return NULL;
    atomic_init(&p->refs, 1);
    p->creds = creds;
    return p;
}
static PtCreds* pt_creds_ref(PtCreds* p) {
    if (p) atomic_fetch_add_explicit(&p->refs, 1, memory_order_relaxed);
    return p;
}
static void pt_creds_unref(PtCreds* p) {
    if (p && atomic_fetch_sub_explicit(&p->refs, 1, memory_order_acq_rel) == 1) {
        pt_server_free_creds(p->creds);
        free(p);
    }
}

/* Per-connection read buffer. Persists across requests on a
 * keep-alive connection so that pipelined bytes (the start of
 * request N+1 already received while reading request N) are not
 * lost between handle_one_request calls. Without this, the
 * single-request implementation's "read up to \r\n\r\n then free"
 * pattern silently drops anything past the first request's body
 * boundary in the same recv. Its size, HTTP_CONN_BUF_CAP, is in the
 * header, where the proxy event loop reads it too (#3237). */

/* The parser copies the request line into a fixed buffer; this is that size,
 * kept here so the check that answers 414 and the buffer that must hold the
 * line cannot drift apart. */
#define HTTP_MAX_REQUEST_LINE 2048

/* The parser copies each header line into a fixed buffer; same reasoning as
 * the request line above. */
#define HTTP_MAX_HEADER_LINE 1024

/* How many headers the parser's arrays hold. A request with more used to have
 * the excess dropped without a word, so a handler or a middleware inspecting
 * one of them saw it as absent: padding a request past this count was a way
 * to hide a header from whatever reads it. Too many is refused now. */
#define HTTP_MAX_HEADERS 50

typedef struct HttpConn {
    int fd;
#ifdef AETHER_HAS_OPENSSL
    SSL* ssl;     /* non-NULL when this connection is TLS-wrapped */
#else
    void* ssl;    /* layout-stable placeholder for the no-TLS build */
#endif
    void* pure_tls; /* non-NULL when using pure TLS server connection */
    /* HTTP/2 (#260 Tier 2). Set to 1 either via ALPN selecting "h2"
     * during the TLS handshake or via an HTTP/1.1 → h2c upgrade
     * negotiated on a plain socket. When set, the request loop
     * routes every byte on this connection through the nghttp2
     * session wrapper rather than the HTTP/1.1 parser. */
    int   is_h2;
    /* Read-side ring: [read_pos, write_pos) holds bytes already
     * received but not yet consumed by a request parse. Bytes
     * before read_pos are spent and may be discarded by compaction;
     * bytes after write_pos are unallocated. */
    char* buf;
    int   buf_cap;
    int   read_pos;
    int   write_pos;
    /* Requests already served on this connection. A parked connection comes
     * back to a different worker, so the count has to live with the
     * connection rather than on the worker's stack (#1663). */
    int   requests_served;
    /* Peer and local address, resolved once per CONNECTION (#1719).
     *
     * These used to be fetched per request, on the reasoning that
     * getpeername/getsockname are cache-warm and therefore cheap. Measured
     * against nginx on the same box, that cost 2 syscalls, 2 inet_ntop calls
     * and 2 strdups on every request — nginx makes zero of any of them,
     * because neither address can change while a connection is open.
     *
     * Cached as text because that is the shape every consumer wants
     * (http_request_remote_addr returns a string). Empty string means the
     * lookup failed — a Unix-domain socket, or an fd that closed under us —
     * and is a valid cached answer, so `addrs_resolved` distinguishes
     * "looked and found nothing" from "not looked yet". Without that flag a
     * failing lookup would retry on every request, which is the cost this
     * removes.
     *
     * The request still owns its own copies: http_request_free frees
     * req->remote_addr and req->local_addr, so per-request strdups from
     * these are what get handed out. That keeps the ownership contract
     * unchanged; the saving is the syscalls and the inet_ntop, not the
     * allocation. */
    char  remote_addr[INET6_ADDRSTRLEN];
    char  local_addr[INET6_ADDRSTRLEN];
    int   remote_port;
    int   local_port;
    int   addrs_resolved;

    /* The SO_RCVTIMEO value currently on this socket, or -1 when none has been
     * applied yet (#1719).
     *
     * conn_serve applies the idle timeout on entry, and with connection parking
     * a kept-alive connection re-enters conn_serve once per request -- so an
     * unguarded apply is one setsockopt per request setting the value that is
     * already there. The comment on the parking path already claimed the window
     * was "only re-applied when it changes"; this is the guard that makes that
     * true. -1 rather than 0 because 0 is a valid "block indefinitely". */
    int   applied_recv_timeout_ms;
    /* The send timeout, 0 when none has been applied: how long a send waits
     * for the client to take more (conn_wait_io), and this socket's
     * SO_SNDTIMEO (conn_apply_send_timeout, #3257). */
    int   applied_send_timeout_ms;
    /* The descriptor's file status flags without O_NONBLOCK, once read
     * (fl_known), and whether O_NONBLOCK is on: set for a write that has no
     * per-call flag for it, an OpenSSL one or a sendfile drain, and off
     * again before a read (conn_set_nonblocking, #3285). A connection on the
     * worker path starts blocking: accepted so, or adopted and cleared. */
    int   fl_flags;
    int   fl_known;
    int   nonblocking;
    /* Set when the server refused a request it had not finished reading, so
     * the client may still be sending: conn_close then closes in stages
     * (conn_linger) rather than resetting the refusal away, for no longer
     * than linger_max_ms (0 for HTTP_LINGER_MAX_MS). */
    int   linger_on_close;
    int   linger_max_ms;
    /* A request the proxy event loop took through the middleware ahead of
     * its proxy mount, handed over with its connection when the mount did
     * not take it (http_server_adopt_request, #3214): handle_one_request
     * dispatches it from `pending_from` before reading anything. */
    HttpRequest*        pending_req;
    HttpServerResponse* pending_res;
    HttpMiddlewareNode* pending_from;
    int64_t             pending_t_start;
    /* When the connection last went idle into the lot, so a wake with no
     * request in it (a TLS KeyUpdate) parks it again for what is left of
     * its idle time, not a fresh one (#3405). */
    int64_t             parked_since_ms;
    /* An absolute deadline on this connection's reads (#3737), in
     * conn_now_ms's clock, 0 for none. conn_recv waits no later than it,
     * whatever the per-read timeout, through every layer a read goes
     * through: a TLS record that arrives a byte at a time, each just inside
     * the per-read timeout, is cut off too. read_due_hit says the last read
     * failed because it passed; read_due_base_ms is the receive timeout to
     * put back when the deadline is lifted (conn_read_due_clear). */
    int64_t read_due_ms;
    int     read_due_hit;
    int     read_due_base_ms;
    /* The current request's body budget (#3737): the server waits on the
     * client for its body no longer than body_timeout_ms, plus a second for
     * each body_min_rate bytes received. Only time spent waiting counts,
     * not the handler's between reads, and what bytes earn never takes what
     * is left past body_window_ms. Copied from the server's limits when the
     * request's head is read; body_left_ms is what is left of it, and
     * body_timed_out is set once it ran out. */
    int     body_timeout_ms;
    int     body_min_rate;
    int     body_window_ms;
    int64_t body_left_ms;
    int64_t body_got;
    int     body_timed_out;
    /* This connection's share of its client address's count
     * (limits.max_connections_per_ip, #3750), given back when the server is
     * done with the connection: closed, or its descriptor handed away. */
    HttpIpSlot          ip;
    struct HttpServer*  ip_server;
    /* This connection's id on ip_server (http_request_conn_id), 0 for none;
     * the server's on_conn_close hears it when the connection closes. */
    int64_t             conn_id;
} HttpConn;

/* The parking lot holds HttpConn by pointer and needs exactly two things from
 * it: the descriptor to watch, and a way to close what it still owns. */
int http_conn_fd(HttpConn* conn) { return conn ? conn->fd : -1; }

#ifndef _WIN32
/* `c`'s socket non-blocking or back to blocking, for a write that has no
 * per-call flag for it (sendfile, OpenSSL's): reads want it blocking, with
 * their timeout. One fcntl a change, none when it is already so: the flags
 * are read once and the mode is kept here, so a TLS response written in
 * many pieces turns it on once, and the next read turns it off (#3285). */
static void conn_set_nonblocking(HttpConn* c, int on) {
    on = on ? 1 : 0;
    if (c->nonblocking == on) return;
    if (!c->fl_known) {
        int flags = fcntl(c->fd, F_GETFL, 0);
        if (flags < 0) return;
        c->fl_flags = flags & ~O_NONBLOCK;
        c->fl_known = 1;
    }
    if (fcntl(c->fd, F_SETFL, on ? (c->fl_flags | O_NONBLOCK) : c->fl_flags) == 0)
        c->nonblocking = on;
}
#endif

static int64_t conn_now_ms(void);
static void conn_set_recv_timeout(HttpConn* c, int ms);
static int conn_recv_due(HttpConn* c, void* buf, int len);
static int conn_recv_timed_out(void);

/* A read gave up for want of time: leave the error code a receive timeout
 * leaves, which conn_recv_timed_out reads. */
static void conn_set_timeout_error(void) {
#if defined(_WIN32)
    WSASetLastError(WSAETIMEDOUT);
#else
    errno = EAGAIN;
#endif
}

/* No socket error, before a read whose own error conn_recv_timed_out will
 * read: an older EAGAIN left behind (a TLS layer's retry) is not this
 * read's timeout. */
static void conn_clear_sock_error(void) {
#if defined(_WIN32)
    WSASetLastError(0);
#endif
    errno = 0;
}

/* Wait up to `ms` (negative: no bound) for `fd` to be ready for `events`
 * (POLLIN or POLLOUT): 1 ready, or an error or a hangup the next call
 * reports; 0 the time ran out; -1 the wait failed. */
static int conn_poll_fd(int fd, short events, int ms) {
    /* Until `due` by this server's clock, not by poll's: poll may return a
     * fraction of a millisecond early (macOS), and a caller that then read
     * the clock found its deadline not yet reached, so a head cut there was
     * taken for an idle connection (#3737). A timeout before `due` waits
     * again for what is left. */
    int64_t due = ms >= 0 ? conn_now_ms() + ms : 0;
    for (;;) {
        int wait = -1;
        if (ms >= 0) {
            int64_t left = due - conn_now_ms();
            wait = left > 0 ? (int)left : 0;
        }
#ifdef _WIN32
        WSAPOLLFD p;
        p.fd = (SOCKET)fd;
        p.events = events;
        p.revents = 0;
        int r = WSAPoll(&p, 1, wait);
        if (r > 0) return 1;
        if (r < 0) return -1;
#else
        struct pollfd p = { fd, events, 0 };
        int r = poll(&p, 1, wait);
        if (r > 0) return 1;
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
#endif
        if (ms < 0 || wait == 0 || conn_now_ms() >= due) return 0;
    }
}

/* The socket non-blocking or back to blocking, on every platform: a read
 * or a handshake under a deadline waits in conn_poll_fd rather than in the
 * TLS library (#3737). On Windows the writes that follow expect a blocking
 * socket (SO_SNDTIMEO bounds them there), so the caller turns it back. */
static void conn_sock_nonblocking(HttpConn* c, int on) {
#ifdef _WIN32
    on = on ? 1 : 0;
    if (c->nonblocking == on) return;
    u_long mode = (u_long)on;
    /* The read just done is what its caller reads the error of
     * (conn_recv_timed_out), and a successful ioctlsocket sets the thread's
     * last error to 0 (#3957): an OpenSSL read under a deadline that waited
     * out the idle timeout recorded WSAETIMEDOUT, turned the socket back to
     * blocking, and the body read then saw no timeout, so the connection
     * closed with no 408. The error is kept across the mode change. */
    int last = WSAGetLastError();
    if (ioctlsocket((SOCKET)c->fd, FIONBIO, &mode) == 0) c->nonblocking = on;
    WSASetLastError(last);
#else
    conn_set_nonblocking(c, on);
#endif
}

/* The wait for one more byte under a read deadline: what is left of the
 * deadline, or the per-read timeout when that is shorter. */
static int conn_due_wait_ms(const HttpConn* c, int64_t left) {
    int base = c->read_due_base_ms;
    if (base > 0 && (int64_t)base < left) return base;
    return left > INT_MAX ? INT_MAX : (int)left;
}

/* Put an absolute deadline on `c`'s reads (#3737), `due` in conn_now_ms's
 * clock, until conn_read_due_clear. */
static void conn_read_due_set(HttpConn* c, int64_t due) {
    if (!c->read_due_ms)
        c->read_due_base_ms = c->applied_recv_timeout_ms > 0 ? c->applied_recv_timeout_ms : 0;
    c->read_due_ms = due;
}

/* Lift the deadline, and put back the receive timeout it shortened. */
static void conn_read_due_clear(HttpConn* c) {
    if (!c->read_due_ms) return;
    c->read_due_ms = 0;
    conn_set_recv_timeout(c, c->read_due_base_ms);
}

static int conn_recv(HttpConn* c, void* buf, int len) {
    c->read_due_hit = 0;
    if (c->read_due_ms) return conn_recv_due(c, buf, len);
    if (c->pure_tls) {
        return pt_server_recv(c->pure_tls, buf, len);
    }
#ifndef _WIN32
    conn_set_nonblocking(c, 0);   /* a TLS write may have left it on */
#endif
#ifdef AETHER_HAS_OPENSSL
    if (c->ssl) {
        int n = SSL_read(c->ssl, buf, len);
        if (n <= 0) return -1;
        return n;
    }
#endif
    return (int)recv(c->fd, buf, len, 0);
}

#ifdef AETHER_HAS_OPENSSL
/* SSL_read under c's read deadline. A blocking SSL_read waits for a whole
 * record however slowly it arrives, each byte inside the per-read timeout,
 * so the socket is non-blocking here and every wait for the client is a
 * conn_poll_fd no longer than what is left (#3737). Plaintext OpenSSL
 * already holds is returned without a wait. */
static int conn_ssl_read_due(HttpConn* c, void* buf, int len) {
    SSL* ssl = (SSL*)c->ssl;
    if (SSL_pending(ssl) > 0) {
        int n = SSL_read(ssl, buf, len);
        return n > 0 ? n : -1;
    }
    conn_sock_nonblocking(c, 1);
    int n;
    for (;;) {
        /* As the other branches of conn_recv_due do: the error a caller
         * reads after this read is this read's. OpenSSL's socket BIO
         * clears it before each recv as well (sock_read), so an EAGAIN
         * from the WANT_READ before does not outlive it; this does not
         * rest on that. */
        conn_clear_sock_error();
        n = SSL_read(ssl, buf, len);
        if (n > 0) break;
        int e = SSL_get_error(ssl, n);
        short ev;
        if (e == SSL_ERROR_WANT_READ) ev = POLLIN;
        else if (e == SSL_ERROR_WANT_WRITE) ev = POLLOUT;
        else { n = -1; break; }
        int64_t left = c->read_due_ms - conn_now_ms();
        int wait = left > 0 ? conn_due_wait_ms(c, left) : 0;
        int r = left > 0 ? conn_poll_fd(c->fd, ev, wait) : 0;
        if (r <= 0) {
            if (r == 0) {
                conn_set_timeout_error();
                /* A wait the deadline bounded that ran out is the deadline,
                 * whatever the clock reads a moment later: a poll may return
                 * a fraction of a millisecond early (macOS), and read by the
                 * millisecond clock the head looked idle, so it was closed
                 * with no 408 (http_server_slow_clients, macOS). */
                if ((int64_t)wait >= left) c->read_due_hit = 1;
            }
            n = -1;
            break;
        }
    }
#ifdef _WIN32
    conn_sock_nonblocking(c, 0);
#endif
    return n;
}
#endif

/* A read under c's deadline (conn_read_due_set): it waits no later than the
 * deadline, and no longer than the per-read timeout for the next byte, on a
 * plain socket and through either TLS backend. Past the deadline it fails as
 * a timed-out read does, with read_due_hit set (#3737). */
static int conn_recv_due(HttpConn* c, void* buf, int len) {
    int64_t left = c->read_due_ms - conn_now_ms();
    if (left <= 0) {
        c->read_due_hit = 1;
        conn_set_timeout_error();
        return -1;
    }
    int wait = conn_due_wait_ms(c, left);
    /* The wait ends at the deadline, not at the per-read timeout before it:
     * a timeout of it is the deadline passing (conn_ssl_read_due says why
     * the clock alone does not settle that). */
    int wait_is_due = (int64_t)wait >= left;
    int n;
    if (c->pure_tls) {
        /* The pure server reads a record in as many reads as it takes, each
         * bounded by the socket's timeout only; it is told the deadline as
         * well. The first byte is waited for here, under the per-read
         * timeout, unless the server already holds something to return. */
        n = 0;
        if (pt_server_pending(c->pure_tls) <= 0) {
            int r = conn_poll_fd(c->fd, POLLIN, wait);
            if (r <= 0) {
                if (r == 0) conn_set_timeout_error();
                n = -1;
            }
        }
        if (n == 0) {
            conn_set_recv_timeout(c, wait);
            pt_server_set_read_budget(c->pure_tls, left > INT_MAX ? INT_MAX : (int)left,
                                      c->read_due_base_ms);
            conn_clear_sock_error();   /* the timeout test below reads only this read's */
            n = pt_server_recv(c->pure_tls, buf, len);
            pt_server_set_read_budget(c->pure_tls, 0, 0);
        }
        if (n < 0 && wait_is_due && conn_recv_timed_out()) c->read_due_hit = 1;
    }
#ifdef AETHER_HAS_OPENSSL
    else if (c->ssl) {
        n = conn_ssl_read_due(c, buf, len);
    }
#endif
    else {
#ifndef _WIN32
        conn_set_nonblocking(c, 0);
#endif
        /* A plain recv returns at its first byte, so the receive timeout cut
         * to the deadline bounds it. */
        conn_set_recv_timeout(c, wait);
        conn_clear_sock_error();
        n = (int)recv(c->fd, buf, len, 0);
        if (n < 0 && wait_is_due && conn_recv_timed_out()) c->read_due_hit = 1;
    }
    /* Each branch set read_due_hit where its own wait at the deadline ran
     * out (errno read right after that read, not here, where a TLS error
     * may have left an older EAGAIN); past the deadline by the clock
     * counts too. */
    if (n < 0 && (c->read_due_hit || conn_now_ms() >= c->read_due_ms)) {
        c->read_due_hit = 1;
        conn_set_timeout_error();
    }
    return n;
}

/* Start the body budget of the request whose head was just read (#3737),
 * from the server's limits. */
static void conn_body_budget_start(HttpConn* c, const HttpServerLimits* limits) {
    c->body_timeout_ms = limits->body_timeout_ms;
    c->body_min_rate   = limits->body_min_rate;
    c->body_window_ms  = limits->body_rate_window_ms;
    c->body_left_ms    = limits->body_timeout_ms;
    c->body_got        = 0;
    c->body_timed_out  = 0;
}

/* A read of the current request's body, under its budget (#3737): the
 * client has body_timeout_ms, plus a second for each body_min_rate bytes it
 * has sent, of the server's waiting. Only the time spent here counts: a
 * handler that takes its time between reads does not use up the client's.
 * The per-read idle timeout alone let a client that sent a byte just inside
 * it hold the worker for as long as it liked. What bytes earn is held to
 * the rate window (http_body_budget_credit): a burst's credit kept whole
 * let the trickle after it hold the worker for hours. Once the budget is
 * spent the read fails as a timed-out one does and body_timed_out is set. */
static int conn_recv_body(HttpConn* c, void* buf, int len) {
    if (c->body_timed_out) {
        conn_set_timeout_error();
        return -1;
    }
    if (c->body_timeout_ms <= 0) {
        int n = conn_recv(c, buf, len);
        if (n > 0) c->body_got += n;
        /* A body read that waited out the idle timeout is the client's
         * too: the handler had a body cut short and answered as if it were
         * whole, 200 and all. */
        if (n < 0 && conn_recv_timed_out()) c->body_timed_out = 1;
        return n;
    }
    int64_t budget = c->body_left_ms;
    if (budget <= 0) {
        c->body_timed_out = 1;
        conn_set_timeout_error();
        return -1;
    }
    int64_t t0 = conn_now_ms();
    conn_read_due_set(c, t0 + budget);
    int n = conn_recv(c, buf, len);
    int timed_out = n < 0 && (c->read_due_hit || conn_recv_timed_out());
    conn_read_due_clear(c);
    c->body_left_ms -= conn_now_ms() - t0;
    if (n > 0) {
        int64_t before = c->body_got;
        c->body_got += n;
        if (c->body_min_rate > 0)
            c->body_left_ms = http_body_budget_credit(
                c->body_left_ms,
                c->body_got * 1000 / c->body_min_rate - before * 1000 / c->body_min_rate,
                c->body_window_ms);
    }
    /* Past the budget, or past the idle timeout waiting for the next byte:
     * either way the body did not arrive, and the handler must not answer
     * as if it had. */
    if (timed_out) {
        c->body_timed_out = 1;
        conn_set_timeout_error();
    }
    return n;
}

#ifndef _WIN32
static int64_t conn_now_ms(void);

/* Wait for `c`'s socket to take more bytes (`events` POLLOUT), or for a TLS
 * write that needs a read to finish (POLLIN), for no longer than the send
 * timeout: 1 when it may go on, 0 when the time ran out, -1 on an error.
 *
 * This is what bounds a send on POSIX, not SO_SNDTIMEO (#3257). With the
 * option alone, a blocking send to a client that read nothing for three
 * seconds, under a one second timeout, never failed on Linux: all 96 MB of a
 * test's responses arrived once it read again. A blocking send wakes for any
 * room that frees, and the option times each send(2) afresh. poll(2) reports
 * a socket writable only once a good part of its buffer is free, so a wait
 * here ends when the client has taken next to nothing for that long: the
 * proxy event loop's bound, and nginx's send_timeout. conn_wait_io_ms waits
 * `ms` instead, 0 for no bound. */
static int conn_wait_io_ms(HttpConn* c, short events, int ms) {
    int64_t due = ms > 0 ? conn_now_ms() + ms : 0;
    for (;;) {
        int wait = -1;
        if (due) {
            int64_t left = due - conn_now_ms();
            if (left <= 0) return 0;
            wait = (int)left;
        }
        struct pollfd pfd = { c->fd, events, 0 };
        int r = poll(&pfd, 1, wait);
        if (r > 0) return 1;      /* an error or a hangup: the retry reports it */
        if (r == 0) return 0;
        if (errno != EINTR) return -1;
    }
}

static int conn_wait_io(HttpConn* c, short events) {
    return conn_wait_io_ms(c, events, c->applied_send_timeout_ms);
}
#endif

/* Every one of `len` bytes, or -1: a plain send(2) can take fewer than asked
 * (a signal cuts it short), and every caller here sends a whole response,
 * frame or event (#3108). A send that waits for the client waits no longer
 * than the send timeout without progress, then fails (#3257): on POSIX in
 * conn_wait_io, on Windows by SO_SNDTIMEO, which bounds each blocking send
 * there (conn_apply_send_timeout). */
static int conn_send(HttpConn* c, const void* buf, int len) {
    if (c->pure_tls) {
        return pt_server_send(c->pure_tls, buf, len);
    }
#ifdef AETHER_HAS_OPENSSL
    if (c->ssl) {
#ifdef _WIN32
        int n = SSL_write(c->ssl, buf, len);
        if (n <= 0) return -1;
        return n;
#else
        /* Non-blocking for the write, so a client that stops reading is
         * waited on in conn_wait_io, as a plain one is. A record cut short
         * goes again with the same arguments, which is what OpenSSL asks.
         * No read runs meanwhile: OpenSSL lets one thread at a time use a
         * session. Left so for the writes that follow, until conn_recv
         * (#3285): every read of a TLS connection goes through it, and none
         * is handed on as a bare descriptor (http_response_accept_tunnel
         * refuses TLS). */
        conn_set_nonblocking(c, 1);
        int n;
        for (;;) {
            ERR_clear_error();
            n = SSL_write(c->ssl, buf, len);
            if (n > 0) break;
            int e = SSL_get_error(c->ssl, n);
            short want = e == SSL_ERROR_WANT_WRITE ? POLLOUT
                       : e == SSL_ERROR_WANT_READ  ? POLLIN : 0;
            if (!want || conn_wait_io(c, want) != 1) { n = -1; break; }
        }
        return n;
#endif
    }
#endif
    const char* p = (const char*)buf;
    int sent = 0;
#if defined(__NetBSD__)
    /* NetBSD's send(2) does not take MSG_DONTWAIT on a TCP socket: a send to
     * a client that stopped reading blocked until SO_SNDTIMEO, then again
     * for the rest, so conn_wait_io never bounded it. Non-blocking for the
     * write instead, and blocking again after it. */
    conn_set_nonblocking(c, 1);
#endif
    while (sent < len) {
#ifdef _WIN32
        int n = (int)send(c->fd, p + sent, (size_t)(len - sent), AE_SEND_NOSIGNAL);
        if (n > 0) {
            sent += n;
            continue;
        }
        if (n < 0 && WSAGetLastError() == WSAEINTR) continue;
#else
        int n = (int)send(c->fd, p + sent, (size_t)(len - sent),
                          AE_SEND_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) {
            sent += n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
            conn_wait_io(c, POLLOUT) == 1)
            continue;
#endif
        sent = -1;
        break;
    }
#if defined(__NetBSD__)
    conn_set_nonblocking(c, 0);   /* a descriptor handed on stays as it was */
#endif
    return sent;
}

/* Issue #383 zero-copy helpers. */

/* Coalesce headers + sendfile-emitted body into one TCP segment
 * (or as few as possible) by setting TCP_CORK / TCP_NOPUSH around
 * the header write + body sendfile. Without it, the kernel may
 * push a small headers-only segment immediately and follow with
 * separate body segments — measurable latency hit for small files.
 *
 * The two options are not the same contract, which matters for when the
 * cork is lifted. Clearing TCP_CORK on Linux sends what is queued. Clearing
 * TCP_NOPUSH on Darwin and the BSDs does not: the stack sends it when
 * something else prompts output, and TCP_NODELAY does not prompt it either
 * (measured). So on those platforms the cork is lifted BEFORE the body write
 * and the body write is what pushes headers and body together, which is the
 * coalescing this exists for. See conn_uncork_for_body.
 *
 * No-op on Windows (the fast path doesn't run there) and on
 * platforms without either socket option. Errors are non-fatal:
 * worst case the response still goes out, just less coalesced. */
static void conn_cork(HttpConn* c, int on) {
    if (!c || c->fd < 0) return;
#ifdef _WIN32
    (void)on;
    return;
#else
    int v = on ? 1 : 0;
#  if defined(TCP_CORK)
    setsockopt(c->fd, IPPROTO_TCP, TCP_CORK, (const void*)&v, sizeof(v));
#  elif defined(TCP_NOPUSH)
    setsockopt(c->fd, IPPROTO_TCP, TCP_NOPUSH, (const void*)&v, sizeof(v));
#  else
    (void)v;
#  endif
#endif
}

/* Lift the cork on the stacks where the following write is what pushes.
 *
 * Nothing prompted that write once a connection could be parked instead of
 * read from: a worker used to go straight back to recv() on the same socket
 * and the read path prompted the send, so a sendfile'd file reached the
 * client. A parked connection reads nothing until the client speaks, and the
 * client is waiting for this response, so the bytes sat in the kernel until
 * the connection closed — a 5-second stall for a static file on macOS, and a
 * hung request for any client that waits longer than it does. */
static void conn_uncork_for_body(HttpConn* c) {
#if !defined(_WIN32) && !defined(TCP_CORK) && defined(TCP_NOPUSH)
    conn_cork(c, 0);
#else
    (void)c;
#endif
}

/* Drain `size` bytes from `in_fd` to the connection's socket via
 * sendfile(2). Returns total bytes written on success, or -1 on
 * failure (caller should close the connection — partial sends
 * leave the wire in an inconsistent state for keep-alive).
 *
 * Implemented on Linux, macOS and FreeBSD (AETHER_HTTP_HAS_SENDFILE).
 * Elsewhere it returns -1, but is never reached: sendfile_eligible
 * says no there, and the file is read into the body instead. Never
 * invoked on TLS connections either (sendfile_eligible). */
static long long conn_sendfile_drain(HttpConn* c, int in_fd, long long size) {
    if (!c || c->fd < 0 || in_fd < 0 || size < 0) return -1;
    /* Non-blocking for the drain, and a client that stops reading waited on
     * for no longer than the send timeout, as conn_send waits (#3257). A
     * blocking sendfile was bounded by SO_SNDTIMEO, which a stalled client
     * whose window grew a little at a time never let expire, and then by a
     * five second poll whatever the server's timeout. */
#if defined(__linux__)
    off_t off = 0;
    long long total = 0;
    conn_set_nonblocking(c, 1);
    while (total < size) {
        size_t want = (size_t)(size - total);
        ssize_t n = sendfile(c->fd, in_fd, &off, want);
        if (n > 0) {
            total += n;
            continue;
        }
        if (n < 0) {
            if (errno == EINTR) continue;
            if ((errno == EAGAIN || errno == EWOULDBLOCK) &&
                conn_wait_io(c, POLLOUT) == 1)
                continue;
            total = -1;
            break;
        }
        /* n == 0: EOF on input or kernel said zero. Either way
         * we've sent all that's coming. */
        break;
    }
    conn_set_nonblocking(c, 0);
    return total;
#elif defined(__APPLE__)
    long long total = 0;
    conn_set_nonblocking(c, 1);
    while (total < size) {
        off_t len = (off_t)(size - total);
        int rc = sendfile(in_fd, c->fd, (off_t)total, &len, NULL, 0);
        /* macOS sendfile writes `len` bytes regardless of return
         * code; len is updated to the actual count. EINTR /
         * EAGAIN: partial; loop. Other errors: abort. */
        if (len > 0) total += (long long)len;
        if (rc == 0) break;
        if (errno == EINTR) continue;
        if ((errno == EAGAIN || errno == EWOULDBLOCK) &&
            conn_wait_io(c, POLLOUT) == 1)
            continue;
        total = -1;
        break;
    }
    conn_set_nonblocking(c, 0);
    return total;
#elif defined(__FreeBSD__)
    long long total = 0;
    conn_set_nonblocking(c, 1);
    while (total < size) {
        off_t sbytes = 0;
        /* nbytes 0 means "to the end of the file" to FreeBSD, which the
         * loop condition keeps from being asked for. */
        int rc = sendfile(in_fd, c->fd, (off_t)total, (size_t)(size - total),
                          NULL, &sbytes, 0);
        /* sbytes counts what went out even when the call fails with
         * EAGAIN (a non-blocking socket that filled), EBUSY or EINTR. */
        if (sbytes > 0) total += (long long)sbytes;
        if (rc == 0) {
            /* Success with nothing sent: the file ended early (it
             * shrank since the fstat). Stop rather than spin; the
             * caller sees the short count. */
            if (sbytes == 0) break;
            continue;
        }
        if (errno == EINTR || errno == EBUSY) continue;
        if ((errno == EAGAIN || errno == EWOULDBLOCK) &&
            conn_wait_io(c, POLLOUT) == 1)
            continue;
        total = -1;
        break;
    }
    conn_set_nonblocking(c, 0);
    return total;
#else
    /* Windows / other: no implementation; see sendfile_eligible. */
    (void)c; (void)in_fd; (void)size;
    return -1;
#endif
}

/* Returns 1 if the connection + request can take the sendfile fast
 * path: a platform conn_sendfile_drain implements, cleartext (no TLS),
 * HTTP/1.1 (no h2 stream), and no Range request (slice-aware sendfile
 * is v2). Saying yes where there is no drain sent the headers and then
 * nothing: the caller has no way back once headers are on the wire. */
static int sendfile_eligible(HttpConn* c, HttpRequest* req) {
#ifndef AETHER_HTTP_HAS_SENDFILE
    (void)c; (void)req;
    return 0;
#else
    if (!c) return 0;
    if (c->pure_tls) return 0;
#ifdef AETHER_HAS_OPENSSL
    if (c->ssl) return 0;
#endif
    if (c->is_h2) return 0;
    if (req && req->header_keys && req->header_values) {
        for (int i = 0; i < req->header_count; i++) {
            if (req->header_keys[i] &&
                strcasecmp(req->header_keys[i], "Range") == 0) {
                return 0;
            }
        }
    }
    return 1;
#endif
}

/* A file http_serve_file staged on `res` (sendfile_fd), read into its body
 * and closed: what a connection that cannot take sendfile gets, and what
 * the proxy event loop always does with one, since it sends from memory
 * (#3214). The 2 GiB cap is conservative: buffered bodies above that are
 * unusual for static serves and would memory-press a runtime that doesn't
 * intend the cost. The fast path (sendfile) has no such limit. */
static void response_load_staged_file(HttpServerResponse* res) {
    if (res->sendfile_fd < 0) return;
    long long size = res->sendfile_size;
    if (size >= 0 && size <= (long long)0x7FFFFFFF) {
        /* Cap-aware (#343): file size is OS-supplied and
         * unbounded from the plugin host's perspective; gate via
         * the caps allocator. The matching free in
         * http_server_response_free passes res->body_cap. */
        size_t buf_cap = (size_t)size + 1;
        char* buf = (char*)aether_caps_malloc(buf_cap);
        if (buf) {
            size_t total = 0;
#ifndef _WIN32
            lseek(res->sendfile_fd, 0, SEEK_SET);
            while (total < (size_t)size) {
                ssize_t n = read(res->sendfile_fd, buf + total,
                                 (size_t)size - total);
                if (n <= 0) break;
                total += (size_t)n;
            }
#endif
            if (total == (size_t)size) {
                buf[size] = '\0';
                aether_caps_free(res->body, res->body_cap);
                res->body = buf;
                res->body_length = (size_t)size;
                res->body_cap = buf_cap;
            } else {
                aether_caps_free(buf, buf_cap);
            }
        }
    }
#ifndef _WIN32
    close(res->sendfile_fd);
#endif
    res->sendfile_fd = -1;
}

/* `res` as the bytes that go on the wire, into *buf (grown as needed).
 * RFC 9110 section 9.3.2: a HEAD response carries the headers the GET would
 * have carried and no body. Sending one desynchronises a persistent
 * connection, the client reads those bytes as the start of the next
 * response. Shared by the worker path and the proxy event loop (#3214). */
static char* response_serialize_wire(HttpRequest* req, HttpServerResponse* res,
                                     char** buf, size_t* cap, size_t* out_len) {
    int head_only = req && req->method && strcmp(req->method, "HEAD") == 0;
    char*  body     = res->body;
    size_t body_len = res->body_length;
    if (head_only) { res->body = NULL; res->body_length = 0; }
    char* out = http_response_serialize_into(res, buf, cap, out_len);
    if (head_only) { res->body = body; res->body_length = body_len; }
    return out;
}

/* Send `res` to `conn`. When res->sendfile_fd is set AND the
 * request/connection is sendfile-eligible, takes the zero-copy
 * path: serialize headers only (body is NULL on this path), cork
 * the socket, conn_send the headers, sendfile the body, uncork.
 * On ineligibility, reads the fd into res->body first then falls
 * through to the buffered serialize+send. Either way, owns and
 * closes the fd before returning.
 *
 * Returns 1 when the caller should force-close the connection
 * (sendfile partial-write, header-send failure, etc.); 0 when the
 * connection is safe to keep alive.
 *
 * Once the fast path has sent the headers, the response is committed:
 * whatever happens to the body, nothing else may go on the wire. A
 * buffered send after them would put a second status line and header
 * block where the client is reading the body, with the body itself
 * missing, since it was never loaded (the fd path's body is NULL). */
static int send_response_with_optional_sendfile(HttpConn* conn,
                                                HttpServerResponse* res,
                                                HttpRequest* req) {
    if (!conn || !res) return 0;

    int force_close = 0;
    /* Set once the fast path has put anything on the wire: the buffered
     * send below must not run after it, whether the body made it or not. */
    int committed = 0;
    /* RFC 9110 section 9.3.2: a HEAD response carries the headers the GET
     * would have carried and no body. Sending one desynchronises a
     * persistent connection, the client reads those bytes as the start of
     * the next response. */
    int head_only = req && req->method && strcmp(req->method, "HEAD") == 0;

    if (head_only && res->sendfile_fd >= 0) {
        close(res->sendfile_fd);
        res->sendfile_fd = -1;
    }

    if (res->sendfile_fd >= 0 && sendfile_eligible(conn, req)) {
        size_t resp_len = 0;
        /* Serialize headers only — body is NULL on the fd path. */
        char* hdrs = http_response_serialize_len(res, &resp_len);
        if (hdrs) {
            conn_cork(conn, 1);
            int header_send = conn_send(conn, hdrs, (int)resp_len);
            free(hdrs);
            /* A failed conn_send may still have sent part of the headers,
             * so the response is committed either way. */
            committed = 1;
            if (header_send < 0) {
                close(res->sendfile_fd);
                res->sendfile_fd = -1;
                force_close = 1;
            } else {
                conn_uncork_for_body(conn);
                long long sent = conn_sendfile_drain(conn, res->sendfile_fd,
                                                    res->sendfile_size);
                conn_cork(conn, 0);
                close(res->sendfile_fd);
                res->sendfile_fd = -1;
                if (sent != res->sendfile_size) {
                    /* Bytes written ≠ Content-Length — the response
                     * is cut short and cannot be finished or followed
                     * on this connection. Close it. */
                    force_close = 1;
                }
            }
        } else {
            /* No headers to send: nothing went out, so the buffered
             * path can still answer, from the file read into memory. */
            response_load_staged_file(res);
        }
    } else if (res->sendfile_fd >= 0) {
        /* Ineligible: read the fd into res->body before serializing. */
        response_load_staged_file(res);
    }

    if (!committed) {
        char*  buf = NULL;
        size_t cap = 0, resp_len = 0;
        /* A send that failed, the send timeout among the ways (#3257), left
         * the response cut short: the connection cannot carry another. */
        if (!response_serialize_wire(req, res, &buf, &cap, &resp_len) ||
            conn_send(conn, buf, (int)resp_len) < 0)
            force_close = 1;
        free(buf);
    }

    return force_close;
}

static int64_t conn_now_ms(void);

/* The longest a refused connection keeps reading after its answer is out,
 * and the longest it waits for the next bytes before deciding the client has
 * stopped sending. See conn_linger. */
#define HTTP_LINGER_MAX_MS  2000
#define HTTP_LINGER_IDLE_MS 500
/* The bound for a connection refused before anything of it was read (one
 * address past its limit, #3750), as the proxy event loop's for its own
 * (EV_LINGER_FULL_MS): such a client can open one after another, and each
 * held a worker for up to HTTP_LINGER_MAX_MS. */
#define HTTP_LINGER_FULL_MS 500

/* Close in stages, as RFC 9112 9.6 asks of a server that stops reading a
 * request part-way. A refusal (413, 414, 431, a framing 400) goes out while
 * the client may still be writing the rest of that request. Closing with
 * those bytes unread makes the kernel answer them with a reset, and a reset
 * can destroy the refusal before the client reads it: Windows discards what
 * the client had received but not yet read, so an upload refused with 413
 * reached a Windows client as "connection reset" and no status at all.
 *
 * Half-closing sends the answer with a FIN behind it; then reading and
 * discarding until the client closes, stops sending for HTTP_LINGER_IDLE_MS,
 * or HTTP_LINGER_MAX_MS has passed, leaves nothing unread for the kernel to
 * reset over while the client is still catching up. Bounded both ways so a
 * client that never stops costs a worker two seconds, not the idle timeout;
 * `max_ms` a shorter bound, 0 for that one. */
static void conn_linger(int fd, int max_ms) {
#ifdef _WIN32
    shutdown(fd, SD_SEND);
#else
    shutdown(fd, SHUT_WR);
#endif
    int64_t deadline = conn_now_ms() + (max_ms > 0 ? max_ms : HTTP_LINGER_MAX_MS);
    char scratch[4096];
    for (;;) {
        int64_t left = deadline - conn_now_ms();
        if (left <= 0) break;
        int wait_ms = left < HTTP_LINGER_IDLE_MS ? (int)left : HTTP_LINGER_IDLE_MS;
#if !defined(_WIN32)
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        if (poll(&pfd, 1, wait_ms) <= 0) break;
#else
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        struct timeval tv = { .tv_sec = wait_ms / 1000,
                              .tv_usec = (wait_ms % 1000) * 1000 };
        if (select(fd + 1, &rfds, NULL, NULL, &tv) <= 0) break;
#endif
        if (recv(fd, scratch, (int)sizeof(scratch), 0) <= 0) break;
    }
}

#ifdef AETHER_HAS_OPENSSL
/* Send the session's close_notify and free it. Best effort: the result is
 * not looked at, the descriptor closes next, and a half-closed peer is not
 * the server's problem. A TLS write may have left the socket non-blocking
 * (#3285): the close_notify then waits for room as a write does, for the
 * send timeout (the linger bound when none is set), rather than being
 * dropped when the send buffer is full, which a strict client reads as the
 * response cut off. */
static void conn_tls_close(HttpConn* c) {
#ifndef _WIN32
    int ms = c->applied_send_timeout_ms > 0 ? c->applied_send_timeout_ms
                                            : HTTP_LINGER_MAX_MS;
    for (;;) {
        ERR_clear_error();
        int r = SSL_shutdown(c->ssl);
        if (r >= 0 || !c->nonblocking ||
            SSL_get_error(c->ssl, r) != SSL_ERROR_WANT_WRITE ||
            conn_wait_io_ms(c, POLLOUT, ms) != 1)
            break;
    }
#else
    SSL_shutdown(c->ssl);
#endif
    SSL_free(c->ssl);
    c->ssl = NULL;
}
#endif

static void conn_close(HttpConn* c) {
    if (c->pure_tls) {
        pt_server_close(c->pure_tls);
        c->pure_tls = NULL;
        /* The TLS connection owned and closed this descriptor. It may
         * already have been reused by another thread. */
        c->fd = -1;
    }
#ifdef AETHER_HAS_OPENSSL
    if (c->ssl) conn_tls_close(c);
#endif
    if (c->fd >= 0) {
        if (c->linger_on_close) conn_linger(c->fd, c->linger_max_ms);
        close(c->fd);
        c->fd = -1;
    }
    /* The address's count goes down once the connection is gone, its
     * linger over: a client whose refusals linger holds that many
     * connections meanwhile, as it held them before (#3750). */
    if (c->ip_server) http_server_ip_release(c->ip_server, &c->ip);
    /* The program hears that the connection is gone, once. */
    if (c->ip_server && c->conn_id && c->ip_server->on_conn_close)
        c->ip_server->on_conn_close(c->conn_id, c->ip_server->on_conn_close_ud);
    c->conn_id = 0;
    if (c->buf) {
        /* Cap-aware (#343): the per-connection read buffer is grown
         * via conn_buf_ensure (caps_realloc) and freed only here; its
         * exact size lives in c->buf_cap at both sites. Request sizes
         * drive the growth, so route it through the caps allocator. */
        aether_caps_free(c->buf, (size_t)c->buf_cap);
        c->buf = NULL;
        c->buf_cap = 0;
        c->read_pos = 0;
        c->write_pos = 0;
    }
    /* A request the proxy event loop handed over that no worker reached:
     * the pool closes what it queued when it shuts down (#3230). */
    if (c->pending_req) {
        http_request_free(c->pending_req);
        http_server_response_free(c->pending_res);
        c->pending_req = NULL;
        c->pending_res = NULL;
    }
}

/* Compact the read buffer: shift unconsumed bytes [read_pos,
 * write_pos) down to position 0 so the tail is available for a
 * fresh recv. Cheap when read_pos is large relative to write_pos. */
static void conn_buf_compact(HttpConn* c) {
    if (c->read_pos == 0) return;
    int unread = c->write_pos - c->read_pos;
    if (unread > 0) {
        memmove(c->buf, c->buf + c->read_pos, (size_t)unread);
    }
    c->write_pos = unread;
    c->read_pos = 0;
}

/* Give back a read buffer grown past HTTP_RX_KEEP_MAX for one request (a
 * chunked body is decoded in it, up to the server's chunked body limit), once that
 * request is done: back to its first size when what is left in it (the next
 * request, pipelined) fits. Kept, it pinned the largest body for as long as
 * the connection stayed open, parked included, where a pooled client
 * connection keeps at most HTTP_RX_KEEP_MAX (#3262). */
static void conn_buf_trim(HttpConn* c) {
    if (!c->buf || c->buf_cap <= (int)HTTP_RX_KEEP_MAX) return;
    conn_buf_compact(c);
    if (c->write_pos + 1 > HTTP_CONN_BUF_CAP) return;
    char* nb = (char*)aether_caps_realloc(c->buf, (size_t)c->buf_cap,
                                          (size_t)HTTP_CONN_BUF_CAP);
    if (!nb) return;
    c->buf = nb;
    c->buf_cap = HTTP_CONN_BUF_CAP;
}

/* Grow the read buffer to at least the given capacity. */
static int conn_buf_ensure(HttpConn* c, int needed) {
    if (c->buf_cap >= needed) return 0;
    int new_cap = c->buf_cap > 0 ? c->buf_cap : HTTP_CONN_BUF_CAP;
    while (new_cap < needed) new_cap *= 2;
    /* Cap-aware (#343): old size is the prior c->buf_cap (0 on the
     * first grow from NULL); the matching free in conn_close passes
     * the same c->buf_cap. On cap-exceed caps_realloc returns NULL
     * and leaves the original buffer intact, which the NULL-check
     * below preserves. */
    char* nb = (char*)aether_caps_realloc(c->buf, (size_t)c->buf_cap,
                                          (size_t)new_cap);
    if (!nb) return -1;
    c->buf = nb;
    c->buf_cap = new_cap;
    return 0;
}

#ifdef AETHER_HAS_OPENSSL
/* ALPN selection callback (#260 Tier 2 — HTTP/2). The peer sends a
 * length-prefixed list of protocols it supports; we walk it and pick
 * the first one we recognise from our preference order
 * (h2 → http/1.1).
 *
 * Wire format per RFC 7301: a sequence of <len:u8><proto-name:bytes>
 * tuples. SSL_select_next_proto handles the parse for us; we just
 * supply our preference list in the same wire shape.
 *
 * `arg` is the HttpServer* registered when the SSL_CTX was created;
 * we honour its h2_enabled flag so a server that hasn't opted into
 * h2 always selects http/1.1 even when the peer offers h2. */
static int aether_alpn_select_cb(SSL* ssl,
                                 const unsigned char** out,
                                 unsigned char* outlen,
                                 const unsigned char* in,
                                 unsigned int inlen,
                                 void* arg) {
    (void)ssl;
    HttpServer* server = (HttpServer*)arg;

    /* Wire-format ALPN advertisement, h2 first when the server
     * enabled it. Each entry is <length:u8><name:bytes>. */
    static const unsigned char alpn_h2_first[] = {
        2, 'h', '2',
        8, 'h', 't', 't', 'p', '/', '1', '.', '1'
    };
    static const unsigned char alpn_http11_only[] = {
        8, 'h', 't', 't', 'p', '/', '1', '.', '1'
    };
    const unsigned char* prefs;
    unsigned int prefs_len;
    if (server && server->h2_enabled) {
        prefs = alpn_h2_first;
        prefs_len = sizeof(alpn_h2_first);
    } else {
        prefs = alpn_http11_only;
        prefs_len = sizeof(alpn_http11_only);
    }

    /* SSL_select_next_proto returns OPENSSL_NPN_NEGOTIATED on a hit
     * and OPENSSL_NPN_NO_OVERLAP otherwise. The function still writes
     * a fallback proto into *out / *outlen when there's no overlap;
     * we treat that case as a hard failure so the handshake aborts —
     * better to fail loudly than to silently downgrade the
     * negotiation against the client's preferences. */
    int rc = SSL_select_next_proto((unsigned char**)out, outlen,
                                   prefs, prefs_len, in, inlen);
    if (rc == OPENSSL_NPN_NEGOTIATED) return SSL_TLSEXT_ERR_OK;
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}

/* TLS-wrap an accepted fd. Returns 0 on success (conn->ssl set), -1 on
 * handshake failure (caller should close conn->fd and discard).
 * After the handshake, queries the negotiated ALPN protocol so the
 * connection knows whether to drive HTTP/1.1 or HTTP/2 on the wire. */
static int conn_tls_accept(HttpConn* conn, SSL_CTX* ctx, int64_t due_ms) {
    SSL* ssl = SSL_new(ctx);
    if (!ssl) return -1;
    const char* kx_why = NULL;
    if (aether_tls_kx_apply(ssl, aether_tls_kx_policy_server(), &kx_why) != 0) {
        /* Refused rather than served without the policy: an OpenSSL with no
         * ML-KEM cannot keep one, and the client sees the handshake fail. */
        SSL_free(ssl);
        return -1;
    }
    if (SSL_set_fd(ssl, conn->fd) != 1) {
        SSL_free(ssl);
        return -1;
    }
    int r;
    if (!due_ms) {
        r = SSL_accept(ssl);
    } else {
        /* An absolute deadline on the whole handshake (#3737). A blocking
         * SSL_accept waits for each record however slowly it arrives, each
         * byte inside the per-read timeout, so a client that sent its
         * ClientHello a byte at a time held this worker for as long as it
         * liked. Non-blocking, every wait on the client is a poll no longer
         * than what is left of the deadline, nor than the idle timeout. */
        int idle = conn->applied_recv_timeout_ms > 0 ? conn->applied_recv_timeout_ms : 0;
        conn_sock_nonblocking(conn, 1);
        for (;;) {
            r = SSL_accept(ssl);
            if (r > 0) break;
            int e = SSL_get_error(ssl, r);
            short ev;
            if (e == SSL_ERROR_WANT_READ) ev = POLLIN;
            else if (e == SSL_ERROR_WANT_WRITE) ev = POLLOUT;
            else break;
            int64_t left = due_ms - conn_now_ms();
            if (left <= 0) { r = -1; break; }
            int wait = (idle > 0 && (int64_t)idle < left) ? idle
                     : (left > INT_MAX ? INT_MAX : (int)left);
            if (conn_poll_fd(conn->fd, ev, wait) <= 0) { r = -1; break; }
        }
#ifdef _WIN32
        conn_sock_nonblocking(conn, 0);   /* SSL_write on Windows blocks */
#endif
    }
    if (r <= 0) {
        /* Handshake failed — peer probably spoke plain HTTP at a TLS
         * port, or sent an unsupported cipher. Drain OpenSSL's error
         * queue so the next handshake on this thread starts clean. */
        ERR_clear_error();
        SSL_free(ssl);
        return -1;
    }
    conn->ssl = ssl;

    /* Detect h2 negotiation. SSL_get0_alpn_selected returns the proto
     * name + length via out-pointers; len==0 means no ALPN was used
     * (peer didn't offer the extension), in which case we stay on
     * HTTP/1.1 by default. */
    const unsigned char* alpn = NULL;
    unsigned int alpn_len = 0;
    SSL_get0_alpn_selected(ssl, &alpn, &alpn_len);
    if (alpn_len == 2 && alpn && alpn[0] == 'h' && alpn[1] == '2') {
        conn->is_h2 = 1;
    }
    return 0;
}

/* OpenSSL global init — called once on first http_server_set_tls. The
 * defaults (TLS 1.2 minimum, all known ciphers) match the existing
 * client-side context in std/net/aether_http.c. */
static void server_openssl_init_once(void) {
    /* aether_once (#3680): two servers given TLS on two threads at once ran
     * the library's init twice, and one went on before it was done. */
    static aether_once_t once = AETHER_ONCE_INIT;
    if (!aether_once_begin(&once)) return;
    SSL_library_init();
    SSL_load_error_strings();
    OpenSSL_add_all_algorithms();
    aether_once_done(&once);
}

/* Security level 2 at least on the server context too (#3312), as
 * std/net/aether_http.c does for the client: a certificate with an RSA key
 * under 2048 bits (or an EC key under 224) is refused when it is loaded,
 * on every distribution, as the pure-Aether backend refuses it. A system
 * set higher stays higher. */
static void server_tls_min_security_level(SSL_CTX* ctx) {
#if !defined(LIBRESSL_VERSION_NUMBER) || LIBRESSL_VERSION_NUMBER >= 0x3060000fL
    if (SSL_CTX_get_security_level(ctx) < 2) SSL_CTX_set_security_level(ctx, 2);
#else
    (void)ctx;
#endif
}
#endif

// Portable case-insensitive substring search (strcasestr is a GNU extension)
static const char* http_strcasestr(const char* haystack, const char* needle) {
    if (!needle || !*needle) return haystack;
    size_t nlen = strlen(needle);
    for (; *haystack; haystack++) {
        if (tolower((unsigned char)*haystack) == tolower((unsigned char)*needle)) {
            size_t i;
            for (i = 1; i < nlen; i++) {
                if (tolower((unsigned char)haystack[i]) != tolower((unsigned char)needle[i]))
                    break;
            }
            if (i == nlen) return haystack;
        }
    }
    return NULL;
}

/* Read and set by whichever thread makes a server or a client first, so
 * atomic. Two threads that both find it clear both start Winsock, which
 * counts its starts; neither goes on before its own start has returned. */
static _Atomic int http_server_initialized = 0;

static void http_server_init(void) {
    if (http_server_initialized) return;
    #ifdef _WIN32
    WSADATA wsa_data;
    WSAStartup(MAKEWORD(2, 2), &wsa_data);
    #endif
    http_server_initialized = 1;
}

#if defined(_WIN32)
/* The accept loop's wake on Windows, as the wake pipe is on POSIX: a UDP
 * socket bound to loopback and connected to its own address, so one byte
 * a stop sends to it makes it readable, and the loop's WSAPoll on it and
 * the listening socket returns at once. Windows has no pipe a WSAPoll can
 * wait on. Not inherited by children, non-blocking so the loop drains it
 * without waiting. -1 when it cannot be made: the loop then sees a stop at
 * its one-second timeout. */
static int http_wake_socket_open(void) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return -1;
    SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    int alen = (int)sizeof a;
    u_long nonblocking = 1;
    if (bind(s, (struct sockaddr*)&a, (int)sizeof a) != 0 ||
        getsockname(s, (struct sockaddr*)&a, &alen) != 0 ||
        connect(s, (struct sockaddr*)&a, (int)sizeof a) != 0 ||
        ioctlsocket(s, FIONBIO, &nonblocking) != 0) {
        closesocket(s);
        return -1;
    }
    return (int)s;
}
#endif

HttpServer* http_server_create(int port) {
    http_server_init();

    HttpServer* server = (HttpServer*)calloc(1, sizeof(HttpServer));
    server->port = port;
    server->host = strdup("0.0.0.0");
    server->socket_fd = -1;
    server->is_running = 0;
    server->routes = NULL;
    server->middleware_chain = NULL;
    server->max_connections = 1000;
    server->keep_alive_timeout = 30;
    server->scheduler = NULL;
    server->handler_actor = NULL;
    server->send_fn = NULL;
    server->spawn_fn = NULL;
    server->release_fn = NULL;
    server->step_fn = NULL;
    server->park_lot = NULL;
    server->evloop = NULL;
    pthread_mutex_init(&server->evloop_lock, NULL);
    server->conn_pool = NULL;
    server->accept_poller.fd = -1;
    server->accept_poller.backend_data = NULL;
    server->multi_accept = 0;
    server->accept_thread_count = 0;
    server->accept_threads = NULL;
    server->accept_listen_fds = NULL;
    server->accept_pollers = NULL;
    server->tls_enabled = 0;
    server->tls_ctx = NULL;
    server->is_pure_tls = 0;
    server->tls_cert_pem = NULL;
    server->tls_key_pem = NULL;
    server->pure_creds = NULL;
    server->h2_enabled = 0;
    /* HTTP/1.1 is persistent by default (RFC 9112 section 9.3), and a proxy
     * or client that dials this server pays a handshake per request when it
     * is not: the load balancer measured 3.7x behind nginx with 8% of
     * requests dropped mid-response, entirely from connection churn (#1653).
     * A client that asks for `Connection: close` still gets close, and the
     * response path refuses to keep a connection whose body has no definite
     * length. 0 = unlimited requests, 0 = the 30s idle default. */
    server->keep_alive_enabled = 1;
    server->keep_alive_max = 0;
    http_server_limits_default(&server->limits);
    server->response_transformer_chain = NULL;
    server->ready_check = NULL;
    server->ready_check_user_data = NULL;
    atomic_init(&server->inflight_connections, 0);
    atomic_init(&server->actor_refs, 1);   /* the owner's, for http_server_free */
    atomic_init(&server->actor_active, 0);
    atomic_init(&server->loop_plan_gen, 0);
    pthread_mutex_init(&server->live_lock, NULL);
    pthread_mutex_init(&server->tls_lock, NULL);
    pthread_mutex_init(&server->tls_config_lock, NULL);
    pthread_mutex_init(&server->ip_lock, NULL);
    pthread_mutex_init(&server->run_lock, NULL);
    pthread_cond_init(&server->run_done, NULL);
    server->serving = 0;
    server->server_tids = NULL;
    server->server_tid_count = 0;
    server->server_tid_cap = 0;
    server->live_fds = NULL;
    server->live_count = 0;
    server->live_cap = 0;
    atomic_init(&server->stopping, 0);
    server->wake_fds[0] = server->wake_fds[1] = -1;
#if !defined(_WIN32) && !defined(__wasi__)
    /* #3046: close-on-exec as it is made, with no fork in between where
     * pipe2 is missing (it was set by fcntl after pipe(), unlocked). */
    if (aether_pipe_cloexec(server->wake_fds) == 0) {
        for (int i = 0; i < 2; i++) {
            int fl = fcntl(server->wake_fds[i], F_GETFL, 0);
            if (fl >= 0) fcntl(server->wake_fds[i], F_SETFL, fl | O_NONBLOCK);
        }
    } else {
        server->wake_fds[0] = server->wake_fds[1] = -1;
    }
#elif defined(_WIN32)
    server->wake_fds[0] = http_wake_socket_open();
    server->wake_fds[1] = http_wake_socket_open();
#endif
    server->request_hook_chain = NULL;
    server->sse_routes = NULL;
    server->ws_routes = NULL;

    return server;
}

/* Multi-accept (#3194). It used to be a bare struct field nothing could set
 * from Aether or the header. */
const char* http_server_set_multi_accept_raw(HttpServer* server, int on) {
    if (!server) return "server is null";
#ifndef AETHER_REUSEPORT_LB
    (void)on;
    return "multi-accept needs a kernel that spreads connections across SO_REUSEPORT "
           "listeners (Linux, DragonFly, or FreeBSD's SO_REUSEPORT_LB), which this platform "
           "does not have";
#else
    server->multi_accept = on ? 1 : 0;
    return "";
#endif
}

const char* http_server_set_keepalive_raw(HttpServer* server,
                                          int enabled,
                                          int max_requests,
                                          int64_t idle_ns) {
    if (!server) return "server is null";
    server->keep_alive_enabled = enabled ? 1 : 0;
    server->keep_alive_max = max_requests < 0 ? 0 : max_requests;
    /* Storage is ms-granular (the keepalive poll/timeout paths run
     * in ms). Sub-ms keepalive intervals would be silly; round down
     * to ms here so we don't carry false precision. */
    int64_t idle_ms = idle_ns / 1000000LL;
    if (idle_ms < 0) idle_ms = 0;
    if (idle_ms > INT_MAX) idle_ms = INT_MAX;
    /* 0 is the default, as it always was; the limit lives with the others
     * (#3750). */
    server->limits.idle_timeout_ms = idle_ms > 0 ? (int)idle_ms : HTTP_DEFAULT_IDLE_TIMEOUT_MS;
    return "";
}

/* The cap every WebSocket this server upgrades starts with (#3739). A
 * handle read after the change gets the new cap; one already upgraded
 * keeps the cap it was given. */
const char* http_server_set_ws_max_message_raw(HttpServer* server, int64_t max_bytes) {
    if (!server) return "server is null";
    if (max_bytes <= 0) return "max message must be positive";
    if ((uint64_t)max_bytes > (uint64_t)HTTP_WS_MAX_MESSAGE_LIMIT)
        return "max message is past the 2 GiB a message length can report";
    server->limits.ws_max_message = (size_t)max_bytes;
    return "";
}

/* The largest request body http_request_body buffers (#3740). */
const char* http_server_set_max_body_raw(HttpServer* server, int64_t max_bytes) {
    if (!server) return "server is null";
    if (max_bytes <= 0) return "max body must be positive";
    server->limits.max_body = max_bytes;
    return "";
}

/* The longest a request head may take from its first byte (#3737). Stored
 * in ms, as the receive paths count; a value under 1 ms rounds up to 1 so
 * it is not mistaken for 0, which turns the bound off. */
const char* http_server_set_head_timeout_raw(HttpServer* server, int64_t timeout_ns) {
    if (!server) return "server is null";
    if (timeout_ns < 0) return "head timeout must not be negative";
    int64_t ms = timeout_ns / 1000000LL;
    if (timeout_ns > 0 && ms == 0) ms = 1;
    if (ms > INT_MAX) ms = INT_MAX;
    server->limits.head_timeout_ms = (int)ms;
    return "";
}

/* A timeout in ns as the limits store it, in ms: under 1 ms rounds up to 1
 * so it is not taken for 0, which turns the bound off. */
static int limits_timeout_ms(int64_t timeout_ns) {
    int64_t ms = timeout_ns / 1000000LL;
    if (timeout_ns > 0 && ms == 0) ms = 1;
    if (ms > INT_MAX) ms = INT_MAX;
    return (int)ms;
}

/* The body's budget (#3737): the server waits on a client for its body no
 * longer than `timeout_ns`, plus a second for each `min_rate` bytes it has
 * received. 0 for the timeout turns the bound off; 0 for the rate makes the
 * timeout an absolute bound on the wait. */
const char* http_server_set_body_timeout_raw(HttpServer* server, int64_t timeout_ns,
                                             int64_t min_rate) {
    if (!server) return "server is null";
    if (timeout_ns < 0) return "body timeout must not be negative";
    if (min_rate < 0) return "body minimum rate must not be negative";
    if (min_rate > INT_MAX) return "body minimum rate is past 2 GiB a second";
    server->limits.body_timeout_ms = limits_timeout_ms(timeout_ns);
    server->limits.body_min_rate = (int)min_rate;
    return "";
}

/* The window over which the body's minimum rate is held (#3737); 0 keeps
 * every byte's credit (http_body_budget_credit). */
const char* http_server_set_body_rate_window_raw(HttpServer* server, int64_t window_ns) {
    if (!server) return "server is null";
    if (window_ns < 0) return "body rate window must not be negative";
    server->limits.body_rate_window_ms = limits_timeout_ms(window_ns);
    return "";
}

/* The longest a TLS handshake may take as a whole (#3737); 0 leaves only the
 * idle timeout on each of its reads. */
const char* http_server_set_tls_handshake_timeout_raw(HttpServer* server, int64_t timeout_ns) {
    if (!server) return "server is null";
    if (timeout_ns < 0) return "TLS handshake timeout must not be negative";
    server->limits.tls_handshake_timeout_ms = limits_timeout_ms(timeout_ns);
    return "";
}

/* How long an HTTP/2 connection may live (#3738): past it the server sends
 * GOAWAY and closes once its streams finish, no later than the idle timeout
 * after. 0 for no bound. */
const char* http_server_set_h2_max_age_raw(HttpServer* server, int64_t timeout_ns) {
    if (!server) return "server is null";
    if (timeout_ns < 0) return "HTTP/2 connection age must not be negative";
    server->limits.h2_max_age_ms = limits_timeout_ms(timeout_ns);
    return "";
}

/* The proxy event loop's connection bound (#3750); 0 for its default, read
 * when the loop starts (http_evloop_max_connections). */
const char* http_server_set_loop_max_connections_raw(HttpServer* server, int max_connections) {
    if (!server) return "server is null";
    if (max_connections < 0) return "the event loop's connection bound must not be negative";
    server->limits.loop_max_connections = max_connections;
    return "";
}

/* The parking lot's bound (#3750); 0 for the default, read when the lot is
 * made as the server starts. */
const char* http_server_set_park_max_connections_raw(HttpServer* server, int max_connections) {
    if (!server) return "server is null";
    if (max_connections < 0) return "the parking lot's bound must not be negative";
    server->limits.park_max_connections = max_connections;
    return "";
}

/* The per-address limit (#3750); 0 for none, the default. */
const char* http_server_set_max_connections_per_ip_raw(HttpServer* server, int max_connections,
                                                       int ipv6_prefix) {
    if (!server) return "server is null";
    if (max_connections < 0) return "the per-address limit must not be negative";
    if (ipv6_prefix < 1 || ipv6_prefix > 128) return "the IPv6 prefix must be 1 to 128 bits";
    server->limits.max_connections_per_ip = max_connections;
    server->limits.per_ip_ipv6_prefix = ipv6_prefix;
    return "";
}

/* ---- connections per client address (#3750) ----
 *
 * A count for each address that holds a connection, in a chained table of
 * HTTP_IP_BUCKETS buckets under ip_lock; a node goes when its count does.
 * Shared by the worker path and the proxy event loop, which hand
 * connections to each other. */
#define HTTP_IP_BUCKETS 1024

typedef struct HttpIpNode {
    unsigned char      key[16];
    int                count;
    struct HttpIpNode* next;
} HttpIpNode;

/* The address `fd`'s peer counts as: an IPv4 address as an IPv4-mapped IPv6
 * one, an IPv6 address cut to `prefix` bits, since one host usually holds a
 * whole /64 and could otherwise open a connection from each address in it.
 * -1 when the peer has no IP address. */
static int ip_key_of_fd(int fd, int prefix, unsigned char key[16]) {
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    if (getpeername(fd, (struct sockaddr*)&ss, &len) != 0) return -1;
    memset(key, 0, 16);
    if (ss.ss_family == AF_INET) {
        key[10] = key[11] = 0xff;
        memcpy(key + 12, &((struct sockaddr_in*)&ss)->sin_addr, 4);
        return 0;
    }
    if (ss.ss_family != AF_INET6) return -1;
    const unsigned char* a = (const unsigned char*)&((struct sockaddr_in6*)&ss)->sin6_addr;
    memcpy(key, a, 16);
    static const unsigned char mapped[12] = { 0,0,0,0, 0,0,0,0, 0,0,0xff,0xff };
    if (memcmp(a, mapped, 12) == 0) return 0;   /* an IPv4 client, whole */
    for (int bit = prefix; bit < 128; bit++) key[bit / 8] &= (unsigned char)~(0x80u >> (bit % 8));
    return 0;
}

static unsigned ip_bucket_of(const unsigned char key[16]) {
    unsigned h = 2166136261u;
    for (int i = 0; i < 16; i++) h = (h ^ key[i]) * 16777619u;
    return h % HTTP_IP_BUCKETS;
}

int http_server_ip_acquire(struct HttpServer* server, int fd, HttpIpSlot* slot, int enforce) {
    slot->held = 0;
    int limit = server->limits.max_connections_per_ip;
    if (limit <= 0) return 0;
    if (ip_key_of_fd(fd, server->limits.per_ip_ipv6_prefix, slot->key) != 0) return 0;
    pthread_mutex_lock(&server->ip_lock);
    if (!server->ip_buckets) server->ip_buckets = calloc(HTTP_IP_BUCKETS, sizeof(HttpIpNode*));
    HttpIpNode** buckets = (HttpIpNode**)server->ip_buckets;
    if (!buckets) { pthread_mutex_unlock(&server->ip_lock); return 0; }
    HttpIpNode** at = &buckets[ip_bucket_of(slot->key)];
    HttpIpNode* node = *at;
    while (node && memcmp(node->key, slot->key, 16) != 0) node = node->next;
    if (node && enforce && node->count >= limit) {
        pthread_mutex_unlock(&server->ip_lock);
        return -1;
    }
    if (!node) {
        node = (HttpIpNode*)calloc(1, sizeof(HttpIpNode));
        if (!node) { pthread_mutex_unlock(&server->ip_lock); return 0; }
        memcpy(node->key, slot->key, 16);
        node->next = *at;
        *at = node;
    }
    node->count++;
    slot->held = 1;
    pthread_mutex_unlock(&server->ip_lock);
    return 0;
}

void http_server_ip_release(struct HttpServer* server, HttpIpSlot* slot) {
    if (!server || !slot || !slot->held) return;
    slot->held = 0;
    pthread_mutex_lock(&server->ip_lock);
    HttpIpNode** buckets = (HttpIpNode**)server->ip_buckets;
    if (buckets) {
        HttpIpNode** at = &buckets[ip_bucket_of(slot->key)];
        while (*at && memcmp((*at)->key, slot->key, 16) != 0) at = &(*at)->next;
        if (*at && --(*at)->count <= 0) {
            HttpIpNode* gone = *at;
            *at = gone->next;
            free(gone);
        }
    }
    pthread_mutex_unlock(&server->ip_lock);
}

/* Every count, when the server is freed. */
static void ip_table_free(HttpServer* server) {
    HttpIpNode** buckets = (HttpIpNode**)server->ip_buckets;
    if (!buckets) return;
    for (int i = 0; i < HTTP_IP_BUCKETS; i++) {
        HttpIpNode* node = buckets[i];
        while (node) { HttpIpNode* next = node->next; free(node); node = next; }
    }
    free(buckets);
    server->ip_buckets = NULL;
}

// =================================================================
// #260 Tier 3: graceful shutdown + health probes
// =================================================================

// ---- The monitor (#3131) ----
// The server says nothing itself: what it reports goes to closures the
// program registers, before it starts the server. The closures are retained
// by the extern call (`@retain fn`), so the server owns a reference to each
// environment and gives it back when the closure is replaced or the server
// freed.

extern void aether_closure_env_free(void* env);

static void monitor_slot_set(HttpMonitorClosure* slot, HttpMonitorClosure f) {
    if (slot->env) aether_closure_env_free(slot->env);
    *slot = f;
}

void http_server_monitor_listening_raw(HttpServer* server, HttpMonitorClosure f) {
    if (!server) return;
    monitor_slot_set(&server->mon_listening, f);
    server->monitor_set = 1;
}

void http_server_monitor_stopped_raw(HttpServer* server, HttpMonitorClosure f) {
    if (!server) return;
    monitor_slot_set(&server->mon_stopped, f);
    server->monitor_set = 1;
}

void http_server_monitor_null_raw(HttpServer* server) {
    if (!server) return;
    HttpMonitorClosure none = { NULL, NULL };
    monitor_slot_set(&server->mon_listening, none);
    monitor_slot_set(&server->mon_stopped, none);
    server->monitor_set = 1;
}

/* The server whose monitor event is running on this thread, for
 * http_server_monitor_tls. An event runs on the thread that runs its server
 * and returns before that thread does anything else, so an event fired from
 * inside another (a server started from a monitor) restores the outer one. */
#if defined(AETHER_NO_THREADING)
static HttpServer* monitor_firing;
#else
static _Thread_local HttpServer* monitor_firing;
#endif

int http_server_monitor_tls(void) {
    return monitor_firing && monitor_firing->tls_enabled ? 1 : 0;
}

int http_server_has_monitor(HttpServer* server) {
    return server ? server->monitor_set : 0;
}

static void monitor_call_host_port(HttpMonitorClosure c, HttpServer* server) {
    if (!c.fn) return;
    HttpServer* outer = monitor_firing;
    monitor_firing = server;
    ((void (*)(void*, const char*, int))c.fn)(c.env, server->run_host, server->port);
    monitor_firing = outer;
}

/* The server is accepting connections.
 *
 * A foreground server then blocks its thread, so it flushes what the program
 * has written to stdout so far, the monitor's banner included. A flush adds
 * no text of the server's own, and a program that prints a ready line before
 * starting its server, and a harness reading that line through a pipe, have
 * always relied on it: println does not flush, and the banner's flush used
 * to push the ready line out with it. */
static void monitor_listening(HttpServer* server) {
    server->mon_listening_fired = 1;
    monitor_call_host_port(server->mon_listening, server);
    if (!server->background) fflush(stdout);
}

/* The server has stopped serving, after it reported listening. */
static void monitor_stopped(HttpServer* server) {
    if (!server->mon_listening_fired) return;
    server->mon_listening_fired = 0;
    monitor_call_host_port(server->mon_stopped, server);
}

const char* http_server_shutdown_graceful_raw(HttpServer* server, int64_t timeout_ns) {
    if (!server) return "server is null";

    /* Stop accepting new connections — this unblocks the accept
     * loop's poll() and lets it exit. The thread-pool destructor
     * (or actor scheduler shutdown) handles in-flight connections;
     * we just wait for the inflight counter to drain. */
    http_server_stop(server);

    /* The drain spin-wait is ms-granular; round down ns→ms.
     * 0 or negative reverts to the previous 5s default. */
    int64_t timeout_ms_64 = timeout_ns / 1000000LL;
    if (timeout_ms_64 > INT_MAX) timeout_ms_64 = INT_MAX;
    int timeout_ms = (int)timeout_ms_64;
    if (timeout_ms <= 0) timeout_ms = 5000;

    /* Spin-wait with an exponential-ish back-off, capped at 50ms.
     * The connection counter is updated atomically by every
     * http_server_drain_connection invocation (Tier 0 / Phase C3
     * helper); when it reaches zero, all in-flight responses have
     * completed naturally. */
    int waited = 0;
    int sleep_us = 1000;  /* 1 ms */
    while (waited < timeout_ms) {
        int n = atomic_load(&server->inflight_connections);
        if (n <= 0) return "";
#ifdef _WIN32
        Sleep(sleep_us / 1000 ? sleep_us / 1000 : 1);
#else
        struct timespec ts = { .tv_sec = 0, .tv_nsec = (long)sleep_us * 1000L };
        nanosleep(&ts, NULL);
#endif
        waited += sleep_us / 1000;
        if (sleep_us < 50000) sleep_us *= 2;
    }
    return "timeout";
}

/* Shared stateless handler for /healthz — always 200. */
static void health_live_handler(HttpRequest* req, HttpServerResponse* res, void* ud) {
    (void)req; (void)ud;
    http_response_set_status(res, 200);
    http_response_set_header(res, "Content-Type", "text/plain");
    http_response_set_body(res, "ok");
}

/* Shared stateless handler for /readyz — calls server->ready_check
 * (passed via the route's user_data slot — we stash the
 * server pointer there). */
static void health_ready_handler(HttpRequest* req, HttpServerResponse* res, void* ud) {
    (void)req;
    HttpServer* server = (HttpServer*)ud;
    int ok = 1;
    if (server && server->ready_check) {
        ok = server->ready_check(server->ready_check_user_data);
    }
    if (ok) {
        http_response_set_status(res, 200);
        http_response_set_header(res, "Content-Type", "text/plain");
        http_response_set_body(res, "ready");
    } else {
        http_response_set_status(res, 503);
        http_response_set_header(res, "Content-Type", "text/plain");
        http_response_set_body(res, "not ready");
    }
}

const char* http_server_set_health_probes_raw(HttpServer* server,
                                              const char* live_path,
                                              const char* ready_path,
                                              HttpReadyCheck ready_check,
                                              void* user_data) {
    if (!server) return "server is null";
    server->ready_check = ready_check;
    server->ready_check_user_data = user_data;
    if (live_path && *live_path) {
        http_server_get(server, live_path, health_live_handler, NULL);
    }
    if (ready_path && *ready_path) {
        http_server_get(server, ready_path, health_ready_handler, server);
    }
    return "";
}

// =================================================================
// #260 Tier 3 / F1: access logger
// =================================================================

static void server_add_request_hook(HttpServer* server, HttpRequestHook hook,
                                    void* user_data, void (*release)(void*),
                                    int loop_safe);

typedef struct {
    char* format;       /* "combined" or "json" */
    FILE* fp;           /* not closed by us — that's set up below */
    int   own_fp;       /* 1 if we opened it (need to fclose); 0 for stderr */
} AccessLogState;

static void access_log_release(void* p) {
    AccessLogState* st = (AccessLogState*)p;
    if (st->own_fp) fclose(st->fp);
    free(st->format);
    free(st);
}

/* Format a Common/Combined Log Format timestamp: "DD/MMM/YYYY:HH:MM:SS +0000".
 *
 * Written by hand rather than with strftime's %b, which emits the *locale's*
 * abbreviated month name. CLF's month is defined as the English three-letter
 * abbreviation — this is a parseable interchange format (GoAccess, AWStats,
 * Logstash, Splunk), not human-facing text. An Aether server embedded in a host
 * that had called setlocale(LC_ALL, "") would otherwise write "08/Mär/2026" and
 * break every downstream parser, and unlike a bad response the damage lands in
 * archived logs where nothing round-trips it to reveal the corruption.
 *
 * Same class of bug as the LC_NUMERIC float conversions fixed in #1459. A static
 * table removes the locale dependency outright rather than pinning a locale
 * around the call, which is the right trade when the format is specified in
 * terms of English names rather than "the C locale's names".
 *
 * Not static: covered directly by tests/runtime/test_http_server.c. */
void http_format_clf_time(char* out, size_t out_size, const struct tm* tmv) {
    static const char* const kMonthsEn[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    if (!out || out_size == 0) return;
    if (!tmv) { out[0] = '\0'; return; }
    int mon = (tmv->tm_mon >= 0 && tmv->tm_mon < 12) ? tmv->tm_mon : 0;
    snprintf(out, out_size, "%02d/%s/%04d:%02d:%02d:%02d +0000",
             tmv->tm_mday, kMonthsEn[mon], tmv->tm_year + 1900,
             tmv->tm_hour, tmv->tm_min, tmv->tm_sec);
}

static void access_log_hook(HttpRequest* req, HttpServerResponse* res,
                            int64_t duration_us, void* user_data) {
    AccessLogState* st = (AccessLogState*)user_data;
    if (!st || !st->fp) return;

    /* Common fields. Avoid NULL-deref by substituting "-" the way
     * NCSA log files traditionally do. */
    const char* method = req && req->method ? req->method : "-";
    const char* path   = req && req->path   ? req->path   : "-";
    const char* version = req && req->http_version ? req->http_version : "HTTP/1.1";
    const char* user_agent = req ? http_get_header(req, "User-Agent") : NULL;
    const char* referer    = req ? http_get_header(req, "Referer")    : NULL;
    int  status = res ? res->status_code : 0;
    long long body_len = res ? (long long)res->body_length : 0;

    /* RFC 1123 date for combined; ISO-8601 for json. Both via the
     * same struct tm pull. */
    time_t now = time(NULL);
    struct tm tmv;
#ifdef _WIN32
    gmtime_s(&tmv, &now);
#else
    gmtime_r(&now, &tmv);
#endif

    if (strcmp(st->format, "json") == 0) {
        char ts[32];
        /* Numeric-only conversions: no locale-sensitive specifier here, so
         * plain strftime is safe. Do NOT add %b/%a/%p to this format — they
         * are locale-dependent and this string goes on the wire. */
        strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &tmv);
        fprintf(st->fp,
                "{\"ts\":\"%s\",\"method\":\"%s\",\"path\":\"%s\","
                "\"status\":%d,\"bytes\":%lld,\"dur_us\":%lld,"
                "\"ua\":\"%s\",\"ref\":\"%s\"}\n",
                ts, method, path, status, body_len, (long long)duration_us,
                user_agent ? user_agent : "",
                referer    ? referer    : "");
    } else {
        /* Combined: <ip> - - [DD/MMM/YYYY:HH:MM:SS +0000] "METHOD PATH HTTP/X.Y" status bytes "REF" "UA" */
        char ts[64];
        http_format_clf_time(ts, sizeof(ts), &tmv);
        const char* ip = req ? http_get_header(req, "X-Forwarded-For") : NULL;
        if (!ip) ip = "-";
        fprintf(st->fp,
                "%s - - [%s] \"%s %s %s\" %d %lld \"%s\" \"%s\"\n",
                ip, ts, method, path, version, status, body_len,
                referer    ? referer    : "-",
                user_agent ? user_agent : "-");
    }
    fflush(st->fp);
}

const char* http_server_set_access_log_raw(HttpServer* server,
                                           const char* format,
                                           const char* output_path) {
    if (!server) return "server is null";
    if (!format || !*format) return "";  /* disabled */

    int fmt_ok = strcmp(format, "combined") == 0 ||
                 strcmp(format, "json")     == 0;
    if (!fmt_ok) return "format must be \"combined\" or \"json\"";

    AccessLogState* st = (AccessLogState*)calloc(1, sizeof(AccessLogState));
    if (!st) return "out of memory";
    st->format = strdup(format);

    if (!output_path || !*output_path || strcmp(output_path, "-") == 0) {
        st->fp = stderr;
        st->own_fp = 0;
    } else {
        if (!aether_sandbox_check("fs_write", output_path)) {
            free(st->format);
            free(st);
            return "cannot open access-log output_path for append: denied by the sandbox";
        }
        st->fp = fopen(output_path, "ab");
        if (!st->fp) {
            free(st->format);
            free(st);
            return "cannot open access-log output_path for append";
        }
        st->own_fp = 1;
    }

    /* Loop-safe (#3214): a line formatted and appended to a file, which is
     * how nginx writes its access log from its event loop. Logging to "-"
     * writes stderr, which stalls only while whatever reads it does. */
    server_add_request_hook(server, access_log_hook, st, access_log_release, 1);
    return "";
}

// =================================================================
// #260 Tier 3 / F2: per-route metrics + Prometheus exposition
// =================================================================

/* 64-bit counters: a `long` is 32 bits on Windows, where the duration sum
 * overflowed after 35.8 minutes of summed request time (minutes of traffic
 * on a busy server) and a count after 2^31 requests (#3096). */
typedef struct MetricsRoute {
    /* The labels as the scrape writes them (metrics_escape): the method cut
     * to 63 bytes and the path to 255, escaped, valid UTF-8 (#3282). */
    char* method;
    char* path_pattern;
    _Atomic int64_t total_requests;
    _Atomic int64_t total_errors;     /* status >= 500 */
    _Atomic int64_t total_4xx;
    _Atomic int64_t sum_duration_us;
    _Atomic int64_t max_duration_us;
    /* Histogram buckets in microseconds. */
    _Atomic int64_t bucket_le_5ms;
    _Atomic int64_t bucket_le_25ms;
    _Atomic int64_t bucket_le_100ms;
    _Atomic int64_t bucket_le_500ms;
    _Atomic int64_t bucket_le_2s;
    _Atomic int64_t bucket_le_10s;
    struct MetricsRoute* next;    /* every series, for the scrape */
    struct MetricsRoute* chain;   /* the series in the same hash bucket */
    unsigned hash;
} MetricsRoute;

/* The series a server keeps at most, and the hash buckets they are found by.
 * The method and path are the client's to choose, one series per pair: kept
 * without a bound, a client sending fresh paths grew them for as long as it
 * liked, each in every scrape, and the lookup walked all of them under one
 * lock on every request (#3265). Past the bound a request counts in one
 * series labelled "(other)", which is found in the table as any series is:
 * a client may send that method and path itself, and that request counts
 * in it too rather than in a second series with the same labels (#3279). */
#define METRICS_MAX_SERIES 1024
#define METRICS_BUCKETS    1024   /* a power of two */

typedef struct {
    pthread_mutex_t lock;
    MetricsRoute* head;
    MetricsRoute* buckets[METRICS_BUCKETS];
    int           series;          /* in buckets, "(other)" not counted */
    MetricsRoute* other;
    /* The server this scrape belongs to, for the gauges that read live state
     * rather than accumulated counters. */
    HttpServer* server;
} MetricsState;

static void metrics_release(void* p) {
    MetricsState* st = (MetricsState*)p;
    MetricsRoute* r = st->head;
    while (r) {
        MetricsRoute* next = r->next;
        free(r->method);
        free(r->path_pattern);
        free(r);
        r = next;
    }
    pthread_mutex_destroy(&st->lock);
    free(st);
}

/* FNV-1a over the method, a separator no method holds, and the path. */
static unsigned metrics_hash(const char* method, const char* pattern) {
    unsigned h = 2166136261u;
    for (const char* p = method; *p; p++) h = (h ^ (unsigned char)*p) * 16777619u;
    h = (h ^ 0xffu) * 16777619u;
    for (const char* p = pattern; *p; p++) h = (h ^ (unsigned char)*p) * 16777619u;
    return h;
}

/* A new series at the head of the scrape list, NULL when the allocator
 * refuses. Called with the lock held. */
static MetricsRoute* metrics_route_new(MetricsState* st, const char* method,
                                       const char* pattern, unsigned hash) {
    MetricsRoute* r = (MetricsRoute*)calloc(1, sizeof(MetricsRoute));
    if (!r) return NULL;
    r->method = strdup(method);
    r->path_pattern = strdup(pattern);
    if (!r->method || !r->path_pattern) {
        free(r->method);
        free(r->path_pattern);
        free(r);
        return NULL;
    }
    r->hash = hash;
    r->next = st->head;
    st->head = r;
    return r;
}

/* The series for a method and path, found by hash, or made and put in the
 * table when `make` says so (*made then 1); NULL when there is none, or the
 * allocator refused one. Called with the lock held. */
static MetricsRoute* metrics_route_find(MetricsState* st, const char* method,
                                        const char* pattern, int make, int* made) {
    unsigned h = metrics_hash(method, pattern);
    MetricsRoute** slot = &st->buckets[h & (METRICS_BUCKETS - 1)];
    *made = 0;
    for (MetricsRoute* r = *slot; r; r = r->chain) {
        if (r->hash == h && strcmp(r->method, method) == 0 &&
            strcmp(r->path_pattern, pattern) == 0) return r;
    }
    if (!make) return NULL;
    MetricsRoute* r = metrics_route_new(st, method, pattern, h);
    if (!r) return NULL;
    r->chain = *slot;
    *slot = r;
    *made = 1;
    return r;
}

/* The series for a method and path, made when there is room, else the
 * "(other)" one (#3265), made one past the bound, unless a client already
 * sent those labels itself, which is then the same series (#3279). Called
 * with the lock held. */
static MetricsRoute* metrics_route_for(MetricsState* st,
                                       const char* method,
                                       const char* pattern) {
    int made = 0;
    MetricsRoute* r = metrics_route_find(st, method, pattern,
                                         st->series < METRICS_MAX_SERIES, &made);
    if (made) st->series++;
    if (r || st->series < METRICS_MAX_SERIES) return r;
    if (!st->other) st->other = metrics_route_find(st, "(other)", "(other)", 1, &made);
    return st->other;
}

static void metrics_escape(char* dst, size_t cap, const char* src);

static void metrics_hook(HttpRequest* req, HttpServerResponse* res,
                         int64_t duration_us, void* user_data) {
    MetricsState* st = (MetricsState*)user_data;
    if (!st || !req || !res) return;

    /* Look up by method and path as the scrape writes them: escaped,
     * cut to 63 and 255 bytes, valid UTF-8 (#3282). Production
     * deployments would usually want path-pattern bucketing (e.g.
     * /users/:id collapses across IDs), but the existing route table
     * doesn't expose the matched pattern back to the dispatch path.
     * v1 buckets by literal request path; the user can collapse via
     * labels in a follow-up. Bounded at METRICS_MAX_SERIES series,
     * found by hash (#3265). */
    char method[64], pattern[256];
    metrics_escape(method, sizeof(method), req->method ? req->method : "-");
    metrics_escape(pattern, sizeof(pattern), req->path ? req->path : "-");

    pthread_mutex_lock(&st->lock);
    MetricsRoute* r = metrics_route_for(st, method, pattern);
    pthread_mutex_unlock(&st->lock);
    if (!r) return;

    atomic_fetch_add(&r->total_requests, 1);
    if (res->status_code >= 500) atomic_fetch_add(&r->total_errors, 1);
    else if (res->status_code >= 400) atomic_fetch_add(&r->total_4xx, 1);
    atomic_fetch_add(&r->sum_duration_us, duration_us);

    /* Update max via CAS. */
    int64_t prev = atomic_load(&r->max_duration_us);
    while (duration_us > prev &&
           !atomic_compare_exchange_weak(&r->max_duration_us, &prev, duration_us)) {
        /* prev is updated by CAS on failure; re-test loop condition. */
    }

    /* Cumulative histogram (Prometheus convention: each bucket
     * counts events <= upper bound). */
    if (duration_us <= 5000)    atomic_fetch_add(&r->bucket_le_5ms,    1);
    if (duration_us <= 25000)   atomic_fetch_add(&r->bucket_le_25ms,   1);
    if (duration_us <= 100000)  atomic_fetch_add(&r->bucket_le_100ms,  1);
    if (duration_us <= 500000)  atomic_fetch_add(&r->bucket_le_500ms,  1);
    if (duration_us <= 2000000) atomic_fetch_add(&r->bucket_le_2s,     1);
    if (duration_us <= 10000000)atomic_fetch_add(&r->bucket_le_10s,    1);
}

/* How many bytes of `s` make one well-formed UTF-8 character: 1 for ASCII,
 * 2 to 4 for a valid sequence, 0 when the bytes there are not one (a stray
 * continuation byte, an overlong form, a surrogate, past U+10FFFF, cut
 * short). */
static int metrics_utf8_len(const unsigned char* s) {
    unsigned char c = s[0];
    if (c < 0x80) return 1;
    int len;
    unsigned char lo = 0x80, hi = 0xBF;
    if (c >= 0xC2 && c <= 0xDF)      len = 2;
    else if (c == 0xE0)              { len = 3; lo = 0xA0; }
    else if (c == 0xED)              { len = 3; hi = 0x9F; }
    else if (c >= 0xE1 && c <= 0xEF) len = 3;
    else if (c == 0xF0)              { len = 4; lo = 0x90; }
    else if (c == 0xF4)              { len = 4; hi = 0x8F; }
    else if (c >= 0xF1 && c <= 0xF3) len = 4;
    else return 0;
    if (s[1] < lo || s[1] > hi) return 0;
    for (int i = 2; i < len; i++)
        if (s[i] < 0x80 || s[i] > 0xBF) return 0;
    return len;
}

/* A request's method or path as a Prometheus label value, in a buffer of
 * `cap` bytes: `"`, `\` and a newline escaped, a byte that is not part of
 * well-formed UTF-8 written as `?`, and cut short only between characters.
 * A series is keyed on this, not on what the client sent: two paths that
 * agree on the bytes kept are one series, and the scrape never lists two
 * with the same labels, nor a label a Prometheus server refuses (#3282). */
static void metrics_escape(char* dst, size_t cap, const char* src) {
    const unsigned char* s = (const unsigned char*)src;
    size_t n = 0;
    while (*s) {
        int len = metrics_utf8_len(s);
        const char* put = (const char*)s;
        int put_len = len;
        if (*s == '"' || *s == '\\') { put = *s == '"' ? "\\\"" : "\\\\"; put_len = 2; }
        else if (*s == '\n')         { put = "\\n"; put_len = 2; }
        else if (len == 0)           { put = "?"; put_len = 1; len = 1; }
        if (n + (size_t)put_len + 1 > cap) break;
        memcpy(dst + n, put, (size_t)put_len);
        n += (size_t)put_len;
        s += len;
    }
    dst[n] = '\0';
}

/* printf onto the scrape, growing it as it goes. The scrape was a fixed 64 KB
 * and the series that did not fit were dropped without a word, about fifty
 * of them in (#3264). Cap-aware (#343): grown with the caps allocator, so a
 * plugin host's memory budget bounds it, *cap tracking the exact size for
 * the matching free. Returns 0, or -1 when the allocator refuses. */
static int metrics_put(char** buf, size_t* cap, size_t* off, const char* fmt, ...) {
    for (;;) {
        va_list ap;
        va_start(ap, fmt);
        int wrote = vsnprintf(*buf + *off, *cap - *off, fmt, ap);
        va_end(ap);
        if (wrote < 0) return -1;
        if ((size_t)wrote < *cap - *off) {
            *off += (size_t)wrote;
            return 0;
        }
        size_t want = *cap * 2;
        while (want <= *off + (size_t)wrote) want *= 2;
        char* grown = (char*)aether_caps_realloc(*buf, *cap, want);
        if (!grown) return -1;
        *buf = grown;
        *cap = want;
    }
}

/* Handler for the configured /metrics endpoint. Walks the
 * per-route counters and emits Prometheus text format. */
static void metrics_handler(HttpRequest* req, HttpServerResponse* res, void* user_data) {
    (void)req;
    MetricsState* st = (MetricsState*)user_data;
    if (!st) {
        http_response_set_status(res, 500);
        http_response_set_body(res, "metrics: state missing");
        return;
    }

    /* Built into a heap buffer that grows with the series (metrics_put).
     * Cap-aware (#343): allocated and freed entirely within this handler,
     * so the exact byte count (`cap`) is in scope at the matching free. */
    size_t cap = 64 * 1024;
    char* buf = (char*)aether_caps_malloc(cap);
    if (!buf) {
        http_response_set_status(res, 500);
        http_response_set_body(res, "metrics: oom");
        return;
    }
    size_t off = 0;
    buf[0] = '\0';
    int ok = metrics_put(&buf, &cap, &off,
        "# TYPE aether_http_requests_total counter\n"
        "# TYPE aether_http_errors_total counter\n"
        "# TYPE aether_http_4xx_total counter\n"
        "# TYPE aether_http_request_duration_seconds histogram\n"
        "# TYPE aether_http_parked_connections gauge\n") == 0;

    /* Idle keep-alive connections held by the poller rather than by a worker
     * (#1663). Worth exporting because it is the number that used to be
     * capped at the worker count: a deployment can see how far past that line
     * it is running. */
    ok = ok && metrics_put(&buf, &cap, &off,
        "aether_http_parked_connections %d\n",
        st->server ? http_park_count((HttpParkLot*)st->server->park_lot) : 0) == 0;

    /* The list as it stands, then the formatting without the lock, which
     * every request's hook takes, the proxy event loop's drivers' among them:
     * held for the whole scrape, up to a thousand series of it, it stalled
     * them all for as long as that took (#3280). Safe unlocked: a series is
     * only ever put at the head, its links never change once it is in, its
     * counters are atomics, and none is freed while the server runs. */
    pthread_mutex_lock(&st->lock);
    MetricsRoute* listed = st->head;
    pthread_mutex_unlock(&st->lock);
    for (MetricsRoute* r = listed; r && ok; r = r->next) {
        /* Kept as written (metrics_hook escaped them). */
        const char* m = r->method;
        const char* p = r->path_pattern;
        long long total = atomic_load(&r->total_requests);
        long long errs  = atomic_load(&r->total_errors);
        long long c4xx  = atomic_load(&r->total_4xx);
        long long sum   = atomic_load(&r->sum_duration_us);
        long long b5    = atomic_load(&r->bucket_le_5ms);
        long long b25   = atomic_load(&r->bucket_le_25ms);
        long long b100  = atomic_load(&r->bucket_le_100ms);
        long long b500  = atomic_load(&r->bucket_le_500ms);
        long long b2    = atomic_load(&r->bucket_le_2s);
        long long b10   = atomic_load(&r->bucket_le_10s);
        ok = metrics_put(&buf, &cap, &off,
            "aether_http_requests_total{method=\"%s\",path=\"%s\"} %lld\n"
            "aether_http_errors_total{method=\"%s\",path=\"%s\"} %lld\n"
            "aether_http_4xx_total{method=\"%s\",path=\"%s\"} %lld\n"
            "aether_http_request_duration_seconds_bucket{method=\"%s\",path=\"%s\",le=\"0.005\"} %lld\n"
            "aether_http_request_duration_seconds_bucket{method=\"%s\",path=\"%s\",le=\"0.025\"} %lld\n"
            "aether_http_request_duration_seconds_bucket{method=\"%s\",path=\"%s\",le=\"0.1\"} %lld\n"
            "aether_http_request_duration_seconds_bucket{method=\"%s\",path=\"%s\",le=\"0.5\"} %lld\n"
            "aether_http_request_duration_seconds_bucket{method=\"%s\",path=\"%s\",le=\"2\"} %lld\n"
            "aether_http_request_duration_seconds_bucket{method=\"%s\",path=\"%s\",le=\"10\"} %lld\n"
            "aether_http_request_duration_seconds_bucket{method=\"%s\",path=\"%s\",le=\"+Inf\"} %lld\n"
            "aether_http_request_duration_seconds_sum{method=\"%s\",path=\"%s\"} %.6f\n"
            "aether_http_request_duration_seconds_count{method=\"%s\",path=\"%s\"} %lld\n",
            m, p, total,
            m, p, errs,
            m, p, c4xx,
            m, p, b5, m, p, b25, m, p, b100, m, p, b500,
            m, p, b2, m, p, b10, m, p, total,
            m, p, (double)sum / 1e6,
            m, p, total) == 0;
    }

    if (!ok) {
        /* A partial scrape reads as counters that went backwards. */
        http_response_set_status(res, 500);
        http_response_set_body(res, "metrics: oom");
        aether_caps_free(buf, cap);
        return;
    }
    http_response_set_status(res, 200);
    http_response_set_header(res, "Content-Type", "text/plain; version=0.0.4");
    http_response_set_body(res, buf);
    aether_caps_free(buf, cap);
}

const char* http_server_set_metrics_raw(HttpServer* server,
                                        const char* metrics_endpoint) {
    if (!server) return "server is null";
    MetricsState* st = (MetricsState*)calloc(1, sizeof(MetricsState));
    if (!st) return "out of memory";
    pthread_mutex_init(&st->lock, NULL);
    st->server = server;
    /* Loop-safe (#3214): counters, and a mutex held for one list lookup. */
    server_add_request_hook(server, metrics_hook, st, metrics_release, 1);
    const char* endpoint = (metrics_endpoint && *metrics_endpoint)
        ? metrics_endpoint : "/metrics";
    http_server_get(server, endpoint, metrics_handler, st);
    return "";
}

static void loop_plan_changed(HttpServer* server);

/* Zeroes a copy of a certificate or private key, then frees it: the key text
 * must not outlive its use (#3362). aether_wipe's writes are not dropped as
 * dead before the free (#3376). */
static void tls_text_wipe_free(char* p) {
    if (!p) return;
    aether_wipe(p, strlen(p));
    free(p);
}

/* The whole of a certificate or key file, at most TLS_PEM_MAX bytes, as a
 * NUL-terminated string the caller wipes and frees; NULL with why. */
#define TLS_PEM_MAX (1 << 20)
static char* tls_read_pem_file(const char* path, const char* what, char* why, size_t why_len) {
    if (!aether_sandbox_check("fs_read", path)) {
        snprintf(why, why_len, "cannot read the TLS %s: denied by the sandbox", what);
        return NULL;
    }
    FILE* f = fopen(path, "rb");
    if (!f) {
        snprintf(why, why_len, "cannot read the TLS %s: %s", what, strerror(errno));
        return NULL;
    }
    char* buf = (char*)malloc(TLS_PEM_MAX + 1);
    size_t n = buf ? fread(buf, 1, TLS_PEM_MAX + 1, f) : 0;
    int bad = !buf || ferror(f);
    fclose(f);
    if (bad || n > TLS_PEM_MAX) {
        if (buf) {
            volatile char* v = buf;
            for (size_t i = 0; i < n && i <= TLS_PEM_MAX; i++) v[i] = 0;
            free(buf);
        }
        snprintf(why, why_len, "cannot read the TLS %s: %s", what,
                 bad ? "read failed" : "larger than 1 MiB");
        return NULL;
    }
    buf[n] = '\0';
    return buf;
}

#ifdef AETHER_HAS_OPENSSL
/* Never ask for a passphrase: OpenSSL's default reads one from the terminal,
 * which would hang a server whose key is encrypted. It is refused instead. */
static int tls_pem_no_passphrase(char* buf, int size, int rwflag, void* u) {
    (void)buf; (void)size; (void)rwflag; (void)u;
    return -1;
}

/* An SSL_CTX serving this chain and key, or NULL with why. The first
 * certificate is the leaf; every one after it is the chain the server sends
 * with it (#3370): SSL_CTX_use_certificate_file read the first alone, so the
 * intermediates in a CA's bundle never reached the client. */
static SSL_CTX* tls_openssl_ctx_from_pem(HttpServer* server, const char* cert_pem,
                                         const char* key_pem, const char** why) {
    server_openssl_init_once();
    SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) { *why = "SSL_CTX_new failed"; return NULL; }
    server_tls_min_security_level(ctx);
    /* Match the client side: TLS 1.2+ only. Older versions are
     * known-broken (POODLE, etc.) and there's no compat reason to
     * keep them around for an in-process server. */
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    /* Disable legacy compression and renegotiation to remove the
     * remaining historical attack surface. */
    SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION |
                              SSL_OP_NO_RENEGOTIATION);

    ERR_clear_error();
    BIO* cb = BIO_new_mem_buf(cert_pem, -1);
    X509* leaf = cb ? PEM_read_bio_X509_AUX(cb, NULL, tls_pem_no_passphrase, NULL) : NULL;
    if (!leaf || SSL_CTX_use_certificate(ctx, leaf) != 1) {
        X509_free(leaf);
        BIO_free(cb);
        SSL_CTX_free(ctx);
        *why = "failed to load TLS certificate (check its PEM; an RSA key needs 2048 bits or more)";
        return NULL;
    }
    X509_free(leaf);
    X509* ca;
    while ((ca = PEM_read_bio_X509(cb, NULL, tls_pem_no_passphrase, NULL)) != NULL) {
        if (SSL_CTX_add0_chain_cert(ctx, ca) != 1) {
            X509_free(ca);
            BIO_free(cb);
            SSL_CTX_free(ctx);
            *why = "failed to add a certificate of the TLS chain";
            return NULL;
        }
    }
    BIO_free(cb);
    /* The read that ends the loop fails for want of another certificate;
     * any other failure is a malformed one. */
    unsigned long e = ERR_peek_last_error();
    if (e && !(ERR_GET_LIB(e) == ERR_LIB_PEM && ERR_GET_REASON(e) == PEM_R_NO_START_LINE)) {
        SSL_CTX_free(ctx);
        *why = "a certificate of the TLS chain is malformed (PEM)";
        return NULL;
    }
    ERR_clear_error();

    BIO* kb = BIO_new_mem_buf(key_pem, -1);
    EVP_PKEY* pk = kb ? PEM_read_bio_PrivateKey(kb, NULL, tls_pem_no_passphrase, NULL) : NULL;
    BIO_free(kb);
    if (!pk) {
        SSL_CTX_free(ctx);
        *why = strstr(key_pem, "ENCRYPTED")
            ? "failed to load TLS private key: it is encrypted; give it unencrypted"
            : "failed to load TLS private key (check its PEM)";
        return NULL;
    }
    /* SSL_CTX_use_PrivateKey itself refuses a key that is not the leaf's:
     * said as the pure server says it, not as a key that failed to load. */
    ERR_clear_error();
    if (SSL_CTX_use_PrivateKey(ctx, pk) != 1) {
        unsigned long ke = ERR_peek_last_error();
        int mismatch = ERR_GET_LIB(ke) == ERR_LIB_X509 &&
                       (ERR_GET_REASON(ke) == X509_R_KEY_VALUES_MISMATCH ||
                        ERR_GET_REASON(ke) == X509_R_KEY_TYPE_MISMATCH);
        EVP_PKEY_free(pk);
        SSL_CTX_free(ctx);
        *why = mismatch ? "TLS cert and private key do not match"
                        : "failed to load TLS private key (check its PEM)";
        return NULL;
    }
    EVP_PKEY_free(pk);
    if (SSL_CTX_check_private_key(ctx) != 1) {
        SSL_CTX_free(ctx);
        *why = "TLS cert and private key do not match";
        return NULL;
    }

    /* ALPN selection callback (#260 Tier 2). The callback inspects
     * server->h2_enabled at handshake time, so toggling
     * http_server_set_h2 between calls actually changes the
     * advertised list — the SSL_CTX itself doesn't have to be
     * rebuilt. */
    SSL_CTX_set_alpn_select_cb(ctx, aether_alpn_select_cb, server);
    return ctx;
}
#endif

/* Serve TLS with this chain and key (PEM text the caller keeps), on the
 * backend the server's choice names: the program's (server_set_tls_backend,
 * #1298), else AETHER_PURE_TLS, else OpenSSL where it is built in. Both
 * backends refuse a chain or key they cannot serve now, not at every
 * handshake, and a refusal leaves the earlier setup as it was (#3328). On
 * success the server keeps its own copies of the text, for a later backend
 * change, and wipes them when they are replaced or the server is freed. */
static const char* tls_apply_pem(HttpServer* server, const char* cert_pem, const char* key_pem) {
    int pure = 0;
    if (server->tls_backend == 1) {
        pure = 1;
    } else if (server->tls_backend == 0) {
        const char* env_pure = getenv("AETHER_PURE_TLS");
        pure = env_pure && (strcmp(env_pure, "1") == 0 || strcasecmp(env_pure, "true") == 0);
    }
#ifndef AETHER_HAS_OPENSSL
    pure = 1;
#endif

    const char* why = NULL;
    PtCreds* creds = NULL;
#ifdef AETHER_HAS_OPENSSL
    SSL_CTX* ctx = NULL;
#endif
    if (pure) {
        void* loaded = pt_server_load(cert_pem, key_pem, &why);
        if (!loaded) return why;
        creds = pt_creds_new(loaded);
        if (!creds) {
            pt_server_free_creds(loaded);
            return "out of memory";
        }
    } else {
#ifdef AETHER_HAS_OPENSSL
        ctx = tls_openssl_ctx_from_pem(server, cert_pem, key_pem, &why);
        if (!ctx) return why;
#endif
    }

    /* The text is copied before anything is replaced, so running out of
     * memory leaves the earlier setup too. */
    char* cert_copy = strdup(cert_pem);
    char* key_copy = strdup(key_pem);
    if (!cert_copy || !key_copy) {
        tls_text_wipe_free(cert_copy);
        tls_text_wipe_free(key_copy);
        pt_creds_unref(creds);
#ifdef AETHER_HAS_OPENSSL
        if (ctx) SSL_CTX_free(ctx);
#endif
        return "out of memory";
    }
    /* cert_pem and key_pem may be these very buffers (a backend change
     * applies the server's own copies again): copied above, and not read
     * after this. */
    tls_text_wipe_free(server->tls_cert_pem);
    tls_text_wipe_free(server->tls_key_pem);
    server->tls_cert_pem = cert_copy;
    server->tls_key_pem = key_copy;

    /* Swapped under the lock accepts take their references under; what is
     * replaced is released after, and freed by its last holder (#3371). The
     * pure stack takes over from an OpenSSL context when it is chosen, and
     * the other way round. */
    pthread_mutex_lock(&server->tls_lock);
    PtCreds* old_creds = (PtCreds*)server->pure_creds;
    server->pure_creds = creds;
#ifdef AETHER_HAS_OPENSSL
    SSL_CTX* old_ctx = (SSL_CTX*)server->tls_ctx;
    server->tls_ctx = ctx;
#endif
    server->is_pure_tls = pure;
    server->tls_enabled = 1;
    pthread_mutex_unlock(&server->tls_lock);
    pt_creds_unref(old_creds);
#ifdef AETHER_HAS_OPENSSL
    if (old_ctx) SSL_CTX_free(old_ctx);
#endif
    loop_plan_changed(server);   /* #3269 */
    return "";
}

void* http_server_tls_ctx_ref(HttpServer* server) {
#ifdef AETHER_HAS_OPENSSL
    if (!server) return NULL;
    pthread_mutex_lock(&server->tls_lock);
    SSL_CTX* ctx = (SSL_CTX*)server->tls_ctx;
    if (ctx && SSL_CTX_up_ref(ctx) != 1) ctx = NULL;
    pthread_mutex_unlock(&server->tls_lock);
    return ctx;
#else
    (void)server;
    return NULL;
#endif
}

/* The longest reason http_server_set_tls_raw returns for a file it cannot read. */
#define HTTP_TLS_WHY_MAX 600

const char* http_server_set_tls_raw(HttpServer* server,
                                    const char* cert_path,
                                    const char* key_path) {
    if (!server) return "server is null";
    if (!cert_path || !*cert_path) return "cert_path is empty";
    if (!key_path  || !*key_path)  return "key_path is empty";

    /* Read here, for both backends, so they say the same about a file they
     * cannot read; the pure server once read both at every connection. */
#if defined(AETHER_NO_THREADING)
    /* A cooperative build: a block of the calling task's execution context
     * (aether_context_local), not a thread-local on every task's stack. */
    static const char why_key = 0;
    char* why = (char*)aether_context_local(&why_key, HTTP_TLS_WHY_MAX, NULL);
    if (!why) return "no memory for the reason a certificate or key was refused";
#else
    static _Thread_local char why[HTTP_TLS_WHY_MAX];
#endif
    char* cert = tls_read_pem_file(cert_path, "certificate", why, HTTP_TLS_WHY_MAX);
    if (!cert) return why;
    char* key = tls_read_pem_file(key_path, "private key", why, HTTP_TLS_WHY_MAX);
    if (!key) {
        tls_text_wipe_free(cert);
        return why;
    }
    pthread_mutex_lock(&server->tls_config_lock);
    const char* err = tls_apply_pem(server, cert, key);
    pthread_mutex_unlock(&server->tls_config_lock);
    tls_text_wipe_free(cert);
    tls_text_wipe_free(key);
    return err;
}

const char* http_server_set_tls_pem_raw(HttpServer* server,
                                        const char* cert_pem,
                                        const char* key_pem) {
    if (!server) return "server is null";
    if (!cert_pem || !*cert_pem) return "cert_pem is empty";
    if (!key_pem  || !*key_pem)  return "key_pem is empty";
    pthread_mutex_lock(&server->tls_config_lock);
    const char* err = tls_apply_pem(server, cert_pem, key_pem);
    pthread_mutex_unlock(&server->tls_config_lock);
    return err;
}

/* Choose this server's TLS backend (#1298): "aether" (the pure-Aether TLS
 * 1.3 server, std.cryptography.tls13_server), "openssl", or "" for the
 * default (AETHER_PURE_TLS, then OpenSSL where it is built in). Works before
 * or after http_server_set_tls (it re-applies the certificate and key);
 * call it before the server starts. Returns "" or why the backend cannot be
 * used. */
const char* http_server_set_tls_backend_raw(HttpServer* server, const char* name) {
    if (!server) return "server is null";
    int b = 0;
    if (!name || !*name) {
        b = 0;
    } else if (strcmp(name, "aether") == 0) {
        if (!pt_server_available()) {
            return "the pure-Aether TLS server is not linked: add "
                   "`import std.cryptography.tls13_server` to the program";
        }
        b = 1;
    } else if (strcmp(name, "openssl") == 0) {
#ifdef AETHER_HAS_OPENSSL
        b = 2;
#else
        return "this build has no OpenSSL, so the \"openssl\" TLS backend is not available";
#endif
    } else {
        return "unknown TLS backend (use \"aether\", \"openssl\" or \"\")";
    }
    pthread_mutex_lock(&server->tls_config_lock);
    int previous = server->tls_backend;
    server->tls_backend = b;
    const char* err = "";
    if (server->tls_enabled && server->tls_cert_pem && server->tls_key_pem) {
        /* The server's own copies, applied again on the new backend; a
         * backend that cannot serve them is not chosen, and the server keeps
         * the one it had (#3328). */
        err = tls_apply_pem(server, server->tls_cert_pem, server->tls_key_pem);
        if (err && *err) server->tls_backend = previous;
    }
    pthread_mutex_unlock(&server->tls_config_lock);
    return err;
}

/* Enable HTTP/2 on this server (#260 Tier 2). Once enabled:
 *   - If TLS is also enabled, the ALPN callback advertises "h2" first
 *     and falls back to "http/1.1" — clients that don't speak h2
 *     keep working unchanged.
 *   - Plain (non-TLS) connections honour h2c upgrade requests
 *     (RFC 7540 §3.2): an HTTP/1.1 client sending Upgrade: h2c +
 *     HTTP2-Settings: <base64> gets a 101 Switching Protocols and
 *     transitions to HTTP/2 framed mode.
 *   - Streams demux into the existing route table, so middleware,
 *     metrics, access logs, and health probes all apply uniformly.
 *
 * Returns "" on success, an error string when nghttp2 isn't linked.
 * max_concurrent_streams = 0 → the server advertises 100
 * (HTTP_H2_DEFAULT_MAX_CONCURRENT_STREAMS, #3738). nghttp2's own local
 * default is unlimited, and the setting was sent only when given. */
const char* http_server_set_h2_raw(HttpServer* server,
                                   int max_concurrent_streams) {
    if (!server) return "server is null";
    if (max_concurrent_streams < 0) {
        return "max_concurrent_streams must be >= 0";
    }
    /* #3750: against a libnghttp2 older than 1.61.0, only once the server
     * opted in (http_server_allow_h2_older_nghttp2_raw). */
    const char* gate = aether_h2_gate_set(server->h2_allow_older_nghttp2);
    if (gate[0]) return gate;
#ifdef AETHER_HAS_NGHTTP2
    server->h2_enabled = 1;
    server->limits.h2_max_concurrent_streams = max_concurrent_streams > 0
        ? max_concurrent_streams : HTTP_H2_DEFAULT_MAX_CONCURRENT_STREAMS;
#endif
    return "";
}

/* #3750: serve HTTP/2 against a libnghttp2 older than 1.61.0, whose
 * sessions go without the flood limits it lacks; for a distribution's
 * library that carries the CVE fixes backported. Without libnghttp2, HTTP/2
 * stays unavailable and this says so. */
const char* http_server_allow_h2_older_nghttp2_raw(HttpServer* server) {
    if (!server) return "server is null";
    const char* gate = aether_h2_gate_allow_older();
    if (gate[0]) return gate;
    server->h2_allow_older_nghttp2 = 1;
    return "";
}

const char* http_server_set_h2_concurrent_dispatch_raw(HttpServer* server,
                                                       int worker_count) {
    if (!server) return "server is null";
    if (worker_count < 0) return "worker_count must be >= 0";
    if (worker_count > 64) return "worker_count must be <= 64";
#ifdef AETHER_HAS_NGHTTP2
    server->h2_dispatch_workers = worker_count;
    return "";
#else
    return AETHER_H2_UNAVAILABLE;
#endif
}

/* server->host, replaced under run_lock: a run copies it there as it begins
 * (server_run_begin), and the run's own bind replaces it from the run's
 * thread, so a program that sets it, or binds, while a run is on does not
 * free it under that copy or under the run's bind. The old string is freed
 * outside the lock. */
static void server_replace_host(HttpServer* server, char* copy) {
    pthread_mutex_lock(&server->run_lock);
    char* old = server->host;
    server->host = copy;
    pthread_mutex_unlock(&server->run_lock);
    free(old);
}

void http_server_set_host(HttpServer* server, const char* host) {
    if (!server || !host || !*host) return;
    char* copy = strdup(host);
    if (!copy) return;
    server_replace_host(server, copy);
}

/* The last socket call's failure, as text: errno's on POSIX, the Winsock
 * code's on Windows, where errno is not set. */
static const char* socket_error_text(char* buf, size_t n) {
#ifdef _WIN32
    int e = WSAGetLastError();
    switch (e) {
        case WSAEADDRINUSE:    return "address already in use";
        case WSAEADDRNOTAVAIL: return "address not available";
        case WSAEACCES:        return "permission denied";
        default: snprintf(buf, n, "Winsock error %d", e); return buf;
    }
#else
    (void)buf; (void)n;
    return strerror(errno);
#endif
}

/* Record why the server failed, for http_server_error, and return -1 (#3131).
 * The caller gets the reason in its error string; nothing is printed. */
static int server_fail(HttpServer* server, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(server->error, sizeof server->error, fmt, ap);
    va_end(ap);
    return -1;
}

const char* http_server_error(HttpServer* server) {
    return server ? server->error : "server is null";
}

/* The listening socket, as live_lock guards it (HttpServer.socket_fd): a
 * stop reads it there from any thread. */
static void server_set_listener(HttpServer* server, int fd) {
    pthread_mutex_lock(&server->live_lock);
    server->socket_fd = fd;
    pthread_mutex_unlock(&server->live_lock);
}

/* Takes the listening socket out of the server, then closes it. */
static void server_close_listener(HttpServer* server) {
    pthread_mutex_lock(&server->live_lock);
    int fd = server->socket_fd;
    server->socket_fd = -1;
    pthread_mutex_unlock(&server->live_lock);
    if (fd < 0) return;
#ifdef _WIN32
    closesocket(fd);
#else
    close(fd);
#endif
}

int http_server_bind_raw(HttpServer* server, const char* host, int port) {
    /* A name binds the address it resolves to, never every interface
     * (#2639); "::" binds both families. See aether_addr_bind. */
    struct sockaddr_storage addr;
    socklen_t addr_len = 0;
    char why[128];
    server->error[0] = '\0';
    if (aether_addr_bind(host, port, &addr, &addr_len) != 0)
        return server_fail(server, "cannot resolve host %s", host);

    /* Made in a local and published under live_lock once it listens: a stop
     * on another thread reads the field there, and a failed bind leaves it
     * -1, as it did. */
    int fd = aether_addr_listen_socket(&addr);
    if (fd < 0) {
        server_set_listener(server, -1);
        return server_fail(server, "cannot create socket: %s", socket_error_text(why, sizeof why));
    }

    if (bind(fd, (struct sockaddr*)&addr, addr_len) < 0) {
        char where[300];
        server_fail(server, "cannot bind %s: %s", aether_addr_authority(where, sizeof where, host, port),
                    socket_error_text(why, sizeof why));
        close(fd);
        server_set_listener(server, -1);
        return -1;
    }

    if (listen(fd, server->max_connections) < 0) {
        char where[300];
        server_fail(server, "cannot listen on %s: %s", aether_addr_authority(where, sizeof where, host, port),
                    socket_error_text(why, sizeof why));
        close(fd);
        server_set_listener(server, -1);
        return -1;
    }
    server_set_listener(server, fd);
    
    // Update the host (a copy first: `host` may be the run's own copy).
    char* new_host = strdup(host);
    if (new_host) server_replace_host(server, new_host);

    // Resolve an OS-assigned port (port 0): the kernel picked a real
    // port at bind() time, but `port` is still 0 here. getsockname() the
    // bound socket and write the actual port back so dynamic-port users
    // (parallel test runners, the VCR embed layer) can read it via
    // http_server_port(). vcr_embed_abi_wish.md open question 3.
    // One store, of the port as bound: another thread may be reading it
    // (http_server_port) while the server's own thread binds.
    int bound_port = port;
    if (port == 0) {
        struct sockaddr_storage bound;
        socklen_t blen = sizeof(bound);
        if (getsockname(fd, (struct sockaddr*)&bound, &blen) == 0) {
            bound_port = aether_addr_port(&bound);
        }
    }
    server->port = bound_port;

    return 0;
}

// Resolved listening port. For a server bound with port 0 this is the
// OS-assigned port (see the getsockname() in http_server_bind_raw);
// otherwise it echoes the requested port. Returns 0 if unbound.
int http_server_port(HttpServer* server) {
    return server ? server->port : 0;
}

// Request parsing
//
// Two entry points:
//
//   http_parse_request_n(buf, len) — length-aware. `len` is the
//     authoritative byte count of the request slice; the body parse
//     clamps `Content-Length` against the remaining bytes after the
//     header block, so a client-supplied `Content-Length: 99999` with
//     a 19-byte body no longer crashes via memcpy-overread (the bug
//     ASan caught in PR #532 on the pre-existing
//     `http_server_post_with_body` fixture).
//
//   http_parse_request(raw) — thin wrapper for legacy text-shaped
//     callers; calls `_n(raw, strlen(raw))`.
//
// Implementation note: the request-line and header parsing still use
// strstr, which means `buf` must be NUL-terminated at offset `len`
// (the wire-protocol caller already NUL-pokes its receive buffer for
// this reason; the wrapper above terminates by construction). `len`
// is consulted only for the body-bounds clamp — exactly the place
// where binary payloads with embedded NULs need it.
/* Parse into an object the caller owns.
 *
 * On failure it frees what it managed to fill in but never the object itself,
 * because the caller may be reusing one it owns: freeing that would hand back
 * a pointer to memory the caller still holds. */
/* The strings a parse fills in come from the request's arena when it has one
 * and they fit, and from the ordinary allocator otherwise. A parse takes all
 * of them from one place or the other, never a mixture, because their origin
 * is recorded by a single flag on the request; req_arena_ready decides that
 * once, up front, from the size of the request being parsed.
 *
 * A proxied request allocated about two dozen of these and freed them a
 * moment later: the method, the path, the version, and a pair per header. */
static char* req_alloc(HttpRequest* req, size_t n) {
    if (req->arena_backed) {
        void* p = http_arena_alloc((HttpArena*)req->arena, n);
        if (p) return (char*)p;
        /* Cannot happen: req_arena_ready reserved room for the whole request
         * before the flag was set. Falling back would mix origins, so the
         * parse fails instead of leaving a pointer the reset cannot classify. */
        return NULL;
    }
    return (char*)malloc(n);
}

static void req_release(HttpRequest* req, void* p) {
    if (!req->arena_backed) free(p);
}

/* Header arrays holding at least `want` slots, keeping what they hold: 1, or
 * 0 when the allocator refused. They grow and never shrink (#3234). A
 * capacity nobody recorded (header_cap 0) is read as the headers held, and
 * grown to no less than HTTP_MAX_HEADERS, so arrays sized by someone else
 * are not cut below what a parse puts in them. */
static int req_header_room(HttpRequest* req, int want) {
    int have = req->header_cap > req->header_count ? req->header_cap : req->header_count;
    if (req->header_keys && req->header_values && have >= want) return 1;
    int grown = want > have ? want : have;
    if (req->header_cap == 0 && grown < HTTP_MAX_HEADERS) grown = HTTP_MAX_HEADERS;
    char** keys = (char**)realloc(req->header_keys, sizeof(char*) * (size_t)grown);
    if (!keys) return 0;
    req->header_keys = keys;
    char** values = (char**)realloc(req->header_values, sizeof(char*) * (size_t)grown);
    if (!values) return 0;    /* the keys grew, which costs nothing but space */
    req->header_values = values;
    req->header_cap = grown;
    return 1;
}

/* An arena-backed request's strings, copied out of the arena, so that one can
 * be replaced and freed like any other (#3234): a parse takes them all from
 * the arena or none (arena_backed), and an edit keeps it that way by moving
 * them all. 0, or -1 when the allocator refused, the request unchanged. The
 * arena keeps its copies until its owner resets it. */
static int req_own_strings(HttpRequest* req) {
    if (!req->arena_backed) return 0;
    int n = req->header_count;
    char* fixed[4] = { req->method, req->path, req->query_string, req->http_version };
    char* copy[4] = { NULL, NULL, NULL, NULL };
    char** keys = n ? (char**)calloc((size_t)n, sizeof(char*)) : NULL;
    char** values = n ? (char**)calloc((size_t)n, sizeof(char*)) : NULL;
    int ok = n == 0 || (keys && values);
    for (int i = 0; ok && i < 4; i++)
        if (fixed[i] && !(copy[i] = strdup(fixed[i]))) ok = 0;
    for (int i = 0; ok && i < n; i++) {
        if (req->header_keys[i] && !(keys[i] = strdup(req->header_keys[i]))) ok = 0;
        if (ok && req->header_values[i] && !(values[i] = strdup(req->header_values[i]))) ok = 0;
    }
    if (!ok) {
        for (int i = 0; i < 4; i++) free(copy[i]);
        for (int i = 0; i < n && keys && values; i++) { free(keys[i]); free(values[i]); }
        free(keys);
        free(values);
        return -1;
    }
    req->method = copy[0];
    req->path = copy[1];
    req->query_string = copy[2];
    req->http_version = copy[3];
    for (int i = 0; i < n; i++) {
        req->header_keys[i] = keys[i];
        req->header_values[i] = values[i];
    }
    free(keys);
    free(values);
    req->arena_backed = 0;
    return 0;
}

int http_request_set_header(HttpRequest* req, const char* name, const char* value) {
    if (!req || !name || !value) return -1;
    if (req_own_strings(req) != 0) return -1;
    for (int i = 0; i < req->header_count; i++) {
        if (!req->header_keys[i] || strcasecmp(req->header_keys[i], name) != 0) continue;
        char* v = strdup(value);
        if (!v) return -1;
        free(req->header_values[i]);
        req->header_values[i] = v;
        return 0;
    }
    if (!req_header_room(req, req->header_count + 1)) return -1;
    char* k = strdup(name);
    char* v = strdup(value);
    if (!k || !v) { free(k); free(v); return -1; }
    req->header_keys[req->header_count] = k;
    req->header_values[req->header_count] = v;
    req->header_count++;
    return 0;
}

/* The headers after a removed one move down, so the rest keep their order,
 * which is the order they are forwarded in. An arena-backed request's strings
 * are the arena's, so they are dropped, not freed. */
void http_request_remove_header(HttpRequest* req, const char* name) {
    if (!req || !name || !req->header_keys || !req->header_values) return;
    int kept = 0;
    for (int i = 0; i < req->header_count; i++) {
        if (req->header_keys[i] && strcasecmp(req->header_keys[i], name) == 0) {
            if (!req->arena_backed) {
                free(req->header_keys[i]);
                free(req->header_values[i]);
            }
            continue;
        }
        req->header_keys[kept] = req->header_keys[i];
        req->header_values[kept] = req->header_values[i];
        kept++;
    }
    for (int i = kept; i < req->header_count; i++) {
        req->header_keys[i] = NULL;
        req->header_values[i] = NULL;
    }
    req->header_count = kept;
}

int http_request_set_path(HttpRequest* req, const char* path) {
    if (!req || !path) return -1;
    if (req_own_strings(req) != 0) return -1;
    char* p = strdup(path);
    if (!p) return -1;
    free(req->path);
    req->path = p;
    return 0;
}

/* Every string this parse produces is a copy of part of the request, so the
 * request's own length bounds the bytes they hold. Each also carries a
 * terminator and is rounded up to the arena's alignment, and there are at
 * most four fixed strings plus a pair per header.
 *
 * The reservation has to cover the worst case exactly, because req_alloc has
 * nowhere to go if the arena runs out mid-parse: falling back to malloc would
 * mix origins that a single flag cannot describe, so it fails the parse and
 * the connection is dropped. Reserving all of it up front is what makes that
 * branch unreachable. */
static void req_arena_ready(HttpRequest* req, size_t len) {
    HttpArena* a = (HttpArena*)req->arena;
    const size_t strings = 4u + 2u * (size_t)HTTP_MAX_HEADERS;
    const size_t slack   = strings * (1u + sizeof(void*) - 1u);
    req->arena_backed = (a && http_arena_avail(a) >= len + slack) ? 1 : 0;
}

static HttpRequest* http_parse_request_n_impl(HttpRequest* req,
                                              const char* buf, size_t len) {
    if (!buf || !req) return NULL;
    req_arena_ready(req, len);
    const char* raw_request = buf;

    // Parse request line: METHOD /path HTTP/1.1
    const char* line_end = strstr(raw_request, "\r\n");
    if (!line_end) {
        return NULL;
    }
    
    /* The request line is attacker-controlled and arbitrarily long: a URL
     * longer than this buffer used to be copied into it anyway, off the end
     * of the stack frame, which any client could do with one long path. The
     * caller rejects an over-long line with 414 before reaching here; this
     * bound is the one that has to hold whoever the caller turns out to be. */
    char request_line[HTTP_MAX_REQUEST_LINE];
    size_t line_len = (size_t)(line_end - raw_request);
    if (line_len >= sizeof(request_line)) {
        return NULL;
    }
    memcpy(request_line, raw_request, line_len);
    request_line[line_len] = '\0';
    
    // Extract method
    char* space = strchr(request_line, ' ');
    if (!space) {
        return NULL;
    }

    /* method SP request-target SP HTTP-version (RFC 9112 3), the method a
     * token and the target a non-empty run with no control byte in it. The
     * parser took whatever lay between the spaces: "G@T", an empty method
     * (" / HTTP/1.1"), an empty target ("GET  HTTP/1.1"), and a target with
     * a tab or a CR in it, which the reverse proxy then wrote into the
     * request line it sent upstream (found by tests/fuzz/http_head). Each
     * is a request line that is not one, answered 400. */
    {
        const char* target = space + 1;
        const char* target_end = strchr(target, ' ');
        if (space == request_line || !target_end || target_end == target) return NULL;
        *space = '\0';
        int method_ok = http_header_name_ok(request_line);
        *space = ' ';
        if (!method_ok) return NULL;
        for (const char* c = target; c < target_end; c++)
            if ((unsigned char)*c < 0x20 || (unsigned char)*c == 0x7f) return NULL;
    }

    int method_len = space - request_line;
    req->method = req_alloc(req, (size_t)method_len + 1);
    if (!req->method) return NULL;
    memcpy(req->method, request_line, method_len);
    req->method[method_len] = '\0';

    // Extract path and query string
    char* path_start = space + 1;
    char* path_end = strchr(path_start, ' ');
    if (!path_end) {
        /* Released and forgotten: http_parse_request_n frees what a failed
         * parse left in the request, and a request line with no version
         * ("GET /x") had it free the method a second time, corrupting the
         * heap on one line from any client (found by tests/fuzz/http_head). */
        req_release(req, req->method);
        req->method = NULL;
        return NULL;
    }

    char* query = strchr(path_start, '?');
    if (query && query < path_end) {
        // Has query string
        int path_len = query - path_start;
        req->path = req_alloc(req, (size_t)path_len + 1);
        if (!req->path) { req_release(req, req->method); req->method = NULL; return NULL; }
        memcpy(req->path, path_start, path_len);
        req->path[path_len] = '\0';

        int query_len = path_end - query - 1;
        req->query_string = req_alloc(req, (size_t)query_len + 1);
        if (!req->query_string) {
            req_release(req, req->path); req->path = NULL; req_release(req, req->method); req->method = NULL; return NULL;
        }
        memcpy(req->query_string, query + 1, query_len);
        req->query_string[query_len] = '\0';
    } else {
        // No query string
        int path_len = path_end - path_start;
        req->path = req_alloc(req, (size_t)path_len + 1);
        if (!req->path) { req_release(req, req->method); req->method = NULL; return NULL; }
        memcpy(req->path, path_start, path_len);
        req->path[path_len] = '\0';
        req->query_string = NULL;
    }
    
    // Extract HTTP version
    char* version_start = path_end + 1;
    /* #2760: only an HTTP/1.x request reaches this parser (an h2 preface is
     * taken before it), and its version is `HTTP/1.0` or `HTTP/1.1`.
     * Anything else is not an HTTP request line: `THIS IS NOT HTTP` was
     * answered 404 for the path `IS`, on a connection kept open for the next
     * request of a client that never sends one. It fails the parse, and the
     * caller answers 400 and closes. */
    if (strcmp(version_start, "HTTP/1.1") != 0 && strcmp(version_start, "HTTP/1.0") != 0) {
        req_release(req, req->query_string); req->query_string = NULL;
        req_release(req, req->path); req->path = NULL;
        req_release(req, req->method); req->method = NULL;
        return NULL;
    }
    size_t version_len = strlen(version_start);
    req->http_version = req_alloc(req, version_len + 1);
    if (req->http_version) memcpy(req->http_version, version_start, version_len + 1);
    
    // Parse headers
    /* A reused request arrives with these already allocated, which is the
     * point of reusing it: the arrays outlive a request perfectly well. They
     * have to hold HTTP_MAX_HEADERS, and arrays someone else sized may not:
     * use_real_ip's append used to realloc them to one past the headers they
     * held, and the next parse into the request wrote past the end (#3234).
     * req_header_room grows them; it never shrinks them. */
    req->header_count = 0;
    if (!req_header_room(req, HTTP_MAX_HEADERS)) {
        free(req->header_keys);   req->header_keys = NULL;
        free(req->header_values); req->header_values = NULL;
        req->header_cap = 0;
    }
    // If either array failed to allocate, drop both and skip storing headers
    // (the loop below still runs to advance past them to the body) rather than
    // writing strdup results through a NULL array pointer.
    if (!req->header_keys || !req->header_values) {
        free(req->header_keys);   req->header_keys = NULL;
        free(req->header_values); req->header_values = NULL;
    }

    const char* header_start = line_end + 2;
    while (1) {
        line_end = strstr(header_start, "\r\n");
        if (!line_end || line_end == header_start) {
            // End of headers
            if (line_end) {
                header_start = line_end + 2;
            }
            break;
        }
        
        /* A header line is attacker-controlled and arbitrarily long. Copying
         * one longer than this buffer wrote off the end of the stack frame,
         * which any client could do with one long header value. The caller
         * answers 431 before reaching here; this bound is what holds if some
         * other caller does not. */
        char header_line[HTTP_MAX_HEADER_LINE];
        line_len = (size_t)(line_end - header_start);
        if (line_len >= sizeof(header_line)) break;
        memcpy(header_line, header_start, line_len);
        header_line[line_len] = '\0';
        
        char* colon = strchr(header_line, ':');
        if (colon && req->header_count < HTTP_MAX_HEADERS && req->header_keys && req->header_values) {
            *colon = '\0';
            char* key = header_line;
            char* value = colon + 1;

            /* The value without the optional whitespace around it, a space
             * or a tab on either side (RFC 9112 5: field-name ":" OWS
             * field-value OWS), as the head check reads it. Only leading
             * spaces went, so "X:\tv \t" was "\tv \t" here and "v" there, and
             * a handler or an upstream comparing a value whole saw another
             * one (found by tests/fuzz/http_head). */
            while (*value == ' ' || *value == '\t') value++;
            char* value_end = value + strlen(value);
            while (value_end > value && (value_end[-1] == ' ' || value_end[-1] == '\t')) value_end--;
            *value_end = '\0';

            // Store only if both copies succeed; a NULL key/value would later
            // crash header lookup (strcasecmp) or serialization (strlen).
            size_t kl = strlen(key), vl = strlen(value);
            char* kd = req_alloc(req, kl + 1);
            char* vd = req_alloc(req, vl + 1);
            if (kd) memcpy(kd, key, kl + 1);
            if (vd) memcpy(vd, value, vl + 1);
            if (kd && vd) {
                req->header_keys[req->header_count] = kd;
                req->header_values[req->header_count] = vd;
                req->header_count++;
            } else {
                req_release(req, kd);
                req_release(req, vd);
            }
        }
        
        header_start = line_end + 2;
    }
    
    // Parse body. Binary bodies (Content-Encoding: x-lzf, gzip, etc., or
    // any application/octet-stream payload) may contain embedded NUL
    // bytes. The caller (see http_server_accept_loop's request-buffer
    // assembly) reads Content-Length bytes off the wire and NUL-
    // terminates the slice for header parsing, so the body bytes are
    // present at *header_start* — they just don't survive a strdup/strlen
    // pair. Honour the parsed Content-Length header to memcpy the exact
    // byte count, clamped against `body_avail` (what's actually buffered
    // — defends against a malicious or buggy client lying with an
    // oversized Content-Length, which would otherwise memcpy past the
    // buffer). Without a Content-Length the body is every byte of the
    // slice after the head, counted by `len`: that is how the worker hands
    // over a chunked body it decoded, and a strdup there cut a binary
    // upload at its first NUL byte, the length with it.
    long body_cl = -1;
    for (int hi = 0; hi < req->header_count; hi++) {
        if (req->header_keys[hi] &&
            strcasecmp(req->header_keys[hi], "Content-Length") == 0 &&
            req->header_values[hi]) {
            body_cl = strtol(req->header_values[hi], NULL, 10);
            if (body_cl < 0) body_cl = -1;
            break;
        }
    }
    size_t body_offset = (size_t)(header_start - raw_request);
    size_t body_avail = (body_offset <= len) ? (len - body_offset) : 0;
    if (body_cl >= 0) {
        size_t copy_n = (size_t)body_cl;
        if (copy_n > body_avail) copy_n = body_avail;
        req->body = (char*)malloc(copy_n + 1);
        if (req->body) {
            if (copy_n > 0) memcpy(req->body, header_start, copy_n);
            req->body[copy_n] = '\0';
            req->body_length = copy_n;
        } else {
            req->body_length = 0;
        }
    } else if (body_avail > 0) {
        req->body = (char*)malloc(body_avail + 1);
        if (req->body) {
            memcpy(req->body, header_start, body_avail);
            req->body[body_avail] = '\0';
        }
        req->body_length = req->body ? body_avail : 0;
    } else {
        req->body = NULL;
        req->body_length = 0;
    }
    
    req->param_keys = NULL;
    req->param_values = NULL;
    req->param_count = 0;

    return req;
}

HttpRequest* http_parse_request(const char* raw_request) {
    if (!raw_request) return NULL;
    return http_parse_request_n(raw_request, strlen(raw_request));
}

const char* http_get_header(HttpRequest* req, const char* key) {
    if (!req || !key || !req->header_keys || !req->header_values) return NULL;
    for (int i = 0; i < req->header_count; i++) {
        if (!req->header_keys[i]) continue;
        if (strcasecmp(req->header_keys[i], key) == 0) {
            return req->header_values[i];
        }
    }
    return NULL;
}

// Parse req->query_string into req->query_keys / query_values once and
// cache on the request. Called lazily from http_get_query_param so any
// request that never asks for a query param pays nothing.
//
// The previous implementation walked the raw query_string on every call
// with strstr and returned a pointer into a function-local static buffer
// (#625): two sequential calls overwrote the buffer, so the first call's
// returned pointer aliased the second call's value. With a real per-key
// array each call returns a stable per-request pointer.
static void http_parse_query_locked(HttpRequest* req) {
    req->query_parsed = 1;
    if (!req->query_string || !*req->query_string) return;

    // First pass: count pairs (one per '&' boundary, plus the tail).
    int cap = 1;
    for (const char* p = req->query_string; *p; p++) {
        if (*p == '&') cap++;
    }
    req->query_keys   = (char**)calloc((size_t)cap, sizeof(char*));
    req->query_values = (char**)calloc((size_t)cap, sizeof(char*));
    if (!req->query_keys || !req->query_values) {
        free(req->query_keys);   req->query_keys = NULL;
        free(req->query_values); req->query_values = NULL;
        return;
    }

    const char* cur = req->query_string;
    while (*cur) {
        const char* amp = strchr(cur, '&');
        size_t pair_len = amp ? (size_t)(amp - cur) : strlen(cur);
        const char* eq = (const char*)memchr(cur, '=', pair_len);
        if (pair_len > 0 && eq && eq > cur) {
            size_t klen = (size_t)(eq - cur);
            size_t vlen = pair_len - klen - 1;
            char* k = (char*)malloc(klen + 1);
            char* v = (char*)malloc(vlen + 1);
            if (k && v) {
                memcpy(k, cur, klen); k[klen] = '\0';
                memcpy(v, eq + 1, vlen); v[vlen] = '\0';
                req->query_keys[req->query_count]   = k;
                req->query_values[req->query_count] = v;
                req->query_count++;
            } else {
                free(k); free(v);
            }
        }
        // Bare-key form (`?foo&bar=1`) is silently skipped — matches the
        // previous behaviour where strchr('=') would return NULL on it.
        if (!amp) break;
        cur = amp + 1;
    }
}

const char* http_get_query_param(HttpRequest* req, const char* key) {
    if (!req || !key) return NULL;
    if (!req->query_parsed) http_parse_query_locked(req);
    for (int i = 0; i < req->query_count; i++) {
        if (strcmp(req->query_keys[i], key) == 0) {
            return req->query_values[i];
        }
    }
    return NULL;
}

const char* http_get_path_param(HttpRequest* req, const char* key) {
    for (int i = 0; i < req->param_count; i++) {
        if (strcmp(req->param_keys[i], key) == 0) {
            return req->param_values[i];
        }
    }
    return NULL;
}

/* Return a request to the state a freshly parsed one starts from, keeping the
 * arrays it fills.
 *
 * Parsing a request allocates the object, three pairs of pointer arrays, and
 * a string per header name and value. A connection serves many requests, and
 * the arrays are the same size every time, so they are kept and only what a
 * request filled in is freed.
 */
void http_request_reset(HttpRequest* req) {
    if (!req) return;

    /* Strings the last parse took from an arena are released by resetting the
     * arena, and handing one to free() would give the allocator a pointer into
     * the middle of a block it never issued. The body is never arena-backed:
     * it is one allocation and can be megabytes. */
    if (!req->arena_backed) {
        free(req->method);
        free(req->path);
        free(req->query_string);
        free(req->http_version);
    }
    req->method = NULL;
    req->path = NULL;
    req->query_string = NULL;
    req->http_version = NULL;
    free(req->body);         req->body = NULL;
    req->body_length = 0;

    for (int i = 0; i < req->header_count; i++) {
        if (!req->arena_backed) {
            free(req->header_keys[i]);
            free(req->header_values[i]);
        }
        req->header_keys[i] = NULL;
        req->header_values[i] = NULL;
    }
    req->header_count = 0;
    req->arena_backed = 0;

    /* Params and query are allocated on demand and at varying sizes, so they
     * are released rather than kept: holding a pointer to a differently sized
     * array is how a reuse turns into a corruption. */
    for (int i = 0; i < req->param_count; i++) {
        free(req->param_keys[i]);
        free(req->param_values[i]);
    }
    free(req->param_keys);   req->param_keys = NULL;
    free(req->param_values); req->param_values = NULL;
    req->param_count = 0;

    for (int i = 0; i < req->query_count; i++) {
        free(req->query_keys[i]);
        free(req->query_values[i]);
    }
    free(req->query_keys);   req->query_keys = NULL;
    free(req->query_values); req->query_values = NULL;
    req->query_count = 0;

    req->stream_conn = NULL;
    req->stream_total = 0;
    req->stream_consumed = 0;
    req->body_max = 0;
    req->body_refused = 0;
    req->body_timed_out = 0;
}

/* Parse into an object the caller owns, reusing what it already holds. */
HttpRequest* http_parse_request_into(HttpRequest* req, const char* buf, size_t len) {
    if (!req) return NULL;
    http_request_reset(req);
    req->arena = NULL;
    return http_parse_request_n_impl(req, buf, len);
}

HttpRequest* http_parse_request_arena(HttpRequest* req, const char* buf,
                                      size_t len, void* arena) {
    if (!req) return NULL;
    http_request_reset(req);     /* frees the last parse under ITS own rule */
    req->arena = arena;
    return http_parse_request_n_impl(req, buf, len);
}


/* Parse into a fresh object, which is what most callers want. */
HttpRequest* http_parse_request_n(const char* buf, size_t len) {
    if (!buf) return NULL;
    HttpRequest* req = (HttpRequest*)calloc(1, sizeof(HttpRequest));
    if (!req) return NULL;
    HttpRequest* parsed = http_parse_request_n_impl(req, buf, len);
    if (!parsed) {
        http_request_free(req);
        return NULL;
    }
    return parsed;
}

void http_request_free(HttpRequest* req) {
    if (!req) return;
    
    if (!req->arena_backed) {
        free(req->method);
        free(req->path);
        free(req->query_string);
        free(req->http_version);
    }
    free(req->body);

    for (int i = 0; i < req->header_count; i++) {
        if (!req->arena_backed) {
            free(req->header_keys[i]);
            free(req->header_values[i]);
        }
    }
    free(req->header_keys);
    free(req->header_values);
    
    for (int i = 0; i < req->param_count; i++) {
        free(req->param_keys[i]);
        free(req->param_values[i]);
    }
    free(req->param_keys);
    free(req->param_values);

    for (int i = 0; i < req->query_count; i++) {
        free(req->query_keys[i]);
        free(req->query_values[i]);
    }
    free(req->query_keys);
    free(req->query_values);

    free(req->remote_addr);
    free(req->local_addr);

    free(req);
}

// Response building
/* Set *slot to `text`, reusing the string already there when `text` fits in
 * it (#1739).
 *
 * #1739's allocation census found response headers costing two strdups
 * apiece on every request -- eleven allocations a request, most of them
 * rebuilding text that was already sitting in the response from the last
 * one. Putting a header's name and value in a single block would halve
 * that, and was rejected: each of these strings being its own allocation
 * is a convention C outside the library relies on --
 * tests/integration/http_external_ptr frees `header_keys[i]` and
 * `header_values[i]` one by one -- and changing it would be the same kind
 * of ABI break as #2169, which removed symbols C consumers linked against.
 *
 * Reusing the allocation keeps that convention whole: the slot is still one
 * malloc'd string that free() releases. An overwrite that is no longer
 * than what is there -- a handler's `Content-Type: text/plain` over the
 * default `text/html; charset=utf-8`, and every default a reused response
 * starts with -- costs no allocation at all.
 *
 * Returns 0 only when a longer string was needed and could not be had; the
 * slot then keeps its old contents, which is what the callers want. */
static int http_str_assign(char** slot, const char* text) {
    size_t n = strlen(text);
    if (*slot && strlen(*slot) >= n) {
        memmove(*slot, text, n + 1);
        return 1;
    }
    char* d = strdup(text);
    if (!d) return 0;
    free(*slot);
    *slot = d;
    return 1;
}

HttpServerResponse* http_response_create(void) {
    HttpServerResponse* res = (HttpServerResponse*)calloc(1, sizeof(HttpServerResponse));
    if (!res) return NULL;
    res->status_code = 200;
    res->status_text = strdup("OK");
    res->header_keys = (char**)malloc(sizeof(char*) * 50);
    res->header_values = (char**)malloc(sizeof(char*) * 50);
    res->header_count = 0;
    res->body = NULL;
    res->body_length = 0;
    /* No sendfile path staged by default. */
    res->sendfile_fd = -1;
    res->sendfile_size = 0;
    res->takeover_conn = NULL;
    res->takeover_taken = 0;

    // Add default headers
    http_response_set_header(res, "Content-Type", "text/html; charset=utf-8");
    http_response_set_header(res, "Server", "Aether/1.0");

    return res;
}

/* Return a response to the state a fresh one is in, keeping what does not
 * change between requests.
 *
 * A connection serves many requests, and building a response for each one
 * costs eight allocations: the object, its status text, two arrays of fifty
 * header slots, and a string per key and value of the two default headers.
 * The arrays outlive a request perfectly well, so this frees what a request
 * filled in and leaves the rest in place.
 *
 * Deliberately not a memset: the header arrays and the body capacity are the
 * point of reusing it, and zeroing them would leak both.
 */
void http_response_reset(HttpServerResponse* res) {
    if (!res) return;

    /* Slots 0 and 1 are about to be the two defaults again, so their strings
     * are kept for http_str_assign below to overwrite; everything the request
     * added past them goes. (#1739) */
    int reusable = res->header_count < 2 ? res->header_count : 2;
    for (int i = reusable; i < res->header_count; i++) {
        free(res->header_keys[i]);
        free(res->header_values[i]);
        res->header_keys[i] = NULL;
        res->header_values[i] = NULL;
    }
    res->header_count = 0;

    aether_caps_free(res->body, res->body_cap);
    res->body = NULL;
    res->body_length = 0;
    res->body_cap = 0;

    if (res->sendfile_fd >= 0) {
        close(res->sendfile_fd);
        res->sendfile_fd = -1;
    }
    res->sendfile_size = 0;
    res->takeover_conn = NULL;
    res->takeover_taken = 0;

    /* "OK" fits in whatever status text the last request left, so this is
     * a copy, not a free and an allocation. */
    if (!http_str_assign(&res->status_text, "OK")) {
        free(res->status_text);
        res->status_text = NULL;
    }
    res->status_code = 200;

    /* The defaults, written into the strings the kept slots already hold.
     * A slot that cannot be reused -- none kept, or a longer text that could
     * not be allocated -- is released and the default added the ordinary
     * way, so a failure costs the reuse, never a header. */
    static const char* const default_key[2] = { "Content-Type", "Server" };
    static const char* const default_val[2] = {
        "text/html; charset=utf-8", "Aether/1.0"
    };
    for (int i = 0; i < 2; i++) {
        if (i < reusable &&
            http_str_assign(&res->header_keys[i], default_key[i]) &&
            http_str_assign(&res->header_values[i], default_val[i])) {
            res->header_count = i + 1;
            continue;
        }
        for (int j = i; j < reusable; j++) {
            free(res->header_keys[j]);
            free(res->header_values[j]);
            res->header_keys[j] = NULL;
            res->header_values[j] = NULL;
        }
        reusable = i;
        http_response_set_header(res, default_key[i], default_val[i]);
    }
}

void http_response_set_status(HttpServerResponse* res, int code) {
    if (!res) return;
    res->status_code = code;
    free(res->status_text);
    res->status_text = strdup(http_status_text(code));
}

int http_response_get_status(HttpServerResponse* res) {
    return res ? res->status_code : 0;
}

/* The reverse proxy's options, if this server has one mounted.
 *
 * The event driver needs them because it runs the proxy exchange itself. It
 * finds them by looking for the proxy's own middleware in the chain rather
 * than being told, so a server that does not proxy simply has none and the
 * driver is not used.
 */
void* http_server_proxy_opts(HttpServer* server) {
    if (!server) return NULL;
    for (HttpMiddlewareNode* n = server->middleware_chain; n; n = n->next) {
        if (n->middleware == aether_middleware_reverse_proxy) return n->user_data;
    }
    return NULL;
}

/* Room for one more header in `res`'s arrays: 1, or 0 when it cannot be
 * made. They start with 50 slots (http_response_create, or the lazy
 * allocation in the setters) and double when full. The capacity is not
 * stored, since the struct's layout is part of the ABI, so it is the one the
 * count implies: 50, then 100, 200 and so on. A response held 50 headers and
 * dropped the rest without a word, so a proxied response with more lost
 * them on the copying path while the pass-through forwarded them (#3749,
 * found by the proxy-response fuzzer). */
static int response_header_room(HttpServerResponse* res) {
    int cap = 50;
    while (cap < res->header_count && cap <= INT_MAX / 4) cap *= 2;
    if (res->header_count < cap) return 1;
    if (cap > INT_MAX / 4) return 0;
    char** keys = (char**)realloc(res->header_keys, sizeof(char*) * (size_t)cap * 2);
    if (!keys) return 0;
    res->header_keys = keys;
    char** values = (char**)realloc(res->header_values, sizeof(char*) * (size_t)cap * 2);
    if (!values) return 0;
    res->header_values = values;
    return 1;
}

void http_response_set_header(HttpServerResponse* res, const char* key, const char* value) {
    if (!res) return;
    /* A header carrying a line ending would be written into the response head
     * verbatim and read back by the client as headers of its own, and a
     * doubled one ends the head and starts a second response (CWE-113). An
     * application that reflects anything a user supplied into a header is the
     * ordinary way this happens. The header is dropped rather than repaired:
     * this returns void, and emitting something other than what was asked for
     * is worse than emitting nothing. */
    if (!http_header_name_ok(key) || !http_header_value_ok(value)) return;

    // Lazy-allocate the header arrays. http_response_create() sets them
    // up eagerly, but external callers constructing the response struct
    // themselves (e.g. a C dispatch layer that wants to hand a response
    // into Aether handlers) only zero the struct. Without this, the
    // strdup-into-NULL below was a crash on the first header write.
    if (!res->header_keys || !res->header_values) {
        res->header_keys = (char**)calloc(50, sizeof(char*));
        res->header_values = (char**)calloc(50, sizeof(char*));
        res->header_count = 0;
        if (!res->header_keys || !res->header_values) return;
    }

    // Check if header exists, update it -- in place when the new value fits,
    // and keeping the existing value if a longer one cannot be allocated.
    for (int i = 0; i < res->header_count; i++) {
        if (strcasecmp(res->header_keys[i], key) == 0) {
            (void)http_str_assign(&res->header_values[i], value);
            return;
        }
    }

    // Add new header, growing the arrays when full. Store only if both copies
    // succeed; a NULL key would crash the strcasecmp above on the next call,
    // a NULL value the serializer's strlen.
    if (!response_header_room(res)) return;
    char* kd = strdup(key);
    char* vd = strdup(value);
    if (!kd || !vd) { free(kd); free(vd); return; }
    res->header_keys[res->header_count] = kd;
    res->header_values[res->header_count] = vd;
    res->header_count++;
}

// Drop every header currently set on the response, including the
// defaults (`Content-Type: text/html; charset=utf-8` and `Server:
// Aether/1.0`) that http_response_create injects. Used by the VCR
// dispatcher to reset the response to a blank slate before emitting
// the tape's recorded headers verbatim — record/replay must serve
// exactly what was captured, not Aether's defaults overlaid on top.
//
// Leaves the header_keys/header_values arrays allocated so subsequent
// set_header / add_header calls don't have to re-malloc.
void http_response_clear_headers(HttpServerResponse* res) {
    if (!res) return;
    if (!res->header_keys || !res->header_values) return;
    for (int i = 0; i < res->header_count; i++) {
        free(res->header_keys[i]);
        free(res->header_values[i]);
        res->header_keys[i] = NULL;
        res->header_values[i] = NULL;
    }
    res->header_count = 0;
}

// Append a header value verbatim, even if a header with the same name
// already exists. Use this for protocols that allow (or require)
// repeated headers — e.g. SVN's WebDAV uses 13+ `DAV:` response
// headers, each with a distinct value. The replace-on-duplicate
// behaviour of `set_header` collapses these to the last value, which
// breaks SVN clients. `add_header` preserves the wire order and
// multiplicity that the serializer at line 1149 emits as separate
// `Name: Value\r\n` lines.
//
// The arrays grow as set_header's do (response_header_room).
void http_response_add_header(HttpServerResponse* res, const char* key, const char* value) {
    if (!res) return;
    /* Same rejection as set_header: a line ending here splits the response. */
    if (!http_header_name_ok(key) || !http_header_value_ok(value)) return;
    if (!res->header_keys || !res->header_values) {
        res->header_keys = (char**)calloc(50, sizeof(char*));
        res->header_values = (char**)calloc(50, sizeof(char*));
        res->header_count = 0;
        if (!res->header_keys || !res->header_values) return;
    }
    if (!response_header_room(res)) return;
    char* kd = strdup(key);
    char* vd = strdup(value);
    if (!kd || !vd) { free(kd); free(vd); return; }
    res->header_keys[res->header_count] = kd;
    res->header_values[res->header_count] = vd;
    res->header_count++;
}

void http_response_set_body(HttpServerResponse* res, const char* body) {
    if (!res || !body) return;
    free(res->body);
    res->body = strdup(body);
    res->body_length = strlen(body);

    // Update Content-Length
    char len_str[32];
    snprintf(len_str, sizeof(len_str), "%zu", res->body_length);
    http_response_set_header(res, "Content-Length", len_str);
}

/* Length-aware sibling — binary-safe set_body. The plain set_body
 * above uses strdup + strlen, so any embedded NUL truncates the
 * payload and the wire body comes out short. Reach for this when
 * the body is binary content (gzip / image / packed binary) or
 * may otherwise contain NUL bytes mid-payload.
 *
 * `body` is treated as `length` bytes verbatim — no NUL termination
 * required from the caller, no NUL searching done internally. The
 * stored buffer is one byte longer than `length` and NUL-terminated
 * so any code path that reads it as a C string still sees a valid
 * pointer (it just won't see the bytes after the first NUL via
 * strlen). Issue: see svn-aether's svnserver_respond_binary_ok
 * shim, which exists only because this function didn't.
 *
 * `length < 0` is treated as a no-op. `length == 0` clears the body.
 * `body == NULL` with `length > 0` is a no-op (defensive — same as
 * how set_body rejects NULL body). */
void http_response_set_body_n(HttpServerResponse* res, const char* body, int length) {
    if (!res) return;
    if (length < 0) return;
    if (length > 0 && !body) return;

    /* Cap-aware (#343): res->body's allocation size is stored in
     * res->body_length (we always alloc length+1 but the +1 NUL
     * terminator is included in cap accounting too — track the
     * full allocation in res->body_cap so caps_free recovers the
     * exact byte count regardless of how the body was set). */
    aether_caps_free(res->body, res->body_cap);
    if (length == 0) {
        res->body = NULL;
        res->body_length = 0;
        res->body_cap = 0;
    } else {
        /* #3297: `body` is bytes, as the extern's plain `ptr` delivers a
         * string argument (its characters) and as every C caller passes
         * one. Asking them whether they are a string header misread an
         * upstream body or a cached one that began like a header, and
         * followed a pointer made of its bytes. */
        const char* src = body;
        size_t alloc_cap = (size_t)length + 1;
        res->body = (char*)aether_caps_malloc(alloc_cap);
        if (!res->body) {
            res->body_length = 0;
            res->body_cap = 0;
            return;
        }
        memcpy(res->body, src, (size_t)length);
        res->body[length] = '\0';
        res->body_length = (size_t)length;
        res->body_cap = alloc_cap;
    }

    char len_str[32];
    snprintf(len_str, sizeof(len_str), "%zu", res->body_length);
    http_response_set_header(res, "Content-Length", len_str);
}

void http_response_json(HttpServerResponse* res, const char* json) {
    http_response_set_header(res, "Content-Type", "application/json");
    http_response_set_body(res, json);
}

void* http_response_accept_tunnel(HttpServerResponse* res) {
    if (!res || res->takeover_taken || !res->takeover_conn) return NULL;

    HttpConn* conn = (HttpConn*)res->takeover_conn;
    if (!conn || conn->fd < 0) return NULL;

#ifdef AETHER_HAS_OPENSSL
    /* std.tcp operates on raw sockets; a TLS-wrapped HTTP connection
     * needs a different stream handle that preserves SSL_read/write. */
    if (conn->ssl || conn->pure_tls) return NULL;
#endif

    /* A raw TcpSocket cannot replay bytes the HTTP parser has already
     * read into HttpConn's keep-alive buffer. Refuse rather than drop
     * early tunnel bytes. Normal CONNECT clients wait for the 200
     * response before sending tunnel payload, so this is not hit in
     * the intended flow. */
    if (conn->write_pos > conn->read_pos) return NULL;

    size_t resp_len = 0;
    char* response_str = http_response_serialize_len(res, &resp_len);
    if (!response_str) return NULL;
    int sent = conn_send(conn, response_str, (int)resp_len);
    free(response_str);
    if (sent != (int)resp_len) return NULL;

    int fd = conn->fd;
    conn->fd = -1;
    res->takeover_taken = 1;
    res->takeover_conn = NULL;
    /* The descriptor is the program's now, and no longer the server's to
     * count against its address (#3750). */
    if (conn->ip_server) http_server_ip_release(conn->ip_server, &conn->ip);

    void* sock = tcp_socket_from_fd_owned(fd);
    if (!sock) {
        /* The fd has been closed by the adoption helper on failure;
         * suppress the normal response path because we already sent
         * the accepting response head. */
        return NULL;
    }
    return sock;
}

// Length-aware serializer. The body may be binary (gzip-compressed,
// other application/octet-stream payloads); the returned buffer is
// NOT a C string — caller must use *out_len, never strlen.
char* http_response_serialize_into(HttpServerResponse* res, char** buf,
                                   size_t* cap, size_t* out_len) {
    if (out_len) *out_len = 0;
    if (!res || !buf || !cap) return NULL;

    const char* status_text = res->status_text ? res->status_text : "";

    /* Size the status line from its parts rather than from a fixed headroom:
     * a caller-set status text longer than the guess used to be silently
     * truncated by snprintf. */
    size_t needed = sizeof("HTTP/1.1 ") + 16 + strlen(status_text) + 2;
    for (int i = 0; i < res->header_count; i++)
        needed += strlen(res->header_keys[i]) + strlen(res->header_values[i]) + 4;
    needed += 2;
    if (res->body) needed += res->body_length;

    if (*cap < needed + 1) {
        char* grown = (char*)realloc(*buf, needed + 1);
        if (!grown) return NULL;
        *buf = grown;
        *cap = needed + 1;
    }

    char* p = *buf;
    int n = snprintf(p, *cap, "HTTP/1.1 %d %s\r\n", res->status_code, status_text);
    if (n < 0) return NULL;
    p += n;

    /* memcpy with the lengths rather than snprintf per header: formatting a
     * header this way showed up in the proxy profile, and every length here
     * is already known. */
    for (int i = 0; i < res->header_count; i++) {
        size_t kl = strlen(res->header_keys[i]);
        size_t vl = strlen(res->header_values[i]);
        memcpy(p, res->header_keys[i], kl);      p += kl;
        *p++ = ':'; *p++ = ' ';
        memcpy(p, res->header_values[i], vl);    p += vl;
        *p++ = '\r'; *p++ = '\n';
    }
    *p++ = '\r'; *p++ = '\n';
    if (res->body && res->body_length > 0) {
        memcpy(p, res->body, res->body_length);
        p += res->body_length;
    }
    *p = '\0';

    if (out_len) *out_len = (size_t)(p - *buf);
    return *buf;
}

char* http_response_serialize_len(HttpServerResponse* res, size_t* out_len) {
    char*  buf = NULL;
    size_t cap = 0;
    char*  r = http_response_serialize_into(res, &buf, &cap, out_len);
    if (!r) free(buf);
    return r;
}

// String-shaped legacy serializer. Equivalent to the length-aware
// variant for text bodies; truncates at the first NUL in the body
// for binary responses (callers wanting binary support should use
// http_response_serialize_len directly). Kept for backward compat
// with downstream consumers.
char* http_response_serialize(HttpServerResponse* res) {
    size_t len = 0;
    return http_response_serialize_len(res, &len);
}

void http_server_response_free(HttpServerResponse* res) {
    if (res && res->sse_upgrade) { free(res->sse_upgrade); res->sse_upgrade = NULL; }
    if (res && res->chunked_stream) { free(res->chunked_stream); res->chunked_stream = NULL; }
    if (!res) return;

    free(res->status_text);
    /* Cap-aware (#343): body was alloc'd via aether_caps_malloc
     * (see http_response_set_body_n / sendfile-fallback read). */
    aether_caps_free(res->body, res->body_cap);

    for (int i = 0; i < res->header_count; i++) {
        free(res->header_keys[i]);
        free(res->header_values[i]);
    }
    free(res->header_keys);
    free(res->header_values);

    /* Issue #383: close any sendfile FD still owned by the response.
     * The connection writer normally closes it when the fast path
     * completes, but we close again here defensively for the
     * ineligible-fallback or error paths where the fd may still be
     * open. -1 indicates "already closed or never opened". */
    if (res->sendfile_fd >= 0) {
        close(res->sendfile_fd);
        res->sendfile_fd = -1;
    }

    free(res);
}

// Routing
void http_server_add_route(HttpServer* server, const char* method, const char* path, HttpHandler handler, void* user_data) {
    HttpRoute* route = (HttpRoute*)malloc(sizeof(HttpRoute));
    if (!route) return;
    route->method = strdup(method);
    route->path_pattern = strdup(path);
    // A NULL method/path_pattern would crash route matching's strcmp; drop the
    // half-built route rather than register it.
    if (!route->method || !route->path_pattern) {
        free(route->method);
        free(route->path_pattern);
        free(route);
        return;
    }
    route->handler = handler;
    route->user_data = user_data;
    route->next = server->routes;
    server->routes = route;
}

void http_server_get(HttpServer* server, const char* path, HttpHandler handler, void* user_data) {
    http_server_add_route(server, "GET", path, handler, user_data);
}

void http_server_post(HttpServer* server, const char* path, HttpHandler handler, void* user_data) {
    http_server_add_route(server, "POST", path, handler, user_data);
}

void http_server_put(HttpServer* server, const char* path, HttpHandler handler, void* user_data) {
    http_server_add_route(server, "PUT", path, handler, user_data);
}

void http_server_delete(HttpServer* server, const char* path, HttpHandler handler, void* user_data) {
    http_server_add_route(server, "DELETE", path, handler, user_data);
}

static void server_add_middleware(HttpServer* server, HttpMiddleware middleware,
                                  void* user_data, void (*release)(void*),
                                  int loop_safe);

void http_server_use_middleware(HttpServer* server, HttpMiddleware middleware, void* user_data) {
    server_add_middleware(server, middleware, user_data, NULL, 0);
}

void http_server_use_middleware_owned(HttpServer* server, HttpMiddleware middleware,
                                      void* user_data, void (*release)(void*)) {
    server_add_middleware(server, middleware, user_data, release, 0);
}

/* A middleware that says it never blocks (#3214): the proxy event loop runs
 * it when it sits ahead of the proxy. The two registrations above stay not
 * loop-safe, because a program's middleware may block. */
void http_server_use_middleware_loop_safe(HttpServer* server, HttpMiddleware middleware,
                                          void* user_data, void (*release)(void*)) {
    server_add_middleware(server, middleware, user_data, release, 1);
}

static void server_add_middleware(HttpServer* server, HttpMiddleware middleware,
                                  void* user_data, void (*release)(void*),
                                  int loop_safe) {
    HttpMiddlewareNode* node = (HttpMiddlewareNode*)malloc(sizeof(HttpMiddlewareNode));
    if (!node) {
        /* Not installed: what it would have owned goes now. */
        if (release && user_data) release(user_data);
        return;
    }
    node->middleware = middleware;
    node->user_data = user_data;
    node->next = NULL;
    node->release = release;
    node->loop_safe = loop_safe;
    /* Append to the end of the chain so registration order matches
     * execution order — what every HTTP framework does, what the
     * std.http.middleware factories assume, and what the
     * documentation will say. (The earlier prepend-to-head shape
     * silently reversed the order, which only matters when more
     * than one middleware is installed; #260 Tier 1 is the first
     * caller that ever installs more than one.) */
    if (!server->middleware_chain) {
        server->middleware_chain = node;
    } else {
        HttpMiddlewareNode* tail = server->middleware_chain;
        while (tail->next) tail = tail->next;
        tail->next = node;
    }
    loop_plan_changed(server);   /* #3269 */
}

/* Response-transformer chain node. Hidden in .c — header only
 * forward-declares the struct via the field's `struct
 * HttpResponseTransformerNode*` reference so the type is stable
 * across translation units. */
struct HttpResponseTransformerNode {
    HttpResponseTransformer xform;
    void* user_data;
    struct HttpResponseTransformerNode* next;
    void (*release)(void*);   /* run on user_data by http_server_free (#3191) */
};

/* Per-request observation hook chain node (#260 Tier 3 F1/F2). */
struct HttpRequestHookNode {
    HttpRequestHook hook;
    void* user_data;
    /* #2910: frees user_data with the server, for a hook whose state the
     * server owns (the access logger, the metrics collector); NULL for a
     * hook the caller registered, whose state stays the caller's. */
    void (*release)(void*);
    /* 1 when the registration said the hook never blocks, so the proxy
     * event loop may run it (#3214). */
    int loop_safe;
    struct HttpRequestHookNode* next;
};

/* The first proxy mount in the chain, or NULL. */
static HttpMiddlewareNode* server_proxy_node(HttpServer* server) {
    for (HttpMiddlewareNode* n = server ? server->middleware_chain : NULL; n; n = n->next)
        if (n->middleware == aether_middleware_reverse_proxy) return n;
    return NULL;
}

/* May the proxy event loop serve this server's connections? A proxied
 * request gets on the loop exactly what it gets on the worker path: the
 * middleware ahead of the proxy, the proxy exchange, the request hooks on
 * the response. The loop runs all of them itself (#3214), so each has to be
 * safe to run there, which its registration says: a loop thread holds
 * hundreds of connections, and a middleware that waits on a database stalls
 * every one of them. One that is not loop-safe, ahead of the proxy or among
 * the hooks, sends the server's connections to the worker path, where it
 * runs as it always did. Before #3214 the loop ran the proxy exchange alone,
 * so it served only a server with the proxy first and no hook: it had
 * skipped use_real_ip, the rate limiter and basic auth ahead of the proxy
 * (#3203), and the access log and metrics (#3213). Response transformers
 * are the route handler's and do not touch a proxied response on either
 * path. Middleware after the proxy sees only what the proxy passes on,
 * which the loop gives the worker path (http_server_adopt_request). */
/* What the plan is made of, walked: the chain to the first mount and every
 * hook, and the TLS setup. */
static void loop_plan_make(HttpServer* server, HttpLoopPlan* plan) {
    HttpMiddlewareNode* proxy = server_proxy_node(server);
    plan->proxy_opts = proxy ? proxy->user_data : NULL;
    plan->before_proxy = proxy && proxy != server->middleware_chain;
    plan->chain_ok = proxy != NULL;
    /* The loop carries a client's TLS through OpenSSL only. A server on the
     * pure-Aether stack (AETHER_PURE_TLS=1, or a build without OpenSSL) has
     * no OpenSSL context: the loop closed every connection it took for one,
     * and a build without OpenSSL read the TLS bytes as HTTP (#3256). The
     * three fields are read together under tls_lock, which tls_apply_pem
     * swaps them under: a certificate reload from another thread while the
     * loop makes its plan raced with this read (TSan, #3542). */
    pthread_mutex_lock(&server->tls_lock);
    int tls_on = server->tls_enabled;
#ifdef AETHER_HAS_OPENSSL
    int tls_pure = server->is_pure_tls;
    int has_ctx = server->tls_ctx != NULL;
#endif
    pthread_mutex_unlock(&server->tls_lock);
    if (tls_on) {
#ifdef AETHER_HAS_OPENSSL
        if (tls_pure || !has_ctx) plan->chain_ok = 0;
#else
        plan->chain_ok = 0;
#endif
    }
    for (HttpMiddlewareNode* n = server->middleware_chain; proxy && n != proxy; n = n->next)
        if (!n->loop_safe) plan->chain_ok = 0;
    for (struct HttpRequestHookNode* h = server->request_hook_chain; h; h = h->next)
        if (!h->loop_safe) plan->chain_ok = 0;
}

int http_server_loop_plan(HttpServer* server, HttpLoopPlan* plan) {
    if (!server || !plan) return 0;
    int gen = atomic_load_explicit(&server->loop_plan_gen, memory_order_acquire) + 1;
    if (plan->gen != gen) {
        loop_plan_make(server, plan);
        plan->gen = gen;
    }
    /* The loop dials plain HTTP only; a mount with an https upstream is the
     * worker path's, whose client speaks TLS (#3231). An upstream can be
     * added while the server runs, so this one is read each time: an atomic
     * count, not a walk. */
    return plan->chain_ok &&
           aether_proxy_upstreams_all_plain((const AetherProxyOpts*)plan->proxy_opts);
}

int http_server_evloop_serves(HttpServer* server) {
    HttpLoopPlan plan = {0};
    return http_server_loop_plan(server, &plan);
}

/* Something the loop's plan is made of changed (#3269). */
static void loop_plan_changed(HttpServer* server) {
    atomic_fetch_add_explicit(&server->loop_plan_gen, 1, memory_order_release);
}

int http_server_has_before_proxy(HttpServer* server) {
    HttpMiddlewareNode* proxy = server_proxy_node(server);
    return proxy && proxy != server->middleware_chain;
}

/* The chain up to the first proxy mount, as handle_one_request runs it (the
 * same loop, stopped short of the mount, whose exchange the caller drives
 * itself). */
int http_server_run_before_proxy(HttpServer* server, HttpRequest* req,
                                 HttpServerResponse* res) {
    HttpMiddlewareNode* proxy = server_proxy_node(server);
    for (HttpMiddlewareNode* n = server->middleware_chain; n && n != proxy; n = n->next) {
        if (!n->middleware(req, res, n->user_data)) return 0;
    }
    return 1;
}

/* Whether a gateway runs on the loop at all is otherwise invisible: the
 * responses are the same either way, by design (#3214). */
int http_server_evloop_connections(HttpServer* server) {
    if (!server) return 0;
    pthread_mutex_lock(&server->evloop_lock);
    int n = http_evloop_taken((HttpEvLoop*)server->evloop);
    pthread_mutex_unlock(&server->evloop_lock);
    return n;
}

int64_t http_server_evloop_wakeups(HttpServer* server) {
    if (!server) return 0;
    pthread_mutex_lock(&server->evloop_lock);
    int64_t n = http_evloop_wakeups((HttpEvLoop*)server->evloop);
    pthread_mutex_unlock(&server->evloop_lock);
    return n;
}

int http_server_evloop_active(HttpServer* server) {
    if (!server) return 0;
    pthread_mutex_lock(&server->evloop_lock);
    int n = http_evloop_active((HttpEvLoop*)server->evloop);
    pthread_mutex_unlock(&server->evloop_lock);
    return n;
}

/* SSE route node (#260 Tier 2). */
struct HttpSseRoute {
    char* path;
    HttpSseHandler handler;
    void* user_data;
    struct HttpSseRoute* next;
};

/* Public SSE-connection handle exposed to user handlers. Wraps the
 * underlying HttpConn so http_sse_send_event can write directly to
 * the wire (with TLS unwrap when applicable, via conn_send). */
struct HttpSseConn {
    HttpConn* conn;     /* not owned */
    int       closed;
};

HttpSseConn* http_response_sse_upgrade_raw(HttpServerResponse* res) {
    if (!res || res->takeover_taken || !res->takeover_conn) return NULL;

    /* A handler that already committed a body has answered the request; we
     * will not silently discard it. Headers ARE discarded (see the header
     * comment) because the SSE head is fixed and a stale Content-Length
     * would corrupt the stream, but a body is data the caller believes it
     * sent. */
    if (res->body && res->body_length > 0) return NULL;

    HttpConn* conn = (HttpConn*)res->takeover_conn;
    if (!conn || conn->fd < 0) return NULL;

    /* Deliberately NO TLS guard, unlike http_response_accept_tunnel: that
     * function hands back a raw std.tcp socket, which cannot carry TLS
     * framing. Here every write goes through conn_send, which unwraps TLS
     * when the connection has it -- so an upgraded SSE stream works over
     * https where a tunnel cannot. */

    /* Same fixed head the route-level SSE path sends (see the sse_routes
     * dispatch): no Content-Length, because the body is open-ended. */
    static const char* head =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: close\r\n"
        "\r\n";
    int hlen = (int)strlen(head);
    if (conn_send(conn, head, hlen) != hlen) return NULL;

    HttpSseConn* sse = (HttpSseConn*)calloc(1, sizeof(HttpSseConn));
    if (!sse) return NULL;
    sse->conn = conn;
    sse->closed = 0;

    /* Mark the response as taken over so the dispatcher does not serialize
     * a second response over the stream we just opened. */
    res->takeover_taken = 1;
    res->sse_upgrade = sse;
    return sse;
}

/* WebSocket route node (#260 Tier 2 / E2). */
struct HttpWsRoute {
    char* path;
    HttpWsHandler handler;
    void* user_data;
    struct HttpWsRoute* next;
};

/* Public WebSocket-connection handle. Wraps the HttpConn plus a
 * per-connection recv buffer for assembled message reassembly. */
struct HttpWsConn {
    HttpConn* conn;       /* not owned */
    int       closed;
    /* Reassembled message buffer, grown as the bytes arrive. Sizes are
     * size_t: the int capacity this had overflowed past 1 GiB (#3739). */
    char*  msg_buf;
    size_t msg_cap;
    size_t msg_len;
    /* The largest message this handle reassembles, in bytes; past it the
     * receive closes with 1009 (#3739). 0 means HTTP_WS_DEFAULT_MAX_MESSAGE. */
    size_t max_message;
    /* For binary frames we don't NUL-terminate, so callers see
     * (out_data, out_len). For text frames we NUL-terminate for
     * convenience. The opcode of the in-progress message is
     * carried across continuation frames. */
    int    msg_opcode;    /* 0x1 text, 0x2 binary */
    /* RFC 6455 s5.3: a CLIENT must mask every frame it sends; a server must
     * not. Set for handles produced by http_ws_connect, clear for the ones
     * the server upgrade produces, so both sides share one send path. */
    int    mask_tx;
    /* Owned by this handle when it came from http_ws_connect (the client
     * dialled the socket, so nothing else will free it). Server-side handles
     * borrow their HttpConn from the request loop and leave this 0. */
    int    owns_conn;
};

void http_server_websocket(HttpServer* server, const char* path,
                           HttpWsHandler handler, void* user_data) {
    if (!server || !path || !handler) return;
    struct HttpWsRoute* r = (struct HttpWsRoute*)calloc(1, sizeof(*r));
    if (!r) return;
    r->path = strdup(path);
    r->handler = handler;
    r->user_data = user_data;
    r->next = server->ws_routes;
    server->ws_routes = r;
}

void http_server_sse(HttpServer* server, const char* path,
                     HttpSseHandler handler, void* user_data) {
    if (!server || !path || !handler) return;
    struct HttpSseRoute* r = (struct HttpSseRoute*)calloc(1, sizeof(*r));
    if (!r) return;
    r->path = strdup(path);
    r->handler = handler;
    r->user_data = user_data;
    r->next = server->sse_routes;
    server->sse_routes = r;
}

int http_sse_send_event(HttpSseConn* sse,
                        const char* event_name,
                        const char* data) {
    return http_sse_send_event_id(sse, event_name, data, NULL);
}

int http_sse_send_event_id(HttpSseConn* sse,
                           const char* event_name,
                           const char* data,
                           const char* id) {
    return http_sse_send_event_full(sse, event_name, data, id, 0);
}

int http_sse_send_event_full(HttpSseConn* sse,
                             const char* event_name,
                             const char* data,
                             const char* id,
                             int retry_ms) {
    if (!sse || !sse->conn || sse->closed) return -1;

    /* Build an SSE chunk:
     *     id: <id>\n           (optional)
     *     event: <name>\n      (optional)
     *     data: <line1>\n
     *     data: <line2>\n      (one line per \n in data)
     *     \n                   (terminator)
     */
    /* Worst case: data is N bytes, every byte is \n -> N "data: \n"
     * lines plus the constant overhead. Round generously to 4*N + 256. */
    size_t data_len = data ? strlen(data) : 0;
    /* Cap-aware (#343): `cap` is driven by the handler-supplied event
     * payload (`data`/`event_name`/`id`), so an SSE-emitting plugin
     * can size this allocation. The buffer is built and freed wholly
     * inside this function — `cap` is in scope at the matching free
     * below — so it threads cleanly through the caps allocator. */
    size_t cap = data_len * 4 + 256
               + (event_name ? strlen(event_name) + 16 : 0)
               + (id ? strlen(id) + 16 : 0)
               + (retry_ms > 0 ? 32 : 0);   /* "retry: " + int + \n */
    char* buf = (char*)aether_caps_malloc(cap);
    if (!buf) return -1;
    size_t off = 0;

    if (id && *id) {
        off += (size_t)snprintf(buf + off, cap - off, "id: %s\n", id);
    }
    if (event_name && *event_name) {
        off += (size_t)snprintf(buf + off, cap - off, "event: %s\n", event_name);
    }
    /* retry: must precede the blank line that dispatches the event, so it
     * goes here rather than after the data lines. <= 0 omits it, which is
     * what send_event / send_event_id pass. */
    if (retry_ms > 0) {
        off += (size_t)snprintf(buf + off, cap - off, "retry: %d\n", retry_ms);
    }
    if (data && *data) {
        const char* line_start = data;
        const char* p = data;
        for (;;) {
            if (*p == '\n' || *p == '\0') {
                size_t line_len = (size_t)(p - line_start);
                if (off + 7 + line_len + 1 >= cap) break;
                memcpy(buf + off, "data: ", 6); off += 6;
                memcpy(buf + off, line_start, line_len); off += line_len;
                buf[off++] = '\n';
                if (*p == '\0') break;
                line_start = p + 1;
            }
            p++;
        }
    } else {
        if (off + 8 < cap) {
            memcpy(buf + off, "data: \n", 7);
            off += 7;
        }
    }
    if (off + 2 < cap) {
        buf[off++] = '\n';   /* event terminator */
    }

    int n = conn_send(sse->conn, buf, (int)off);
    aether_caps_free(buf, cap);
    if (n < (int)off) {
        sse->closed = 1;
        return -1;
    }
    return 0;
}

void http_sse_close(HttpSseConn* sse) {
    if (!sse) return;
    sse->closed = 1;
}

int http_sse_send_comment(HttpSseConn* sse, const char* text) {
    if (!sse || !sse->conn || sse->closed || !text || strchr(text, '\n') || strchr(text, '\r'))
        return -1;
    size_t len = strlen(text) + 4;   /* ": " text "\n\n" */
    char* buf = (char*)malloc(len + 1);
    if (!buf) return -1;
    snprintf(buf, len + 1, ": %s\n\n", text);
    int n = conn_send(sse->conn, buf, (int)len);
    free(buf);
    if (n != (int)len) {
        sse->closed = 1;
        return -1;
    }
    return 0;
}

struct HttpChunkedStream {
    HttpConn* conn;     /* not owned */
    int       closed;
};

HttpChunkedStream* http_response_begin_chunked_raw(HttpServerResponse* res) {
    if (!res || res->takeover_taken || !res->takeover_conn) return NULL;
    if (res->body && res->body_length > 0) return NULL;
    HttpConn* conn = (HttpConn*)res->takeover_conn;
    if (!conn || conn->fd < 0) return NULL;
    /* From here the connection is the stream's: a failure below closes it,
     * rather than the server sending a response half turned chunked. */
    res->takeover_taken = 1;

    /* The handler's status and headers; the body's length is not known, so
     * any Content-Length goes. */
    for (int i = 0; i < res->header_count; i++) {
        if (strcasecmp(res->header_keys[i], "Content-Length") == 0) {
            free(res->header_keys[i]);
            free(res->header_values[i]);
            res->header_keys[i] = res->header_keys[res->header_count - 1];
            res->header_values[i] = res->header_values[res->header_count - 1];
            res->header_count--;
            i--;
        }
    }
    http_response_set_header(res, "Transfer-Encoding", "chunked");
    http_response_set_header(res, "Connection", "close");
    size_t len = 0;
    char* head = http_response_serialize_len(res, &len);
    if (!head) return NULL;
    int n = conn_send(conn, head, (int)len);
    free(head);
    if (n != (int)len) return NULL;

    HttpChunkedStream* s = (HttpChunkedStream*)calloc(1, sizeof(HttpChunkedStream));
    if (!s) return NULL;
    s->conn = conn;
    res->chunked_stream = s;
    return s;
}

int http_chunked_write(HttpChunkedStream* s, const void* data, int length) {
    if (!s || !s->conn || s->closed || length < 0 || (length > 0 && !data)) return -1;
    if (length == 0) return 0;
    char size_line[16];
    int sl = snprintf(size_line, sizeof(size_line), "%x\r\n", (unsigned)length);
    if (conn_send(s->conn, size_line, sl) != sl ||
        conn_send(s->conn, data, length) != length ||
        conn_send(s->conn, "\r\n", 2) != 2) {
        s->closed = 1;
        return -1;
    }
    return 0;
}

int http_chunked_end(HttpChunkedStream* s) {
    if (!s || !s->conn || s->closed) return -1;
    s->closed = 1;
    return conn_send(s->conn, "0\r\n\r\n", 5) == 5 ? 0 : -1;
}

// =================================================================
// WebSocket framing (RFC 6455) — #260 Tier 2 / E2
// =================================================================
//
// Frame format (server-side perspective):
//   Byte 0:  FIN (1) | RSV1-3 (3) | opcode (4)
//   Byte 1:  MASK (1) | payload-length (7)
//   Bytes 2-9 (variable): extended payload-length + masking-key (4 bytes if MASK=1)
//   Bytes N+:            payload (XORed with mask if MASK=1)
//
// Client-to-server frames are always masked; server-to-client are
// always unmasked. We honor that asymmetry on both sides.

#define WS_OP_CONT   0x0
#define WS_OP_TEXT   0x1
#define WS_OP_BIN    0x2
#define WS_OP_CLOSE  0x8
#define WS_OP_PING   0x9
#define WS_OP_PONG   0xA

/* Read exactly N bytes from conn into buf, draining any pre-buffered
 * bytes in conn->buf first (these accumulate when handle_one_request's
 * recv pulled past the request's header boundary — for WebSocket
 * upgrades, the client may have sent the first WS frame in the same
 * TCP packet as the upgrade headers). Returns 0 on success, -1 on
 * EOF / error. */
static int ws_recv_exact(HttpConn* conn, void* buf, int n) {
    char* p = (char*)buf;
    /* Drain conn->buf first. */
    int avail = conn->write_pos - conn->read_pos;
    if (avail > 0) {
        int take = (avail >= n) ? n : avail;
        memcpy(p, conn->buf + conn->read_pos, (size_t)take);
        conn->read_pos += take;
        p += take;
        n -= take;
    }
    /* Fall through to socket recv for the remainder. */
    while (n > 0) {
        int got = conn_recv(conn, p, n);
        if (got <= 0) return -1;
        p += got;
        n -= got;
    }
    return 0;
}

/* Send a server-to-client frame (unmasked). opcode + payload bytes.
 * Returns 0 on success, -1 on transport error. */
/* `mask` is RFC 6455 s5.3: client-to-server frames MUST be masked with a
 * fresh 32-bit key, server-to-client frames MUST NOT be. The receive path
 * already handles both, so this is the only asymmetry between the two ends. */
static int ws_send_frame_masked(HttpConn* conn, int opcode,
                                const void* payload, int payload_len, int mask) {
    unsigned char hdr[14];   /* 2 + 8 length + 4 mask key */
    int hlen = 0;
    hdr[hlen++] = (unsigned char)(0x80 | (opcode & 0x0F));  /* FIN=1 */
    unsigned char mbit = mask ? 0x80 : 0x00;
    if (payload_len < 126) {
        hdr[hlen++] = (unsigned char)(mbit | (unsigned char)payload_len);
    } else if (payload_len <= 0xFFFF) {
        hdr[hlen++] = (unsigned char)(mbit | 126);
        hdr[hlen++] = (unsigned char)((payload_len >> 8) & 0xFF);
        hdr[hlen++] = (unsigned char)(payload_len & 0xFF);
    } else {
        hdr[hlen++] = (unsigned char)(mbit | 127);
        unsigned long long pl = (unsigned long long)payload_len;
        hdr[hlen++] = (unsigned char)((pl >> 56) & 0xFF);
        hdr[hlen++] = (unsigned char)((pl >> 48) & 0xFF);
        hdr[hlen++] = (unsigned char)((pl >> 40) & 0xFF);
        hdr[hlen++] = (unsigned char)((pl >> 32) & 0xFF);
        hdr[hlen++] = (unsigned char)((pl >> 24) & 0xFF);
        hdr[hlen++] = (unsigned char)((pl >> 16) & 0xFF);
        hdr[hlen++] = (unsigned char)((pl >> 8) & 0xFF);
        hdr[hlen++] = (unsigned char)(pl & 0xFF);
    }
    unsigned char key[4];
    if (mask) {
        /* A per-frame key. RFC 6455 wants it unpredictable; this is a
         * framing requirement rather than a security boundary (the mask
         * exists to defeat proxy cache-poisoning, not to hide payload),
         * so a cheap source is appropriate and avoids pulling the CSPRNG
         * into the send path. */
        static unsigned int seed = 0;
        if (seed == 0) seed = (unsigned int)time(NULL) ^ (unsigned int)(uintptr_t)conn;
        for (int i = 0; i < 4; i++) {
            seed = seed * 1103515245u + 12345u;
            key[i] = (unsigned char)((seed >> 16) & 0xFF);
            hdr[hlen++] = key[i];
        }
    }

    if (conn_send(conn, hdr, hlen) != hlen) return -1;
    if (payload_len > 0) {
        if (!mask) {
            if (conn_send(conn, payload, payload_len) != payload_len) return -1;
        } else {
            /* Mask into a scratch buffer rather than in place: `payload` is
             * the caller's and must not be scribbled on. Chunked so a large
             * frame does not need a second full-size allocation. */
            unsigned char tmp[4096];
            const unsigned char* src = (const unsigned char*)payload;
            int done = 0;
            while (done < payload_len) {
                int chunk = payload_len - done;
                if (chunk > (int)sizeof(tmp)) chunk = (int)sizeof(tmp);
                for (int i = 0; i < chunk; i++)
                    tmp[i] = (unsigned char)(src[done + i] ^ key[(done + i) & 3]);
                if (conn_send(conn, tmp, chunk) != chunk) return -1;
                done += chunk;
            }
        }
    }
    return 0;
}

int http_ws_send_text(HttpWsConn* ws, const char* text) {
    if (!ws || !ws->conn || ws->closed) return -1;
    int n = text ? (int)strlen(text) : 0;
    return ws_send_frame_masked(ws->conn, WS_OP_TEXT, text ? text : "", n,
                                ws->mask_tx);
}

int http_ws_send_binary(HttpWsConn* ws, const void* data, int len) {
    if (!ws || !ws->conn || ws->closed) return -1;
    return ws_send_frame_masked(ws->conn, WS_OP_BIN, data, len, ws->mask_tx);
}

/* Strict UTF-8 (RFC 3629), checked a piece at a time, so a code point may
 * straddle two pieces (two fragments of one message). `need` is how many
 * continuation bytes the sequence in progress still wants, and [lo, hi] the
 * range the next one must fall in: that range is what refuses an overlong
 * form (E0 then below A0, F0 then below 90), a surrogate (ED then above 9F)
 * and a code point past U+10FFFF (F4 then above 8F). C0, C1 and F5 to FF
 * never begin a sequence. */
typedef struct {
    int need;
    unsigned char lo, hi;
} WsUtf8;

/* 0 while every byte so far is valid UTF-8 (a sequence may be unfinished),
 * -1 at the first that is not. */
static int ws_utf8_feed(WsUtf8* u, const unsigned char* p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c = p[i];
        if (u->need == 0) {
            if (c < 0x80) continue;
            u->lo = 0x80;
            u->hi = 0xBF;
            if (c >= 0xC2 && c <= 0xDF) u->need = 1;
            else if (c == 0xE0) { u->need = 2; u->lo = 0xA0; }
            else if (c == 0xED) { u->need = 2; u->hi = 0x9F; }
            else if (c >= 0xE1 && c <= 0xEF) u->need = 2;
            else if (c == 0xF0) { u->need = 3; u->lo = 0x90; }
            else if (c == 0xF4) { u->need = 3; u->hi = 0x8F; }
            else if (c >= 0xF1 && c <= 0xF3) u->need = 3;
            else return -1;
        } else {
            if (c < u->lo || c > u->hi) return -1;
            u->need--;
            u->lo = 0x80;
            u->hi = 0xBF;
        }
    }
    return 0;
}

/* Whether a close frame may carry `code` (RFC 6455 7.4): 1000 to 1003, 1007
 * to 1014 (the IANA registry's), and 3000 to 4999 (libraries and
 * applications). Below 1000 is not used; 1004 is reserved; 1005, 1006 and
 * 1015 say what happened without a close frame and are never sent in one;
 * 1016 to 2999 are reserved for the protocol; 5000 and up are not defined. */
static int ws_close_code_allowed(int code) {
    return (code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1014) ||
           (code >= 3000 && code <= 4999);
}

const char* http_ws_close(HttpWsConn* ws, int code, const char* reason) {
    if (!ws) return "websocket is null";
    if (ws->closed) return "";
    /* A code a close frame may not carry is refused, never sent: the peer
     * fails the connection on it with 1002 (RFC 6455 7.4). */
    if (!ws_close_code_allowed(code))
        return "close code is not one a close frame may carry (RFC 6455 7.4): "
               "1000-1003, 1007-1014 or 3000-4999";
    /* Close payload: 2 bytes status code (network order) + UTF-8 reason, at
     * most 123 bytes (125 for the control frame). A reason that is not
     * UTF-8 is refused, as the peer would fail with 1007 on it; a longer
     * one is cut at the last whole code point that fits, where cutting at
     * 123 bytes could leave half of one, which is not UTF-8. */
    unsigned char payload[125];
    payload[0] = (unsigned char)((code >> 8) & 0xFF);
    payload[1] = (unsigned char)(code & 0xFF);
    size_t rn = 0;
    if (reason && *reason) {
        size_t full = strlen(reason);
        WsUtf8 u = { 0, 0x80, 0xBF };
        if (ws_utf8_feed(&u, (const unsigned char*)reason, full) != 0 || u.need != 0)
            return "close reason is not UTF-8";
        rn = full;
        if (rn > 123) {
            rn = 123;
            while (rn > 0 && ((unsigned char)reason[rn] & 0xC0) == 0x80) rn--;
        }
        memcpy(payload + 2, reason, rn);
    }
    ws_send_frame_masked(ws->conn, WS_OP_CLOSE, payload, (int)(2 + rn), ws->mask_tx);
    ws->closed = 1;
    return "";
}

/* The largest message `ws` reassembles. */
static size_t ws_max_message(const HttpWsConn* ws) {
    return ws->max_message ? ws->max_message : HTTP_WS_DEFAULT_MAX_MESSAGE;
}

/* Grow the message-reassembly buffer to hold at least `need` bytes. The
 * caller has already checked `need` against the message cap, so it is at
 * most the cap plus one byte for a text message's NUL. Doubling stops at
 * that bound rather than overshooting it. */
static int ws_msg_grow(HttpWsConn* ws, size_t need) {
    if (ws->msg_cap >= need) return 0;
    size_t bound = ws_max_message(ws) + 1;
    size_t new_cap = ws->msg_cap > 0 ? ws->msg_cap : 4096;
    while (new_cap < need && new_cap < bound) new_cap *= 2;
    if (new_cap > bound) new_cap = bound;
    if (new_cap < need) new_cap = need;
    /* Cap-aware (#343): WebSocket message reassembly is driven by the
     * peer's frame sizes — untrusted. Old size is the prior
     * ws->msg_cap (0 on the first grow from NULL); the matching free
     * at the end of the WS dispatch passes the same msg_cap. */
    char* nb = (char*)aether_caps_realloc(ws->msg_buf, (size_t)ws->msg_cap,
                                          (size_t)new_cap);
    if (!nb) return -1;
    ws->msg_buf = nb;
    ws->msg_cap = new_cap;
    return 0;
}

const char* http_ws_message_data(HttpWsConn* ws) {
    if (!ws || !ws->msg_buf) return "";
    return ws->msg_buf;
}

int http_ws_message_length(HttpWsConn* ws) {
    /* Fits: a message is at most HTTP_WS_MAX_MESSAGE_LIMIT bytes. */
    return ws ? (int)ws->msg_len : 0;
}

/* The largest message this handle reassembles from now on (#3739). Returns
 * "" or why the value was refused. */
const char* http_ws_set_max_message_raw(HttpWsConn* ws, int64_t max_bytes) {
    if (!ws) return "websocket is null";
    if (max_bytes <= 0) return "max message must be positive";
    if ((uint64_t)max_bytes > (uint64_t)HTTP_WS_MAX_MESSAGE_LIMIT)
        return "max message is past the 2 GiB a message length can report";
    ws->max_message = (size_t)max_bytes;
    return "";
}

/* Fail the connection: send a close frame with `code` (1002 protocol error,
 * 1009 message too big) and mark the handle closed. Returns -1, what the
 * receive reports for a closed connection. */
static int ws_fail(HttpWsConn* ws, int code, const char* reason) {
    http_ws_close(ws, code, reason);
    ws->closed = 1;
    /* The frame that failed is still unread on the socket, and closing over
     * unread bytes answers them with a reset, which can destroy the close
     * frame just sent before the peer reads it (Windows and macOS discard
     * what was received but not read). Linger on close, as a refused HTTP
     * request does (conn_linger): half-close, then read and discard until
     * the peer closes or goes quiet, bounded. */
    if (ws->conn) ws->conn->linger_on_close = 1;
    return -1;
}

/* Monotonic milliseconds; defined further down with the connection-park
 * helpers. Forward-declared rather than duplicated so both users share one
 * clock (and one CLOCK_MONOTONIC fallback). */
static int64_t conn_now_ms(void);

/* ---- non-blocking / bounded WebSocket receive (BiDi demux) --------------
 *
 * A multiplexed protocol (WebDriver-BiDi is the motivating case) needs one
 * reader that routes each frame to either an id-keyed reply table or an event
 * queue, without a thread parked in a blocking recv. These three calls are
 * that primitive.
 *
 * The subtlety, and the reason ws_fd alone is not enough: readability of the
 * SOCKET is not the same question as "is a frame available". Bytes reach us
 * through three layers, and any of them can hold a complete frame while the
 * one below it is quiet:
 *
 *   1. conn->buf      -- ws_recv_exact drains this before touching the
 *                        socket. Filled on the SERVER side, where the header
 *                        scan can read past the request boundary and pull in
 *                        the client's first frame.
 *   2. the SSL object -- for wss://, OpenSSL decrypts a whole TLS record at a
 *                        time, so several frames can be sitting in SSL's
 *                        buffer with nothing pending on the fd. This is the
 *                        classic SSL_pending trap.
 *   3. the socket     -- only here does poll(2) have anything to say.
 *
 * So a caller doing select(fd) then ws_recv can block forever on a frame that
 * already arrived. ws_ready_now() below asks all three layers in order, and
 * ws_poll/ws_recv_timeout are built on it. ws_fd IS exposed, because
 * asyncio.add_reader and friends want a descriptor rather than a poll call --
 * but it carries a documented contract: treat readability as a hint and drain
 * with ws_recv_timeout(ws, 0) until it returns 0.
 */

/* Is a frame byte available without blocking? Returns 1 yes, 0 no (timed out),
 * -1 on error/EOF. timeout_ms 0 polls, negative blocks indefinitely. */
static int ws_ready_now(HttpConn* conn, int timeout_ms) {
    if (!conn) return -1;

    /* Layer 1: bytes already sitting in the connection's read buffer.
     *
     * Reachable for SERVER-side handles: handle_one_request scans for the
     * header terminator with a buffering read that can pull past it, so an
     * upgrade request arriving in the same packet as the client's first frame
     * leaves that frame here. ws_recv_exact drains this before the socket,
     * so poll(2) on the fd alone would report "not ready" while a complete
     * frame is in hand.
     *
     * NOT reachable for client handles dialled by http_ws_connect: that
     * handshake reads the 101 response one byte at a time precisely so it
     * cannot swallow a following frame, and ws_recv_exact never over-reads.
     * Kept unconditional anyway because both handle kinds share this path and
     * the check is one comparison.
     *
     * Consequently this line is NOT covered by the ws_client_nonblocking
     * tests -- confirmed by mutation, deleting it leaves both green. Its
     * coverage would have to come from a server-side handle whose upgrade
     * request shared a packet with the client's first frame. Said plainly
     * here so the next reader does not mistake those tests for proof of it. */
    if (conn->buf && conn->write_pos > conn->read_pos) return 1;

    /* Layer 2: decrypted-but-unread TLS payload. Without this, a frame that
     * arrived as the tail of a TLS record is invisible to poll(2). */
#ifdef AETHER_HAS_OPENSSL
    if (conn->ssl && SSL_pending((SSL*)conn->ssl) > 0) return 1;
#endif
    /* The pure-Aether TLS backend buffers too: what it has decrypted and
     * not handed over, and whole records it has read (#3384). */
    if (conn->pure_tls && pt_server_pending(conn->pure_tls) > 0) return 1;

    if (conn->fd < 0) return -1;

    /* Layer 3: the socket itself. */
#ifdef _WIN32
    fd_set rf;
    FD_ZERO(&rf);
    FD_SET((SOCKET)conn->fd, &rf);
    struct timeval tv;
    struct timeval* ptv = NULL;
    if (timeout_ms >= 0) {
        tv.tv_sec  = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        ptv = &tv;
    }
    int r = select(0, &rf, NULL, NULL, ptv);
#else
    struct pollfd pfd;
    pfd.fd      = conn->fd;
    pfd.events  = POLLIN;
    pfd.revents = 0;
    int r;
    do {
        r = poll(&pfd, 1, timeout_ms);
    } while (r < 0 && errno == EINTR);   /* a signal is not a timeout */
#endif
    if (r < 0) return -1;
    if (r == 0) return 0;
    return 1;
}

/* The underlying socket. See the contract above: this is a readiness HINT
 * only, because a frame can be buffered above the socket. -1 when closed. */
int http_ws_fd(HttpWsConn* ws) {
    if (!ws || !ws->conn || ws->closed) return -1;
    return ws->conn->fd;
}

/* Wait until a frame is readable. 1 = readable now, 0 = timed out,
 * -1 = closed/error. Does not consume anything. */
int http_ws_poll(HttpWsConn* ws, int timeout_ms) {
    if (!ws || !ws->conn || ws->closed) return -1;
    return ws_ready_now(ws->conn, timeout_ms);
}

/* Bounded receive. Returns 1 text / 2 binary / 0 nothing arrived in time /
 * -1 closed or error.
 *
 * timeout_ms bounds the wait for the START of a frame only. Once a frame
 * header has been consumed the rest of that frame is read to completion,
 * blocking if it has to: the WebSocket framing layer is a byte stream with no
 * resynchronisation point, so abandoning a half-read frame would leave the
 * next read interpreting payload as a header. Same for the continuation
 * frames of a fragmented message, and for a ping arriving mid-wait -- both
 * are handled internally and the timeout is NOT restarted, so the call still
 * returns within roughly timeout_ms rather than being extended indefinitely
 * by a chatty peer.
 *
 * timeout_ms < 0 blocks indefinitely, which is exactly http_ws_recv. */
int http_ws_recv_timeout(HttpWsConn* ws, int timeout_ms) {
    if (!ws || !ws->conn || ws->closed) return -1;
    ws->msg_len = 0;  /* reset for this message */
    /* A text message is UTF-8, checked as its bytes arrive and across its
     * fragments; one that is not fails the connection with 1007 (RFC 6455
     * 5.6, 8.1). */
    WsUtf8 utf8 = { 0, 0x80, 0xBF };

    /* Deadline for the whole call, so ping floods or fragmentation cannot
     * extend it. Only consulted before a frame starts. */
    long long deadline = (timeout_ms >= 0)
                       ? conn_now_ms() + (long long)timeout_ms
                       : -1;
    int first_frame = 1;
    /* A text or binary frame without FIN has begun a message that later
     * continuation frames finish (RFC 6455 5.4). */
    int in_message = 0;

    for (;;) {
        /* Bound the wait for the next frame header. Mid-message (a
         * continuation) we still respect the deadline, but a message already
         * in progress cannot be handed back half-built, so a timeout there
         * reports "no frame" only when nothing at all has been accumulated. */
        if (deadline >= 0) {
            long long remain = deadline - conn_now_ms();
            if (remain < 0) remain = 0;
            int r = ws_ready_now(ws->conn, (int)remain);
            if (r < 0) { ws->closed = 1; return -1; }
            if (r == 0) {
                if (first_frame) return 0;         /* clean "nothing yet" */
                /* A fragmented message stalled midway. We cannot return a
                 * partial message and we cannot un-read what we consumed, so
                 * keep waiting for the rest -- the alternative is a corrupt
                 * stream. */
            }
        }
        first_frame = 0;
        unsigned char hdr2[2];
        if (ws_recv_exact(ws->conn, hdr2, 2) != 0) { ws->closed = 1; return -1; }
        int fin    = (hdr2[0] >> 7) & 1;
        int opcode = hdr2[0] & 0x0F;
        int masked = (hdr2[1] >> 7) & 1;
        uint64_t pl = hdr2[1] & 0x7F;

        if (pl == 126) {
            unsigned char ext[2];
            if (ws_recv_exact(ws->conn, ext, 2) != 0) { ws->closed = 1; return -1; }
            pl = ((uint64_t)ext[0] << 8) | ext[1];
        } else if (pl == 127) {
            unsigned char ext[8];
            if (ws_recv_exact(ws->conn, ext, 8) != 0) { ws->closed = 1; return -1; }
            pl = 0;
            for (int i = 0; i < 8; i++) pl = (pl << 8) | ext[i];
        }

        unsigned char mask_key[4] = {0};
        if (masked) {
            if (ws_recv_exact(ws->conn, mask_key, 4) != 0) { ws->closed = 1; return -1; }
        }

        /* A client masks every frame it sends and a server masks none, and
         * each end fails the connection on a frame that breaks the rule
         * (RFC 6455 5.1). A server handle sends unmasked (mask_tx 0) and so
         * must receive masked frames; a client handle the reverse. Unmasked
         * client frames were taken as they came, which loses what masking
         * is for: a client's script cannot choose the bytes an intermediary
         * sees, so it cannot pass a request off as plain HTTP to poison its
         * cache (#3759). */
        if (masked == ws->mask_tx)
            return ws_fail(ws, 1002, masked ? "masked frame from the server"
                                            : "unmasked frame from the client");
        /* Opcodes 3-7 and 0xB-0xF are reserved, and a frame carrying one
         * fails the connection (RFC 6455 5.2). The reserved data opcodes
         * were appended to the message as if they continued it, and the
         * reserved control ones taken as data (#3759). */
        if ((opcode >= 0x3 && opcode <= 0x7) || opcode >= 0xB)
            return ws_fail(ws, 1002, "reserved opcode");
        /* RSV1-3 mean something only under an extension that defines them,
         * and neither end of std.http negotiates one, so a frame with any
         * of them set fails the connection (RFC 6455 5.2, #3764). It was
         * taken as if the bits were clear: a peer that believed it had
         * permessage-deflate had its compressed bytes handed to the program
         * as the message. */
        if (hdr2[0] & 0x70)
            return ws_fail(ws, 1002, "reserved bits set with no extension");

        if (opcode == WS_OP_PING || opcode == WS_OP_PONG || opcode == WS_OP_CLOSE) {
            /* A control frame carries at most 125 bytes and is never
             * fragmented (RFC 6455 5.5). Both were taken as given, and a
             * ping or close was echoed back at whatever size it declared
             * (#3739). */
            if (!fin || pl > 125)
                return ws_fail(ws, 1002, "invalid control frame");
            unsigned char ctl[125];
            if (pl > 0) {
                if (ws_recv_exact(ws->conn, ctl, (int)pl) != 0) { ws->closed = 1; return -1; }
                if (masked)
                    for (uint64_t i = 0; i < pl; i++) ctl[i] ^= mask_key[i & 3];
            }
            if (opcode == WS_OP_PING) {
                /* Answer with a pong carrying the same payload (RFC 6455
                 * 5.5.3). The caller does not see control frames. */
                ws_send_frame_masked(ws->conn, WS_OP_PONG, ctl, (int)pl, ws->mask_tx);
                continue;
            }
            if (opcode == WS_OP_PONG) continue;  /* unsolicited pong: discard */
            /* A close frame's body, when it has one, is a two-byte code and
             * then a reason (RFC 6455 5.5.1): one byte is no code at all,
             * and a code a close frame may not carry (7.4: below 1000,
             * 1004 to 1006, 1015 to 2999, 5000 and up) is a protocol error.
             * Both fail with 1002; they were echoed back as they came. */
            if (pl == 1)
                return ws_fail(ws, 1002, "close frame with a one-byte body");
            if (pl >= 2 && !ws_close_code_allowed((ctl[0] << 8) | ctl[1]))
                return ws_fail(ws, 1002, "close code not allowed on the wire");
            /* The reason, after the code, is UTF-8 (5.5.1); one that is not
             * fails with 1007 (8.1) rather than being echoed back. */
            if (pl > 2) {
                WsUtf8 reason = { 0, 0x80, 0xBF };
                if (ws_utf8_feed(&reason, ctl + 2, (size_t)pl - 2) != 0 || reason.need != 0)
                    return ws_fail(ws, 1007, "invalid UTF-8 in a close reason");
            }
            /* Echo the close frame back (RFC 6455 5.5.1) and report it. */
            ws_send_frame_masked(ws->conn, WS_OP_CLOSE, ctl, (int)pl, ws->mask_tx);
            ws->closed = 1;
            return -1;
        }

        /* Data frame (text / binary / continuation): append it to the
         * message, then stop at FIN. A message is a text or binary frame
         * then continuations up to the one with FIN, with only control
         * frames between (RFC 6455 5.4). A continuation with no message in
         * progress was taken as a message of its own, and a text or binary
         * frame inside one restarted it, dropping what had arrived: both
         * fail the connection (#3764). A message is begun and finished
         * within one call, so the call's own state says whether one is in
         * progress. */
        if (opcode == WS_OP_CONT && !in_message)
            return ws_fail(ws, 1002, "continuation frame with no message in progress");
        if (opcode != WS_OP_CONT && in_message)
            return ws_fail(ws, 1002, "new data frame inside a fragmented message");
        if (opcode == WS_OP_TEXT || opcode == WS_OP_BIN) {
            ws->msg_opcode = opcode;
            ws->msg_len = 0;  /* fresh message */
            in_message = 1;
        }
        /* The message cap is checked before a byte of the frame is read or
         * a buffer grown for it: a frame may declare up to 2^63 bytes, and
         * fragments added up with no total bound (#3739). */
        size_t max_msg = ws_max_message(ws);
        if (ws->msg_len > max_msg || pl > (uint64_t)(max_msg - ws->msg_len))
            return ws_fail(ws, 1009, "message too big");
        /* Read the payload straight into the message buffer, growing it as
         * the bytes arrive rather than at the length the frame declares, so
         * a peer that declares a large frame and sends little of it holds
         * memory in proportion to what it has sent. */
        size_t want = (size_t)pl;
        size_t done = 0;
        while (done < want) {
            size_t step = want - done;
            if (step > 65536) step = 65536;
            if (ws_msg_grow(ws, ws->msg_len + done + step + 1) != 0) {
                ws->closed = 1;
                return -1;
            }
            char* dst = ws->msg_buf + ws->msg_len + done;
            if (ws_recv_exact(ws->conn, dst, (int)step) != 0) { ws->closed = 1; return -1; }
            if (masked)
                for (size_t i = 0; i < step; i++) dst[i] ^= (char)mask_key[(done + i) & 3];
            if (ws->msg_opcode == WS_OP_TEXT &&
                ws_utf8_feed(&utf8, (const unsigned char*)dst, step) != 0)
                return ws_fail(ws, 1007, "invalid UTF-8 in a text message");
            done += step;
        }
        ws->msg_len += want;

        if (fin) {
            /* A text message that ends inside a code point is not UTF-8. */
            if (ws->msg_opcode == WS_OP_TEXT && utf8.need != 0)
                return ws_fail(ws, 1007, "invalid UTF-8 in a text message");
            break;
        }
    }

    /* NUL-terminate text messages for caller convenience; binary
     * messages get the explicit length only. */
    if (ws->msg_opcode == WS_OP_TEXT) {
        if (ws_msg_grow(ws, ws->msg_len + 1) != 0) { ws->closed = 1; return -1; }
        ws->msg_buf[ws->msg_len] = '\0';
    }
    return ws->msg_opcode == WS_OP_TEXT ? 1 : 2;
}

/* Blocking receive -- the original API, unchanged in behaviour. */
int http_ws_recv(HttpWsConn* ws) {
    return http_ws_recv_timeout(ws, -1);
}


/* RFC 6455 handshake. Server responds 101 Switching Protocols with
 * Sec-WebSocket-Accept = Base64(SHA-1(client_key + magic-uuid)). We
 * call OpenSSL directly here for the raw 20-byte SHA-1 (the
 * std.cryptography wrappers expose hex output, not raw bytes —
 * adding raw to that surface is a separate cleanup). std-side
 * Base64 is fine as-is (raw bytes in, base64 string out). */
#ifdef AETHER_HAS_OPENSSL
#include <openssl/sha.h>
#endif
/* Base64 is a local implementation in std/cryptography, outside that file's
 * OpenSSL block, so it is available in every build. */
extern char* cryptography_base64_encode_raw(const char* data, int length);

#ifndef AETHER_HAS_OPENSSL
/* One SHA-1 compression round over a 64-byte block (FIPS 180-4 §6.1.2). */
static void ws_sha1_block(uint32_t h[5], const unsigned char block[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[4 * i]     << 24) |
               ((uint32_t)block[4 * i + 1] << 16) |
               ((uint32_t)block[4 * i + 2] <<  8) |
                (uint32_t)block[4 * i + 3];
    }
    for (int i = 16; i < 80; i++) {
        uint32_t v = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
        w[i] = (v << 1) | (v >> 31);
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20)      { f = (b & c) | (~b & d);          k = 0x5A827999u; }
        else if (i < 40) { f = b ^ c ^ d;                   k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
        else             { f = b ^ c ^ d;                   k = 0xCA62C1D6u; }
        uint32_t t = ((a << 5) | (a >> 27)) + f + e + k + w[i];
        e = d; d = c; c = (b << 30) | (b >> 2); b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}
#endif

/* Raw 20-byte SHA-1 of `msg`.
 *
 * RFC 6455's Sec-WebSocket-Accept is Base64(SHA-1(client_key + GUID)) and
 * this used to call OpenSSL's SHA1() directly, with the whole WebSocket
 * server AND client compiled out when OpenSSL was absent -- so a Windows
 * source build, which has no OpenSSL by default, had no WebSocket support at
 * all and `ws_connect` simply returned NULL.
 *
 * The handshake hash is a protocol handshake check, not a security primitive:
 * RFC 6455 §1.3 uses it only to prove the peer understood the upgrade and to
 * stop a cache or proxy replaying a plain HTTP response as a WebSocket one.
 * SHA-1's collision weakness is irrelevant to that, which is why the RFC
 * still specifies it. So a compact local implementation is appropriate here
 * where it would not be for a signature.
 *
 * OpenSSL still does the work when it is linked. */
static void ws_sha1(const unsigned char* msg, size_t len, unsigned char out[20]) {
#ifdef AETHER_HAS_OPENSSL
    SHA1(msg, len, out);
#else
    uint32_t h[5] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu,
                      0x10325476u, 0xC3D2E1F0u };
    uint64_t total_bits = (uint64_t)len * 8u;
    unsigned char block[64];
    size_t off = 0;

    while (len - off >= 64) {
        memcpy(block, msg + off, 64);
        ws_sha1_block(h, block);
        off += 64;
    }
    size_t rem = len - off;
    memset(block, 0, sizeof(block));
    if (rem > 0) memcpy(block, msg + off, rem);
    block[rem] = 0x80;
    if (rem >= 56) {                 /* no room for the length: flush first */
        ws_sha1_block(h, block);
        memset(block, 0, sizeof(block));
    }
    for (int i = 0; i < 8; i++) {
        block[56 + i] = (unsigned char)(total_bits >> (56 - 8 * i));
    }
    ws_sha1_block(h, block);

    for (int i = 0; i < 5; i++) {
        out[4 * i]     = (unsigned char)(h[i] >> 24);
        out[4 * i + 1] = (unsigned char)(h[i] >> 16);
        out[4 * i + 2] = (unsigned char)(h[i] >>  8);
        out[4 * i + 3] = (unsigned char)(h[i]);
    }
#endif
}

/* SHA-1 is 20 bytes wherever it comes from; OpenSSL spells this
 * SHA_DIGEST_LENGTH, which does not exist without its headers. */
#define WS_SHA1_LEN 20

/* ---------------------------------------------------------------- *
 * WebSocket CLIENT (#1764 / asks/websocket-client-for-bidi.md)
 *
 * Everything below the handshake is shared with the server: the frame codec,
 * the reassembly buffer, ping/pong and the close sequence all live on
 * HttpWsConn and do not care which end dialled. The only genuinely new work
 * is originating the connection —
 *
 *   1. dial the host,
 *   2. send GET + Upgrade + a random Sec-WebSocket-Key,
 *   3. read 101 and check Sec-WebSocket-Accept == base64(sha1(key + GUID)),
 *   4. wrap the socket in an HttpConn and hand it to the existing codec.
 *
 * — plus masking on send, which is on ws_send_frame_masked above.
 *
 * ws:// only for now, deliberately: wss:// wants the client's TLS path and is
 * a separate change. A wss:// URL is refused rather than silently downgraded.
 * ---------------------------------------------------------------- */

/* Parse ws://host[:port][/path] into its parts. Returns 0 on success.
 * `path` defaults to "/" and `port` to 80, matching the scheme default. */
/* Handshake-time I/O. The frame codec gets conn_send/conn_recv via HttpConn,
 * but the upgrade happens before an HttpConn exists, so these take the raw
 * pair. Same branch, one connection earlier.
 *
 * Guarded as a whole rather than taking an SSL* and branching inside: without
 * OpenSSL the type does not exist, so the signature itself would not compile.
 * The dial is unreachable in that build anyway -- http_ws_connect returns
 * early because the accept hash needs SHA-1. */
/* `ssl` is void* rather than SSL* so these compile in a build with no OpenSSL
 * headers, where it is always NULL and only the plain-socket path below is
 * reachable. That is what lets plain ws:// work without OpenSSL; wss:// still
 * requires it, and says so. */
static int ws_dial_send(void* ssl, int fd, const char* buf, int len) {
#ifdef AETHER_HAS_OPENSSL
    if (ssl) return aether_tls_write_nopipe((SSL*)ssl, buf, len);
#else
    (void)ssl;
#endif
    return (int)send(fd, buf, (size_t)len, 0);
}

static int ws_dial_recv(void* ssl, int fd, char* buf, int len) {
#ifdef AETHER_HAS_OPENSSL
    if (ssl) return SSL_read((SSL*)ssl, buf, len);
#else
    (void)ssl;
#endif
    return (int)recv(fd, buf, (size_t)len, 0);
}

static int ws_parse_url(const char* url, char* host, size_t host_sz,
                        int* port, char* path, size_t path_sz, int* tls) {
    if (!url || !host || !port || !path || !tls) return -1;
    const char* p = url;
    *tls = 0;
    if (strncmp(p, "ws://", 5) == 0) {
        p += 5;
    } else if (strncmp(p, "wss://", 6) == 0) {
        p += 6;
        *tls = 1;
    } else {
        return -1;
    }

    /* The authority ends at the path, the query or the fragment
     * (aether_url_authority_len): "ws://h:9000?room=1" has port 9000. */
    size_t alen = aether_url_authority_len(p);

    /* Optional :port, scanned inside the authority only so a path
     * containing ':' cannot be mistaken for one. An IPv6 host is bracketed
     * ("[::1]:8443") and comes back without the brackets. */
    const char* port_at = NULL;
    size_t plen = 0;
    if (aether_addr_split_authority(p, alen, host, host_sz, &port_at, &plen) != 0) return -1;
    if (host[0] == '\0') return -1;

    /* Default port follows the scheme, as RFC 6455 s3 specifies: 80 for ws,
     * 443 for wss. An explicit :port always wins. */
    *port = *tls ? 443 : 80;
    if (port_at && (*port = http_parse_port(port_at, plen)) < 0) return -1;

    /* The resource name: the path and the query, "/" for an empty path, and
     * never a fragment, which is no part of a WebSocket URI (RFC 6455 3). */
    if (!aether_url_request_target(path, path_sz, p + alen)) return -1;
    return 0;
}

/* base64(sha1(key + GUID)), the value the server must echo back. Returns a
 * malloc'd string the caller frees, or NULL. Mirrors ws_send_handshake's
 * computation exactly — including that the base64 wrapper is UNPADDED, so the
 * single '=' that pads 20 bytes to a multiple of 4 is appended here too. */
static char* ws_expected_accept(const char* client_key) {

    static const char* GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    char concat[256];
    int n = snprintf(concat, sizeof(concat), "%s%s", client_key, GUID);
    if (n <= 0 || n >= (int)sizeof(concat)) return NULL;
    unsigned char digest[WS_SHA1_LEN];
    ws_sha1((const unsigned char*)concat, (size_t)n, digest);
    char* b64 = cryptography_base64_encode_raw((const char*)digest,
                                               WS_SHA1_LEN);
    if (!b64) return NULL;
    size_t bl = aether_string_length(b64);
    char* out = (char*)malloc(bl + 2);
    if (!out) { string_release(b64); return NULL; }
    memcpy(out, aether_string_data(b64), bl);
    out[bl] = '=';
    out[bl + 1] = '\0';
    string_release(b64);
    return out;
}

HttpWsConn* http_ws_connect(const char* url) {
    /* Winsock needs WSAStartup before any socket call, and until now the only
     * thing that did it was creating a server. A client-only program never
     * does that, so on Windows socket() failed here and the dial returned
     * null with nothing to show for it. Harmless everywhere else: the
     * initialiser is guarded and idempotent. */
    http_server_init();

    char host[256], path[1024];
    int  port = 80;
    int  tls  = 0;
    int  pr = ws_parse_url(url, host, sizeof(host), &port, path, sizeof(path), &tls);
    if (pr != 0) return NULL;

    /* Resolve + connect, over each address the host resolves to (IPv6 and
     * IPv4 alike) as aether_net_dial_addrs describes. getaddrinfo rather than gethostbyname: the
     * latter returns a pointer into a process-static struct, which two
     * threads dialling at once would race on. */
    /* The sandbox's tcp check, as std.net's connect makes it. */
    char tcp_res[300];
    if (!aether_sandbox_check("tcp", aether_net_resource(tcp_res, sizeof tcp_res, host, port)))
        return NULL;
    const char* why = NULL;
    int fd = aether_net_dial(host, port, 0, &why);
    if (fd < 0) return NULL;
#ifdef SO_NOSIGPIPE
    int nosigpipe = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosigpipe, sizeof(nosigpipe));
#endif

    /* wss:// -- wrap the connected socket before a single handshake byte
     * moves. The CTX is the HTTP client's, so wss inherits the same trust
     * store, the same Windows CA probing and the same TLS floor as https;
     * there is no second policy to keep in step. Verification is left ON:
     * an opt-out belongs behind an explicit call, not implied by the URL. */
    void* ssl = NULL;
    if (tls) {
#ifndef AETHER_HAS_OPENSSL
        /* Plain ws:// works in this build; wss:// cannot, because the TLS
         * client is OpenSSL's. Fail here rather than silently dialling in
         * clear text -- a caller that asked for wss:// must not get ws://. */
        close(fd);
        return NULL;
#else
        SSL_CTX* ctx = aether_http_client_ssl_ctx();
        if (!ctx) { close(fd); return NULL; }
        SSL* s = SSL_new(ctx);
        if (!s) { close(fd); return NULL; }
        const char* kx_why = NULL;
        if (aether_tls_kx_apply(s, aether_tls_kx_policy_client(), &kx_why) != 0) {
            SSL_free(s);
            close(fd);
            return NULL;
        }

        /* SNI, so a virtual-hosted endpoint returns the right certificate. */
        SSL_set_tlsext_host_name(s, host);

        /* Pin the certificate to the host we asked for. An IP literal needs
         * set1_ip_asc: older OpenSSL's set1_host does not detect IPs, and
         * silently pinning nothing is exactly the failure this prevents. */
        X509_VERIFY_PARAM* vpm = SSL_get0_param(s);
        X509_VERIFY_PARAM_set_hostflags(vpm, AETHER_HOSTFLAGS);
        struct in_addr  in4;
        struct in6_addr in6;
        if (inet_pton(AF_INET, host, &in4) == 1 ||
            inet_pton(AF_INET6, host, &in6) == 1) {
            X509_VERIFY_PARAM_set1_ip_asc(vpm, host);
        } else {
            X509_VERIFY_PARAM_set1_host(vpm, host, 0);
        }

        aether_tls_fd_no_sigpipe(fd);
        SSL_set_fd(s, fd);
        if (aether_tls_connect_nopipe(s) != 1) {
            SSL_free(s);
            close(fd);
            return NULL;
        }
        ssl = s;
#endif
    }

    /* Sec-WebSocket-Key: 16 random bytes, base64. Like the mask, this is a
     * handshake nonce rather than a secret — it exists so a cached HTTP
     * response cannot be mistaken for a successful upgrade. */
    unsigned char nonce[16];
    {
        static unsigned int kseed = 0;
        if (kseed == 0) {
            /* getpid lives in <process.h> on MinGW, not <unistd.h>; the Win32
             * spelling avoids pulling in another header for one call. */
#ifdef _WIN32
            unsigned int pid = (unsigned int)GetCurrentProcessId();
#else
            unsigned int pid = (unsigned int)getpid();
#endif
            kseed = (unsigned int)time(NULL) ^ pid;
        }
        for (int i = 0; i < 16; i++) {
            kseed = kseed * 1103515245u + 12345u;
            nonce[i] = (unsigned char)((kseed >> 16) & 0xFF);
        }
    }
    char* key_b64 = cryptography_base64_encode_raw((const char*)nonce, 16);
    if (!key_b64) { close(fd); return NULL; }
    /* 16 bytes -> 22 unpadded chars; RFC 6455 wants the padded 24. */
    char client_key[32];
    snprintf(client_key, sizeof(client_key), "%s==", aether_string_data(key_b64));
    string_release(key_b64);

    char authority[300];
    aether_addr_authority(authority, sizeof authority, host, port);
    char req[2048];
    int rn = snprintf(req, sizeof(req),
        "GET %s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "\r\n",
        path, authority, client_key);
    /* From here every failure must drop the SSL as well as the socket, so
     * the bail-outs below go through one place rather than repeating the
     * pair and eventually forgetting one. */
#ifdef AETHER_HAS_OPENSSL
#define WS_DIAL_FAIL() do { \
        if (ssl) { SSL_free((SSL*)ssl); } \
        close(fd); \
        return NULL; \
    } while (0)
#else
/* ssl is always NULL here: wss:// returned above, so there is nothing to free. */
#define WS_DIAL_FAIL() do { \
        close(fd); \
        return NULL; \
    } while (0)
#endif

    if (rn <= 0 || rn >= (int)sizeof(req)) WS_DIAL_FAIL();
    if (ws_dial_send(ssl, fd, req, rn) != rn) WS_DIAL_FAIL();

    /* Read the response head. Byte-at-a-time to the terminator so no body or
     * first frame is consumed into a discarded buffer — the server may send
     * a frame immediately after the 101. */
    char resp[2048];
    int rlen = 0;
    while (rlen < (int)sizeof(resp) - 1) {
        int got = ws_dial_recv(ssl, fd, resp + rlen, 1);
        if (got != 1) WS_DIAL_FAIL();
        rlen++;
        if (rlen >= 4 && memcmp(resp + rlen - 4, "\r\n\r\n", 4) == 0) break;
    }
    resp[rlen] = '\0';

    if (strncmp(resp, "HTTP/1.1 101", 12) != 0 &&
        strncmp(resp, "HTTP/1.0 101", 12) != 0) WS_DIAL_FAIL();

    /* Validate the accept hash. Skipping this would let any 101 through,
     * including one from a server that never saw our key. */
    char* want = ws_expected_accept(client_key);
    if (!want) WS_DIAL_FAIL();
    int ok = 0;
    for (const char* line = resp; line && *line; ) {
        const char* eol = strstr(line, "\r\n");
        size_t llen = eol ? (size_t)(eol - line) : strlen(line);
        if (llen > 21 && strncasecmp(line, "Sec-WebSocket-Accept:", 21) == 0) {
            const char* v = line + 21;
            while (*v == ' ' || *v == '\t') v++;
            size_t vlen = llen - (size_t)(v - line);
            while (vlen > 0 && (v[vlen-1] == ' ' || v[vlen-1] == '\t')) vlen--;
            if (vlen == strlen(want) && strncmp(v, want, vlen) == 0) ok = 1;
            break;
        }
        line = eol ? eol + 2 : NULL;
    }
    free(want);
    if (!ok) WS_DIAL_FAIL();

    /* Hand the connection to the shared codec. The HttpConn is minimal on
     * purpose: the frame path uses only fd and ssl, and conn_send/conn_recv
     * already branch on ssl -- which is why the entire frame codec works
     * over TLS without knowing TLS exists. */
    HttpConn* conn = (HttpConn*)calloc(1, sizeof(HttpConn));
    if (!conn) WS_DIAL_FAIL();
    conn->fd  = fd;
    conn->ssl = ssl;   /* NULL for ws://, so conn_send takes the plain branch */

    HttpWsConn* ws = (HttpWsConn*)calloc(1, sizeof(HttpWsConn));
    if (!ws) { free(conn); WS_DIAL_FAIL(); }
#undef WS_DIAL_FAIL
    ws->conn      = conn;
    ws->mask_tx   = 1;   /* we are the client: every frame we send is masked */
    ws->owns_conn = 1;   /* we dialled it, so we close and free it */
    ws->max_message = HTTP_WS_DEFAULT_MAX_MESSAGE;   /* #3739 */
    return ws;
}

/* Release a handle from http_ws_connect. A server-side handle must NOT be
 * passed here — the request loop owns those. */
void http_ws_client_free(HttpWsConn* ws) {
    if (!ws) return;
    if (ws->owns_conn && ws->conn) {
#ifdef AETHER_HAS_OPENSSL
        /* wss:// handles own their SSL as well as the socket. Shut it down
         * before closing the fd so the peer gets a close_notify rather than
         * a truncated connection; the CTX is process-wide and stays. */
        if (ws->conn->ssl) conn_tls_close(ws->conn);
#endif
        if (ws->conn->fd >= 0) {
            /* After a protocol failure (ws_fail) the failed frame is unread;
             * drain it so the close frame is not lost to a reset. */
            if (ws->conn->linger_on_close) conn_linger(ws->conn->fd, ws->conn->linger_max_ms);
            close(ws->conn->fd);
        }
        free(ws->conn);
    }
    /* Grown by ws_msg_grow through aether_caps_realloc, so released through
     * the cap with the size it holds: plain free() left msg_cap counted for
     * every handle freed, and a program under a memory cap reached it
     * holding nothing (#3758). */
    aether_caps_free(ws->msg_buf, ws->msg_cap);
    free(ws);
}

static int ws_send_handshake(HttpConn* conn, const char* client_key) {
    /* Magic GUID per RFC 6455 §1.3. */
    static const char* GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    char concat[256];
    int n = snprintf(concat, sizeof(concat), "%s%s", client_key, GUID);
    if (n <= 0 || n >= (int)sizeof(concat)) return -1;

    unsigned char digest[WS_SHA1_LEN];  /* 20 bytes */
    ws_sha1((const unsigned char*)concat, (size_t)n, digest);

    char* accept_b64 = cryptography_base64_encode_raw((const char*)digest,
                                                       WS_SHA1_LEN);
    if (!accept_b64) return -1;

    /* SHA-1 is 20 bytes -> 28 base64 chars + 1 padding '=' to reach
     * a multiple of 4. The cryptography wrapper is documented as
     * unpadded; append it ourselves. */
    char resp[512];
    int rn = snprintf(resp, sizeof(resp),
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: %s=\r\n"
        "\r\n",
        aether_string_data(accept_b64));
    string_release(accept_b64);
    if (rn <= 0 || rn >= (int)sizeof(resp)) return -1;
    if (conn_send(conn, resp, rn) != rn) return -1;
    return 0;
}

static void server_add_request_hook(HttpServer* server, HttpRequestHook hook,
                                    void* user_data, void (*release)(void*),
                                    int loop_safe) {
    struct HttpRequestHookNode* node =
        (struct HttpRequestHookNode*)malloc(sizeof(*node));
    if (!node) {
        /* Not installed: what it would have owned goes now, as a middleware's
         * does. The node used to be written through unchecked. */
        if (release && user_data) release(user_data);
        return;
    }
    node->hook = hook;
    node->user_data = user_data;
    node->release = release;
    node->loop_safe = loop_safe;
    node->next = NULL;
    if (!server->request_hook_chain) {
        server->request_hook_chain = node;
    } else {
        struct HttpRequestHookNode* tail = server->request_hook_chain;
        while (tail->next) tail = tail->next;
        tail->next = node;
    }
    loop_plan_changed(server);   /* #3269 */
}

void http_server_use_request_hook(HttpServer* server,
                                  HttpRequestHook hook,
                                  void* user_data) {
    if (!server || !hook) return;
    server_add_request_hook(server, hook, user_data, NULL, 0);
}

/* A hook that says it never blocks (#3214): the proxy event loop runs it. */
void http_server_use_request_hook_loop_safe(HttpServer* server,
                                            HttpRequestHook hook,
                                            void* user_data) {
    if (!server || !hook) return;
    server_add_request_hook(server, hook, user_data, NULL, 1);
}

void http_server_use_response_transformer(HttpServer* server,
                                          HttpResponseTransformer xform,
                                          void* user_data) {
    http_server_use_response_transformer_owned(server, xform, user_data, NULL);
}

void http_server_use_response_transformer_owned(HttpServer* server,
                                                HttpResponseTransformer xform,
                                                void* user_data,
                                                void (*release)(void*)) {
    struct HttpResponseTransformerNode* node = (server && xform)
        ? (struct HttpResponseTransformerNode*)malloc(sizeof(*node)) : NULL;
    if (!node) {
        /* Not installed: what it would have owned goes now. */
        if (release && user_data) release(user_data);
        return;
    }
    node->xform = xform;
    node->user_data = user_data;
    node->next = NULL;
    node->release = release;
    if (!server->response_transformer_chain) {
        server->response_transformer_chain = node;
    } else {
        struct HttpResponseTransformerNode* tail = server->response_transformer_chain;
        while (tail->next) tail = tail->next;
        tail->next = node;
    }
}

// Route matching with parameter extraction
int http_route_matches(const char* pattern, const char* path, HttpRequest* req) {
    // Free any params captured by a previous candidate-route check on this
    // request. A route table tries each pattern in turn until one matches, so
    // without this every non-matching (and every partially-matching) route
    // leaks the two arrays plus their strings, since http_request_free only
    // reclaims the final call's set. Doing it before the exact-match return
    // also clears stale params a failed earlier pattern left behind.
    if (req->param_keys) {
        for (int i = 0; i < req->param_count; i++) free(req->param_keys[i]);
        free(req->param_keys);
        req->param_keys = NULL;
    }
    if (req->param_values) {
        for (int i = 0; i < req->param_count; i++) free(req->param_values[i]);
        free(req->param_values);
        req->param_values = NULL;
    }
    req->param_count = 0;

    // Exact match
    if (strcmp(pattern, path) == 0) {
        return 1;
    }

    // Pattern matching with parameters
    const char* p = pattern;
    const char* u = path;

    // Allocate space for params
    req->param_keys = (char**)malloc(sizeof(char*) * 10);
    req->param_values = (char**)malloc(sizeof(char*) * 10);
    req->param_count = 0;
    if (!req->param_keys || !req->param_values) {
        free(req->param_keys);   req->param_keys = NULL;
        free(req->param_values); req->param_values = NULL;
        return 0;
    }

    while (*p && *u) {
        if (*p == ':') {
            // Parameter segment
            p++; // Skip ':'

            // Extract parameter name
            const char* param_start = p;
            while (*p && *p != '/') p++;

            int param_name_len = p - param_start;

            // Extract parameter value from URL
            const char* value_start = u;
            while (*u && *u != '/') u++;

            int value_len = u - value_start;

            // The arrays hold at most 10 params; a pattern with more would
            // overflow them. Treat that as a non-match rather than corrupt heap.
            if (req->param_count >= 10) return 0;

            char* param_name = (char*)malloc(param_name_len + 1);
            char* value = (char*)malloc(value_len + 1);
            if (!param_name || !value) { free(param_name); free(value); return 0; }
            strncpy(param_name, param_start, param_name_len);
            param_name[param_name_len] = '\0';
            strncpy(value, value_start, value_len);
            value[value_len] = '\0';

            req->param_keys[req->param_count] = param_name;
            req->param_values[req->param_count] = value;
            req->param_count++;

        } else if (*p == '*') {
            // Wildcard - matches anything remaining
            return 1;
        } else if (*p == *u) {
            p++;
            u++;
        } else {
            // No match
            return 0;
        }
    }
    
    // Both should be at end for exact match
    return (*p == '\0' && *u == '\0');
}

// Handle a single client connection
#include <time.h>

/* Monotonic microsecond clock for per-request latency measurement, in 64
 * bits. In a `long`, 32 bits on Windows, the product overflowed once the
 * clock (time since boot there) passed 35.8 minutes, undefined behaviour
 * that only happened to wrap, and a duration past 35.8 minutes (a long
 * stream) wrapped with it (#3096). */
static int64_t http_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* HTTP/1.1 Connection-header inspection. Returns 1 if the client
 * asked to keep the connection open after this request, 0 if it asked
 * for close (explicitly or by HTTP/1.0 default). Used by the
 * keep-alive loop in handle_client_connection. */
static int http_request_wants_keepalive(HttpRequest* req) {
    if (!req) return 0;
    const char* conn_hdr = http_get_header(req, "Connection");
    int is_http_1_0 = req->http_version &&
                      strstr(req->http_version, "HTTP/1.0") != NULL;
    if (conn_hdr) {
        if (http_strcasestr(conn_hdr, "close") != NULL) return 0;
        if (http_strcasestr(conn_hdr, "keep-alive") != NULL) return 1;
    }
    /* No header: HTTP/1.1 defaults to keep-alive, HTTP/1.0 to close. */
    return is_http_1_0 ? 0 : 1;
}

/* Route lookup, shared by both dispatch paths. HEAD is GET-without-body
 * (RFC 9110 section 9.3.2), so a path with only a GET route answers HEAD with
 * the shape GET would have produced; an exact HEAD route still wins. The
 * keep-alive path had no such fallback and answered every HEAD with 404. */
static HttpRoute* http_resolve_route(HttpServer* server, HttpRequest* req) {
    HttpRoute* head_to_get = NULL;
    int is_head = req->method && strcmp(req->method, "HEAD") == 0;
    for (HttpRoute* route = server->routes; route; route = route->next) {
        if (!http_route_matches(route->path_pattern, req->path, req)) continue;
        if (strcmp(route->method, req->method) == 0 ||
            strcmp(route->method, "*") == 0) {
            return route;
        }
        if (is_head && !head_to_get && strcmp(route->method, "GET") == 0) {
            head_to_get = route;
        }
    }
    return head_to_get;
}

static int response_settle_keep_alive(HttpServer* server, HttpRequest* req,
                                      HttpServerResponse* res, int requests_served,
                                      int max_requests, int holds_worker);

/* Per-request slice of the connection lifecycle. Returns:
 *    1 — request was processed; caller may loop for another request
 *        on the same connection (subject to keep-alive policy).
 *    0 — connection should close (parse failure, EOF, client asked
 *        for close, or the response status mandates close).
 *
 * Uses the conn's persistent read buffer so that bytes the previous
 * request's recv loop pulled past its own boundary (HTTP pipelining,
 * or just two requests in one TCP packet) are not dropped. */
/* Emit `res` on `conn` and decide whether the connection carries another
 * request. Owns `req` and `res` and frees both. Reached from the route
 * handler AND from a middleware short-circuit: the short-circuit used to
 * send the response itself and close, so every reverse-proxied response
 * (the proxy middleware answers by short-circuiting) closed its inbound
 * connection, whatever the server keep-alive setting said (#1653). */
/* The most of a streamed request body (#626) left unread when its response is
 * ready that is read and dropped to keep the connection. Past it the
 * connection closes instead: reading a declared 2 GiB to keep a connection
 * costs more than the connection is worth, and a refusal (the proxy's body
 * cap) is a refusal to read it. The pool path keeps a receive buffer of the
 * same size (HTTP_RX_KEEP_MAX). */
#define HTTP_BODY_DRAIN_MAX (64 * 1024)

/* The answer once http_request_body refused `req`'s body as past the
 * server's limit (#3740): 413, in place of whatever the handler or a
 * middleware set, since what it set was decided on a body it never had. A
 * response already on the wire (a takeover, a chunked stream) is the
 * caller's to skip. */
static void response_refuse_body(HttpRequest* req, HttpServerResponse* res) {
    if (req->body_refused) {
        http_response_reset(res);
        http_response_set_status(res, 413);
        http_response_set_header(res, "Content-Type", "text/plain");
        http_response_set_body(res, "request body exceeds server limit\n");
        return;
    }
    /* The body arrived too slowly for the server's body budget (#3737): the
     * handler had a body cut short, so whatever it answered is not an answer
     * to the request the client sent. 408 closes the connection, whose next
     * request would start in the middle of this one's body. */
    if (req->body_timed_out) {
        http_response_reset(res);
        http_response_set_status(res, 408);
        http_response_set_header(res, "Content-Type", "text/plain");
        http_response_set_body(res, "request body timed out\n");
    }
}

/* Whether some of `req`'s streamed body is still on its connection, which
 * then cannot carry another request: the next one would be read from the
 * middle of this one's body. */
static int request_body_unread(const HttpRequest* req) {
    return req->stream_conn && req->stream_consumed < req->stream_total;
}

/* Settle what is left of `req`'s streamed body before its response goes out
 * (#3255): a remainder within HTTP_BODY_DRAIN_MAX is read and dropped, so the
 * connection's next request starts where the client put it. A larger one, or
 * one the client stops sending, is left, request_body_unread says so, and
 * keep_alive_decision closes the connection, in stages: the client may still
 * be sending, and the reset that closing over unread bytes sends can destroy
 * the response.
 *
 * Only the route handler's path drained before, without a bound. A
 * middleware's answer (the proxy refusing a body over its cap before reading
 * it, a 429 from the rate limiter, the proxy's 400 for a body that stopped
 * short) kept the connection with the body still on it, and the body was
 * parsed as the next request: a body carrying a request of its own had that
 * request served, behind whatever the middleware had refused. */
static void request_body_settle(HttpConn* conn, HttpRequest* req) {
    if (!req->stream_conn) return;
    HttpConn* sconn = (HttpConn*)req->stream_conn;
    int64_t left = req->stream_total - req->stream_consumed;
    if (left > 0 && left <= HTTP_BODY_DRAIN_MAX) {
        /* What is already buffered first, then off the socket in small reads
         * (no buffer the body's size); a client that stops sending ends it at
         * the receive timeout, leaving the rest unread. */
        int buffered = sconn->write_pos - sconn->read_pos;
        if (buffered > 0) {
            int drop = buffered < (int)left ? buffered : (int)left;
            sconn->read_pos += drop;
            req->stream_consumed += drop;
            left -= drop;
        }
        while (left > 0) {
            char scratch[4096];
            int chunk = left < (int64_t)sizeof(scratch) ? (int)left : (int)sizeof(scratch);
            int n = conn_recv_body(sconn, scratch, chunk);   /* under the body's budget, #3737 */
            if (n <= 0) break;
            req->stream_consumed += n;
            left -= n;
        }
    }
    if (left > 0) conn->linger_on_close = 1;
}

static int finish_response(HttpServer* server, HttpConn* conn,
                           HttpRequest* req, HttpServerResponse* res,
                           int requests_served, int max_requests) {
    /* The body's rest first: whether the connection can carry another
     * request depends on it, and the response says which (#3255). */
    request_body_settle(conn, req);
    int will_keep_alive = response_settle_keep_alive(server, req, res, requests_served,
                                                     max_requests, 1);

    /* Issue #383 zero-copy: dispatched via the helper so the same
     * behaviour applies whether we got here from the route handler
     * or from a middleware short-circuit (the chain at line ~2270
     * also calls this helper). */
    int force_close = send_response_with_optional_sendfile(conn, res, req);
    if (force_close) will_keep_alive = 0;

    // Cleanup
    http_request_free(req);
    http_server_response_free(res);
    if (will_keep_alive) conn_buf_trim(conn);
    return will_keep_alive;
}

/* Whether the connection carries another request after `res`, stated in
 * its headers: a definite length and the Connection header, and Keep-Alive
 * when the server caps requests per connection. finish_response's decision,
 * and the proxy event loop's for a response a middleware answered (#3214),
 * where `holds_worker` is 0: a connection on the loop costs no worker. */
static int keep_alive_decision(HttpServer* server, HttpRequest* req, int status,
                               int requests_served, int max_requests, int holds_worker) {
    /* Decide whether this response keeps the connection open.
     * Three things can force close:
     *   - keep-alive disabled on the server,
     *   - client requested close (or HTTP/1.0 default),
     *   - max_requests reached (caller passes the post-increment).
     * We also force close on response statuses that semantically
     * mandate it (408 Request Timeout, 426 Upgrade Required). */
    int will_keep_alive = server->keep_alive_enabled
                       && http_request_wants_keepalive(req)
                       && (max_requests == 0 ||
                           requests_served + 1 < max_requests)
                       && status != 408
                       && status != 426
                       /* the next request would start mid-body (#3255) */
                       && !request_body_unread(req);

    /* Without somewhere to park it, a kept connection holds its worker for
     * its whole life, so keeping one while others wait in the accept queue
     * takes their turn rather than saving a handshake: at 20 concurrent
     * clients against 16 workers that measured 99 rps, because four
     * connections never reached a worker. #1653 shipped this rule, which
     * closes exactly when the pool is saturated.
     *
     * With a parking lot the premise is gone: an idle connection costs a
     * descriptor, not a thread, and closing it would throw away the handshake
     * for no one's benefit (#1663). Keeping this rule on made the server
     * close 284 of 300 idle keep-alive connections, which is the behaviour
     * parking exists to remove. */
    if (will_keep_alive && holds_worker && !server->park_lot && http_pool_pending() > 0) {
        will_keep_alive = 0;
    }
    return will_keep_alive;
}

/* The Keep-Alive header's value when the server caps requests per
 * connection: how long an idle connection is kept and how many requests it
 * has left. */
static void keep_alive_value(HttpServer* server, int requests_served, int max_requests,
                             char* out, size_t cap) {
    int remaining = max_requests - requests_served - 1;
    int idle_sec = server->limits.idle_timeout_ms / 1000;
    snprintf(out, cap, "timeout=%d, max=%d", idle_sec, remaining);
}

static int response_settle_keep_alive(HttpServer* server, HttpRequest* req,
                                      HttpServerResponse* res, int requests_served,
                                      int max_requests, int holds_worker) {
    int will_keep_alive = keep_alive_decision(server, req, res->status_code, requests_served,
                                              max_requests, holds_worker);

    /* A persistent connection needs a definite body length, or the client
     * cannot tell where this response ends and the next begins. Responses
     * built without a body carry no Content-Length (http_response_create
     * sets only Content-Type and Server), so state it rather than close.
     * Not for an answer to HEAD: no body follows it whatever its fields say
     * (RFC 9110 9.3.2), and a Content-Length there states the GET's length,
     * so a 0 written for its empty body would misstate one it was not given
     * (#3713). */
    int head_only = req && req->method && strcmp(req->method, "HEAD") == 0;
    if (will_keep_alive && !head_only) {
        int has_length = 0;
        for (int i = 0; i < res->header_count; i++) {
            if (strcasecmp(res->header_keys[i], "Content-Length") == 0 ||
                strcasecmp(res->header_keys[i], "Transfer-Encoding") == 0) {
                has_length = 1;
                break;
            }
        }
        if (!has_length) {
            char len_str[32];
            long long len = res->sendfile_fd >= 0
                ? (long long)res->sendfile_size : (long long)res->body_length;
            snprintf(len_str, sizeof(len_str), "%lld", len);
            http_response_set_header(res, "Content-Length", len_str);
        }
    }

    /* Emit the right Connection / Keep-Alive headers so the client
     * knows what we're going to do. */
    if (will_keep_alive) {
        http_response_set_header(res, "Connection", "keep-alive");
        if (max_requests > 0) {
            char ka[64];
            keep_alive_value(server, requests_served, max_requests, ka, sizeof(ka));
            http_response_set_header(res, "Keep-Alive", ka);
        }
    } else {
        http_response_set_header(res, "Connection", "close");
    }
    return will_keep_alive;
}

/* For a response head the loop writes from the upstream's own bytes (its
 * direct path), the decision and the header lines that state it, which the
 * copying path's response gets in the same place: last, after every other
 * header. */
int http_server_keep_alive_lines(HttpServer* server, HttpRequest* req, int status,
                                 int requests_served, char* out, size_t cap,
                                 size_t* out_len) {
    *out_len = 0;
    if (!server || !req || !out || cap == 0) return 0;
    int max_requests = server->keep_alive_max;
    int keep = keep_alive_decision(server, req, status, requests_served, max_requests, 0);
    /* The two lines nearly every response gets are copied, not formatted: a
     * snprintf on every response for a constant (#3269). Only a cap on the
     * requests per connection has numbers to write. */
    static const char close_line[] = "Connection: close\r\n";
    static const char keep_line[]  = "Connection: keep-alive\r\n";
    const char* line = NULL;
    size_t n = 0;
    if (!keep) {
        line = close_line;
        n = sizeof(close_line) - 1;
    } else if (max_requests > 0) {
        char ka[64];
        keep_alive_value(server, requests_served, max_requests, ka, sizeof(ka));
        int w = snprintf(out, cap, "Connection: keep-alive\r\nKeep-Alive: %s\r\n", ka);
        *out_len = w < 0 ? 0 : ((size_t)w < cap ? (size_t)w : cap - 1);
        return keep;
    } else {
        line = keep_line;
        n = sizeof(keep_line) - 1;
    }
    if (n >= cap) n = cap - 1;
    memcpy(out, line, n);
    out[n] = '\0';
    *out_len = n;
    return keep;
}

/* handle_one_request's third answer, alongside 1 (keep going) and 0 (close):
 * the connection is idle between requests and may be parked. Distinct from 0
 * so a broken connection is still closed rather than parked. */
#define HTTP_REQUEST_IDLE 2

/* The connections whose worker is waiting for a request to begin
 * (live_fds in HttpServer), listed for that one receive. */
static void conn_live_add(HttpServer* server, int fd) {
    if (fd < 0) return;
    pthread_mutex_lock(&server->live_lock);
    if (server->live_count == server->live_cap) {
        int cap = server->live_cap ? server->live_cap * 2 : 16;
        int* grown = (int*)realloc(server->live_fds, sizeof(int) * (size_t)cap);
        if (!grown) {
            /* Not listed: a stop waits out this connection's idle timeout,
             * as every stop did before. */
            pthread_mutex_unlock(&server->live_lock);
            return;
        }
        server->live_fds = grown;
        server->live_cap = cap;
    }
    server->live_fds[server->live_count++] = fd;
    pthread_mutex_unlock(&server->live_lock);
}

static void conn_live_remove(HttpServer* server, int fd) {
    if (fd < 0) return;
    pthread_mutex_lock(&server->live_lock);
    for (int i = 0; i < server->live_count; i++) {
        if (server->live_fds[i] == fd) {
            server->live_fds[i] = server->live_fds[--server->live_count];
            break;
        }
    }
    pthread_mutex_unlock(&server->live_lock);
}

#ifdef _WIN32
/* shutdown(SD_BOTH) can leave a pending Winsock recv asleep until its
 * receive timeout. Wait for the first byte alongside a stop socket. The
 * accept loop drains its own wake socket, so the workers need a separate
 * one that stays readable until every worker has left. Only an idle read
 * waits here. A request already in progress keeps its own deadlines. */
static int conn_wait_first_byte(HttpServer* server, HttpConn* conn) {
    int idle = conn->applied_recv_timeout_ms;
    int64_t end = idle > 0 ? (int64_t)GetTickCount64() + idle : 0;
    WSAPOLLFD fds[2] = {
        { .fd = (SOCKET)conn->fd, .events = POLLRDNORM },
        { .fd = (SOCKET)server->wake_fds[1], .events = POLLRDNORM }
    };
    int count = server->wake_fds[1] >= 0 ? 2 : 1;
    while (!atomic_load(&server->stopping)) {
        /* Recheck stop even if the socket could not be opened or a
         * datagram was lost. Keep the original absolute idle deadline. */
        int64_t left = end ? end - (int64_t)GetTickCount64() : 1000;
        if (left <= 0) {
            conn_set_timeout_error();
            return -1;
        }
        int r = WSAPoll(fds, count, left > 1000 ? 1000 : (int)left);
        if (atomic_load(&server->stopping)) return 0;
        if (r < 0) return -1;
        if (r == 0) continue;
        if (fds[0].revents) return 1;
        /* A late wake from an earlier run must not cause a busy loop. */
        count = 1;
    }
    return 0;
}
#endif

/* conn_recv for the first bytes of a request, when nothing of it has been
 * read: the wait for a client's next request, which can last the idle
 * timeout. Listed for the wait so http_server_stop can end it (#2672), and
 * not started at all once the server is stopping, which reads as the client
 * having closed. The flag is read after the listing, and stop sets it before
 * it shuts the listed connections down, so a stop either finds this wait
 * listed or is seen here.
 *
 * On a TLS connection the head's clock (#3737) starts here, with the first
 * byte on the socket: a record can arrive a byte at a time, each inside the
 * idle timeout, and the read that waits for it to be whole has to be under
 * the head's deadline already. So the wait for that first byte is a poll
 * under the idle timeout, and the read after it runs under the deadline.
 * A plain recv returns at its first byte, and its caller starts the clock.
 * *started is set when the clock started here.
 *
 * Bytes on the socket that turn out to be whole records carrying no data (a
 * TLS 1.3 KeyUpdate, an empty record, a warning alert) are no request: the
 * connection is still idle, and the wait ends as an idle one does, with no
 * clock started (conn_tls_idle_probe). Started at those bytes, the head's
 * deadline passed while the client sent nothing more, and a kept-alive
 * connection whose client updated its keys was answered 408. */
static int conn_tls_buffered(HttpConn* conn);
static int conn_tls_idle_probe(HttpConn* conn);
static int conn_tls_record_begun(HttpConn* conn);
static int conn_recv_request_start(HttpServer* server, HttpConn* conn,
                                   void* buf, int len, int64_t* started) {
    int fd = conn->fd;
    conn_live_add(server, fd);
    int n = 0;
    if (!atomic_load(&server->stopping)) {
        int head_ms = server->limits.head_timeout_ms;
        if (head_ms > 0 && (conn->ssl || conn->pure_tls) && !conn_tls_buffered(conn) &&
            conn_tls_record_begun(conn)) {
            /* Part of a record is already in the TLS library, taken off the
             * socket by the check that woke this connection from the lot
             * (conn_readable_has_request): the request has begun, so its
             * clock starts now. Waiting on the empty socket for the next
             * byte instead let a client that sent one byte per idle timeout
             * be parked afresh each time, never cut off. */
            *started = conn_now_ms();
            conn_read_due_set(conn, *started + head_ms);
            n = conn_recv(conn, buf, len);
        } else if (head_ms > 0 && (conn->ssl || conn->pure_tls) && !conn_tls_buffered(conn)) {
            int idle = conn->applied_recv_timeout_ms > 0 ? conn->applied_recv_timeout_ms : -1;
            int64_t idle_end = idle > 0 ? conn_now_ms() + idle : 0;
            for (;;) {
                int wait = -1;
                if (idle_end) {
                    int64_t left = idle_end - conn_now_ms();
                    wait = left > 0 ? (int)left : 0;
                }
                int r = conn_poll_fd(fd, POLLIN, wait);
                if (r == 0) {
                    conn_set_timeout_error();
                    n = -1;
                } else if (r < 0) {
                    n = -1;
                } else if (conn_tls_idle_probe(conn) == 0) {
                    continue;   /* records with no data: still idle, the same wait */
                } else {
                    *started = conn_now_ms();
                    conn_read_due_set(conn, *started + head_ms);
                    n = conn_recv(conn, buf, len);
                }
                break;
            }
#ifdef _WIN32
        } else if (!conn->ssl && !conn->pure_tls && !conn->read_due_ms) {
            conn->read_due_hit = 0;
            n = conn_wait_first_byte(server, conn);
            if (n > 0) n = conn_recv(conn, buf, len);
#endif
        } else {
            n = conn_recv(conn, buf, len);
        }
    }
    conn_live_remove(server, fd);
    return n;
}

/* After the socket turned readable with no request begun, what its bytes
 * are (#3737): 1 plaintext to read, 0 nothing but whole records that carry
 * no data, which the TLS backend has now handled (a KeyUpdate, an empty
 * record, a warning alert), with nothing more on the socket, -1 part of a
 * record, or the end or an error, which the read that follows reports. Only
 * at 0 is the connection still idle: a record begun is a request begun, as
 * far as the head's clock goes, since one can arrive a byte at a time with
 * nothing of it decrypted until it is whole. */
static int conn_tls_idle_probe(HttpConn* conn) {
#ifdef AETHER_HAS_OPENSSL
    if (conn->ssl) {
        SSL* ssl = (SSL*)conn->ssl;
        unsigned char b;
        conn_sock_nonblocking(conn, 1);
        ERR_clear_error();
        int r = SSL_peek(ssl, &b, 1);
        int e = r > 0 ? SSL_ERROR_NONE : SSL_get_error(ssl, r);
        ERR_clear_error();
#ifdef _WIN32
        conn_sock_nonblocking(conn, 0);
#endif
        if (r > 0) return 1;
        if (e == SSL_ERROR_WANT_READ && !SSL_has_pending(ssl)) return 0;
        return -1;
    }
#endif
    if (conn->pure_tls) {
        /* The pure server handles the whole records the socket holds, and
         * says whether data, part of a record, or nothing is left (#3405). */
        int p = pt_server_pending(conn->pure_tls);
        if (p != 0) return p > 0 ? 1 : -1;
        /* Nothing held: unless more arrived meanwhile, or the client closed
         * (readable with nothing to read), the connection is idle. */
        return conn_poll_fd(conn->fd, POLLIN, 0) > 0 ? -1 : 0;
    }
    return 1;
}

/* Part of a record a TLS backend already holds, nothing of it decrypted:
 * the bytes have left the socket, so poll(2) does not see them, and the
 * request they begin has begun. */
static int conn_tls_record_begun(HttpConn* conn) {
#ifdef AETHER_HAS_OPENSSL
    if (conn->ssl) {
        SSL* ssl = (SSL*)conn->ssl;
        return SSL_pending(ssl) <= 0 && SSL_has_pending(ssl);
    }
#endif
    if (conn->pure_tls) return pt_server_pending(conn->pure_tls) < 0;
    return 0;
}

/* Plaintext a TLS backend already holds, which a read returns without
 * waiting on the socket and poll(2) does not see. */
static int conn_tls_buffered(HttpConn* conn) {
#ifdef AETHER_HAS_OPENSSL
    if (conn->ssl && SSL_pending((SSL*)conn->ssl) > 0) return 1;
#endif
    if (conn->pure_tls && pt_server_pending(conn->pure_tls) > 0) return 1;
    return 0;
}

/* A read of a request head under its deadline (#3737): the whole head must
 * arrive within head_timeout_ms of its first byte, *started, which is set
 * here once a byte is in hand (or by conn_recv_request_start). The deadline
 * stays on the connection's reads until conn_read_due_clear. With nothing of
 * the request read yet, this is the wait for one to begin. */
static int conn_recv_head(HttpServer* server, HttpConn* conn, void* buf, int len,
                          int64_t* started) {
    int head_ms = server->limits.head_timeout_ms;
    if (*started == 0 && conn->write_pos > conn->read_pos) *started = conn_now_ms();
    if (*started != 0 && head_ms > 0 && !conn->read_due_ms)
        conn_read_due_set(conn, *started + head_ms);
    if (conn->write_pos > conn->read_pos) return conn_recv(conn, buf, len);
    return conn_recv_request_start(server, conn, buf, len, started);
}

/* Did the last recv fail because the socket's receive timeout fired, rather
 * than because the peer went away? */
static int conn_recv_timed_out(void) {
#if defined(_WIN32)
    int e = WSAGetLastError();
    return e == WSAETIMEDOUT || e == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

/* Resolve this connection's peer and local address, once (#1719).
 *
 * Idempotent: after the first call `addrs_resolved` is set and the cached
 * text is returned unchanged, including when the lookup failed and the
 * cache holds "". A failed lookup is a real answer for a Unix-domain
 * socket, and retrying it per request is exactly the cost being removed.
 *
 * Not thread-safe by design: an HttpConn is owned by one worker at a
 * time. Parking hands it between workers, but never concurrently. */
/* One end of socket `fd` as text and port: the peer (getpeername) when
 * `peer`, else the local end (getsockname). "" and 0 when the lookup fails
 * or the family is neither IPv4 nor IPv6 (a Unix-domain socket). */
static void fd_end_text(int fd, int peer, char* buf, size_t cap, int* port) {
    buf[0] = '\0';
    *port = 0;
    if (fd < 0) return;
    struct sockaddr_storage ss;
    socklen_t sslen = sizeof(ss);
    int rc = peer ? getpeername(fd, (struct sockaddr*)&ss, &sslen)
                  : getsockname(fd, (struct sockaddr*)&ss, &sslen);
    if (rc != 0) return;
    aether_addr_unmap(&ss);   /* an IPv4 client of a "::" listener */
    const char* src = NULL;
    if (ss.ss_family == AF_INET) {
        struct sockaddr_in* sa = (struct sockaddr_in*)&ss;
        src = inet_ntop(AF_INET, &sa->sin_addr, buf, cap);
        *port = ntohs(sa->sin_port);
    } else if (ss.ss_family == AF_INET6) {
        struct sockaddr_in6* sa = (struct sockaddr_in6*)&ss;
        src = inet_ntop(AF_INET6, &sa->sin6_addr, buf, cap);
        *port = ntohs(sa->sin6_port);
    }
    if (!src) { buf[0] = '\0'; *port = 0; }
}

static void conn_resolve_addrs(HttpConn* c) {
    if (!c || c->addrs_resolved) return;
    c->addrs_resolved = 1;
    fd_end_text(c->fd, 1, c->remote_addr, sizeof(c->remote_addr), &c->remote_port);
    fd_end_text(c->fd, 0, c->local_addr, sizeof(c->local_addr), &c->local_port);
}

/* The peer and the local address of the connection on `fd`, resolved once
 * for the connection as conn_resolve_addrs does for an HttpConn (#1719).
 * The proxy event loop (aether_http_evloop.c) serves its connections
 * without an HttpConn, and its requests read "" for both: the proxy's
 * X-Forwarded-For named the hop "unknown" on Linux (#3169). `is_tls` is the
 * connection's: the loop terminates TLS too, and its requests said plain
 * HTTP to every middleware that asked (#3214). */
void http_conn_meta_from_fd(HttpConnMeta* meta, int fd, int is_tls) {
    if (!meta) return;
    fd_end_text(fd, 1, meta->remote_addr, sizeof(meta->remote_addr), &meta->remote_port);
    fd_end_text(fd, 0, meta->local_addr, sizeof(meta->local_addr), &meta->local_port);
    meta->is_tls = is_tls ? 1 : 0;
}

/* `meta` copied into `req`, replacing what it held, as
 * http_request_copy_conn_meta does for an HttpConn. The strings are the
 * request's, freed by http_request_free; a parse does not reset them. */
void http_request_set_conn_meta(HttpRequest* req, const HttpConnMeta* meta) {
    if (!req || !meta) return;
    free(req->remote_addr);
    req->remote_addr = meta->remote_addr[0] ? strdup(meta->remote_addr) : NULL;
    req->remote_port = meta->remote_addr[0] ? meta->remote_port : 0;
    free(req->local_addr);
    req->local_addr = meta->local_addr[0] ? strdup(meta->local_addr) : NULL;
    req->local_port = meta->local_addr[0] ? meta->local_port : 0;
    req->is_tls = meta->is_tls;
    req->conn_id = 0;   /* the event loop's connections have none */
}

/* Connection-level metadata that handlers learn from the kernel rather
 * than from the request bytes, copied into a request. Every request a
 * connection carries gets it: the HTTP/1.1 dispatcher calls this after the
 * parse, the h2 dispatch after it builds each stream's request (#3175).
 *
 * Resolved ONCE per connection (#1719) — neither address can change
 * while the socket is open, and fetching them per request cost 2
 * syscalls, 2 inet_ntop calls and 2 strdups each time. nginx makes none
 * of those calls at all.
 *
 * - remote_addr/remote_port (getpeername): the trusted peer. The
 *   X-Forwarded-For header is client-supplied and a wrong basis for an
 *   allow/deny decision on a direct listener; this is the kernel's view
 *   of the socket, which is unspoofable.
 * - local_addr/local_port (getsockname): which NIC this accepted fd is
 *   bound to. Needed when the listener binds 0.0.0.0 and the handler
 *   gates on the receiving interface (admin-on-loopback, multi-tenant
 *   per-IP routing).
 * - is_tls: the connection wrapper, not anything in the wire bytes.
 *   Drives scheme/redirect/cookie-Secure decisions.
 *
 * The request keeps owning its copies — http_request_free frees both —
 * so the strdups stay and only the syscalls go. A failed lookup leaves
 * the cache empty and the accessors return ""/0, as before.
 *
 * IPv4 + IPv6 via sockaddr_storage. Runs on the thread that owns the
 * connection (conn_resolve_addrs is not thread-safe). */
void http_request_copy_conn_meta(HttpRequest* req, HttpConn* conn) {
    if (!req || !conn) return;
    conn_resolve_addrs(conn);
    if (conn->remote_addr[0]) {
        req->remote_addr = strdup(conn->remote_addr);
        req->remote_port = conn->remote_port;
    }
    if (conn->local_addr[0]) {
        req->local_addr = strdup(conn->local_addr);
        req->local_port = conn->local_port;
    }
    req->is_tls = (conn->ssl != NULL || conn->pure_tls != NULL) ? 1 : 0;
    req->conn_id = conn->conn_id;
}

/* `line` (`line_len` bytes, no line ending) names header `name`
 * (`name_len` bytes, compared without case), and *value / *value_len are its
 * value where it lies, the whitespace around it trimmed:
 * http_find_header_span's reading of a line, which the head check makes
 * itself as it walks the lines. Where it lies, not a copy: a copy into a
 * 256 byte buffer was cut there, and a Content-Length read from its first
 * 255 bytes is a different number from the one the sender wrote (#3520). */
static int head_line_value(const char* line, size_t line_len,
                           const char* name, size_t name_len,
                           const char** value, size_t* value_len) {
    if (line_len <= name_len || line[name_len] != ':' ||
        strncasecmp(line, name, name_len) != 0) return 0;
    const char* v = line + name_len + 1;
    const char* v_end = line + line_len;
    while (v < v_end && (*v == ' ' || *v == '\t')) v++;
    while (v_end > v && (v_end[-1] == ' ' || v_end[-1] == '\t')) v_end--;
    *value = v;
    *value_len = (size_t)(v_end - v);
    return 1;
}

/* What the worker path checks in a request head before it trusts the head's
 * framing, in one place, which the proxy event loop asks too (#3236): the
 * loop read Content-Length alone and forwarded heads this path refuses, a
 * "Content-Length : 5" among them, which a front end may read as a length
 * where this server sees none. `head` is the request line's first byte and
 * `hdr_end` the blank line's "\r\n\r\n". HTTP_HEAD_OK fills *content_length
 * (0 when there is none) and *chunked; anything else is the status the
 * request is refused with.
 *
 * Each header line is read once, for its shape and for the two framing
 * headers at the same time: three walks over the head before, on every
 * request on both paths (#3269). Two shapes are rejected rather than
 * interpreted, because interpreting them is where recipients disagree and a
 * disagreement about a framing header is request smuggling:
 *
 *   "Content-Length : 5"  whitespace between the name and the colon. RFC 9112
 *                         5.1 requires a server to reject it. Ignoring it,
 *                         which is what an exact-match scan does, means this
 *                         server sees no body where a laxer front end sees one.
 *
 *   "X-Fold: a\r\n b"      an obs-fold continuation. RFC 9112 5.2 deprecated it
 *                         and requires a server that does not support it to
 *                         reject the message rather than guess at where the
 *                         value ends.
 */
int http_request_head_check(const char* head, const char* hdr_end,
                            int64_t* content_length, int* chunked) {
    *content_length = 0;
    *chunked = 0;
    /* A NUL makes the head something other than a request (RFC 9110 5.5),
     * and the parser, which scans it as a C string, would stop there and
     * take the rest of the head for the body (#3254). */
    if (memchr(head, '\0', (size_t)(hdr_end - head))) return HTTP_HEAD_MALFORMED;
    /* Every line of a head ends in CR LF, and a CR or an LF anywhere else
     * makes it something other than a request too (RFC 9112 2.2: a bare CR
     * is invalid, and a bare LF is a line end only to a recipient that
     * chooses to read it so). The lines below are split at each LF, the
     * parser splits them at each CR LF and the end of the head is the first
     * CR LF CR LF, so with a bare one the three read different headers:
     * "Host: a\nContent-Length: 2" was a length to this check and part of
     * the Host value to the parser, and a bare CR in a value went on to an
     * upstream that may take it for a line end (found by tests/fuzz/http_head). */
    for (const char* p = head; (p = (const char*)memchr(p, '\r', (size_t)(hdr_end - p))) != NULL; p++)
        if (p + 1 >= hdr_end || p[1] != '\n') return HTTP_HEAD_MALFORMED;
    for (const char* p = head; (p = (const char*)memchr(p, '\n', (size_t)(hdr_end - p))) != NULL; p++)
        if (p == head || p[-1] != '\r') return HTTP_HEAD_MALFORMED;
    /* A request line longer than the parser's line buffer is answered rather
     * than dropped, and it is checked here so the parser's own bound is never
     * the thing a client reaches. */
    const char* rl_end = (const char*)memchr(head, '\n', (size_t)(hdr_end - head));
    size_t rl_len = rl_end ? (size_t)(rl_end - head) : (size_t)(hdr_end - head);
    if (rl_len >= HTTP_MAX_REQUEST_LINE) return HTTP_HEAD_URI_TOO_LONG;

    /* The first Content-Length where it lies in the head, compared whole
     * with any later one, and every Transfer-Encoding's codings, read where
     * they lie as one list. */
    const char* cl_value = NULL;
    size_t cl_len = 0;
    HttpTeCodings te = { 0, 0, 0, 0 };
    int cl_count = 0, cl_differing = 0, te_count = 0, count = 0;
    for (const char* line = rl_end ? rl_end + 1 : hdr_end; line < hdr_end; ) {
        const char* eol = (const char*)memchr(line, '\n', (size_t)(hdr_end - line));
        const char* line_end = eol ? eol : hdr_end;
        size_t line_len = (size_t)(line_end - line);
        if (line_len && line[line_len - 1] == '\r') line_len--;

        /* Headers first: a line this server would read differently from the
         * peer that sent it is refused before its framing is trusted. */
        if (line_len >= HTTP_MAX_HEADER_LINE) return HTTP_HEAD_TOO_LARGE;
        if (line_len > 0 && ++count > HTTP_MAX_HEADERS) return HTTP_HEAD_TOO_LARGE;
        if (line_len > 0) {
            if (line[0] == ' ' || line[0] == '\t') return HTTP_HEAD_BAD_FRAMING;  /* obs-fold */
            const char* colon = (const char*)memchr(line, ':', line_len);
            if (!colon) return HTTP_HEAD_BAD_FRAMING;                 /* no field name */
            if (colon > line && (colon[-1] == ' ' || colon[-1] == '\t'))
                return HTTP_HEAD_BAD_FRAMING;
            size_t name_len = (size_t)(colon - line);
            if (name_len == 0) return HTTP_HEAD_BAD_FRAMING;
            char name[128];
            if (name_len >= sizeof(name)) return HTTP_HEAD_BAD_FRAMING;
            memcpy(name, line, name_len);
            name[name_len] = '\0';
            if (!http_header_name_ok(name)) return HTTP_HEAD_BAD_FRAMING;

            const char* value = NULL;
            size_t value_len = 0;
            if (head_line_value(line, line_len, "Content-Length", 14, &value, &value_len)) {
                /* The first value, and whether a later one disagrees. */
                if (cl_count++ == 0) {
                    cl_value = value;
                    cl_len = value_len;
                } else if (value_len != cl_len || memcmp(cl_value, value, cl_len) != 0) {
                    cl_differing = 1;
                }
            } else if (head_line_value(line, line_len, "Transfer-Encoding", 17,
                                       &value, &value_len)) {
                te_count++;
                http_te_codings_add(&te, value, value_len);
            }
        }
        if (!eol) break;
        line = eol + 1;
    }

    if (cl_count > 0) {
        /* Two lengths that disagree leave no single answer about where this
         * message ends, and a value that is not a count of bytes leaves none
         * either. Both are unrecoverable rather than something to pick from
         * (RFC 9112 6.3): guessing is what lets a front end and this server
         * disagree about where one request stops and the next begins. A
         * Content-Length is a plain count of digits, read whole by the one
         * reader std.net has for it: a sign, a spelled number, or a value
         * that does not fit has no length in it. The bound is INT64_MAX on
         * every platform: LONG_MAX is 2^31 - 1 on Windows, where a body past
         * 2 GiB was refused as bad framing (#3761). */
        uint64_t declared = 0;
        if (cl_differing ||
            http_parse_count(cl_value, cl_len, 10, (uint64_t)INT64_MAX, &declared) != 0)
            return HTTP_HEAD_BAD_FRAMING;
        *content_length = (int64_t)declared;
    }

    /* Transfer-Encoding decides where the body ends, and when it is present
     * Content-Length does not (RFC 9112 6.3). Ignoring it read a chunked
     * upload as having no body at all: the payload was dropped, and the chunk
     * bytes stayed in the stream to be parsed as the beginning of the next
     * request. Against a front end that does honour the header, that
     * disagreement about where one request ends is request smuggling.
     *
     * A message carrying both is refused rather than resolved, because the
     * two lengths are exactly what a smuggling pair is built from and no
     * legitimate sender emits both. */
    if (te_count > 0) {
        /* chunked is the final coding, and named once, or the length of the
         * body is not known (RFC 9112 6.3). The first field was searched for
         * the word: "xchunked" and "chunked, gzip" were read as chunked,
         * and a second field ("chunked", then "identity") was not read at
         * all, where a front end reading the list whole finds no length and
         * refuses, or reads to the close (found by tests/fuzz/http_head).
         * Codings ahead of chunked ("gzip, chunked") stay the handler's to
         * undo, as before. */
        *chunked = http_te_is_chunked(&te);
        /* Both lengths present, or a coding this server cannot decode: refuse
         * the message rather than pick one of the two answers. */
        if (cl_count > 0 || !*chunked) return HTTP_HEAD_BAD_FRAMING;
    }
    return HTTP_HEAD_OK;
}

/* The largest chunked request body this server buffers: limits.max_chunked_body
 * (HTTP_DEFAULT_MAX_CHUNKED_BODY), and never more than max_body, which bounds
 * every other body request_body buffers. A chunked body declares no length in
 * advance, so nothing else bounds it. */
static int64_t server_chunked_body_cap(const HttpServer* server) {
    int64_t cap = server->limits.max_chunked_body;
    if (server->limits.max_body < cap) cap = server->limits.max_body;
    return cap;
}

/* The request whose bytes start at `req` (`len` of them, read so far) is
 * known to be a HEAD: its request line begins with that method and the space
 * after it. A request whose method has not arrived whole is not known to be
 * one. */
static int request_bytes_are_head(const char* req, size_t len) {
    return req && len >= 5 && memcmp(req, "HEAD ", 5) == 0;
}

/* Send a canned refusal, `msg` (`len` bytes: status line, headers, the blank
 * line, then a body), to the request whose bytes start at `req`, and close in
 * stages like every refusal of a request not read to its end (#3252). To a
 * request known to be a HEAD, the head only (#3711): RFC 9110 9.3.2, an
 * answer to HEAD carries no body, and a client reads one as the start of the
 * next response. The head keeps its Content-Length, which may state the
 * length the answer to a GET would have had. A refusal sent before the method
 * is known goes out whole, as before. Every refusal below goes through here. */
static void conn_send_refusal(HttpConn* conn, const char* req, size_t req_len,
                              const char* msg, size_t len) {
    size_t n = len;
    if (request_bytes_are_head(req, req_len)) {
        const char* end = strstr(msg, "\r\n\r\n");
        if (end) n = (size_t)(end - msg) + 4;
    }
    conn_send(conn, msg, (int)n);
    conn->linger_on_close = 1;
}

static void conn_send_headers_too_large(HttpConn* conn, const char* req, size_t req_len) {
    static const char msg[] =
        "HTTP/1.1 431 Request Header Fields Too Large\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: 24\r\n"
        "Connection: close\r\n"
        "\r\n"
        "header line is too long\n";
    conn_send_refusal(conn, req, req_len, msg, sizeof(msg) - 1);
}

/* A head that does not fit the connection buffer: answered 431 and closed in
 * stages like every refusal of a request not read to its end (#3252). It was
 * closed with nothing written and the rest of the head unread, and the reset
 * that sends could destroy the response to the request before it, which the
 * client had received but not yet read. */
static void conn_send_head_too_large(HttpConn* conn, const char* req, size_t req_len) {
    static const char msg[] =
        "HTTP/1.1 431 Request Header Fields Too Large\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: 26\r\n"
        "Connection: close\r\n"
        "\r\n"
        "request head is too large\n";
    conn_send_refusal(conn, req, req_len, msg, sizeof(msg) - 1);
}

static void conn_send_uri_too_long(HttpConn* conn, const char* req, size_t req_len) {
    static const char msg[] =
        "HTTP/1.1 414 URI Too Long\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: 26\r\n"
        "Connection: close\r\n"
        "\r\n"
        "request line is too long\r\n";
    conn_send_refusal(conn, req, req_len, msg, sizeof(msg) - 1);
}

static void conn_send_payload_too_large(HttpConn* conn, const char* req, size_t req_len) {
    static const char msg[] =
        "HTTP/1.1 413 Payload Too Large\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: 34\r\n"
        "Connection: close\r\n"
        "\r\n"
        "request body exceeds server limit\n";
    conn_send_refusal(conn, req, req_len, msg, sizeof(msg) - 1);
}

/* A request head that did not arrive whole within the server's head
 * timeout from its first byte (#3737). */
static void conn_send_request_timeout(HttpConn* conn, const char* req, size_t req_len) {
    static const char msg[] =
        "HTTP/1.1 408 Request Timeout\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: 23\r\n"
        "Connection: close\r\n"
        "\r\n"
        "request head timed out\n";
    conn_send_refusal(conn, req, req_len, msg, sizeof(msg) - 1);
}

/* A request body the server reads before the handler runs (a chunked one, or
 * one that fits the connection buffer) that came too slowly for the body's
 * budget (#3737). */
static void conn_send_body_timeout(HttpConn* conn, const char* req, size_t req_len) {
    static const char msg[] =
        "HTTP/1.1 408 Request Timeout\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: 23\r\n"
        "Connection: close\r\n"
        "\r\n"
        "request body timed out\n";
    conn_send_refusal(conn, req, req_len, msg, sizeof(msg) - 1);
}

/* Refuse a message whose framing this server will not guess at, and say so
 * before closing. A framing error cannot be answered on a kept-alive
 * connection, because where the next request starts is exactly what is in
 * doubt. */
static void conn_send_bad_framing(HttpConn* conn, const char* req, size_t req_len) {
    static const char msg[] =
        "HTTP/1.1 400 Bad Request\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: 45\r\n"
        "Connection: close\r\n"
        "\r\n"
        "request framing is ambiguous or unsupported\r\n";
    conn_send_refusal(conn, req, req_len, msg, sizeof(msg) - 1);
}

/* #2760: a request whose request line or headers do not parse. */
static void conn_send_bad_request_line(HttpConn* conn, const char* req, size_t req_len) {
    static const char msg[] =
        "HTTP/1.1 400 Bad Request\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: 22\r\n"
        "Connection: close\r\n"
        "\r\n"
        "malformed HTTP request";
    conn_send_refusal(conn, req, req_len, msg, sizeof(msg) - 1);
}

static void conn_set_recv_timeout(HttpConn* c, int ms);
static void conn_apply_recv_timeout(HttpServer* server, HttpConn* c);

/* The request hooks (#260 Tier 3: the access log, metrics, a program's own)
 * on the response about to be sent, `t_start` the request's start. Every
 * response the server sends is observed, the one a middleware answered
 * included (#3213): a proxied request, a 401 from basic auth, a 429 from
 * the rate limiter went unlogged and uncounted. Hooks observe; they do not
 * change the response. */
static void run_request_hooks(HttpServer* server, HttpRequest* req,
                              HttpServerResponse* res, int64_t t_start) {
    if (!server->request_hook_chain) return;
    int64_t duration_us = http_now_us() - t_start;
    for (struct HttpRequestHookNode* h = server->request_hook_chain; h; h = h->next)
        h->hook(req, res, duration_us, h->user_data);
}

/* The clock the hooks measure with, for the proxy event loop, which runs them
 * on the responses it sends (#3214, http_server_answer_bytes). */
int64_t http_server_clock_us(void) {
    return http_now_us();
}

/* A middleware's answer on the proxy event loop (#3214), made into the bytes
 * the worker path would send for it, by the same steps in the same order:
 * the hooks (dispatch_request's short-circuit), then finish_response's
 * keep-alive decision and headers, then the send short of sendfile, which
 * the loop never waits on: a staged file is dropped for HEAD and otherwise
 * read into the body, as send_response_with_optional_sendfile does for a
 * connection that cannot take it. */
int http_server_answer_bytes(HttpServer* server, HttpRequest* req,
                             HttpServerResponse* res, int64_t t_start_us,
                             int requests_served, char** buf, size_t* cap,
                             size_t* out_len) {
    if (!server || !req || !res || !buf || !cap || !out_len) return -1;
    run_request_hooks(server, req, res, t_start_us);
    int keep = response_settle_keep_alive(server, req, res, requests_served,
                                          server->keep_alive_max, 0);
    if (res->sendfile_fd >= 0 && req->method && strcmp(req->method, "HEAD") == 0) {
        close(res->sendfile_fd);
        res->sendfile_fd = -1;
    }
    response_load_staged_file(res);
    if (!response_serialize_wire(req, res, buf, cap, out_len)) return -1;
    return keep;
}

static int dispatch_request(HttpServer* server, HttpConn* conn,
                            HttpRequest* req, HttpServerResponse* res,
                            HttpMiddlewareNode* from, int64_t t_start,
                            int requests_served, int max_requests);

static int handle_one_request(HttpServer* server, HttpConn* conn,
                              int requests_served, int max_requests) {
    int64_t t_start = http_now_us();
    /* Lazy-allocate the read buffer on first use. */
    if (!conn->buf) {
        if (conn_buf_ensure(conn, HTTP_CONN_BUF_CAP) != 0) return 0;
        conn->read_pos = 0;
        conn->write_pos = 0;
    }
    /* Reclaim space at the head if the previous request consumed it. */
    conn_buf_compact(conn);

    /* A request the proxy event loop already took through the middleware
     * ahead of its proxy mount (http_server_adopt_request, #3214): it goes
     * on from the mount, read and parsed as it is. */
    if (conn->pending_req) {
        HttpRequest* req = conn->pending_req;
        HttpServerResponse* res = conn->pending_res;
        conn->pending_req = NULL;
        conn->pending_res = NULL;
        res->takeover_conn = conn;
        req->body_max = server->limits.max_body;   /* #3740 */
        conn_body_budget_start(conn, &server->limits);   /* #3737 */
        return dispatch_request(server, conn, req, res, conn->pending_from,
                                conn->pending_t_start, requests_served, max_requests);
    }

    /* When the first byte of this request's head was in hand, the start of
     * its deadline (#3737); 0 until then. */
    int64_t head_started_ms = 0;

#ifdef AETHER_HAS_NGHTTP2
    /* Prior-knowledge h2 detection (RFC 7540 §3.5). When the server
     * has h2 enabled, the very first request on a fresh connection
     * may be the h2 connection preface ("PRI * HTTP/2.0\r\n\r\nSM…")
     * rather than an HTTP/1.1 request line. Probe before attempting
     * the HTTP/1.1 parse; on match, hand the connection to the h2
     * driver and return 0 so the outer keep-alive loop stops. */
    if (server->h2_enabled && requests_served == 0 && !conn->is_h2) {
        /* Read until the bytes in hand either are the 24-byte preface or
         * differ from it. The existing read loop only reads when looking
         * for \r\n\r\n; pre-fetch a little here so the probe has bytes to
         * inspect. It read until it had 24 bytes whatever they were, so a
         * whole HTTP/1.0 request shorter than that ("GET / HTTP/1.0\r\n\r\n"
         * is 18) waited for bytes its client would never send, and was
         * answered 408. The first byte that differs settles it. */
        /* These bytes are the head's first, so its deadline runs from the
         * first of them (#3737): read one at a time, each inside the idle
         * timeout, they held the worker for 23 idle timeouts before the
         * head's clock started. */
        while (conn_buffered_is_h2_preface(conn) < 0) {
            if (conn->write_pos + 1 >= conn->buf_cap) break;
            int n = conn_recv_head(server, conn, conn->buf + conn->write_pos,
                                   conn->buf_cap - conn->write_pos - 1, &head_started_ms);
            if (n <= 0) {  /* EOF / timeout / error */
                if (n < 0 && conn->read_due_hit)
                    conn_send_request_timeout(conn, conn->buf + conn->read_pos,
                                              (size_t)(conn->write_pos - conn->read_pos));
                return 0;
            }
            conn->write_pos += n;
        }
        int probe = conn_buffered_is_h2_preface(conn);
        if (probe == 1) {
            /* Bytes already consumed by the preface stay in the
             * conn buffer; handle_h2_connection feeds them to
             * nghttp2 before reading more from the wire. The head's
             * deadline does not bound the connection's life. */
            conn_read_due_clear(conn);
            conn->is_h2 = 1;
            handle_h2_connection(server, conn, NULL);
            return 0;
        }
        /* probe == 0 → continue as HTTP/1.1; probe == -1 was an
         * insufficient-data state that we already retried via the
         * loop above, so it can't recur. */
    }
#endif


    /* Read until \r\n\r\n appears in the unconsumed portion. The
     * scan starts from read_pos so already-buffered pipelined bytes
     * count toward the header boundary. */
    char* hdr_end = NULL;
    while (1) {
        if (conn->write_pos > conn->read_pos) {
            /* NUL-terminate the unconsumed slice in place — we have
             * one byte of slack reserved at the end of the buffer. */
            conn->buf[conn->write_pos] = '\0';
            /* By length, not strstr: a NUL in the head stopped the search
             * there, and the worker waited out the idle timeout for an end
             * that had already arrived (#3254). The head check refuses it. */
            hdr_end = (char*)http_find_header_end(conn->buf + conn->read_pos,
                                                  (size_t)(conn->write_pos - conn->read_pos));
            if (hdr_end) break;
        }
        /* A head holds no more than the connection buffer's first size,
         * HTTP_CONN_BUF_CAP, less the NUL, answered 431 past it (#3252).
         * The bound was the buffer itself, which grows for a body of up to
         * that size and for bytes the proxy event loop hands over, so a head
         * refused on a fresh connection was accepted after one such body
         * (#3253). */
        if (conn->write_pos - conn->read_pos + 1 >= HTTP_CONN_BUF_CAP ||
            conn->write_pos + 1 >= conn->buf_cap) {
            conn_send_head_too_large(conn, conn->buf + conn->read_pos, (size_t)(conn->write_pos - conn->read_pos));
            return 0;
        }
        /* The whole head must arrive within head_timeout_ms of its first
         * byte (#3737). The per-recv timeout alone let a client that sends
         * a byte just inside it hold this worker for as long as it liked;
         * conn_recv_head reads under the deadline, through TLS too. */
        int n = conn_recv_head(server, conn, conn->buf + conn->write_pos,
                               conn->buf_cap - conn->write_pos - 1, &head_started_ms);
        if (n <= 0) {
            /* Nothing yet, and nothing of this request read so far: the
             * connection is idle rather than broken, and the caller can park
             * it instead of closing it (#1663). Anything mid-request stays a
             * close, because a half-read request cannot be resumed by a
             * different worker without carrying parse state with it. Not when
             * the head's deadline passed: over TLS a head can be on its way,
             * a record not yet whole, with nothing of it decrypted. */
            /* Nor once the head's clock started (head_started_ms): over TLS
             * that is part of a record taken, a request begun with nothing
             * of it decrypted, and a per-read timeout there is a request
             * stalled part-way, closed as one on a plain connection is. */
            if (n < 0 && conn->write_pos == conn->read_pos && conn_recv_timed_out() &&
                !conn->read_due_hit && head_started_ms == 0) {
                conn_read_due_clear(conn);
                return HTTP_REQUEST_IDLE;
            }
            /* The head's deadline passed during the wait: say so. */
            if (n < 0 && conn->read_due_hit)
                conn_send_request_timeout(conn, conn->buf + conn->read_pos,
                                          (size_t)(conn->write_pos - conn->read_pos));
            return 0;  /* EOF / error */
        }
        conn->write_pos += n;
    }
    /* The body's reads wait by the idle timeout again, under their own
     * budget (#3737). */
    conn_read_due_clear(conn);
    conn_body_budget_start(conn, &server->limits);

    int header_size = (int)(hdr_end - conn->buf) + 4 - conn->read_pos;
    int request_total = header_size;
    /* The same bound on a head found whole in a buffer larger than that,
     * which a read can fill in one go (#3253). */
    if (header_size >= HTTP_CONN_BUF_CAP) {
        conn_send_head_too_large(conn, conn->buf + conn->read_pos, (size_t)(conn->write_pos - conn->read_pos));
        return 0;
    }

    /* Resolve Content-Length and ensure the full body is buffered, once the
     * head has passed the checks the proxy event loop makes too (#3236). */
    const char* head_start = conn->buf + conn->read_pos;
    size_t head_have = (size_t)(conn->write_pos - conn->read_pos);
    int64_t content_length = 0;
    int te_chunked = 0;
    switch (http_request_head_check(head_start, hdr_end, &content_length, &te_chunked)) {
    case HTTP_HEAD_MALFORMED:    conn_send_bad_request_line(conn, head_start, head_have); return 0;
    case HTTP_HEAD_URI_TOO_LONG: conn_send_uri_too_long(conn, head_start, head_have); return 0;
    case HTTP_HEAD_TOO_LARGE:    conn_send_headers_too_large(conn, head_start, head_have); return 0;
    case HTTP_HEAD_BAD_FRAMING:  conn_send_bad_framing(conn, head_start, head_have); return 0;
    default: break;
    }
    /* #626 (upload half) — streaming-body decision. A body whose
     * declared Content-Length exceeds one connection buffer (16 KiB)
     * is NOT fully buffered: we parse the headers, then hand the
     * handler a streaming request whose `http_request_body_read` pulls
     * bounded windows off the socket. This keeps peak server RAM at
     * O(buf + chunk) per connection instead of O(Content-Length) — the
     * difference between N×M-bytes-live and N×window-live for N
     * concurrent M-byte uploads. Bodies that fit in the buffer take the
     * legacy fully-buffered path (no behavioural change, and nothing to
     * gain by streaming them). The threshold is the buffer cap so a
     * "small" body is exactly "fits without growing the buffer". */
    int stream_body = (content_length > HTTP_CONN_BUF_CAP);

    /* A chunked body declares its length as it goes, so read until the
     * terminal chunk is in the buffer and then decode in place. The decoded
     * payload is shorter than the framing that carried it, so it fits where
     * the chunks were, and the request is left looking exactly like one that
     * arrived with a Content-Length. */
    if (te_chunked) {
        size_t frame_len = 0;
        for (;;) {
            int have = conn->write_pos - conn->read_pos - header_size;
            if (have > 0) {
                int framed = http_chunked_frame(
                    conn->buf + conn->read_pos + header_size, (size_t)have, &frame_len);
                if (framed > 0) break;
                /* Not chunked framing: more bytes will not make it so. */
                if (framed < 0) {
                    conn_send_bad_framing(conn, conn->buf + conn->read_pos, (size_t)(conn->write_pos - conn->read_pos));
                    return 0;
                }
                /* A chunked body declares no length up front, so the only
                 * bound on it is the one this server imposes. Without one, a
                 * sender that never emits the terminal chunk grows this
                 * buffer for as long as it cares to keep writing. */
                if ((int64_t)have > server_chunked_body_cap(server)) {
                    conn_send_payload_too_large(conn, conn->buf + conn->read_pos, (size_t)(conn->write_pos - conn->read_pos));
                    return 0;
                }
            }
            if (conn_buf_ensure(conn, conn->write_pos + HTTP_CONN_BUF_CAP + 1) != 0)
                return 0;
            int space = conn->buf_cap - conn->write_pos - 1;
            if (space <= 0) return 0;
            int n = conn_recv_body(conn, conn->buf + conn->write_pos, space);
            if (n <= 0) {                      /* closed or timed out mid-body */
                /* Too slow for the body's budget (#3737): say so. */
                if (conn->body_timed_out)
                    conn_send_body_timeout(conn, conn->buf + conn->read_pos,
                                              (size_t)(conn->write_pos - conn->read_pos));
                return 0;
            }
            conn->write_pos += n;
            conn->buf[conn->write_pos] = '\0';
        }

        size_t decoded_len = 0;
        char* body_start = conn->buf + conn->read_pos + header_size;
        char* decoded = http_dechunk(body_start, frame_len, &decoded_len);
        if (!decoded) {
            conn_send_bad_framing(conn, conn->buf + conn->read_pos, (size_t)(conn->write_pos - conn->read_pos));
            return 0;
        }
        /* Anything past the terminal chunk is the next pipelined request, not
         * this body, and it has to survive the rewrite. The decoded payload is
         * never longer than the framing that carried it, so the tail moves
         * down and nothing overlaps what has not been copied out yet. */
        size_t tail_len = (size_t)(conn->write_pos - conn->read_pos - header_size)
                        - frame_len;
        if (tail_len > 0)
            memmove(body_start + decoded_len, body_start + frame_len, tail_len);
        memcpy(body_start, decoded, decoded_len);
        free(decoded);

        conn->write_pos = conn->read_pos + header_size
                        + (int)decoded_len + (int)tail_len;
        conn->buf[conn->write_pos] = '\0';
        content_length = (int64_t)decoded_len;
        request_total  = header_size + (int)decoded_len;
        stream_body    = 0;
    }

    if (!te_chunked && content_length > 0 && !stream_body) {
        int needed_total = header_size + (int)content_length;
        /* Make sure the buffer can hold (read_pos + needed_total)
         * bytes plus a NUL. */
        if (conn_buf_ensure(conn, conn->read_pos + needed_total + 1) != 0) {
            return 0;
        }
        while (conn->write_pos - conn->read_pos < needed_total) {
            int want = needed_total - (conn->write_pos - conn->read_pos);
            int avail = conn->buf_cap - conn->write_pos - 1;
            int chunk = want < avail ? want : avail;
            if (chunk <= 0) return 0;
            int n = conn_recv_body(conn, conn->buf + conn->write_pos, chunk);
            if (n <= 0) {
                /* Too slow for the body's budget (#3737): say so. */
                if (conn->body_timed_out)
                    conn_send_body_timeout(conn, conn->buf + conn->read_pos,
                                              (size_t)(conn->write_pos - conn->read_pos));
                return 0;
            }
            conn->write_pos += n;
        }
        request_total = needed_total;
    }
    /* When streaming, `request_total` stays at `header_size` — we parse
     * only the header block now; the body bytes (the slice already in
     * the buffer plus everything still on the socket) are left for the
     * body-read accessor and the post-handler drain to consume. */

    /* Carve out the request slice. The length-aware `_n` entry point
     * gets the exact byte count so its body-parse clamps `Content-
     * Length` against what's actually buffered (defends against a
     * lying or buggy client header). We still NUL-terminate the slice
     * before the call because the request-line / header scan inside
     * `_n` uses strstr — restore the saved byte afterward so the next
     * request's bytes (already buffered from a pipelined recv)
     * survive. */
    char* req_start = conn->buf + conn->read_pos;
    char saved = req_start[request_total];
    req_start[request_total] = '\0';
    HttpRequest* req = http_parse_request_n(req_start, (size_t)request_total);
    req_start[request_total] = saved;

    /* Advance past the parsed bytes regardless of parse outcome —
     * a malformed request shouldn't make the same bytes parse again
     * on the next iteration. When streaming we advance only past the
     * headers; `read_pos` then points at the first body byte, which the
     * accessor reads from and the drain skips past. */
    conn->read_pos += request_total;
    if (!req) {
        /* #2760: a request that does not parse is answered, then the
         * connection ends: where a next request would start is in doubt,
         * and a client that sent garbage was left holding the connection
         * open with no reply until its own timeout. */
        conn_send_bad_request_line(conn, req_start, (size_t)request_total);
        return 0;
    }

    /* Wire up the streaming-body state so http_request_body_read can
     * pull the rest off the socket. body_length carries the declared
     * total so length-aware callers (http.request_body_length) still
     * report the wire size; `body` is NULL (no buffered payload). */
    if (stream_body) {
        /* The parser only saw the header slice, so it left a 0-byte
         * placeholder in req->body (malloc'd empty buffer). Drop it:
         * a streaming request's contract is body == NULL until either
         * http_request_body materializes it or the chunked accessor
         * consumes the wire directly. Leaving the placeholder in place
         * would make the whole-body accessor return an empty buffer
         * while body_length claims the declared Content-Length — a
         * 1-byte allocation paired with a multi-MB length. */
        free(req->body);
        req->body            = NULL;
        req->stream_conn     = conn;
        req->stream_total    = content_length;
        req->stream_consumed = 0;
        req->body_length     = (size_t)content_length;
    }


    /* The most of the body http_request_body may buffer (#3740). */
    req->body_max = server->limits.max_body;

    /* The peer, the local address and the TLS state, from the connection. */
    http_request_copy_conn_meta(req, conn);

    // Create response
    HttpServerResponse* res = http_response_create();
    res->takeover_conn = conn;

    return dispatch_request(server, conn, req, res, server->middleware_chain,
                            t_start, requests_served, max_requests);
}

/* `req` through the server from middleware `from` on: the rest of the
 * chain, the upgrades, the route handler, the transformers and the hooks,
 * and the response sent. Owns `req` and `res`; returns as
 * handle_one_request does. handle_one_request starts at the chain's head. A
 * request the proxy event loop took through the middleware ahead of its
 * proxy mount, which the mount then passed on, starts after the mount
 * (http_server_adopt_request, #3214): what ran on the loop is not run
 * again, so a rate limiter does not count it twice. */
static int dispatch_request(HttpServer* server, HttpConn* conn,
                            HttpRequest* req, HttpServerResponse* res,
                            HttpMiddlewareNode* from, int64_t t_start,
                            int requests_served, int max_requests) {
    // Execute middleware chain
    HttpMiddlewareNode* middleware = from;
    int should_continue = 1;

    while (middleware && should_continue) {
        should_continue = middleware->middleware(req, res, middleware->user_data);
        middleware = middleware->next;
    }

    // If middleware blocked, send response and close.
    if (!should_continue) {
        if (res->takeover_taken) {
            http_request_free(req);
            http_server_response_free(res);
            return 0;
        }
        /* Same finish as the route-handler path: a middleware that answers
         * (static_files staging a sendfile FD, the reverse proxy returning an
         * upstream response) produces an ordinary response, and the
         * connection's fate is decided the same way. Transformers are the
         * route handler's (a proxied response is not gzipped here, as
         * nginx's gzip_proxied is off); the hooks observe it. */
        response_refuse_body(req, res);
        run_request_hooks(server, req, res, t_start);
        return finish_response(server, conn, req, res, requests_served, max_requests);
    }

    /* h2c (cleartext HTTP/2) upgrade dispatch (#260 Tier 2 — RFC 7540 §3.2).
     * If the client offered `Upgrade: h2c` AND included a valid
     * HTTP2-Settings header AND we have h2 enabled, send 101
     * Switching Protocols, drop into the h2 driver pre-loaded with
     * stream 1 (this very request), and return 0 so the outer
     * keep-alive loop closes the HTTP/1.1 path. The h2 driver owns
     * the connection from here. */
#ifdef AETHER_HAS_NGHTTP2
    if (server->h2_enabled && !conn->is_h2) {
        const char* up = http_get_header(req, "Upgrade");
        const char* h2settings = http_get_header(req, "HTTP2-Settings");
        /* HTTP2-Settings can be empty (zero settings entries) per
         * RFC 7540 §3.2.1; we just need the header to be present.
         * NULL means the client didn't send it at all → not a
         * valid h2c upgrade → fall through to HTTP/1.1. */
        if (up && strcasecmp(up, "h2c") == 0 && h2settings) {
            /* 101 reply must precede any h2 frames on the wire. */
            const char* reply =
                "HTTP/1.1 101 Switching Protocols\r\n"
                "Connection: Upgrade\r\n"
                "Upgrade: h2c\r\n"
                "\r\n";
            if (conn_send(conn, reply, (int)strlen(reply)) <= 0) {
                http_request_free(req);
                http_server_response_free(res);
                return 0;
            }
            /* Reconstruct the original request's header block in
             * `Name: value\r\n` form so the wrapper synthesises a
             * stream 1 that mirrors the HTTP/1.1 request. */
            size_t hbuf_cap = 1024;
            char* hbuf = malloc(hbuf_cap);
            size_t hbuf_len = 0;
            if (hbuf) {
                for (int i = 0; i < req->header_count; i++) {
                    const char* k = req->header_keys[i];
                    const char* v = req->header_values[i];
                    if (!k || !v) continue;
                    /* Skip the upgrade-only headers — they don't
                     * belong on an h2 stream. */
                    if (strcasecmp(k, "Connection") == 0 ||
                        strcasecmp(k, "Upgrade") == 0 ||
                        strcasecmp(k, "HTTP2-Settings") == 0) continue;
                    size_t klen = strlen(k);
                    size_t vlen = strlen(v);
                    size_t need = klen + vlen + 4;
                    if (hbuf_len + need + 1 > hbuf_cap) {
                        size_t nc = hbuf_cap;
                        while (nc < hbuf_len + need + 1) nc *= 2;
                        char* nb = realloc(hbuf, nc);
                        if (!nb) break;
                        hbuf = nb; hbuf_cap = nc;
                    }
                    memcpy(hbuf + hbuf_len, k, klen);  hbuf_len += klen;
                    memcpy(hbuf + hbuf_len, ": ", 2);  hbuf_len += 2;
                    memcpy(hbuf + hbuf_len, v, vlen);  hbuf_len += vlen;
                    memcpy(hbuf + hbuf_len, "\r\n", 2); hbuf_len += 2;
                }
                if (hbuf) hbuf[hbuf_len] = '\0';
            }

            AetherH2Session* preloaded = aether_h2_session_from_h2c_upgrade(
                server, conn,
                req->method ? req->method : "GET",
                req->path   ? req->path   : "/",
                hbuf ? hbuf : "",
                h2settings);
            free(hbuf);

            http_request_free(req);
            http_server_response_free(res);

            if (preloaded) {
                conn->is_h2 = 1;
                handle_h2_connection(server, conn, preloaded);
            }
            return 0;
        }
    }
#endif

    /* WebSocket dispatch (#260 Tier 2 / E2). Match before SSE +
     * normal routes; require the Upgrade: websocket header to
     * confirm the client actually wants to upgrade (otherwise the
     * same path could serve a regular GET). */
    {
        const char* upgrade_hdr = http_get_header(req, "Upgrade");
        if (upgrade_hdr && strcasecmp(upgrade_hdr, "websocket") == 0) {
            struct HttpWsRoute* wr = server->ws_routes;
            while (wr) {
                if (req->path && wr->path && strcmp(wr->path, req->path) == 0) {
                    const char* key = http_get_header(req, "Sec-WebSocket-Key");
                    if (!key || !*key) {
                        http_response_set_status(res, 400);
                        http_response_set_body(res, "Sec-WebSocket-Key header missing");
                        size_t resp_len = 0;
                        char* response_str = http_response_serialize_len(res, &resp_len);
                        if (response_str) {
                            conn_send(conn, response_str, (int)resp_len);
                            free(response_str);
                        }
                        http_request_free(req);
                        http_server_response_free(res);
                        return 0;
                    }
                    if (ws_send_handshake(conn, key) != 0) {
                        http_request_free(req);
                        http_server_response_free(res);
                        return 0;  /* close */
                    }
                    /* #3118: the idle timeout guards the wait for the next
                     * request; a WebSocket at rest between messages is the
                     * protocol working. Left on, a blocking ws_recv took
                     * the timeout for a close and dropped any client quiet
                     * that long. ws_recv_timeout bounds a wait of its own. */
                    conn_set_recv_timeout(conn, 0);
                    HttpWsConn ws_handle = {
                        .conn = conn, .closed = 0,
                        .msg_buf = NULL, .msg_cap = 0,
                        .msg_len = 0, .msg_opcode = 0,
                        .max_message = server->limits.ws_max_message,
                    };
                    wr->handler(req, &ws_handle, wr->user_data);
                    /* If the handler returned without closing,
                     * send a normal-closure frame. */
                    if (!ws_handle.closed) {
                        http_ws_close(&ws_handle, 1000, "");
                    }
                    /* Cap-aware (#343): msg_buf was grown via
                     * ws_msg_grow (caps_realloc); msg_cap is the exact
                     * tracked size. NULL when no message arrived. */
                    aether_caps_free(ws_handle.msg_buf, (size_t)ws_handle.msg_cap);
                    http_request_free(req);
                    http_server_response_free(res);
                    return 0;
                }
                wr = wr->next;
            }
        }
    }

    /* SSE dispatch (#260 Tier 2). SSE routes own the connection
     * lifetime — the handler emits events directly to the wire and
     * the response struct is not used. Match before normal routes
     * so an /events SSE route takes precedence. */
    {
        struct HttpSseRoute* sr = server->sse_routes;
        while (sr) {
            if (req->path && sr->path && strcmp(sr->path, req->path) == 0) {
                /* Emit the SSE response head directly to the wire
                 * — bypassing http_response_set_body / serialize
                 * because we don't have a Content-Length and the
                 * body is open-ended. */
                const char* head =
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: text/event-stream\r\n"
                    "Cache-Control: no-cache\r\n"
                    "Connection: close\r\n"
                    "\r\n";
                conn_send(conn, head, (int)strlen(head));

                HttpSseConn sse_handle = { .conn = conn, .closed = 0 };
                sr->handler(req, &sse_handle, sr->user_data);

                /* After the handler returns, flush whatever's
                 * pending in the response struct (it's empty —
                 * we never wrote to it) and tear down. SSE always
                 * forces close. */
                http_request_free(req);
                http_server_response_free(res);
                return 0;
            }
            sr = sr->next;
        }
    }

    HttpRoute* matched_route = http_resolve_route(server, req);

    // Execute route handler or return 404
    if (matched_route) {
        matched_route->handler(req, res, matched_route->user_data);
    } else {
        http_response_set_status(res, 404);
        http_response_set_body(res, "404 Not Found");
    }

    if (res->takeover_taken) {
        http_request_free(req);
        http_server_response_free(res);
        return 0;
    }

    /* A body http_request_body refused is answered 413 (#3740). */
    response_refuse_body(req, res);

    /* Run response-transformer chain (#260 Tier 1). Each transformer
     * may mutate the response — typical uses include gzip
     * compression and error-page substitution. They run in
     * registration order. */
    {
        struct HttpResponseTransformerNode* xform = server->response_transformer_chain;
        while (xform) {
            xform->xform(req, res, xform->user_data);
            xform = xform->next;
        }
    }

    /* Per-request observation hooks (#260 Tier 3). Fire after
     * transformers (so hooks see the final response state, e.g.
     * the gzip Content-Encoding) but before the wire send so the
     * latency measurement includes everything except network
     * write — the hooks are about server-side cost, not client-
     * perceived round trip. Hooks may not mutate; they observe. */
    run_request_hooks(server, req, res, t_start);

    /* #626: a handler that read part of a streamed body, or none of it,
     * leaves the rest on the socket; finish_response settles it for this
     * path and a middleware's answer alike (request_body_settle, #3255). */

    return finish_response(server, conn, req, res, requests_served, max_requests);
}

/* Public reusable helper. Owns the full per-connection lifecycle:
 * optional TLS handshake, request-parsing loop with keep-alive,
 * route dispatch, response emission, socket close. Used by both the
 * thread-pool worker path inside this file AND user actor step
 * functions registered via http_server_set_actor_handler — both
 * call here to get identical TLS / keep-alive / route-dispatch
 * behaviour. (#260 Tier 0 / Phase C3.)
 *
 * The inflight_connections counter (#260 Tier 3 graceful shutdown)
 * tracks active drains so http_server_shutdown_graceful can wait
 * for them to complete naturally before forcing close. */
/* Dispatch one fully-built request through the standard pipeline:
 * middleware → route lookup → handler → response transformers →
 * request hooks. Mutates `res` in place. Used both by the HTTP/1.1
 * loop in handle_one_request (which inlines this) and by the
 * HTTP/2 wrapper, which calls this function via extern from
 * std/http/server/h2/aether_h2.c so both protocols exercise the
 * same chain. (#260 Tier 2.) */
void http_server_dispatch_for_h2(HttpServer* server,
                                 HttpRequest* req,
                                 HttpServerResponse* res) {
    if (!server || !req || !res) return;
    /* The most of the body http_request_body may hand back (#3740). */
    req->body_max = server->limits.max_body;
    int64_t t_start = http_now_us();

    /* Middleware chain — same shape as the HTTP/1.1 path. */
    HttpMiddlewareNode* middleware = server->middleware_chain;
    int should_continue = 1;
    while (middleware && should_continue) {
        should_continue = middleware->middleware(req, res, middleware->user_data);
        middleware = middleware->next;
    }
    if (!should_continue) {
        /* middleware answered; res already populated, and observed as
         * every response is (#3213) */
        response_refuse_body(req, res);
        run_request_hooks(server, req, res, t_start);
        return;
    }

    HttpRoute* matched_route = http_resolve_route(server, req);
    if (matched_route) {
        matched_route->handler(req, res, matched_route->user_data);
    } else {
        http_response_set_status(res, 404);
        http_response_set_body(res, "404 Not Found");
    }

    response_refuse_body(req, res);

    /* Response transformer chain (gzip / error_pages / etc.). */
    {
        struct HttpResponseTransformerNode* xform = server->response_transformer_chain;
        while (xform) {
            xform->xform(req, res, xform->user_data);
            xform = xform->next;
        }
    }

    /* Per-request observation hooks (#260 Tier 3). */
    run_request_hooks(server, req, res, t_start);
}

#ifdef AETHER_HAS_NGHTTP2
#include "../http/server/h2/aether_h2.h"

/* Wire-write callback for the h2 wrapper. The opaque user_data is
 * the HttpConn so we route through the same TLS-or-plain conn_send
 * path the rest of the server uses. */
static int h2_wire_write_cb(void* userdata,
                            const uint8_t* buf, size_t len) {
    HttpConn* conn = (HttpConn*)userdata;
    int n = conn_send(conn, (const char*)buf, (int)len);
    return (n < 0) ? -1 : n;
}

/* Handle an h2 connection from start to finish. The connection has
 * already been TLS-handshaken, h2c-upgraded, OR shown the h2
 * connection preface ("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n", RFC 7540
 * §3.5) on a plain socket — caller is responsible for choosing the
 * right entry path. Returns when the session reports want_close or
 * the wire goes dead. */
static void handle_h2_connection(HttpServer* server, HttpConn* conn,
                                 AetherH2Session* preloaded) {
    AetherH2Session* sess = preloaded
        ? preloaded
        : aether_h2_session_new(server, conn);
    if (!sess) return;
    if (!preloaded) {
        aether_h2_session_send_initial_settings(sess);
    }

    /* If the HTTP/1.1 path already buffered bytes (e.g. the h2
     * connection preface that triggered us, or pipelined frames
     * after an h2c upgrade), feed them to nghttp2 first before
     * reading from the wire. */
    if (conn->buf && conn->write_pos > conn->read_pos) {
        size_t buffered = (size_t)(conn->write_pos - conn->read_pos);
        if (aether_h2_session_feed(sess,
                                   (const uint8_t*)(conn->buf + conn->read_pos),
                                   buffered) < 0) {
            aether_h2_session_free(sess);
            return;
        }
        conn->read_pos = conn->write_pos;  /* consumed */
    }

    /* Drain anything queued before reading (initial SETTINGS frame,
     * pre-loaded h2c stream-1 response). */
    if (aether_h2_session_drain(sess, h2_wire_write_cb) < 0) {
        aether_h2_session_free(sess);
        return;
    }

    uint8_t inbuf[16 * 1024];
    int goaway_sent = 0;
#if !defined(_WIN32)
    /* Only the POSIX poll() path below waits on it; on Windows it would be
     * an unused variable (an error under -Werror with nghttp2 enabled). */
    int wake_fd = aether_h2_session_wake_fd(sess);  /* -1 when no pool */
#endif
    /* The connection's clocks (#3738). It runs on a worker for its whole
     * life, so it must end: when no stream has been open for the idle
     * timeout (frames that open none, PINGs or SETTINGS, do not keep it),
     * when streams are open but nothing has moved for the idle timeout and
     * no handler is running, and h2_max_age_ms after it began, by a GOAWAY
     * that lets its streams finish within the idle timeout. Each stream's
     * request has its own deadline (aether_h2_session_expire). The loop
     * waited for the client with no bound, and on the dispatch pool's path
     * went round its one-second poll for ever.
     *
     * "Moved" is progress either way: bytes from the client, a handler
     * running or finishing (its response submitted), bytes written to the
     * client. Counted from the client's last bytes alone, a handler that ran
     * past the idle timeout had the connection closed under its response:
     * the first window of it went out, and the GOAWAY came before the
     * client's WINDOW_UPDATE could let the rest follow.
     *
     * A stop sends the GOAWAY, resets the streams whose requests have not
     * arrived whole (nothing of them was handled), and gives the rest the
     * idle timeout to finish, as an aged connection's streams get: a stream
     * the client kept trickling, PINGs and all, held the stop for as long
     * as the client liked. The loop sees a stop within its one-second poll:
     * an HTTP/2 connection is not in live_fds, which the stop shuts down to
     * wake the waits for a next request, since shutting it down would cut
     * off the streams it lets finish. */
    const HttpServerLimits* lim = &server->limits;
    int idle_ms = lim->idle_timeout_ms > 0 ? lim->idle_timeout_ms : HTTP_DEFAULT_IDLE_TIMEOUT_MS;
    int64_t started = aether_h2_now_ms();
    int64_t idle_since = started;   /* when the last stream closed; 0 while one is open */
    int64_t last_progress = started;   /* when the connection last moved (above) */
    int64_t close_by = 0;           /* past max age or stopped: the end, whatever is left */
    int stop_seen = 0;
    while (1) {
        /* Graceful shutdown bridge (#260 Tier 3 + h2). When
         * http_server_stop / http_server_shutdown_graceful flips
         * is_running to 0, we send GOAWAY (RFC 7540 §6.8) once so
         * the peer knows not to start new streams; in-flight
         * streams keep running until they finish naturally. After
         * the GOAWAY drains and all streams close, want_close
         * flips and we exit. The stop is `stopping`, not
         * `is_running`: a host that serves connections itself
         * (http_server_drain_connection) never starts the server, so
         * is_running was 0 from the first turn and every HTTP/2
         * connection it served got a GOAWAY before its first
         * request. */
        if (atomic_load(&server->stopping)) {
            if (!goaway_sent) {
                aether_h2_session_initiate_goaway(sess);
                goaway_sent = 1;
            }
            /* Every turn: a stream the client opened before it saw the
             * GOAWAY is refused as well. */
            aether_h2_session_refuse_incomplete(sess);
            if (!stop_seen) {
                int64_t by = aether_h2_now_ms() + idle_ms;
                if (!close_by || by < close_by) close_by = by;
                stop_seen = 1;
            }
        }

        /* Drain any worker-completed responses BEFORE the wire
         * drain so their frames go out in this same iteration. */
        aether_h2_session_drain_ready(sess);

        int rc = aether_h2_session_drain(sess, h2_wire_write_cb);
        if (rc < 0) break;
        if (rc == 1) break;  /* clean close */

        if (aether_h2_session_want_close(sess)) break;

        /* The deadlines (#3738): streams late with their requests are
         * reset, and the connection's own clocks are read. */
        int64_t now = aether_h2_now_ms();
        int64_t next = aether_h2_session_expire(sess, now);
        int busy = aether_h2_session_busy(sess);
        int64_t progress = aether_h2_session_last_progress(sess);
        if (progress > last_progress) last_progress = progress;
        int64_t idle_due = 0;
        if (busy == 0) {
            /* Idle since the last stream closed: one opened and answered
             * within a turn of this loop is never seen open here. */
            int64_t active = aether_h2_session_last_active(sess);
            if (idle_since == 0) idle_since = now;
            if (active > idle_since) idle_since = active;
            idle_due = idle_since + idle_ms;
        } else {
            idle_since = 0;
            /* A handler running is progress; once it is done the clock
             * runs from then. */
            if (busy == 2) last_progress = now;
            else idle_due = last_progress + idle_ms;
        }
        if (idle_due && now >= idle_due) {
            /* Idle past the timeout: say so with a GOAWAY, and close. */
            if (!goaway_sent) {
                aether_h2_session_initiate_goaway(sess);
                goaway_sent = 1;
            }
            break;   /* the final drain below sends it */
        }
        if (idle_due && (!next || idle_due < next)) next = idle_due;
        if (lim->h2_max_age_ms > 0 && !close_by) {
            int64_t age_due = started + lim->h2_max_age_ms;
            if (now >= age_due) {
                /* Old enough: no new streams, and the ones open get the
                 * idle timeout to finish. */
                if (!goaway_sent) {
                    aether_h2_session_initiate_goaway(sess);
                    goaway_sent = 1;
                }
                close_by = now + idle_ms;
                continue;   /* the drain at the top sends the GOAWAY */
            }
            if (!next || age_due < next) next = age_due;
        }
        if (close_by) {
            if (now >= close_by) break;
            if (!next || close_by < next) next = close_by;
        }

        /* Wait for the client, or for a worker's response, no later than
         * the next deadline, and no more than a second, so a stop is seen
         * (the GOAWAY above). What a TLS backend already holds is ready
         * without a wait. */
        int wait = 1000;
        if (next) {
            int64_t w = next - now;
            if (w < wait) wait = w > 0 ? (int)w : 0;
        }
        if (!conn_tls_buffered(conn)) {
#if !defined(_WIN32)
            struct pollfd pfds[2];
            nfds_t npfd = 1;
            pfds[0].fd = conn->fd; pfds[0].events = POLLIN; pfds[0].revents = 0;
            if (wake_fd >= 0) {
                /* A worker finishing mid-wait gets its response onto the
                 * wire without waiting for the client's next byte. */
                pfds[1].fd = wake_fd; pfds[1].events = POLLIN; pfds[1].revents = 0;
                npfd = 2;
            }
            int pr = poll(pfds, npfd, wait);
            if (pr < 0) { if (errno == EINTR) continue; break; }
            if (pr == 0) continue;   /* a deadline or the stop check: re-loop */
            /* drain_ready runs at the top of the next iteration (it also
             * drains the pipe). */
            if (npfd == 2 && (pfds[1].revents & POLLIN)) continue;
            if (!(pfds[0].revents & (POLLIN | POLLHUP | POLLERR))) continue;
#else
            int pr = conn_poll_fd(conn->fd, POLLIN, wait);
            if (pr < 0) break;
            if (pr == 0) continue;
#endif
        }

        /* One read, as a whole within the idle timeout, and no later than
         * the connection's end: a TLS record that arrives a byte at a time
         * is cut off (#3737). */
        int64_t read_due = conn_now_ms() + idle_ms;
        if (close_by) {
            int64_t end_in = close_by - aether_h2_now_ms();
            if (end_in < idle_ms) read_due = conn_now_ms() + (end_in > 0 ? end_in : 1);
        }
        conn_read_due_set(conn, read_due);
        int n = conn_recv(conn, inbuf, (int)sizeof(inbuf));
        conn_read_due_clear(conn);
        if (n <= 0) break;  /* EOF / timeout / error */
        if (aether_h2_session_feed(sess, inbuf, (size_t)n) < 0) break;
        /* After the feed: a handler it ran here (no dispatch pool) is
         * progress too. */
        last_progress = aether_h2_now_ms();
    }

    /* Final drain — any worker tasks still queued must complete or
     * be cancelled cleanly before the session goes away. drain_ready
     * is a no-op when no pool. */
    aether_h2_session_drain_ready(sess);

    /* Final drain so any GOAWAY / pending frames make it to the
     * peer before we tear down the session. */
    aether_h2_session_drain(sess, h2_wire_write_cb);
    aether_h2_session_free(sess);
}

/* Detect the HTTP/2 connection preface on a plain (non-TLS) socket
 * — RFC 7540 §3.5 says clients using prior-knowledge h2 send the
 * 24-byte magic "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n" before any
 * frames. We peek at the leading bytes already in the conn buffer;
 * if they match, the caller switches the connection to the h2
 * driver. Returns 1 on match, 0 on no match (could still be h2c
 * via Upgrade — see the HTTP/1.1 path), -1 on insufficient data. */
static int conn_buffered_is_h2_preface(HttpConn* conn) {
    static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const int  preface_len = 24;
    int avail = conn->write_pos - conn->read_pos;
    if (!conn->buf) return -1;
    if (avail < preface_len) {
        /* If the available prefix already mismatches, no point
         * waiting for more — bail to HTTP/1.1 immediately. */
        for (int i = 0; i < avail; i++) {
            if (conn->buf[conn->read_pos + i] != preface[i]) return 0;
        }
        return -1;
    }
    return memcmp(conn->buf + conn->read_pos, preface, (size_t)preface_len) == 0;
}
#endif  /* AETHER_HAS_NGHTTP2 */

/* Close a connection the parking lot still owns, and release it. The lot
 * holds connections by pointer and has no view of what is inside one. */
void http_conn_close_owned(HttpConn* conn) {
    if (!conn) return;
    conn_close(conn);
    free(conn);
}

/* How long a worker waits for a follow-up request before handing the
 * connection to the parking lot, and only while a spare worker exists to take
 * other work. A client already mid-burst lands its next request in
 * microseconds, so this is long enough to keep a warm connection on its
 * worker, and short enough that an idle one does not hold that worker. */
#define HTTP_PARK_GRACE_MS 2

static int64_t conn_now_ms(void) {
    struct timespec ts;
#if defined(CLOCK_MONOTONIC)
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
    return (int64_t)time(NULL) * 1000;
}

/* The receive timeout on `c`'s socket: `ms` milliseconds, 0 for none (a
 * recv then waits as long as the peer stays connected). */
static void conn_set_recv_timeout(HttpConn* c, int ms) {
    if (c->applied_recv_timeout_ms == ms) return;
    c->applied_recv_timeout_ms = ms;
#ifdef _WIN32
    DWORD rcv_timeout = (DWORD)ms;
    setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO,
               (const char*)&rcv_timeout, sizeof(rcv_timeout));
#else
    struct timeval rcv_tv = {
        .tv_sec  = ms / 1000,
        .tv_usec = (ms % 1000) * 1000
    };
    setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &rcv_tv, sizeof(rcv_tv));
#endif
}

/* Per-recv socket timeout, applied whenever a worker is about to block on
 * this connection. Also the idle guard against a slow-loris client. */
static void conn_apply_recv_timeout(HttpServer* server, HttpConn* c) {
    conn_set_recv_timeout(c, server->limits.idle_timeout_ms);
}

/* The send timeout, the same idle timeout: a send that makes no progress for
 * that long fails and the connection closes. Without one a client that
 * stopped reading blocked its worker in send() for as long as it kept the
 * connection open, one worker per such client (#3257). conn_send waits on it
 * itself on POSIX (conn_wait_io); SO_SNDTIMEO is the bound on Windows, and
 * for the pure-Aether TLS server's writes, which std.tcp waits on by it. */
static void conn_apply_send_timeout(HttpServer* server, HttpConn* c) {
    int ms = server->limits.idle_timeout_ms;
    if (c->applied_send_timeout_ms == ms) return;
    c->applied_send_timeout_ms = ms;
#ifdef _WIN32
    DWORD snd_timeout = (DWORD)ms;
    setsockopt(c->fd, SOL_SOCKET, SO_SNDTIMEO,
               (const char*)&snd_timeout, sizeof(snd_timeout));
#else
    struct timeval snd_tv = {
        .tv_sec  = ms / 1000,
        .tv_usec = (ms % 1000) * 1000
    };
    setsockopt(c->fd, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));
#endif
}

/* A connection its socket says is readable: will a read find a request?
 *
 * On a plain connection readable is bytes of one, or the peer's end. On a
 * TLS connection it can be records with no application data, a KeyUpdate
 * above all, which a read handles and then waits behind for the whole idle
 * timeout, holding a worker for nothing (#3405). So TLS asks the library
 * without waiting, as the wait for a request's first bytes does
 * (conn_tls_idle_probe): plaintext already decrypted, part of a record, or
 * the end or an error is a request to serve; only whole records with no
 * data leave the connection idle.
 * 1 when a read now has data, or an end or an error to report; 0 when the
 * connection should wait in the lot instead. Readable with nothing to read
 * is the peer's end, which a read must see. */
static int conn_readable_has_request(HttpConn* conn) {
    /* The same answer the wait for a request's first bytes gives
     * (conn_tls_idle_probe): only whole records with no data leave the
     * connection idle, and a record begun is a request begun. This check
     * called part of a record idle (OpenSSL's WANT_READ with the bytes
     * already taken, the pure server's -1), so a connection parked before
     * its client's first byte went back to the lot at every byte of a
     * head sent slowly, until its idle time ran out, and was closed with a
     * close_notify and no 408 (http_server_slow_clients on macOS, where the
     * first wait after the handshake can end before that byte). */
    if (conn->pure_tls || conn->ssl) {
        if (conn_tls_buffered(conn)) return 1;
        int has = conn_tls_idle_probe(conn) != 0;
        /* The probe leaves an OpenSSL socket non-blocking on POSIX for the
         * read it is followed by; here the connection may go back to the
         * lot instead, as blocking as it came. */
        if (conn->ssl) conn_sock_nonblocking(conn, 0);
        return has;
    }
    return 1;
}

/* Is the next request already here, or about to be?
 *
 * Bytes in the connection's own buffer (a pipelined request, or an over-read
 * past the last one) and plaintext OpenSSL is holding both count and cost
 * nothing to check. Beyond that the answer is worth a brief wait only while a
 * worker is free: a client mid-burst sends again in microseconds and handing
 * that connection to the poller would be pure cost, but with every worker
 * busy the same wait is time another connection spends queued.
 *
 * Measured at 3000 requests per cell on an 8-core box, 16 workers: waiting
 * unconditionally gives 8,450 rps at 200 clients, parking on the instant
 * gives 29,800 at 8 clients, and this gives 86,000 and 30,300. */
static int conn_next_request_imminent(HttpConn* conn) {
    if (conn->write_pos > conn->read_pos) return 1;
#ifdef AETHER_HAS_OPENSSL
    if (conn->ssl && SSL_pending((SSL*)conn->ssl) > 0) return 1;
#endif
    /* The pure server's own buffered plaintext and records, as SSL_pending
     * (#3384). */
    if (conn->pure_tls && pt_server_pending(conn->pure_tls) > 0) return 1;

#if !defined(_WIN32)
    /* Take the next request rather than asking whether one is there.
     *
     * A poll that answers yes is followed by a read of the same socket, so on
     * a connection in use the poll is a syscall that learns what the read
     * would have told us. Reading straight into the connection buffer
     * collapses the pair: handle_one_request finds the bytes already there
     * and does not read again.
     *
     * Profiling put two thirds of this balancer's time in syscall entry, and
     * one poll per response is among the few syscalls nginx does not make.
     *
     * MSG_DONTWAIT rather than switching the socket to non-blocking: the flag
     * is free, where fcntl would cost two more syscalls than the poll it
     * replaces. TLS keeps the poll — SSL_read against a socket the library
     * believes is blocking is a different contract, and a pure-TLS socket
     * carries records, which a plain recv would take as plaintext. */
    if (!conn->ssl && !conn->pure_tls && conn_buf_ensure(conn, HTTP_CONN_BUF_CAP) == 0) {
        int space = conn->buf_cap - conn->write_pos - 1;
        if (space > 0) {
            ssize_t n = recv(conn->fd, conn->buf + conn->write_pos,
                             (size_t)space, MSG_DONTWAIT);
            if (n > 0) { conn->write_pos += (int)n; return 1; }
            /* 0 is the peer closing; any error that is not "nothing yet" is a
             * connection that will not serve another request. Both mean do
             * not park it, which is what returning 0 does. */
            if (n == 0) return 0;
            if (errno != EAGAIN && errno != EWOULDBLOCK) return 0;
        }
    }
#endif

    int grace_ms = http_pool_has_spare_worker() ? HTTP_PARK_GRACE_MS : 0;
#if !defined(_WIN32)
    struct pollfd pfd = { .fd = conn->fd, .events = POLLIN, .revents = 0 };
    /* Readable is a request only if a read would find one (#3405). */
    if (poll(&pfd, 1, grace_ms) <= 0) return 0;
    return conn_readable_has_request(conn);
#else
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(conn->fd, &rfds);
    struct timeval tv = { .tv_sec = 0, .tv_usec = grace_ms * 1000 };
    if (select(conn->fd + 1, &rfds, NULL, NULL, &tv) <= 0) return 0;
    return conn_readable_has_request(conn);
#endif
}

/* Run requests on a connection the caller owns until it closes or parks.
 * Frees the connection unless the lot took it. */
static void conn_serve(HttpServer* server, HttpConn* conn) {
    atomic_fetch_add(&server->inflight_connections, 1);
    HttpParkLot* lot = (HttpParkLot*)server->park_lot;
    /* With a lot to park into, a worker waits only briefly for the next
     * request before handing the connection over; the lot then holds it for
     * the real idle timeout. Without one, the socket timeout IS the idle
     * timeout, which is what it has always been.
     *
     * The wait is a plain blocking recv either way: a poll before it would be
     * a syscall per request, and measured at 8 concurrent clients that cost
     * 9% against simply blocking. */
    conn_apply_recv_timeout(server, conn);
    conn_apply_send_timeout(server, conn);

#ifdef AETHER_HAS_NGHTTP2
    if (conn->is_h2) {
        handle_h2_connection(server, conn, NULL);
        conn_close(conn);
        free(conn);
        atomic_fetch_sub(&server->inflight_connections, 1);
        return;
    }
#endif

    int max_requests = server->keep_alive_max;
    /* A connection back from the lot keeps the idle time it began there
     * (0 for a new one, which is calloc'd): a wake that brings no request
     * must not earn it a whole new idle timeout, or a client that sends a
     * byte now and then keeps it open for as long as it likes. */
    int64_t idle_since_ms = conn->parked_since_ms;
    for (;;) {
        int rc = handle_one_request(server, conn, conn->requests_served, max_requests);
        if (rc == 0) break;

        if (rc == HTTP_REQUEST_IDLE) {
            /* No request arrived within the handoff window. Park it and free
             * the worker; the lot watches it for the rest of the idle
             * timeout. When there is no lot, or it declines (at capacity,
             * shutting down), keep waiting on this worker until the real idle
             * timeout, which is the pre-parking behaviour. */
            /* A stopping server keeps no idle connection (#2672): the lot
             * refuses it, and waiting here would hold up the stop. */
            if (!lot || atomic_load(&server->stopping)) break;
            int idle_ms = server->limits.idle_timeout_ms;
            if (idle_since_ms == 0) idle_since_ms = conn_now_ms();
            int64_t waited = conn_now_ms() - idle_since_ms;
            if (waited >= idle_ms) break;   /* silent past the deadline: close */
            conn->parked_since_ms = idle_since_ms;
            if (http_park_add(lot, conn, (int)(idle_ms - waited)) == 0) {
                atomic_fetch_sub(&server->inflight_connections, 1);
                return;
            }
            continue;   /* lot declined: wait again on this worker */
        }

        idle_since_ms = 0;
        conn->requests_served++;
        if (max_requests > 0 && conn->requests_served >= max_requests) break;

        /* How long this worker will wait for the next request before handing
         * the connection to the lot, decided per response from whether a
         * worker is actually free.
         *
         * With one to spare, waiting costs nobody anything and saves a
         * handoff, so wait the full window: the read below is then exactly
         * the blocking recv this server has always done, with no extra
         * syscall on the hot path. With every worker busy, that wait is time
         * another connection spends queued, so shrink it to almost nothing
         * and let the poller hold this one instead.
         *
         * Measured at 3000 requests per cell on an 8-core box: waiting
         * unconditionally gives 89,000 rps at 8 clients but 8,450 at 200;
         * parking on the instant gives 29,800 at 8 and 30,300 at 200. The
         * window is only re-applied when it changes, so a steady connection
         * pays one setsockopt, not one per request. */
        /* Park unless the next request is already here. The check waits a
         * couple of milliseconds when a worker is free, because a client
         * mid-burst is the case keep-alive exists for and a handoff there is
         * pure cost; it waits not at all when every worker is busy, because
         * then the wait is time another connection spends queued. */
        if (lot && !atomic_load(&server->stopping) && !conn_next_request_imminent(conn)) {
            int idle_ms = server->limits.idle_timeout_ms;
            conn->parked_since_ms = conn_now_ms();
            if (http_park_add(lot, conn, idle_ms) == 0) {
                atomic_fetch_sub(&server->inflight_connections, 1);
                return;
            }
        }
    }

    conn_close(conn);
    free(conn);
    atomic_fetch_sub(&server->inflight_connections, 1);
}

/* The parking lot woke this connection: it has data, so put it back on a
 * worker. Runs on the poller thread, so it must not serve the request here. */
void http_server_resume_connection(HttpServer* server, HttpConn* conn) {
    if (!server || !conn) return;
    /* Woken by bytes with no request in them (a TLS KeyUpdate): back to the
     * lot for what is left of its idle time, not on to a read that would
     * wait the whole of it on this worker (#3405); past that time, closed,
     * as a silent connection is. */
    HttpParkLot* lot = (HttpParkLot*)server->park_lot;
    if (lot && (conn->pure_tls || conn->ssl) && !atomic_load(&server->stopping) &&
        !conn_readable_has_request(conn)) {
        int idle_ms = server->limits.idle_timeout_ms;
        int64_t left = (int64_t)idle_ms - (conn_now_ms() - conn->parked_since_ms);
        if (left <= 0) {
            conn_close(conn);
            free(conn);
            return;
        }
        if (http_park_add(lot, conn, (int)left) == 0) return;
    }
    conn_serve(server, conn);
}

/* Take a connection the event driver decided it does not own, along with the
 * bytes it already read from it.
 *
 * The driver handles proxied plain HTTP. A request the proxy passes on, a
 * health endpoint, an admin route, anything another middleware answers, has
 * to reach the general path instead, and it has to reach it with the bytes
 * that have already left the socket. That is the same handoff the parking lot
 * performs, so it uses the same connection shape.
 *
 * Returns 0 when this took ownership of the descriptor.
 */
int http_server_adopt_connection(HttpServer* server, int client_fd,
                                 const char* prebuffered, int prebuffered_len) {
    return http_server_adopt_tls_connection(server, client_fd, NULL,
                                            prebuffered, prebuffered_len);
}

static HttpConn* adopt_conn_new(int client_fd, void* ssl,
                                const char* prebuffered, int prebuffered_len);
static int64_t server_next_conn_id(HttpServer* server);

/* A connection the proxy event loop gives up goes to a pool worker, as an
 * accepted one does (#3230). conn_serve runs the route handler, every
 * middleware after the proxy mount and the wait for the next request; on the
 * loop's driver thread, where the hand-back used to call it, all of that held
 * up every other connection the driver had until it returned. The pool is
 * sized for this (http_pool_worker_count keeps two workers when the loop
 * runs). Like the accept path, the submit waits while the pool's queue is
 * full, which is the backpressure that bounds it; without a pool (none could
 * be started) the connection is served here, as the accept path would. */
static void adopt_conn_serve(HttpServer* server, HttpConn* conn) {
#if AETHER_HAS_THREADS
    if (server->conn_pool) {
        http_pool_submit_conn((HttpConnectionPool*)server->conn_pool, conn);
        return;
    }
#endif
    conn_serve(server, conn);
}

int http_server_adopt_tls_connection(HttpServer* server, int client_fd, void* ssl,
                                     const char* prebuffered, int prebuffered_len) {
    if (!server || client_fd < 0) return -1;
    HttpConn* conn = adopt_conn_new(client_fd, ssl, prebuffered, prebuffered_len);
    if (!conn) return -1;
    /* Counted against its address again, not refused: the event loop
     * admitted it and gave its count back as it handed it over (#3750). */
    conn->ip_server = server;
    http_server_ip_acquire(server, client_fd, &conn->ip, 0);
    conn->conn_id = server_next_conn_id(server);
    adopt_conn_serve(server, conn);
    return 0;
}

/* The proxy event loop ran the middleware ahead of the first proxy mount on
 * this request, and the mount did not take it (#3214). Running the chain
 * again from the bytes would count the request twice in a rate limiter and
 * undo nothing a middleware did to it; the worker path goes on from the
 * middleware after the mount instead, with the request as it stands. */
int http_server_adopt_request(HttpServer* server, int client_fd, void* ssl,
                              HttpRequest* req, HttpServerResponse* res,
                              int64_t t_start_us, int requests_served, int at_proxy,
                              const char* prebuffered, int prebuffered_len) {
    if (!server || client_fd < 0 || (!req) != (!res)) return -1;
    HttpMiddlewareNode* proxy = server_proxy_node(server);
    HttpConn* conn = adopt_conn_new(client_fd, ssl, prebuffered, prebuffered_len);
    if (!conn) return -1;
    /* Counted against its address again, not refused: the event loop
     * admitted it and gave its count back as it handed it over (#3750). */
    conn->ip_server = server;
    http_server_ip_acquire(server, client_fd, &conn->ip, 0);
    conn->conn_id = server_next_conn_id(server);
    /* The responses already sent on the connection count against the
     * server's keep_alive_max wherever the next one is served (#3229). */
    conn->requests_served = requests_served;
    if (req) {
        conn->pending_req = req;
        conn->pending_res = res;
        /* From the mount itself when the loop could not send the request
         * (an https upstream, #3231), else after it. */
        conn->pending_from = proxy ? (at_proxy ? proxy : proxy->next) : NULL;
        conn->pending_t_start = t_start_us;
    }
    adopt_conn_serve(server, conn);
    return 0;
}

/* A connection given to the worker path by the proxy event loop, with the
 * bytes the loop read past what it served. */
static HttpConn* adopt_conn_new(int client_fd, void* ssl,
                                const char* prebuffered, int prebuffered_len) {
    HttpConn* conn = (HttpConn*)calloc(1, sizeof(HttpConn));
    if (!conn) return NULL;
    conn->fd = client_fd;
    conn->applied_recv_timeout_ms = -1;

    if (prebuffered && prebuffered_len > 0) {
        if (conn_buf_ensure(conn, prebuffered_len + 1) != 0) {
            free(conn);
            return NULL;
        }
        memcpy(conn->buf, prebuffered, (size_t)prebuffered_len);
        conn->write_pos = prebuffered_len;
        conn->buf[conn->write_pos] = '\0';
    }

    /* The descriptor was non-blocking for the driver; the worker path reads it
     * with timeouts and expects it not to be. */
#ifndef _WIN32
    int flags = fcntl(client_fd, F_GETFL, 0);
    if (flags >= 0) fcntl(client_fd, F_SETFL, flags & ~O_NONBLOCK);
#endif

#ifdef AETHER_HAS_OPENSSL
    /* The session comes across with the socket. The handshake is already done
     * and the socket carries ciphertext, so a worker given the descriptor
     * without the session would read bytes it cannot make sense of. */
    conn->ssl = (SSL*)ssl;
#else
    (void)ssl;
#endif
    return conn;
}

void http_server_drain_connection(HttpServer* server, int client_fd) {
    if (!server || client_fd < 0) return;

    /* A stopping server serves no connection it had not started on: closed
     * unserved, before anything below can block. The TLS handshake reads
     * from the client (up to its timeout) and came before conn_serve's
     * first check of the stop, so a worker stepped after the stop (a
     * connection's worker queued behind a stop called on its own core,
     * #3688, or a pool worker that takes a queued connection) shook hands
     * with a slow client after the stop had returned. A plain connection
     * ended the same way, at its first read (conn_recv_request_start).
     * Sequentially consistent, as that read: an actor worker counted as
     * active after the run's last check of actor_active reads the stop
     * here. */
    if (atomic_load(&server->stopping)) {
        close(client_fd);
        return;
    }

    /* A plain-HTTP connection to a server whose work is proxying goes to the
     * event driver, which runs many connections on one thread rather than
     * giving this one a thread of its own (#1758). Anything the driver does
     * not cover, TLS especially, keeps the worker path: the check is what the
     * connection needs, not a switch someone sets.
     *
     * A refusal costs nothing, because the connection has not been touched
     * yet and the worker path is still right below. */
    /* A server changed since the loop started may have a middleware ahead
     * of the proxy now, or a hook, that is not loop-safe (#3214). */
    if (!server->h2_enabled) {
        /* Under evloop_lock: the server's thread clears the pointer there
         * before it stops and frees the loop, so the loop is alive for as
         * long as this holds it. */
        pthread_mutex_lock(&server->evloop_lock);
        int taken = server->evloop && http_server_evloop_serves(server) &&
                    http_evloop_submit((HttpEvLoop*)server->evloop, client_fd) == 0;
        pthread_mutex_unlock(&server->evloop_lock);
        if (taken) return;
    }

    /* Heap-allocated because a parked connection outlives the worker that
     * parked it: the read buffer (with any bytes already pulled past the last
     * request), the TLS session and the request count all have to survive the
     * handoff (#1663). */
    HttpConn* conn = (HttpConn*)calloc(1, sizeof(HttpConn));
    if (!conn) { close(client_fd); return; }
    conn->fd = client_fd;
    conn->ssl = NULL;
    conn->is_h2 = 0;
    conn->buf = NULL;
    conn->buf_cap = 0;
    conn->read_pos = 0;
    conn->write_pos = 0;
    conn->requests_served = 0;
    /* calloc would leave this 0, which is a legitimate timeout meaning "block
     * indefinitely"; the guard must see "nothing applied yet" instead. */
    conn->applied_recv_timeout_ms = -1;

    /* One address past its limit of connections (#3750): 503 and closed,
     * or over TLS, where a plaintext answer means nothing, closed. Before
     * the handshake, which is what such a client would cost. */
    conn->ip_server = server;
    if (http_server_ip_acquire(server, client_fd, &conn->ip, 1) != 0) {
        if (!server->tls_enabled) {
            static const char full[] =
                "HTTP/1.1 503 Service Unavailable\r\nContent-Type: text/plain\r\n"
                "Content-Length: 21\r\nRetry-After: 1\r\nConnection: close\r\n\r\n"
                "too many connections\n";
            conn_apply_send_timeout(server, conn);
            conn_send(conn, full, (int)sizeof(full) - 1);
            /* Its request, if it sent one yet, is read and dropped so the
             * answer is not reset away, for no longer than the event loop's
             * refusal lingers: this client can open the next at once. */
            conn->linger_on_close = 1;
            conn->linger_max_ms = HTTP_LINGER_FULL_MS;
        }
        conn_close(conn);
        free(conn);
        return;
    }
    conn->conn_id = server_next_conn_id(server);

    if (server->tls_enabled) {
        /* The handshake is bounded as a request is (#3703): the receive and
         * send timeouts conn_serve puts on the socket, the keep-alive idle
         * timeout (30 s unless set), go on before it, so each of the
         * handshake's reads and writes gives up after that long without
         * progress and the connection closes, as a stalled request head
         * does. Before, the socket had no timeout until conn_serve, and a
         * client that sent a few bytes of a ClientHello and stopped held
         * this worker (a pool thread, or an actor-mode worker's core) for
         * as long as it kept the connection open. Both backends read and
         * write this socket, OpenSSL's SSL_accept and the pure-Aether
         * server's std.tcp. conn_serve applies the same values after, which
         * it finds applied already. The event driver bounds its own
         * handshake (ev_arm_idle). */
        conn_apply_recv_timeout(server, conn);
        conn_apply_send_timeout(server, conn);

        /* What this connection is accepted with, a reference taken under
         * the lock a re-load swaps it under, and given back once the
         * handshake is done (#3371). */
        pthread_mutex_lock(&server->tls_lock);
        int pure = server->is_pure_tls;
        PtCreds* creds = pure ? pt_creds_ref((PtCreds*)server->pure_creds) : NULL;
#ifdef AETHER_HAS_OPENSSL
        SSL_CTX* ctx = NULL;
        if (!pure && server->tls_ctx && SSL_CTX_up_ref((SSL_CTX*)server->tls_ctx) == 1)
            ctx = (SSL_CTX*)server->tls_ctx;
#endif
        pthread_mutex_unlock(&server->tls_lock);
        /* The whole handshake within tls_handshake_timeout_ms of now (#3737):
         * the idle timeout above bounds one read only. */
        int hs_ms = server->limits.tls_handshake_timeout_ms;
        if (pure) {
            void* pure_conn = pt_server_accept_due(conn->fd, creds ? creds->creds : NULL, hs_ms,
                                                   conn->applied_recv_timeout_ms > 0
                                                   ? conn->applied_recv_timeout_ms : 0);
            pt_creds_unref(creds);
            if (!pure_conn) {
                /* pt_server_accept consumes the fd on failure too. */
                http_server_ip_release(server, &conn->ip);
                free(conn);
                return;
            }
            conn->pure_tls = pure_conn;
        }
#ifdef AETHER_HAS_OPENSSL
        else if (ctx) {
            /* SSL_new holds a reference of its own from here. */
            int rc = conn_tls_accept(conn, ctx, hs_ms > 0 ? conn_now_ms() + hs_ms : 0);
            SSL_CTX_free(ctx);
            if (rc != 0) {
                close(client_fd);
                http_server_ip_release(server, &conn->ip);
                free(conn);
                return;
            }
        }
#endif
    }
    conn_serve(server, conn);
}

#if AETHER_HAS_THREADS
/* The parking lot woke a connection: put it back on a worker rather than
 * serving it on the poller thread, which must stay free for the other parked
 * connections. Threaded only, as its caller and the pool are (#3121). */
static void http_park_resume(HttpServer* server, HttpConn* conn) {
    http_pool_submit_conn((HttpConnectionPool*)server->conn_pool, conn);
}
#endif

static void handle_client_connection(HttpServer* server, int client_fd) {
    /* Thread-pool path — defers to the public drain helper so the
     * keep-alive / TLS / route-dispatch logic lives in one place. */
    http_server_drain_connection(server, client_fd);
}

/* How long the accept loops stop watching the listener after accept()
 * found the process, or the system, out of descriptors or memory. */
#define HTTP_ACCEPT_PAUSE_MS 100

/* Did the last accept() fail for want of a descriptor or of memory? The
 * connection stays in the listener's queue and the listener stays
 * readable, so a loop that went straight back to poll and accept spun a
 * core until a descriptor freed, which a client holding many connections
 * open decides. The loops stop watching the listener for
 * HTTP_ACCEPT_PAUSE_MS instead, as nginx disables its accept events: the
 * queued connection is served once a descriptor frees, which is the usual
 * end of it as idle connections time out. The reserve descriptor trick
 * (close a spare, accept, close the connection, reopen the spare) turns
 * that into refused connections for clients that would have been served a
 * moment later, costs a descriptor per listener, and has no counterpart on
 * Windows; the connection bounds (limits.loop_max_connections,
 * park_max_connections) keep exhaustion from being the steady state. */
static int accept_out_of_descriptors(void) {
#if defined(_WIN32)
    int e = WSAGetLastError();
    return e == WSAEMFILE || e == WSAENOBUFS;
#else
    return errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM;
#endif
}


// ---------------------------------------------------------------------------
// Accept thread context (one per core in multi-accept mode)
// ---------------------------------------------------------------------------
#if !defined(_WIN32)
typedef struct {
    HttpServer* server;
    int listen_fd;          // This thread's SO_REUSEPORT listen socket
    AetherIoPoller* poller; // This thread's I/O poller
    int thread_index;       // Which core's workers to prefer
} AcceptThreadCtx;

// Create a SO_REUSEPORT listen socket bound to the same port
static int create_reuseport_socket(const char* host, int port, int backlog) {
    struct sockaddr_storage addr;
    socklen_t addr_len = 0;
    if (aether_addr_bind(host, port, &addr, &addr_len) != 0) return -1;

    int fd = aether_addr_listen_socket(&addr);
    if (fd < 0) return -1;

#ifdef AETHER_REUSEPORT_LB
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, AETHER_REUSEPORT_LB, &opt, sizeof(opt));
#endif

    if (bind(fd, (struct sockaddr*)&addr, addr_len) < 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, backlog) < 0) {
        close(fd);
        return -1;
    }

    // Non-blocking for epoll
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    return fd;
}

/* Give back multi-accept's listeners, pollers and arrays: the first
 * `pollers` pollers were initialised, and every listener that is not -1 is
 * open. Listener 0 may be the socket server_bind made; it is this mode's
 * once the mode starts. */
static void multi_accept_release(HttpServer* server, int n, int pollers) {
    for (int i = 0; i < pollers; i++) aether_io_poller_destroy(&server->accept_pollers[i]);
    for (int i = 0; server->accept_listen_fds && i < n; i++) {
        if (server->accept_listen_fds[i] >= 0) close(server->accept_listen_fds[i]);
    }
    free(server->accept_listen_fds);
    free(server->accept_pollers);
    free(server->accept_threads);
    server->accept_listen_fds = NULL;
    server->accept_pollers = NULL;
    server->accept_threads = NULL;
    server->accept_thread_count = 0;
}

// A worker spawned for one connection (#2509). It runs the server's step,
// which runs the step the server was given on the connection message and
// then releases the worker: the connection is finished when that step
// returns. http_server_drain_connection(), which the step calls, runs the
// keep-alive loop to its end and closes the socket on an error or when the
// peer goes, or hands the connection over to the parking lot or the event
// driver, which own it from then on. Either way the worker has no more to do.
typedef struct {
    AETHER_ACTOR_BASE_FIELDS
    HttpServer* server;  // written before the connection message is sent
} HttpConnWorker;

static void server_unref(HttpServer* server);

static void http_conn_worker_step(void* self) {
    HttpConnWorker* worker = (HttpConnWorker*)self;
    HttpServer* server = worker->server;
    int had_message = atomic_load_explicit(&worker->mailbox.count, memory_order_acquire) > 0;
    /* Active while it serves the connection, which the run waits for
     * (actor_active). Sequentially consistent with the run's check, which
     * comes after the stop set `stopping`: a worker that becomes active after
     * the run found none sees the stop as the drain begins and closes the
     * connection without serving it. And one of the server's own threads
     * meanwhile, as a pool worker is: a stop from its handler does not wait
     * for the run, which waits for this worker. */
    if (had_message) {
        atomic_fetch_add(&server->actor_active, 1);
        http_server_thread_enter(server);
    }
    server->step_fn(self);
    // The only message a worker gets is its connection; once a step has taken
    // it, the worker is done. scheduler_release_actor() is safe to call from
    // the worker's own step: the free waits until the scheduler is done with
    // the actor.
    void (*release)(void*) = server->release_fn;
    int done = had_message &&
        atomic_load_explicit(&worker->mailbox.count, memory_order_acquire) == 0;
    if (had_message) {
        http_server_thread_leave(server);
        atomic_fetch_sub_explicit(&server->actor_active, 1, memory_order_release);
    }
    /* The worker's last use of the server: its reference, the last one when
     * the program has freed the server already, which is then freed here. */
    if (done) server_unref(server);
    if (done && release) release(self);
}

// Dispatch a data-ready fd to a worker actor
static inline void dispatch_to_worker(HttpServer* server, int fd) {
    // The worker serves the connection with blocking reads bounded by the
    // socket receive timeout (conn_serve), as the thread pool does. The fd
    // arrives non-blocking when it went through the poller, and on BSD and
    // macOS an accepted socket inherits the listener's O_NONBLOCK: every
    // wait for the next keep-alive request then failed at once with EAGAIN,
    // read as an idle timeout, and the connection closed after one response.
    int fd_flags = fcntl(fd, F_GETFL, 0);
    if (fd_flags >= 0 && (fd_flags & O_NONBLOCK)) {
        fcntl(fd, F_SETFL, fd_flags & ~O_NONBLOCK);
    }
    void* worker = server->spawn_fn(-1, http_conn_worker_step, sizeof(HttpConnWorker));
    if (worker) {
        // A worker spawned for this connection runs http_conn_worker_step,
        // which releases it. One that spawn_fn hands out from a pool of its
        // own (the benchmarks do) keeps the step it was made with and stays
        // the pool's: nothing is written into it and it is not released.
        if (((ActorBase*)worker)->step == http_conn_worker_step) {
            ((HttpConnWorker*)worker)->server = server;
            /* A reference to the server until the worker is done with it
             * (the end of the step that takes this message): the server is
             * not freed under it (actor_refs). Relaxed: the run holds the
             * owner's reference while it dispatches (a free waits for the
             * run), so the count cannot reach 0 meanwhile. */
            atomic_fetch_add_explicit(&server->actor_refs, 1, memory_order_relaxed);
        }
        HttpConnectionMessage conn_msg;
        conn_msg.type = MSG_HTTP_CONNECTION;
        conn_msg.client_fd = fd;
        server->send_fn(worker, &conn_msg, sizeof(conn_msg));
    } else {
        const char* err = "HTTP/1.1 503 Service Unavailable\r\n"
                          "Content-Length: 19\r\n\r\nService Unavailable";
        send(fd, err, strlen(err), MSG_NOSIGNAL);
        close(fd);
    }
}

/* At the end of an actor-mode run, once its accept loops are over: wait for
 * the workers serving a connection now to finish it, as the thread pool's
 * run joins its workers, so a stop returns with no handler of the run still
 * going. A stop has shut down the connections waiting for a request
 * (live_fds), so a worker in a read returns at once and one in a handler
 * finishes that request. These run on cores that are stepping: the worker is
 * in its step. A worker whose connection message has not been stepped yet is
 * not waited for (#3688): only its own core steps it, and that core can be
 * the one blocked in this run's stop (a stop called from an actor, a
 * one-core scheduler), or gone (a scheduler shut down first). When stepped
 * it sees the stop and closes its connection; its reference keeps the server
 * whole until then (actor_refs, server_unref). Sequentially consistent, with
 * the worker's increment, and acquire, paired with its release. */
static void actor_workers_wait(HttpServer* server) {
    /* The loops ended on the stop's `is_running = 0`, a plain store just
     * before its `stopping`; see the stop first, so a worker that is not
     * counted below reads it. */
    while (!atomic_load(&server->stopping)) usleep(50);
    int sleep_us = 100;
    while (atomic_load(&server->actor_active) > 0) {
        usleep((useconds_t)sleep_us);
        if (sleep_us < 10000) sleep_us *= 2;
    }
}

/* The connections an accept loop took before their first bytes, which wait
 * in its poller until those arrive, marked by descriptor. A poller cannot
 * list what it holds, and the ones still waiting when the server stopped
 * were left open with no owner: a descriptor lost per connection, and a
 * client that never saw the server go. Only the loop's own thread uses it. */
typedef struct {
    unsigned char* fds;
    int cap;
} AcceptWaiting;

static int accept_waiting_mark(AcceptWaiting* w, int fd) {
    if (fd >= w->cap) {
        int cap = w->cap ? w->cap : 64;
        while (cap <= fd) cap *= 2;
        unsigned char* grown = realloc(w->fds, (size_t)cap);
        if (!grown) return -1;
        memset(grown + w->cap, 0, (size_t)(cap - w->cap));
        w->fds = grown;
        w->cap = cap;
    }
    w->fds[fd] = 1;
    return 0;
}

static void accept_waiting_clear(AcceptWaiting* w, int fd) {
    if (fd >= 0 && fd < w->cap) w->fds[fd] = 0;
}

/* Closes the connections still waiting, and frees the marks. */
static void accept_waiting_close(AcceptWaiting* w) {
    for (int fd = 0; fd < w->cap; fd++) {
        if (w->fds[fd]) close(fd);
    }
    free(w->fds);
    w->fds = NULL;
    w->cap = 0;
}

// Per-core accept + I/O poller loop with optimistic recv
// Strategy: try MSG_PEEK on accept() — if data is already there (common for
// short-lived HTTP), dispatch immediately without touching the poller (saves syscalls).
// Only register with the poller if the client hasn't sent data yet.
static void accept_poller_loop(HttpServer* server, int listen_fd, AetherIoPoller* poller) {
    AetherIoEvent events[256];
    AcceptWaiting waiting = { NULL, 0 };

    /* While accept() is out of descriptors the listener is not re-armed
     * until this time (accept_out_of_descriptors); 0 when it is armed. */
    int64_t listen_paused_until = 0;

    while (server->is_running) {
        if (listen_paused_until && conn_now_ms() >= listen_paused_until) {
            listen_paused_until = 0;
            aether_io_poller_add(poller, listen_fd, NULL, AETHER_IO_READ);
        }
        int n = aether_io_poller_poll(poller, events, 256, 100);

        for (int i = 0; i < n; i++) {
            int fd = events[i].fd;

            if (fd == listen_fd) {
                // Accept all pending connections, then re-register the
                // listen fd (one-shot semantics auto-removed it), unless
                // accept() ran out of descriptors: then it waits out a
                // pause first rather than firing again at once.
                int out_of_fds = 0;
                while (1) {
                    struct sockaddr_storage client_addr;
                    socklen_t client_len = sizeof(client_addr);
                    int client_fd = accept(listen_fd,
                        (struct sockaddr*)&client_addr, &client_len);
                    if (client_fd < 0) {
                        out_of_fds = accept_out_of_descriptors();
                        break;
                    }

                    // Optimistic path: check if data already arrived (very common
                    // for HTTP — request follows TCP handshake immediately).
                    // This skips syscalls per connection.
                    char peek;
                    int peeked = recv(client_fd, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
                    if (peeked > 0) {
                        // Data ready — dispatch directly, no poller needed
                        dispatch_to_worker(server, client_fd);
                        continue;
                    }

                    // Slow path: no data yet, register with poller
                    int cflags = fcntl(client_fd, F_GETFL, 0);
                    if (cflags >= 0) fcntl(client_fd, F_SETFL, cflags | O_NONBLOCK);

                    if (accept_waiting_mark(&waiting, client_fd) != 0 ||
                        aether_io_poller_add(poller, client_fd, NULL, AETHER_IO_READ) != 0) {
                        accept_waiting_clear(&waiting, client_fd);
                        close(client_fd);
                    }
                }
                if (out_of_fds)
                    listen_paused_until = conn_now_ms() + HTTP_ACCEPT_PAUSE_MS;
                else
                    aether_io_poller_add(poller, listen_fd, NULL, AETHER_IO_READ);
            } else {
                // Data ready (from poller, one-shot already removed) — dispatch
                accept_waiting_clear(&waiting, fd);
                dispatch_to_worker(server, fd);
            }
        }
    }

    accept_waiting_close(&waiting);
}

static void* accept_thread_fn(void* arg) {
    AcceptThreadCtx* ctx = (AcceptThreadCtx*)arg;
    accept_poller_loop(ctx->server, ctx->listen_fd, ctx->poller);
    free(ctx);
    return NULL;
}
#endif

static int http_server_run(HttpServer* server);
static int http_server_serve(HttpServer* server);

/* The thread is one of the server's own for the run (see server_tids). A
 * thread that could not say so would have a stop on it wait for itself, so
 * running out of memory here is fatal rather than quietly skipped. */
void http_server_thread_enter(HttpServer* server) {
    pthread_mutex_lock(&server->run_lock);
    if (server->server_tid_count == server->server_tid_cap) {
        int cap = server->server_tid_cap ? server->server_tid_cap * 2 : 16;
        aether_tid_t* grown = realloc(server->server_tids, (size_t)cap * sizeof(aether_tid_t));
        if (!grown) {
            aether_fatal_flush();   /* the program's lines first (#3435, aether_fatal.h) */
            fprintf(stderr, "aether: out of memory recording an HTTP server thread\n");  /* silent-ok: last line before abort */
            abort();
        }
        server->server_tids = grown;
        server->server_tid_cap = cap;
    }
    server->server_tids[server->server_tid_count++] = aether_tid_self();
    pthread_mutex_unlock(&server->run_lock);
}

void http_server_thread_leave(HttpServer* server) {
    aether_tid_t self = aether_tid_self();
    pthread_mutex_lock(&server->run_lock);
    for (int i = 0; i < server->server_tid_count; i++) {
        if (aether_tid_equal(server->server_tids[i], self)) {
            server->server_tids[i] = server->server_tids[--server->server_tid_count];
            break;
        }
    }
    pthread_mutex_unlock(&server->run_lock);
}

/* Whether the calling thread is one of the server's own; run_lock held. */
static int server_thread_is_own_locked(HttpServer* server) {
    aether_tid_t self = aether_tid_self();
    for (int i = 0; i < server->server_tid_count; i++) {
        if (aether_tid_equal(server->server_tids[i], self)) return 1;
    }
    return 0;
}

/* Begin a run, from either start: refused while one is on, so a second start
 * cannot run a server twice over the same socket, pool and lists. */
static int server_run_begin(HttpServer* server) {
    pthread_mutex_lock(&server->run_lock);
    if (server->serving) {
        pthread_mutex_unlock(&server->run_lock);
        return server_fail(server, "the server is already running");
    }
    /* The run's own copy of the host, made here, on the starting thread,
     * before any thread of the run exists, and under run_lock, where the
     * program's thread changes server->host (http_server_set_host, a bind).
     * What the run binds and what its monitor reports is this copy, which
     * nothing changes while it runs: server->host may be set again while
     * the run is on, for the next start. */
    char* run_host = strdup(server->host ? server->host : "0.0.0.0");
    if (!run_host) {
        pthread_mutex_unlock(&server->run_lock);
        return server_fail(server, "out of memory for the host");
    }
    server->run_host = run_host;
    server->serving = 1;
    server->error[0] = '\0';
    server->is_running = 1;
#ifdef _WIN32
    /* All readers of the previous run have joined. */
    if (server->wake_fds[1] >= 0) {
        char drain[16];
        while (recv((SOCKET)server->wake_fds[1], drain, sizeof drain, 0) > 0) { }
    }
#endif
    atomic_store(&server->stopping, 0);
    pthread_mutex_unlock(&server->run_lock);
    return 0;
}

/* The run is over: a stop waiting for it may return, and the server may be
 * freed from here on, so the calling thread touches it no more after this. */
static void server_run_end(HttpServer* server) {
    pthread_mutex_lock(&server->run_lock);
    server->serving = 0;
    free(server->run_host);
    server->run_host = NULL;
    pthread_cond_broadcast(&server->run_done);
    pthread_mutex_unlock(&server->run_lock);
}

int http_server_start_raw(HttpServer* server) {
    if (!server) return -1;
    if (server_run_begin(server) < 0) return -1;
    return http_server_run(server);
}

/* The server's body, on the thread that runs it, with the run already begun
 * by whoever started it: http_server_start_raw on the calling thread, or
 * http_server_start_background_raw before it spawns the thread. Never here,
 * on the server's own thread: a stop issued between the spawn and this
 * thread's first line was then overwritten by its `is_running = 1`, the loop
 * ran forever, and http_server_stop, which waits for the run (#2672), hung.
 * A stop that came first has set stopping, and wins. */
static int http_server_run(HttpServer* server) {
    int rc = 0;
    http_server_thread_enter(server);
    if (!atomic_load(&server->stopping)) {
        rc = http_server_serve(server);
        monitor_stopped(server);
    }
    http_server_thread_leave(server);
    /* A stop came: the listening socket is the run's to close now that no
     * loop of it polls the socket any more (see http_server_stop). A run that
     * ended without one (a failed start) leaves it as the bind left it. */
    if (atomic_load(&server->stopping)) server_close_listener(server);
    server_run_end(server);
    return rc;
}

/* http_server_run's body: everything but the stopped report, which follows
 * whichever way this returns once the server has reported listening. */
static int http_server_serve(HttpServer* server) {

#if !defined(_WIN32)
    /* A peer that goes away between a server deciding to answer and the answer
     * reaching the wire raises SIGPIPE on the write, and the default
     * disposition for SIGPIPE is to kill the process. That is not a rare race:
     * it is a client pressing stop, a load balancer timing out, or a
     * benchmark closing connections, and over TLS it killed this server at
     * eight concurrent connections.
     *
     * A server has to ignore it and read the EPIPE from the write instead,
     * which every one of them does. Set here, where a process becomes a
     * server, rather than at load time, so linking the library into something
     * that is not one does not change its signal handling. */
    signal(SIGPIPE, SIG_IGN);
#endif

#if !defined(_WIN32)
    int use_actor_mode = (server->spawn_fn && server->send_fn && server->step_fn);
    if (use_actor_mode && server->multi_accept) {
        // Multi-accept mode (opt-in): one accept thread per core with SO_REUSEPORT.
        // Best for very high connection rates where accept() is the bottleneck.
        int n_threads = aether_cpu_available();
        if (n_threads > 16) n_threads = 16;
        if (n_threads < 1) n_threads = 1;

        server->accept_listen_fds = calloc(n_threads, sizeof(int));
        server->accept_pollers = calloc(n_threads, sizeof(AetherIoPoller));
        server->accept_threads = calloc(n_threads, sizeof(pthread_t));
        if (!server->accept_listen_fds || !server->accept_pollers || !server->accept_threads) {
            multi_accept_release(server, 0, 0);
            return server_fail(server, "out of memory for the accept threads");
        }

        for (int i = 0; i < n_threads; i++) {
            server->accept_listen_fds[i] = -1;
        }

        /* Listener 0 fixes the one port every listener binds (#3194).
         *
         * A socket the program bound first (server_bind, the usual way to
         * learn a port 0's number before starting) is listener 0 as it is,
         * and server->port is already its port. Closing it would reset any
         * connection waiting in its backlog. It gets SO_REUSEPORT now, which
         * lets the others bind beside it; Linux puts it in their group when
         * the first of them listens. It used to be left open and unpolled,
         * and every listener's bind failed on its port.
         *
         * Without one, listener 0 is opened here, and a port 0 is resolved
         * from it once: each listener used to bind port 0 and get a port of
         * its own, and http_server_port reported none of them. */
        char where[300];
        char why[128];
        /* Taken under live_lock, as a stop takes it to close it: one of the
         * two has it. A stop that came as the server started closed it
         * between this read and the clear, and the release closed it a
         * second time. */
        pthread_mutex_lock(&server->live_lock);
        int bound_fd = server->socket_fd;
        server->socket_fd = -1;
        pthread_mutex_unlock(&server->live_lock);
        if (bound_fd >= 0) {
#ifdef AETHER_REUSEPORT_LB
            /* Where the kernel does not spread connections,
             * http_server_set_multi_accept_raw refuses, so this mode never
             * starts there, but the file still builds. */
            int opt = 1;
            if (setsockopt(bound_fd, SOL_SOCKET, AETHER_REUSEPORT_LB, &opt, sizeof opt) != 0) {
                server_fail(server, "cannot set SO_REUSEPORT on the socket bound to %s: %s",
                            aether_addr_authority(where, sizeof where, server->run_host, server->port),
                            socket_error_text(why, sizeof why));
                multi_accept_release(server, n_threads, 0);
                server_set_listener(server, bound_fd);   /* still the server's, as server_bind left it */
                return -1;
            }
#endif
            int fl = fcntl(bound_fd, F_GETFL, 0);
            if (fl >= 0) fcntl(bound_fd, F_SETFL, fl | O_NONBLOCK);
            server->accept_listen_fds[0] = bound_fd;   /* closed with the rest */
        } else {
            server->accept_listen_fds[0] = create_reuseport_socket(
                server->run_host, server->port, server->max_connections);
            if (server->accept_listen_fds[0] >= 0 && server->port == 0) {
                struct sockaddr_storage bound;
                socklen_t blen = sizeof bound;
                if (getsockname(server->accept_listen_fds[0], (struct sockaddr*)&bound, &blen) == 0)
                    server->port = aether_addr_port(&bound);
            }
        }

        for (int i = 0; i < n_threads; i++) {
            if (i > 0) {
                server->accept_listen_fds[i] = create_reuseport_socket(
                    server->run_host, server->port, server->max_connections);
            }
            if (server->accept_listen_fds[i] < 0) {
                server_fail(server, "cannot open SO_REUSEPORT listener %d on %s: %s", i,
                            aether_addr_authority(where, sizeof where, server->run_host, server->port),
                            socket_error_text(why, sizeof why));
                multi_accept_release(server, n_threads, i);
                return -1;
            }

            if (aether_io_poller_init(&server->accept_pollers[i]) < 0) {
                server_fail(server, "cannot start the I/O poller for accept thread %d", i);
                multi_accept_release(server, n_threads, i);
                return -1;
            }

            aether_io_poller_add(&server->accept_pollers[i],
                                 server->accept_listen_fds[i], NULL, AETHER_IO_READ);
        }

        server->accept_thread_count = n_threads;

        monitor_listening(server);

        for (int i = 1; i < n_threads; i++) {
            AcceptThreadCtx* ctx = malloc(sizeof(AcceptThreadCtx));
            if (!ctx) {
                // The join loop below assumes exactly n_threads accept threads;
                // continuing with a NULL ctx would write through NULL here and
                // leave a never-created thread to join. Fail loudly instead.
                aether_fatal_flush();   /* the program's lines first (#3435, aether_fatal.h) */
                fprintf(stderr, "aether: failed to allocate accept-thread context\n");  /* silent-ok: last line before abort */
                abort();
            }
            ctx->server = server;
            ctx->listen_fd = server->accept_listen_fds[i];
            ctx->poller = &server->accept_pollers[i];
            ctx->thread_index = i;
            pthread_create(&server->accept_threads[i], NULL, accept_thread_fn, ctx);
        }

        accept_poller_loop(server, server->accept_listen_fds[0],
                           &server->accept_pollers[0]);

        for (int i = 1; i < n_threads; i++) {
            pthread_join(server->accept_threads[i], NULL);
        }

        multi_accept_release(server, n_threads, n_threads);

        actor_workers_wait(server);

    } else if (use_actor_mode) {
        // Single-accept with I/O poller (default): one accept thread waits for data
        // before dispatching to worker actors. Best for most workloads.
        // Skip the bind if the caller already bound synchronously (e.g.
        // an embedding host that bound with port 0 and read the resolved
        // port back via http_server_port before starting the background
        // accept loop) — re-binding an open socket would fail.
        if (server->socket_fd < 0 &&
            http_server_bind_raw(server, server->run_host, server->port) < 0) {
            return -1;
        }

        if (aether_io_poller_init(&server->accept_poller) < 0)
            return server_fail(server, "cannot start the I/O poller");

        aether_io_poller_add(&server->accept_poller, server->socket_fd, NULL, AETHER_IO_READ);

        int flags = fcntl(server->socket_fd, F_GETFL, 0);
        if (flags >= 0) fcntl(server->socket_fd, F_SETFL, flags | O_NONBLOCK);

        monitor_listening(server);

        accept_poller_loop(server, server->socket_fd, &server->accept_poller);

        aether_io_poller_destroy(&server->accept_poller);

        actor_workers_wait(server);

    } else
#endif
    {
        // Skip the bind if already bound synchronously (see the
        // use_actor_mode branch above for the embedding rationale).
        if (server->socket_fd < 0 &&
            http_server_bind_raw(server, server->run_host, server->port) < 0) {
            return -1;
        }

        monitor_listening(server);

#if AETHER_HAS_THREADS
        /* The proxy driver, when this server proxies and its connections are
         * plain HTTP. One driver per core is the shape that removes the cost:
         * more threads than cores would put the sleeping back, and fewer would
         * leave cores idle. It returns NULL when there is no proxy mounted or
         * the platform has no poller, and then nothing below changes.
         *
         * Started before the pool, not after, so the pool can be sized knowing
         * whether proxied connections will ever reach it. It reads only the
         * mounted proxy options at this point and nothing the pool owns. */
        if (!server->h2_enabled) {
            int cores = aether_cpu_available();
            if (cores > 8) cores = 8;
            HttpEvLoop* loop = http_evloop_start(server, cores);
            pthread_mutex_lock(&server->evloop_lock);
            server->evloop = loop;
            pthread_mutex_unlock(&server->evloop_lock);
        }

        HttpConnectionPool* pool = http_pool_create(server);
        server->conn_pool = pool;
        /* The lot resubmits woken connections into the same pool. Capacity is
         * descriptors, not threads, which is the whole point: a few thousand
         * idle keep-alive clients cost a table slot each. Bounded by
         * limits.park_max_connections (#3750); at it the lot closes the
         * connection idle longest. */
        if (pool) {
            int park_max = server->limits.park_max_connections > 0
                ? server->limits.park_max_connections : http_server_default_connection_bound(1);
            server->park_lot = http_park_create(server, http_park_resume, park_max);
        }
#endif

        // Fallback: poll + thread pool (non-Linux or no actor handler)
        /* While accept() is out of descriptors, the listener is not watched
         * until this time (accept_out_of_descriptors); 0 when it is. */
        int64_t listen_paused_until = 0;
        while (server->is_running) {
            int64_t pause_left = listen_paused_until ? listen_paused_until - conn_now_ms() : 0;
            if (pause_left <= 0) listen_paused_until = 0;
#if !defined(_WIN32)
            /* The wake pipe beside the socket: a stop writes to it, which
             * wakes this poll() everywhere (shutting the socket down wakes it
             * on Linux only). A byte left by an earlier stop is drained and
             * the loop re-reads is_running. */
            struct pollfd pfd[2] = {
                { .fd = server->socket_fd, .events = POLLIN },
                { .fd = server->wake_fds[0], .events = POLLIN },
            };
            if (listen_paused_until) {
                /* The wake pipe alone, for what is left of the pause. */
                int woke = poll(&pfd[1], server->wake_fds[0] >= 0 ? 1 : 0, (int)pause_left);
                if (woke > 0 && (pfd[1].revents & POLLIN)) {
                    char drain[64];
                    while (read(server->wake_fds[0], drain, sizeof(drain)) > 0) { }
                }
                continue;
            }
            int ready = poll(pfd, server->wake_fds[0] >= 0 ? 2 : 1, 1000);
            if (ready <= 0) continue;
            if (server->wake_fds[0] >= 0 && (pfd[1].revents & POLLIN)) {
                char drain[64];
                while (read(server->wake_fds[0], drain, sizeof(drain)) > 0) { }
            }
            if (!(pfd[0].revents & (POLLIN | POLLERR | POLLHUP))) continue;
#else
            /* Windows, the same: the listening socket and the wake socket
             * (http_wake_socket_open) in one WSAPoll. A stop sends a byte to
             * the wake socket and leaves the listening socket open; it used
             * to close it to end an accept() blocked on it, and the loop's
             * next accept() could then take a socket another thread opened
             * under the same number. The run closes it once this loop is
             * over (http_server_run). */
            WSAPOLLFD pfd[2] = {
                { .fd = (SOCKET)server->socket_fd, .events = POLLRDNORM },
                { .fd = (SOCKET)server->wake_fds[0], .events = POLLRDNORM },
            };
            if (listen_paused_until) {
                /* The wake socket alone, for what is left of the pause. */
                if (server->wake_fds[0] < 0) { Sleep((DWORD)pause_left); continue; }
                if (WSAPoll(&pfd[1], 1, (int)pause_left) > 0 && (pfd[1].revents & POLLRDNORM)) {
                    char drain[64];
                    while (recv((SOCKET)server->wake_fds[0], drain, (int)sizeof drain, 0) > 0) { }
                }
                continue;
            }
            int ready = WSAPoll(pfd, server->wake_fds[0] >= 0 ? 2 : 1, 1000);
            if (ready <= 0) continue;
            if (server->wake_fds[0] >= 0 && (pfd[1].revents & POLLRDNORM)) {
                char drain[64];
                while (recv((SOCKET)server->wake_fds[0], drain, (int)sizeof drain, 0) > 0) { }
            }
            if (!(pfd[0].revents & (POLLRDNORM | POLLERR | POLLHUP))) continue;
#endif

            struct sockaddr_storage client_addr;
            socklen_t client_len = sizeof(client_addr);
            int client_fd = accept(server->socket_fd, (struct sockaddr*)&client_addr, &client_len);
            if (client_fd < 0) {
                if (!server->is_running) break;
                if (accept_out_of_descriptors())
                    listen_paused_until = conn_now_ms() + HTTP_ACCEPT_PAUSE_MS;
                continue;
            }

#if AETHER_HAS_THREADS
            /* Pool creation can fail only when no worker thread could be
             * started; handling inline then is slower but still correct. */
            if (pool) {
                http_pool_submit(pool, client_fd);
            } else {
                handle_client_connection(server, client_fd);
            }
#else
            handle_client_connection(server, client_fd);
#endif
        }

#if AETHER_HAS_THREADS
        /* The driver holds connections of its own, so it stops before the
         * lot: its threads are what close them. */
        {
            /* Out of reach first, under the lock its readers take (the
             * accessors, the pool's workers), then stopped and freed. */
            pthread_mutex_lock(&server->evloop_lock);
            HttpEvLoop* loop = (HttpEvLoop*)server->evloop;
            server->evloop = NULL;
            pthread_mutex_unlock(&server->evloop_lock);
            if (loop) http_evloop_stop(loop);
        }
        /* Close the lot before the pool: it resubmits into the pool, and a
         * connection woken into a destroyed pool would be closed twice. Free
         * it after: the pool's workers hold it, and one finishing a request
         * may still be handing it a connection, which a closed lot refuses
         * and a freed one is a use after free (#2672). */
        http_park_close((HttpParkLot*)server->park_lot);
        http_pool_destroy(pool);
        server->conn_pool = NULL;
        http_park_destroy((HttpParkLot*)server->park_lot);
        server->park_lot = NULL;
#endif
    }

    return 0;
}

#if AETHER_HAS_THREADS
/* Join the background thread of a run that is over, if one is left: taken
 * under run_lock, so of two callers one joins it, and joined outside it,
 * since the thread ends its run under it. */
static void server_join_background(HttpServer* server) {
    pthread_mutex_lock(&server->run_lock);
    int joinable = server->background_joinable;
    pthread_t thread = server->background_thread;
    server->background_joinable = 0;
    pthread_mutex_unlock(&server->run_lock);
    if (joinable) pthread_join(thread, NULL);
}
#endif

static void* http_server_background_main(void* arg) {
    HttpServer* server = (HttpServer*)arg;
#if !defined(_WIN32)
    /* Embedded/background server: block async signals on this thread and
     * every thread it spawns (the accept thread + pool workers inherit
     * this mask). The host application — not the server's worker threads
     * — should receive process-directed signals (SIGINT/SIGTERM, and
     * notably SIGURG, which Go-style supervisors use for preemption). A
     * library server intercepting them is a footgun, especially when
     * left running in the background under a sandboxed harness
     * (std-http-server-background-sigurg-poisons-harness.md). The
     * synchronous fault signals (SEGV/FPE/BUS/ABRT/TRAP) are deliberately
     * NOT blocked — blocking a signal raised by the thread itself is
     * undefined, and the opt-in crash handler must still see them. */
    sigset_t block;
    sigfillset(&block);
    sigdelset(&block, SIGSEGV);
    sigdelset(&block, SIGFPE);
    sigdelset(&block, SIGBUS);
    sigdelset(&block, SIGABRT);
    sigdelset(&block, SIGTRAP);
    sigdelset(&block, SIGILL);
    pthread_sigmask(SIG_BLOCK, &block, NULL);
#endif
    http_server_run(server);
    return NULL;
}

int http_server_start_background_raw(HttpServer* server) {
    if (!server) return -1;
#if !AETHER_HAS_THREADS
    /* A background server is a thread by definition, and a threadless build
     * has none to give it. A call-site guard, as in aether_proxy_health.c:
     * aether_thread.h leaves pthread_create unstubbed because reaching it
     * there is a logic error. Without the guard a threadless Windows build
     * did not compile, having no declaration of pthread_create at all. */
    (void)http_server_background_main;
    return -1;
#else
    /* Running from here, not from the thread's first line: a stop issued as
     * soon as this returns must find a running server to stop, and nothing
     * the thread does later may undo it (see http_server_run). */
    if (server_run_begin(server) < 0) return -1;
    /* A thread left from an earlier run whose stop came from one of its own
     * threads (a handler), which could not join it; that run is over. */
    server_join_background(server);
    /* Embedded mode, set before the thread starts: no interactive banner. */
    server->background = 1;
    pthread_mutex_lock(&server->run_lock);
    int created = pthread_create(&server->background_thread, NULL,
                                 http_server_background_main, server) == 0;
    server->background_joinable = created;   /* joined by http_server_stop */
    pthread_mutex_unlock(&server->run_lock);
    if (!created) {
        server->background = 0;
        server->is_running = 0;
        server_run_end(server);
        return server_fail(server, "cannot start the server thread");
    }
    return 0;
#endif
}

void http_server_stop(HttpServer* server) {
    if (!server) return;

    server->is_running = 0;
    atomic_store(&server->stopping, 1);

#if !defined(_WIN32) && !defined(__wasi__)
    /* Wake the poll loop now rather than at its next one-second timeout. */
    if (server->wake_fds[1] >= 0) {
        char b = 1;
        ssize_t w = write(server->wake_fds[1], &b, 1);
        (void)w;   /* full pipe: a wake is already pending */
    }
#elif defined(_WIN32)
    /* Wake the WSAPoll loop the same way, through its wake socket. */
    if (server->wake_fds[0] >= 0) {
        char b = 1;
        send((SOCKET)server->wake_fds[0], &b, 1, 0);   /* a full buffer: a wake is pending */
    }
    if (server->wake_fds[1] >= 0) {
        char b = 1;
        send((SOCKET)server->wake_fds[1], &b, 1, 0);
    }
#endif

    /* The accept pollers of actor dispatch mode, and multi-accept's listeners
     * and arrays, are the server thread's: it opens them, and it gives them
     * back once every accept loop has seen is_running cleared, which each
     * does within its 100 ms poll. A stop used to destroy and close them
     * here while those loops still ran, and the server thread then did it
     * again: on macOS a closed kqueue wakes its waiter at once, so the
     * server thread freed the arrays this loop was walking, and each
     * listener and poller was closed twice (the second close could take a
     * descriptor something else had opened since); with the poll() backend
     * a waiting loop's poller was freed under it. */

    /* Winsock stays up: http_server_init starts it once for the process,
     * and a client, another server or the background thread still use it.
     * A WSACleanup here ran under the server's own threads, which were still
     * returning from accept or closing a connection.
     *
     * The listening socket, taken under live_lock (multi-accept takes it
     * there to make it a listener, and a bind publishes it there). While a
     * run is on, its accept loop polls and accepts on it, on the server's
     * thread: the stop leaves it open, and the run closes it once its loop
     * is over (http_server_run). The wake above ends the loop: the wake
     * pipe on POSIX, the wake socket on Windows; on POSIX the stop also
     * shuts the socket down, which wakes a poll() on it at once on Linux.
     * Closed here under a running loop, as it was (on Windows always, to
     * end an accept() blocked on it), its number could go to a socket or
     * file another thread opened next, and the loop's next poll() or
     * accept() used that one. With no run on, the stop closes it. The run
     * closes it under live_lock before it ends under run_lock, so a stop
     * that finds the run on finds the socket open or already taken, never
     * closed under its shutdown. */
    pthread_mutex_lock(&server->run_lock);
    int running = server->serving;
    if (running) {
        pthread_mutex_lock(&server->live_lock);
#ifndef _WIN32
        if (server->socket_fd >= 0) shutdown(server->socket_fd, SHUT_RDWR);
#endif
        pthread_mutex_unlock(&server->live_lock);
    }
    pthread_mutex_unlock(&server->run_lock);
    if (!running) server_close_listener(server);

    /* Wake every worker waiting for a client's next request: that read
     * waits up to the idle timeout, and the pool (and the join below) would
     * wait with it. A worker in the middle of a request is not listed and
     * finishes it. */
    pthread_mutex_lock(&server->live_lock);
    for (int i = 0; i < server->live_count; i++) {
#ifdef _WIN32
        shutdown(server->live_fds[i], SD_BOTH);
#else
        shutdown(server->live_fds[i], SHUT_RDWR);
#endif
    }
    pthread_mutex_unlock(&server->live_lock);

    /* Wait for the run to be over, whichever start began it and on whatever
     * thread: the closed socket and the wake pipe end its accept loop, and
     * the loop joins its workers, which finish the request each is in, before
     * it returns. Not on one of the run's own threads (a handler, the
     * monitor), which the run waits for in turn: there the stop only
     * signals, and the run ends once this call has returned. */
    pthread_mutex_lock(&server->run_lock);
    int own = server_thread_is_own_locked(server);
    if (!own) {
        while (server->serving) pthread_cond_wait(&server->run_done, &server->run_lock);
    }
    pthread_mutex_unlock(&server->run_lock);

#if AETHER_HAS_THREADS
    /* A background run's thread, once its run is over: it does nothing
     * after ending it, so this is quick. */
    if (!own) server_join_background(server);
#endif
}

static void server_unref(HttpServer* server);

void http_server_free(HttpServer* server) {
    if (!server) return;

    http_server_stop(server);
    /* Still running only when this is one of the run's own threads, where
     * the stop could not wait: the run is still using the server. */
    pthread_mutex_lock(&server->run_lock);
    int running = server->serving;
    pthread_mutex_unlock(&server->run_lock);
    if (running) {
        aether_fatal_flush();   /* the program's lines first (#3435, aether_fatal.h) */
        fprintf(stderr, "aether: http_server_free called on one of the server's own threads "  /* silent-ok: last line before abort */
                        "(a handler or its monitor) while it runs; stop it there and free it "
                        "from the thread that started it\n");
        abort();
    }
    /* The owner's reference: the server is freed now, or, in actor dispatch
     * mode with a worker still queued, by that worker once it is done
     * (actor_refs, #3688). */
    server_unref(server);
}

static void server_destroy(HttpServer* server);

static void server_unref(HttpServer* server) {
    if (atomic_fetch_sub_explicit(&server->actor_refs, 1, memory_order_acq_rel) == 1) {
        server_destroy(server);
    }
}

/* Frees the server and everything it owns, once no one holds it: the stop
 * is done and every worker actor is finished with it. */
static void server_destroy(HttpServer* server) {
    http_server_monitor_null_raw(server);   /* gives back the closures' environments */


    tls_text_wipe_free(server->tls_cert_pem);
    tls_text_wipe_free(server->tls_key_pem);
    pt_creds_unref((PtCreds*)server->pure_creds);
    server->pure_creds = NULL;
    free(server->host);
    
    // Free routes
    HttpRoute* route = server->routes;
    while (route) {
        HttpRoute* next = route->next;
        free(route->method);
        free(route->path_pattern);
        free(route);
        route = next;
    }
    
    // Free middleware, and the user data each owns (#3171)
    HttpMiddlewareNode* middleware = server->middleware_chain;
    while (middleware) {
        HttpMiddlewareNode* next = middleware->next;
        if (middleware->release) middleware->release(middleware->user_data);
        free(middleware);
        middleware = next;
    }

    // Free response transformers
    {
        struct HttpResponseTransformerNode* xform = server->response_transformer_chain;
        while (xform) {
            struct HttpResponseTransformerNode* next = xform->next;
            if (xform->release) xform->release(xform->user_data);   /* #3191 */
            free(xform);
            xform = next;
        }
    }

    // Free per-request observation hooks (#260 Tier 3 F1/F2), and the
    // state of those the server owns (#2910); a caller's hook keeps its own.
    {
        struct HttpRequestHookNode* h = server->request_hook_chain;
        while (h) {
            struct HttpRequestHookNode* next = h->next;
            if (h->release) h->release(h->user_data);
            free(h);
            h = next;
        }
    }

    // Free SSE routes (#260 Tier 2)
    {
        struct HttpSseRoute* r = server->sse_routes;
        while (r) {
            struct HttpSseRoute* next = r->next;
            free(r->path);
            free(r);
            r = next;
        }
    }

    // Free WebSocket routes (#260 Tier 2 / E2)
    {
        struct HttpWsRoute* r = server->ws_routes;
        while (r) {
            struct HttpWsRoute* next = r->next;
            free(r->path);
            free(r);
            r = next;
        }
    }

    /* Free TLS context if one was loaded via http_server_set_tls_raw. */
#ifdef AETHER_HAS_OPENSSL
    if (server->tls_ctx) {
        SSL_CTX_free((SSL_CTX*)server->tls_ctx);
        server->tls_ctx = NULL;
    }
#endif

    free(server->live_fds);
    free(server->server_tids);
    pthread_cond_destroy(&server->run_done);
    pthread_mutex_destroy(&server->run_lock);
    pthread_mutex_destroy(&server->live_lock);
    pthread_mutex_destroy(&server->evloop_lock);
    pthread_mutex_destroy(&server->tls_lock);
    pthread_mutex_destroy(&server->tls_config_lock);
    ip_table_free(server);
    pthread_mutex_destroy(&server->ip_lock);
#if !defined(_WIN32) && !defined(__wasi__)
    if (server->wake_fds[0] >= 0) close(server->wake_fds[0]);
    if (server->wake_fds[1] >= 0) close(server->wake_fds[1]);
#elif defined(_WIN32)
    if (server->wake_fds[0] >= 0) closesocket((SOCKET)server->wake_fds[0]);
    if (server->wake_fds[1] >= 0) closesocket((SOCKET)server->wake_fds[1]);
#endif
    free(server);
}

// MIME type detection based on file extension
const char* http_mime_type(const char* path) {
    if (!path) return "application/octet-stream";

    const char* ext = strrchr(path, '.');
    if (!ext) return "application/octet-stream";

    ext++; // Skip the dot

    // Common web MIME types
    if (strcasecmp(ext, "html") == 0 || strcasecmp(ext, "htm") == 0) return "text/html; charset=utf-8";
    if (strcasecmp(ext, "css") == 0) return "text/css; charset=utf-8";
    if (strcasecmp(ext, "js") == 0) return "application/javascript; charset=utf-8";
    if (strcasecmp(ext, "json") == 0) return "application/json; charset=utf-8";
    if (strcasecmp(ext, "xml") == 0) return "application/xml; charset=utf-8";
    if (strcasecmp(ext, "txt") == 0) return "text/plain; charset=utf-8";

    // Images
    if (strcasecmp(ext, "png") == 0) return "image/png";
    if (strcasecmp(ext, "jpg") == 0 || strcasecmp(ext, "jpeg") == 0) return "image/jpeg";
    if (strcasecmp(ext, "gif") == 0) return "image/gif";
    if (strcasecmp(ext, "svg") == 0) return "image/svg+xml";
    if (strcasecmp(ext, "ico") == 0) return "image/x-icon";
    if (strcasecmp(ext, "webp") == 0) return "image/webp";

    // Fonts
    if (strcasecmp(ext, "woff") == 0) return "font/woff";
    if (strcasecmp(ext, "woff2") == 0) return "font/woff2";
    if (strcasecmp(ext, "ttf") == 0) return "font/ttf";
    if (strcasecmp(ext, "otf") == 0) return "font/otf";

    // Other
    if (strcasecmp(ext, "pdf") == 0) return "application/pdf";
    if (strcasecmp(ext, "zip") == 0) return "application/zip";
    if (strcasecmp(ext, "wasm") == 0) return "application/wasm";

    return "application/octet-stream";
}

// Serve a single file.
//
// Issue #383 zero-copy: on POSIX (Linux, macOS, BSDs), open the
// file and fstat it, then stash the fd + size on the response.
// The connection writer in handle_one_request takes the sendfile(2)
// fast path when eligible (cleartext + HTTP/1.1 + no Range request)
// and falls back to reading the fd into the response body
// otherwise. Body remains NULL until the fallback runs — eligible
// requests pay zero allocation for the body.
//
// Open + fstat (rather than stat + open) closes the stat-vs-content
// race: Content-Length is computed from the same file descriptor
// that sendfile will read, so byte count and header agree even if
// the file is rewritten between calls. The FD is owned by the
// response from this point — http_server_response_free closes it
// if no other path took ownership first.
//
// Windows uses the buffered fopen+fread path. The Win32 send-file
// equivalent (TransmitFile) is a Winsock primitive that doesn't
// share API shape with sendfile; out of scope for v1. The `close()`
// macro Windows uses to redirect the symbol at closesocket() also
// makes mixing socket and file fds messy on this side; the buffered
// path stays clean of the redefine.
/* A file served is a file read, checked against the sandbox levels of the
 * thread serving it. A refusal is 403 whether or not the file exists, so the
 * status does not tell a client what is there. */
static int http_serve_refused(HttpServerResponse* res, const char* filepath) {
    if (aether_sandbox_check("fs_read", filepath)) return 0;
    http_response_set_status(res, 403);
    http_response_set_body(res, "403 - Forbidden");
    return 1;
}

static void http_serve_file_unchecked(HttpServerResponse* res, const char* filepath);

void http_serve_file(HttpServerResponse* res, const char* filepath) {
    if (!filepath || http_serve_refused(res, filepath)) return;
    http_serve_file_unchecked(res, filepath);
}

static void http_serve_file_unchecked(HttpServerResponse* res, const char* filepath) {
#ifndef _WIN32
    int fd = open(filepath, O_RDONLY
#ifdef O_CLOEXEC
        | O_CLOEXEC
#endif
    );
    if (fd < 0) {
        http_response_set_status(res, 404);
        http_response_set_body(res, "404 - File Not Found");
        return;
    }

    struct stat st;
    if (fstat(fd, &st) < 0) {
        close(fd);
        http_response_set_status(res, 500);
        http_response_set_body(res, "500 - Server Error");
        return;
    }

    /* Refuse directories — open(2) succeeds but reading would be
     * meaningless. The static-serve dispatcher already rewrites
     * `/` to `/index.html`; guard the direct call path too. */
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        http_response_set_status(res, 404);
        http_response_set_body(res, "404 - Not a regular file");
        return;
    }

    char content_length_buf[32];
    snprintf(content_length_buf, sizeof(content_length_buf),
             "%lld", (long long)st.st_size);

    http_response_set_status(res, 200);
    http_response_set_header(res, "Content-Type", http_mime_type(filepath));
    http_response_set_header(res, "Content-Length", content_length_buf);
    http_response_set_header(res, "Access-Control-Allow-Origin", "*");

    /* Stash the fd + size. handle_one_request decides at send time
     * whether the fast path is taken; either way the response now
     * owns the fd. */
    if (res->sendfile_fd >= 0) {
        /* Idempotent: replace any prior staged fd (rare — handler
         * called http_serve_file twice on the same response). */
        close(res->sendfile_fd);
    }
    /* Clear any prior body so the headers-only serialization on
     * the fast path doesn't emit stale content alongside the
     * sendfile-emitted body. */
    if (res->body) {
        aether_caps_free(res->body, res->body_cap);
        res->body = NULL;
        res->body_length = 0;
        res->body_cap = 0;
    }
    res->sendfile_fd = fd;
    res->sendfile_size = (long long)st.st_size;
#else
    /* Windows: buffered path. */
    FILE* f = fopen(filepath, "rb");
    if (!f) {
        http_response_set_status(res, 404);
        http_response_set_body(res, "404 - File Not Found");
        return;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    /* Cap-aware (#343): file size is OS-supplied, unbounded. */
    size_t content_cap = (size_t)size + 1;
    char* content = (char*)aether_caps_malloc(content_cap);
    if (!content) {
        fclose(f);
        http_response_set_status(res, 500);
        http_response_set_body(res, "500 - Server Error");
        return;
    }
    size_t bytes_read = fread(content, 1, (size_t)size, f);
    fclose(f);
    if (bytes_read == 0 && size > 0) {
        aether_caps_free(content, content_cap);
        http_response_set_status(res, 500);
        http_response_set_body(res, "500 - Server Error");
        return;
    }
    content[bytes_read] = '\0';
    http_response_set_status(res, 200);
    http_response_set_header(res, "Content-Type", http_mime_type(filepath));
    http_response_set_header(res, "Access-Control-Allow-Origin", "*");
    /* Use the length-aware setter so binary content (gzip, images,
     * urandom — anything with embedded NULs) round-trips intact.
     * The strlen-based set_body would truncate at the first \0 in
     * the body — which the cross-platform sendfile test surfaced
     * on Windows when serving a 1 MiB urandom file. */
    http_response_set_body_n(res, content, (int)bytes_read);
    aether_caps_free(content, content_cap);
#endif
}

/* #641 — Range / 206 support for static file serving.
 *
 * Parses a single Range header of the form:
 *   bytes=START-END    [START, END] inclusive
 *   bytes=START-       [START, file_size-1]
 *   bytes=-SUFFIX      [file_size-SUFFIX, file_size-1]
 *
 * Multi-range (bytes=0-1,5-6 / multipart/byteranges) is intentionally
 * out of scope for v1 — single range covers zsync, resumable
 * downloads, and media seeking; the issue accepted that scope.
 *
 * Returns:
 *   1  → range parsed; *out_start / *out_end populated
 *   0  → no Range header; serve the whole file (200)
 *  -1  → Range present but unparseable / unsatisfiable
 *
 * Caller emits 416 on -1, 206 on 1, 200 on 0.
 */
static int parse_range_header(const char* range_hdr, long long file_size,
                              long long* out_start, long long* out_end) {
    if (!range_hdr) return 0;
    /* Must start with "bytes=". */
    if (strncasecmp(range_hdr, "bytes=", 6) != 0) return -1;
    const char* p = range_hdr + 6;
    while (*p == ' ') p++;
    /* Reject multi-range — a comma means more than one slice. */
    if (strchr(p, ',') != NULL) return -1;

    long long start = -1, end = -1;
    /* "-SUFFIX" form. */
    if (*p == '-') {
        char* endp = NULL;
        long long suffix = strtoll(p + 1, &endp, 10);
        if (suffix <= 0 || endp == p + 1) return -1;
        if (suffix > file_size) suffix = file_size;
        start = file_size - suffix;
        end = file_size - 1;
    } else {
        char* endp = NULL;
        start = strtoll(p, &endp, 10);
        if (endp == p || *endp != '-') return -1;
        p = endp + 1;
        if (*p == '\0' || *p == ' ' || *p == '\r' || *p == '\n') {
            /* "START-" form. */
            end = file_size - 1;
        } else {
            end = strtoll(p, &endp, 10);
            if (endp == p) return -1;
        }
    }
    if (start < 0 || end < start || start >= file_size) return -1;
    if (end >= file_size) end = file_size - 1;
    *out_start = start;
    *out_end = end;
    return 1;
}

/* Buffered Range-aware response. Reads only the requested slice and
 * emits 206 + Content-Range + Content-Length. Used by serve_static
 * when Range is present. The sendfile fast-path stays disabled for
 * Range requests (sendfile_eligible already rejects them); this
 * function does NOT stash an fd, just reads the slice into the
 * response body the way the Windows buffered path does. */
static void http_serve_file_range(HttpServerResponse* res, const char* filepath,
                                  long long start, long long end,
                                  long long file_size) {
    FILE* f = fopen(filepath, "rb");
    if (!f) {
        http_response_set_status(res, 404);
        http_response_set_body(res, "404 - File Not Found");
        return;
    }
    if (fseek(f, (long)start, SEEK_SET) != 0) {
        fclose(f);
        http_response_set_status(res, 500);
        http_response_set_body(res, "500 - Server Error");
        return;
    }
    long long slice_len = end - start + 1;
    size_t alloc = (size_t)slice_len + 1;
    char* buf = (char*)aether_caps_malloc(alloc);
    if (!buf) {
        fclose(f);
        http_response_set_status(res, 500);
        http_response_set_body(res, "500 - Server Error");
        return;
    }
    size_t got = fread(buf, 1, (size_t)slice_len, f);
    fclose(f);
    if (got != (size_t)slice_len) {
        aether_caps_free(buf, alloc);
        http_response_set_status(res, 500);
        http_response_set_body(res, "500 - Server Error");
        return;
    }
    buf[got] = '\0';

    char cr_buf[96];
    snprintf(cr_buf, sizeof(cr_buf), "bytes %lld-%lld/%lld",
             start, end, file_size);
    char cl_buf[32];
    snprintf(cl_buf, sizeof(cl_buf), "%lld", slice_len);

    http_response_set_status(res, 206);
    http_response_set_header(res, "Content-Type", http_mime_type(filepath));
    http_response_set_header(res, "Content-Range", cr_buf);
    http_response_set_header(res, "Content-Length", cl_buf);
    http_response_set_header(res, "Accept-Ranges", "bytes");
    http_response_set_header(res, "Access-Control-Allow-Origin", "*");
    http_response_set_body_n(res, buf, (int)slice_len);
    aether_caps_free(buf, alloc);
}

/* Whether canonical path `path` is `root` or lies inside it (#3747). A bare
 * prefix match let `/srv/www-private/secret` pass for the root `/srv/www`,
 * which is what a symlink in the document root pointing at a sibling
 * directory resolves to. The prefix must end at a path separator, or at the
 * end of `path`, or `root` must itself end in one (a root of `/` or `C:\`).
 * On Windows the comparison ignores case and takes either separator. */
static int static_path_within(const char* path, const char* root) {
    size_t rl = strlen(root);
#ifdef _WIN32
    if (_strnicmp(path, root, rl) != 0) return 0;
#define STATIC_IS_SEP(c) ((c) == '/' || (c) == '\\')
#else
    if (strncmp(path, root, rl) != 0) return 0;
#define STATIC_IS_SEP(c) ((c) == '/')
#endif
    int ok = path[rl] == '\0' || STATIC_IS_SEP(path[rl]) ||
             (rl > 0 && STATIC_IS_SEP(root[rl - 1]));
#undef STATIC_IS_SEP
    return ok;
}

#ifdef _WIN32
/* The final path of `path` into `out`, as the file system resolves it: every
 * junction and symbolic link on the way followed, `.` and `..` gone, in the
 * case the volume stores. 0 on success; -1 when the path cannot be opened or
 * its final path does not fit. Opening the path asks the file system itself,
 * where _fullpath, used before, only rewrote the text and left a junction in
 * the document root pointing outside it to pass the containment check
 * (#3760). FILE_FLAG_BACKUP_SEMANTICS opens a directory too, for the root.
 * The answer is in the \\?\ namespace; the prefix comes off so it compares
 * with the root's: \\?\D:\p is D:\p and \\?\UNC\server\share\p is
 * \\server\share\p. The narrow calls read UTF-8, the code page Aether's
 * manifest sets (runtime/windows/aether.manifest). */
static int static_final_path(const char* path, char* out, size_t cap) {
    HANDLE h = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    DWORD n = GetFinalPathNameByHandleA(h, out, (DWORD)cap,
                                        FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    CloseHandle(h);
    if (n == 0 || n >= cap) return -1;
    if (strncmp(out, "\\\\?\\UNC\\", 8) == 0)
        memmove(out + 2, out + 8, strlen(out + 8) + 1);   /* keep the leading two backslashes */
    else if (strncmp(out, "\\\\?\\", 4) == 0)
        memmove(out, out + 4, strlen(out + 4) + 1);
    return 0;
}
#endif

// Static file serving handler (for use with wildcard routes)
void http_serve_static(HttpRequest* req, HttpServerResponse* res, void* base_dir) {
    const char* dir = (const char*)base_dir;
    if (!dir) dir = ".";

    // Build filepath from request path
    const char* req_path = req->path;
    if (!req_path || req_path[0] == '\0') req_path = "/";

    // Handle root path
    if (strcmp(req_path, "/") == 0) {
        req_path = "/index.html";
    }

    // Skip leading slash
    if (req_path[0] == '/') req_path++;

    // Security: reject encoded traversal sequences (%2e, %2f, %5c)
    if (strstr(req_path, "..") != NULL ||
        strstr(req_path, "%2e") != NULL || strstr(req_path, "%2E") != NULL ||
        strstr(req_path, "%2f") != NULL || strstr(req_path, "%2F") != NULL ||
        strstr(req_path, "%5c") != NULL || strstr(req_path, "%5C") != NULL ||
        strstr(req_path, "\\") != NULL) {
        http_response_set_status(res, 403);
        http_response_set_body(res, "403 - Forbidden");
        return;
    }

    // Build full path
    char filepath[1024];
    snprintf(filepath, sizeof(filepath), "%s/%s", dir, req_path);
    // Checked before anything is looked up, so a refused path is 403 whether
    // or not it exists; the check resolves it as realpath does below.
    if (http_serve_refused(res, filepath)) return;

    // Security: resolve to canonical path and verify it's within the root dir
#ifndef _WIN32
    char resolved[PATH_MAX];
    char resolved_dir[PATH_MAX];
    if (!realpath(filepath, resolved) || !realpath(dir, resolved_dir)) {
        http_response_set_status(res, 404);
        http_response_set_body(res, "404 - Not Found");
        return;
    }
    if (!static_path_within(resolved, resolved_dir)) {
        http_response_set_status(res, 403);
        http_response_set_body(res, "403 - Forbidden");
        return;
    }
    // #641: if the request carries a Range header, serve a slice
    // (206) instead of the whole file (200). Also always advertise
    // Accept-Ranges on a successful 200 file response so clients
    // know they can issue Range follow-ups.
    const char* range_hdr = http_get_header(req, "Range");
    if (range_hdr) {
        struct stat st;
        if (stat(resolved, &st) == 0 && S_ISREG(st.st_mode)) {
            long long file_size = (long long)st.st_size;
            long long rs = 0, re = 0;
            int rv = parse_range_header(range_hdr, file_size, &rs, &re);
            if (rv > 0) {
                http_serve_file_range(res, resolved, rs, re, file_size);
                return;
            }
            if (rv < 0) {
                /* Unsatisfiable / malformed → 416 with
                 * Content-Range: bytes */ /*total per RFC 7233 §4.4. */
                char cr_buf[64];
                snprintf(cr_buf, sizeof(cr_buf), "bytes */%lld", file_size);
                http_response_set_status(res, 416);
                http_response_set_header(res, "Content-Range", cr_buf);
                http_response_set_header(res, "Accept-Ranges", "bytes");
                http_response_set_body(res, "416 - Range Not Satisfiable");
                return;
            }
        }
        /* stat failed; fall through to http_serve_file which will
         * return 404. */
    }
    // Serve the resolved, validated path (200 + Accept-Ranges).
    http_serve_file_unchecked(res, resolved);
    http_response_set_header(res, "Accept-Ranges", "bytes");
#else
    // The final paths of the file and of the root, each with every junction
    // and symlink followed, as realpath gives them on POSIX (#3760).
    char resolved[1024];
    char resolved_dir[1024];
    if (static_final_path(filepath, resolved, sizeof(resolved)) != 0 ||
        static_final_path(dir, resolved_dir, sizeof(resolved_dir)) != 0) {
        http_response_set_status(res, 404);
        http_response_set_body(res, "404 - Not Found");
        return;
    }
    if (!static_path_within(resolved, resolved_dir)) {
        http_response_set_status(res, 403);
        http_response_set_body(res, "403 - Forbidden");
        return;
    }
    // #641: Range support on Windows too. Same shape as POSIX.
    const char* range_hdr_w = http_get_header(req, "Range");
    if (range_hdr_w) {
        struct stat st;
        if (stat(resolved, &st) == 0) {
            long long file_size = (long long)st.st_size;
            long long rs = 0, re = 0;
            int rv = parse_range_header(range_hdr_w, file_size, &rs, &re);
            if (rv > 0) {
                http_serve_file_range(res, resolved, rs, re, file_size);
                return;
            }
            if (rv < 0) {
                char cr_buf[64];
                snprintf(cr_buf, sizeof(cr_buf), "bytes */%lld", file_size);
                http_response_set_status(res, 416);
                http_response_set_header(res, "Content-Range", cr_buf);
                http_response_set_header(res, "Accept-Ranges", "bytes");
                http_response_set_body(res, "416 - Range Not Satisfiable");
                return;
            }
        }
    }
    http_serve_file_unchecked(res, resolved);
    http_response_set_header(res, "Accept-Ranges", "bytes");
#endif
}

// ============================================================================
// Actor dispatch mode
// ============================================================================

void http_server_set_actor_handler(HttpServer* server, void (*step_fn)(void*),
                                    void (*send_fn)(void*, void*, size_t),
                                    void* (*spawn_fn)(int, void (*)(void*), size_t),
                                    void (*release_fn)(void*)) {
    if (!server || !step_fn || !send_fn || !spawn_fn) return;
    server->step_fn = step_fn;
    server->send_fn = send_fn;
    server->spawn_fn = spawn_fn;
    server->release_fn = release_fn;
}

// Request accessors (for Aether .ae code via opaque ptr)
// Request field accessors. Each guards against NULL at both the struct
// and the field level so a partially-populated HttpRequest (e.g. one
// built by a C dispatch shim that didn't touch every field) doesn't
// crash downstream string ops. Empty string is the "absent" sentinel
// — consistent with Aether's Go-style string conventions.
const char* http_request_method(HttpRequest* req) {
    return (req && req->method) ? req->method : "";
}

const char* http_request_path(HttpRequest* req) {
    return (req && req->path) ? req->path : "";
}

/* The most of a body http_request_body buffers for `req`. */
static int64_t request_body_max(const HttpRequest* req) {
    return req->body_max > 0 ? req->body_max : HTTP_DEFAULT_MAX_BODY;
}

const char* http_request_body(HttpRequest* req) {
    if (!req) return "";
    /* A body past the server's limit is refused, whatever the client
     * declared it to be (#3740): the server answers 413 once the handler
     * returns. It was allocated at its declared Content-Length, up to
     * LONG_MAX, so a few connections each declaring gigabytes took the
     * server's memory. A handler that wants a larger body streams it with
     * http_request_body_read, which this does not bound. */
    if (req->body_refused) return "";
    int64_t declared = req->stream_conn ? (int64_t)req->stream_total
                                        : (int64_t)req->body_length;
    if (declared > request_body_max(req)) {
        req->body_refused = 1;
        return "";
    }
    /* #644: v1 contract on a STREAMING request: `http.request_body` must
     * keep returning the whole payload even though the dispatcher no longer
     * pre-buffers it. Materialize on demand: drain the remaining wire bytes
     * into a heap buffer once, then serve it like a buffered body. The
     * caller explicitly asked for full buffering, so an allocation the size
     * of the body is the requested behaviour; handlers that want bounded
     * RAM use http_request_body_read instead.
     *
     * Mixed usage (some bytes already pulled via http_request_body_read)
     * cannot be honoured: the consumed prefix is gone, and returning a
     * tail as if it were the whole body would silently corrupt. That case
     * keeps returning "" (same as before this fix). */
    if (req->stream_conn && !req->body && req->stream_consumed == 0 &&
        req->stream_total > 0) {
        HttpConn* conn = (HttpConn*)req->stream_conn;
        int64_t total = req->stream_total;
        /* The buffer grows as the bytes arrive, from the connection
         * buffer's size, rather than starting at the declared length: a
         * client that declares the limit and sends little of it holds
         * memory in proportion to what it sent (#3740). */
        int64_t cap = total < HTTP_CONN_BUF_CAP ? total : HTTP_CONN_BUF_CAP;
        char* buf = (char*)malloc((size_t)cap + 1);
        if (!buf) return "";
        int64_t got = 0;
        /* (a) body bytes that arrived in the same recv as the headers. */
        int buffered = conn->write_pos - conn->read_pos;
        if (buffered > 0) {
            int64_t take = ((int64_t)buffered < total) ? (int64_t)buffered : total;
            if (take > cap) {
                char* nb = (char*)realloc(buf, (size_t)take + 1);
                if (!nb) { free(buf); return ""; }
                buf = nb;
                cap = take;
            }
            memcpy(buf, conn->buf + conn->read_pos, (size_t)take);
            conn->read_pos += (int)take;
            got += take;
        }
        /* (b) the rest straight off the socket. A short read (peer closed
         * mid-body) yields the received prefix; the post-handler drain
         * sees the updated stream_consumed and gives up on the same
         * peer-close. */
        while (got < total) {
            if (got == cap) {
                int64_t next = cap > total / 2 ? total : cap * 2;
                char* nb = (char*)realloc(buf, (size_t)next + 1);
                if (!nb) break;
                buf = nb;
                cap = next;
            }
            int64_t room = cap - got;
            int n = conn_recv_body(conn, buf + got, room < INT_MAX ? (int)room : INT_MAX);
            if (n <= 0) {
                /* Too slow for the body's budget (#3737): the prefix is
                 * kept, as for a client that closed, and the server
                 * answers 408 whatever the handler sets. */
                if (conn->body_timed_out) req->body_timed_out = 1;
                break;
            }
            got += n;
        }
        buf[got] = '\0';
        req->body = buf;
        req->body_length = (size_t)got;
        req->stream_consumed += got;
    }
    return (req->body) ? req->body : "";
}

int64_t http_request_body_length(HttpRequest* req) {
    if (!req) return 0;
    /* A refused body has no length to report: http_request_body gave "",
     * and a caller slicing that by the declared length would read past it
     * (#3740). */
    if (req->body_refused) return 0;
    /* A materialized (or originally buffered) body reports its actual
     * byte count; after a short read this is what request_body holds. */
    if (req->body) return (int64_t)req->body_length;
    /* Streaming request not yet materialized: `body` is NULL but the
     * declared length is the Content-Length we stashed. The canonical
     * upload loop reads this to know how many bytes to pull via
     * http_request_body_read. */
    if (req->stream_conn) return req->stream_total;
    return 0;
}

/* #644 — has the request body fully arrived (and, for a streaming
 * request, been consumed off the wire)? Buffered requests are complete
 * by construction — the dispatcher had the whole payload before the
 * handler ran. A streaming request reports 1 once every declared byte
 * has been pulled (via http_request_body_read or a materializing
 * http_request_body call). Lets a chunked-iteration loop detect "done"
 * without comparing offsets against request_body_length. */
int http_request_body_complete(HttpRequest* req) {
    if (!req) return 0;
    if (req->stream_conn) {
        return (req->stream_consumed >= req->stream_total) ? 1 : 0;
    }
    return 1;
}

/* #626 — chunked-read request body, TLS split-accessor shape.
 *
 * This is the API shape the fbs-core port asked for:
 *
 *   ok = http_request_body_read_raw(req, offset, max);
 *   bytes_ptr = http_get_request_body_read();
 *   n         = http_get_request_body_read_length();
 *   ...handle the chunk...
 *   http_release_request_body_read();
 *
 * The Aether wrapper bundles this into a (bytes, n, err) tuple that
 * destructures the same way fs.read_binary does.
 *
 * TWO BACKING MODES (#626 upload half, now implemented):
 *   - Small bodies (Content-Length <= 16 KiB) are fully buffered into
 *     req->body at parse time; this accessor returns a random-access
 *     slice of that buffer (offset may be any value < total).
 *   - Large bodies are NOT buffered. The dispatcher parses only the
 *     headers and marks the request streaming (req->stream_conn set);
 *     this accessor then pulls the next window straight off the socket.
 *     Reads must be SEQUENTIAL (offset == bytes already consumed) — the
 *     socket isn't seekable. Peak server RAM stays at O(buf + window)
 *     per connection instead of O(Content-Length), which is the win the
 *     fbs-core port measured (N concurrent M-byte uploads no longer hold
 *     N×M live). The canonical loop is offset-forward, which satisfies
 *     the sequential constraint naturally. */
#if defined(AETHER_NO_THREADING)
/* A cooperative build: a raw thread-local would sit on every FreeRTOS task's
 * stack under ESP-IDF, so the three are a block of the calling task's
 * execution context (aether_context_local, docs/design/
 * task-execution-contexts.md), whose buffer is given back with the context. */
typedef struct { unsigned char* buf; size_t cap; int len; } HttpRbr;
static const char g_rbr_key = 0;
static void http_rbr_release(void* p) {
    HttpRbr* r = (HttpRbr*)p;
    if (r->buf) aether_caps_free(r->buf, r->cap);
}
static HttpRbr* http_rbr_here(void) {
    HttpRbr* r = (HttpRbr*)aether_context_local(&g_rbr_key, sizeof(HttpRbr), http_rbr_release);
    if (!r) aether_panic("http: no memory for this task's request body read");
    return r;
}
#define g_rbr_buf (http_rbr_here()->buf)
#define g_rbr_cap (http_rbr_here()->cap)
#define g_rbr_len (http_rbr_here()->len)
#else
static __thread unsigned char* g_rbr_buf = NULL;
static __thread size_t         g_rbr_cap = 0;
static __thread int            g_rbr_len = 0;
#endif

static void release_rbr_locked(void) {
    /* Cap-aware (#343): every g_rbr_buf allocation records its exact
     * byte count in g_rbr_cap, so the matching free recovers the size
     * here. The buffer is allocated and freed entirely within this
     * module's request-body-read accessor surface; an upload-reading
     * plugin drives `max`/`want`, so the caps allocator bounds it. */
    if (g_rbr_buf) aether_caps_free(g_rbr_buf, g_rbr_cap);
    g_rbr_buf = NULL;
    g_rbr_cap = 0;
    g_rbr_len = 0;
}

void http_release_request_body_read(void) {
    release_rbr_locked();
}

const char* http_get_request_body_read(void) {
    return g_rbr_buf ? (const char*)g_rbr_buf : "";
}

int http_get_request_body_read_length(void) {
    return g_rbr_len;
}

/* Yield an EOF result (1-byte buffer, length 0) into the TLS slot. */
static int rbr_yield_eof(void) {
    g_rbr_buf = (unsigned char*)aether_caps_malloc(1);
    if (!g_rbr_buf) return 0;
    g_rbr_cap = 1;
    g_rbr_buf[0] = 0;
    g_rbr_len = 0;
    return 1;
}

int http_request_body_read_raw(HttpRequest* req, int64_t offset, int max) {
    release_rbr_locked();
    if (!req || offset < 0 || max < 0) return 0;

    /* #626 streaming path. When the dispatcher chose not to buffer the
     * whole body, pull the next window straight off the socket. The
     * read is SEQUENTIAL: `offset` must equal how much has already been
     * consumed (the canonical loop walks `off` forward by the returned
     * `n`). A non-sequential offset on a streaming body can't be
     * honoured — the socket isn't seekable — so it yields EOF rather
     * than silently returning wrong bytes. Bytes come first from
     * whatever already sits in the connection buffer (arrived in the
     * same recv as the headers), then from fresh `conn_recv` calls,
     * always bounded by `max`. */
    if (req->stream_conn) {
        HttpConn* conn = (HttpConn*)req->stream_conn;
        int64_t remaining = req->stream_total - req->stream_consumed;
        if (remaining <= 0) return rbr_yield_eof();
        if (offset != req->stream_consumed) {
            /* Out-of-order read against an unbuffered stream — refuse. */
            return rbr_yield_eof();
        }

        int64_t want = ((int64_t)max < remaining) ? (int64_t)max : remaining;
        if (want <= 0) return rbr_yield_eof();
        g_rbr_buf = (unsigned char*)aether_caps_malloc((size_t)want);
        if (!g_rbr_buf) return 0;
        g_rbr_cap = (size_t)want;

        int64_t got = 0;
        /* (a) drain any body bytes already in the connection buffer. */
        int buffered = conn->write_pos - conn->read_pos;
        if (buffered > 0) {
            int take = (buffered < (int)(want - got)) ? buffered : (int)(want - got);
            memcpy(g_rbr_buf + got, conn->buf + conn->read_pos, (size_t)take);
            conn->read_pos += take;
            got += take;
        }
        /* (b) read the rest straight off the socket, bounded by want. */
        while (got < want) {
            int chunk = (int)(want - got);
            int n = conn_recv_body(conn, g_rbr_buf + got, chunk);
            if (n <= 0) {   /* short read / peer closed mid-body */
                /* Too slow for the body's budget (#3737): the server
                 * answers 408 whatever the handler sets. */
                if (conn->body_timed_out) req->body_timed_out = 1;
                break;
            }
            got += n;
        }
        if (got <= 0) { release_rbr_locked(); return rbr_yield_eof(); }
        req->stream_consumed += got;
        g_rbr_len = (int)got;
        return 1;
    }

    /* Legacy fully-buffered path: random-access slice of req->body. */
    int total = (req->body) ? (int)req->body_length : 0;
    if (offset >= total) {
        return rbr_yield_eof();
    }
    int avail = total - offset;
    int want = (max < avail) ? max : avail;
    size_t alloc = want > 0 ? (size_t)want : 1;
    g_rbr_buf = (unsigned char*)aether_caps_malloc(alloc);
    if (!g_rbr_buf) return 0;
    g_rbr_cap = alloc;
    if (want > 0) memcpy(g_rbr_buf, req->body + offset, (size_t)want);
    g_rbr_len = want;
    return 1;
}

const char* http_request_query(HttpRequest* req) {
    return (req && req->query_string) ? req->query_string : "";
}

const char* http_request_remote_addr(HttpRequest* req) {
    /* Trusted TCP peer address. Populated by the dispatcher after
     * `http_parse_request_n` via `getpeername(2)` + `inet_ntop`;
     * stays NULL when the connection has no IP peer (Unix-domain
     * socket) or when the kernel call failed (the empty string
     * keeps the FFI shape stable for Aether callers).
     *
     * Never read from a header: X-Forwarded-For and X-Real-IP are
     * client-supplied. This is what the kernel sees on the socket, the
     * only basis for a directly-exposed listener's source-IP allow/deny
     * decision, unless `std.http.middleware.use_real_ip` ran: behind a
     * trusted proxy it puts the client it resolved here (#3169). */
    return (req && req->remote_addr) ? req->remote_addr : "";
}

int http_request_remote_port(HttpRequest* req) {
    return req ? req->remote_port : 0;
}

int64_t http_request_conn_id(HttpRequest* req) {
    return req ? req->conn_id : 0;
}

void http_server_on_conn_close(HttpServer* server,
                               void (*cb)(int64_t conn_id, void* user_data),
                               void* user_data) {
    if (!server) return;
    server->on_conn_close = cb;
    server->on_conn_close_ud = user_data;
}

/* The next connection id on `server` (http_request_conn_id): 1, 2, ... */
static int64_t server_next_conn_id(HttpServer* server) {
    return atomic_fetch_add(&server->last_conn_id, 1) + 1;
}

const char* http_request_local_addr(HttpRequest* req) {
    /* Companion of `http_request_remote_addr` populated from
     * `getsockname(2)`. The listener may have been bound to the
     * wildcard 0.0.0.0 (or `::`) — in that case the accepted fd
     * still carries a concrete local address for each connection,
     * which is the only way to learn which NIC fielded the
     * request. */
    return (req && req->local_addr) ? req->local_addr : "";
}

int http_request_local_port(HttpRequest* req) {
    return req ? req->local_port : 0;
}

const char* http_request_scheme(HttpRequest* req) {
    /* "https" when the bytes arrived over a TLS-wrapped connection,
     * "http" otherwise. Source of truth is `conn->ssl != NULL`
     * captured at parse time; cleaner than re-deriving from a
     * Forwarded / X-Forwarded-Proto header (those describe the
     * edge proxy's view, not what THIS server saw). When the
     * server sits behind a TLS-terminating proxy, the
     * client-facing scheme can still be recovered from the
     * X-Forwarded-Proto header; this accessor is for the local
     * truth used by canonical URL building, redirect targets,
     * and `Set-Cookie ... Secure` decisions. */
    return (req && req->is_tls) ? "https" : "http";
}

int http_request_is_tls(HttpRequest* req) {
    return (req && req->is_tls) ? 1 : 0;
}

const char* http_request_http_version(HttpRequest* req) {
    /* The version slot the request-line / pseudo-header parser
     * already captured ("HTTP/1.0" / "HTTP/1.1" / "HTTP/2.0").
     * Surfaces a field that was always there but unreachable
     * from Aether. "" when the parser hasn't populated it yet
     * (defensive — every request that reaches a handler has
     * passed parsing, so this is unlikely in practice). */
    return (req && req->http_version) ? req->http_version : "";
}

// Request-header iteration (vcr_request_header_iteration_wish.md). Unlike
// http_get_header's named lookup, these enumerate every received header
// so a handler can capture an unknown set (e.g. a faithful VCR recorder).
// Order is the parser's insertion/wire order with duplicates preserved —
// no sort/dedup/canonicalization here; that's consumer policy. Indices
// out of [0, count) return "" (the same 50-header cap as parsing).
int http_request_header_count(HttpRequest* req) {
    return req ? req->header_count : 0;
}

const char* http_request_header_name(HttpRequest* req, int index) {
    if (!req || !req->header_keys || index < 0 || index >= req->header_count) return "";
    return req->header_keys[index] ? req->header_keys[index] : "";
}

const char* http_request_header_value(HttpRequest* req, int index) {
    if (!req || !req->header_values || index < 0 || index >= req->header_count) return "";
    return req->header_values[index] ? req->header_values[index] : "";
}

#endif // AETHER_HAS_NETWORKING
