#!/bin/sh
# #3750: HTTP/2 is built only against libnghttp2 1.61.0 or newer.
#
# The server sets nghttp2's flood limits on every session: the SETTINGS and
# PING ack limits (1.40.0), the rapid reset limit (1.60.0, CVE-2023-44487)
# and the CONTINUATION limit (1.61.0, CVE-2024-28182). Each was behind an
# `#if NGHTTP2_VERSION_NUM >=` of its release, so a build against an older
# libnghttp2 compiled without it and said nothing. Now
# std/http/server/h2/aether_h2_gate.h takes AETHER_HAS_NGHTTP2 back below
# 1.61.0, read from the header the C compiles against, and HTTP/2 reports
# itself unavailable, naming the version found and the one needed, as it
# does without libnghttp2.
#
# A stand-in nghttp2/nghttp2ver.h gives each version; no libnghttp2 needed.
# Pinned:
#   1. 1.59.0 and 1.60.0 make HTTP/2 unavailable, the message naming the
#      version and 1.61.0; 1.61.0 and 1.66.0 build it; with no
#      AETHER_HAS_NGHTTP2 the message is the one without libnghttp2;
#   2. aether_h2.c and aether_http_server.c compile against the stand-in
#      1.59.0 header with no nghttp2.h (their HTTP/2 left out), and against
#      a real libnghttp2 of 1.61.0 or newer when pkg-config finds one;
#   3. aether_h2.c sets all four limits with no version test left, and both
#      files read the gate before their first test of AETHER_HAS_NGHTTP2;
#      the server returns the gate's message.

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

cat > "$TMP/probe.c" <<'C'
#include "std/http/server/h2/aether_h2_gate.h"
#include <stdio.h>
int main(void) {
#ifdef AETHER_HAS_NGHTTP2
    puts("BUILT");
#else
    puts(AETHER_H2_UNAVAILABLE);
#endif
    return 0;
}
C

# probe <label> <flags...>: what the gate decides, printed.
probe() {
    label="$1"; shift
    if ! "$CC" "$@" -I"$ROOT" "$TMP/probe.c" -o "$TMP/probe_$label" >"$TMP/cc_$label.log" 2>&1; then
        fail "the probe did not compile ($label)"; sed 's/^/        /' "$TMP/cc_$label.log" | head -5
        echo ""; return
    fi
    "$TMP/probe_$label" | tr -d '\r'
}

for v in "1.59.0 0x013b00" "1.60.0 0x013c00"; do
    set -- $v
    stand_in "$TMP/v$1" "$1" "$2"
    out=$(probe "v$1" -DAETHER_HAS_NGHTTP2 -I"$TMP/v$1")
    case "$out" in
        "HTTP/2 unavailable: built against libnghttp2 $1, and HTTP/2 needs 1.61.0 or newer"*) ;;
        *) fail "libnghttp2 $1: '$out', expected HTTP/2 unavailable naming $1 and 1.61.0" ;;
    esac
done
for v in "1.61.0 0x013d00" "1.66.0 0x014200"; do
    set -- $v
    stand_in "$TMP/v$1" "$1" "$2"
    out=$(probe "v$1" -DAETHER_HAS_NGHTTP2 -I"$TMP/v$1")
    [ "$out" = BUILT ] || fail "libnghttp2 $1: '$out', expected HTTP/2 built"
done
out=$(probe none)
[ "$out" = "HTTP/2 unavailable: built without libnghttp2" ] ||
    fail "without libnghttp2: '$out', expected the message without libnghttp2"

# The real sources against the stand-in 1.59.0, with no nghttp2.h on the
# path: their HTTP/2 must be left out whole.
if [ -x "$AE" ]; then
    cflags=$(AETHER_HOME="$ROOT" "$AE" cflags --cflags 2>/dev/null)
    for src in "$H2C" "$SRVC"; do
        # shellcheck disable=SC2086
        "$CC" -fsyntax-only -DAETHER_HAS_NGHTTP2 -I"$TMP/v1.59.0" $cflags "$src" \
            >"$TMP/old.log" 2>&1 ||
            { fail "$(basename "$src") does not compile against libnghttp2 1.59.0's header"
              grep -E 'error' "$TMP/old.log" | head -5 | sed 's/^/        /'; }
    done
    if pkg-config --atleast-version=1.61.0 libnghttp2 2>/dev/null; then
        # shellcheck disable=SC2086
        "$CC" -fsyntax-only -DAETHER_HAS_NGHTTP2 $(pkg-config --cflags libnghttp2) $cflags "$H2C" \
            >"$TMP/new.log" 2>&1 ||
            { fail "aether_h2.c does not compile against libnghttp2 $(pkg-config --modversion libnghttp2)"
              grep -E 'error' "$TMP/new.log" | head -5 | sed 's/^/        /'; }
    fi
fi

# The limits are set with no version test, and the gate comes first.
grep -q "NGHTTP2_VERSION_NUM" "$H2C" && fail "aether_h2.c still tests NGHTTP2_VERSION_NUM"
for opt in "nghttp2_option_set_max_outbound_ack(opt, 1000)" "nghttp2_option_set_max_settings(opt, 32)" \
           "nghttp2_option_set_stream_reset_rate_limit(opt, 1000, 33)" "nghttp2_option_set_max_continuations(opt, 8)"; do
    grep -qF "$opt" "$H2C" || fail "aether_h2.c does not set $opt"
done
for src in "$H2C" "$SRVC"; do
    gate_at=$(grep -n '#include ".*aether_h2_gate.h"' "$src" | head -1 | cut -d: -f1)
    use_at=$(grep -n 'AETHER_HAS_NGHTTP2' "$src" | grep -v '^[0-9]*:[[:space:]]*\*' | grep -v '^[0-9]*:#include' |
             head -1 | cut -d: -f1)
    if [ -z "$gate_at" ] || { [ -n "$use_at" ] && [ "$gate_at" -gt "$use_at" ]; }; then
        fail "$(basename "$src") tests AETHER_HAS_NGHTTP2 before it reads aether_h2_gate.h"
    fi
done
grep -q '"HTTP/2 unavailable: built without libnghttp2"' "$SRVC" &&
    fail "aether_http_server.c returns its own message, not the gate's AETHER_H2_UNAVAILABLE"

[ "$fails" = 0 ] || exit 1
echo "  [PASS] $NAME: HTTP/2 only against libnghttp2 1.61.0 or newer; older names its version"
exit 0
