#!/bin/sh
# Issue #3910: a binding takes what an argument of the same type takes. A
# named function went into a `fn(int)?` parameter by its signature (the
# argument rule of #3904) but was refused at `let cb: fn(int)? = bump`; it is
# now taken there, judged the same way, and so at a re-bind and a result.
# What does not go must still be refused at each, by the checker, naming the
# signature: another parameter type or count. The shapes that go are
# tests/regression/test_fn_optional_binding_ok.ae.
# Pruned from the generic .ae runner (an expected-to-fail source).
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] fn_binding_signature_reject: $AE not built"; exit 0; fi
TMPDIR="$(mktemp -d)"; trap 'rm -rf "$TMPDIR"' EXIT

SRC="$SCRIPT_DIR/reject_signatures.ae"
WANT=5
if "$AE" build "$SRC" -o "$TMPDIR/out" >"$TMPDIR/log" 2>&1; then
    echo "  [FAIL] fn_binding_signature_reject: reject_signatures.ae compiled (should be rejected)"; exit 1
fi
GOT=$(grep -cE "(Variable '[a-z]+'|Return value): expected fn\(int(, int)?\)(\?| -> int), got fn\((long|int)\)( -> long)?; a function goes where a call through the (variable|result) calls it right" "$TMPDIR/log")
if [ "$GOT" -ne "$WANT" ] || ! grep -q "Type checking failed" "$TMPDIR/log"; then
    echo "  [FAIL] fn_binding_signature_reject: $GOT of $WANT refused by the checker"
    sed 's/^/    /' "$TMPDIR/log" | head -16; exit 1
fi
# A function whose types a first slot gave (#3910): a later slot of
# another signature names the one it has, the adopted result included.
if "$AE" build "$SCRIPT_DIR/reject_adopted_result.ae" -o "$TMPDIR/out2" >"$TMPDIR/log2" 2>&1; then
    echo "  [FAIL] fn_binding_signature_reject: reject_adopted_result.ae compiled (should be rejected)"; exit 1
fi
if ! grep -qF "expected fn(int) -> int, got fn(long) -> long;" "$TMPDIR/log2"; then
    echo "  [FAIL] fn_binding_signature_reject: reject_adopted_result.ae is not refused naming fn(long) -> long"
    sed 's/^/    /' "$TMPDIR/log2" | head -8; exit 1
fi
echo "  [PASS] fn_binding_signature_reject: functions of another signature refused at $WANT bindings and results"
exit 0
