#!/bin/sh
# A function whose parameters are typed pointers goes where a function
# type's parameters are `ptr` (tests/regression/
# test_fn_typed_ptr_param_into_ptr_slot.ae), but not the reverse: a
# function over `ptr` where the slot passes `*Node` is another signature.
# The source must be refused at each of its 3 places, naming both
# signatures. Pruned from the generic .ae runner (an expected-to-fail
# source).
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
NAME=fn_typed_ptr_param_reject
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] $NAME: $AE not built"; exit 0; fi
TMPDIR="$(mktemp -d)"; trap 'rm -rf "$TMPDIR"' EXIT

if (cd "$SCRIPT_DIR" && AETHER_HOME="$ROOT" "$AE" build reject_ptr_into_typed.ae -o "$TMPDIR/out") >"$TMPDIR/log" 2>&1; then
    echo "  [FAIL] $NAME: reject_ptr_into_typed.ae compiled (should be rejected)"; exit 1
fi
got=$(grep -cF "expected fn(*Node, *Node) -> int, got fn(ptr, ptr) -> int" "$TMPDIR/log")
if [ "$got" -ne 3 ] || ! grep -q "Type checking failed" "$TMPDIR/log"; then
    echo "  [FAIL] $NAME: $got of 3 places refused naming both signatures"
    sed 's/^/    /' "$TMPDIR/log" | head -20; exit 1
fi
echo "  [PASS] $NAME: a function over ptr refused at 3 places a *Node signature goes"
exit 0
