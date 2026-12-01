#!/bin/sh
# A named function goes into a function slot by its signature, the same at
# every place: an argument, a `let`, a result, a struct literal's field, a
# store into a field and a message's field. A typed pointer fits where the
# slot's part is `ptr`, as a parameter or a result
# (tests/regression/test_fn_typed_ptr_param_into_ptr_slot.ae,
# test_fn_typed_ptr_result_into_ptr_slot.ae); everything else is another
# signature, refused at each place naming both signatures:
#   - a function over `ptr` where the slot passes `*Node`;
#   - a function returning `ptr` where the slot's caller reads a `*Node`;
#   - a function returning `ptr` where the slot returns `int`: its name
#     types as its result, and the value rule took a `ptr` into a function
#     slot, so a message field built clean and called it with the wrong
#     arguments, and a field and a store failed in gcc;
#   - each of these into an optional slot, `fn(*Node)?`.
# A field, a store and a message field named the function's result before
# ("it cannot take a value of type int", "Type mismatch in assignment").
# Pruned from the generic .ae runner (expected-to-fail sources).
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
NAME=fn_typed_ptr_param_reject
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] $NAME: $AE not built"; exit 0; fi
TMPDIR="$(mktemp -d)"; trap 'rm -rf "$TMPDIR"' EXIT

# $1 = source basename, $2 = the refusal's signatures, $3 = how many places
check_rejected() {
    src="$1"; sig="$2"; want="$3"
    if (cd "$SCRIPT_DIR" && AETHER_HOME="$ROOT" "$AE" build "$src.ae" -o "$TMPDIR/out") >"$TMPDIR/$src.log" 2>&1; then
        echo "  [FAIL] $NAME: $src.ae compiled (should be rejected)"; exit 1
    fi
    got=$(grep -cF "$sig" "$TMPDIR/$src.log")
    if [ "$got" -ne "$want" ] || ! grep -q "Type checking failed" "$TMPDIR/$src.log"; then
        echo "  [FAIL] $NAME: $src.ae: $got of $want places refused with \"$sig\""
        grep -i "error" "$TMPDIR/$src.log" | head -12 | sed 's/^/    /'; exit 1
    fi
}

check_rejected reject_ptr_into_typed "expected fn(*Node, *Node) -> int, got fn(ptr, ptr) -> int" 5
check_rejected reject_message_field "expected fn(*Node, *Node) -> int, got fn(ptr, ptr) -> int" 1
check_rejected reject_ptr_result_into_typed "expected fn(*Node) -> *Node, got fn(*Node) -> ptr" 5
check_rejected reject_ptr_result_into_typed_message "expected fn(*Node) -> *Node, got fn(*Node) -> ptr" 1
check_rejected reject_ptr_result_into_int "expected fn(int) -> int, got fn(string, string) -> ptr" 5
check_rejected reject_ptr_result_into_int_message "expected fn(int) -> int, got fn(string, string) -> ptr" 1
check_rejected reject_optional_slot "expected fn(*Node)?, got fn(ptr)" 5

echo "  [PASS] $NAME: functions of another signature refused at every place, naming both signatures"
exit 0
