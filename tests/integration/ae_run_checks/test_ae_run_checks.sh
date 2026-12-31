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

# The same source with one check, then none: each its own binary.
cat > one.ae <<'A'
struct Node { v: int }
main() {
    p = null as *Node
    try { println("${p.v}") } catch why { println(why) }
}
A
"$AE" run one.ae --null-check > raw 2>&1 || fail "ae run --null-check died" raw
if (ulimit -c 0; "$AE" run one.ae) > raw 2>&1; then
    grep -q null_pointer raw && fail "a plain ae run was given the checked binary" raw
fi
"$AE" run one.ae --null-check > raw 2>&1 || fail "ae run --null-check was given the plain binary" raw

"$AETHERC" probe.ae plain.c > log 2>&1 || fail "aetherc" log
grep -q 'AETHER_STACK_CHECK' plain.c && fail "a check without --stack-check"
echo "  [PASS] ae_run_checks: both checks under ae run, and the stack's in a closure"
