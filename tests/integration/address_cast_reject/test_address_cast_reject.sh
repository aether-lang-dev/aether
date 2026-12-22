#!/bin/sh
# `p as T[]`, `p as *T` and `p as fn(...)` view an address, and a cast of
# anything else is E0200 wherever it stands. The check ran only where a cast's
# own type was asked for: `(f.xs as float[])[1]` reached the C compiler as
# "cannot convert to a pointer type", and `("AB" as byte[])[0]` read the
# string's header. The casts that are taken are in
# tests/regression/test_address_cast.ae.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
[ -x "$AE" ] || AE="$ROOT/build/ae.exe"
[ -x "$AE" ] || { echo "  [SKIP] address_cast_reject: ae not built"; exit 0; }

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp" || true' EXIT
fail=0

# refuse <name> <cast spelling> <hint text, or empty> <statement>
refuse() {
    cat > "$tmp/$1.ae" <<AE
struct F { xs: float[] }
struct P { a: int }
takes(x: float) { println("\${x}") }
g(f: *F, s: string, x: float, sl: int[]) {
    arr = [1, 2, 3]
    $4
}
main() { }
AE
    out="$(AETHER_HOME="$ROOT" "$AE" check "$tmp/$1.ae" 2>&1)"
    n="$(printf '%s\n' "$out" | grep -cF "error[E0200]: \`as $2\` cast operand must be a \`ptr\` value")"
    if [ "$n" -ne 1 ]; then
        echo "  [FAIL] address_cast_reject: $1: refused $n times, want once: $4"
        printf '%s\n' "$out" | grep error | head -5 | sed 's/^/        /'
        fail=1
    elif [ -n "$3" ] && ! printf '%s' "$out" | grep -qF "$3"; then
        echo "  [FAIL] address_cast_reject: $1: the hint does not say: $3"
        printf '%s\n' "$out" | grep help | head -5 | sed 's/^/        /'
        fail=1
    fi
}

refuse alone     'T[]'     '(v as ptr) as T[]'      'y = f.xs as float[]'
refuse indexed   'T[]'     '(v as ptr) as T[]'      'y = (f.xs as float[])[1]'
refuse interp    'T[]'     '(v as ptr) as T[]'      'println("${(f.xs as float[])[1]}")'
refuse argument  'T[]'     '(v as ptr) as T[]'      'takes((f.xs as float[])[1])'
refuse stored    'T[]'     '(v as ptr) as T[]'      '(f.xs as float[])[1] = 2.0'
refuse condition 'T[]'     '(v as ptr) as T[]'      'if (f.xs as float[])[1] > 0.5 { println("1") }'
refuse closure   'T[]'     '(v as ptr) as T[]'      'c = || { return (f.xs as float[])[1] }'
refuse string    'T[]'     'string.bytes(s)'        'y = (s as byte[])[0]'
refuse array     'T[]'     '(v[0..] as ptr) as T[]' 'y = (arr as byte[])[4]'
refuse number    'T[]'     ''                       'y = (x as int[])[0]'
refuse member    '*T'      '(v as ptr) as *T'       'y = (sl as *P).a'
refuse call      'fn(...)' '(v as ptr) as fn(...)'  'y = (sl as fn(int) -> int)(3)'

[ "$fail" -eq 0 ] || exit 1
echo "  [PASS] address_cast_reject"
