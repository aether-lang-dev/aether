#!/bin/sh
# Regression (#4151): a string compared with a number or a bool is a type
# error.
#
# A string is a pointer in C, so `r.number == 1` compared the pointer with
# 1: it type-checked, built, and was never true, and only gcc warned
# ("comparison between pointer and integer"). `s < 3` passed the checker
# and stopped in the C compiler. Each is E0200 now, at the operator, with
# a help that names the two ways to compare. A string still compares with
# a string, a literal and `null`, and with a literal 0 by == or !=: C's
# null pointer constant, a null test that std.fs and std.url use.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"

if [ ! -x "$AE" ]; then
    echo "  [SKIP] string_number_compare: ae not built"
    exit 0
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
fail=0

# The issue's program: E0200 at the `==`, naming string and int.
cat > "$TMP/rig.ae" <<'AEOF'
struct Rig {
    number: string
}

main() {
    r = Rig { number: "1" }
    if r.number == 1 { println("equal") } else { println("not equal") }
}
AEOF
out="$("$AE" check "$TMP/rig.ae" 2>&1)"
rc=$?
first=$(printf '%s\n' "$out" | grep -a -m1 '^error')
at=$(printf '%s\n' "$out" | grep -a -m1 -- '-->' | sed 's/.*\.ae://')
want="error[E0200]: '==' compares a string with 'int': a string compares only with a string (or \`null\`)"
if [ $rc -eq 0 ]; then
    echo "  [FAIL] rig: type-checked"
    fail=1
elif [ "$first" != "$want" ] || [ "$at" != "7:17" ]; then
    echo "  [FAIL] rig: expected '$want' at 7:17, got '$first' at $at"
    fail=1
elif ! printf '%s\n' "$out" | grep -a -qF 'n, err = string.to_int(s)'; then
    echo "  [FAIL] rig: the help does not show how to read the number"
    fail=1
else
    echo "  [PASS] rig: E0200 at the '=='"
fi

# Every comparison operator, either side, a float and a bool: one error each.
cat > "$TMP/each.ae" <<'AEOF'
main() {
    s = "1"
    a = s != 2
    b = 1 == s
    c = s == 1.5
    d = s < 3
    e = s >= 0
    f = s == true
    n = 0
    g = s == n
    println("${a} ${b} ${c} ${d} ${e} ${f} ${g}")
}
AEOF
out="$("$AE" check "$TMP/each.ae" 2>&1)"
lines=$(printf '%s\n' "$out" | grep -a -A1 'compares a string with' | grep -a -- '-->' | sed 's/.*\.ae://; s/:.*//' | tr '\n' ' ')
if [ "$lines" = "3 4 5 6 7 8 10 " ]; then
    echo "  [PASS] each: E0200 at lines 3 to 8 and 10"
else
    echo "  [FAIL] each: expected the error at lines 3 to 8 and 10, got '$lines'"
    printf '%s\n' "$out" | grep -a '^error' | sed 's/^/        /' | head -8
    fail=1
fi

# What a string does compare with still compiles and runs.
cat > "$TMP/ok.ae" <<'AEOF'
extern getenv(name: string) -> string
main() {
    s = "1"
    t = "2"
    p = getenv("AETHER_4151_NEVER_SET")
    println("${s == t} ${s != "1"} ${p == null} ${s < t} ${p == 0} ${s != 0}")
}
AEOF
out="$("$AE" run "$TMP/ok.ae" 2>&1 | tr -d '\r' | tail -1)"
if [ "$out" = "false false true true true true" ]; then
    echo "  [PASS] ok: string with string, literal, null and a literal 0"
else
    echo "  [FAIL] ok: expected 'false false true true true true', got: $out"
    fail=1
fi

exit $fail
