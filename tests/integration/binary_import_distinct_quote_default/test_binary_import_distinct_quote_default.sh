#!/bin/sh
# #4101, #4102, #4103: what a compiled package's importer used to lose.
#
# The library's catalog spelled a distinct type as its base and kept only
# literal defaults, so an Aether program importing the compiled package:
#   - could not name an exported distinct type (E0302), and so could not
#     cast to it either (#4101);
#   - could not give a trailing quote to an export taking a quote.Tree,
#     itself a distinct type, recorded as `ptr` (E0802, #4102);
#   - had to pass an argument whose default is a call, `point(3.0)` (E0200,
#     #4103).
# Each worked against the source. The catalog (schema 1.14) now records the
# library's distinct types and names them in its source signatures, which
# also carry a call default, and the importer's stub declares them. The
# distinct types keep their identity: an unrelated distinct type over the
# same base, or a bare int, is refused where one is wanted.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=binary_import_distinct_quote_default
[ -x "$AE" ] || { echo "  [SKIP] $NAME: ae not built"; exit 0; }

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) SO_EXT=".dll"; EXE=".exe" ;;
    Darwin) SO_EXT=".dylib"; EXE="" ;;
    *)      SO_EXT=".so"; EXE="" ;;
esac

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
cp -R "$SCRIPT_DIR/src" "$SCRIPT_DIR/app.ae" "$SCRIPT_DIR/mix.ae" "$SCRIPT_DIR/raw.ae" "$WORK/"
cd "$WORK"
export AETHER_HOME="$ROOT"

fail() {
    echo "  [FAIL] $NAME: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}

EXPECTED="7
8
7
6.000000
3.000000
7"

# Against the source: the behaviour the compiled package has to match.
OUT="$("$AE" run app.ae 2>src.log)" || fail "ae run app.ae against the source" src.log
[ "$(printf '%s' "$OUT" | tr -d '\r')" = "$EXPECTED" ] || { echo "$OUT"; fail "the source build printed the wrong values"; }

"$AE" build --emit=lib --package sample -o "libsample$SO_EXT" >lib.log 2>&1 \
    || fail "ae build --emit=lib --package sample" lib.log

INFO="$("$AE" lib-info "./libsample$SO_EXT" 2>&1)" || fail "ae lib-info"
echo "$INFO" | grep -q "Schema:[[:space:]]*1\.14" || { echo "$INFO"; fail "schema is not 1.14"; }
echo "$INFO" | grep -q "Requires:.*distinct_types" || { echo "$INFO"; fail "distinct_types is not a duty"; }
echo "$INFO" | grep -q "type Unit = distinct int" || { echo "$INFO"; fail "Unit is not recorded"; }
echo "$INFO" | grep -q "type Other = distinct int" || { echo "$INFO"; fail "Other is not recorded"; }
echo "$INFO" | grep -q "as: double_unit(u: Unit) -> Unit" || { echo "$INFO"; fail "double_unit's signature does not name Unit"; }
echo "$INFO" | grep -q "as: capture(n: int, tree: quote.Tree) -> int" \
    || { echo "$INFO"; fail "capture's signature does not name quote.Tree"; }
echo "$INFO" | grep -q "as: value(arg: .*Point = point(3.0), scale: float = 2.0) -> float" \
    || { echo "$INFO"; fail "value's signature does not carry the call default"; }

rm -rf src   # every import of sample now resolves to the library

OUT="$("$AE" run app.ae 2>run.log)" || { echo "$OUT"; fail "ae run app.ae against the library" run.log; }
[ "$(printf '%s' "$OUT" | tr -d '\r')" = "$EXPECTED" ] || { echo "$OUT"; fail "against the library, app.ae printed other values than against the source"; }

"$AE" build app.ae -o app >app.log 2>&1 || fail "ae build app.ae" app.log
OUT2="$(./app$EXE 2>&1)" || { echo "$OUT2"; fail "the built program failed"; }
[ "$(printf '%s' "$OUT2" | tr -d '\r')" = "$EXPECTED" ] || { echo "$OUT2"; fail "the built program printed the wrong values"; }

# Identity: an Other is not a Unit, and an int is not one either.
if "$AE" build mix.ae -o mix >mix.log 2>&1; then
    fail "an Other was accepted where a Unit is wanted"
fi
grep -q "expected Unit, got Other" mix.log || fail "mix.ae was refused, but not for the Other it passes" mix.log
if "$AE" build raw.ae -o raw >raw.log 2>&1; then
    fail "an int was accepted where a Unit is wanted"
fi
grep -q "expected Unit, got int" raw.log || fail "raw.ae was refused, but not for the int it passes" raw.log

echo "  [PASS] $NAME: distinct types, a quote.Tree parameter and a call default cross a compiled package"
