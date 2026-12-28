#!/bin/sh
# #4260: a compiled package's enums did not reach its importer. The catalog
# recorded none, so the interface named `Color` in a signature and nothing
# declared it: a call of an export with one was refused (E0302), and an
# export with an array of them, or one indexed by them, was left out of the
# library.
#
# The program prints the same against the library as against the source: an
# enum parameter, result, default, struct field, tuple position, fixed array
# and index, a bit set, values written as expressions, and one module's enum
# in another's signature, two modules' enums of one name. An enum of the package is no other type: an int is
# refused for one, as from source.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=binary_import_enums
[ -x "$AE" ] || { echo "  [SKIP] $NAME: ae not built"; exit 0; }

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) SO_EXT=".dll" ;;
    Darwin) SO_EXT=".dylib" ;;
    *)      SO_EXT=".so" ;;
esac

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
cp -R "$SCRIPT_DIR/src" "$SCRIPT_DIR/app.ae" "$WORK/"
cd "$WORK"
export AETHER_HOME="$ROOT"

fail() {
    echo "  [FAIL] $NAME: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}

EXPECTED="green other
6 0
605
6 true
-3 -2 8
true false
5 m
8
6 2 true
1 6
9 0
blue"

OUT="$("$AE" run --lib src app.ae 2>src.log)" || fail "ae run app.ae against the source" src.log
[ "$(printf '%s' "$OUT" | tr -d '\r')" = "$EXPECTED" ] || { echo "$OUT"; fail "the source build printed the wrong values"; }

"$AE" build --emit=lib --package palette --shared-runtime --lib src -o "libpalette$SO_EXT" >lib.log 2>&1 \
    || fail "ae build --emit=lib --package palette" lib.log
if grep -q "skip\|left out" lib.log; then fail "the library left something out" lib.log; fi
"$AE" lib-info "libpalette$SO_EXT" >info.log 2>&1 || fail "ae lib-info" info.log
grep -q "enum Level { Low = -3, Mid = -2, High = 8 }  module: palette.core" info.log \
    || fail "ae lib-info does not list the enum" info.log
mv src source

OUT="$("$AE" run --lib . app.ae 2>bin.log)" || fail "ae run app.ae against the library" bin.log
[ "$(printf '%s' "$OUT" | tr -d '\r')" = "$EXPECTED" ] || { echo "$OUT"; fail "the library build printed the wrong values"; }

printf 'import palette.core\nimport palette.top\n\nmain() { println(core.name(top.Mode.On)) }\n' > wrong.ae
for lib in source .; do
    if "$AE" check --lib "$lib" wrong.ae >wrong.log 2>&1; then
        fail "one enum was taken for another (--lib $lib)" wrong.log
    fi
    grep -q "E0200" wrong.log || fail "the refusal is not the type error (--lib $lib)" wrong.log
done

echo "  [PASS] $NAME: a package's enums, arrays of and by them, and bit sets cross as from source"
