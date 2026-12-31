#!/bin/sh
# A negative constant compared with a uint32 or a uint64 (`u > -1`,
# `w == -1`, a `const` bound to one) is refused by the checker. C read the
# constant as the unsigned type's bit pattern, so `u > -1` was false for
# every u, while the same comparison with a variable holding -1 compares the
# two values (test_mixed_sign_compare.ae) and is true: two answers for one
# expression, each a bug in the program that wrote it. A constant at or
# above zero, wide hex literals included, keeps C's meaning.
# Pruned from the generic .ae runner (reject_negative.ae must not compile).
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] mixed_sign_negative_constant_reject: $AE not built"; exit 0; fi
TMPDIR="$(mktemp -d)"; trap 'rm -rf "$TMPDIR"' EXIT

if (cd "$SCRIPT_DIR" && "$AE" build reject_negative.ae -o "$TMPDIR/out") >"$TMPDIR/reject.log" 2>&1; then
    echo "  [FAIL] mixed_sign_negative_constant_reject: reject_negative.ae compiled (should be rejected)"
    exit 1
fi
got=$(grep -cE "^error.*-(1|5) compared with a uint(32|64) is always (true|false): no uint(32|64) value is negative" "$TMPDIR/reject.log")
if [ "$got" -ne 4 ] || ! grep -q "Type checking failed" "$TMPDIR/reject.log"; then
    echo "  [FAIL] mixed_sign_negative_constant_reject: $got of 4 refused by the checker"
    sed 's/^/    /' "$TMPDIR/reject.log" | head -20
    exit 1
fi
if ! (cd "$SCRIPT_DIR" && "$AE" build accept_bit_patterns.ae -o "$TMPDIR/ok") >"$TMPDIR/ok.log" 2>&1; then
    echo "  [FAIL] mixed_sign_negative_constant_reject: accept_bit_patterns.ae was refused"
    sed 's/^/    /' "$TMPDIR/ok.log" | head -20
    exit 1
fi
if [ "$("$TMPDIR/ok")" != "accepted" ]; then
    echo "  [FAIL] mixed_sign_negative_constant_reject: accept_bit_patterns.ae ran wrong"
    exit 1
fi
echo "  [PASS] mixed_sign_negative_constant_reject: negative constants against unsigned values refused, bit patterns kept"
exit 0
