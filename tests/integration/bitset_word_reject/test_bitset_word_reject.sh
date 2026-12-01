#!/bin/sh
# Issue #3909: two holes in bit_set (#1046). A member of an enum with a value
# outside 0..63 made a bit_set that silently lost the member (C only warned
# of the shift), and `as` took a bit_set to a bit_set over another enum (and
# a bitstruct to another bitstruct) through the rule that one kind is one
# type. Each must be refused by the checker, naming the member or the form
# that goes (the word, `(v as uint64) as bit_set[E]`). What keeps working
# (the same-type cast, the word to and from every integer type, a member of
# 63) is tests/regression/test_bitset_word_cast_ok.ae.
# Pruned from the generic .ae runner (these are expected-to-fail sources).
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] bitset_word_reject: $AE not built"; exit 0; fi
TMPDIR="$(mktemp -d)"; trap 'rm -rf "$TMPDIR"' EXIT

# $1 = source basename, $2 = pattern, $3 = how many times it must be refused
check_rejected() {
    name="$1"; pat="$2"; want="$3"
    if (cd "$SCRIPT_DIR" && "$AE" build "$name.ae" -o "$TMPDIR/out") >"$TMPDIR/$name.log" 2>&1; then
        echo "  [FAIL] bitset_word_reject: $name.ae compiled (should be rejected)"; exit 1
    fi
    got=$(grep -cE "$pat" "$TMPDIR/$name.log")
    if [ "$got" -ne "$want" ] || ! grep -q "Type checking failed" "$TMPDIR/$name.log"; then
        echo "  [FAIL] bitset_word_reject: $name.ae: $got of $want refused by the checker"
        sed 's/^/    /' "$TMPDIR/$name.log" | head -12; exit 1
    fi
}

check_rejected reject_outside_word "bit_set\[(Big|Neg)\]: member '(A|Low)' of enum '(Big|Neg)' is (70|-1), outside 0\.\.63" 3
check_rejected reject_cross_cast "converts only to its own type and to and from its word; go through the word on purpose, \`\(v as (uint64|uint8_t)\) as (bit_set\[Dir\]|G)\`" 2

echo "  [PASS] bitset_word_reject: members outside 0..63 and casts across enums and bitstructs, each refused"
exit 0
