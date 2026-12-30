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
. "$ROOT/tests/lib/sweep_timeout.sh"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP" || true' EXIT
fail() { echo "  [FAIL] stack_check: $1"; [ -n "$2" ] && sed 's/^/        /' "$2" | head -30; exit 1; }

cat > "$TMP/want" <<'W'
caught stack exhausted in wordy
caught stack exhausted in wordy
caught stack exhausted in wordy
caught a stack exhausted in ping or pong
caught stack exhausted in again
caught stack exhausted in deeper
caught a stack exhausted in through or other
caught 1000 from the bottom
bounded 2000
W
# Runs a program on a small stack where the shell can set one that the
# system honours. ThreadSanitizer keeps a call stack of its own, of 65,536
# calls and unchecked: a plain C recursion deeper than that can crash it, and
# the smallest frames here are 32 bytes under it. The bound is for a recursion that
# became a loop, which would never end.
sweep_timeout_bound bound "$ROOT" 240
on_small_stack() (
    [ "$(uname -s 2>/dev/null)" = Linux ] && ulimit -s 1024
    $bound "$1"
)

for opt in "" --quick; do
    "$AE" build "$SCRIPT_DIR/probe.ae" --stack-check $opt -o "$TMP/probe" > "$TMP/build.log" 2>&1 || fail "build $opt" "$TMP/build.log"
    on_small_stack "$TMP/probe" > "$TMP/raw" 2>&1 || fail "the program died or never ended ($opt)" "$TMP/raw"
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
        on_small_stack "$TMP/host" > "$TMP/got" 2>&1 || fail "the host died" "$TMP/got"
        [ "$(grep -c '^outcome 1$' "$TMP/got")" = 3 ] || fail "the host printed" "$TMP/got"
        ;;
esac
echo "  [PASS] stack_check: endless recursion is a panic, on any thread"
