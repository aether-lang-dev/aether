#!/bin/sh
# Issue #3902: a bit_set is nominal (#1046): an argument of another type
# where a bit_set goes, or a bit_set where another type goes, is refused by
# the type checker. The argument check left bit_sets out, so `p().helper()`
# (p() a struct, helper taking a bit_set), which the method-call fallback
# turns into `helper(p())`, type-checked and failed in the C compiler, and
# `5.helper()` compiled, the int taken as the set's word. Each source here
# must be refused by the checker, once per bad argument, never by C.
# Pruned from the generic .ae runner (these are expected-to-fail sources).
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] bitset_argument_reject: $AE not built"; exit 0; fi
TMPDIR="$(mktemp -d)"; trap 'rm -rf "$TMPDIR"' EXIT

WHY='a bit_set takes and gives only a bit_set over the same enum'

# $1 = source basename, $2 = how many arguments it passes wrongly
check_rejected() {
    name="$1"; want="$2"
    if (cd "$SCRIPT_DIR" && "$AE" build "$name.ae" -o "$TMPDIR/out") >"$TMPDIR/$name.log" 2>&1; then
        echo "  [FAIL] bitset_argument_reject: $name.ae compiled (should be rejected)"; exit 1
    fi
    got=$(grep -c "$WHY" "$TMPDIR/$name.log")
    if [ "$got" -ne "$want" ] || ! grep -q "Type checking failed" "$TMPDIR/$name.log"; then
        echo "  [FAIL] bitset_argument_reject: $name.ae: $got of $want arguments refused by the checker"
        sed 's/^/    /' "$TMPDIR/$name.log" | head -12; exit 1
    fi
}

check_rejected reject_call_result 1
check_rejected reject_field 1
check_rejected reject_literal 2
check_rejected reject_plain_call 4
check_rejected reject_module_function 1

echo "  [PASS] bitset_argument_reject: a call result, a field, literals, plain and module calls, each refused"
exit 0
