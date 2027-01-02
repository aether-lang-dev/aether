#!/bin/sh
# An ELF library names itself by its file name, and its catalog can be read
# without loading it (RexxAE).
#
# Without a soname a program linked against the library recorded the full
# path the library was built at, and did not start once the two were moved,
# whatever LD_LIBRARY_PATH said. And `ae` asked the loaded library for its
# catalog, so one built for another machine could not be read at all.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
. "$ROOT/tests/lib/same_bytes.sh"
AE="$ROOT/build/ae"
[ -x "$AE" ] || { echo "  [SKIP] library_soname: ae not built"; exit 0; }
case "$(uname -s)" in
    Linux|FreeBSD) ;;
    *) echo "  [SKIP] library_soname: not an ELF platform"; exit 0 ;;
esac

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
mkdir "$WORK/src" "$WORK/app" "$WORK/made" "$WORK/moved" "$WORK/other"
cp "$SCRIPT_DIR/rich.ae" "$WORK/src/"
cp "$SCRIPT_DIR/app.ae" "$WORK/app/"
cd "$WORK/app"
export AETHER_HOME="$ROOT"

fail() {
    echo "  [FAIL] library_soname: $1"
    if [ -n "$2" ]; then head -20 "$2" | sed 's/^/    /'; fi
    exit 1
}
WANT="hi bob 1 12 -7 5"

"$AE" build --emit=lib "$WORK/src/rich.ae" -o "$WORK/made/librich.so" >lib.log 2>&1 \
    || fail "the library did not build" lib.log
"$AE" build app.ae --lib "$WORK/made" -o "$WORK/moved/app" >app.log 2>&1 \
    || fail "the program did not build" app.log

# ---- 1. program and library moved together ----------------------------
mv "$WORK/made/librich.so" "$WORK/moved/"
got="$(LD_LIBRARY_PATH="$WORK/moved" "$WORK/moved/app" 2>run.log)" || fail "the moved program did not start" run.log
[ "$got" = "$WANT" ] || fail "the moved program printed '$got'"

# ---- 2. a library renamed after its build is said to be ----------------
cp "$WORK/moved/librich.so" "$WORK/other/rich.so"
"$AE" build app.ae --lib "$WORK/other" -o renamed >renamed.log 2>&1 || fail "a renamed library did not link" renamed.log
grep -q "names itself librich.so" renamed.log || fail "nothing said of a renamed library" renamed.log

# ---- 3. the catalog of a library no loader here takes ------------------
# The same library marked as for a machine there is none of (e_machine, the
# two bytes at 18): `ae lib-info` has to say all it says of the loaded one.
cp "$WORK/moved/librich.so" "$WORK/other/foreign.so"
printf '\376\376' | dd of="$WORK/other/foreign.so" bs=1 seek=18 conv=notrunc 2>/dev/null
"$AE" lib-info "$WORK/moved/librich.so" >loaded.txt 2>&1 || fail "lib-info" loaded.txt
"$AE" lib-info "$WORK/other/foreign.so" >read.txt 2>&1 || fail "lib-info of a library that does not load" read.txt
sed 1d loaded.txt >loaded.body
sed 1d read.txt >read.body
same_bytes loaded.body read.body || fail "the two readings differ: read from the file it is" read.txt
grep -q "captures n: int" read.body || fail "no closure record read" read.txt
grep -q "greet(name: string\|greet(n: string" read.body || fail "no source signature read" read.txt

# ---- 4. a file with no catalog, and one cut short ----------------------
head -c 3000 "$WORK/other/foreign.so" >"$WORK/other/cut.so"
if "$AE" lib-info "$WORK/other/cut.so" >cut.txt 2>&1; then fail "lib-info read a library cut short" cut.txt; fi
grep -q "dlopen failed" cut.txt || fail "no reason given for the cut library" cut.txt

echo "  [PASS] library_soname: a program moves with its library, and a library that does not load is read"
