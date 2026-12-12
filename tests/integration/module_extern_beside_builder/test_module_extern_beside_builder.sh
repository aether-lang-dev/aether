#!/bin/sh
# One module has a builder-style function `log(_ctx: ptr, s: string)`;
# another binds C's `extern log(x: float)` and calls it. The second module's
# call reaches its own extern. Builders are registered by name, so every bare
# `log` was taken for the builder and given the builder context first:
# `log(_aether_ctx_get(), far / near)`, which the C compiler refused (Low
# Water's crew log beside ae3d.lightgrid, its GAPS.md row 7).
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
[ -x "$AE" ] || { echo "  [SKIP] module_extern_beside_builder: ae not built"; exit 0; }

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
cp -R "$SCRIPT_DIR/src" "$SCRIPT_DIR/app.ae" "$WORK/"
cd "$WORK"

OUT="$(AETHER_HOME="$ROOT" "$AE" run app.ae 2>&1)" || { echo "$OUT"; echo "  [FAIL] module_extern_beside_builder: ae run"; exit 1; }
if [ "$(echo "$OUT" | tail -2 | tr '\n' '|')" != "crew: hello|span 1|" ]; then
    echo "$OUT"
    echo "  [FAIL] module_extern_beside_builder: expected crew's builder and grid's log(e) = 1"
    exit 1
fi
echo "  [PASS] module_extern_beside_builder: a module's extern is not another module's builder"
