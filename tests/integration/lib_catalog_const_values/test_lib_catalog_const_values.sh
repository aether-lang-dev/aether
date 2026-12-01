#!/bin/sh
# A library's catalog records each exported constant's value as an Aether
# literal. One written as an expression over other constants (`const
# DERIVED = BASE + 1`) was recorded as "", since only a literal initializer
# was rendered; found in the #3892 test, whose DERIVED had no value. Now the
# value is the initializer folded as the compiler folds a constant, with the
# constants it names replaced by their own values: an int, a sum and product
# over two levels, a float, a string and a bool named through another
# constant. A shift, which the compiler leaves to the C compiler, stays ""
# (docs/emit-lib.md says so).
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
NAME=lib_catalog_const_values
AETHERC="$ROOT/build/aetherc"
if [ ! -x "$AETHERC" ] && [ -x "$AETHERC.exe" ]; then AETHERC="$AETHERC.exe"; fi
[ -x "$AETHERC" ] || { echo "  [SKIP] $NAME: aetherc not built"; exit 0; }
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT

if ! (cd "$SCRIPT_DIR" && "$AETHERC" --emit=csrc --lib-package=cat entry.ae "$TMP/cat.c") \
        >"$TMP/aetherc.log" 2>&1; then
    echo "  [FAIL] $NAME: aetherc refused the package library"
    head -20 "$TMP/aetherc.log" | sed 's/^/    /'; exit 1
fi
catalog=$(sed -n '/_aether_lib_consts\[\] = {/,/^};/p' "$TMP/cat.c")
fail=0
# want <name> <type> <value as the C record spells it>
want() {
    line="{ \"$1\", \"$2\", $3 },"
    printf '%s\n' "$catalog" | grep -qF "$line" || {
        echo "  [FAIL] $NAME: no record $line"; fail=1; }
}
want BASE int '"10"'
want DERIVED int '"11"'
want SCALED int '"106"'
want RATE float '"3.0"'
want HALF float '"1.5"'
want GREETING string '"\"hello\""'
want ALIAS string '"\"hello\""'
want ON bool '"true"'
want SWITCHED bool '"true"'
want FLAG int '""'
if [ "$fail" != 0 ]; then printf '%s\n' "$catalog" | sed 's/^/    /'; exit 1; fi
echo "  [PASS] $NAME: constants written over other constants are recorded with their values"
exit 0
