#!/bin/sh
# The HTTP server's monitor (#3131). The server prints nothing itself; what it
# has to say goes to the monitor the program chose. A foreground server with
# no monitor gets the console one (the banner), null_monitor silences it, and
# a program's own monitor replaces it. A background server, and a failed bind,
# put nothing on stdout: the bind's reason comes back in its error.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"

fail() { echo "  [FAIL] http_server_monitor: $1"; exit 1; }

# Build, then run: the build's output (a linker warning about a Homebrew dylib,
# say) is not the program's, and only the program's is under test. A build
# that fails shows its own output.
BUILD_DIR="$(mktemp -d)"; trap 'rm -rf "$BUILD_DIR"' EXIT
run() {
    _exe="$BUILD_DIR/$(basename "$2" .ae)"
    AETHER_HOME="$ROOT" "$AE" build "$SCRIPT_DIR/$2" -o "$_exe" >"$BUILD_DIR/build.log" 2>&1 \
        || { cat "$BUILD_DIR/build.log"; return 1; }
    MONITOR_MODE="$1" "$_exe" 2>&1
}

OUT="$(run - monitor.ae)" || { echo "$OUT"; fail "the monitor program failed"; }
[ "$OUT" = "MONITOR-OK" ] || { echo "$OUT"; fail "a background server or a failed bind printed something"; }

OUT="$(run default foreground.ae)" || { echo "$OUT"; fail "a foreground server failed"; }
echo "$OUT" | grep -q "^Server running at http://127.0.0.1:[0-9]" \
    || { echo "$OUT"; fail "a foreground server with no monitor printed no banner"; }

OUT="$(run null foreground.ae)" || { echo "$OUT"; fail "a server with null_monitor failed"; }
[ "$OUT" = "FG-DONE" ] || { echo "$OUT"; fail "null_monitor did not silence the server"; }

OUT="$(run own foreground.ae)" || { echo "$OUT"; fail "a server with its own monitor failed"; }
EXPECT="OWN listening on 127.0.0.1
OWN stopped
FG-DONE"
[ "$OUT" = "$EXPECT" ] || { echo "$OUT"; fail "the program's monitor did not replace the banner, or its events came out of order"; }

# A server with TLS: the banner names https (it said http:// for every
# server). The certificate is made with the openssl CLI; the server is the
# pure-Aether one, so this runs whether or not the build has OpenSSL.
if command -v openssl >/dev/null 2>&1; then
    . "$ROOT/tests/lib/test_openssl_conf.sh"
    test_openssl_conf "$BUILD_DIR"
    openssl ecparam -name prime256v1 -genkey -out "$BUILD_DIR/k.key" >/dev/null 2>&1 &&
    MSYS2_ARG_CONV_EXCL='/CN=' openssl req -x509 -new -key "$BUILD_DIR/k.key" \
        -out "$BUILD_DIR/k.pem" -days 2 -subj "/CN=localhost" >/dev/null 2>&1 \
        || fail "openssl could not make a certificate"
    CERT_PATH="$BUILD_DIR/k.pem"; KEY_PATH="$BUILD_DIR/k.key"; export CERT_PATH KEY_PATH
    OUT="$(run - tls_banner.ae)" || { echo "$OUT"; fail "a foreground TLS server failed"; }
    echo "$OUT" | grep -q "^Server running at https://127.0.0.1:[0-9]" \
        || { echo "$OUT"; fail "a TLS server's banner does not say https"; }
    echo "$OUT" | grep -q "^TLS-DONE$" || { echo "$OUT"; fail "the TLS server did not stop"; }
else
    echo "  [SKIP] http_server_monitor: no openssl CLI to make a certificate for the TLS banner"
fi

# Actor dispatch mode starts on a path of its own (POSIX-only); the monitor's
# events fire there too.
case "$(uname -s 2>/dev/null)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) ;;
    *)
        TMPDIR="$BUILD_DIR"
        AETHER_HOME="$ROOT" "$AE" build "$SCRIPT_DIR/actor_mode.ae" -o "$TMPDIR/actor_mode" \
            --extra "$SCRIPT_DIR/actor_shim.c" >"$TMPDIR/build.log" 2>&1 \
            || { cat "$TMPDIR/build.log"; fail "the actor-mode program did not build"; }
        OUT="$("$TMPDIR/actor_mode" 2>&1)" || { echo "$OUT"; fail "actor dispatch: the monitor's events did not fire"; }
        [ "$OUT" = "ACTOR-MONITOR-OK" ] || { echo "$OUT"; fail "actor dispatch printed something of its own"; }
        ;;
esac

echo "  [PASS] http_server_monitor: the server reports through its monitor, banner by default, silent on request"
