#!/bin/sh
# std.tcp: listen on one address, an ephemeral port read back, a pollable
# server handle, TCP_NODELAY (#2136).
#
# `tcp.listen` bound every interface and refused port 0; `accept` could
# only block, so a server with a stop flag had no way to stop (closing the
# listener from another thread does not wake `accept` on Linux); and
# TCP_NODELAY could not be set at all — `setsockopt` is already declared
# by the runtime's headers with the platform's signature, so an
# `extern setsockopt` of one's own is a conflicting declaration in the C.
# A loopback debugging channel needs all four.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
. "$ROOT/tests/lib/same_bytes.sh" || exit 1

if [ ! -x "$AE" ]; then
    echo "  [SKIP] tcp_listen_on: $AE not built"
    exit 0
fi

prepare_tmp() {
    tmp="$(mktemp -d)" || exit 1
    trap 'rm -rf "$tmp" || true' EXIT
}
prepare_tmp

# Do not use a path printed by a failed mktemp, even for cleanup.
if (mktemp() { echo "$tmp/unclaimed"; return 1; }; prepare_tmp); then
    echo "  [FAIL] tcp_listen_on: ignored temporary directory failure"
    exit 1
fi

cat > "$tmp/main.ae" <<'AE'
import std.tcp
import std.worker

// The serving side, on a worker thread: poll the listener with a bounded
// number of 50 ms waits instead of blocking in accept.
serve(job: ptr) -> ptr {
    srv = job
    spins = 0
    while spins < 200 {
        r = tcp.server_poll(srv, 50)
        if r == 1 {
            sock, aerr = tcp.accept(srv)
            if aerr == "" {
                nerr = tcp.set_nodelay(sock, true)
                line, rerr = tcp.read(sock, 64)
                _ = tcp.write(sock, "echo:${line}|nodelay=${nerr == ""}\n")
                _ = tcp.close(sock)
            }
            return null
        }
        spins = spins + 1
    }
    return null
}

main() {
    srv, err = tcp.listen_on("127.0.0.1", 0)
    if err != "" { println("listen: ${err}"); return 1 }
    port = tcp.server_port(srv)
    println("bound ${port > 0 && port < 65536}")
    // Nothing is connecting yet: the poll times out rather than blocking.
    println("idle ${tcp.server_poll(srv, 20)}")
    worker.run(|| { return serve(srv) }, |r: ptr| { })
    sock, cerr = tcp.connect("127.0.0.1", port)
    if cerr != "" { println("connect: ${cerr}"); return 1 }
    _ = tcp.write(sock, "hi")
    got, rerr = tcp.read(sock, 128)
    println(got)
    _ = tcp.close(sock)
    waited = 0
    while worker.pending() > 0 && waited < 5000 { _ = worker.drain(0); sleep(1); waited = waited + 1 }
    bad, berr = tcp.listen_on("not-an-address", 0)   // loopback-ok: refused before any bind
    println("bad ${bad == null} ${berr}")
    println("nullport ${tcp.server_port(null)} nullpoll ${tcp.server_poll(null, 1)}")
    _ = tcp.server_close(srv)
}
AE
# The echo already ends in a newline. println adds the next one.
cat > "$tmp/want" <<'EXPECTED'
bound true
idle 0
echo:hi|nodelay=true

bad true listen failed
nullport -1 nullpoll -1
EXPECTED

# Keep compiler diagnostics out of the protocol. Check both exits and
# normalize only CRLF, preserving empty lines and unexpected stderr.
check_probe() {
    "$1" >"$tmp/build.log" 2>&1 || { cat "$tmp/build.log" >&2; return 1; }
    "$2" >"$tmp/run.log" 2>&1 || { cat "$tmp/run.log" >&2; return 1; }
    sed "s/$(printf '\r')\$//" "$tmp/run.log" >"$tmp/got" || return 1
    same_bytes "$tmp/want" "$tmp/got" || { cat "$tmp/got" >&2; return 1; }
}

# Reproduce the two extra lines on Windows. The same noise from the
# program must still fail, as must a nonzero exit with correct output.
build_noise() { printf ' \r\n \r\n' >&2; }
expected_output() { cat "$tmp/want"; }
noisy_output() { build_noise; expected_output; }
failed_output() { expected_output; return 1; }
check_probe build_noise expected_output || exit 1
if check_probe build_noise noisy_output >/dev/null 2>&1 ||
   check_probe failed_output expected_output >/dev/null 2>&1 ||
   check_probe build_noise failed_output >/dev/null 2>&1; then
    echo "  [FAIL] tcp_listen_on: accepted extra output or a failed command"
    exit 1
fi

build_probe() { AETHER_HOME="$ROOT" "$AE" build "$tmp/main.ae" -o "$tmp/probe"; }
run_probe() { "$tmp/probe"; }
check_probe build_probe run_probe || { echo "  [FAIL] tcp_listen_on: build, run or output"; exit 1; }
echo "  [PASS] tcp_listen_on: loopback-only listen, ephemeral port read back, pollable listener, TCP_NODELAY"
exit 0
