#!/bin/sh
# #4107, #4100: exports a compiled package's importer could not call.
#
#   - #4107: a long signature (here 64 parameters with long names) was cut
#     short in the importer's stub, mid-name, so every export of the module
#     failed to parse; and the structs of a package module whose name has
#     no dot (`sample`) kept their C names in its stub, so `sample.Value`
#     named no type.
#   - #4100: an export returning a tuple, or taking a slice, was left out
#     of the library with a warning. A tuple now crosses as its struct and
#     a slice as itself (the stub declares it `@aether`), so the bounds
#     check in the library still has the length.
#   - #4158: an export returning a slice was still left out (`squares`, a
#     fresh buffer; `middle`, a part of its parameter), so the importer had
#     no such function. It returns the slice itself (`-> T[] @aether` in
#     the stub), length included. A library with its own runtime is refused
#     for it: the buffer's count is that runtime's.
#   - #4247: an export taking a fixed array (`at: float[4]`) was left out
#     too. It takes a pointer to the caller's elements, as C passes one, and
#     copies them, so its writes stay its own.
#   - #4258: one returning a fixed array was. It returns the struct the
#     generated function does (`-> T[N] @aether` in the stub), alone or in
#     a tuple.
#
# The program prints the same against the library as against the source,
# and a library with its own runtime is refused for a tuple or a slice
# that holds strings, which two runtimes cannot free each other's.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=binary_import_signatures
[ -x "$AE" ] || { echo "  [SKIP] $NAME: ae not built"; exit 0; }

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) SO_EXT=".dll"; EXE=".exe" ;;
    Darwin) SO_EXT=".dylib"; EXE="" ;;
    *)      SO_EXT=".so"; EXE="" ;;
esac

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
cp -R "$SCRIPT_DIR/src" "$SCRIPT_DIR/app.ae" "$SCRIPT_DIR/oob.ae" "$WORK/"
cd "$WORK"
export AETHER_HOME="$ROOT"

fail() {
    echo "  [FAIL] $NAME: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}

# The long exports, written out here: 64 parameters each.
PARAMS=""
SUM=""
ARGS=""
i=0
while [ $i -lt 64 ]; do
    sep=""; [ $i -gt 0 ] && sep=", "
    PARAMS="$PARAMS${sep}a_rather_long_parameter_name_$i: int"
    SUM="$SUM${sep:+ + }a_rather_long_parameter_name_$i"
    ARGS="$ARGS${sep}$i"
    i=$((i + 1))
done
cat >> src/sample/module.ae <<AE

add($PARAMS, last: Value) -> int { return last.x + $SUM }

label($PARAMS, tail: string = "tail") -> string { return tail }
AE
sed -e "s/ARGS_HERE/$ARGS/g" app.ae > app.tmp && mv app.tmp app.ae

EXPECTED="2017
tail
end
n21 42
15
5
a,b,c
a-b-c
3 2
4 14 9
2 2 3
3.5 9.5
7 1 200
b42 q2
102 1
7.25
true
7 9 6
l3 m3 m42 q2
3 10 5 5
t3 u3 3 1.5 6"

OUT="$("$AE" run --lib src app.ae 2>src.log)" || fail "ae run app.ae against the source" src.log
[ "$(printf '%s' "$OUT" | tr -d '\r')" = "$EXPECTED" ] || { echo "$OUT"; fail "the source build printed the wrong values"; }

"$AE" build --emit=lib --package sample --shared-runtime --lib src -o "libsample$SO_EXT" >lib.log 2>&1 \
    || fail "ae build --emit=lib --package sample" lib.log
if grep -q "skip" lib.log; then fail "the library left an export out" lib.log; fi
# From here `import sample` must find the library: with src/ on the search
# path it found the source instead.
mv src source

OUT="$("$AE" run --lib . app.ae 2>bin.log)" || fail "ae run app.ae against the library" bin.log
[ "$(printf '%s' "$OUT" | tr -d '\r')" = "$EXPECTED" ] || { echo "$OUT"; fail "the library build printed the wrong values"; }

# The library's bounds check sees the slice's length.
"$AE" run --lib . oob.ae >oob.out 2>&1 && fail "an index past the slice did not panic" oob.out
grep -q "out of range for length 5" oob.out || fail "the panic does not name the slice's length" oob.out

# Its own runtime: a tuple or a slice holding strings is refused.
mkdir own
"$AE" build --emit=lib --package sample --lib source -o "own/libsample$SO_EXT" >own.log 2>&1 \
    || fail "ae build --emit=lib --package sample (own runtime)" own.log
cp app.ae own/
if (cd own && "$AE" build --lib . app.ae -o "app$EXE") >refuse.log 2>&1; then
    fail "an own-runtime library passing strings in a tuple was accepted" refuse.log
fi
grep -q "\`named\` passes (string, int), which holds strings" refuse.log || fail "the tuple refusal is missing" refuse.log
grep -q "\`join\` passes string\[\], which holds strings" refuse.log || fail "the slice refusal is missing" refuse.log
grep -q "\`second\` passes string\[2\], which holds strings" refuse.log || fail "the fixed array refusal is missing" refuse.log
grep -q "\`labels\` passes string\[2\], which holds strings" refuse.log || fail "the fixed array result refusal is missing" refuse.log
grep -q "\`squares\` returns int\[\], whose buffer the library's own copy of the runtime counts" refuse.log \
    || fail "the slice result refusal is missing" refuse.log

echo "  [PASS] $NAME: long signatures, an undotted package's structs, tuples, slice parameters and results, and fixed array parameters and results cross a compiled package"
