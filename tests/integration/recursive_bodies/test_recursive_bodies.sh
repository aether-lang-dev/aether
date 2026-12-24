#!/bin/sh
# #4187: a function that calls itself and has an external symbol is emitted
# as a static body the calls in the unit name, and its symbol, which calls
# that body. C then optimises the recursion as it does any private function's.
#
#   1. The generated C divides fib, total, stars and pair so, and not a
#      function that does not call itself, a clause set, a module's function
#      (static already), nor anything under --units.
#   2. The program gives the same output optimised, unoptimised and in units,
#      with C calling fib by its name in each.

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
AETHERC="$ROOT/build/aetherc"
. "$ROOT/tests/lib/same_bytes.sh"

TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR" || true' EXIT

fail() {
    echo "  [FAIL] recursive_bodies: $1"
    [ -z "$2" ] || head -20 "$2"
    exit 1
}

cd "$SCRIPT_DIR"

"$AETHERC" main.ae "$TMPDIR/one.c" >"$TMPDIR/log" 2>&1 || fail "aetherc failed" "$TMPDIR/log"
"$AETHERC" --units=2 main.ae "$TMPDIR/two.c" >"$TMPDIR/log" 2>&1 || fail "aetherc --units=2 failed" "$TMPDIR/log"

for fn in fib total stars pair; do
    grep -q "^AETHER_OWN_BODY .*${fn}__aether_body(.*{" "$TMPDIR/one.c" || fail "$fn has no body of its own"
done
for fn in fact twice apply walker_depth; do
    if grep -q "${fn}__aether_body" "$TMPDIR/one.c"; then fail "$fn should be one function"; fi
done
if grep -q "__aether_body" "$TMPDIR/two.c"; then fail "a body private to one unit under --units"; fi

cat > "$TMPDIR/want" <<'EOF'
6765 10 ***** 55 89 120
8 55 6 144
EOF

n=0
for flags in "" "--quick" "--units=2"; do
    n=$((n + 1))
    # shellcheck disable=SC2086
    AETHER_HOME="$ROOT" "$AE" build $flags main.ae --extra host.c -o "$TMPDIR/prog$n" >"$TMPDIR/log" 2>&1 ||
        fail "ae build $flags failed" "$TMPDIR/log"
    "$TMPDIR/prog$n" 2>&1 | tr -d '\r' > "$TMPDIR/got" || true
    same_bytes "$TMPDIR/want" "$TMPDIR/got" || fail "wrong output with '$flags'" "$TMPDIR/got"
done

echo "  [PASS] recursive_bodies (#4187)"
