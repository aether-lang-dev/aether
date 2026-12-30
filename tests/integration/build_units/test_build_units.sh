#!/bin/sh
# #4174: `ae build --units=N` compiles the generated C as N units in parallel
# and links them.
#   1. the program does what it does as one unit, at -O2 and at --quick;
#   2. each unit has a part of the program: no unit has all of it, and what
#      is written once (a module's variable, a callback) is in one of them;
#   3. a library exports the names it exports as one unit, and no others, and
#      a program that imports it runs;
#   4. a unit that does not compile fails the build, with the C compiler's
#      message;
#   5. a value that is no number of units, and a build that links nothing
#      here, are refused;
#   6. --jobs=1 compiles one unit after the other (#4302).
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
. "$ROOT/tests/lib/portable.sh"
. "$ROOT/tests/lib/same_bytes.sh"
AE="$ROOT/build/ae"
[ -x "$AE" ] || { echo "  [SKIP] build_units: ae not built"; exit 0; }
export AETHER_HOME="$ROOT"

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) SO_EXT=".dll"; EXE=".exe" ;;
    Darwin) SO_EXT=".dylib"; EXE="" ;;
    *)      SO_EXT=".so"; EXE="" ;;
esac

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
cp "$SCRIPT_DIR/units.ae" "$WORK/"
cp -R "$SCRIPT_DIR/../binary_import_package/src" "$SCRIPT_DIR/../binary_import_package/app.ae" "$WORK/"
cd "$WORK"
# Its own cache: a cached program is not compiled, and the compiles are counted.
export AETHER_CACHE_DIR="$WORK/cache"

fail() {
    echo "  [FAIL] build_units: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}

# 1.
"$AE" build -o one units.ae >one.log 2>&1 || fail "the build as one unit" one.log
./one$EXE >one.out 2>&1 || fail "the program as one unit" one.out
for how in "" --quick; do
    "$AE" build -v $how --units=4 -o four units.ae >four.log 2>&1 || fail "ae build $how --units=4" four.log
    grep -q "compiled as one unit" four.log && fail "the program was not divided" four.log
    [ "$(grep -c 'DAETHER_UNIT=' four.log)" -eq 4 ] || fail "not four compiles" four.log
    ./four$EXE >four.out 2>&1 || fail "the program as four units ($how)" four.out
    same_bytes one.out four.out || fail "four units print something else ($how)" four.out
done

# 2.
"$ROOT/build/aetherc" --units=3 units.ae units.c >/dev/null 2>&1 || fail "aetherc --units=3"
grep -q '^// aether-units: 3$' units.c || fail "the C does not say it has three units"
for f in step0 step7; do
    [ "$(grep -c "^int $f(.*{" units.c)" -eq 1 ] || fail "$f is not written once"
done
# #4202: a GCC with emulated TLS does not assemble a thread-local that has a
# link name of its own, and not every Windows GCC here is one.
grep -q "_AE_CTX_TLS.* AETHER_UNIT_TLS_SYM(" units.c || fail "no thread-local is shared"
if grep -q "_AE_CTX_TLS.* AETHER_UNIT_SYM(" units.c; then fail "a thread-local has a link name of its own"; fi
for k in 0 1 2; do
    grep -q "^#if AETHER_UNIT_IN($k)" units.c || fail "unit $k has nothing"
done

# Without AETHER_UNIT the same file is the whole program.
if command -v gcc >/dev/null 2>&1; then
    gcc units.c -o whole $("$AE" cflags | sed "s/-laether_main//") >whole.log 2>&1 || fail "the divided C as one file" whole.log
    ./whole$EXE >whole.out 2>&1 || fail "the divided C as one program" whole.out
    same_bytes one.out whole.out || fail "the divided C as one file prints something else" whole.out
fi

# 3.
"$AE" build --emit=lib --package gamekit -o "libone$SO_EXT" >lib1.log 2>&1 || fail "the library as one unit" lib1.log
"$AE" build --emit=lib --package gamekit --units=3 -o "libgamekit$SO_EXT" >lib3.log 2>&1 \
    || fail "ae build --emit=lib --units=3" lib3.log
grep -q "compiled as one unit" lib3.log && fail "the library was not divided" lib3.log
# On Windows the import library's names say what the DLL exports.
exports() {
    case "$SO_EXT" in
        .dll) objdump -p "$1" | awk '/Ordinal\/Name Pointer/ { t = 1; next } t && !NF { exit } t && /\[/ { print $NF }' ;;
        .dylib) nm -gU "$1" | awk '{ print $NF }' ;;
        *) nm -D --defined-only "$1" | awk '{ print $NF }' ;;
    esac | sort
}
if command -v nm >/dev/null 2>&1; then
    exports "./libone$SO_EXT" >one.sym
    exports "./libgamekit$SO_EXT" >three.sym
    grep -q aether_gamekit_core__create one.sym || fail "the exports could not be read" one.sym
    same_bytes one.sym three.sym || fail "the library's exports differ" three.sym
fi
rm -rf src "libone$SO_EXT"
"$AE" run app.ae >app.out 2>&1 || fail "a program importing the library" app.out
grep -q "^OK" app.out || fail "the importing program's checks" app.out

# 4.
cat >bad.ae <<'AE'
@cflags("-DAETHER_MAYBE_UNUSED=no_such_type")
main() { println("x") }
AE
if "$AE" build --units=2 -o bad bad.ae >bad.log 2>&1; then fail "a unit that does not compile built" bad.log; fi
grep -q "compiling unit [01] of 2" bad.log || fail "the failing unit is not named" bad.log

# 5.
for v in 0 -1 65 x 3x ""; do
    if "$AE" build "--units=$v" -o no units.ae >no.log 2>&1; then fail "--units='$v' was accepted"; fi
    grep -q "takes auto or a number from 1 to" no.log || fail "--units='$v': no reason given" no.log
done
if "$AE" build --emit=obj --units=2 -o no.o units.ae >no.log 2>&1; then fail "--emit=obj --units=2 was accepted"; fi
grep -q "not available with --emit=obj" no.log || fail "--emit=obj: no reason given" no.log
"$AE" build --units=auto -o auto units.ae >auto.log 2>&1 || fail "ae build --units=auto" auto.log
./auto$EXE >auto.out 2>&1
same_bytes one.out auto.out || fail "--units=auto prints something else" auto.out

# 6. The C compiler here writes a line as it starts and as it ends: run one at
# a time, a unit ends before the next one starts.
cat >cc-turns.sh <<'SH'
case " $* " in
    *" -DAETHER_UNIT="*) ;;
    *) exec ${REAL_CC:-gcc} "$@" ;;
esac
echo start >>"$TURNS"
${REAL_CC:-gcc} "$@"
rc=$?
echo end >>"$TURNS"
exit $rc
SH
TURNS="$WORK/order.txt" REAL_CC="${AE_CC:-${CC:-gcc}}" AE_CC="sh $WORK/cc-turns.sh" \
    "$AE" build --units=3 --jobs=1 -o turns units.ae >turns.log 2>&1 || fail "ae build --units=3 --jobs=1" turns.log
./turns$EXE >turns.out 2>&1 || fail "the program compiled one unit at a time" turns.out
same_bytes one.out turns.out || fail "--jobs=1 prints something else" turns.out
printf 'start\nend\nstart\nend\nstart\nend\n' >turns.want
same_bytes turns.want order.txt || fail "--jobs=1 ran units at the same time" order.txt
for v in 0 -1 65 x 3x ""; do
    if "$AE" build "--jobs=$v" -o no units.ae >no.log 2>&1; then fail "--jobs='$v' was accepted"; fi
    grep -q "takes a number from 1 to" no.log || fail "--jobs='$v': no reason given" no.log
done

echo "  [PASS] build_units: units of the generated C build one program and one library"
