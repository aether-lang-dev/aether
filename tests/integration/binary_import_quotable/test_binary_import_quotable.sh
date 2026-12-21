#!/bin/sh
# #4138: a quote that calls a compiled package's @quotable function.
#
# The importer's stub binds each export with an extern, so a quote in the
# program calling one got a plain CALL with no helpers: another tree, and
# another hash, than the same program built against the package's source,
# without a word. The catalog (schema 1.16) now carries each @quotable
# export's lowered tree with every @quotable helper it reaches, the stub
# declares it beside the function (`const __aeq_<fn>`), and the compiler
# takes it as the function's quote helper. `quote_trees` is a duty, so an
# importer that does not carry the trees refuses the library.
#
# Covered: a helper reaching one in another module of the package, a
# one-line helper, two quotes sharing a helper, a quote calling none, and a
# tree the compiler cannot read (E0806), never a different tree.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=binary_import_quotable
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
. "$ROOT/tests/lib/same_bytes.sh"

fail() {
    echo "  [FAIL] $NAME: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}

# Against the source: the trees the compiled package has to give.
"$AE" run app.ae >src.out 2>src.log || fail "ae run app.ae against the source" src.log
[ "$(grep -c ' helpers 2' src.out)" = "2" ] || { cat src.out; fail "the source build's quotes do not reach two helpers each"; }

"$AE" build --emit=lib --package sky -o "libsky$SO_EXT" >lib.log 2>&1 \
    || fail "ae build --emit=lib --package sky" lib.log

INFO="$("$AE" lib-info "./libsky$SO_EXT" 2>&1)" || fail "ae lib-info"
echo "$INFO" | grep -q "Schema:[[:space:]]*1\.16" || { echo "$INFO"; fail "schema is not 1.16"; }
echo "$INFO" | grep -q "Requires:.*quote_trees" || { echo "$INFO"; fail "quote_trees is not a duty"; }

rm -rf src   # every import of sky.* now resolves to the library

"$AE" run app.ae >lib.out 2>run.log || { cat lib.out; fail "ae run app.ae against the library" run.log; }
if ! same_bytes src.out lib.out; then
    echo "    against the source:";  sed 's/^/      /' src.out | head -8
    echo "    against the library:"; sed 's/^/      /' lib.out | head -8
    fail "against the library, the quotes got other trees than against the source"
fi

# A tree this compiler cannot read is refused (E0806), never taken as some
# other tree. Its header is changed in place, same length and still hex.
if command -v perl >/dev/null 2>&1; then
    cp "libsky$SO_EXT" good.lib
    perl -pi -0777 -e 's/414551313b/414551323b/g' "libsky$SO_EXT"
    if [ "$(uname -s)" = Darwin ]; then
        # The edit voids the library's signature, which dlopen checks.
        codesign -f -s - "libsky$SO_EXT" >/dev/null 2>&1 || fail "codesign of the edited library"
    fi
    if "$AE" run app.ae >bad.out 2>bad.log; then
        fail "a package tree this compiler cannot read was taken"
    fi
    grep -q "E0806" bad.log || fail "the unreadable tree was refused, but not with E0806" bad.log
    grep -q "@quotable function 'is_sky' cannot be read" bad.log \
        || fail "E0806 does not name is_sky" bad.log
    cp good.lib "libsky$SO_EXT"
else
    echo "  [note] $NAME: no perl here, the unreadable-tree check did not run"
fi

echo "  [PASS] $NAME: a quote calling a compiled package's @quotable function gets the source build's tree"
