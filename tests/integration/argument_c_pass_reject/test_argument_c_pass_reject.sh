#!/bin/sh
# Issue #3904: one rule for call arguments. An argument the generated C
# cannot pass to the parameter's C type (a struct into an `int`, a `long`
# into a `ptr`, an enum into a `string`, a closure into an `int`, a `ptr`
# wrapped into an `int?`, ...) type-checked and then failed in the C
# compiler. Each such call must be refused by the checker, with the
# argument-type error, and none may reach C. The pairs C does pass, and the
# checker allows, are tests/regression/test_argument_c_pass_ok.ae. So are
# the pairs the rule's first form let through: a tuple of other parts, `null`
# where it means nothing, a closure parameter of another signature passed on;
# and its second form's: an optional closure slot, a closure literal of
# another signature, an `int8_t` where an `int` part or parameter goes.
# Pruned from the generic .ae runner (an expected-to-fail source).
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] argument_c_pass_reject: $AE not built"; exit 0; fi
TMPDIR="$(mktemp -d)"; trap 'rm -rf "$TMPDIR"' EXIT

SRC="$SCRIPT_DIR/reject_pairs.ae"
WANT=$(grep -c '^    n = n + takes_' "$SRC")
if "$AE" build "$SRC" -o "$TMPDIR/out" >"$TMPDIR/log" 2>&1; then
    echo "  [FAIL] argument_c_pass_reject: reject_pairs.ae compiled (should be rejected)"; exit 1
fi
GOT=$(grep -cE "Argument 1 'v' of 'takes_[a-z]+': (expected|a closure cannot)" "$TMPDIR/log")
if [ "$GOT" -ne "$WANT" ] || ! grep -q "Type checking failed" "$TMPDIR/log" ||
   grep -q "incompatible type for argument" "$TMPDIR/log"; then
    echo "  [FAIL] argument_c_pass_reject: $GOT of $WANT pairs refused by the checker"
    sed 's/^/    /' "$TMPDIR/log" | head -16; exit 1
fi
echo "  [PASS] argument_c_pass_reject: all $WANT pairs C cannot pass refused by the checker"
exit 0
