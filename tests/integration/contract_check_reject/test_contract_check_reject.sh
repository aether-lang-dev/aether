#!/bin/sh
# A contract's predicate is checked as the function's body is (#4172). It was
# never checked: an undefined name, an argument of the wrong type and a
# predicate that is no condition all reached the C compiler. What a contract
# may say is in tests/regression/test_contract_types.ae.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
[ -x "$AE" ] || AE="$ROOT/build/ae.exe"
[ -x "$AE" ] || { echo "  [SKIP] contract_check_reject: ae not built"; exit 0; }

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp" || true' EXIT
fail=0

# refuse <name> <error text> <function under test>
refuse() {
    cat > "$tmp/$1.ae" <<AE
struct P { a: int }
short(s: string) -> bool { return true }
note(x: int) { println("\${x}") }
$3
main() { }
AE
    out="$(AETHER_HOME="$ROOT" "$AE" check "$tmp/$1.ae" 2>&1)"
    rc=$?
    n="$(printf '%s\n' "$out" | grep -cF "$2")"
    if [ "$rc" -eq 0 ] || [ "$n" -ne 1 ]; then
        echo "  [FAIL] contract_check_reject: $1: exit $rc, reported $n times, want once: $2"
        printf '%s\n' "$out" | grep error | head -5 | sed 's/^/        /'
        fail=1
    fi
}

refuse requires_undefined "Undefined variable 'nosuch'" \
    'f(x: int) -> int requires nosuch > 1 { return x }'
refuse ensures_undefined "Undefined variable 'nosuch'" \
    'f(x: int) -> int ensures nosuch > 1 { return x }'
refuse where_undefined "Undefined variable 'nosuch'" \
    'f(x: int where x > nosuch) -> int { return x }'
refuse result_in_requires "Undefined variable 'result'" \
    'f(x: int) -> int requires result > 0 { return x }'
refuse body_local "Undefined variable 'y'" \
    'f(x: int) -> int ensures y > 0 { y = x + 1  return y }'
refuse argument "Argument 1 's' of 'short': expected string, got int" \
    'f(x: int) -> int requires (short(x)) { return x }'
refuse field "Struct 'P' has no field 'nope'" \
    'f(x: int) -> P ensures result.nope > 1 { return P { a: x } }'
refuse cast "cast operand must be a \`ptr\` value" \
    'f(x: float) -> float requires (x as float[])[0] > 1.0 { return x }'
refuse optional "\`requires\` condition must be boolean" \
    'f(x: int?) -> int requires x { return 1 }'
refuse struct "\`ensures\` condition must be boolean" \
    'f(x: int) -> P ensures result { return P { a: x } }'
refuse no_value "returns no value" \
    'f(x: int) -> int requires (note(x)) { return x }'

[ "$fail" -eq 0 ] || exit 1
echo "  [PASS] contract_check_reject"
