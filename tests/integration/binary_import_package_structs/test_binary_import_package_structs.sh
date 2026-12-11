#!/bin/sh
# Two modules of one package library each define a struct Weather.
#
# A package library names each struct of its modules by the module's path,
# atlas_sky__Weather and atlas_ground__Weather, as it names their functions,
# so the two are two C types; its catalog (schema 1.12) records each one's
# module and source name. An importer declares each in its own module's
# stub and spells the other module's as an import of that stub, so a host
# writes sky.Weather and reaches ground's through world's Day without
# importing atlas.ground. Before, the library build failed with E0200:
# "struct 'Weather' is defined differently in two modules".
#
# world.forecast also has a parameter named with a keyword (`state`) and
# defaults, and world.COLD is negative: the catalog records the defaults and
# the constant, and the stub escapes the name, so all three read as they do
# against the source.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
[ -x "$AE" ] || { echo "  [SKIP] binary_import_package_structs: ae not built"; exit 0; }

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) SO_EXT=".dll"; EXE=".exe" ;;
    Darwin) SO_EXT=".dylib"; EXE="" ;;
    *)      SO_EXT=".so"; EXE="" ;;
esac

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
cp -R "$SCRIPT_DIR/src" "$SCRIPT_DIR/app.ae" "$WORK/"
cd "$WORK"

fail() {
    echo "  [FAIL] binary_import_package_structs: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}

AETHER_HOME="$ROOT" "$AE" build --emit=lib --package atlas -o "libatlas$SO_EXT" >lib.log 2>&1 \
    || fail "ae build --emit=lib --package atlas" lib.log
[ -f "libatlas$SO_EXT" ] || fail "libatlas$SO_EXT not produced"

INFO="$(AETHER_HOME="$ROOT" "$AE" lib-info "./libatlas$SO_EXT" 2>&1)" || fail "ae lib-info"
echo "$INFO" | grep -q "Schema:[[:space:]]*1\.12" || { echo "$INFO"; fail "schema is not 1.12"; }
echo "$INFO" | grep -q "atlas_sky__Weather" || { echo "$INFO"; fail "sky's Weather is not atlas_sky__Weather"; }
echo "$INFO" | grep -q "atlas_ground__Weather" || { echo "$INFO"; fail "ground's Weather is not atlas_ground__Weather"; }

rm -rf src   # every import of atlas.* now resolves to the library

OUT="$(AETHER_HOME="$ROOT" "$AE" run app.ae 2>run.log)" || { echo "$OUT"; fail "ae run app.ae" run.log; }
echo "$OUT" | grep -q "^OK" || { echo "$OUT"; fail "ae run app.ae did not pass its checks"; }

AETHER_HOME="$ROOT" "$AE" build app.ae -o app >app.log 2>&1 || fail "ae build app.ae" app.log
OUT2="$(./app$EXE 2>&1)" || { echo "$OUT2"; fail "the built host failed"; }
echo "$OUT2" | grep -q "^OK" || { echo "$OUT2"; fail "the built host did not pass its checks"; }

echo "  [PASS] binary_import_package_structs: two modules' structs of one name, one library"
