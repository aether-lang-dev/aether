#!/bin/sh
# A function whose parameters are typed pointers goes where a function
# type's parameters are `ptr` (tests/regression/
# test_fn_typed_ptr_param_into_ptr_slot.ae), but not the reverse: a
# function over `ptr` where the slot passes `*Node` is another signature.
# Each place refuses it naming both signatures, as a `let` does: an
# argument, a `let`, a result, a struct literal's field, a store into a
# field and a message's field. A field, a store and a message field named
# the function's result instead ("it cannot take a value of type int",
# "Type mismatch in assignment", "expected ..., got int"). Pruned from the
# generic .ae runner (expected-to-fail sources).
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
NAME=fn_typed_ptr_param_reject
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] $NAME: $AE not built"; exit 0; fi
TMPDIR="$(mktemp -d)"; trap 'rm -rf "$TMPDIR"' EXIT
SIG="expected fn(*Node, *Node) -> int, got fn(ptr, ptr) -> int"

# $1 = source basename, $2 = how many places it refuses
check_rejected() {
    src="$1"; want="$2"
    if (cd "$SCRIPT_DIR" && AETHER_HOME="$ROOT" "$AE" build "$src.ae" -o "$TMPDIR/out") >"$TMPDIR/$src.log" 2>&1; then
        echo "  [FAIL] $NAME: $src.ae compiled (should be rejected)"; exit 1
    fi
    got=$(grep -cF "$SIG" "$TMPDIR/$src.log")
    if [ "$got" -ne "$want" ] || ! grep -q "Type checking failed" "$TMPDIR/$src.log"; then
        echo "  [FAIL] $NAME: $src.ae: $got of $want places refused naming both signatures"
        sed 's/^/    /' "$TMPDIR/$src.log" | grep -i "error" | head -12; exit 1
    fi
}

check_rejected reject_ptr_into_typed 5
check_rejected reject_message_field 1

echo "  [PASS] $NAME: a function over ptr refused at 6 places a *Node signature goes, naming both"
exit 0
