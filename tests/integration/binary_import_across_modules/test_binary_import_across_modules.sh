#!/bin/sh
# A compiled package's importer keeps what one of its modules takes from
# another: a struct field of the other's distinct type, and a default
# argument that calls the other's function. Both were lost: the field came
# back as the type's base (E0200 for a `vec4` given to it), and the argument
# had to be passed. #4101 and #4103 fixed each inside one module.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=binary_import_across_modules
[ -x "$AE" ] || { echo "  [SKIP] $NAME: ae not built"; exit 0; }

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) SO_EXT=".dll" ;;
    Darwin) SO_EXT=".dylib" ;;
    *)      SO_EXT=".so" ;;
esac

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
cp -R "$SCRIPT_DIR/src" "$SCRIPT_DIR/app.ae" "$SCRIPT_DIR/mix.ae" "$WORK/"
cd "$WORK"
export AETHER_HOME="$ROOT"

fail() {
    echo "  [FAIL] $NAME: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}

EXPECTED="16 15 9 3 1.5"

OUT="$("$AE" run app.ae 2>src.log)" || fail "ae run app.ae against the source" src.log
[ "$(printf '%s' "$OUT" | tr -d '\r')" = "$EXPECTED" ] || { echo "$OUT"; fail "the source build printed the wrong values"; }

"$AE" build --emit=lib --package pk --lib src -o "libpk$SO_EXT" >lib.log 2>&1 \
    || fail "ae build --emit=lib --package pk" lib.log

"$AE" lib-info "./libpk$SO_EXT" >info.log 2>&1 || fail "ae lib-info" info.log
grep -q "Schema:[[:space:]]*1\.17" info.log || fail "schema is not 1.17" info.log
grep -q "Requires:.*package_names" info.log || fail "package_names is not a duty" info.log

# From here on only the library is there to import.
mv src gone
OUT="$("$AE" run app.ae 2>lib.log)" || fail "ae run app.ae against the library" lib.log
[ "$(printf '%s' "$OUT" | tr -d '\r')" = "$EXPECTED" ] || { echo "$OUT"; fail "the library build printed the wrong values"; }

# The field keeps the type's identity: a bare int is refused, as from source.
if "$AE" check mix.ae >mix.log 2>&1; then fail "an int was taken where a Unit is wanted" mix.log; fi
grep -q "Unit" mix.log || fail "the refusal does not name Unit" mix.log

echo "  [PASS] $NAME: fields and defaults that name another module's types and functions"
