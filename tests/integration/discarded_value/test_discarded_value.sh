#!/bin/sh
# Regression (#4144): a statement that computes a value only to drop it is
# E0702.
#
# Aether ends a statement where a line starts with an operator (#528), so
#
#     t = a
#         - b
#
# is `t = a` and then `-b`, a negation nothing reads: the program printed
# `t 5`, not `t 3`, and `ae check` said OK. The same layout with `+` was
# refused (E0100), there being no unary plus. A pure expression statement,
# names, literals, field and element reads and operators over them, whose
# value goes nowhere is refused now. A call, `x++`, and the last value of a
# block that yields one (an `or { }` handler, a value match's arm) are not.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"

if [ ! -x "$AE" ]; then
    echo "  [SKIP] discarded_value: ae not built"
    exit 0
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
fail=0

# The issue's program: E0702 at the `- b` line, with the continuation help.
cat > "$TMP/minus.ae" <<'AEOF'
main() {
    a = 5.0
    b = 2.0
    t = a
        - b
    println("t ${t}")
}
AEOF
out="$("$AE" check "$TMP/minus.ae" 2>&1)"
rc=$?
first=$(printf '%s\n' "$out" | grep -a -m1 '^error')
at=$(printf '%s\n' "$out" | grep -a -m1 -- '-->' | sed 's/.*\.ae://')
want='error[E0702]: this line is a negation whose value is discarded; a line that starts with `-` begins a new statement, it does not continue the one above'
if [ $rc -eq 0 ]; then
    echo "  [FAIL] minus: compiled"
    fail=1
elif [ "$first" != "$want" ] || [ "$at" != "5:9" ]; then
    echo "  [FAIL] minus: expected '$want' at 5:9, got '$first' at $at"
    fail=1
elif ! printf '%s\n' "$out" | grep -a -qF 'end the line above with the operator'; then
    echo "  [FAIL] minus: the help does not say how to continue the line"
    fail=1
else
    echo "  [PASS] minus: E0702 at the line-leading '-'"
fi

# The operator at the end of the line continues the expression. Parentheses
# do not: a line-leading operator ends the expression inside them too, and
# the help says so rather than suggesting them.
cat > "$TMP/trailing.ae" <<'AEOF'
main() {
    a = 5.0
    b = 2.0
    t = a -
        b
    println("t ${t}")
}
AEOF
out="$("$AE" run "$TMP/trailing.ae" 2>&1 | tr -d '\r' | tail -1)"
if [ "$out" = "t 3" ]; then
    echo "  [PASS] trailing: an operator at the end of the line continues"
else
    echo "  [FAIL] trailing: expected 't 3', got: $out"
    fail=1
fi

# Each pure statement whose value goes nowhere is one E0702, at its line.
cat > "$TMP/pure.ae" <<'AEOF'
struct P { x: int }
main() {
    x = 1
    s = "a"
    p = P{ x: 2 }
    x
    x + 1
    s == "b"
    p.x
    while x < 3 {
        x = x + 1
        -x
    }
    println("${x}")
}
AEOF
out="$("$AE" check "$TMP/pure.ae" 2>&1)"
lines=$(printf '%s\n' "$out" | grep -a -A1 'error\[E0702\]' | grep -a -- '-->' | sed 's/.*\.ae://; s/:.*//' | tr '\n' ' ')
if [ "$lines" = "6 7 8 9 12 " ]; then
    echo "  [PASS] pure: E0702 at lines 6 7 8 9 12"
else
    echo "  [FAIL] pure: expected E0702 at lines 6 7 8 9 12, got: '$lines'"
    printf '%s\n' "$out" | grep -a '^error' | sed 's/^/        /' | head -8
    fail=1
fi

# Not discarded, or not pure: a call, `x++`, and a yielding block's value.
cat > "$TMP/kept.ae" <<'AEOF'
f() -> int {
    println("side")
    return 3
}
num(fail: bool) -> int! {
    if fail { return 0, "boom" }
    return 1
}
main() {
    x = 1
    -f()
    x++
    v = num(true) or {
        x = x + 1
        -2
    }
    k = match x {
        3 -> {
            x = 9
            -1
        }
        _ -> 0
    }
    println("${v} ${k} ${x}")
}
AEOF
out="$("$AE" run "$TMP/kept.ae" 2>&1 | tr -d '\r')"
want="$(printf 'side\n-2 -1 9')"
if [ "$out" = "$want" ]; then
    echo "  [PASS] kept: calls, x++ and block values compile and run"
else
    echo "  [FAIL] kept: expected 'side / -2 -1 9', got:"
    printf '%s\n' "$out" | sed 's/^/        /' | head -8
    fail=1
fi

exit $fail
