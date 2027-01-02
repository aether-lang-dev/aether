#!/bin/sh
# W1014: a push into a slice of a struct parameter, the function's own copy,
# that nothing reads afterwards. One that is returned, read round a loop or by
# a `defer` or an `ensures`, or made through a pointer, says nothing.
# W1015: a closure given to a `ptr` parameter of a function that never opens
# it. One the function opens, hands to one that does or captures says nothing.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=lost_push_and_closure_ptr_warnings
if [ ! -x "$AE" ] && [ ! -x "$AE.exe" ]; then echo "  [SKIP] $NAME: ae not built"; exit 0; fi
TMP="$(mktemp -d)" || exit 1
trap 'rm -rf "$TMP"' EXIT
cd "$SCRIPT_DIR" || exit 1
"$AE" check warns.ae >"$TMP/log" 2>&1 || { echo "  [FAIL] $NAME: does not check"; cat "$TMP/log"; exit 1; }

# $1 = code, $2 = the lines it is given at, in order
at() {
    got="$(grep -A1 "warning\[$1\]" "$TMP/log" | sed -n 's/.*warns\.ae:\([0-9]*\):.*/\1/p' | tr '\n' ' ')"
    [ "$got" = "$2" ] && return
    echo "  [FAIL] $NAME: $1 at lines '$got', expected '$2'"
    sed 's/^/    /' "$TMP/log" | head -40
    exit 1
}
at W1014 "6 7 "
at W1015 "53 55 "
echo "  [PASS] $NAME: a push nothing sees, and a closure nothing opens, are warned about"
