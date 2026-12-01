#!/bin/sh
# #3910: a function whose parameter is left to inference, passed only as a
# value, takes the parameter's type from the slot it goes into. Its
# parameters were inferred from its calls alone, so such a parameter stayed
# unknown: codegen warned "unresolved type in codegen, defaulting to int",
# and a function given to a `fn(long) -> long` was built with an `int`
# parameter, which the slot calls with a long.
#
# Each program here must build with no compiler warning at all and run:
#   value_only.ae: arguments into fn(int) -> int, fn(long) -> long (with a
#     value past 32 bits) and fn(int, int) -> int, two functions with no
#     written result (into fn(long) -> long and fn(int) -> int), one of
#     them with a literal return (`clampy`, whose inferred int was a guess
#     from a body over an untyped parameter), and a binding into
#     fn(int)?;
#   tests/regression/test_fn_optional_binding_ok.ae, whose `note(v)` printed
#     the warning, and the sweep runs it without looking at warnings.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
NAME=fn_value_param_inferred
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] $NAME: $AE not built"; exit 0; fi
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
fail=0

# built <source> <expected last line>
built() {
    src="$1"; want="$2"; b=$(basename "$src" .ae)
    if ! AETHER_HOME="$ROOT" "$AE" build "$src" -o "$TMP/$b" >"$TMP/$b.log" 2>&1; then
        echo "  [FAIL] $NAME: $b.ae did not build"; sed 's/^/    /' "$TMP/$b.log" | head -12; fail=1; return
    fi
    if grep -qi "warning" "$TMP/$b.log"; then
        echo "  [FAIL] $NAME: building $b.ae printed a warning"
        grep -i -A2 "warning" "$TMP/$b.log" | head -12 | sed 's/^/    /'; fail=1
    fi
    got=$("$TMP/$b" 2>&1 | tr -d '\r' | tail -1)
    if [ "$got" != "$want" ]; then
        echo "  [FAIL] $NAME: $b.ae printed '$got', expected '$want'"; fail=1
    fi
}

built "$SCRIPT_DIR/value_only.ae" "inferred parameters of function values ok"
built "$ROOT/tests/regression/test_fn_optional_binding_ok.ae" "optional function bindings ok"

[ "$fail" = 0 ] || exit 1
echo "  [PASS] $NAME: a parameter left to inference takes the slot's type; no warning"
exit 0
