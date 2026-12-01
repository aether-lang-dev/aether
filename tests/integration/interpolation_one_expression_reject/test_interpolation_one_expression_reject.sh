#!/bin/sh
# Issue #3905: an interpolation parsed one expression and dropped whatever
# followed it in the `${...}` without a word, so "${a b}" printed `a`; the
# same cause made "${5.helper()}" print 5 (the float `5.`, then a dropped
# call). Each `${...}` holding more than one expression must be refused,
# naming what follows the expression. The method call on a number literal
# itself is tests/regression/test_number_literal_method_call.ae.
# Pruned from the generic .ae runner (an expected-to-fail source).
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] interpolation_one_expression_reject: $AE not built"; exit 0; fi
TMPDIR="$(mktemp -d)"; trap 'rm -rf "$TMPDIR"' EXIT

SRC="$SCRIPT_DIR/reject_two_operands.ae"
if "$AE" build "$SRC" -o "$TMPDIR/out" >"$TMPDIR/log" 2>&1; then
    echo "  [FAIL] interpolation_one_expression_reject: reject_two_operands.ae compiled (should be rejected)"; exit 1
fi
if ! grep -q "unexpected 'b' in an interpolation" "$TMPDIR/log" ||
   ! grep -q "unexpected 'c' in an interpolation" "$TMPDIR/log"; then
    echo "  [FAIL] interpolation_one_expression_reject: the extra operands were not named"
    sed 's/^/    /' "$TMPDIR/log" | head -12; exit 1
fi
echo "  [PASS] interpolation_one_expression_reject: a second expression in \${...} refused, named"
exit 0
