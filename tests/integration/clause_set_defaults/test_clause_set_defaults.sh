#!/bin/sh
# #4262: a function in several clauses is one function, but a call read the
# default arguments of its last clause alone: one written on another clause
# was no default ("expects 2 argument(s), got 1"). A library built from the
# function recorded its first clause's, so an importer was given another
# value than a source build.
#
# A default is the function's whichever clause it is written on, the same
# from source and from the library. Two different ones for a parameter are a
# warning (W1009) at the one that is not used. A `none` default for a
# parameter with no type is refused with a message (it was an error in the
# generated C).

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=clause_set_defaults
if [ ! -x "$AE" ] && [ ! -x "$AE.exe" ]; then
    echo "  [SKIP] $NAME: ae not built"
    exit 0
fi
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) SO_EXT=".dll" ;;
    Darwin) SO_EXT=".dylib" ;;
    *)      SO_EXT=".so" ;;
esac

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
cp -R "$SCRIPT_DIR/src" "$SCRIPT_DIR"/*.ae "$WORK/"
cd "$WORK" || exit 1
export AETHER_HOME="$ROOT"
fail() {
    echo "  [FAIL] $NAME: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}

EXPECTED="7 8 3
9 10
15 215 235 214"
OUT="$("$AE" run --lib src app.ae 2>src.log)" || fail "ae run against the source" src.log
[ "$(printf '%s' "$OUT" | tr -d '\r')" = "$EXPECTED" ] || { echo "$OUT"; fail "wrong values from source"; }

"$AE" build --emit=lib --package cl --shared-runtime --lib src -o "libcl$SO_EXT" >lib.log 2>&1 \
    || fail "ae build --emit=lib --package cl" lib.log
grep -q "W1009" lib.log && fail "one default on one clause was warned of" lib.log
mv src source
OUT="$("$AE" run --lib . app.ae 2>bin.log)" || fail "ae run against the library" bin.log
[ "$(printf '%s' "$OUT" | tr -d '\r')" = "$EXPECTED" ] || { echo "$OUT"; fail "wrong values from the library"; }

OUT="$("$AE" run differ.ae 2>differ.log)" || fail "two different defaults stopped the build" differ.log
[ "$(printf '%s' "$OUT" | tr -d '\r')" = "9 10 6 7" ] || { echo "$OUT"; fail "the later clause's default was not used"; }
"$AE" check differ.ae >differ.log 2>&1 || fail "ae check differ.ae" differ.log
[ "$(grep -c 'warning\[W1009\]' differ.log)" = 1 ] || fail "expected one W1009" differ.log
grep -q "differ.ae:2:18" differ.log || fail "W1009 is not at the default that is not used" differ.log

"$AE" check no_type.ae >no_type.log 2>&1 && fail "a parameter of no type passed" no_type.log
[ "$(grep -c 'error\[' no_type.log)" = 1 ] || fail "expected one error" no_type.log
grep -q "the type of parameter 'b' is not known" no_type.log || fail "the error does not say why" no_type.log

echo "  [PASS] $NAME: a default is the function's, whichever clause it is on, from source and library"
