#!/bin/sh
# A struct holding a distinct-typed field crosses a binary import. The
# library catalog records the type and spells the field by its name, so the
# importer reads a `Handle` as a build from source does. Before, the struct
# was left out of the catalog with a warning, and an export taking or
# returning it lost its source signature; then the field was its base, `int`,
# which the type's own values could not be given to.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
[ -x "$AE" ] || [ -x "$AE.exe" ] || { echo "  [SKIP] binary_import_distinct: ae not built"; exit 0; }

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) SO_EXT=".dll" ;;
    Darwin)                          SO_EXT=".dylib" ;;
    *)                               SO_EXT=".so" ;;
esac

fail() {
    echo "  [FAIL] binary_import_distinct: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
cp "$SCRIPT_DIR/panel.ae" "$SCRIPT_DIR/app.ae" "$WORK/"
cd "$WORK"

AETHER_HOME="$ROOT" "$AE" build --emit=lib panel.ae -o "libpanel$SO_EXT" >lib.log 2>&1 \
    || fail "ae build --emit=lib panel.ae" lib.log
grep -q "left out of the --emit=lib catalog" lib.log && fail "Panel was left out of the catalog" lib.log
rm -f panel.ae

INFO="$(AETHER_HOME="$ROOT" "$AE" lib-info "./libpanel$SO_EXT" 2>&1)" || { echo "$INFO"; fail "ae lib-info"; }
echo "$INFO" | grep -q "Structs:[[:space:]]*1" || { echo "$INFO"; fail "lib-info does not count the struct"; }
echo "$INFO" | grep -q "h: Handle" || { echo "$INFO"; fail "the distinct field is not recorded by its type"; }
echo "$INFO" | grep -q "as: panel_new(n: int) -> Panel" || { echo "$INFO"; fail "panel_new's source signature is missing"; }

# An importer on the static runtime: Panel holds no string, so it may cross.
OUT="$(AETHER_HOME="$ROOT" "$AE" run app.ae 2>run.log)" || { echo "$OUT"; fail "ae run app.ae" run.log; }
echo "$OUT" | grep -q "^OK" || { echo "$OUT"; fail "the importer did not read the struct back"; }

echo "  [PASS] binary_import_distinct: a struct with a distinct-typed field is in the catalog, spelled by its type, and crosses"
