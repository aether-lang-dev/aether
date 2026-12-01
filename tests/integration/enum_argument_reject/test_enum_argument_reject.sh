#!/bin/sh
# Issue #3906: a value of one enum passed where another enum goes
# type-checked and ran, read as the other enum's member of the same number
# (C converts any enum to any other). Two enums are nominal at an argument,
# as at a binding, a field and a return: each source here must be refused by
# the checker, once per bad argument, naming the correct form. The pairs
# that keep compiling (the same enum, an int into an enum, an enum into an
# int, the conversion through the number) are
# tests/regression/test_enum_argument_ok.ae.
# Pruned from the generic .ae runner (these are expected-to-fail sources).
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] enum_argument_reject: $AE not built"; exit 0; fi
TMPDIR="$(mktemp -d)"; trap 'rm -rf "$TMPDIR"' EXIT

WHY='two different enums never convert: map one to the other with a `match`, or go through the number'

# $1 = source basename, $2 = how many arguments it passes wrongly
check_rejected() {
    name="$1"; want="$2"
    if (cd "$SCRIPT_DIR" && "$AE" build "$name.ae" -o "$TMPDIR/out") >"$TMPDIR/$name.log" 2>&1; then
        echo "  [FAIL] enum_argument_reject: $name.ae compiled (should be rejected)"; exit 1
    fi
    got=$(grep -cF "$WHY" "$TMPDIR/$name.log")
    if [ "$got" -ne "$want" ] || ! grep -q "Type checking failed" "$TMPDIR/$name.log"; then
        echo "  [FAIL] enum_argument_reject: $name.ae: $got of $want arguments refused by the checker"
        sed 's/^/    /' "$TMPDIR/$name.log" | head -12; exit 1
    fi
}

check_rejected reject_plain_call 3
check_rejected reject_method_call 2
check_rejected reject_module_function 1
check_rejected reject_extern 1

echo "  [PASS] enum_argument_reject: plain, method-call, module and extern calls of another enum, each refused"
exit 0
