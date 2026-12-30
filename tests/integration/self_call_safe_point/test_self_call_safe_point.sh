#!/bin/sh
# A function that ends in a call of itself is a loop once the C compiler has
# seen it: it uses no stack and may never return. It has the check a loop
# head has: a library call's deadline ends it, and `aetherc --preempt`
# yields in it. A function that calls itself twice a level has none.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
AETHERC="$ROOT/build/aetherc"
export AETHER_HOME="$ROOT"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP" || true' EXIT
fail() { echo "  [FAIL] self_call_safe_point: $1"; [ -n "$2" ] && sed 's/^/        /' "$2" | head -30; exit 1; }

# The definition of $1 (its own body, where it has one) in $2 has $3 lines
# with $4.
has() {
    n=$(awk -v f="$1__aether_body(" '
        index($0, f) && /\{$/ { on = 1 }
        on { print }
        on && /^}/ { exit }' "$2" | grep -c "$4")
    [ "$n" = "$3" ] || fail "$1 has $n of $4, not $3"
}

"$AETHERC" --preempt "$SCRIPT_DIR/spin.ae" "$TMP/p.c" > "$TMP/log" 2>&1 || fail "aetherc --preempt" "$TMP/log"
for f in round_again count_up last_statement either; do has $f "$TMP/p.c" 1 sched_yield; done
has fib "$TMP/p.c" 0 sched_yield
"$AETHERC" "$SCRIPT_DIR/spin.ae" "$TMP/e.c" > "$TMP/log" 2>&1 || fail "aetherc" "$TMP/log"
grep -q 'aether_exec_poll\|_aether_reductions' "$TMP/e.c" && fail "a plain program has the check"

case "$(uname -s 2>/dev/null)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) lib="$TMP/spin.dll"; exe=.exe ;;
    Darwin) lib="$TMP/libspin.dylib"; exe= ;;
    *) lib="$TMP/libspin.so"; exe= ;;
esac
"$AE" build "$SCRIPT_DIR/spin.ae" --emit=lib -o "$lib" > "$TMP/log" 2>&1 || fail "library build" "$TMP/log"
"${CC:-cc}" -I"$ROOT/include" -I"$ROOT/runtime/actors" -I"$ROOT/runtime" "$SCRIPT_DIR/host.c" "$lib" -Wl,-rpath,"$TMP" -o "$TMP/host$exe" > "$TMP/log" 2>&1 || fail "host build" "$TMP/log"
# A call its deadline does not end never returns: the suite's own time limit
# for a test is what stops it then.
"$TMP/host$exe" > "$TMP/raw" 2>&1 || fail "the host failed" "$TMP/raw"
tr -d '\r' < "$TMP/raw" > "$TMP/got"
[ "$(tr '\n' ' ' < "$TMP/got")" = "tail 1 either 1 last 1 fib 6765 " ] || fail "the host printed" "$TMP/got"
echo "  [PASS] self_call_safe_point: a deadline ends a function that calls itself for ever"
