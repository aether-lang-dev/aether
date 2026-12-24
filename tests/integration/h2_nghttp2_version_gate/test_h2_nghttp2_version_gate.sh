#!/bin/sh
# #3750: HTTP/2 against a libnghttp2 older than 1.61.0 is off by default,
# and a server opts in with http.server_allow_h2_older_nghttp2.
#
# The server sets nghttp2's flood limits on every session: the SETTINGS and
# PING ack limits (1.40.0), the rapid reset limit (1.60.0, CVE-2023-44487)
# and the CONTINUATION limit (1.61.0, CVE-2024-28182). Each is behind an
# `#if NGHTTP2_VERSION_NUM >=` of its release, so against an older
# libnghttp2 a session went without the ones it lacks and nothing said so.
# Now std/http/server/h2/aether_h2_gate.h decides, from the header the C
# compiles against: below 1.61.0, http.server_set_h2 refuses, naming the
# version found, the one needed and the call that opts in; once a server
# made that call (a distribution's library with the fixes backported), it
# serves HTTP/2 with the limits the library has. Without libnghttp2 HTTP/2
# stays unavailable, and the call says so.
#
# A stand-in nghttp2/nghttp2ver.h gives each version; no libnghttp2 needed.
# Pinned:
#   1. against 1.59.0 and 1.60.0, server_set_h2's answer without the opt-in
#      is the refusal naming the version, 1.61.0 and
#      http.server_allow_h2_older_nghttp2(server); with it, ""; the opt-in
#      answers "";
#   2. against 1.61.0 and 1.66.0, server_set_h2 needs no opt-in;
#   3. without libnghttp2, server_set_h2 and the opt-in both answer "HTTP/2
#      unavailable: built without libnghttp2";
#   4. the server's set_h2 and opt-in give the gate's answers, and the
#      session sets each limit under its release's version test; the
#      sources compile against a real libnghttp2 where pkg-config finds one;
#      both read the gate before their first test of AETHER_HAS_NGHTTP2.
# tests/regression/test_http_allow_h2_older_nghttp2.ae runs the calls.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
NAME=h2_nghttp2_version_gate
GATE="$ROOT/std/http/server/h2/aether_h2_gate.h"
H2C="$ROOT/std/http/server/h2/aether_h2.c"
SRVC="$ROOT/std/net/aether_http_server.c"
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi

[ -f "$GATE" ] || { echo "  [FAIL] $NAME: std/http/server/h2/aether_h2_gate.h is missing"; exit 1; }
CC=""
for c in "${CC_GATE:-cc}" gcc clang; do
    command -v "$c" >/dev/null 2>&1 && { CC="$c"; break; }
done
[ -n "$CC" ] || { echo "  [SKIP] $NAME: no C compiler"; exit 0; }

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
fails=0
fail() { echo "  [FAIL] $NAME: $1"; fails=$((fails + 1)); }

# stand_in <dir> <version> <hex>: a nghttp2ver.h of that version.
stand_in() {
    mkdir -p "$1/nghttp2"
    printf '#define NGHTTP2_VERSION "%s"\n#define NGHTTP2_VERSION_NUM %s\n' "$2" "$3" \
        > "$1/nghttp2/nghttp2ver.h"
}

# The gate's three answers, one per line: set_h2 without the opt-in, with
# it, and the opt-in itself.
cat > "$TMP/probe.c" <<'C'
#include "std/http/server/h2/aether_h2_gate.h"
#include <stdio.h>
int main(void) {
    printf("set=%s\n", aether_h2_gate_set(0));
    printf("set_allowed=%s\n", aether_h2_gate_set(1));
    printf("allow=%s\n", aether_h2_gate_allow_older());
    return 0;
}
C

# probe <label> <flags...>: the gate's answers, in $TMP/out_<label>.
probe() {
    label="$1"; shift
    if ! "$CC" -Wall -Werror "$@" -I"$ROOT" "$TMP/probe.c" -o "$TMP/probe_$label" \
            >"$TMP/cc_$label.log" 2>&1; then
        fail "the probe did not compile ($label)"; sed 's/^/        /' "$TMP/cc_$label.log" | head -5
        : > "$TMP/out_$label"; return
    fi
    "$TMP/probe_$label" | tr -d '\r' > "$TMP/out_$label"
}
answer() { sed -n "s/^$2=//p" "$TMP/out_$1"; }

UNAVAILABLE="HTTP/2 unavailable: built without libnghttp2"
for v in "1.59.0 0x013b00" "1.60.0 0x013c00"; do
    set -- $v
    stand_in "$TMP/v$1" "$1" "$2"
    probe "v$1" -DAETHER_HAS_NGHTTP2 -I"$TMP/v$1"
    got=$(answer "v$1" set)
    case "$got" in
        "HTTP/2 off: built against libnghttp2 $1, older than 1.61.0"*"call http.server_allow_h2_older_nghttp2(server) before http.server_set_h2"*) ;;
        *) fail "libnghttp2 $1 without the opt-in: '$got', expected the refusal naming $1, 1.61.0 and the call" ;;
    esac
    [ "$(answer "v$1" set_allowed)" = "" ] || fail "libnghttp2 $1 with the opt-in: '$(answer "v$1" set_allowed)', expected HTTP/2 on"
    [ "$(answer "v$1" allow)" = "" ] || fail "libnghttp2 $1: the opt-in answered '$(answer "v$1" allow)', expected \"\""
done
for v in "1.61.0 0x013d00" "1.66.0 0x014200"; do
    set -- $v
    stand_in "$TMP/v$1" "$1" "$2"
    probe "v$1" -DAETHER_HAS_NGHTTP2 -I"$TMP/v$1"
    [ "$(answer "v$1" set)" = "" ] || fail "libnghttp2 $1: '$(answer "v$1" set)', expected HTTP/2 on with no opt-in"
    [ "$(answer "v$1" allow)" = "" ] || fail "libnghttp2 $1: the opt-in answered '$(answer "v$1" allow)', expected \"\""
done
probe none
for k in set set_allowed allow; do
    [ "$(answer none $k)" = "$UNAVAILABLE" ] ||
        fail "without libnghttp2, $k: '$(answer none $k)', expected '$UNAVAILABLE'"
done

# The server answers with the gate, and the session sets what it has.
grep -q 'aether_h2_gate_set(server->h2_allow_older_nghttp2)' "$SRVC" ||
    fail "http_server_set_h2_raw does not ask the gate whether the server opted in"
grep -q 'aether_h2_gate_allow_older()' "$SRVC" ||
    fail "http_server_allow_h2_older_nghttp2_raw does not answer with the gate"
grep -q 'server->h2_allow_older_nghttp2 = 1;' "$SRVC" ||
    fail "http_server_allow_h2_older_nghttp2_raw does not record the opt-in"
for pair in "0x012800 nghttp2_option_set_max_outbound_ack(opt, 1000)" \
            "0x012800 nghttp2_option_set_max_settings(opt, 32)" \
            "0x013c00 nghttp2_option_set_stream_reset_rate_limit(opt, 1000, 33)" \
            "0x013d00 nghttp2_option_set_max_continuations(opt, 8)"; do
    hex="${pair%% *}"; call="${pair#* }"
    awk -v h="$hex" -v c="$call" '
        /^#if NGHTTP2_VERSION_NUM >= / { cur = $4 }
        /^#endif/ { cur = "" }
        index($0, c) { found = 1; if (cur == h) ok = 1 }
        END { exit !(found && ok) }' "$H2C" ||
        fail "aether_h2.c does not set $call under #if NGHTTP2_VERSION_NUM >= $hex"
done
for src in "$H2C" "$SRVC"; do
    gate_at=$(grep -n '#include ".*aether_h2_gate.h"' "$src" | head -1 | cut -d: -f1)
    use_at=$(grep -n 'AETHER_HAS_NGHTTP2' "$src" | grep -v '^[0-9]*:[[:space:]]*\*' | grep -v '^[0-9]*:#include' |
             head -1 | cut -d: -f1)
    if [ -z "$gate_at" ] || { [ -n "$use_at" ] && [ "$gate_at" -gt "$use_at" ]; }; then
        fail "$(basename "$src") tests AETHER_HAS_NGHTTP2 before it reads aether_h2_gate.h"
    fi
done
if [ -x "$AE" ] && pkg-config --exists libnghttp2 2>/dev/null; then
    cflags=$(AETHER_HOME="$ROOT" "$AE" cflags --cflags --cc "$CC" 2>/dev/null)
    for src in "$H2C" "$SRVC"; do
        # shellcheck disable=SC2086
        "$CC" -fsyntax-only -DAETHER_HAS_NGHTTP2 $(pkg-config --cflags libnghttp2) $cflags "$src" \
            >"$TMP/real.log" 2>&1 ||
            { fail "$(basename "$src") does not compile against libnghttp2 $(pkg-config --modversion libnghttp2)"
              grep -E 'error' "$TMP/real.log" | head -5 | sed 's/^/        /'; }
    done
fi

[ "$fails" = 0 ] || exit 1
echo "  [PASS] $NAME: below libnghttp2 1.61.0 HTTP/2 is off until a server opts in; without it, unavailable"
exit 0
