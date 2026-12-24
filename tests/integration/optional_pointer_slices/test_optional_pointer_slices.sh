#!/bin/sh
# `T?[]` and `*T[]` take only what their elements can hold: a struct value
# where a pointer to one goes, a pointer to another struct, and a value the
# optional's payload cannot be are each refused at the element, as for any
# other array literal.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AETHERC="$ROOT/build/aetherc"

if [ ! -x "$AETHERC" ] && [ ! -x "$AETHERC.exe" ]; then
    echo "  [SKIP] optional_pointer_slices: $AETHERC not built"
    exit 0
fi

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp" || true' EXIT
fail=0

expect_error() {  # file, pattern, label
    out="$(AETHER_HOME="$ROOT" "$AETHERC" "$1" "$tmp/out.c" 2>&1)"
    if ! printf '%s' "$out" | grep -q "$2"; then
        echo "  [FAIL] optional_pointer_slices: $3"
        printf '%s\n' "$out" | grep -E "^error|-->" | head -4 | sed 's/^/        /'
        fail=1
    fi
}

cat > "$tmp/value.ae" <<'AE'
struct P { x: int }
main() {
    a = P { x: 1 }
    let ps: *P[] = [a]
    println("${ps.len}")
}
AE
expect_error "$tmp/value.ae" "element 1 is 'P', which an array of '\*P' cannot hold" "a struct value in a *P[] literal was not refused"

cat > "$tmp/other.ae" <<'AE'
struct P { x: int }
struct Q { y: int }
main() {
    q = Q { y: 1 }
    let ps: *P[] = [&q]
    println("${ps.len}")
}
AE
expect_error "$tmp/other.ae" "element 1 is '\*Q', which an array of '\*P' cannot hold" "a *Q in a *P[] literal was not refused"

cat > "$tmp/payload.ae" <<'AE'
main() {
    let xs: int?[] = [1, "two"]
    println("${xs.len}")
}
AE
expect_error "$tmp/payload.ae" "element 2 is 'string', which an array of 'int?' cannot hold" "a string in an int?[] literal was not refused"

if [ "$fail" = 0 ]; then
    echo "  [PASS] optional_pointer_slices: wrong elements of *T[] and T?[] literals are refused"
fi
exit $fail
