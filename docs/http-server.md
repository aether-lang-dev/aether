# `std.http` HTTP Server

Aether's built-in HTTP server. Routes, request/response, middleware
chain, TLS termination, HTTP/1.1 keep-alive, per-connection actor
dispatch, HTTP/2 (h2 + h2c via libnghttp2 with ALPN, GOAWAY graceful
shutdown, per-stream concurrent dispatch via a server-level pthread
pool), WebSocket (RFC 6455), Server-Sent Events, structured access
logs, Prometheus metrics, graceful shutdown, health probes, all in
`std.http` and `std.http.middleware`.

---

## Quickstart

```aether
import std.http

handle_root(req: ptr, res: ptr, ud: ptr) {
    http.response_set_status(res, 200)
    http.response_set_header(res, "Content-Type", "text/plain")
    http.response_set_body(res, "hello")
}

main() {
    server = http.server_create(8080)
    http.server_get(server, "/", handle_root, 0)
    err = http.server_start(server)  // blocks while it serves
    if err != "" {
        println("cannot serve: ${err}")
    }
}
```

Run it: `ae run server.ae`. It prints `Server running at http://0.0.0.0:8080`;
hit `http://127.0.0.1:8080/` from any client. If the port is taken,
`server_start` returns the reason (`cannot bind 0.0.0.0:8080: Address already
in use`) and the server prints nothing: see [The monitor](#the-monitor).

---

## Routing

```aether,fragment
http.server_get   (server, "/users",      handle_list,   0)
http.server_get   (server, "/users/:id",  handle_get,    0)
http.server_post  (server, "/users",      handle_create, 0)
http.server_put   (server, "/users/:id",  handle_update, 0)
http.server_delete(server, "/users/:id",  handle_delete, 0)
http.server_add_route(server, "PATCH", "/users/:id", handle_patch, 0)
```

Path parameters (`:id`) are extracted and reachable via
`http.get_path_param(req, "id")`. Query parameters via
`http.get_query_param(req, "key")`.

---

## Static files

```aether,fragment
http.server_get(server, "/report", handle_report, 0)

handle_report(req: ptr, res: ptr, ud: ptr) {
    http.serve_file(res, "/srv/reports/latest.pdf")
}

// Or serve a whole directory:
handle_assets(req: ptr, res: ptr, ud: ptr) {
    http.serve_static(req, res, "/srv/www")
}
```

`http.serve_file(res, filepath)` streams one file with `Content-Type`
resolved via `http.mime_type(filepath)`. Under HTTP/1.1 cleartext on
Linux/macOS it takes a zero-copy `sendfile(2)` fast path (the body
never touches the heap; `TCP_CORK`/`TCP_NOPUSH` coalesces headers and
body into one segment). TLS, HTTP/2, Range requests, and Windows fall
back to a buffered read.

`http.serve_static(req, res, base_dir)` dispatches the request path
against a directory. Path traversal (`..`, `%2e` encodings) is
rejected with 403, missing files return 404, and `Range` headers are
honoured for partial content. The file is served only when its resolved
path lies inside the resolved directory, every symlink followed (and on
Windows every junction, #3760), so a link in the directory that leads
outside it answers 403. Links that stay inside it are served.

---

## TLS termination

```aether,fragment
err = http.server_set_tls(server, "/etc/ssl/cert.pem", "/etc/ssl/key.pem")
if err != "" { println("TLS setup: ${err}"); exit(1) }
```

After this call every accepted connection completes a TLS handshake
(`TLS 1.2+`, compression and renegotiation disabled) before the HTTP
parse runs. Plaintext clients hitting the TLS port get rejected at
handshake time. The cert and key must be PEM-encoded; the server
validates they match.

### Choosing the TLS backend

Two backends terminate TLS: OpenSSL, and a pure-Aether TLS 1.3 server
(`std.cryptography.tls13_server`, no OpenSSL at all). The choice is
explicit (#1298):

- **By default** OpenSSL serves wherever it is compiled in, and the pure
  server serves where it is not (every `ae build --target=` cross-build,
  which links no OpenSSL). `AETHER_PURE_TLS=1` moves a process onto the
  pure stack.
- **Per server**, `http.server_set_tls_backend(server, backend)` picks
  `"aether"` or `"openssl"` (or `""` for the default), and wins over the
  environment variable:

```aether,fragment
import std.http
import std.cryptography.tls13_server   // links the pure server

err = http.server_set_tls(server, "cert.pem", "key.pem")
if err != "" { println("TLS setup: ${err}"); exit(1) }
err = http.server_set_tls_backend(server, "aether")
if err != "" { println("TLS backend: ${err}"); exit(1) }
```

It returns an error string when the named backend cannot serve: `"openssl"`
in a build without OpenSSL, `"aether"` in a program that does not import
`std.cryptography.tls13_server`, or an unknown name. Call it before
`server_start`; it may come before or after `server_set_tls` (it re-applies
the certificate and key). The pure server speaks TLS 1.3 only. It signs with
an ECDSA P-256, P-384 or P-521, Ed25519 or RSA (2048 to 16384 bits) key, the
key's own scheme when the client offers it, in constant time (see
[writing-security-sensitive-code.md](writing-security-sensitive-code.md))
(#3326), and checks each signature against the certificate's key before
sending it, so a signature computed wrongly, which can disclose the key, is
never sent (#3376). `server_set_tls` loads the certificate and key on this backend as on
OpenSSL's, and returns why when it cannot serve them: an unreadable file, an
encrypted or too-short key, a key that does not match the certificate
(#3328). A chain or a response over one TLS record (2^14 bytes) goes out in
as many records as it takes, so a large chain serves as it does on OpenSSL
(#3380); the server reads a ClientHello split across records, up to 64 KiB
(#3321).

The client has the same choice per request, `client.set_tls_backend(req,
backend)` (see the client section of `std/http/README.md`).

### Post-quantum key exchange and certificates

Which key exchanges the process agrees to is one setting, for both backends
and both directions:

```aether,fragment
err = http.set_tls_key_exchange_policy(http.TLS_KX_PQ)
if err != "" { println("TLS policy: ${err}"); exit(1) }
```

`TLS_KX_ANY` (the default) takes any group both sides share, so a peer that
offers only X25519 or P-256 still gets a classical session. `TLS_KX_PQ` takes
only groups with ML-KEM in them (X25519MLKEM768 and the like), so no session
rests on an elliptic curve alone: a hybrid holds as long as either half does.
`TLS_KX_PQ1024` takes only the ML-KEM-1024 groups CNSA 2.0 names
(SecP384r1MLKEM1024, MLKEM1024). Under either policy a client that cannot meet
it is refused; on OpenSSL the policy needs 3.5 or later, and an older OpenSSL
refuses every connection under it rather than make one without it (a
client's error says why).

The key exchange is what a recorded session's secrecy rests on, which is why
it moves first. The certificate's signature only has to hold while the
handshake runs, but it is still a curve or RSA. Where CNSA 2.0 matters, serve
an ECDSA P-384 certificate rather than P-256 or Ed25519:

```sh
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-384 \
    -keyout key.pem -out cert.pem -days 365 -nodes -subj /CN=example.com
```

Both backends serve it. The pure-Aether backend does not serve an ML-DSA
certificate yet.

---

## HTTP/2 (h2 + h2c)

`std.http` speaks HTTP/2 server-side via libnghttp2 (server-side HTTP/2
Tier 2). Enable with one call alongside the existing TLS / keep-
alive setup:

```aether,fragment
import std.http

main() {
    server = http.server_create(443)
    http.server_set_tls(server, "/etc/ssl/cert.pem", "/etc/ssl/key.pem")
    http.server_set_h2(server, 0)        // 0 = advertise 100 streams
    http.server_set_keepalive(server, 1, 0, 30000ms)

    http.server_get(server, "/", home, 0)
    http.server_start(server)
}
```

What the toggle changes:

- **ALPN**, the TLS handshake now advertises `h2` first and
  `http/1.1` as the fallback. Modern clients (curl `--http2`,
  Chrome, Firefox, Envoy, fan-out gateways) negotiate HTTP/2;
  older clients keep working on HTTP/1.1 transparently.
- **h2c upgrade**, plain (non-TLS) connections now honour
  `Upgrade: h2c` + `HTTP2-Settings` headers per RFC 7540 §3.2.
- **Prior-knowledge h2**, clients that send the HTTP/2
  connection preface immediately (e.g. `curl
  --http2-prior-knowledge`) on a plain socket are auto-detected
  and switched to HTTP/2 without an HTTP/1.1 round trip.
- **Stream demux**, every h2 stream dispatches into the same
  route table as HTTP/1.1, so all middleware (gzip / cors / auth
  / ratelimit / vhost / rewrite / static), all metrics + access
  logs, and all health probes apply uniformly.

`max_concurrent_streams` is the SETTINGS_MAX_CONCURRENT_STREAMS
value advertised to peers. Pass `0` for the default, 100, which is
advertised too: nghttp2's own local default is unlimited, and the setting
used to go out only when given (#3738). A stream's request body is held
whole until the stream ends, under the limit `server_set_max_body` sets
(64 MiB by default, #3740); past it the stream is reset with
`RST_STREAM` (`CANCEL`) and its handler never runs.

An HTTP/2 connection runs on a worker for its whole life, so it is bounded
the way a run of HTTP/1.1 requests is (#3738):

- **The connection holds no more than `max_body` of request bodies** at
  once, as one HTTP/1.1 connection holds one body: a stream that would take
  it past that is reset with `REFUSED_STREAM`, which tells the client the
  request was not processed and can be sent again.
- **A header list is at most 32 KiB**, counted as
  `SETTINGS_MAX_HEADER_LIST_SIZE` counts it and advertised there. Past it
  the stream is answered `431` and never dispatched; libnghttp2 from 1.72.0
  enforces the limit itself and resets it with `PROTOCOL_ERROR` instead. The
  connection goes on either way. HPACK lets a few bytes on the wire stand for
  a large field, over and over.
- **A stream's request must arrive whole in time**: within the head and
  body budgets (`server_set_head_timeout`, `server_set_body_timeout`) of
  its first HEADERS, the body's extended by its minimum rate, held to the
  rate window (`server_set_body_rate_window`). Late, it is
  reset with `CANCEL`.
- **Idle connections close.** With no stream open for the idle timeout
  (`server_set_keepalive`), the server sends `GOAWAY` and closes; PINGs and
  SETTINGS do not count as activity. With streams open but nothing
  moving for the idle timeout (no bytes in or out, no handler running or
  finishing) it closes too; a handler that runs past the idle timeout
  still has its whole response go out as the client's window allows.
- **Connections age out.** Past `server_set_h2_max_age` (1 h by default)
  the server sends a graceful `GOAWAY`: the streams already open finish,
  no new ones start, and the connection closes within the idle timeout.
  The same graceful `GOAWAY` is what a server stop sends; it used to end
  the session at once and drop the streams it meant to let finish. A stop
  also refuses the streams whose requests have not arrived whole
  (`REFUSED_STREAM`) and gives the rest the idle timeout, so a client that
  keeps a stream trickling cannot hold the stop.

nghttp2's own protections (against `SETTINGS` and `PING` ack floods, rapid
reset and `CONTINUATION` floods) are set explicitly when the session is
made, at nghttp2's defaults, so they do not depend on a library version's
choice. The options themselves came with libnghttp2 releases: the ack
limits with 1.40.0, the rapid reset limit (CVE-2023-44487) with 1.60.0 and
the `CONTINUATION` limit (CVE-2024-28182) with 1.61.0. A session sets each
limit its libnghttp2 has, so against an older one it goes without the rest,
and HTTP/2 is off there by default (#3750): the build succeeds with a
warning, HTTP/1.1 keeps working, and `http.server_set_h2` refuses with
`"HTTP/2 off: built against libnghttp2 1.59.0, older than 1.61.0, ..."`,
naming the version found, the one needed and the call that opts in.

The version is all the build can see, and distributions backport the CVE
fixes into older versions (Ubuntu 24.04's 1.59.0, 22.04's 1.43.0): the
library then defends itself without the options. For such a library, opt
in per server, before `server_set_h2`:

```aether,fragment
err = http.server_allow_h2_older_nghttp2(server)  // the distribution's libnghttp2 has the fixes
err2 = http.server_set_h2(server, 0)
```

What it costs: the server serves HTTP/2 with the limits that library has
and without the others. Below 1.61.0 it sets no `CONTINUATION` limit
(CVE-2024-28182), below 1.60.0 no rapid reset limit (CVE-2023-44487), and
below 1.40.0 no SETTINGS or PING ack limit, so those floods are bounded only by the library's own fixes; check that
your distribution's package carries them before serving untrusted clients.
From 1.61.0 the call changes nothing. Without libnghttp2 it returns
`"HTTP/2 unavailable: built without libnghttp2"`. Installing libnghttp2
1.61.0 or newer and rebuilding needs no opt-in.

### Per-stream concurrent dispatch

By default, h2 streams within one connection dispatch sequentially
on the connection thread, each handler runs to completion before
the next stream's handler begins. For workloads where handlers do
non-trivial work (database queries, large I/O, downstream HTTP
calls), this caps the throughput a single TCP connection can drive.

`http.server_set_h2_concurrent_dispatch(server, n)` routes stream
handlers onto the **shared `std.worker` pool**, sized to `n`
threads. Handlers run on that pool in parallel; the connection
thread keeps reading frames and serialising responses. One
process-wide pool serves both `worker.run` and every h2 connection
on every server. POSIX-only (macOS / Linux); on Windows the call is
silently ignored and streams stay sequential.

```aether,fragment
http.server_set_h2(server, 0)                          // h2 enabled
http.server_set_h2_concurrent_dispatch(server, 4)      // 4-way fan-out
```

Sizing guidance:

| `n` | When to use |
|----|-------------|
| `0` (default) | Handlers are CPU-light or already async. Sequential dispatch keeps memory + thread count low. |
| `4`  | Most servers, handlers do a DB hit / upstream call per request. |
| `8`-`16` | Heavy fan-out, handlers block on slow I/O. |
| `> 16` | Diminishing returns; bound by physical cores and the connection accept queue. The setter caps at 64. |

#### Why pthreads, not actors?

Aether actors are **virtual**, N actors are M:N-scheduled over a
small pool of OS threads. They're ideal for non-blocking,
cooperative work: spawning 10,000 actors costs near-zero memory
and switches happen in user-space. They're *wrong* for HTTP
handlers, though: HTTP handlers in this stack call arbitrary
blocking C/Aether code (`sleep`, `fs.read`, `db.query`,
`http.client_get`). A blocking actor monopolises its scheduler
thread until it returns. With the actor scheduler holding only a
few worker threads, blocking handlers under load would starve the
host's entire actor system, including unrelated actors that have
nothing to do with HTTP.

Pool threads sidestep that: each blocked handler ties up *one* OS
thread but the kernel keeps the rest of the system responsive. The
OS scheduler is the right primitive when work units may block.

#### Why one shared pool, not per-connection?

Dispatch runs on the shared `std.worker` pool, one process-wide set
of reusable threads. With a per-connection pool of size 4 and 1,000
keep-alive clients, the process would carry 4,000 pthreads, most of
them idle. A single shared pool keeps the OS thread count bounded by
`n` regardless of connection (or server) fan-out, mirroring how
`HttpConnectionPool` (the existing HTTP/1.1 worker pool) is sized
once at server startup. Reusing `std.worker` also means the whole
runtime draws blocking work from one budget instead of standing up a
second, redundant h2-private pool.

Per-session state (the wake pipe + ready queue) stays local
because the connection thread doing nghttp2 serialisation is
per-connection, targeted wake-up means a worker finishing a task
on connection A doesn't bother connection B's poll loop.

#### Lifetime + correctness

- nghttp2_session is **not** thread-safe, only the connection
  thread calls into it. Workers receive the (request, response)
  pair, run the route handler, and post the result back via the
  session's ready queue. The connection thread submits the
  response to nghttp2 on its own thread.
- Each session tracks an `in_flight` counter. `aether_h2_session_free`
  spins on it until all worker tasks belonging to that session
  have been submitted, so the session never goes away while a
  worker is mid-handler. This per-session spin, not a pool join, is
  what guarantees no task touches freed server state: sessions are
  freed before the server, and each session's tasks have completed
  by the time it is freed.
- The shared `std.worker` pool outlives any single server (it is
  process-lifetime), so `http_server_free` frees no pool. Call
  `worker.pool_shutdown()` for deterministic teardown when every
  job is known to have finished.
- Graceful shutdown (`http_server_shutdown_graceful`) waits for
  in-flight tasks to complete before flipping `want_close`,
  workers can't be discarded mid-handler.

**Smoke test:**

```bash
curl --http2-prior-knowledge http://localhost:8080/
curl --http2 https://localhost:443/        # ALPN-negotiated
```

`curl -w '%{http_version}'` prints `2` when HTTP/2 was
negotiated.

**When libnghttp2 isn't linked**, `http.server_set_h2` returns
`"HTTP/2 unavailable: built without libnghttp2"` (and, against a
libnghttp2 older than 1.61.0, a refusal naming its version and
`http.server_allow_h2_older_nghttp2`, above). The
HTTP/1.1 path keeps working unchanged. Build-time detection is automatic
via `pkg-config libnghttp2`; install the package to opt in:

| OS | Package |
|---|---|
| Debian/Ubuntu | `apt install libnghttp2-dev` |
| Fedora/RHEL | `dnf install libnghttp2-devel` |
| macOS (Homebrew) | `brew install nghttp2` |
| MSYS2/MinGW64 | `pacman -S mingw-w64-x86_64-nghttp2` |

**Middleware + transformer compatibility.** Every middleware /
response-transformer / hook / probe in `std.http` works
identically on h2 streams as on HTTP/1.1 requests because all
three protocols (`http_server_dispatch_for_h2` plus the original
HTTP/1.1 path) feed the same chain:

| Surface | h2 streams |
|--------|------------|
| `middleware.use_cors`         | ✓ |
| `middleware.use_basic_auth`   | ✓ |
| `middleware.use_bearer_auth`  | ✓, RFC 6750 challenges (`error="invalid_token"` for malformed credentials) emitted regardless of protocol |
| `middleware.use_session_auth` | ✓, `Cookie:` header parsed identically on h2 streams; redirect-on-failure works |
| `middleware.use_rate_limit`   | ✓ |
| `middleware.use_vhost`        | ✓ |
| `middleware.use_static_files` | ✓ |
| `middleware.use_rewrite`      | ✓ |
| `middleware.use_real_ip`      | ✓, the resolved client becomes the request's reported peer and its X-Real-IP, for handlers + downstream middleware on every h2 stream |
| `middleware.use_gzip` (response transformer) | ✓, `Content-Encoding: gzip` rides on the h2 HEADERS frame |
| `middleware.use_error_pages`  | ✓ |
| `http_server_set_health_probes` | ✓ |
| `http_server_set_metrics`     | ✓ |
| `http_server_set_access_log`  | ✓, every h2 stream is one log entry |

WebSocket and SSE remain HTTP/1.1-only, they use protocol-
specific upgrade paths that don't apply to h2. Clients that need
real-time pushes over h2 should use h2 server-streamed responses
(periodic DATA frames) instead, or open an h1 connection
specifically for WS/SSE alongside the h2 traffic.

**Per-protocol response semantics:**

- `HEAD` requests on an h2 stream auto-fall through to the
  matching `GET` handler so `Content-Length` and headers
  describe what `GET` would return; the wrapper suppresses the
  DATA frames per RFC 7231 §4.3.2.
- Connection-specific request headers (`Connection`,
  `Transfer-Encoding`, `Upgrade`, `Keep-Alive`,
  `Proxy-Connection`) are rejected with PROTOCOL_ERROR on h2
  streams (RFC 7540 §8.1.2.2). The same names are stripped from
  responses on h2 streams, so handlers that emit them for
  HTTP/1.1 don't need to be h2-aware.
- Pseudo-header presence (`:method`, `:scheme`, `:path`) is
  validated; missing or empty `:path` reaches RST_STREAM with
  PROTOCOL_ERROR rather than the route table.
- The `:path` pseudo-header is split on `?` to populate
  `req->path` + `req->query_string` separately, matching the
  HTTP/1.1 parser shape.

**Trade-offs:**

- HTTP/2 streams within one connection dispatch *sequentially* by
  default; opt into per-stream parallelism with
  `http.server_set_h2_concurrent_dispatch(server, n)`, which
  provisions a server-level pthread pool of `n` workers shared
  across every h2 connection on the server. Stream handlers run
  on the pool while the connection thread keeps reading frames
  and serialising responses. nghttp2_session is not thread-safe,
  only the connection thread calls into it; the pool wakes the
  connection thread via a self-pipe whose read end is exposed as
  `aether_h2_session_wake_fd` for the caller to poll alongside
  its socket fd. POSIX-only; on Windows the call is a silent
  no-op and dispatch stays sequential.
- HPACK Huffman encoding is enabled by default on POSIX
  (`NGHTTP2_NV_FLAG_NONE` leaves the choice to nghttp2 per RFC
  7541 §5.2). libnghttp2 decodes Huffman-encoded headers from
  clients regardless of platform.
- Server-push (PUSH_PROMISE, RFC 7540 §6.6) is not implemented;
  rarely used in practice and tracked as an optional follow-up.
- The h2 wrapper holds one nghttp2 session per connection. Memory
  cost is bounded by `SETTINGS_HEADER_TABLE_SIZE` (default 4 KiB)
  + per-stream state. With 100 concurrent streams the upper
  bound is ~64 KiB per connection.

**Troubleshooting.**

- *"HTTP/2 unavailable: built without libnghttp2"*, install
  `libnghttp2-dev` (or distro equivalent) and rebuild. Auto-
  detected via `pkg-config libnghttp2`.
- *"HTTP/2 off: built against libnghttp2 1.59.0, older than 1.61.0
  ..."*, the libnghttp2 found lacks a flood limit the server sets (see
  above): install 1.61.0 or newer and rebuild, or, for a distribution
  library with the CVE fixes backported, call
  `http.server_allow_h2_older_nghttp2(server)` before `server_set_h2`.
- *Curl reports `http_version=1.1` even though h2 is enabled*
  the client either isn't asking for h2 (`curl --http2` or
  `--http2-prior-knowledge`) or is using TLS without ALPN
  support. Check `curl --version` mentions `nghttp2` in the
  feature list.
- *Curl `--http2` over plain HTTP shows `1.1`*, this is
  curl's "passive upgrade", it falls back if the upgrade
  isn't probed. `--http2-prior-knowledge` forces h2 from the
  first byte.
- *PROTOCOL_ERROR on the wire*, the server rejected a
  malformed request (most likely a forbidden connection-
  specific header per RFC 7540 §8.1.2.2). Check the access
  log for the offending stream.
- *h2c upgrade succeeds but no h2 data follows*, keep-alive
  must be enabled (`http.server_set_keepalive(server, 1, …)`)
  for the connection to survive past the upgrade response.

---

## HTTP/1.1 keep-alive

On by default, unlimited requests per connection and a 30s idle
timeout. Call this to change the limits, or to turn it off:

```aether,fragment
http.server_set_keepalive(server, 1, 100, 30000ms)
//                              ^   ^    ^
//                       enabled max  idle_ms
```

Loop terminates when:
- client sends `Connection: close`,
- HTTP/1.0 default,
- `max_requests` reached (0 = unlimited),
- the idle deadline passes with no new bytes (`idle_ms`, 0 = default 30s),
- response status mandates close (408, 426),
- the response has no definite body length (a handler that sets no
  body gets `Content-Length: 0` rather than a close; anything read
  until EOF closes).

The idle timeout bounds each read. A request head also has a deadline
for the whole of it, 30 s from its first byte by default: a head not
complete by then is answered `408` and the connection closes (#3737).
Without it a client that sent a byte just inside the idle timeout, over
and over, held a worker for as long as it liked. Set it with
`http.server_set_head_timeout(server, 10s)`; `0ns` turns it off. The
deadline holds through TLS too: a record that arrives a byte at a time is
cut off when it passes, and on a server with HTTP/2 on it runs from the
first of the bytes read to look for the HTTP/2 preface.

The TLS handshake and the request body have budgets of the same kind
(#3737). A handshake must finish within 30 s of the connection's first
read, on both TLS backends, or the connection closes
(`http.server_set_tls_handshake_timeout`). For a body the server waits on
the client no longer than 30 s plus one second for every 500 bytes
received (`http.server_set_body_timeout(server, 30s, 500)`); only the time
spent waiting counts, so a handler that takes its time between reads does
not use up the client's. A body that runs out of budget, or stops for the
idle timeout, is answered `408` and the connection closes: before the
handler runs when the server reads the body itself (a chunked body, or one
that fits the connection buffer), and after it when the handler reads it
with `request_body` or `request_body_read`, whose read ends short. A rate
of 0 makes the body's timeout absolute. The rate is held over a sliding
window, 60 s unless set (`http.server_set_body_rate_window`): what the
budget has left never grows past it through bytes received, so a client
that sends a burst and then trickles below the rate is cut off within
the window of falling behind, not after the burst's whole credit. Every
limit is in one table in
[Resource limits](#resource-limits).

### Idle connections wait in a poller, not on a worker

A worker owns a connection for its whole life (see the section above),
so a connection sitting idle between requests used to hold a thread.
That put a hard ceiling on useful keep-alive at the worker count: past
it, connections that never reached a worker stalled, and the server
avoided the collapse only by refusing to keep a connection alive while
another was queued, which capped the benefit at the same number.

A connection with no request in flight now goes to a poller thread
instead. It costs a descriptor and a table slot rather than a thread,
and comes back to a worker when its client speaks again or is closed
when the idle deadline passes in silence. The worker waits about two
milliseconds first, but only while some other worker is free: a client
mid-burst sends again in microseconds, and handing that connection
over and back would be pure cost, while under saturation the same wait
is time another connection spends queued.

Measured on an 8-core box (16 workers), 3000 requests per cell,
`ab -k`:

| concurrent clients | worker-held keep-alive | parked |
|---|---|---|
| 4   | 65,300 rps | 58,400 rps |
| 8   | 83,300 rps | 78,700 rps |
| 20  | 59,200 rps | 51,400 rps |
| 50  | 38,100 rps | **74,400 rps** |
| 100 | 31,400 rps | **76,500 rps** |
| 200 | 24,500 rps | **70,000 rps** |

Below the worker count the handoff costs a few percent, since there
was no thread shortage to solve. Past it the curve stops falling: at
200 clients the server does 2.9x the work, and what used to decay
towards the connection-per-request rate now holds near its peak.

Parking is on whenever the server has a worker pool and a poller. If
the lot is full or unavailable the worker keeps its connection, which
is what happened before parking existed. `aether_http_parked_connections`
in the metrics output reports how many are held.

On a TLS connection, "the client speaks again" means application data.
A client may also send records that carry none, a KeyUpdate above all,
and a read would handle such a record and then wait for a request for
the whole idle timeout, holding its worker. So when the socket of a TLS
connection turns readable, the server asks the TLS library, without
waiting, whether a read would find data. If none, the connection goes,
or goes back, to the lot for what is left of its idle time. This holds
on both backends (#3405).

Server emits `Connection: keep-alive` and `Keep-Alive: timeout=N,
max=M` headers per response.

---

## Per-connection actor dispatch

> **Status: C-internal mechanism, not a usable Aether API from a release.**
> The `http_server_set_actor_handler` entry point and its `MSG_HTTP_CONNECTION`
> protocol are compiled into a `--with=net` build, but the `.ae` surface needed
> to *drive* them is not exposed: `unwrap_msg_http_connection` is not a released
> `.ae` extern (it appears only in the fragment below), and the
> `spawn_fn`/`send_fn`/`release_fn` actor primitives the entry demands are not
> exposed either: `std.actors` gives you the registry, not the actor
> spawn/send/release function pointers. A program written against the fragment
> below fails with `undefined: unwrap_msg_http_connection` and cannot construct
> the four pointers `http_server_set_actor_handler` requires. Completing the
> `.ae` API is a subset of the send-path fix in
> [#2083](https://github.com/aether-lang-dev/aether/issues/2083) (actor dispatch
> "fixes" the send only because the handler then runs on-scheduler). The fragment
> is retained only to describe the *shape* of the C-internal path, not as a
> copyable example.

```aether,fragment
// SHAPE ONLY: does NOT compile from a release (unwrap_msg_http_connection
// and the spawn/send/release fn-pointers are not exposed to .ae). See the
// status note above.
@c_callback worker_step(msg_ptr: ptr) {
    msg = unwrap_msg_http_connection(msg_ptr)
    http.server_drain_connection(g_server, msg.client_fd)
}
```

`http.server_drain_connection(server, client_fd)` is the public
helper that runs the full per-connection lifecycle (TLS handshake,
keep-alive request loop, route dispatch, response emission, socket
close). The server spawns one worker actor per connection and releases it
through the `release_fn` it was given once the step it was given has
returned from that connection. *When* the actor-dispatch API is completed, user actor step
functions registered via `http_server_set_actor_handler` would call
this on the `MSG_HTTP_CONNECTION` message's client_fd to get identical
behaviour to the thread-pool worker path.

### Handler → actor from a release (what works today)

Handlers run on an off-scheduler pthread pool (see *Why pthreads, not
actors?* above). What that means for talking to actors:

- A fire-and-forget `actors.whereis(name) ! Msg{}` from a handler
  **arrives**: a send from a thread that is not a scheduler core goes
  through the target core's shared ingress channel, which serializes its
  producers (the main thread, pool workers, `std.worker` threads,
  C-library callback threads). Until 0.701 that channel took one
  producer at a time and a pool worker's send raced the main thread's,
  so the message was lost without a diagnostic
  ([#2083](https://github.com/aether-lang-dev/aether/issues/2083)).
- A synchronous handler → actor *read* is not expressible
  (there is no ask/reply primitive, and the handler is off-scheduler).

**For state a handler must read as well as write, keep it on the pool
thread rather than in an actor:** a lock-free copy-on-write cell
(`std.snapshot`, issue #840) read via `snapshot.load` and written via a
`snapshot.cas` retry loop, with the cell handed to handlers through the
`ud` slot. This is the same shape the reverse-proxy load balancer uses
one layer down in C (`std/http/proxy/aether_proxy_lb.c`: atomics +
mutex). Correct reclamation of the displaced value uses
[`std.sync`](../std/sync/README.md) (issue #2082): guard each published
value with a `std.sync` refcount and free it when the count reaches zero
after a grace period; its README has the retire-ring pattern in full.

---

## Middleware

Eleven production middleware in `std.http.middleware`. All registered
via the existing function-pointer chain, hot path stays C function
pointers, no closure indirection.

```aether,fragment
import std.http.middleware

// CORS, open it up to one origin
middleware.use_cors(server,
    "https://example.com",
    "GET, POST, OPTIONS",
    "Content-Type, Authorization",
    0,        // allow_credentials
    3600)     // max_age (seconds)

// Per-IP token-bucket rate limit: 100 req per 60s. It holds buckets for at
// most 16384 clients; past that the one seen least recently gives its
// bucket up (#3266).
middleware.use_rate_limit(server, 100, 60000)

// Virtual host gate
middleware.use_vhost(server, "api.example.com,app.example.com")

// Basic auth (verifier is a @c_callback Aether function, receives
// decoded username + password, returns 1 if valid, 0 otherwise)
middleware.use_basic_auth(server, "Restricted", verify_creds_cb, null)

// Bearer token auth, RFC 6750. The verifier receives the raw
// token (the substring after `Bearer `); validation is up to the
// caller (JWT signature check / opaque-token DB lookup / OAuth
// introspection). On failure the response is 401 with
// `WWW-Authenticate: Bearer realm="api"[, error="invalid_token"]`
// so RFC 6750-aware clients can distinguish "no credentials"
// from "bad credentials."
middleware.use_bearer_auth(server, "api", verify_token_cb, null)

// Session-cookie auth, reads a named cookie and hands the value
// to a verifier (DB lookup / signed-token verify). On failure,
// when redirect_url is non-empty, browsers get a 302 to the
// login page; pass "" to return a JSON-API-style 401 instead.
middleware.use_session_auth(server, "SESSIONID", "/login",
                             verify_session_cb, null)

// Response-side gzip (skips bodies < min_size, skips when client
// did not advertise Accept-Encoding: gzip, etc)
middleware.use_gzip(server, 1024, 6)

// Static files
middleware.use_static_files(server, "/assets", "/var/www/static")

// URL rewriting
opts = middleware.rewrite_new()
middleware.rewrite_add_rule(opts, "/old/", "/new/")
middleware.use_rewrite(server, opts)

// Custom error pages
ep = middleware.error_pages_new()
middleware.error_pages_register(ep, 404, "<h1>Not found</h1>", "text/html")
middleware.error_pages_register(ep, 500, "<h1>Server error</h1>", "text/html")
middleware.use_error_pages(server, ep)

// Real-IP: the client behind the proxies named in the last argument
// (addresses and networks, comma-separated). The header ("" for
// "X-Forwarded-For") is believed only from one of them, and read from
// the right: the first entry that is not a trusted proxy is the client.
// It becomes the peer the request reports (http.request_remote_addr) and
// its X-Real-IP, so downstream handlers / ratelimit / access logs / the
// proxy see the client. "Forwarded" reads each element's for=.
middleware.use_real_ip(server, "", "10.0.0.0/8, fd00::/8")
```

Middleware shape: each is a function-pointer chain entry. Pre-handler
middleware (cors / basic_auth / rate_limit / vhost / static_files /
rewrite / real_ip) run before route dispatch and can short-circuit;
response transformers (gzip / error_pages) run after the route
handler emits the response, and not on a response a middleware answered
(a proxied one, a 401, a 429). The request hooks (the access log,
metrics) observe every response, that one included (#3213). Order is
registration order. The server
owns what each factory registers, the opts handed to `use_rewrite` and
`use_error_pages` included, and `http.server_free` frees them (#3191).
A middleware a program registers itself with `http_server_use_middleware`
leaves its user data to the program; `http_server_use_middleware_owned`
and `http_server_use_response_transformer_owned` take a release the
server runs on it.

**Loop-safe middleware and hooks.** On Linux and macOS a server with a
`std.http.proxy` mount serves its plain-HTTP connections from the proxy's
event loop, a few threads that each hold many connections, and the loop
runs the middleware registered before the first mount and the request
hooks itself (#3214). Anything it runs holds up every connection on its
thread, so it runs only what is registered as never blocking. `use_real_ip`,
`use_rate_limit`, `use_cors`, `use_vhost`, `use_rewrite`, the access log and
the metrics are loop-safe; the auth middleware (which call your verifier)
and `use_static_files` (which reads files) are not, and neither is a
middleware registered with `http.server_use_middleware`, which may block.
Register one that never blocks with
`http.server_use_middleware_loop_safe(server, fn, user_data, release)`
(`release` frees `user_data` with the server, or `null`); from C,
`http_server_use_request_hook_loop_safe` does the same for a hook. A server
with one that is not loop-safe before its first mount, or among its hooks,
serves each connection from a worker thread instead, where everything runs
as it always has. Either way the responses are the same. See
[the reverse proxy guide](http-reverse-proxy.md#middleware-and-hooks-on-the-driver).

**Real-IP trust model.** A forwarding header is a list any client can
start: `curl -H 'X-Forwarded-For: 1.2.3.4'` writes one. `use_real_ip`
therefore believes it only from a peer among the proxies it is given,
and reads it from the right, as nginx's `set_real_ip_from` with
`real_ip_recursive on` does: each entry is the address the hop before it
saw, and the first one that is not a trusted proxy is the client. What a
client writes itself sits to the left of that and changes nothing, behind
a proxy that appends to the header (std.http.proxy, nginx by default, cloud
load balancers) as behind one that replaces it. From a peer that is not
trusted the peer is the client (#3212). The middleware sets the address
the way nginx's
realip module does: `http.request_remote_addr` answers the client it
resolved, not the edge's address, to every middleware and handler after
it, and the port reads as 0. An `X-Real-IP` already on the request,
which any client can send, is replaced with the same address, never kept
(#3169). Running it twice sets the same values again.

---

## Reverse proxy

`std.http.proxy` adds the outbound side: forward inbound requests
to a pool of upstream HTTP servers. nginx-class feature set,
weighted load balancing (round-robin / least-conn / ip-hash /
smooth weighted RR), active health checks, in-memory LRU response
cache with RFC 7234 cacheability rules, per-upstream circuit
breaker, and Hop-by-Hop header handling per RFC 7230.

```aether
import std.http
import std.http.proxy

main() {
    server = http.server_create(8080)
    err = proxy.mount_simple(server, "/", "http://localhost:9000", 30)
    if err != "" { println("proxy: ${err}"); return }
    http.server_start(server)
}
```

For the production pool shape (weighted RR, health checks, cache,
circuit breaker), see [Reverse Proxy](http-reverse-proxy.md).

---

## CONNECT Tunnels

Handlers for `CONNECT` can accept the request and take over the
underlying cleartext HTTP/1.1 connection as a `std.tcp` socket. This
is the primitive for forward-proxy tunnels and other protocols where
HTTP is only the setup handshake.

```aether,fragment
import std.http
import std.tcp

handle_connect(req: ptr, res: ptr, ud: ptr) {
    authority = http.request_path(req)  // e.g. "example.com:443"
    if allowed(authority) == 0 {
        http.response_set_status(res, 403)
        http.response_set_body(res, "forbidden")
        return
    }

    http.response_set_status(res, 200)
    tunnel = http.response_accept_tunnel(res)
    if tunnel == null { return }

    // The HTTP server has stopped managing this connection.
    // Relay with tcp.read_n / tcp.write_n, then close it.
    tcp.close(tunnel)
}

http.server_add_route(server, "CONNECT", "*", handle_connect, 0)
```

`response_accept_tunnel` sends the current response head immediately,
then transfers socket ownership to the handler. The normal HTTP
serializer, response transformers, keep-alive handling, and server
socket close are skipped for that connection. Rejected requests still
use the ordinary response path.

The returned handle is a normal `std.tcp` socket, so use
`tcp.read_n` / `tcp.write_n` when the tunnel may carry binary bytes
or embedded NULs. It returns `null` when called outside a live
HTTP/1.1 request, on a TLS-wrapped server connection, or if the HTTP
parser has already buffered bytes that a raw socket could not replay.

---

## WebSocket (RFC 6455)

```aether,fragment
@c_callback echo_handler(req: ptr, ws: ptr, ud: ptr) {
    kind = http.ws_recv(ws)         // 1 = text, 2 = binary, -1 = closed
    if kind != -1 {
        msg = http.ws_message(ws)
        http.ws_send_text(ws, "echo: ${msg}")
    }
}

http.server_websocket(server, "/echo", echo_handler, null)
```

Same handler-owns-the-connection shape as SSE. The server runs the
upgrade handshake first (computes
`Sec-WebSocket-Accept = Base64(SHA-1(client_key + magic-uuid))`),
sends `101 Switching Protocols`, then hands an `HttpWsConn*` to the
handler. The connection's receive timeout, the keep-alive idle one that
guards the wait for the next request, is cleared at the upgrade: a quiet
WebSocket is the protocol at rest, so `ws_recv` waits as long as the peer
stays connected, and `ws_recv_timeout(ws, ms)` bounds a wait when a handler
wants one (#3118). Inside the handler:

| Call | Behaviour |
|---|---|
| `ws_recv(ws)` | block for next data frame; returns `1` (text), `2` (binary), `-1` (closed). Auto-handles ping/pong; reassembles continuation frames. |
| `ws_message(ws)` | the message contents from the most recent `ws_recv` (NUL-terminated for text). |
| `ws_message_bytes(ws)` | the most recent message as a borrowed `byte[]` view (binary-safe; `.len` is its length), valid until the next recv/send/close. |
| `ws_send_text(ws, text)` | emit one text frame; `0` on success, `-1` on transport error. |
| `ws_send_binary(ws, data)` | emit one binary frame holding the bytes of `data` (a `byte[]`; binary-safe). |
| `ws_close(ws, code, reason)` | emit a close frame; `1000` = normal, `1001` = going away, `1011` = internal error. `""`, or why nothing was sent: a code a close frame may not carry (only 1000 to 1003, 1007 to 1014 and 3000 to 4999), or a reason that is not UTF-8; the handle stays open then. A reason longer than 123 bytes is cut at a whole code point. |
| `ws_set_max_message(ws, max_bytes)` | the cap on one message for this handle from the next `ws_recv` on; `""` or why the value was refused. |

Returning from the handler closes with code `1000` automatically.

### Receive limits

A message has a cap, 64 MiB unless
`http.server_set_ws_max_message(server, max_bytes)` sets another for the
handles a server upgrades, or `ws_set_max_message` for one handle. Each
frame's declared length is checked against what is left of the cap before
any of it is read, and past it the connection closes with `1009` (message
too big). A frame's bytes go into a buffer that grows as they arrive, so
a peer that declares a large frame and sends little of it holds memory in
proportion to what it sent. A control frame over 125 bytes, or a fragmented one,
closes the connection with `1002` (RFC 6455 5.5). `ws_recv` returns `-1`
in both cases (#3739). A client handle from `ws_connect` has the same
64 MiB cap.

Framing is checked as RFC 6455 requires (#3759). A frame with a reserved
opcode (3 to 7, 0xB to 0xF) closes the connection with `1002` (5.2). A
client masks every frame it sends and a server masks none (5.1): a server
handle closes with `1002` on an unmasked frame from its client, and a
client handle from `ws_connect` closes with `1002` on a masked frame from
its server. `ws_recv` returns `-1` after each. Browsers and every
conforming client mask their frames, and `ws_connect`'s handles always
have.

Neither end negotiates an extension (no `Sec-WebSocket-Extensions`), so a
frame with any of RSV1, RSV2 or RSV3 set closes the connection with `1002`
(5.2, #3764). Fragments must come in order (5.4): a message is a text or
binary frame and then continuation frames up to the one with FIN, with
only control frames (a ping, say) between them. A continuation frame with
no message in progress, or a text or binary frame inside a fragmented
message, closes the connection with `1002`. Both ends apply these rules.

A text message must be UTF-8 (8.1), and so must a close frame's reason:
no overlong form, no surrogate, nothing past U+10FFFF, and a message may
not end inside a code point. It is checked as the bytes arrive and across
fragments, so a code point split between two fragments is whole. Text that
is not UTF-8 closes the connection with `1007`, and `ws_recv` returns `-1`.
A binary message is not checked.

A close frame from the peer is checked too (5.5.1, 7.4): a body of one byte
holds no code, and a code a close frame may not carry (below 1000, 1004 to
1006, 1015 to 2999, 5000 and up) closes the connection with `1002` rather
than being echoed back. `ws_close` refuses to send such a code, with an
error.

## Server-Sent Events

```aether,fragment
@c_callback events_handler(req: ptr, sse: ptr, ud: ptr) {
    http.sse_send(sse, "tick", "1")
    http.sse_send(sse, "tick", "2")
    http.sse_send_id(sse, "tick", "3", "evt-3")
    // Falling out of the handler closes the connection.
}

http.server_sse(server, "/events", events_handler, null)
```

The handler owns the connection lifetime. Server emits the standard
SSE response head (`200 OK`, `Content-Type: text/event-stream`,
`Cache-Control: no-cache`, `Connection: close`) before invoking the
handler. `sse_send` returns -1 on transport error so the handler can
stop emitting on disconnect.

Multi-line `data:` payloads are split on `\n` per the spec. Optional
`id:` field via `sse_send_id` lets clients reconnect with
`Last-Event-ID`. `sse_comment(sse, text)` sends a `: text` line, which
clients ignore: a keep-alive a proxy that drops idle connections sees as
traffic. It returns 0, or -1 on a closed stream or a text with a line break.

## Chunked responses

```aether,fragment
handle_report(req: ptr, res: ptr, ud: ptr) {
    http.response_set_header(res, "Content-Type", "text/plain")
    stream, err = http.response_begin_chunked(res)
    if err != "" { return }
    _a = http.chunked_write(stream, string.bytes("part one\n"))
    _b = http.chunked_write(stream, string.bytes("part two\n"))
    _z = http.chunked_end(stream)
}
```

For a body whose length is not known when the head goes out.
`response_begin_chunked` sends the status and the headers the handler has
set, less any `Content-Length`, with `Transfer-Encoding: chunked` and
`Connection: close`, and takes the connection over as `response_upgrade_sse`
does, TLS included. It is refused (`(null, error)`) on a response that
already has a body. Each `chunked_write` sends one chunk (an empty slice
sends nothing); `chunked_end` sends the last one. Both return 0, or -1 once
the client has gone. The stream is valid until the handler returns.

---

## Structured access logging

```aether,fragment
http.server_set_access_log(server, "json", "/var/log/api.log")
//                                  ^         ^
//                            "json" or       file path,
//                            "combined"      "-" for stderr,
//                            (NCSA fmt)      "" disables
```

JSON format example output:

```
{"ts":"2026-04-27T11:32:14Z","method":"GET","path":"/api/users",
 "status":200,"bytes":342,"dur_us":1247,"ua":"curl/8.4.0","ref":""}
```

NCSA Combined Log Format is the Apache default. File is opened
`"ab"` so process restarts append rather than truncate. Every response
the server sends is logged, one a middleware answered included: a
proxied request, a 401 from basic auth, a 429 from the rate limiter
(#3213). A head refused before it is a request (400, 414 or 431, the
connection then closed) is not logged, as it is not counted in the metrics. The logger is loop-safe (#3214): a gateway that logs keeps the
proxy's event loop, which writes the line itself.

---

## Prometheus metrics

```aether,fragment
http.server_set_metrics(server, "/metrics")
```

Exposes per-route counters and latency histograms on the configured
endpoint:

```
# TYPE aether_http_requests_total counter
# TYPE aether_http_errors_total counter
# TYPE aether_http_4xx_total counter
# TYPE aether_http_request_duration_seconds histogram
aether_http_requests_total{method="GET",path="/api/users"} 4239
aether_http_errors_total{method="GET",path="/api/users"} 12
aether_http_request_duration_seconds_bucket{method="GET",path="/api/users",le="0.005"} 3801
aether_http_request_duration_seconds_bucket{method="GET",path="/api/users",le="0.025"} 4220
...
aether_http_request_duration_seconds_sum{method="GET",path="/api/users"} 47.392011
aether_http_request_duration_seconds_count{method="GET",path="/api/users"} 4239
```

Histogram buckets: 5ms / 25ms / 100ms / 500ms / 2s / 10s / +Inf.
Counters are atomic; a series is found by hash under a short mutex. The
collector is loop-safe (#3214), like the access log.

A series is a method and the literal request path, both the client's to
choose, so they are bounded: past 1024 series a request counts in one
series labelled `method="(other)",path="(other)"`, and a client sending
fresh paths cannot grow them, or the scrape, without end (#3265). A client
that sends that method and path itself counts in the same series, so no
two series in a scrape share labels (#3279). A label is the method cut to
63 bytes or the path to 255, valid UTF-8 (a byte that is not part of a
character is written `?`), and a series is the labels as written: two
paths that differ only past 255 bytes count in one series (#3282). Every
series is in the scrape, however long it gets (#3264), and the scrape is
written without holding the mutex the requests' counters take (#3280).

What is counted is the requests the server parsed and served: the counters
are a request hook, run with the request after its response. A head the
server refuses before there is a request (400, 414 or 431, the connection
then closed) counts in no series, whatever it was refused for: a NUL or a
bare CR or LF in the head, its framing, its size, or a request line that is
not method SP target SP version (#3664, #3666). So a client cannot send the
`(other)` labels as a method: `(other)` is not a token.

Custom hooks: `http_server_use_request_hook(server, hook, ud)` is a
C-level extension point (declared in `std/net/aether_http_server.h`,
not exported from `std.http`) used internally by the access-log and
metrics hooks. Multiple hooks may register; they fire in registration
order after the response transformer chain. A hook is
`void hook(HttpRequest* req, HttpServerResponse* res, int64_t duration_us, void* user_data)`;
the duration was a `long` before, 32 bits on Windows. A hook registered
this way may block, so a gateway with one leaves the proxy's event loop
for a thread per connection; `http_server_use_request_hook_loop_safe`
registers one that never blocks, which the loop runs. It is not
currently callable from Aether code.

---

## Graceful shutdown

```aether,fragment
err = http.server_shutdown_graceful(server, 5000ms)  // 5-second deadline
if err != "" { println("warning: ${err}") }       // "timeout" if not drained
```

Stops accepting new connections (closes the listen socket), then
waits up to the supplied `Duration` for in-flight ones to drain. Backed by an
atomic `inflight_connections` counter accurate across both
thread-pool and actor-dispatch modes. Typically wired into a
SIGTERM handler.

What a stop does to the connections it has (`http_server_stop`, which
the graceful form starts with): a request already being handled
finishes and its response is sent; no further request is started on
any connection; a keep-alive connection waiting for its client's next
request, or parked, is closed at once rather than after its idle
timeout.

A stop waits for the server's run to be over, whichever start began it
and whichever thread it runs on (the caller's for `server_start`, an
actor's, or the server's own for `server_start_background`): when
`http_server_stop` returns, the accept loop, its workers and the
parking lot are done, so the server can be freed at once, or started
again. Called on one of the server's own threads (a handler, the
monitor), a stop cannot wait for a run that waits for that thread, so
it only signals, and the run ends once the call returns;
`http_server_free` there is a fatal error, since the run still uses
the server: free it from the thread that started it, whose own stop
waits. A start of a server that is already running is refused, with
the reason in `http_server_error`.

---

## Embedded / background servers

`http_server_start_background_raw(server)` runs the accept loop on a
thread of its own and returns immediately, so a host can keep serving
while doing other work (and stop it later with `http_server_stop`).
This is the *embedded* mode and behaves like a library, not a CLI:

- **No banner.** It has no monitor unless the program gives it one, so
  it prints nothing: an embedded server is controlled by
  `http_server_stop`, not a terminal. (Foreground `server_start` gets the
  console monitor by default, which prints the banner; see
  [The monitor](#the-monitor).)
- **Quiet signals.** Its accept/worker threads block async
  signals (`pthread_sigmask` SIGURG, SIGINT, SIGTERM, SIGPIPE, …), so
  the server's threads never intercept a process-directed signal meant
  for the host application; the synchronous fault signals
  (SEGV/FPE/BUS/…) stay deliverable.

**Reap it, don't leave it lingering.** A backgrounded server left alive
past the end of a command is a finite process the surrounding harness
(a sandboxed agent, CI runner, build tool) must still account for; some
supervisors charge the *foreground* command a non-zero/SIGURG exit for a
lingering multi-threaded child. Always tear an embedded server down
explicitly, `http_server_stop` (or `server_shutdown_graceful`), then
let the process exit, rather than orphaning it.

---

## The monitor

The server prints nothing itself. What it has to say goes to a *monitor*:
closures the program registers before starting the server, one per event,
each with typed arguments.

```aether,fragment
http.monitor(server) {
    listening() |host: string, port: int| { println("up on ${host}:${port}") }
    stopped() |host: string, port: int| { println("down") }
}
```

| Event | Arguments | Fires |
|---|---|---|
| `listening` | host, port | once the server accepts connections |
| `stopped` | host, port | when it stops serving, after `listening` |

Both fire on the thread that runs the server: the caller's for
`server_start`, the server's own for `server_start_background`, and in
every dispatch mode, thread pool or actors. `http.monitor` starts an
empty monitor, so an event the block does not name says nothing.

The monitor is also where a program hooks the server's lifecycle: flip a
readiness flag, flush logs or metrics on the way down. `listening` fires
after the server counts as running, so a `server_stop` issued from it,
or once it has fired, is never lost; a host that must not return from
its own start until the server serves waits for it. To act on the server
from an event, capture it:

```aether,fragment
http.monitor(srv) {
    listening() |host: string, port: int| { ready_flag = 1 }
    stopped() |host: string, port: int| { metrics_flush(srv) }
}
```

Two stock monitors ship with `std.http`:

- `http.console_monitor(server)` prints `Server running at http://…` and
  `Press Ctrl+C to stop` when the server starts listening.
- `http.null_monitor(server)` says nothing, for a foreground server whose
  stdout is data (a filter, a program printing JSON).

With no monitor chosen, `http.server_start` (a foreground server, where
someone is watching) uses `console_monitor`, and `server_start_background`
and the raw `http_server_start_raw` use none. A failed bind or start is
never printed: `server_bind` and `server_start` return the reason, and
`http_server_error(server)` reads it after a raw call.

---

## Health probes

```aether,fragment
@c_callback ready_check(ud: ptr) -> int {
    return database_is_healthy()
}

http.server_set_health_probes(server, "/healthz", "/readyz", ready_check, null)
```

Registers two routes:
- `/healthz` always 200 "ok" (process is up)
- `/readyz` calls `ready_check` (1 → 200 "ready", 0 → 503 "not ready")

Either path may be `""` to skip; `ready_check` may be null. Mirrors
Kubernetes / Docker probe conventions.

---

## Resource limits

Every bound the server puts on what one client can make it hold (memory,
a worker, a connection) is in one place, `HttpServerLimits` in
`std/net/aether_http_server.h`, with one set of defaults (#3750). This is
that table; each limit has a setter, and the older setters
(`server_set_keepalive`, `server_set_max_body`, ...) write into it. A
timeout of `0ns` turns that bound off.

| Limit | Default | Set with | Past it |
|---|---|---|---|
| Idle: a wait for the next byte, a send that makes no progress, a kept-alive connection's wait for its next request | 30 s | `server_set_keepalive` (its idle timeout) | the wait fails; the connection closes |
| TLS handshake, as a whole | 30 s | `server_set_tls_handshake_timeout` | the connection closes |
| Request head, from its first byte | 30 s | `server_set_head_timeout` | `408`; the connection closes |
| Request body: the server's waiting, extended by one second per `min_rate` bytes received | 30 s and 500 bytes/s | `server_set_body_timeout` | `408`; the connection closes |
| The most of that extension a body keeps: the window over which the minimum rate is held, so a burst followed by a trickle below it is cut off within the window | 60 s | `server_set_body_rate_window` | `408`; the connection closes (HTTP/2: the stream is reset) |
| Body `request_body` buffers | 64 MiB | `server_set_max_body` | `413` (HTTP/2: the stream is reset) |
| Chunked body, read whole before the handler | 8 MiB, and never past the body limit | none | `413`; the connection closes |
| WebSocket message | 64 MiB | `server_set_ws_max_message`, `ws_set_max_message` | close `1009` |
| HTTP/2 streams on one connection | 100 | `server_set_h2` | the new stream is reset |
| HTTP/2 request bodies held on one connection | the body limit | `server_set_max_body` | the stream is refused (`REFUSED_STREAM`) |
| HTTP/2 header list | 32 KiB | none | `431` |
| HTTP/2 request, from its first HEADERS | the head and body budgets | as those | the stream is reset (`CANCEL`) |
| HTTP/2 connection with no stream open | the idle timeout | as that | `GOAWAY`; closed |
| HTTP/2 connection's age | 1 h | `server_set_h2_max_age` | graceful `GOAWAY`; closed when its streams are done |
| Connections the proxy event loop holds | half the process's open-file limit, less 64 | `server_set_loop_max_connections` | the connection that has waited longest with nothing of a request sent is closed; with none, the new one gets `503` |
| Idle keep-alive connections the worker path parks (waiting without a worker) | the process's open-file limit, less 64 | `server_set_park_max_connections` | the connection idle longest is closed |
| Connections from one client address, the worker path and the event loop together | off (0) | `server_set_max_connections_per_ip(server, n, ipv6_prefix)` | `503`; closed (over TLS, closed) |

The per-address limit is off by default on purpose: behind a load
balancer, a reverse proxy or a NAT every client arrives from one address,
and any default limit would refuse real traffic there (nginx's `limit_conn`
is opt-in for the same reason). Turn it on for a server that clients reach
directly. An IPv4 client counts by its address, an IPv6 client by its first
`ipv6_prefix` bits, 64 unless set: one host usually holds a whole /64 and
could otherwise open connections from every address in it.


The proxy event loop (Linux and macOS, for a server whose work is a
reverse proxy to plain upstreams) holds the same head, body and handshake
budgets as the worker path, by the clock, since it reads a request whole
before anything runs on it; a slow request gets the same `408`. Its idle
timer moves with every byte, as a receive timeout does, so before these
budgets a client that sent a byte just inside it held a slot for ever.


When the process runs out of descriptors, accept() fails with the
connection still queued and the listener still readable. The accept loops
then stop watching the listener for 100 ms, as nginx disables its accept
events, so the queued connection is served once a descriptor frees rather
than a core spinning on accept() until then. The reserve descriptor trick
(close a spare, accept, close the connection) was not taken: it refuses
clients that would have been served a moment later, and the connection
bounds keep exhaustion from being the steady state.

Fixed limits, which size buffers and have no setter: a request head
16 KiB (`431`), a request line 2 KiB (`414`), a header line 1 KiB and 50
headers (`431`).

The HTTP client has one limit of the same kind (`HttpClientLimits` in
`std/net/aether_http.h`):

| Limit | Default | Set with | Past it |
|---|---|---|---|
| A buffered response, head and body (a chunked body by its payload, its framing held to twice the limit); a streamed response's head | 64 MiB | `client.set_max_response(req, n)`, `client.set_default_max_response(n)`; `0` for none | the request fails: "response is larger than the client's limit of N bytes" |

A request's timeout (`client.set_timeout`) bounds the whole exchange, a
streamed response's head included. A response you want whole past 64 MiB
takes `set_max_response` with its size; one you can read in pieces takes
`set_stream`, which holds one window of the body at a time. The reverse
proxy gives each upstream fetch its own body cap as the limit.

`tests/integration/http_server_slow_clients` drives each time limit with a
client that keeps just inside the idle timeout, over plain and both TLS
backends; `http_server_body_limit`, `ws_receive_limits`,
`http_server_h2_limits` and `http_client_max_response` drive the rest.

## Performance tuning checklist

- TLS termination: `AETHER_HAS_OPENSSL` enables it; cert + key must
  be PEM. SNI / ALPN advertising for HTTP/2 lands in the follow-up
  HTTP/2 PR.
- Keep-alive: turn it on for any server fronting a chatty client
  (browsers, internal microservices). `max_requests` of 100-1000 +
  `idle_ms` of 30-60s is the standard tuning.
- Per-connection actor dispatch: only matters for keep-alive
  sessions and SSE/WebSocket. Default thread-pool path is fine for
  short-lived requests.
- gzip: turn on for text responses ≥ 1KB. Skip for already-compressed
  content (images, video), the middleware skips automatically based
  on the absence of the `Content-Encoding` header from the handler.
- Response transformer chain: keep transformers cheap. They run on
  every response; expensive transforms (template rendering, image
  manipulation) belong in route handlers, not transformers.
