#!/bin/sh
# `==` on two arrays, slices, structs, tuples or sums is refused: two arrays
# compared addresses, and the rest failed in the C compiler. An array beside
# `null` or a pointer, and an optional beside `none`, still compare.
# W1016: a long given to an `int` parameter, which keeps its low 32 bits.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=whole_compare_and_long_arg
if [ ! -x "$AE" ] && [ ! -x "$AE.exe" ]; then echo "  [SKIP] $NAME: ae not built"; exit 0; fi
TMP="$(mktemp -d)" || exit 1
trap 'rm -rf "$TMP"' EXIT
cp "$SCRIPT_DIR/warns.ae" "$TMP/" && cd "$TMP" || exit 1

fail() {
    echo "  [FAIL] $NAME: $1"
    sed 's/^/    /' log | head -40
    exit 1
}

# $1 = the two types as the message names them, $2 = what follows, $3 = body
refused() {
    printf 'struct P { x: int }\nstruct Q { y: int }\ntype S = P | Q\npair() -> (int, int) { return 1, 2 }\nmain() {\n%s\n}\n' "$3" >case.ae
    if "$AE" check case.ae >log 2>&1; then fail "accepted: $3"; fi
    grep -qF "compares '$1': whole $2 are not compared" log || fail "not the message: $3"
}
refused "int[3]' with 'int[3]" "arrays and slices" \
    'int[3] a = [1, 2, 3]
int[3] b = [1, 2, 3]
println(a == b)'
refused "int[]' with 'int[]" "arrays and slices" \
    'int[] a = [1]
int[] b = [1]
println(a != b)'
refused "P' with 'P" structs 'a = P { x: 1 }
println(a == a)'
grep -qF "call \`P_eq(a, b)\`" log || fail "no hint at @derive(eq)"
refused "P' with 'P" structs 'P? a = P { x: 1 }
P? b = none
println(a == b)'
refused "S' with 'S" sums 'S a = P { x: 1 }
S b = Q { y: 1 }
println(a == b)'

cat >kept.ae <<'AE'
struct P { x: int }
main() {
    int[] a = []
    P? o = none
    int? n = 3
    string s = "x"
    int[2] f = [1, 2]
    println("${a == null} ${a == []} ${o == none} ${n == 3} ${s == "x"} ${f != null}")
}
AE
"$AE" run kept.ae >log 2>&1 || fail "kept.ae does not run"
grep -q '^true true true true true true$' log || fail "kept.ae printed something else"

"$AE" check warns.ae >log 2>&1 || fail "warns.ae does not check"
got="$(grep -A1 'warning\[W1016\]' log | sed -n 's/.*warns\.ae:\([0-9]*\):.*/\1/p' | tr '\n' ' ')"
[ "$got" = "12 13 14 " ] || fail "W1016 at lines '$got', expected '12 13 14 '"
echo "  [PASS] $NAME: whole values are not compared, and a long cut to an int is warned about"
