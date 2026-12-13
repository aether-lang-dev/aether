#!/bin/sh
# A single-module library's plain function that takes `_ctx: ptr` first is
# an ordinary export, not a builder.
#
# The catalog recorded every export whose first parameter is `_ctx: ptr` as
# a `builder` closure, besides its entry in the function table. A package
# library (--package) records only its `builder` functions, but a
# single-module one recorded `box(_ctx: ptr, w: int)` too, so the stub `ae`
# writes for the import declared both an extern and a builder named `box`,
# and the program's `canvas.box(2)` inside a block failed to type-check
# (E0200). Only `builder` functions are builders now; `box` is the extern,
# and the block's context is injected into it as from source.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
[ -x "$AE" ] || [ -x "$AE.exe" ] || { echo "  [SKIP] binary_import_ctx_setter: ae not built"; exit 0; }
# The builder uses its config, which needs one runtime: the shared one.
[ -d "$ROOT/build/shared" ] || { echo "  [SKIP] binary_import_ctx_setter: no shared runtime built"; exit 0; }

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
    echo "  [FAIL] binary_import_ctx_setter: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}

OUT="$(AETHER_HOME="$ROOT" "$AE" run app.ae 2>src.log)" || { echo "$OUT"; fail "ae run app.ae from source" src.log; }
echo "$OUT" | grep -q "^OK" || { echo "$OUT"; fail "from source, app.ae did not pass its checks"; }

mkdir lib
AETHER_HOME="$ROOT" "$AE" build --emit=lib --shared-runtime --lib src src/canvas.ae \
    -o "lib/libcanvas$SO_EXT" >lib.log 2>&1 || fail "ae build --emit=lib canvas.ae" lib.log
[ -f "lib/libcanvas$SO_EXT" ] || fail "libcanvas$SO_EXT not produced"

AETHER_HOME="$ROOT" "$AE" lib-info "./lib/libcanvas$SO_EXT" >info.log 2>&1 || fail "ae lib-info" info.log
grep -q "\[builder\] paint" info.log || fail "paint is not recorded as a builder" info.log
if grep -q "\[builder\] box" info.log; then fail "box, a plain function, is recorded as a builder" info.log; fi

rm -rf src   # `import canvas` now resolves to the library

AETHER_HOME="$ROOT" "$AE" build --lib lib app.ae -o app >app.log 2>&1 || fail "ae build --lib lib app.ae" app.log
OUT2="$(./app$EXE 2>&1)" || { echo "$OUT2"; fail "the host built against the library failed"; }
echo "$OUT2" | grep -q "^OK" || { echo "$OUT2"; fail "the host built against the library did not pass its checks"; }

echo "  [PASS] binary_import_ctx_setter: a single-module library's _ctx function is an export, not a builder"
