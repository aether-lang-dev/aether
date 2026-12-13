#!/bin/sh
# A package library's builder declared `builder NAME(...) with <factory>`,
# imported from the library.
#
# From source a call makes the builder's config with the factory, and the
# block's calls (canvas.box, which casts its _ctx to a Node) add to that
# object. The stub `ae` writes for a binary import declared the builder with
# no factory, and the catalog recorded none, so the call made a map: box
# read the map as a Node and the program crashed (Ae3D's hudvg.draw in
# list_add_raw). The catalog (schema 1.13) names each builder's factory,
# with the builder_factory duty, and the stub declares `with frame_new`.
#
# A block left early gives its config back through frame_free, the release
# beside a `<stem>_new` factory (#2791). From source, nothing called
# frame_free, so the prune dropped it and the release was never made; it is
# kept with its factory now. A builder whose factory the library does not
# export is left out of the stub, with a warning, and the rest still works.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
[ -x "$AE" ] || [ -x "$AE.exe" ] || { echo "  [SKIP] binary_import_builder_factory: ae not built"; exit 0; }
# The builders use their config, which needs one runtime: the shared one.
[ -d "$ROOT/build/shared" ] || { echo "  [SKIP] binary_import_builder_factory: no shared runtime built"; exit 0; }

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
    echo "  [FAIL] binary_import_builder_factory: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}

# From source: the factory's object, and the release on an early exit.
OUT="$(AETHER_HOME="$ROOT" "$AE" run app.ae 2>src.log)" || { echo "$OUT"; fail "ae run app.ae from source" src.log; }
echo "$OUT" | grep -q "^OK" || { echo "$OUT"; fail "from source, app.ae did not pass its checks"; }

mkdir lib
AETHER_HOME="$ROOT" "$AE" build --emit=lib --package shapes --shared-runtime --lib src \
    -o "lib/libshapes$SO_EXT" >lib.log 2>&1 || fail "ae build --emit=lib --package shapes" lib.log
[ -f "lib/libshapes$SO_EXT" ] || fail "libshapes$SO_EXT not produced"

INFO="$(AETHER_HOME="$ROOT" "$AE" lib-info "./lib/libshapes$SO_EXT" 2>&1)" || fail "ae lib-info"
echo "$INFO" | grep -q "Schema:[[:space:]]*1\.13" || { echo "$INFO"; fail "schema is not 1.13"; }
echo "$INFO" | grep -q "Requires:.*builder_factory" || { echo "$INFO"; fail "builder_factory is not a duty"; }
echo "$INFO" | grep -q "factory: frame_new" || { echo "$INFO"; fail "paint's factory is not recorded"; }
echo "$INFO" | grep -q "factory: scratch_new" || { echo "$INFO"; fail "sketch's factory is not recorded"; }

rm -rf src   # every import of shapes.* now resolves to the library

AETHER_HOME="$ROOT" "$AE" build --lib lib app.ae -o app >app.log 2>&1 || fail "ae build --lib lib app.ae" app.log
grep -q "builder \`sketch\` makes its config with \`scratch_new\`, which the library does not export" app.log \
    || fail "no warning that sketch cannot be called" app.log
OUT2="$(./app$EXE 2>&1)" || { echo "$OUT2"; fail "the host built against the library failed"; }
echo "$OUT2" | grep -q "^OK" || { echo "$OUT2"; fail "the host built against the library did not pass its checks"; }

echo "  [PASS] binary_import_builder_factory: a library's builder makes its config with its factory"
