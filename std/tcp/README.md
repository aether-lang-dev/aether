# std.tcp

TCP sockets: connect, listen, accept, read, write.

Every call returns an error string rather than throwing. On a socket that is
the right shape (a peer closing mid-write is a normal Tuesday, not an
exceptional condition), but it does mean the error has to be checked at every
step, because a failed connect returns a handle you must not then use.

The example **compiles but is not run** in CI: it needs a peer on the network,
and a documentation example should not require one to be checked.

```aether
import std.tcp

main() {
    conn, err = tcp.connect("example.com", 80)
    if err != "" {
        println("connect failed: ${err}")
        return
    }

    _n, werr = tcp.write(conn, "GET / HTTP/1.0\r\n\r\n")
    if werr != "" {
        println("write failed: ${werr}")
        tcp.close(conn)
        return
    }

    body, rerr = tcp.read(conn, 1024)
    if rerr != "" {
        println("read failed: ${rerr}")
    } else {
        println(body)
    }

    tcp.close(conn)
}
```

Every write and read may transfer **fewer bytes than asked**, which is TCP
working as designed rather than an error: each is one `send(2)` or `recv(2)`,
and returns the count it moved. A send comes back short when the socket's
30 s send timeout expires while the peer reads slowly, or a signal cuts it
short. `write_all(sock, s)` sends a whole `byte[]` slice, as many sends as it
takes, and returns `(s.len, "")` or the bytes sent with `"send failed"` (#3108);
a read loops on the rest until the full count is in or the connection dies.

## Binary data in `byte[]` slices

`write_slice(sock, s)` sends a `byte[]` slice's bytes as they are, zero bytes
included: the length travels with the slice. `read_into(sock, buf)` receives
into a caller-owned slice, allocating nothing, and returns `(n, err)` with the
data in `buf[0..n]`; it never writes past `buf.len`. Both may be short, so
the loops take the rest as a sub-slice. A quiet peer is `"timeout"` (retry or
`poll`, as with `read_n`), a closed one `"connection closed or receive
failed"`. An empty receive slice returns `"receive buffer is empty"` without
reading, and a slice with no bound (`p as byte[]`, `.len` -1) panics.

```aether,fragment
// Send all of `frame`, then read exactly `want` bytes into `buf`.
sent, werr = tcp.write_all(sock, frame)
got = 0
while got < want {
    n, err = tcp.read_into(sock, buf[got..want])
    if err != "" { break }          // "timeout": poll and retry; else closed
    got = got + n
}
```

`poll` reports readability without blocking, which is how one thread services
several sockets. For an HTTP server rather than raw sockets, use
`std.http.server`, which handles keep-alive, parsing and connection parking
already.

## Serving on one address, without blocking in accept

`listen(port)` binds every interface. A debugging or control channel with no
authentication must bind the loopback address and nothing else:
`listen_on("127.0.0.1", port)`. Port `0` asks the OS for an ephemeral port;
`server_port(srv)` reads back the one it chose, so a tool that starts a
process can ask it which port it got.

`accept` blocks, and closing the listener from another thread does not wake it
on Linux. A serving loop that has to stop polls the listener instead:
`server_poll(srv, 50)` returns `1` when a connection is waiting (so `accept`
will not block), `0` on timeout, `-1` on a null handle: check the stop flag
between polls. `set_nodelay(sock, true)` turns on `TCP_NODELAY` for
request/response lines (the runtime's headers already declare `setsockopt`
with the platform's signature, so it cannot be declared from Aether).
`set_read_buffer(sock, bytes)` sets the socket's receive buffer
(`SO_RCVBUF`), which asks the kernel not to grow it by itself while data
arrives, read or not. On a connected socket the window advertised when the
connection opened still stands, so a client that has to take little while
it does not read (a test of a server's send timeout, say) connects with
`connect_buffered(host, port, bytes)` instead, which sets the buffer before
the connection is made (#3338). The size is a request a kernel may round
up: macOS holds about 300 KB for a 16 KB request on loopback.
`available(sock)` says how many bytes are waiting in the socket's receive
buffer, readable without blocking (`FIONREAD`).
`connect_timeout(host, port, timeout_ms)` is `connect` held to a budget:
an address that drops the SYN (a firewalled port, a host that is down)
returns `(null, "connect timeout")` after `timeout_ms` instead of after the
kernel's own retry schedule, 75 s on macOS and about two minutes on Linux.
The budget covers every address the host resolves to.
`shutdown_write(sock)` ends this side's writing and keeps reading, for a
request that ends where the writing does; the peer reads to the end and
answers. The other way round, a read that reaches the end of what the peer
sent (`"connection closed or receive failed"`) ends the reads only: a write
after it still goes, and fails once the peer has closed for good.
`close_drained(sock)` closes once what the peer already sent is read and
dropped (at most 256 KiB, 5 ms for each more to arrive). A socket closed with
bytes unread ends with a reset, and a peer that gets one may discard what it
had not read yet, such as an alert just sent (#3465). A plain close is
`tcp_close`. `close_reset(sock)` closes with a reset instead (`SO_LINGER` on,
timeout 0): the peer's next read or write fails with "connection reset" and
anything still queued to send is dropped, on every platform (closing with
bytes unread resets on Linux, macOS and Windows but not on FreeBSD). For a
test peer that must fail a connection the hard way.

```aether,fragment
srv, err = tcp.listen_on("127.0.0.1", 0)
port = tcp.server_port(srv)
while !stopping {
    if tcp.server_poll(srv, 50) == 1 {
        sock, aerr = tcp.accept(srv)
        _ = tcp.set_nodelay(sock, true)
        // ... read a line, answer, close
    }
}
```

## Unix-domain sockets

`connect_unix(path)` connects to the stream socket file at `path`, a local
daemon's API socket such as Docker's `/var/run/docker.sock` or Podman's, and
returns the same handle `connect` does: every read, write, poll and close
above works on it (`set_nodelay` does not; there is no TCP). Errors name the
path: `no such socket`, `connection refused: nothing is listening on the
socket`, `permission denied`. A path longer than `sockaddr_un` holds (103
bytes on macOS and the BSDs, 107 on Linux and Windows) is refused rather
than truncated, since a truncated path names another file.

`listen_unix(path)` creates the socket file and listens on it: `accept`,
`server_poll` and `server_fd` work as for a TCP listener, `server_port` is
-1, and `tcp_server_close` removes the file. A file already at the path is
`address in use`; removing a stale one is the caller's call, never this
module's.

In a `sandbox.enforce` block, a connect needs `fs_write` on the path (the
kernel's own rule: connecting to a Unix socket takes write permission on its
file; the path is resolved, symlinks followed, as every fs check is), and a
listen needs `tcp_listen` as well. The `LD_PRELOAD` layer does not check
`AF_UNIX` connects, which libc makes on its own (nscd, syslog).

The descriptor inside is an ordinary connected `AF_UNIX` stream socket, so
`std.ipc`'s `send_fd` / `recv_fd` / `write_frame` work on `tcp.fd(sock)` to
pass open files to or from a daemon; `os.socketpair` is the unnamed twin, for
two ends in one process tree with no path at all.

Windows has `AF_UNIX` from Windows 10 1803; on an older one (and under Wine)
both calls say `Unix-domain sockets are not supported on this Windows`.

For HTTP over a Unix socket, `std.http.client`'s `set_unix_socket` sends a
request there instead of dialling the URL's host:

```aether,fragment
req = client.request("GET", "http://localhost/v1.41/containers/c1/logs?follow=1&stdout=1")
client.set_unix_socket(req, "/var/run/docker.sock")
client.set_timeout(req, 0ns)                 // a followed log can go quiet
resp, err = client.send_stream(req)
client.request_free(req)
if err != "" { println("engine: ${err}"); return }
going = 1
while going == 1 {
    chunk = client.response_read(resp, 65536)    // each chunk as it arrives
    if string.length(chunk) == 0 { going = 0 } else { print(chunk) }
}
client.response_free(resp)
```

## Writing without waiting on the peer

`write`, `write_n` and `write_all` wait for room in the socket's send
buffer, up to the 30 s send timeout for each send, so a server answering
on a thread that must not wait (a UI thread) stalls while a client that sent
a request does not read the answer. `write_some(sock, s)` sends what the
socket takes now of a `byte[]` slice and returns at once: `(n, "")` with
`n` from 0 (the buffer is full) to `s.len`, or `(0, "send failed")` when the
connection has failed. `wait_writable(sock, timeout_ms)` is `poll`'s twin
for the write side: `(true, "")` when there is room (or the connection has
failed, which the next `write_some` reports), `(false, "")` on a timeout.

```aether,fragment
// From a UI tick: send what fits of `answer[sent..]`, come back for the
// rest on the next tick, and give up on a client that takes nothing for 5 s.
n, err = tcp.write_some(sock, answer[sent..answer.len])
if err != "" { drop(sock) }
sent = sent + n
```

Linux and FreeBSD send with `MSG_DONTWAIT`. macOS sends what fits and then
waits for the rest even with that flag, and NetBSD ignores it on a TCP
socket, so there, and on Windows, the socket is non-blocking for the one
send and put back (blocking, on Windows, which cannot read the mode back).
Do not send on the same socket from another thread at the same time.

## One deadline for a whole conversation, and cancellation

A per-call timeout bounds each read, so a peer that trickles a byte just
inside it holds a connection for as long as it likes. A **deadline** is one
absolute time on the monotonic clock (`os.now_monotonic_ms`) that covers the
dial and every read and write after it, however many calls they take; a
**cancel handle** is something another thread trips to wake a connection
blocked in any of them, at once. Both belong to one connection and are
passed explicitly ([design](../../docs/design/tcp-tls-deadlines-and-cancellation.md)).

```aether,fragment
c, cerr = tcp.cancel_new()
due = os.now_monotonic_ms() + 10000          // ten seconds for everything
sock, err = tcp.connect_until("192.0.2.7", 8080, due, c)
if err == tcp.DEADLINE_EXCEEDED { println("no connection within 10 s") }
// ... reads and writes on sock end by `due`, or when any thread calls tcp.cancel(c):
data, n, rerr = tcp.read_n(sock, 4096)
if rerr == tcp.CANCELLED { println("cancelled") }
tcp.close(sock)                               // the owner closes, always
tcp.cancel_free(c)                            // the creator's reference
```

`set_deadline(sock, due_ms, cancel)` binds them to a socket made any other
way (an adopted descriptor, an accepted connection) and clears `stopped`.
`read`, `read_n`, `read_into` and every `write` end with `DEADLINE_EXCEEDED`
or `CANCELLED` (exact strings, distinct from `"timeout"` and from a close),
and `stopped(sock)` says which ended the last one. Both are sticky. Neither
closes the socket: it stays its owner's to close, so a cancel racing a
close never closes a descriptor number the system has handed to something
else. The handle is counted: a bound socket keeps it alive until closed, so
`cancel_free` while a connection is open is safe. Every other thread
that may trip it holds a reference of its own: `cancel_retain(c)` before
it is handed `c`, and its own `cancel_free(c)` once it can no longer trip
it, so no trip can meet the close of the handle's descriptors. `poll`, `poll2`, `wait_writable` and `server_poll`
take their own timeout and do not consult the deadline; name resolution in
`connect_until` is checked before and after, not interrupted, so a numeric
address is the wholly bounded dial. The TLS client takes the same pair
(`tls13_client.connect_psk(..., due_ms: due, cancel: c)`,
`conn_set_deadline`).

## Exports

`connect_until`, `set_deadline`, `deadline`, `stopped`, `cancel_new`, `cancel`, `cancelled`, `cancel_retain`, `cancel_free`, `DEADLINE_EXCEEDED`, `CANCELLED`,
`connect`, `connect_buffered`, `connect_timeout`, `connect_unix`, `listen`, `listen_on`, `listen_unix`, `accept`, `available`, `read`, `read_n`, `read_into`,
`write`, `write_n`, `write_slice`, `write_all`, `write_some`, `poll`, `poll2`, `wait_writable`, `server_poll`, `server_port`, `set_nodelay`,
`set_read_buffer`, `fd`, `server_fd`, `close_drained`, `close_reset`, `shutdown_write`, `tcp_close`, `tcp_server_close`.
