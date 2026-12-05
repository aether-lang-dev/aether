#!/usr/bin/env bash
# http.set_tls_key_exchange_policy on the OpenSSL backend.
#
# An OpenSSL TLS server and client, each under the policy in its KX (0 any,
# 1 PQ, 2 PQ1024). The policy is applied to each connection, so what is
# checked depends on whether the linked OpenSSL has ML-KEM (3.5 or later):
#
#   either:      any/any connects (the default is unchanged).
#   no ML-KEM:   a client under PQ or PQ1024 is refused before it connects,
#                with why; a server under PQ refuses an any client (and the
#                client lives to report it: no SIGPIPE). A policy
#                is never quietly dropped.
#   ML-KEM:      PQ/PQ, PQ1024/PQ (the PQ server's groups include
#                ML-KEM-1024) and PQ1024/PQ1024 connect; a PQ1024 server
#                turns away an any client, whose default groups hold no
#                ML-KEM-1024. (A PQ1024 client to an any server is not
#                asserted: it connects only if OpenSSL's default groups name
#                an ML-KEM-1024 one, which 3.5's do not.)
#
# Skips without openssl on PATH or without OpenSSL in the build.

case "$(uname -s 2>/dev/null)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT)
        echo "  [SKIP-WIN] http_tls_kx_policy — TLS code is platform-independent; covered by POSIX matrix"
        exit 0
        ;;
esac

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
. "$ROOT/tests/lib/wait_port.sh"
. "$ROOT/tests/lib/server_jobs.sh"
AE="$ROOT/build/ae"

if ! command -v openssl >/dev/null 2>&1; then
    echo "  [SKIP] openssl not on PATH"
    exit 0
fi

TMPDIR="$(mktemp -d)"
SRV_PID=""
cleanup() {
    stop_server "$SRV_PID"
    rm -rf "$TMPDIR"
}
trap cleanup EXIT

CA="$TMPDIR/ca.pem"; CAKEY="$TMPDIR/ca.key"; CERT="$TMPDIR/leaf.pem"; KEY="$TMPDIR/leaf.key"
openssl req -x509 -newkey rsa:2048 -keyout "$CAKEY" -out "$CA" -days 1 -nodes \
    -subj "/CN=Aether KX Test CA" 2>/dev/null &&
openssl req -newkey rsa:2048 -keyout "$KEY" -out "$TMPDIR/leaf.csr" -nodes \
    -subj "/CN=127.0.0.1" 2>/dev/null &&
printf 'subjectAltName=IP:127.0.0.1\n' > "$TMPDIR/ext.cnf" &&
openssl x509 -req -in "$TMPDIR/leaf.csr" -CA "$CA" -CAkey "$CAKEY" -CAcreateserial \
    -out "$CERT" -days 1 -sha256 -extfile "$TMPDIR/ext.cnf" 2>/dev/null ||
    { echo "  [SKIP] openssl could not make the test certificates"; exit 0; }

# Does the OpenSSL the build links have ML-KEM? Asked of the build, not the CLI
# (they can differ): a PQ client against a PQ server connects only if it does.
pass=0; fail=0

start_server() {   # <kx>
    stop_server "$SRV_PID"; SRV_PID=""
    : > "$TMPDIR/srv.log"
    AETHER_HOME="$ROOT" KX="$1" CERT_PATH="$CERT" KEY_PATH="$KEY" \
        "$AE" run "$SCRIPT_DIR/server.ae" >"$TMPDIR/srv.log" 2>&1 &
    SRV_PID=$!
    deadline=$(($(date +%s) + 120))
    while [ "$(date +%s)" -lt "$deadline" ]; do
        grep -q "READY\|SKIP\|FAIL" "$TMPDIR/srv.log" 2>/dev/null && break
        kill -0 "$SRV_PID" 2>/dev/null || break
        sleep 0.1
    done
    if grep -q "SKIP\|TLS unavailable" "$TMPDIR/srv.log"; then
        echo "  [SKIP] build has no OpenSSL TLS server: $(head -1 "$TMPDIR/srv.log")"
        exit 0
    fi
    if ! grep -q READY "$TMPDIR/srv.log"; then
        echo "  [FAIL] server (KX=$1) never reported READY:"; head -10 "$TMPDIR/srv.log"
        exit 1
    fi
    PORT=$(read_ready_port "$TMPDIR/srv.log") || exit 1
    wait_port "$PORT" || exit 1
}

client() {   # <kx> -> "STATUS n" / "ERR why"
    AETHER_HOME="$ROOT" KX="$1" CA_PATH="$CA" AE_TEST_PORT="$PORT" \
        "$AE" run "$SCRIPT_DIR/client.ae" 2>&1 | grep -E '^(STATUS|ERR|FAIL|SKIP)' | head -1
}

check() {   # <name> <got> <want: ok|refused|refused-mlkem>
    case "$3" in
        ok)      case "$2" in "STATUS 200") r=1 ;; *) r=0 ;; esac ;;
        refused) case "$2" in ERR*) r=1 ;; *) r=0 ;; esac ;;
        refused-mlkem) case "$2" in *"ERR "*"OpenSSL 3.5"*) r=1 ;; *) r=0 ;; esac ;;
    esac
    if [ "$r" = 1 ]; then echo "  [PASS] $1"; pass=$((pass + 1))
    else echo "  [FAIL] $1: got '$2', want $3"; fail=$((fail + 1)); fi
}

start_server 0
check "any client, any server: connects" "$(client 0)" ok
got_pq=$(client 1)
case "$got_pq" in
    SKIP*) echo "  [SKIP] $got_pq"; exit 0 ;;
esac

if [ "$got_pq" = "STATUS 200" ]; then
    echo "  (the linked OpenSSL has ML-KEM)"
    start_server 1
    check "PQ client, PQ server: connects" "$(client 1)" ok
    check "PQ1024 client, PQ server: connects over ML-KEM-1024" "$(client 2)" ok
    start_server 2
    check "PQ1024 client, PQ1024 server: connects" "$(client 2)" ok
    check "any client, PQ1024 server: turned away" "$(client 0)" refused
else
    echo "  (the linked OpenSSL has no ML-KEM)"
    check "PQ client: refused, with why" "$got_pq" refused-mlkem
    check "PQ1024 client: refused, with why" "$(client 2)" refused-mlkem
    start_server 1
    check "any client, PQ server: refused" "$(client 0)" refused
fi

echo "http_tls_kx_policy: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
