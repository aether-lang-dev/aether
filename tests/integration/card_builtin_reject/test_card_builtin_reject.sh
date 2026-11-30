#!/bin/sh
# Issue #3898: `card(s)` is the bit_set built-in (#1046) only when no `card`
# is in scope (tests/regression/card_user_function and its siblings cover a
# program's, a module's and a local's own `card`). With none in scope, a call
# that is not one bit_set argument fails with a diagnostic that says what the
# built-in takes and how to call a `card` of one's own. Before, two arguments
# were a parse error, "Expected RIGHT_PAREN, got COMMA". A local `card` that
# hides the builtin is named as one hiding a function.
# Pruned from the generic .ae runner (these are expected-to-fail sources).
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] card_builtin_reject: $AE not built"; exit 0; fi
TMPDIR="$(mktemp -d)"; trap 'rm -rf "$TMPDIR"' EXIT

# $1 = source basename, $2 and $3 = extended regexes the diagnostic must match
check_rejected() {
    name="$1"
    if "$AE" build "$SCRIPT_DIR/$name.ae" -o "$TMPDIR/out" >"$TMPDIR/$name.log" 2>&1; then
        echo "  [FAIL] card_builtin_reject: $name.ae compiled (should be rejected)"; exit 1
    fi
    shift
    for want in "$@"; do
        if ! grep -qE "$want" "$TMPDIR/$name.log"; then
            echo "  [FAIL] card_builtin_reject: $name.ae rejected, but not for the stated reason"
            echo "         expected a diagnostic matching: $want"
            sed 's/^/    /' "$TMPDIR/$name.log" | head -8; exit 1
        fi
    done
}

check_rejected reject_not_bitset 'card\(s\) requires a bit_set argument, but this one is int' \
    'declare or import a `card` to call your own'
check_rejected reject_two_args 'card\(s\) takes one argument, a bit_set' \
    'declare or import a `card` to call your own'
# The builtin is a function of the global scope, so a local `card` hides it
# by the rules a function of the program's own follows: past the branch body
# it was bound in (#3872; it was the built-in, silently), and after a loop
# that bound it (#2683; it was "Undefined function 'card'").
check_rejected reject_local_after_branch \
    "'card' is a local here, which hides the function 'card'" \
    'past the loop or branch body it was first bound in'
check_rejected reject_local_after_loop \
    "'card' is a local here, which hides the function 'card'"

echo "  [PASS] card_builtin_reject: an int and two arguments to the built-in card, and a local card hiding it, each named"
exit 0
