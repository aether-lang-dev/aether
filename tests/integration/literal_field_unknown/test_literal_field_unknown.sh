#!/bin/sh
# Regression (#4011): a struct or message literal that names a field its
# type does not declare is one Aether error at that field.
#
# The type checker never looked the names up. A message of one field is
# built positionally, so `Add { m: 1 }` for `message Add { n: int }`
# compiled and set `n`; any other literal failed in the C compiler, at the
# generated C ("'P' has no member named 'y'"). A field a struct gains
# through `using` is set through the embedded field, and the help says how.
#
# The check searches the declared fields while it lists them for the
# message, in a buffer of 255 characters. The search must go on once the
# list is full, or a type with many fields refuses one it declares: the
# last case declares 30 long names and sets the last in a message literal
# and a struct literal.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AETHERC="$ROOT/build/aetherc"

if [ ! -x "$AETHERC" ] && [ ! -x "$AETHERC.exe" ]; then
    echo "  [SKIP] literal_field_unknown: aetherc not built"
    exit 0
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

fail=0

# The declarations every program shares (lines 1 to 9); main() is line 10,
# and the statement under test is line 12.
decls() {
    cat <<'EOF'
message Add { n: int }
message Two { a: int, b: int }
message Ping {}
struct P { x: int }
struct E {}
struct In { x: int }
struct B { using inner: In, y: int }
actor C { receive { Add(n) -> { println(n) } Two(a, b) -> { println(a + b) } Ping -> { println(0) } } }

main() {
    c = spawn(C())
EOF
}

# program NAME STATEMENT
program() {
    { decls; printf '    %s\n    wait_for_idle()\n}\n' "$2"; } > "$TMP/$1.ae"
}

# refuse NAME STATEMENT WHERE MESSAGE HELP
refuse() {
    program "$1" "$2"
    out="$("$AETHERC" --check "$TMP/$1.ae" 2>&1)"
    errors=$(printf '%s\n' "$out" | grep -c '^error')
    first=$(printf '%s\n' "$out" | grep -m1 '^error')
    at=$(printf '%s\n' "$out" | grep -m1 -- '-->' | sed 's/.*\.ae://')
    if [ "$first" != "error[E0200]: $4" ]; then
        echo "  [FAIL] $1: expected \"error[E0200]: $4\", got: $first"
        printf '%s\n' "$out" | sed 's/^/        /' | head -12
        fail=1
    elif [ "$errors" -ne 1 ] || [ "$at" != "$3" ]; then
        echo "  [FAIL] $1: $errors error(s), the first at $at (expected 1, at $3)"
        printf '%s\n' "$out" | sed 's/^/        /' | head -12
        fail=1
    elif ! printf '%s\n' "$out" | grep -q -F "help: $5"; then
        echo "  [FAIL] $1: no help line \"$5\""
        printf '%s\n' "$out" | sed 's/^/        /' | head -12
        fail=1
    else
        echo "  [PASS] $1"
    fi
}

refuse one_field_message 'c ! Add { m: 1 }' 12:15 \
    "message 'Add' has no field 'm'; its fields are n" \
    "did you mean 'n'?"
refuse two_field_message 'c ! Two { b: 7, zz: 9 }' 12:21 \
    "message 'Two' has no field 'zz'; its fields are a, b" \
    "did you mean 'a'?"
refuse empty_message 'c ! Ping { q: 1 }' 12:16 \
    "message 'Ping' has no field 'q'; it has no fields" \
    'build it with no fields: `Ping {}`'
refuse struct 'println(P { y: 5 }.x)' 12:17 \
    "struct 'P' has no field 'y'; its fields are x" \
    "did you mean 'x'?"
refuse struct_far 'println(P { width: 5 }.x)' 12:17 \
    "struct 'P' has no field 'width'; its fields are x" \
    "a literal of 'P' sets only the fields it declares"
refuse empty_struct 'e = E { w: 1 }' 12:13 \
    "struct 'E' has no field 'w'; it has no fields" \
    'build it with no fields: `E {}`'
refuse using_field 'println(B { x: 1, y: 2 }.y)' 12:17 \
    "struct 'B' has no field 'x'; its fields are inner, y" \
    "'x' comes from \`using inner: In\`, and a literal sets that field: \`B { inner: In { x: ... } }\`"

for stmt in 'c ! Add { n: 1 }' 'c ! Two { b: 7, a: 9 }' 'c ! Ping {}' \
            'println(P { x: 5 }.x)' 'println(B { inner: In { x: 1 }, y: 2 }.x)'; do
    program ok "$stmt"
    if "$AETHERC" --check "$TMP/ok.ae" >/dev/null 2>&1; then
        echo "  [PASS] $stmt compiles"
    else
        echo "  [FAIL] $stmt no longer compiles"
        "$AETHERC" --check "$TMP/ok.ae" 2>&1 | sed 's/^/        /' | head -8
        fail=1
    fi
done

# Thirty names of 27 characters: the list passes 255 characters by the tenth.
{
    printf 'message Big {\n'
    i=1; while [ $i -le 30 ]; do printf '    a_rather_long_field_name_%02d: int\n' $i; i=$((i + 1)); done
    printf '}\nstruct BigS {\n'
    i=1; while [ $i -le 30 ]; do printf '    a_rather_long_field_name_%02d: int\n' $i; i=$((i + 1)); done
    printf '}\n'
    cat <<'EOF'
actor A { receive { Big(a_rather_long_field_name_30) -> { println(a_rather_long_field_name_30) } } }
main() {
    s = BigS { a_rather_long_field_name_30: 5 }
    a = spawn(A())
    a ! Big { a_rather_long_field_name_30: s.a_rather_long_field_name_30 }
    wait_for_idle()
}
EOF
} > "$TMP/big.ae"
if "$AETHERC" --check "$TMP/big.ae" >/dev/null 2>&1; then
    echo "  [PASS] the 30th of 30 long field names is found"
else
    echo "  [FAIL] the 30th of 30 long field names is refused"
    "$AETHERC" --check "$TMP/big.ae" 2>&1 | grep '^error' | cut -c1-120 | sed 's/^/        /'
    fail=1
fi

exit $fail
