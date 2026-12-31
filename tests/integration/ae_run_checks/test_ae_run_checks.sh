#!/bin/sh
# `ae run --stack-check --null-check`, as `ae build` takes them, and
# --stack-check in a closure's body, which had no check: a window's handler
# that calls itself without end ended the program. A run with the checks and
# one without do not share a cached binary.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
AETHERC="$ROOT/build/aetherc"
export AETHER_HOME="$ROOT"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP" || true' EXIT
export AETHER_CACHE_DIR="$TMP/cache"
fail() { echo "  [FAIL] ae_run_checks: $1"; [ -n "$2" ] && sed 's/^/        /' "$2" | head -30; exit 1; }

cp "$SCRIPT_DIR/probe.ae" "$TMP/probe.ae"
cd "$TMP" || fail "cd"

expected() {
    tr -d '\r' < "$1" > got
    grep -q '^stack exhausted in the closure at .*probe\.ae:10$' got &&
        grep -q '^stack exhausted in deeper$' got &&
        grep -q "^null_pointer: field 'v' reached through a null pointer at .*probe\.ae:14:" got &&
        [ "$(tail -1 got)" = "went on" ]
}

"$AE" run probe.ae --stack-check --null-check > raw 2>&1 || fail "ae run died" raw
expected raw || fail "ae run printed" raw
for opt in "" --quick; do
    "$AE" build probe.ae --stack-check --null-check $opt -o probe > log 2>&1 || fail "ae build $opt" log
    ./probe > raw 2>&1 || fail "the program died ($opt)" raw
    expected raw || fail "it printed ($opt)" raw
done

# The same source run plain, then with each check, then plain again: each
# of the first three adds a binary to the cache, and the last adds none. (Not told apart
# by reading through null in a plain run: UBSan reports it.)
cat > one.ae <<'A'
struct Node { v: int }
down(n: int) -> int { if n == 0 { return 0 } return down(n - 1) + 1 }
main() {
    p = heap.new(Node)
    p.v = down(3)
    println("${p.v}")
    heap.free(p)
}
A
binaries() { find "$AETHER_CACHE_DIR" -type f -size +8k | wc -l | tr -d ' '; }
held=$(binaries)
for opt in "" --null-check --stack-check again; do
    flag=$opt; [ "$opt" = again ] && flag=
    "$AE" run one.ae $flag > raw 2>&1 || fail "ae run one.ae $flag" raw
    [ "$(tr -d '\r' < raw)" = 3 ] || fail "ae run one.ae $flag printed" raw
    now=$(binaries)
    if [ "$opt" = again ]; then
        [ "$now" = "$held" ] || fail "a second plain ae run did not take the first's binary"
    else
        [ "$now" -gt "$held" ] || fail "ae run one.ae $flag took the binary of a run with other checks"
    fi
    held=$now
done

"$AETHERC" probe.ae plain.c > log 2>&1 || fail "aetherc" log
grep -q 'AETHER_STACK_CHECK' plain.c && fail "a check without --stack-check"
echo "  [PASS] ae_run_checks: both checks under ae run, and the stack's in a closure"
