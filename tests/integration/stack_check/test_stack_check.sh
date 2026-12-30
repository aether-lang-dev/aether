#!/bin/sh
# `ae build --stack-check`: a recursion that never ends is a panic a `try`
# catches, with what each level held released, at -O2 and at -O0, on the
# first thread and on one with a small stack. Without the flag the generated
# C has no check.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
AETHERC="$ROOT/build/aetherc"
export AETHER_HOME="$ROOT"
. "$ROOT/tests/lib/same_bytes.sh"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP" || true' EXIT
fail() { echo "  [FAIL] stack_check: $1"; [ -n "$2" ] && sed 's/^/        /' "$2" | head -30; exit 1; }

cat > "$TMP/want" <<'W'
caught stack exhausted in wordy
caught stack exhausted in wordy
caught stack exhausted in wordy
caught a stack exhausted in ping or pong
bounded 2000
W
# A small stack for the first thread too, where the shell can set one that
# the system honours. ThreadSanitizer keeps a call stack of its own, of a
# fixed size and unchecked: a plain C recursion some 64,000 calls deep and
# more can crash it, and 8 MB is deeper than that here.
[ "$(uname -s 2>/dev/null)" = Linux ] && ulimit -s 2048

for opt in "" --quick; do
    "$AE" build "$SCRIPT_DIR/probe.ae" --stack-check $opt -o "$TMP/probe" > "$TMP/build.log" 2>&1 || fail "build $opt" "$TMP/build.log"
    "$TMP/probe" > "$TMP/raw" 2>&1 || fail "the program died ($opt)" "$TMP/raw"
    tr -d '\r' < "$TMP/raw" > "$TMP/got"
    same_bytes "$TMP/got" "$TMP/want" || fail "it printed ($opt)" "$TMP/got"
done

"$AETHERC" "$SCRIPT_DIR/probe.ae" "$TMP/plain.c" > "$TMP/build.log" 2>&1 || fail "aetherc" "$TMP/build.log"
grep -q 'AETHER_STACK_CHECK' "$TMP/plain.c" && fail "a check without --stack-check"

case "$(uname -s 2>/dev/null)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) ;;   # the host needs pthreads
    *)
        "$AE" build "$SCRIPT_DIR/probe.ae" --emit=lib --stack-check -o "$TMP/libprobe.so" > "$TMP/build.log" 2>&1 || fail "library build" "$TMP/build.log"
        "${CC:-cc}" -I"$ROOT/include" -I"$ROOT/runtime/actors" -I"$ROOT/runtime" "$SCRIPT_DIR/host.c" "$TMP/libprobe.so" -Wl,-rpath,"$TMP" -pthread -o "$TMP/host" > "$TMP/build.log" 2>&1 || fail "host build" "$TMP/build.log"
        "$TMP/host" > "$TMP/got" 2>&1 || fail "the host died" "$TMP/got"
        [ "$(grep -c '^outcome 1$' "$TMP/got")" = 3 ] || fail "the host printed" "$TMP/got"
        ;;
esac
echo "  [PASS] stack_check: endless recursion is a panic, on any thread"
