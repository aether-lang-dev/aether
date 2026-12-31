#!/bin/sh
# `ae build --null-check` (#4272): a field or an element reached through a
# null pointer is a panic a `try` catches, naming the field and the place, at
# both optimisation levels. Without the flag the generated C has no check.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
AETHERC="$ROOT/build/aetherc"
export AETHER_HOME="$ROOT"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP" || true' EXIT
fail() { echo "  [FAIL] null_check: $1"; [ -n "$2" ] && sed 's/^/        /' "$2" | head -30; exit 1; }

for opt in "" --quick; do
    "$AE" build "$SCRIPT_DIR/every_field.ae" --null-check $opt -o "$TMP/every" > "$TMP/log" 2>&1 || fail "build $opt" "$TMP/log"
    "$TMP/every" > "$TMP/raw" 2>&1 || fail "the program died ($opt)" "$TMP/raw"
    tr -d '\r' < "$TMP/raw" > "$TMP/got"
    [ "$(tr '\n' ' ' < "$TMP/got")" = "fine 12 panicked 56 of 56 " ] || fail "it printed ($opt)" "$TMP/got"
done

cat > "$TMP/where.ae" <<'A'
struct P { v: int }
rd(p: *P) -> int {
    return p.v
}
main() {
    try { println("${rd(null as *P)}") } catch why { println(why) }
}
A
"$AE" build "$TMP/where.ae" --null-check -o "$TMP/where" > "$TMP/log" 2>&1 || fail "build where" "$TMP/log"
"$TMP/where" > "$TMP/got" 2>&1 || fail "where died" "$TMP/got"
grep -q "^null_pointer: field 'v' reached through a null pointer at .*where\.ae:3:" "$TMP/got" || fail "the reason" "$TMP/got"

"$AETHERC" "$TMP/where.ae" "$TMP/plain.c" > "$TMP/log" 2>&1 || fail "aetherc" "$TMP/log"
"$AETHERC" --null-check --units=4 "$SCRIPT_DIR/every_field.ae" "$TMP/units.c" > "$TMP/log" 2>&1 || fail "aetherc --units" "$TMP/log"
grep -q 'cannot be divided' "$TMP/log" && fail "the checks stop --units" "$TMP/log"
grep -q '_aether_nn\|AETHER_NN' "$TMP/plain.c" && fail "a check without --null-check"
echo "  [PASS] null_check: every access through a null pointer is a panic that says where"
