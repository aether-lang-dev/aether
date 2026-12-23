#!/bin/sh
# #4121: a `requires` or `ensures` clause that ends in a call is followed
# by the function's body. With the body's `{` on the next line the parser
# warned that it was "parsed as a separate block, not as a trailing
# closure"; on the same line it took the body as the call's trailing
# closure, and the program failed to parse ("Expected LEFT_BRACE"). A
# contract is now parsed as an `if` condition is: its last call takes no
# trailing block. A call with `{` on the next line outside a contract is
# still warned about.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AETHERC="$ROOT/build/aetherc"
AE="$ROOT/build/ae"

TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR" || true' EXIT
fails=0

if ! "$AETHERC" --check "$SCRIPT_DIR/contract.ae" >"$TMPDIR/check.log" 2>&1; then
    echo "  [FAIL] contract_ends_in_call: contract.ae does not check"
    head -20 "$TMPDIR/check.log"
    fails=1
elif grep -q 'separate block' "$TMPDIR/check.log"; then
    echo "  [FAIL] contract_ends_in_call: a contract's body brace is warned about as a separate block"
    head -20 "$TMPDIR/check.log"
    fails=1
else
    echo "  [PASS] contract_ends_in_call: no warning, and the same-line body parses"
fi

out="$(AETHER_HOME="$ROOT" "$AE" run "$SCRIPT_DIR/contract.ae" 2>"$TMPDIR/run.log")"
if [ "$out" = "2 4 10" ]; then
    echo "  [PASS] contract_ends_in_call: the functions run with their contracts"
else
    echo "  [FAIL] contract_ends_in_call: expected '2 4 10', got '$out'"
    head -20 "$TMPDIR/run.log"
    fails=1
fi

"$AETHERC" --check "$SCRIPT_DIR/ambiguous.ae" >"$TMPDIR/amb.log" 2>&1
if grep -q 'separate block' "$TMPDIR/amb.log"; then
    echo "  [PASS] contract_ends_in_call: a standalone call before a next-line block is still warned"
else
    echo "  [FAIL] contract_ends_in_call: the warning for a standalone call is gone"
    head -20 "$TMPDIR/amb.log"
    fails=1
fi

exit $fails
