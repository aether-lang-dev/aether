#!/bin/sh
# The value-producing `or { }` form: a block handler must end with a value
# (assignable to the success type) or an exit statement. Every other ending
# used to compile and read an UNINITIALIZED result on the error path; now it
# is rejected at typecheck. Each reject_*.ae MUST fail to build for the
# stated reason. Pruned from the generic .ae runner.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AETHERC="$ROOT/build/aetherc"
if [ ! -x "$AETHERC" ]; then echo "  [SKIP] or_block_reject: $AETHERC not built"; exit 0; fi
TMPDIR="$(mktemp -d)"; trap 'rm -rf "$TMPDIR"' EXIT

check_rejected() {
    name="$1"; want="$2"
    if "$AETHERC" "$SCRIPT_DIR/$name.ae" "$TMPDIR/$name.c" >"$TMPDIR/$name.log" 2>&1; then
        echo "  [FAIL] or_block_reject: $name.ae compiled (should be rejected)"; exit 1
    fi
    if ! grep -qiE "$want" "$TMPDIR/$name.log"; then
        echo "  [FAIL] or_block_reject: $name.ae rejected, but not for the stated reason"
        echo "         expected a diagnostic matching: $want"
        sed 's/^/    /' "$TMPDIR/$name.log" | head -6; exit 1
    fi
}

check_rejected reject_trailing_if 'handler must end with a value'
check_rejected reject_empty_block 'handler must end with a value'
check_rejected reject_wrong_type  'handler yields string where the expression.s value type is int'

# A bare value was not checked: a number given for a string read memory at
# that address, and the others failed in the C compiler.
bare() {
    name="$1"; value="$2"; want="$3"
    cat > "$TMPDIR/$name.ae" <<AE
nothing() { println("n") }
struct P { a: int }
num(x: bool) -> int! { if x { return 0, "e" } return 7 }
text(x: bool) -> string! { if x { return "", "e" } return "t" }
list(x: bool) -> int[]! { if x { return [], "e" } return make([]int, 2) }
rec(x: bool) -> P! { if x { return P { a: 0 }, "e" } return P { a: 1 } }
main() {
    b = $value
}
AE
    if "$AETHERC" "$TMPDIR/$name.ae" "$TMPDIR/$name.c" >"$TMPDIR/$name.log" 2>&1; then
        echo "  [FAIL] or_block_reject: \`$value\` compiled (should be rejected)"; exit 1
    fi
    if ! grep -qF "$want" "$TMPDIR/$name.log"; then
        echo "  [FAIL] or_block_reject: \`$value\` rejected, but not for the stated reason"
        echo "         expected a diagnostic with: $want"
        sed 's/^/    /' "$TMPDIR/$name.log" | head -6; exit 1
    fi
}

bare text_num   'text(true) or 5'      '`or` gives int where the expression'"'"'s value type is string'
bare num_text   'num(true) or "x"'     '`or` gives string where the expression'"'"'s value type is int'
bare num_none   'num(true) or none'    '`or` gives none where the expression'"'"'s value type is int'
bare num_null   'num(true) or null'    '`or` gives null where the expression'"'"'s value type is int'
bare list_num   'list(true) or 5'      '`or` gives int where the expression'"'"'s value type is int[]'
bare rec_num    'rec(true) or 5'       '`or` gives int where the expression'"'"'s value type is P'
bare num_tuple  'num(true) or num(false)' 'where the expression'"'"'s value type is int'
bare num_call   'num(true) or nothing()' "'nothing' returns no value"
bare num_last   'num(true) or { nothing() }' "'nothing' returns no value"
bare null_block 'num(true) or { null }' '`or { }` handler yields null where the expression'"'"'s value type is int'

echo "  [PASS] or_block_reject: values that do not fit, bare or a block's, all rejected"
exit 0
